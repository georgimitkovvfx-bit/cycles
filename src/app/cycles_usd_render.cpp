/* SPDX-FileCopyrightText: 2026 USD Nodes (hdcycles-blender patch 0010)
 *
 * SPDX-License-Identifier: Apache-2.0 */

/* cycles_usd_render: render frames of a USD file with Cycles through its Hydra delegate, without Blender.
 *
 * The stage, the Hydra render index and the Cycles scene stay in memory for the whole frame list: each frame sets the
 * stage time, syncs only what that changed (UsdImaging marks time-varying prims dirty) and renders in the same
 * session. Prints CYCLES_USD_RENDER_TIME lines (load, frame <frame> <sync s> <total s> <peak MB>) for USD Nodes'
 * Render node and tools/bench. */

#include "session/output_driver.h"

#include "device/device.h"
#include "hydra/camera.h"
#include "hydra/path_map.h"
#include "hydra/cube_normals_scene_index.h"
#include "hydra/render_delegate.h"
#include "hydra/resync_scene_index.h"
#include "hydra/scene_indices.h"
#include "hydra/session.h"
#include "hydra/stage_scene.h"
#include "scene/camera.h"
#include "scene/film.h"
#include "scene/instance.h"
#include "scene/object.h"
#include "scene/shader.h"
#include "scene/pass.h"
#include "scene/scene.h"
#include "session/buffers.h"
#include "session/session.h"
#include "util/log.h"
#include "util/murmurhash.h"
#include "util/path.h"
#include "util/string.h"
#include "util/time.h"
#include "util/unique_ptr.h"

#ifdef WITH_OCIO
#  include <OpenColorIO/OpenColorIO.h>
#endif

#include <pxr/base/js/json.h>
#include <pxr/base/plug/registry.h>
#include <pxr/usd/ar/defaultResolver.h>
#include <pxr/usd/ar/resolver.h>
#include <pxr/usd/sdr/registry.h>
#include <pxr/usd/sdr/shaderNode.h>
#include <pxr/usd/sdr/shaderProperty.h>
#include <pxr/imaging/hd/legacyTaskFactory.h>
#include <pxr/imaging/hd/legacyTaskSchema.h>
#include <pxr/imaging/hd/mergingSceneIndex.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/renderPassState.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/retainedSceneIndex.h>
#include <pxr/imaging/hd/rprimCollection.h>
#include <pxr/imaging/hd/task.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/imaging/hd/utils.h>
#include <pxr/imaging/hd/sceneIndexPluginRegistry.h>
#include <pxr/imaging/hdsi/extComputationPrimvarPruningSceneIndex.h>
#include <pxr/imaging/hdsi/implicitSurfaceSceneIndex.h>
#include <pxr/usd/usd/primRange.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usd/usd/stagePopulationMask.h>
#include <pxr/usd/usdLux/domeLight.h>
#include <pxr/usd/usdLux/domeLight_1.h>
#include <pxr/usd/usdGeom/camera.h>
#include <pxr/usd/usdGeom/metrics.h>
#include <pxr/usd/usdRender/product.h>
#include <pxr/usd/usdRender/settings.h>
#include <pxr/usd/usdRender/var.h>
#include <pxr/usdImaging/usdImaging/materialBindingsResolvingSceneIndex.h>
#include <pxr/usdImaging/usdImaging/sceneIndices.h>
#include <pxr/usdImaging/usdImaging/stageSceneIndex.h>

#ifdef WITH_OPENVDB
#  include <openvdb/openvdb.h>
#endif

#ifdef _WIN32
#  include "util/windows.h"
#  include <psapi.h>
#  include <stdlib.h>
#else
#  include <sys/resource.h>
#  include <unistd.h>
#endif

#include <OpenImageIO/imageio.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <unordered_map>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

HDCYCLES_NAMESPACE_OPEN_SCOPE

namespace {

/* Set by SIGINT / SIGTERM (Windows: Ctrl+C, Ctrl+Break, catch_interrupts): the frame in flight is cancelled and
 * writes nothing (an image being written is finished: it goes to a `.partial` name and is renamed whole), then the
 * program exits with 130. */
std::atomic<bool> interrupted = false;

/* A task that only gives the render index its render tags (as in hydra/file_reader.cpp). */
class TagsTask : public HdTask {
 public:
  TagsTask(HdSceneDelegate * /*delegate*/, const SdfPath &id)
      : HdTask(id), tags({HdRenderTagTokens->geometry, HdRenderTagTokens->render})
  {
  }

 protected:
  void Sync(HdSceneDelegate * /*delegate*/, HdTaskContext * /*ctx*/, HdDirtyBits * /*bits*/) override {}
  void Prepare(HdTaskContext * /*ctx*/, HdRenderIndex * /*index*/) override {}
  void Execute(HdTaskContext * /*ctx*/) override {}
  const TfTokenVector &GetRenderTags() const override
  {
    return tags;
  }

  TfTokenVector tags;
};

/* The stage's RenderVars (Cycles AOV names, hdcycles-blender patch 0004) as Blender lays them out in a multilayer
 * EXR: pass name and channels. The Blender runner writes the same file. */
struct LayerInfo {
  const char *pass;
  const char *channels;
};
const std::unordered_map<std::string, LayerInfo> kLayers = {
    {"color", {"Combined", "RGBA"}},
    {"depth", {"Depth", "Z"}},
    {"z", {"Depth", "Z"}},
    {"mist", {"Mist", "Z"}},
    {"position", {"Position", "XYZ"}},
    {"normal", {"Normal", "XYZ"}},
    {"vector", {"Vector", "XYZW"}},
    {"uv", {"UV", "UVA"}},
    {"object_index", {"Object Index", "X"}},
    {"material_index", {"Material Index", "X"}},
    /* Hydra's ID AOVs: -1 for the background and for a prim without instancer (kIdAovs) */
    {"primId", {"Prim ID", "X"}},
    {"instanceId", {"Instance ID", "X"}},
    {"diffuse_direct", {"Diffuse Direct", "RGB"}},
    {"diffuse_indirect", {"Diffuse Indirect", "RGB"}},
    {"diffuse_color", {"Diffuse Color", "RGB"}},
    {"glossy_direct", {"Glossy Direct", "RGB"}},
    {"glossy_indirect", {"Glossy Indirect", "RGB"}},
    {"glossy_color", {"Glossy Color", "RGB"}},
    {"transmission_direct", {"Transmission Direct", "RGB"}},
    {"transmission_indirect", {"Transmission Indirect", "RGB"}},
    {"transmission_color", {"Transmission Color", "RGB"}},
    {"volume_direct", {"Volume Direct", "RGB"}},
    {"volume_indirect", {"Volume Indirect", "RGB"}},
    {"emit", {"Emission", "RGB"}},
    {"environment", {"Environment", "RGB"}},
    {"ambient_occlusion", {"Ambient Occlusion", "RGB"}},
    {"shadow_catcher", {"Shadow Catcher", "RGB"}},
    /* Karma's ray values, as the delegate maps them in husk (USD Nodes plan 37 > C7: the app dropped them) */
    {"ray:hitP", {"Position", "XYZ"}},
    {"ray:hitPz", {"Depth", "Z"}},
    {"ray:hitN", {"Normal", "XYZ"}},
    {"ray:primid", {"Prim ID", "X"}},
};
const char *const kViewLayer = "ViewLayer";
/* Their passes hold the ID plus one (HdCyclesMaterial::AddIdAOVs), as the Hydra render buffers convert them. */
const char *const kIdAovs[] = {"primId", "instanceId"};

struct Layer {
  string pass;        /* the AOV's name (stage_var) */
  string exr;         /* Blender's pass name */
  string channels;    /* one letter per channel */
  string cycles_pass; /* the Cycles pass that holds it, when named differently */
  float scale = 1.0f; /* the values times this, the background aside: depth from stage units to metres (USD Nodes plan
                       * 37 > C8; Blender's Z pass is in metres) */
};

/* Writes the full image when it is done: the beauty as plain RGBA, or every pass as a Blender-style multilayer EXR
 * (`ViewLayer.<pass>.<channel>`, Cryptomatte manifests in the header). Written to a temporary file and renamed, so
 * an interrupted render never leaves a partial image that --skip-existing would keep. */
/* A display image (.png, .jpg): the beauty through Blender's colour management, as Blender saves a render — scale by
 * 2^exposure in scene linear, the look, the view and display, then the 1 / gamma exponent (Blender's
 * create_ocio_display_processor) — and 8 bits with Blender's dither (float_to_byte_dither_v4). */
struct DisplayImage {
  string display = "sRGB";
  string view = "AgX";
  string look = "None";
  float exposure = 0.0f;
  float gamma = 1.0f;
  float dither = 1.0f;
  int quality = 90;
#ifdef WITH_OCIO
  OCIO_NAMESPACE::ConstCPUProcessorRcPtr cpu;
#endif

  /* "" or why the transform cannot be made (unknown display, view or look). */
  string prepare()
  {
#ifdef WITH_OCIO
    namespace OCIO = OCIO_NAMESPACE;
    try {
      const OCIO::ConstConfigRcPtr config = OCIO::GetCurrentConfig();
      OCIO::GroupTransformRcPtr group = OCIO::GroupTransform::Create();
      string from = OCIO::ROLE_SCENE_LINEAR;
      if (exposure != 0.0f) {
        const double s = std::pow(2.0, double(exposure));
        const double m[16] = {s, 0, 0, 0, 0, s, 0, 0, 0, 0, s, 0, 0, 0, 0, 1};
        OCIO::MatrixTransformRcPtr scale = OCIO::MatrixTransform::Create();
        scale->setMatrix(m);
        group->appendTransform(scale);
      }
      bool use_look = !look.empty() && look != "None";
      if (use_look) {
        const char *look_output = OCIO::LookTransform::GetLooksResultColorSpace(
            config, config->getCurrentContext(), look.c_str());
        if (look_output && look_output[0]) {
          OCIO::LookTransformRcPtr lt = OCIO::LookTransform::Create();
          lt->setSrc(from.c_str());
          const char *view_space = config->getDisplayViewColorSpaceName(display.c_str(), view.c_str());
          const OCIO::ConstColorSpaceRcPtr view_colorspace = view_space ? config->getColorSpace(view_space) :
                                                                          nullptr;
          if (view_colorspace && view_colorspace->isData()) {
            lt->setDst(from.c_str());
          }
          else {
            lt->setDst(look_output);
            from = look_output;
          }
          lt->setLooks(look.c_str());
          group->appendTransform(lt);
        }
        else {
          use_look = false;
        }
      }
      OCIO::DisplayViewTransformRcPtr dvt = OCIO::DisplayViewTransform::Create();
      dvt->setSrc(from.c_str());
      dvt->setLooksBypass(use_look);
      dvt->setView(view.c_str());
      dvt->setDisplay(display.c_str());
      group->appendTransform(dvt);
      if (gamma != 1.0f) {
        const double e = 1.0 / std::max(double(FLT_EPSILON), double(gamma));
        const double value[4] = {e, e, e, 1.0};
        OCIO::ExponentTransformRcPtr exponent = OCIO::ExponentTransform::Create();
        exponent->setValue(value);
        group->appendTransform(exponent);
      }
      cpu = config->getProcessor(group)->getDefaultCPUProcessor();
      return "";
    }
    catch (const OCIO::Exception &exception) {
      return string("colour management: ") + exception.what();
    }
#else
    return "this build has no OpenColorIO: write .exr";
#endif
  }

  /* RGBA premultiplied linear, top-down → 8-bit straight RGBA through the display transform. */
  vector<unsigned char> bytes(vector<float> &rgba, const int width, const int height) const
  {
    const size_t count = size_t(width) * height;
    for (size_t i = 0; i < count; i++) {
      float *px = &rgba[i * 4];
      if (px[3] > 0.0f && px[3] < 1.0f) {
        px[0] /= px[3];
        px[1] /= px[3];
        px[2] /= px[3];
      }
    }
#ifdef WITH_OCIO
    OCIO_NAMESPACE::PackedImageDesc image(rgba.data(), width, height, 4);
    cpu->apply(image);
#endif
    auto to_byte = [](const float v) -> unsigned char {
      return static_cast<unsigned char>(
          (v <= 0.0f) ? 0 : ((v > (1.0f - 0.5f / 255.0f)) ? 255 : ((255.0f * v) + 0.5f)));
    };
    vector<unsigned char> out(count * 4);
    for (int y = 0; y < height; y++) {
      const uint32_t by = uint32_t(height - 1 - y); /* Blender's image rows are bottom-up */
      for (int x = 0; x < width; x++) {
        const size_t i = (size_t(y) * width + x) * 4;
        const uint32_t qx = 1103515245u * ((uint32_t(x) >> 1u) ^ by);
        const uint32_t qy = 1103515245u * ((by >> 1u) ^ uint32_t(x));
        const uint32_t n = 1103515245u * (qx ^ (qy >> 3u));
        float v = float(n) * (1.0f / float(0xffffffffu)) * 2.0f - 1.0f;
        v = (v > 0.0f ? 1.0f : (v < 0.0f ? -1.0f : 0.0f)) * (1.0f - std::sqrt(1.0f - std::fabs(v)));
        const float d = dither != 0.0f ? v * 0.0033f * dither : 0.0f;
        out[i + 0] = to_byte(rgba[i + 0] + d);
        out[i + 1] = to_byte(rgba[i + 1] + d);
        out[i + 2] = to_byte(rgba[i + 2] + d);
        out[i + 3] = to_byte(rgba[i + 3]);
      }
    }
    return out;
  }
};

bool is_display_image(const string &path)
{
  const string lower = string_to_lower(path);
  return string_endswith(lower, ".png") || string_endswith(lower, ".jpg") || string_endswith(lower, ".jpeg");
}

class LayerOutputDriver : public OutputDriver {
 public:
  LayerOutputDriver(string filepath,
                    vector<Layer> layers,
                    bool multilayer,
                    vector<std::pair<string, string>> meta,
                    const DisplayImage *display = nullptr)
      : filepath_(std::move(filepath)),
        layers_(std::move(layers)),
        multilayer_(multilayer),
        meta_(std::move(meta)),
        display_(display)
  {
  }

  void write_render_tile(const Tile &tile) override
  {
    if (!(tile.size == tile.full_size) || interrupted) {
      return;
    }
    const int width = tile.size.x, height = tile.size.y;
    int channels = 0;
    vector<string> names;
    for (const Layer &layer : layers_) {
      for (const char c : layer.channels) {
        names.push_back(multilayer_ ? string_printf("%s.%s.%c", kViewLayer, layer.exr.c_str(), c) :
                                      string(1, c));
      }
      channels += int(layer.channels.size());
    }
    vector<float> pixels(size_t(width) * height * channels, 0.0f);
    int offset = 0;
    for (const Layer &layer : layers_) {
      const int count = int(layer.channels.size());
      vector<float> buffer(size_t(width) * height * count);
      const string &pass = layer.cycles_pass.empty() ? layer.pass : layer.cycles_pass;
      if (!tile.get_pass_pixels(pass, count, buffer.data())) {
        printf("CYCLES_USD_RENDER_NOTE no pixels for pass %s\n", layer.pass.c_str());
      }
      if (layer.scale != 1.0f) {
        for (float &value : buffer) {
          value = value < 1e9f ? value * layer.scale : value; /* the background stays far */
        }
      }
      if (std::find(std::begin(kIdAovs), std::end(kIdAovs), pass) != std::end(kIdAovs)) {
        for (float &value : buffer) {
          value -= 1.0f;
        }
      }
      /* Cycles' buffers are bottom-up, images top-down. */
      for (int y = 0; y < height; ++y) {
        const float *src = buffer.data() + size_t(height - 1 - y) * width * count;
        float *dst = pixels.data() + size_t(y) * width * channels + offset;
        for (int x = 0; x < width; ++x) {
          std::copy_n(src + size_t(x) * count, count, dst + size_t(x) * channels);
        }
      }
      offset += count;
    }

    OIIO::ImageSpec spec(width, height, channels, OIIO::TypeDesc::FLOAT);
    spec.channelnames.assign(names.begin(), names.end());
    spec.attribute("compression", "zip");
    for (const auto &[key, value] : meta_) {
      spec.attribute(key, value);
    }
    vector<unsigned char> bytes;
    if (display_) {
      /* The beauty only (layers_[0], RGBA), as Blender saves a PNG / JPEG: alpha kept in a PNG. */
      bytes = display_->bytes(pixels, width, height);
      const bool jpeg = !string_endswith(string_to_lower(filepath_), ".png");
      if (jpeg) {
        for (size_t i = 0, count = size_t(width) * height; i < count; i++) {
          std::copy_n(&bytes[i * 4], 3, &bytes[i * 3]);
        }
        bytes.resize(size_t(width) * height * 3);
      }
      spec = OIIO::ImageSpec(width, height, jpeg ? 3 : 4, OIIO::TypeDesc::UINT8);
      /* Straight alpha, as Blender stores a PNG: without this OIIO takes the pixels as premultiplied and divides
       * them by alpha again (edges came out too bright). */
      spec.attribute("oiio:UnassociatedAlpha", 1);
      if (jpeg) {
        spec.attribute("Compression", string_printf("jpeg:%d", display_->quality));
      }
    }
    const std::filesystem::path final_path(filepath_);
    const std::filesystem::path partial = final_path.parent_path() /
                                          ("." + final_path.stem().string() + ".partial" +
                                           final_path.extension().string());
    std::error_code error;
    std::filesystem::create_directories(final_path.parent_path(), error);
    unique_ptr<OIIO::ImageOutput> out(OIIO::ImageOutput::create(partial.string()));
    if (!out || !out->open(partial.string(), spec) ||
        !(display_ ? out->write_image(OIIO::TypeDesc::UINT8, bytes.data()) :
                     out->write_image(OIIO::TypeDesc::FLOAT, pixels.data())) ||
        !out->close())
    {
      printf("CYCLES_USD_RENDER_ERROR cannot write %s\n", filepath_.c_str());
      written_ = false;
      return;
    }
    std::filesystem::rename(partial, final_path, error);
    written_ = !error;
  }

  bool written() const
  {
    return written_;
  }

 private:
  string filepath_;
  vector<Layer> layers_;
  bool multilayer_;
  vector<std::pair<string, string>> meta_;
  const DisplayImage *display_;
  bool written_ = false;
};

/* One render written to several files (`--products`, USD Nodes plan 33 > H2): a LayerOutputDriver each. */
class MultiOutputDriver : public OutputDriver {
 public:
  explicit MultiOutputDriver(vector<unique_ptr<LayerOutputDriver>> drivers) : drivers_(std::move(drivers)) {}

  void write_render_tile(const Tile &tile) override
  {
    for (const unique_ptr<LayerOutputDriver> &driver : drivers_) {
      driver->write_render_tile(tile);
    }
  }

  bool written() const
  {
    return !drivers_.empty() &&
           std::all_of(drivers_.begin(), drivers_.end(), [](const auto &d) { return d->written(); });
  }

 private:
  vector<unique_ptr<LayerOutputDriver>> drivers_;
};

/* The stage's RenderVars' source names (USD Nodes' Render Settings / Cycles AOV names), in product order. */
/* A RenderVar as husk binds it: what Cycles has a pass for by its source name; the others (shader AOVs, primvars, light
 * path expressions) by the render var's name, with the source in the AOV settings. */
struct StageVar {
  string aov;
  string source; /* empty: `aov` is the pass */
  TfToken type;
  bool value; /* one channel */
};

StageVar stage_var(const UsdRenderVar &var, const SdfPath &path)
{
  std::string source;
  if (!var.GetSourceNameAttr().Get(&source)) {
    source = path.GetName();
  }
  TfToken type, data_type;
  var.GetSourceTypeAttr().Get(&type);
  var.GetDataTypeAttr().Get(&data_type);
  if (type == "primvar" && source == "st") { /* Karma's UV var: Cycles' own pass */
    return {"uv", "", TfToken(), false};
  }
  const bool pass = kLayers.count(source) || string_startswith(source, "lightgroup_") ||
                    string_startswith(source, "Crypto");
  if (pass && type != "primvar" && type != "lpe") {
    return {source, "", TfToken(), false};
  }
  return {path.GetName(),
          source,
          type,
          data_type == "float" || data_type == "half" || data_type == "double" || data_type == "int"};
}

vector<StageVar> stage_vars(const UsdStageRefPtr &stage, const UsdRenderSettings &settings)
{
  vector<StageVar> names;
  if (!settings) {
    return names;
  }
  SdfPathVector products;
  settings.GetProductsRel().GetForwardedTargets(&products);
  for (const SdfPath &productPath : products) {
    const UsdRenderProduct product(stage->GetPrimAtPath(productPath));
    SdfPathVector vars;
    if (product) {
      product.GetOrderedVarsRel().GetForwardedTargets(&vars);
    }
    for (const SdfPath &varPath : vars) {
      const UsdRenderVar var(stage->GetPrimAtPath(varPath));
      if (!var) {
        continue;
      }
      StageVar found = stage_var(var, varPath);
      const auto known = std::find_if(
          names.begin(), names.end(), [&](const StageVar &other) { return other.aov == found.aov; });
      if (known == names.end()) {
        names.push_back(std::move(found));
      }
      else if (known->source != found.source || known->type != found.type || known->value != found.value) {
        /* The passes are named by the vars: the second would get the first's pixels (USD Nodes plan 37 > C9). */
        printf("CYCLES_USD_RENDER_ERROR two RenderVars named %s render different things (%s): rename one\n",
               found.aov.c_str(),
               varPath.GetText());
        fflush(stdout);
        exit(2);
      }
    }
  }
  return names;
}

/* A RenderProduct of the stage's settings (USD Nodes plan 33 > H2): its productName (frame tokens as husk's) and its
 * RenderVars' source names, in order. */
struct ProductSpec {
  string name;
  vector<string> aovs;
};

vector<ProductSpec> stage_products(const UsdStageRefPtr &stage, const UsdRenderSettings &settings)
{
  vector<ProductSpec> found;
  if (!settings) {
    return found;
  }
  SdfPathVector products;
  settings.GetProductsRel().GetForwardedTargets(&products);
  for (const SdfPath &productPath : products) {
    const UsdRenderProduct product(stage->GetPrimAtPath(productPath));
    TfToken name;
    if (!product || !product.GetProductNameAttr().Get(&name) || name.IsEmpty()) {
      continue;
    }
    ProductSpec spec{name.GetString(), {}};
    SdfPathVector vars;
    product.GetOrderedVarsRel().GetForwardedTargets(&vars);
    for (const SdfPath &varPath : vars) {
      const UsdRenderVar var(stage->GetPrimAtPath(varPath));
      if (var) {
        spec.aovs.push_back(stage_var(var, varPath).aov);
      }
    }
    found.push_back(std::move(spec));
  }
  return found;
}

/* A frame in a file name: the whole frame padded to `width` digits, and its fraction when it has one, so sub-frames
 * get files of their own (1.25 → 0001.25; they were rounded onto one file, USD Nodes plan 37 > C12). */
string frame_text(const double frame, const int width)
{
  const double rounded = std::round(frame);
  if (std::abs(frame - rounded) < 1e-6) {
    return string_printf("%0*lld", width, (long long)rounded);
  }
  const double size = std::abs(frame);
  string fraction = string_printf("%.4f", size - std::floor(size)).substr(1); /* ".2500" */
  while (fraction.back() == '0') {
    fraction.pop_back();
  }
  return string(frame < 0.0 ? "-" : "") + string_printf("%0*lld", width, (long long)std::floor(size)) + fraction;
}

/* Digits at `name[i]` as a padding width (at most 16: a longer run is a mistake, not a reason to throw); `end` after
 * them. */
static int read_width(const string &name, size_t i, size_t &end)
{
  int width = 0;
  for (end = i; end < name.size() && std::isdigit((unsigned char)name[end]); end++) {
    width = std::min(width * 10 + (name[end] - '0'), 16);
  }
  return width;
}

/* A productName with its frame, husk's and Houdini's tokens: `$F4` / `$F` / `${F4}` / `<F4>` / `<F>` / `%04d` / `%d`
 * the frame padded to that many digits; `$FF` / `${FF}` / `<FF>` the frame as it is (1, 1.5). */
string expand_product_name(const string &name, const double frame)
{
  string result;
  for (size_t i = 0; i < name.size();) {
    size_t end = i;
    int width = 0;
    bool whole = true;
    if (name.compare(i, 4, "${FF") == 0 && name.compare(i + 4, 1, "}") == 0) {
      whole = false;
      end = i + 5;
    }
    else if (name.compare(i, 3, "${F") == 0) {
      size_t digits;
      width = read_width(name, i + 3, digits);
      if (digits < name.size() && name[digits] == '}') {
        end = digits + 1;
      }
    }
    else if (name.compare(i, 3, "$FF") == 0) {
      whole = false;
      end = i + 3;
    }
    else if (name.compare(i, 2, "$F") == 0) {
      width = read_width(name, i + 2, end);
    }
    else if (name.compare(i, 4, "<FF>") == 0) {
      whole = false;
      end = i + 4;
    }
    else if (name.compare(i, 2, "<F") == 0) {
      size_t digits;
      width = read_width(name, i + 2, digits);
      if (digits < name.size() && name[digits] == '>') {
        end = digits + 1;
      }
    }
    else if (name.compare(i, 1, "%") == 0) {
      size_t digits;
      width = name.compare(i + 1, 1, "0") == 0 ? read_width(name, i + 2, digits) : read_width(name, i + 1, digits);
      if (digits < name.size() && name[digits] == 'd') {
        end = digits + 1;
      }
    }
    if (end > i) {
      result += frame_text(frame, whole ? width : 0);
      i = end;
    }
    else {
      result += name[i++];
    }
  }
  return result;
}

string cryptomatte_key(const string &layer, const char *key)
{
  const uint32_t hash = util_murmur_hash3(layer.c_str(), int(layer.size()), 0);
  return string_printf("cryptomatte/%s/%s", string_printf("%08x", hash).substr(0, 7).c_str(), key);
}

struct Options {
  string usd;
  string image;
  string camera;
  string device = "CPU";
  vector<double> frames;
  int width = 0;
  int height = 0;
  int samples = 0;
  int threads = 0;
  string bvh = "auto";
  string texture_cache;      /* "", off, on (use .tx files), auto (and make missing ones) */
  string texture_cache_path; /* "" → ~/.cache/cycles_usd_render/tx (Windows: %LOCALAPPDATA%/cycles_usd_render/tx) */
  int texture_limit = -1;    /* pixels, 0 = none; -1 → the stage's cycles:texture_limit */
  bool skip_existing = false;
  bool products = false; /* every RenderProduct to its own productName (USD Nodes plan 33 > H2) */
  bool prepare_textures = false;
  bool stats = false;
  bool cycles_defaults = false;
  bool shaders = false;
  bool embedded = false; /* test: the stage's prims through HdCyclesStageScene */
  DisplayImage display; /* for .png / .jpg images */
  /* Mixed farms (USD Nodes plan 38 > E): the start of a path where the job was made → its start on this machine, for
   * every asset path in the files (the resolver), the stage, the image and the products. CYCLES_USD_PATH_MAP's
   * first, then --path-map-file's, then --path-map's; the longest matching start wins. */
  path_map::Map path_map;
  vector<string> search_paths; /* for search-path assets (`@asset.usd@`), before PXR_AR_DEFAULT_SEARCH_PATH's */
  bool self_test = false;      /* check this machine and exit (USD Nodes plan 38 > F) */
};

long peak_mb()
{
#ifdef _WIN32
  PROCESS_MEMORY_COUNTERS counters = {};
  GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters));
  return long(counters.PeakWorkingSetSize / (1024 * 1024));
#else
  rusage usage;
  getrusage(RUSAGE_SELF, &usage);
  return usage.ru_maxrss / 1024;
#endif
}

void set_env(const char *name, const std::string &value)
{
#ifdef _WIN32
  _putenv_s(name, value.c_str());
#else
  setenv(name, value.c_str(), 1);
#endif
}

/* "image.####.exr" → "image.0012.exr". */
string frame_path(const string &pattern, const double frame)
{
  const size_t start = pattern.find('#');
  if (start == string::npos) {
    return pattern;
  }
  size_t end = start;
  while (end < pattern.size() && pattern[end] == '#') {
    end++;
  }
  return pattern.substr(0, start) + frame_text(frame, int(end - start)) + pattern.substr(end);
}

/* "1-24", "1,5,9" or "12". */
vector<double> parse_frames(const string &text)
{
  vector<double> frames;
  vector<string> parts;
  string_split(parts, text, ",");
  for (const string &part : parts) {
    const size_t dash = part.find('-', 1);
    if (dash != string::npos) {
      for (int f = std::stoi(part.substr(0, dash)); f <= std::stoi(part.substr(dash + 1)); f++) {
        frames.push_back(f);
      }
    }
    else if (!part.empty()) {
      frames.push_back(std::stod(part));
    }
  }
  return frames;
}

/* Exit codes, fixed for farm managers (USD Nodes plan 38 > C). */
enum ExitCode {
  EXIT_WRITTEN = 0,     /* every requested image written */
  EXIT_FRAME = 1,       /* a frame failed: rendered and not written, a render error */
  EXIT_USAGE = 2,       /* the command line or the render settings ask for what cannot be done */
  EXIT_STAGE = 3,       /* the stage cannot be read */
  EXIT_DEVICE = 4,      /* no such device, or out of memory */
  EXIT_INTERRUPT = 130, /* SIGINT / SIGTERM / Ctrl+Break */
};

void on_interrupt(int /*signal*/)
{
  interrupted = true;
}

void catch_interrupts()
{
  std::signal(SIGINT, on_interrupt);
  std::signal(SIGTERM, on_interrupt);
#ifdef SIGBREAK
  std::signal(SIGBREAK, on_interrupt);
#endif
}

[[noreturn]] void fail(const string &message, const ExitCode code = EXIT_FRAME)
{
  printf("CYCLES_USD_RENDER_ERROR %s\n", message.c_str());
  fflush(stdout);
  exit(code);
}

/* A frame whose files all exist (--skip-existing): the image, and with --products every product. */
bool frame_written(const Options &o, const vector<ProductSpec> &products, const double frame)
{
  if (!o.image.empty() && !std::filesystem::exists(frame_path(o.image, frame))) {
    return false;
  }
  for (const ProductSpec &product : products) {
    if (!std::filesystem::exists(expand_product_name(product.name, frame))) {
      return false;
    }
  }
  return !o.image.empty() || !products.empty();
}

void usage()
{
  printf(
      "usage: cycles_usd_render <file.usd> <image (#### for the frame)> [--products] [--frames 1-24] [--camera /path]\n"
      "         [--resolution 1280x720] [--samples N] [--device CPU|CUDA|OPTIX|CUDA+CPU|OPTIX+CPU] [--threads N] [--bvh auto|static|dynamic]\n"
      "         [--texture-cache off|on|auto] [--texture-cache-path DIR] [--texture-limit PIXELS]\n"
      "         [--skip-existing] [--prepare-textures] [--stats] [--cycles-defaults]\n"
      "         [--display sRGB] [--view AgX] [--look None] [--exposure 0] [--gamma 1] [--dither 1] [--quality 90]\n"
      "         [--path-map FROM=TO] [--path-map-file FILE.json] [--search-path DIR]\n"
      "  image               .exr: linear, with the stage's passes; .png / .jpg: the beauty through Blender's colour\n"
      "                      management (--display / --view / --look / --exposure / --gamma, as Render > Color\n"
      "                      Management; --dither as Render > Output > Dither; --quality for JPEG)\n"
      "  --products          every RenderProduct of the stage's render settings to its own productName ($F4, ${F4},\n"
      "                      <F4>, %%04d the frame padded, $FF the frame as it is; a sub-frame adds its fraction;\n"
      "                      relative to the working directory, as husk), with its own RenderVars; <image> then\n"
      "                      optional (a .png / .jpg the beauty, an .exr every pass)\n"
      "  --skip-existing     frames whose image (with --products: every product) exists are not rendered again\n"
      "                      (resumable sequences, farm retries)\n"
      "  --prepare-textures  make the .tx texture cache for the first frame and exit (before a farm render)\n"
      "  --stats             print Cycles' scene update times per frame (where the time goes)\n"
      "  --cycles-defaults   Cycles' own integrator defaults, not Blender's (bounces, filter glossy, adaptive)\n"
      "  --shaders           print Cycles' shader nodes in USD's shader registry (Sdr) as JSON, and exit\n"
      "  --path-map FROM=TO  a path starting with FROM starts with TO here (repeatable; X:/proj=/mnt/proj): every asset\n"
      "                      path in the files, the stage, the image, the products, --texture-cache-path and\n"
      "                      --search-path; either slash, any letter case,\n"
      "                      the longest FROM wins. Also from CYCLES_USD_PATH_MAP (FROM=TO lines). Of several '=' the\n"
      "                      first whose TO exists here splits, else the first. ${NAME} in an asset path is the\n"
      "                      environment variable NAME\n"
      "  --path-map-file F   the same as JSON: {\"FROM\": \"TO\", ...} or [[\"FROM\", \"TO\"], ...]\n"
      "  --search-path DIR   where search-path assets (@asset.usd@) are looked for (repeatable)\n"
      "  --self-test         check this machine and exit: the program's plugins, shader registry, path-map resolver\n"
      "                      and colour management, then a built-in stage rendered on every device (UsdPreviewSurface\n"
      "                      and MaterialX, 0.5 each); a 'SELF_TEST <check> OK|FAIL' line per check, exit 0 or 1\n"
      "exit codes: 0 every image written, 1 a frame failed, 2 usage, 3 the stage cannot be read, 4 no device or out\n"
      "of memory, 130 interrupted. Progress: 'ALF_PROGRESS n%%' lines; images are written whole or not at all.\n");
  exit(EXIT_USAGE);
}

/* --path-map-file: {"FROM": "TO", ...} or [["FROM", "TO"], ...]. */
void read_path_map_file(const string &file, path_map::Map &map)
{
  std::ifstream stream(file);
  std::stringstream text;
  text << stream.rdbuf();
  JsParseError error;
  const JsValue json = JsParseString(text.str(), &error);
  if (!stream || json.IsNull()) {
    fail("--path-map-file " + file + ": not a JSON file (" + error.reason + ")", EXIT_USAGE);
  }
  if (json.IsObject()) {
    for (const auto &[from, to] : json.GetJsObject()) {
      if (!to.IsString()) {
        fail("--path-map-file " + file + ": the value of \"" + from + "\" is not a path", EXIT_USAGE);
      }
      map.emplace_back(from, to.GetString());
    }
    return;
  }
  if (json.IsArray()) {
    for (const JsValue &pair : json.GetJsArray()) {
      if (!pair.IsArray() || pair.GetJsArray().size() != 2 || !pair.GetJsArray()[0].IsString() ||
          !pair.GetJsArray()[1].IsString())
      {
        fail("--path-map-file " + file + ": every entry must be [\"FROM\", \"TO\"]", EXIT_USAGE);
      }
      map.emplace_back(pair.GetJsArray()[0].GetString(), pair.GetJsArray()[1].GetString());
    }
    return;
  }
  fail("--path-map-file " + file + ": an object or a list of pairs", EXIT_USAGE);
}

Options parse(int argc, const char **argv)
{
  Options o;
  if (const char *inherited = getenv(path_map::ENV)) {
    o.path_map = path_map::parse(inherited);
  }
  vector<string> positional;
  for (int i = 1; i < argc; i++) {
    const string arg = argv[i];
    auto value = [&]() -> string {
      if (i + 1 >= argc) {
        usage();
      }
      return argv[++i];
    };
    if (arg == "--frames") {
      o.frames = parse_frames(value());
    }
    else if (arg == "--camera") {
      o.camera = value();
    }
    else if (arg == "--resolution") {
      const string size = value();
      const size_t x = size.find('x');
      if (x == string::npos) {
        usage();
      }
      o.width = std::stoi(size.substr(0, x));
      o.height = std::stoi(size.substr(x + 1));
    }
    else if (arg == "--samples") {
      o.samples = std::stoi(value());
    }
    else if (arg == "--device") {
      o.device = value();
    }
    else if (arg == "--threads") {
      o.threads = std::stoi(value());
    }
    else if (arg == "--bvh") {
      o.bvh = value();
    }
    else if (arg == "--texture-cache") {
      o.texture_cache = value();
    }
    else if (arg == "--texture-cache-path") {
      o.texture_cache_path = value();
    }
    else if (arg == "--texture-limit") {
      o.texture_limit = std::stoi(value());
    }
    else if (arg == "--products") {
      o.products = true;
    }
    else if (arg == "--skip-existing") {
      o.skip_existing = true;
    }
    else if (arg == "--prepare-textures") {
      o.prepare_textures = true;
    }
    else if (arg == "--stats") {
      o.stats = true;
    }
    else if (arg == "--cycles-defaults") {
      o.cycles_defaults = true;
    }
    else if (arg == "--shaders") {
      o.shaders = true;
    }
    else if (arg == "--embedded") {
      o.embedded = true;
    }
    else if (arg == "--display") {
      o.display.display = value();
    }
    else if (arg == "--view") {
      o.display.view = value();
    }
    else if (arg == "--look") {
      o.display.look = value();
    }
    else if (arg == "--exposure") {
      o.display.exposure = std::stof(value());
    }
    else if (arg == "--gamma") {
      o.display.gamma = std::stof(value());
    }
    else if (arg == "--dither") {
      o.display.dither = std::stof(value());
    }
    else if (arg == "--quality") {
      o.display.quality = std::stoi(value());
    }
    else if (arg == "--path-map") {
      const path_map::Map map = path_map::parse(value());
      if (map.empty()) {
        usage();
      }
      o.path_map.insert(o.path_map.end(), map.begin(), map.end());
    }
    else if (arg == "--path-map-file") {
      read_path_map_file(value(), o.path_map);
    }
    else if (arg == "--search-path") {
      o.search_paths.push_back(value());
    }
    else if (arg == "--self-test") {
      o.self_test = true;
    }
    else if (arg == "-h" || arg == "--help") {
      usage();
    }
    else {
      positional.push_back(arg);
    }
  }
  if ((o.shaders || o.self_test) && positional.empty()) {
    return o;
  }
  if (positional.size() != 2 && !(o.products && positional.size() == 1)) {
    usage();
  }
  o.usd = path_map::apply(o.path_map, positional[0]);
  o.image = positional.size() > 1 ? path_map::apply(o.path_map, positional[1]) : "";
  /* USDNODES: the folders a job names too: a mixed farm's job gives every system the same ones (friction F27). */
  if (!o.texture_cache_path.empty()) {
    o.texture_cache_path = path_map::apply(o.path_map, o.texture_cache_path);
  }
  for (string &folder : o.search_paths) {
    folder = path_map::apply(o.path_map, folder);
  }
  return o;
}

/* --shaders: Cycles' nodes in USD's shader registry, as JSON (what hosts and USD's validation see). */
void print_shaders()
{
  SdrRegistry &registry = SdrRegistry::GetInstance();
  const auto json_string = [](const string &text) {
    string out = "\"";
    for (const char c : text) {
      out += c == '"' || c == '\\' ? string("\\") + c : string(1, c);
    }
    return out + "\"";
  };
  printf("{\n");
  const SdrIdentifierVec ids = registry.GetShaderNodeIdentifiers(TfToken("cycles"));
  bool first = true;
  for (const SdrIdentifier &id : ids) {
    const SdrShaderNodeConstPtr node = registry.GetShaderNodeByIdentifier(id);
    if (!node) {
      continue;
    }
    printf("%s %s: {\"label\": %s, \"category\": %s, \"context\": %s, \"inputs\": {",
           first ? "" : ",\n",
           json_string(id.GetString()).c_str(),
           json_string(node->GetLabel().GetString()).c_str(),
           json_string(node->GetCategory().GetString()).c_str(),
           json_string(node->GetContext().GetString()).c_str());
    first = false;
    const auto properties = [&](const SdrTokenVec &names, const bool output) {
      bool firstProperty = true;
      for (const TfToken &name : names) {
        const SdrShaderPropertyConstPtr property = output ? node->GetShaderOutput(name) : node->GetShaderInput(name);
        printf("%s%s: %s",
               firstProperty ? "" : ", ",
               json_string(name.GetString()).c_str(),
               json_string(property->GetTypeAsSdfType().GetSdfType().GetAsToken().GetString()).c_str());
        firstProperty = false;
      }
    };
    properties(node->GetShaderInputNames(), false);
    printf("}, \"outputs\": {");
    properties(node->GetShaderOutputNames(), true);
    printf("}}");
  }
  printf("\n}\n");
}

/* CPU, CUDA or OPTIX, or a GPU type with the CPU too ("CUDA+CPU", "OPTIX+CPU"; Blender's and Houdini's "use CPU too"). */
DeviceInfo choose_device(const string &name)
{
  uint mask = 0;
  vector<string> parts;
  string_split(parts, name, "+");
  for (const string &part : parts) {
    mask |= part == "CUDA"  ? DEVICE_MASK_CUDA :
            part == "OPTIX" ? DEVICE_MASK_OPTIX :
            part == "CPU"   ? DEVICE_MASK_CPU :
                              0;
  }
  if (mask == 0 || (mask & DEVICE_MASK_CUDA && mask & DEVICE_MASK_OPTIX)) {
    fail("unknown device " + name + " (CPU, CUDA, OPTIX, CUDA+CPU or OPTIX+CPU)", EXIT_USAGE);
  }
  const vector<DeviceInfo> devices = Device::available_devices(mask);
  if (devices.empty()) {
    fail("no " + name + " device", EXIT_DEVICE);
  }
  return devices.size() == 1 ? devices.front() : Device::get_multi_device(devices, 0, true);
}

/* The camera: --camera, else the render settings' camera, else the first one in the stage. */
SdfPath choose_camera(const UsdStageRefPtr &stage, const UsdRenderSettings &settings, const string &wanted)
{
  if (!wanted.empty()) {
    return SdfPath(wanted);
  }
  if (settings) {
    SdfPathVector targets;
    settings.GetCameraRel().GetForwardedTargets(&targets);
    if (!targets.empty()) {
      return targets.front();
    }
  }
  for (const UsdPrim &prim : stage->Traverse()) {
    if (prim.IsA<UsdGeomCamera>()) {
      return prim.GetPath();
    }
  }
  fail("no camera in the stage", EXIT_USAGE);
}

/* The executable's folder. */
std::filesystem::path executable_path()
{
#ifdef _WIN32
  wchar_t buffer[32768];
  const DWORD length = GetModuleFileNameW(nullptr, buffer, DWORD(std::size(buffer)));
  if (length == 0 || length >= std::size(buffer)) {
    fail("cannot find the executable's folder");
  }
#else
  char buffer[4096];
  const ssize_t length = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
  if (length <= 0) {
    fail("cannot find the executable's folder");
  }
  buffer[length] = '\0';
#endif
  return std::filesystem::path(buffer);
}

std::filesystem::path executable_folder()
{
  return executable_path().parent_path();
}

/* Where Cycles' resources, USD's plugins, Cycles' shader registry and the colour management are. */
struct Layout {
  std::filesystem::path resources; /* kernels (lib/), OSL shaders (shader/) */
  std::filesystem::path shader;    /* OSL shaders when not in the resources */
  std::vector<std::string> usd_plugins;
  std::filesystem::path sdr;
  std::filesystem::path ocio;
  std::filesystem::path path_map; /* the path-map resolver's plugin (hydra/path_map_resolver.cpp) */
};

/* Two installs. hdcycles-blender's add-on: the executable in <plugin>/bin, Cycles' resources in
 * <plugin>/hdCycles/resources, USD's plugins in <plugin>/usd and <plugin>/usd_plugins (this repository's own install:
 * the OSL shaders at its root). Our Blender (USD Nodes plan 39 > A2: one Cycles per install), the delegate built in:
 * the executable beside blender, Cycles in <version>/scripts/addons_core/cycles, USD's plugins in lib/usd (Linux) or
 * blender.shared/usd (Windows), the colour management in <version>/datafiles. */
Layout find_layout()
{
  const std::filesystem::path bin = executable_folder();
  std::error_code error;
  for (const auto &entry : std::filesystem::directory_iterator(bin, error)) {
    const std::filesystem::path cycles = entry.path() / "scripts" / "addons_core" / "cycles";
    if (entry.is_directory() && std::filesystem::exists(cycles / "hydra" / "plugInfo.json")) {
      Layout found;
      found.resources = cycles;
      for (const char *usd : {"lib/usd", "blender.shared/usd"}) {
        if (std::filesystem::exists(bin / usd)) {
          found.usd_plugins.push_back((bin / usd).string());
        }
      }
      found.sdr = cycles / "hydra" / "sdrCycles" / "resources";
      found.ocio = entry.path() / "datafiles" / "colormanagement" / "config.ocio";
      found.path_map = cycles / "hydra" / "path_map";
      return found;
    }
  }
  const std::filesystem::path plugin = bin.parent_path();
  Layout found;
  found.resources = plugin / "hdCycles" / "resources";
  if (!std::filesystem::exists(found.resources / "shader")) {
    found.shader = plugin / "shader";
  }
  found.usd_plugins = {(plugin / "usd").string(), (plugin / "usd_plugins").string()};
  found.sdr = plugin / "hydra" / "sdrCycles" / "resources";
  found.ocio = plugin / "colormanagement" / "config.ocio";
  for (const std::filesystem::path &candidate : {plugin / "hydra" / "path_map", plugin / "path_map"}) {
    if (found.path_map.empty() || std::filesystem::exists(candidate / "plugInfo.json")) {
      found.path_map = candidate;
    }
  }
  return found;
}

/* --self-test's stage: the left half a UsdPreviewSurface, the right half MaterialX's OpenPBR (its preview surface
 * 0.05, so a renderer without MaterialX shows), both 0.5 under a white dome of intensity 1 — 0.5 each, by physics. */
const char *SELF_TEST_STAGE = R"(#usda 1.0
(
    defaultPrim = "world"
    upAxis = "Z"
    metersPerUnit = 1
)
def Xform "world"
{
    def Mesh "preview" (prepend apiSchemas = ["MaterialBindingAPI"])
    {
        point3f[] points = [(-500,-500,0),(0,-500,0),(0,500,0),(-500,500,0)]
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0,1,2,3]
        normal3f[] normals = [(0,0,1),(0,0,1),(0,0,1),(0,0,1)] (interpolation = "vertex")
        rel material:binding = </world/grey>
    }
    def Mesh "materialx" (prepend apiSchemas = ["MaterialBindingAPI"])
    {
        point3f[] points = [(0,-500,0),(500,-500,0),(500,500,0),(0,500,0)]
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0,1,2,3]
        normal3f[] normals = [(0,0,1),(0,0,1),(0,0,1),(0,0,1)] (interpolation = "vertex")
        rel material:binding = </world/pbr>
    }
    def Material "grey"
    {
        token outputs:surface.connect = </world/grey/surface.outputs:surface>
        def Shader "surface"
        {
            uniform token info:id = "UsdPreviewSurface"
            color3f inputs:diffuseColor = (0.5, 0.5, 0.5)
            float inputs:roughness = 1
            int inputs:useSpecularWorkflow = 1
            color3f inputs:specularColor = (0, 0, 0)
            token outputs:surface
        }
    }
    def Material "pbr"
    {
        token outputs:mtlx:surface.connect = </world/pbr/open_pbr.outputs:out>
        token outputs:surface.connect = </world/pbr/preview.outputs:surface>
        def Shader "open_pbr"
        {
            uniform token info:id = "ND_open_pbr_surface_surfaceshader"
            color3f inputs:base_color = (0.5, 0.5, 0.5)
            float inputs:specular_weight = 0
            token outputs:out
        }
        def Shader "preview"
        {
            uniform token info:id = "UsdPreviewSurface"
            color3f inputs:diffuseColor = (0.05, 0.05, 0.05)
            token outputs:surface
        }
    }
    def DomeLight "sky"
    {
        float inputs:intensity = 1
    }
    def Camera "cam"
    {
        float focalLength = 50
        float horizontalAperture = 36
        float verticalAperture = 36
        float2 clippingRange = (0.1, 100)
        double3 xformOp:translate = (0, 0, 10)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
}
)";

/* A command for std::system: the program, its arguments, its output into `log`. */
string self_test_command(const vector<string> &args, const std::filesystem::path &log)
{
  string command;
  for (const string &arg : args) {
    command += "\"" + arg + "\" ";
  }
  command += "> \"" + log.string() + "\" 2>&1";
#ifdef _WIN32
  return "\"" + command + "\""; /* cmd /c strips the outer quotes */
#else
  return command;
#endif
}

/* The mean of channel 0 over columns [x0, x1) and rows [y0, y1) of an image; -1 when it cannot be read. */
float self_test_mean(const std::filesystem::path &image, const int x0, const int x1, const int y0, const int y1)
{
  std::unique_ptr<OIIO::ImageInput> in = OIIO::ImageInput::open(image.string());
  if (!in) {
    return -1.0f;
  }
  const OIIO::ImageSpec &spec = in->spec();
  std::vector<float> pixels(size_t(spec.width) * spec.height * spec.nchannels);
  if (!in->read_image(0, 0, 0, spec.nchannels, OIIO::TypeDesc::FLOAT, pixels.data())) {
    return -1.0f;
  }
  double sum = 0.0;
  int count = 0;
  for (int y = y0; y < std::min(y1, spec.height); y++) {
    for (int x = x0; x < std::min(x1, spec.width); x++) {
      sum += pixels[(size_t(y) * spec.width + x) * spec.nchannels];
      count++;
    }
  }
  return count ? float(sum / count) : -1.0f;
}

/* --self-test (USD Nodes plan 38 > F): what a render wrangler runs first on a new machine. */
int self_test(const Layout &layout)
{
  vector<string> failed;
  auto report = [&](const string &check, const bool ok, const string &detail) {
    printf("SELF_TEST %s %s %s\n", check.c_str(), ok ? "OK" : "FAIL", detail.c_str());
    fflush(stdout);
    if (!ok) {
      failed.push_back(check);
    }
  };
  report("resources", std::filesystem::exists(layout.resources), layout.resources.string());
  bool plugins = !layout.usd_plugins.empty();
  for (const string &folder : layout.usd_plugins) {
    plugins = plugins && std::filesystem::exists(folder);
  }
  report("usd-plugins", plugins, layout.usd_plugins.empty() ? "none found" : layout.usd_plugins.front());
  const size_t nodes = SdrRegistry::GetInstance().GetShaderNodeIdentifiers(TfToken("cycles")).size();
  report("shader-registry", nodes > 0, std::to_string(nodes) + " Cycles nodes");
  report("path-map", std::filesystem::exists(layout.path_map / "plugInfo.json"), layout.path_map.string());
  const char *ocio = getenv("OCIO");
  report("colour-management", ocio && std::filesystem::exists(ocio), ocio ? ocio : "OCIO not set");

  std::error_code error;
  const std::filesystem::path folder = std::filesystem::temp_directory_path(error) /
                                       ("cycles_usd_render_self_test_" + std::to_string(time_dt()).substr(0, 10));
  std::filesystem::create_directories(folder, error);
  const std::filesystem::path stage = folder / "self_test.usda";
  {
    std::ofstream file(stage);
    file << SELF_TEST_STAGE;
  }
  vector<string> devices = {"CPU"};
  for (const auto &[name, mask] : {std::pair<const char *, uint>{"CUDA", DEVICE_MASK_CUDA},
                                   std::pair<const char *, uint>{"OPTIX", DEVICE_MASK_OPTIX}})
  {
    if (!Device::available_devices(mask).empty()) {
      devices.push_back(name);
    }
  }
  for (const string &device : devices) {
    const std::filesystem::path image = folder / ("self_test_" + device + ".exr");
    const std::filesystem::path log = folder / ("self_test_" + device + ".log");
    const double started = time_dt();
    /* A process per device: a GPU that crashes or cannot load its kernels fails its own line only. */
    const int code = std::system(self_test_command({executable_path().string(), stage.string(), image.string(),
                                                     "--resolution", "32x32", "--samples", "32", "--camera",
                                                     "/world/cam", "--device", device},
                                                    log)
                                     .c_str());
    const float preview = self_test_mean(image, 2, 12, 8, 24), materialx = self_test_mean(image, 20, 30, 8, 24);
    const bool ok = code == 0 && std::abs(preview - 0.5f) < 0.05f && std::abs(materialx - 0.5f) < 0.05f;
    char detail[256];
    snprintf(detail, sizeof(detail), "UsdPreviewSurface %.3f, MaterialX %.3f (0.5 each), %.1f s%s", preview,
             materialx, time_dt() - started, code == 0 ? "" : (" - exit " + std::to_string(code)).c_str());
    report("render:" + device, ok, detail + (ok ? string() : ", log: " + log.string()));
  }
  if (failed.empty()) {
    std::filesystem::remove_all(folder, error);
    printf("SELF_TEST OK\n");
    return EXIT_WRITTEN;
  }
  string names;
  for (const string &name : failed) {
    names += (names.empty() ? "" : ", ") + name;
  }
  printf("SELF_TEST FAILED: %s\n", names.c_str());
  return EXIT_FRAME;
}

int render(const Options &o)
{
  const double started = time_dt();
#ifdef WITH_OPENVDB
  /* OpenVDB's grid types must be registered before reading VDB files (Blender does this at startup; the delegate as
   * a plugin inherits it, this program does not): without it every volume fails to load. */
  openvdb::initialize();
#endif
  if (const char *level = getenv("CYCLES_USD_RENDER_LOG")) {
    log_level_set(level); /* Cycles' own log: "info", "debug" … */
  }
  const Layout layout = find_layout();
  path_init(layout.resources.string());
  /* Cycles' OSL shaders when they are not in the resources: without them OSL has none of Cycles' nodes. Only the
   * shader folder: an install root's lib/ would be taken for precompiled GPU kernels. */
  if (!getenv("CYCLES_SHADER_PATH") && !layout.shader.empty() && std::filesystem::exists(layout.shader)) {
    set_env("CYCLES_SHADER_PATH", layout.shader.string());
  }
  if (!getenv("OCIO") && std::filesystem::exists(layout.ocio)) {
    /* Blender's colour management (sRGB, Linear Rec.709, AgX …): texture colour spaces resolve as in Blender. */
    set_env("OCIO", layout.ocio.string());
  }
  PlugRegistry::GetInstance().RegisterPlugins(layout.usd_plugins);
  /* Cycles' shader registry (Sdr, hydra/registry.h): the delegate is linked in, its plugin folder not registered. */
  if (std::filesystem::exists(layout.sdr)) {
    PlugRegistry::GetInstance().RegisterPlugins(layout.sdr.string());
  }
  /* Path maps and ${NAME} in every asset path (USD Nodes plan 38 > E): our resolver, chosen before USD makes one. */
  set_env(path_map::ENV, path_map::format(o.path_map));
  if (std::filesystem::exists(layout.path_map / "plugInfo.json")) {
    PlugRegistry::GetInstance().RegisterPlugins(layout.path_map.string());
    ArSetPreferredResolver("CyclesPathMapResolver");
  }
  else if (!o.path_map.empty()) {
    fail("--path-map: the path-map resolver is not installed (" + layout.path_map.string() + ")", EXIT_USAGE);
  }
  if (!o.search_paths.empty()) {
    ArDefaultResolver::SetDefaultSearchPath(std::vector<std::string>(o.search_paths.begin(), o.search_paths.end()));
  }
  if (o.shaders) {
    print_shaders();
    return 0;
  }
  if (o.self_test) {
    return self_test(layout);
  }
  const bool display_image = is_display_image(o.image);
  DisplayImage display = o.display;
  if (display_image) {
    if (const string problem = display.prepare(); !problem.empty()) {
      fail(problem, EXIT_USAGE);
    }
  }

  const UsdStageRefPtr stage = UsdStage::Open(o.usd);
  if (!stage) {
    fail("cannot open " + o.usd, EXIT_STAGE);
  }
  const UsdRenderSettings settings = UsdRenderSettings::GetStageRenderSettings(stage);
  vector<double> frames = o.frames;
  if (frames.empty()) {
    frames.push_back(stage->HasAuthoredTimeCodeRange() ? stage->GetStartTimeCode() : 1.0);
  }

  SessionParams session_params;
  session_params.background = true;
  session_params.device = choose_device(o.device);
  session_params.threads = o.threads;
  session_params.samples = o.samples > 0 ? o.samples : 64;
  /* The whole frame in one buffer, as cycles_standalone: tiling (frames above 2048²) writes the tiles to disk for a
   * full-buffer callback this app does not have, and the frame was rendered, then not written (USD Nodes plan 37 >
   * A4: 4K failed). */
  session_params.use_auto_tile = false;
  SceneParams scene_params;
  /* Textures: tiled, mipmapped .tx files load only the tiles and mip levels the render needs. "auto" (default) makes
   * missing ones once, into a cache folder (not next to the textures); the stage's cycles:texture_cache and
   * cycles:texture_limit apply unless given here. */
  auto stage_setting = [&](const char *name) -> VtValue {
    VtValue value;
    if (settings) {
      const UsdAttribute attribute = settings.GetPrim().GetAttribute(TfToken(name));
      if (attribute && attribute.HasAuthoredValue()) {
        attribute.Get(&value);
      }
    }
    return value;
  };
  string texture_cache = o.texture_cache;
  if (texture_cache.empty()) {
    const VtValue value = stage_setting("cycles:texture_cache");
    texture_cache = value.IsHolding<TfToken>() ? value.UncheckedGet<TfToken>().GetString() :
                    value.IsHolding<std::string>() ? value.UncheckedGet<std::string>() :
                                                     "auto";
  }
  if (texture_cache != "off" && texture_cache != "on" && texture_cache != "auto") {
    fail("--texture-cache must be off, on or auto", EXIT_USAGE);
  }
  scene_params.use_texture_cache = texture_cache != "off";
  scene_params.auto_texture_cache = texture_cache == "auto";
  scene_params.texture_cache_path = o.texture_cache_path;
  if (scene_params.texture_cache_path.empty()) {
#ifdef _WIN32
    const char *home = getenv("LOCALAPPDATA");
    scene_params.texture_cache_path = (std::filesystem::path(home ? home : ".") / "cycles_usd_render" / "tx").string();
#else
    const char *home = getenv("XDG_CACHE_HOME");
    scene_params.texture_cache_path = home ? string(home) + "/cycles_usd_render/tx" :
                                             string(getenv("HOME") ? getenv("HOME") : "/tmp") +
                                                 "/.cache/cycles_usd_render/tx";
#endif
  }
  if (scene_params.auto_texture_cache) {
    std::error_code error;
    std::filesystem::create_directories(scene_params.texture_cache_path, error);
  }
  int texture_limit = o.texture_limit;
  if (texture_limit < 0) {
    const VtValue value = stage_setting("cycles:texture_limit");
    texture_limit = value.IsHolding<int>() ? value.UncheckedGet<int>() : 0;
  }
  scene_params.texture_limit = std::max(0, texture_limit);
  scene_params.texture_resolution = 1.0f;
  /* The shading system is fixed when the scene is made, before the delegate reads the stage's settings (it only
   * warns that cycles:shading_system applies to a new render). OSL runs on the CPU. */
  if (VtValue::Cast<bool>(stage_setting("cycles:shading_system")).GetWithDefault(false)) {
    if (session_params.device.type != DEVICE_CPU) {
      fail("cycles:shading_system (OSL) needs --device CPU", EXIT_USAGE);
    }
    scene_params.shadingsystem = SHADINGSYSTEM_OSL;
  }

  /* Static BVH by default, sequences too: Embree's medium / high build quality traces faster than the dynamic one's
   * low quality (M: ~20 %, L: ~8 % a frame with the rebuild). A static BVH bakes single-user transforms into the
   * geometry; the delegate restores it when the object moves (hdcycles-blender patch 0015). --bvh dynamic: refits
   * instead, for scenes where most objects move. */
  const bool dynamic = o.bvh == "dynamic";
  scene_params.bvh_type = dynamic ? BVH_TYPE_DYNAMIC : BVH_TYPE_STATIC;
  unique_ptr<Session> session = make_unique<Session>(session_params, scene_params);
  Scene *scene = session->scene.get();

  HdRenderSettingsMap settings_map;
  settings_map.insert(std::make_pair(HdCyclesRenderSettingsTokens->stageMetersPerUnit,
                                     VtValue(UsdGeomGetStageMetersPerUnit(stage))));
  HdCyclesDelegate delegate(settings_map, session.get(), true);
  /* Nothing renders while Hydra syncs here: rprims fill their geometry in parallel (HdCyclesSession). */
  static_cast<HdCyclesSession *>(delegate.GetRenderParam())->SetExclusiveSync(true);
  /* Blender's Z pass is in metres (the Blender runner's too), not in stage units. */
  static_cast<HdCyclesSession *>(delegate.GetRenderParam())->SetDepthInMetres(true);
  /* Blender's defaults for what the stage does not set (Cycles' own differ: 7 bounces of every kind, no glossy
   * filter, no adaptive sampling), so a stage renders as it would in Blender: a volume with Cycles' 7 volume bounces
   * rendered ~10 % lighter than with Blender's 0. --cycles-defaults keeps Cycles'. */
  if (!o.cycles_defaults) {
    const std::pair<const char *, VtValue> blender_defaults[] = {
        {"cycles:integrator:max_bounce", VtValue(12)},
        {"cycles:integrator:max_diffuse_bounce", VtValue(4)},
        {"cycles:integrator:max_glossy_bounce", VtValue(4)},
        {"cycles:integrator:max_transmission_bounce", VtValue(12)},
        {"cycles:integrator:max_volume_bounce", VtValue(0)},
        {"cycles:integrator:transparent_max_bounce", VtValue(8)},
        {"cycles:integrator:sample_clamp_indirect", VtValue(10.0f)},
        {"cycles:integrator:filter_glossy", VtValue(1.0f)},
        {"cycles:integrator:use_adaptive_sampling", VtValue(true)},
        {"cycles:integrator:adaptive_threshold", VtValue(0.01f)},
        /* A dome that does not say renderlightgeo is seen by the camera, as Blender's World (patch 0027). */
        {"cycles:background:camera_visible_default", VtValue(true)},
        /* Volumes without a material: Blender's Principled Volume (Karma's scatter white). */
        {"cycles:volume:default_color", VtValue(0.5f)},
    };
    for (const auto &[name, value] : blender_defaults) {
      delegate.SetRenderSetting(TfToken(name), value);
    }
  }
  /* The stage's cycles:* settings (USD Nodes' Cycles Render Settings node) win over --samples, as in Blender. */
  if (settings) {
    for (const UsdAttribute &attribute : settings.GetPrim().GetAttributes()) {
      VtValue value;
      if (TfStringStartsWith(attribute.GetName().GetString(), "cycles:") && attribute.HasAuthoredValue() &&
          attribute.Get(&value))
      {
        delegate.SetRenderSetting(attribute.GetName(), value);
      }
    }
  }
  session_params.samples = session->params.samples;

  /* Passes: the stage's RenderVars (USD Nodes' Render Settings), through the delegate's AOV mapping (patch 0004) — a
   * Blender-style multilayer EXR; without them the beauty as plain RGBA. */
  vector<Layer> layers;
  bool multilayer = false;
  vector<StageVar> aovs = stage_vars(stage, settings);
  vector<ProductSpec> products = o.products ? stage_products(stage, settings) : vector<ProductSpec>();
  for (ProductSpec &product : products) {
    product.name = path_map::apply(o.path_map, product.name);
  }
  if (o.products && products.empty()) {
    fail("--products: the stage's render settings have no RenderProduct with a productName", EXIT_USAGE);
  }
  for (const ProductSpec &product : products) {
    if (!string_endswith(string_to_lower(product.name), ".exr")) {
      fail("--products writes .exr images: " + product.name, EXIT_USAGE);
    }
  }
  const bool beauty_only = aovs.empty() || (aovs.size() == 1 && aovs[0].aov == "color");
  /* A PNG / JPEG image is the beauty only, as Blender saves one; the passes are still rendered when products write
   * them (USD Nodes plan 37 > C4: they lost every AOV). */
  const bool passes = !beauty_only && (!display_image || !products.empty());
  if (display_image && !beauty_only && products.empty()) {
    printf("CYCLES_USD_RENDER_NOTE the passes need an .exr image: %s gets the beauty only\n", o.image.c_str());
  }
  if (!passes) {
    Pass *pass = scene->create_node<Pass>();
    pass->set_name(ustring("combined"));
    pass->set_type(PASS_COMBINED);
    layers.push_back({"combined", "Combined", "RGBA"});
  }
  else {
    if (std::none_of(aovs.begin(), aovs.end(), [](const StageVar &var) { return var.aov == "color"; })) {
      aovs.insert(aovs.begin(), {"color", "", TfToken(), false});
    }
    HdRenderPassAovBindingVector bindings;
    for (const StageVar &var : aovs) {
      const string &aov = var.aov;
      Layer layer{aov, "", "", ""};
      if (const auto known = kLayers.find(aov); var.source.empty() && known != kLayers.end()) {
        layer.exr = known->second.pass;
        layer.channels = known->second.channels;
        if (layer.exr == "Depth") {
          layer.scale = float(UsdGeomGetStageMetersPerUnit(stage));
        }
      }
      else if (var.source.empty() && string_startswith(aov, "lightgroup_")) {
        layer.exr = "Combined_" + aov.substr(strlen("lightgroup_"));
        layer.channels = "RGBA";
      }
      else if (var.source.empty() && string_startswith(aov, "Crypto")) {
        layer.exr = aov;
        layer.channels = "rgba"; /* Cryptomatte's convention, as Blender writes it */
      }
      else {
        /* Karma's standard light path expressions are Cycles' passes holding the same light (session.cpp); a shader AOV
         * or primvar is black where no material or geometry has it. */
        const PassType type = var.type == "lpe" ? HdCyclesSession::GetPassType(TfToken("lpe:" + var.source)) :
                                                  (var.value ? PASS_AOV_VALUE : PASS_AOV_COLOR);
        if (type == PASS_NONE || string_startswith(var.source, "ray:") || var.source == "alpha") {
          printf("CYCLES_USD_RENDER_NOTE no Cycles pass for AOV '%s'\n", var.source.c_str());
          continue;
        }
        const int components = Pass::get_info(type).num_components;
        layer.exr = var.type == "raw" || var.type.IsEmpty() ? var.source : aov;
        if (std::any_of(layers.begin(), layers.end(), [&](const Layer &other) { return other.exr == layer.exr; })) {
          layer.exr = aov; /* two vars of one source: each its own channels (they had one name, USD Nodes plan 37 > C9) */
        }
        layer.channels = components == 1 ? "X" : (components == 3 ? "RGB" : "RGBA");
      }
      HdRenderPassAovBinding binding;
      binding.aovName = TfToken(aov);
      if (!var.source.empty()) {
        binding.aovSettings[TfToken("sourceName")] = VtValue(var.source);
        binding.aovSettings[TfToken("sourceType")] = VtValue(var.type);
        binding.aovSettings[TfToken("dataType")] = VtValue(TfToken(var.value ? "float" : "color3f"));
      }
      bindings.push_back(binding);
      layers.push_back(layer);
    }
    HdCyclesSession *const render_param = static_cast<HdCyclesSession *>(delegate.GetRenderParam());
    if (render_param->SyncAovBindings(bindings)) {
      render_param->UpdateDefaultSurface(); /* it writes the ID and primvar AOVs too */
    }
    for (Layer &layer : layers) {
      layer.cycles_pass = render_param->GetPassName(TfToken(layer.pass));
    }
    multilayer = true;
    if (!o.image.empty() && !display_image && !string_endswith(string_to_lower(o.image), ".exr")) {
      fail("the render settings ask for passes: the image must be .exr (a multilayer EXR)", EXIT_USAGE);
    }
  }
  /* Motion blur follows the render settings (UsdRender's disableMotionBlur) and the camera's shutter. */
  if (settings) {
    bool disable = false;
    settings.GetDisableMotionBlurAttr().Get(&disable);
    delegate.SetRenderSetting(HdCyclesRenderSettingsTokens->disableMotionBlur, VtValue(disable));
  }

  int width = o.width, height = o.height;
  if ((width <= 0 || height <= 0) && settings) {
    GfVec2i resolution(1280, 720);
    settings.GetResolutionAttr().Get(&resolution);
    width = resolution[0];
    height = resolution[1];
  }
  if (width <= 0 || height <= 0) {
    width = 1280;
    height = 720;
  }

  const unique_ptr<HdRenderIndex> render_index(HdRenderIndex::New(&delegate, {}));
  /* USD's standard chain (native and point instancing, draw modes, flattening), then the renderer's scene index
   * plugins, resolved material bindings and implicit shapes as meshes (the delegate draws meshes only). */
  UsdImagingCreateSceneIndicesInfo create_info;
  const UsdImagingSceneIndices scene_indices = UsdImagingCreateSceneIndices(create_info);
  UsdImagingStageSceneIndexRefPtr stage_index = scene_indices.stageSceneIndex;
  if (scene_indices.postInstancingNoticeBatchingSceneIndex) {
    /* Pass every change on at once: a frame's time change must reach the render index before it syncs. */
    scene_indices.postInstancingNoticeBatchingSceneIndex->SetBatchingEnabled(false);
  }
  HdSceneIndexBaseRefPtr filtered = scene_indices.finalSceneIndex;
  /* The delegate's scene indices (light linking, render passes, procedurals, ...), which the Hydra plugin registers
   * in hosts: this program links the delegate, not the plugin. The last is the resync scene index, which also
   * resolves velocities / accelerations into motion over the shutter, at the stage's frame rate. */
  HdCyclesRegisterSceneIndices();
  filtered = HdSceneIndexPluginRegistry::GetInstance().AppendSceneIndicesForRenderer("Cycles", filtered);
  if (const HdCyclesResyncSceneIndexRefPtr resync = TfDynamic_cast<HdCyclesResyncSceneIndexRefPtr>(filtered)) {
    resync->SetTimeCodesPerSecond(stage->GetTimeCodesPerSecond());
  }
  else {
    fail("the Cycles scene indices are missing (HdCyclesRegisterSceneIndices)");
  }
  filtered = HdSiExtComputationPrimvarPruningSceneIndex::New(filtered);
  filtered = UsdImagingMaterialBindingsResolvingSceneIndex::New(filtered, nullptr);
  const HdSceneIndexBaseRefPtr shapes = filtered;
  {
    const HdDataSourceBaseHandle to_mesh = HdRetainedTypedSampledDataSource<TfToken>::New(
        HdsiImplicitSurfaceSceneIndexTokens->toMesh);
    filtered = HdsiImplicitSurfaceSceneIndex::New(
        filtered,
        HdRetainedContainerDataSource::New(HdPrimTypeTokens->sphere,
                                           to_mesh,
                                           HdPrimTypeTokens->cube,
                                           to_mesh,
                                           HdPrimTypeTokens->cone,
                                           to_mesh,
                                           HdPrimTypeTokens->cylinder,
                                           to_mesh,
                                           HdPrimTypeTokens->capsule,
                                           to_mesh,
                                           HdPrimTypeTokens->plane,
                                           to_mesh));
  }
  filtered = CubeNormalsSceneIndex::New(filtered, shapes);

  const SdfPath root = SdfPath::AbsoluteRootPath();
  const SdfPath task_path("/_cyclesUsdRender/tags");
  HdRprimCollection collection(HdTokens->geometry, HdReprSelector(HdReprTokens->smoothHull));
  collection.SetRootPath(root);
  const TfTokenVector render_tags = {HdRenderTagTokens->geometry, HdRenderTagTokens->render};
  HdContainerDataSourceHandle task_source =
      HdLegacyTaskSchema::Builder()
          .SetFactory(HdRetainedTypedSampledDataSource<HdLegacyTaskFactorySharedPtr>::New(
              HdMakeLegacyTaskFactory<TagsTask>()))
          .SetCollection(HdRetainedTypedSampledDataSource<HdRprimCollection>::New(collection))
          .SetRenderTags(HdRetainedTypedSampledDataSource<TfTokenVector>::New(render_tags))
          .Build();
  HdRetainedSceneIndexRefPtr task_index = HdRetainedSceneIndex::New();
  task_index->AddPrims({{task_path,
                         HdPrimTypeTokens->task,
                         HdRetainedContainerDataSource::New(HdLegacyTaskSchema::GetSchemaToken(),
                                                            task_source)}});
  HdMergingSceneIndexRefPtr merging = HdMergingSceneIndex::New();
  merging->AddInputScene(filtered, root);
  merging->AddInputScene(task_index, root);
  render_index->InsertSceneIndex(merging, root, false);
  /* The stage last, as USD's imaging engine does: scene indices that keep state from the prims added (light linking,
   * render passes, geometry lights) are in the chain when the stage's prims arrive. */
  unique_ptr<HdCyclesStageScene> embedded_scene;
  if (o.embedded) {
    /* A test of the embedded delegate (USD Nodes ADR 0087 › F2, as Blender's Cycles renders USD proxies): this
     * program's render index gets the cameras and render settings only, HdCyclesStageScene the whole stage into the
     * same session, embedded — this program keeps the world (its dome lights) and the settings, as Blender does. */
    UsdStagePopulationMask mask;
    for (const UsdPrim &prim : stage->Traverse()) {
      if (prim.IsA<UsdGeomCamera>() || prim.IsA<UsdRenderSettingsBase>() || prim.IsA<UsdRenderVar>() ||
          prim.IsA<UsdLuxDomeLight>() || prim.IsA<UsdLuxDomeLight_1>())
      {
        mask.Add(prim.GetPath());
      }
    }
    stage_index->SetStage(UsdStage::OpenMasked(stage->GetRootLayer(), mask));
    embedded_scene = make_unique<HdCyclesStageScene>(session.get(), stage);
  }
  else {
    stage_index->SetStage(stage);
  }
  stage_index->SetTime(UsdTimeCode(frames.front()));

  HdTaskContext task_context;
  HdTaskSharedPtrVector tasks;
  if (const HdTaskSharedPtr &task = render_index->GetTask(task_path)) {
    tasks.push_back(task);
  }
  const SdfPath camera_path = choose_camera(stage, settings, o.camera);
  /* The camera's shutter as render settings, as husk sends it: the delegate turns motion blur on for an open shutter
   * when its settings change, which is before the camera's first sync. */
  if (const UsdGeomCamera camera{stage->GetPrimAtPath(camera_path)}) {
    double open = 0.0, close = 0.0;
    camera.GetShutterOpenAttr().Get(&open);
    camera.GetShutterCloseAttr().Get(&close);
    delegate.SetRenderSetting(HdCyclesRenderSettingsTokens->shutterOpen, VtValue(open));
    delegate.SetRenderSetting(HdCyclesRenderSettingsTokens->shutterClose, VtValue(close));
  }

  BufferParams buffer_params;
  buffer_params.width = buffer_params.full_width = width;
  buffer_params.height = buffer_params.full_height = height;
  printf("CYCLES_USD_RENDER_TIME load %.3f\n", time_dt() - started);
  fflush(stdout);

  /* The render settings' aspectRatioConformPolicy, as husk gives it to the delegate (USD's default, expandAperture,
   * is CameraUtilFit). */
  CameraUtilConformWindowPolicy window_policy = CameraUtilFit;
  if (settings) {
    TfToken policy;
    if (settings.GetAspectRatioConformPolicyAttr().Get(&policy) && !policy.IsEmpty()) {
      window_policy = HdUtils::ToConformWindowPolicy(policy);
    }
  }

  /* Ctrl+C / a farm manager's stop: the frame in flight is cancelled through the session's own checks. Progress for
   * farm managers: ALF_PROGRESS of the whole job (Tractor's and Deadline's husk handlers read it), each percent once. */
  catch_interrupts();
  Progress &progress = session->progress;
  progress.set_cancel_callback([&progress] {
    if (interrupted) {
      progress.set_cancel("interrupted");
    }
  });
  std::atomic<size_t> frame_index = 0;
  int shown_percent = -1; /* by one thread at a time: the reporter while a frame renders, else this one */
  const auto report_progress = [&](const double frame_done) {
    const int percent = int(100.0 * (double(frame_index) + std::clamp(frame_done, 0.0, 1.0)) / frames.size());
    if (percent > shown_percent) {
      shown_percent = percent;
      printf("ALF_PROGRESS %d%%\n", percent);
      fflush(stdout);
    }
  };

  for (const double &frame : frames) {
    frame_index = &frame - frames.data();
    if (interrupted) {
      fail("interrupted before frame " + frame_text(frame, 0), EXIT_INTERRUPT);
    }
    const double frame_started = time_dt();
    if (o.skip_existing && !o.prepare_textures && frame_written(o, products, frame)) {
      printf("CYCLES_USD_RENDER_SKIP frame %g (%s exists)\n",
             frame,
             o.image.empty() ? "every product" : frame_path(o.image, frame).c_str());
      fflush(stdout);
      continue;
    }
    stage_index->SetTime(UsdTimeCode(frame));
    stage_index->ApplyPendingUpdates();
    /* SyncAll syncs the dirty prims of the collections enqueued since the last sync, then forgets them (a render
     * task enqueues its collection every frame): enqueue it every frame, or later frames sync nothing. */
    render_index->EnqueueCollectionToSync(collection);
    render_index->SyncAll(&tasks, &task_context);
    delegate.CommitResources(&render_index->GetChangeTracker());
    if (embedded_scene) {
      const thread_scoped_lock lock(scene->mutex); /* as the host's sync holds it */
      embedded_scene->sync(frame);
    }

    const HdCyclesCamera *camera = dynamic_cast<const HdCyclesCamera *>(
        render_index->GetSprim(HdPrimTypeTokens->camera, camera_path));
    if (!camera) {
      fail("no camera " + camera_path.GetString(), EXIT_USAGE);
    }
    scene->camera->set_full_width(width);
    scene->camera->set_full_height(height);
    camera->ApplyCameraSettings(delegate.GetRenderParam(), scene->camera, window_policy);
    HdCyclesCamera::ApplyDicingCamera(
        delegate.GetRenderParam(), render_index.get(), 0.0f, camera, window_policy);
    const double synced = time_dt() - frame_started;

    if (o.prepare_textures) {
      /* Load every texture once (Cycles makes the missing .tx files then) on a tiny image; write nothing. */
      BufferParams tiny;
      tiny.width = tiny.full_width = tiny.height = tiny.full_height = 8;
      SessionParams one = session_params;
      one.samples = 1;
      session->set_output_driver(nullptr);
      session->reset(one, tiny);
      session->start();
      session->wait();
      printf("CYCLES_USD_RENDER_PREPARED textures in %.3f s\n", time_dt() - frame_started);
      fflush(stdout);
      return 0;
    }

    /* Cryptomatte manifests: object / material / asset names → ids, as Blender stores them in the EXR header. */
    vector<std::pair<string, string>> meta;
    const std::pair<const char *, int> crypto_types[] = {{"CryptoObject", 0}, {"CryptoMaterial", 1}, {"CryptoAsset", 2}};
    for (const auto &[prefix, kind] : crypto_types) {
      if (std::none_of(layers.begin(), layers.end(),
                       [prefix](const Layer &layer) { return string_startswith(layer.pass, prefix); }))
      {
        continue;
      }
      const string layer = string(kViewLayer) + "." + prefix;
      const string manifest = kind == 0 ? scene->object_manager->get_cryptomatte_objects(scene) :
                              kind == 1 ? scene->shader_manager->get_cryptomatte_materials(scene) :
                                          scene->object_manager->get_cryptomatte_assets(scene);
      meta.emplace_back(cryptomatte_key(layer, "name"), layer);
      meta.emplace_back(cryptomatte_key(layer, "hash"), "MurmurHash3_32");
      meta.emplace_back(cryptomatte_key(layer, "conversion"), "uint32_to_float32");
      meta.emplace_back(cryptomatte_key(layer, "manifest"), manifest);
    }

    const string image = o.image.empty() ? "" : frame_path(o.image, frame);
    vector<string> written_files;
    vector<unique_ptr<LayerOutputDriver>> drivers;
    if (!image.empty() && display_image) {
      /* The beauty alone, whatever else the products write. */
      const auto beauty = std::find_if(
          layers.begin(), layers.end(), [](const Layer &layer) { return layer.exr == "Combined"; });
      drivers.push_back(make_unique<LayerOutputDriver>(
          image, vector<Layer>{beauty != layers.end() ? *beauty : layers.front()}, false, meta, &display));
      written_files.push_back(image);
    }
    else if (!image.empty()) {
      drivers.push_back(make_unique<LayerOutputDriver>(image, layers, multilayer, meta, nullptr));
      written_files.push_back(image);
    }
    /* --products (USD Nodes plan 33 > H2): each product its own file, with its own RenderVars, from this render. */
    for (const ProductSpec &product : products) {
      vector<Layer> product_layers;
      for (const string &aov : product.aovs) {
        const auto found = std::find_if(layers.begin(), layers.end(), [&](const Layer &layer) {
          return layer.pass == aov || (aov == "color" && layer.pass == "combined");
        });
        if (found != layers.end()) {
          product_layers.push_back(*found);
        }
      }
      if (product_layers.empty()) {
        /* A product left out would leave the frame "written" without its file (USD Nodes plan 37 > C5). */
        string vars;
        for (const string &aov : product.aovs) {
          vars += (vars.empty() ? "" : ", ") + aov;
        }
        fail("product " + product.name + " has no pass this render has (its RenderVars: " +
             (vars.empty() ? string("none") : vars) + ")",
             EXIT_USAGE);
      }
      const bool beauty_only = product_layers.size() == 1 && product_layers[0].exr == "Combined";
      const string path = expand_product_name(product.name, frame);
      drivers.push_back(make_unique<LayerOutputDriver>(path, product_layers, !beauty_only, meta, nullptr));
      written_files.push_back(path);
    }
    auto driver = make_unique<MultiOutputDriver>(std::move(drivers));
    const MultiOutputDriver *writer = driver.get();
    session->set_output_driver(std::move(driver));
    if (o.stats) {
      scene->enable_update_stats();
    }
    session->reset(session_params, buffer_params);
    /* A background session calls no progress callback: the share of the frame is read twice a second meanwhile. */
    std::atomic<bool> rendering = true;
    std::thread reporter([&] {
      while (rendering) {
        report_progress(progress.get_progress());
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
      }
    });
    session->start();
    session->wait();
    rendering = false;
    reporter.join();
    if (o.stats && scene->update_stats) {
      printf("CYCLES_USD_RENDER_STATS frame %g\n%s\n", frame, scene->update_stats->full_report().c_str());
      scene->update_stats->clear();
    }
    /* Why a frame has no image says more than that it has none: the interruption, then a cancel or an error. */
    if (interrupted) {
      fail("interrupted in frame " + frame_text(frame, 0), EXIT_INTERRUPT);
    }
    if (session->progress.get_cancel()) {
      fail("render cancelled: " + session->progress.get_cancel_message());
    }
    if (!session->progress.get_error_message().empty()) {
      const string error = session->progress.get_error_message();
      fail(error, string_to_lower(error).find("out of memory") != string::npos ? EXIT_DEVICE : EXIT_FRAME);
    }
    if (!writer->written()) {
      string files;
      for (const string &file : written_files) {
        files += (files.empty() ? "" : ", ") + file;
      }
      fail("an image was not written: " + files);
    }
    printf("CYCLES_USD_RENDER_TIME frame %g %.3f %.3f %ld\n",
           frame,
           synced,
           time_dt() - frame_started,
           peak_mb());
    /* The objects instance arrays placed (USD Nodes ADR 0082 › E1), for tests and benchmarks. */
    if (const InstanceExpansion *expansion = InstanceExpansion::find(session->scene.get())) {
      printf(
          "CYCLES_USD_RENDER_INSTANCES placed %zu nested %zu (%zu instances) in %zu structures\n",
          expansion->num_placements(),
          expansion->num_nested(),
          expansion->num_nested_placements(),
          expansion->num_nested_structures());
    }
    printf("CYCLES_USD_RENDER_MEMORY frame %g device_mb %zu device_peak_mb %zu\n",
           frame,
           session->device->stats.mem_used >> 20,
           session->device->stats.mem_peak >> 20);
    for (const string &file : written_files) {
      printf("CYCLES_USD_RENDER_OK %s\n", file.c_str());
    }
    /* A written frame is its whole share: Cycles' own progress stops short of it (the last samples, the write). */
    report_progress(1.0);
    fflush(stdout);
  }
  /* Destroyed in reverse order: the render index (its prims leave the scene), the delegate, then the session. */
  return 0;
}

}  // namespace

HDCYCLES_NAMESPACE_CLOSE_SCOPE

int main(int argc, const char **argv)
{
  return HD_CYCLES_NS::render(HD_CYCLES_NS::parse(argc, argv));
}
