/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "scene/instance.h"
#include "bvh/params.h"
#include "device/device.h"
#include "scene/devicescene.h"
#include "scene/geometry.h"
#include "scene/hair.h"
#include "scene/integrator.h"
#include "scene/object.h"
#include "scene/pointcloud.h"
#include "scene/scene.h"
#include "scene/shader.h"

#include "util/hash.h"
#include "util/set.h"
#include "util/progress.h"
#include "util/string.h"
#include "util/tbb.h"

#include <algorithm>
#include <limits>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <unordered_set>

#ifdef WITH_EMBREE
#  include <embree4/rtcore_config.h>
#endif

CCL_NAMESPACE_BEGIN

namespace {

/* Deeper trees are a mistake of the application (a group placing itself): stop there. */
constexpr size_t kMaxDepth = 16;

bool same_attributes(const vector<ParamValue> &a, const vector<ParamValue> &b)
{
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); i++) {
    if (a[i].name() != b[i].name() || a[i].type() != b[i].type() || a[i].nvalues() != b[i].nvalues() ||
        std::memcmp(a[i].data(), b[i].data(), a[i].datasize()) != 0)
    {
      return false;
    }
  }
  return true;
}

/* Key `step` of `num_steps` (spread over the shutter) of a motion with `keys` keys: the key itself when the counts
 * agree, else the motion interpolated at that key's time, as the kernel interpolates it — keys were paired by index,
 * which puts a level of 3 steps' middle key against another level's last (USD Nodes plan 37 > D9). */
Transform key_at(const Transform *keys, const size_t count, const size_t step, const size_t num_steps)
{
  if (count == num_steps || count <= 1 || num_steps <= 1) {
    return keys[std::min(step, count - 1)];
  }
  vector<DecomposedTransform> decomposed(count);
  transform_motion_decompose(decomposed.data(), keys, count);
  Transform tfm;
  transform_motion_array_interpolate(&tfm, decomposed.data(), count, float(step) / float(num_steps - 1));
  return tfm;
}

/* An element's transform at motion step `step` of `num_steps`: a level without motion has one step for all. */
Transform element_transform(const InstanceArray *array,
                            const size_t step,
                            const size_t element,
                            const size_t num_steps)
{
  const size_t count = array->steps.size();
  if (count == num_steps || count <= 1) {
    return array->steps[std::min(step, count - 1)][element];
  }
  vector<Transform> keys(count);
  for (size_t s = 0; s < count; s++) {
    keys[s] = array->steps[s][element];
  }
  return key_at(keys.data(), count, step, num_steps);
}

/* InstanceArray::placement_key: two hashes over the transforms' words, each of 64 bits. */
void hash_placements(InstanceArray &array)
{
  uint64_t a = 0x9E3779B97F4A7C15ull, b = 0xC2B2AE3D27D4EB4Full;
  const auto add = [&](const uint64_t word) {
    a = (a ^ word) * 0xFF51AFD7ED558CCDull;
    a ^= a >> 32;
    b = (((b << 31) | (b >> 33)) + word) * 0x9FB21C651E98DF25ull;
    b ^= b >> 29;
  };
  add(array.steps.size());
  for (const vector<Transform> &step : array.steps) {
    add(step.size());
    for (const Transform &tfm : step) {
      uint64_t words[sizeof(Transform) / sizeof(uint64_t)];
      std::memcpy(words, &tfm, sizeof(words));
      for (const uint64_t word : words) {
        add(word);
      }
    }
  }
  array.placement_key[0] = a;
  array.placement_key[1] = b;
}

struct ChainKeyHash {
  size_t operator()(const std::pair<uint64_t, uint64_t> &key) const
  {
    return size_t(key.first);
  }
};

}  // namespace

bool InstanceAsset::is_traceable() const
{
  return std::any_of(
      objects.begin(), objects.end(), [](const Object *object) { return object->is_traceable(); });
}

BoundBox InstanceAsset::bounds() const
{
  BoundBox all = BoundBox::empty;
  for (const Object *object : objects) {
    if (object->is_traceable()) {
      all.grow(object->bounds);
    }
  }
  return all;
}

uint InstanceAsset::visibility_for_tracing() const
{
  uint visibility = 0;
  for (const Object *object : objects) {
    if (object->is_traceable()) {
      visibility |= object->visibility_for_tracing();
    }
  }
  return visibility;
}

NODE_DEFINE(InstanceExpansion)
{
  NodeType *type = NodeType::add(
      "instance_expansion", create, NodeType::NONE, Procedural::get_node_base_type());
  return type;
}

InstanceExpansion::InstanceExpansion() : Procedural(get_node_type()) {}

/* The placed objects belong to the scene, which deletes them after its procedurals. */
InstanceExpansion::~InstanceExpansion() = default;

InstanceExpansion *InstanceExpansion::find(Scene *scene)
{
  for (Procedural *procedural : scene->procedurals) {
    if (procedural->type == get_node_type()) {
      return static_cast<InstanceExpansion *>(procedural);
    }
  }
  return nullptr;
}

size_t InstanceExpansion::num_placements() const
{
  size_t count = 0;
  for (const auto &[array, objects] : placed_) {
    count += objects.size();
  }
  return count;
}

size_t InstanceExpansion::num_nested() const
{
  size_t count = 0;
  for (const auto &[array, objects] : placed_) {
    for (const Object *object : objects) {
      count += object->instance_root != nullptr;
    }
  }
  return count;
}

size_t InstanceExpansion::num_nested_placements() const
{
  size_t count = 0;
  for (const auto &[array, objects] : placed_) {
    for (const Object *object : objects) {
      if (object->instance_root) {
        count += array->size() * placements_per_element(array);
      }
    }
  }
  return count;
}

size_t InstanceExpansion::num_nested_structures() const
{
  size_t count = num_nested();
  for (const unique_ptr<InstanceAsset> &asset : assets_) {
    count -= asset->objects.size() - 1;
  }
  return count;
}

InstanceExpansion *InstanceExpansion::get(Scene *scene)
{
  if (InstanceExpansion *expansion = find(scene)) {
    return expansion;
  }
  unique_ptr<InstanceExpansion> node = make_unique<InstanceExpansion>();
  InstanceExpansion *expansion = node.get();
  node->set_owner(scene);
  scene->procedurals.push_back(std::move(node));
  scene->procedural_manager->tag_update();
  return expansion;
}

InstanceArray *InstanceExpansion::create_array()
{
  arrays_.push_back(make_unique<InstanceArray>());
  return arrays_.back().get();
}

InstanceGroup *InstanceExpansion::create_group()
{
  groups_.push_back(make_unique<InstanceGroup>());
  return groups_.back().get();
}

void InstanceExpansion::delete_array(Scene *scene, InstanceArray *array)
{
  if (const auto it = placed_.find(array); it != placed_.end()) {
    scene->delete_nodes(std::set<Object *>(it->second.begin(), it->second.end()), scene);
    placed_.erase(it);
  }
  arrays_.erase(std::remove_if(arrays_.begin(),
                               arrays_.end(),
                               [array](const unique_ptr<InstanceArray> &a) { return a.get() == array; }),
                arrays_.end());
  tag_update(scene);
}

void InstanceExpansion::delete_group(Scene *scene, InstanceGroup *group)
{
  groups_.erase(std::remove_if(groups_.begin(),
                               groups_.end(),
                               [group](const unique_ptr<InstanceGroup> &g) { return g.get() == group; }),
                groups_.end());
  tag_update(scene);
}

void InstanceExpansion::tag_update(Scene *scene)
{
  scene->procedural_manager->tag_update();
}

vector<Object *> InstanceExpansion::prototype_objects() const
{
  vector<Object *> objects;
  unordered_set<const Object *> seen;
  auto add = [&](Object *object) {
    if (object && seen.insert(object).second) {
      objects.push_back(object);
    }
  };
  for (const unique_ptr<InstanceArray> &array : arrays_) {
    add(array->object);
  }
  for (const unique_ptr<InstanceGroup> &group : groups_) {
    for (const InstanceGroup::Member &member : group->objects) {
      add(member.object);
    }
  }
  return objects;
}

const vector<Object *> &InstanceExpansion::placements(const InstanceArray *array) const
{
  const auto it = placed_.find(array);
  return it != placed_.end() ? it->second : no_placements_;
}

bool InstanceExpansion::subtree_modified(const InstanceArray *array) const
{
  if (array->modified || (array->object && array->object->is_modified())) {
    return true;
  }
  if (const InstanceGroup *group = array->group) {
    if (group->modified) {
      return true;
    }
    for (const InstanceGroup::Member &member : group->objects) {
      if (member.object->is_modified()) {
        return true;
      }
    }
    for (const InstanceArray *inner : group->arrays) {
      if (subtree_modified(inner)) {
        return true;
      }
    }
  }
  return false;
}

bool InstanceExpansion::nested_now(const InstanceArray *array) const
{
  const auto found = placed_.find(array);
  return found != placed_.end() && found->second.size() == 1 && found->second[0]->instance_root == array;
}

bool InstanceExpansion::nesting_changed(Scene *scene)
{
  const InstanceExpansion *expansion = find(scene);
  if (!expansion || expansion->placed_.empty()) {
    return false;
  }
  const std::unordered_set<const InstanceArray *> nests = expansion->arrays_to_nest(scene);
  for (const auto &[array, objects] : expansion->placed_) {
    if (expansion->nested_now(array) != (nests.count(array) != 0)) {
      return true;
    }
  }
  return false;
}

void InstanceExpansion::generate(Scene *scene, Progress &progress)
{
  parallel_for(size_t(0), arrays_.size(), [&](const size_t i) {
    if (arrays_[i]->modified) {
      hash_placements(*arrays_[i]);
    }
  });
  const std::unordered_set<const InstanceArray *> nests = arrays_to_nest(scene);
  std::unordered_set<const InstanceArray *> inner;
  for (const unique_ptr<InstanceGroup> &group : groups_) {
    inner.insert(group->arrays.begin(), group->arrays.end());
  }

  /* An array that went into a group places nothing itself any more. */
  for (auto it = placed_.begin(); it != placed_.end();) {
    if (inner.count(it->first)) {
      scene->delete_nodes(std::set<Object *>(it->second.begin(), it->second.end()), scene);
      it = placed_.erase(it);
    }
    else {
      ++it;
    }
  }

  for (const unique_ptr<InstanceArray> &array : arrays_) {
    if (inner.count(array.get())) {
      continue;
    }
    /* Unmodified arrays too when the decision changed: the light tree turned off, OSL on, a shader made emissive or
     * position-dependent (USD Nodes plan 37 > D4: the old nesting stayed, wrong light or volumes). */
    const bool nest = nests.count(array.get()) != 0;
    if (!subtree_modified(array.get()) && placed_.count(array.get()) && nested_now(array.get()) == nest) {
      continue;
    }
    /* The kernel's flattened placement index is an int (KernelObjectInstance), an expanded object's index too
     * (USD Nodes plan 37 > D3: past INT_MAX it read as "not nested" or shaded another placement). */
    const size_t count = array->size() * placements_per_element(array.get());
    if (count > size_t(std::numeric_limits<int>::max())) {
      progress.set_error(string_printf("An instance array of %zu placements: more than Cycles can index (%d)",
                                       count,
                                       std::numeric_limits<int>::max()));
      return;
    }
    vector<Object *> &made = placed_[array.get()];

    /* Nested: one object for the whole chain, which the kernel places (ADR 0082 › E2). */
    if (nest) {
      if (made.size() > 1) {
        scene->delete_nodes(std::set<Object *>(made.begin() + 1, made.end()), scene);
        made.resize(1);
      }
      if (made.empty()) {
        made.push_back(scene->create_node<Object>());
      }
      Object *object = made[0];
      const vector<Level> no_levels;
      place(const_cast<Object *>(chain_prototype(array.get())), true, no_levels, object);
      if (object->instance_root != array.get()) {
        object->instance_root = array.get();
        object->tag_modified();
      }
      /* The arrays changed (the reason to be here): the object's instance tables and BVH. */
      object->tag_modified();
      object->tag_update(scene);
      continue;
    }

    /* Every element of an array places the same objects: one slot range per element, filled in parallel. */
    const size_t per_element = placements_per_element(array.get());
    if (count < made.size()) {
      scene->delete_nodes(std::set<Object *>(made.begin() + count, made.end()), scene);
      made.resize(count);
    }
    while (made.size() < count) {
      made.push_back(scene->create_node<Object>());
    }
    const InstanceArray *root = array.get();
    parallel_for(size_t(0), root->size(), [&](const size_t element) {
      vector<Level> chain;
      size_t used = element * per_element;
      expand_element(root, element, chain, made, used);
    });
    for (Object *object : made) {
      if (object->instance_root) {
        object->instance_root = nullptr;
        object->tag_modified();
      }
      if (object->is_modified()) {
        object->tag_update(scene);
      }
    }
  }

  /* Everything is placed as it is now. */
  static std::atomic<uint64_t> last_revision{0};
  for (const unique_ptr<InstanceArray> &array : arrays_) {
    if (array->modified) {
      array->revision = ++last_revision;
    }
    array->modified = false;
    if (array->object) {
      array->object->clear_modified();
    }
  }
  for (const unique_ptr<InstanceGroup> &group : groups_) {
    group->modified = false;
    for (const InstanceGroup::Member &member : group->objects) {
      member.object->clear_modified();
    }
  }
}

bool InstanceExpansion::device_nests(const Scene *scene)
{
  /* The kernel's __INSTANCE_NESTING__: the CPU with Embree (E2) or Cycles' own BVH, CUDA with Cycles' own BVH (E3),
   * OptiX (E5).
   * Not OSL (it reads objects by index and name). */
  if (!scene->device || scene->shader_manager->use_osl()) {
    return false;
  }
  const DeviceType type = scene->device->info.type;
  const BVHLayout layout = BVHParams::best_bvh_layout(
      scene->params.bvh_layout, scene->device->get_bvh_layout_mask(scene->dscene.data.kernel_features));
  if (type == DEVICE_CUDA) {
    return layout == BVH_LAYOUT_BVH2;
  }
  /* OptiX: an IAS per level (ADR 0082 › E5). Several GPUs of one type are one device of that type, each with its
   * own acceleration structures (BVH_LAYOUT_MULTI_OPTIX: OptiXDevice::build_bvh per GPU). */
  if (type == DEVICE_OPTIX) {
    return layout == BVH_LAYOUT_OPTIX || layout == BVH_LAYOUT_MULTI_OPTIX;
  }
  /* The CPU with GPUs ("use CPU too"): each part nests in its own way — CPU and CUDA share Cycles' own BVH, which both
   * traverse nested; CPU and OptiX each build their own (Embree's instance arrays, OptiX's IAS per level). */
  if (type == DEVICE_MULTI) {
    for (const DeviceInfo &part : scene->device->info.multi_devices) {
      if (part.type != DEVICE_CPU && part.type != DEVICE_CUDA && part.type != DEVICE_OPTIX) {
        return false;
      }
    }
#if defined(WITH_EMBREE) && RTC_MAX_INSTANCE_LEVEL_COUNT > 1
    return layout == BVH_LAYOUT_BVH2 || layout == BVH_LAYOUT_MULTI_OPTIX_EMBREE;
#else
    return layout == BVH_LAYOUT_BVH2;
#endif
  }
  if (type != DEVICE_CPU) {
    return false;
  }
#if defined(WITH_EMBREE) && RTC_MAX_INSTANCE_LEVEL_COUNT > 1
  return layout == BVH_LAYOUT_EMBREE || layout == BVH_LAYOUT_BVH2;
#else
  return layout == BVH_LAYOUT_BVH2;
#endif
}

uint64_t InstanceExpansion::kernel_features(const Scene *scene, const bool use_motion)
{
  const InstanceExpansion *expansion = find(const_cast<Scene *>(scene));
  if (!expansion || expansion->arrays_.empty()) {
    return 0;
  }
  uint64_t features = device_nests(scene) ? KERNEL_FEATURE_INSTANCE_NESTING : 0;
  for (const unique_ptr<InstanceArray> &array : expansion->arrays_) {
    if (use_motion && array->steps.size() > 1) {
      /* Moving levels: OptiX's pipeline needs motion even when no object moves itself. */
      features |= KERNEL_FEATURE_OBJECT_MOTION;
    }
    /* The prototypes are outside the scene's objects, which the scene's features come from (USD Nodes plan 37 >
     * D5: in a render that syncs once, a curve-only or moving prototype lost its curves or motion on OptiX). */
    const Object *prototype = array->object;
    const Geometry *geom = prototype ? prototype->get_geometry() : nullptr;
    if (!geom) {
      continue;
    }
    if (use_motion && (prototype->use_motion() || geom->get_use_motion_blur())) {
      features |= KERNEL_FEATURE_OBJECT_MOTION;
    }
    if (geom->is_hair()) {
      features |= static_cast<const Hair *>(geom)->curve_shape == CURVE_RIBBON ? KERNEL_FEATURE_HAIR_RIBBON :
                                                                                 KERNEL_FEATURE_HAIR_THICK;
    }
    else if (geom->is_pointcloud()) {
      features |= KERNEL_FEATURE_POINTCLOUD;
    }
    if (prototype->has_light_linking()) {
      features |= KERNEL_FEATURE_LIGHT_LINKING;
    }
    if (prototype->has_shadow_linking()) {
      features |= KERNEL_FEATURE_SHADOW_LINKING;
    }
  }
  return features;
}

const Object *InstanceExpansion::chain_prototype(const InstanceArray *root)
{
  const InstanceArray *array = root;
  for (size_t depth = 0; array && depth < kMaxDepth; depth++) {
    if (array->object) {
      return array->object;
    }
    const InstanceGroup *group = array->group;
    array = (group && group->objects.empty() && group->arrays.size() == 1) ? group->arrays[0] : nullptr;
  }
  return nullptr;
}

/* A nested array, or an asset of them, has acceleration structures of its own, about 0.25 ms each
 * to build on OptiX whatever its size, where an expanded placement costs about 1 KB. Measured on
 * 10,000 arrays of one mesh (RTX 3090): of 8 and 16 placements nesting takes 2.5 s more and saves
 * next to no memory, of 64 the time is even and it saves 550 MB. So: the placements of all the
 * asset's meshes. The variable is for the tests, whose arrays are small. */
static size_t min_nested_placements()
{
  static const size_t min_placements = [] {
    const char *value = getenv("CYCLES_NESTED_INSTANCES_MIN");
    return size_t(value ? std::max(atoi(value), 1) : 16);
  }();
  return min_placements;
}

bool InstanceExpansion::chain_shares(const InstanceArray *root)
{
  /* The asset is one more level, for Embree too; a volume's placement is entered by its own (the
   * volume traversals skip a top level entry whose object has none). */
#if defined(WITH_EMBREE) && RTC_MAX_INSTANCE_LEVEL_COUNT > 1
  const int max_levels = std::min(RTC_MAX_INSTANCE_LEVEL_COUNT, BVH_MAX_INSTANCE_LEVELS);
#else
  const int max_levels = BVH_MAX_INSTANCE_LEVELS;
#endif
  int levels = 1;
  for (const InstanceArray *array = root; array;
       array = array->object ? nullptr : array->group->arrays[0])
  {
    if (++levels > max_levels) {
      return false;
    }
  }
  for (const Node *node : chain_prototype(root)->get_geometry()->get_used_shaders()) {
    if (static_cast<const Shader *>(node)->has_volume) {
      return false;
    }
  }
  return true;
}

std::pair<uint64_t, uint64_t> InstanceExpansion::chain_key(const InstanceArray *root)
{
  std::pair<uint64_t, uint64_t> key(0, 0);
  for (const InstanceArray *array = root; array;
       array = array->object ? nullptr : array->group->arrays[0])
  {
    key.first = (key.first ^ array->placement_key[0]) * 0xFF51AFD7ED558CCDull;
    key.first ^= key.first >> 32;
    key.second = (((key.second << 31) | (key.second >> 33)) + array->placement_key[1]) *
                 0x9FB21C651E98DF25ull;
    key.second ^= key.second >> 29;
  }
  return key;
}

std::unordered_set<const InstanceArray *> InstanceExpansion::arrays_to_nest(
    const Scene *scene) const
{
  std::unordered_set<const InstanceArray *> result;
  if (arrays_.empty() || !device_nests(scene)) {
    return result;
  }
  std::unordered_set<const InstanceArray *> inner;
  for (const unique_ptr<InstanceGroup> &group : groups_) {
    inner.insert(group->arrays.begin(), group->arrays.end());
  }
  std::unordered_map<std::pair<uint64_t, uint64_t>, vector<const InstanceArray *>, ChainKeyHash>
      assets;
  const size_t min_placements = min_nested_placements();
  const auto add = [&](const vector<const InstanceArray *> &arrays) {
    /* One placement has nothing to share. */
    const size_t placements = arrays[0]->size() * placements_per_element(arrays[0]);
    if (placements * arrays.size() >= min_placements && (placements > 1 || min_placements == 1)) {
      result.insert(arrays.begin(), arrays.end());
    }
  };
  for (const unique_ptr<InstanceArray> &array : arrays_) {
    if (inner.count(array.get()) || !chain_can_nest(scene, array.get())) {
      continue;
    }
    if (chain_shares(array.get())) {
      assets[chain_key(array.get())].push_back(array.get());
    }
    else {
      add({array.get()});
    }
  }
  for (const auto &[key, arrays] : assets) {
    add(arrays);
  }
  return result;
}

void InstanceExpansion::form_assets(Scene *scene)
{
  std::unordered_map<std::pair<uint64_t, uint64_t>, vector<Object *>, ChainKeyHash> alike;
  vector<const vector<Object *> *> in_order;
  for (Object *object : scene->objects) {
    if (object->instance_asset) {
      object->instance_asset = nullptr;
    }
    if (object->instance_root && chain_shares(object->instance_root)) {
      vector<Object *> &objects = alike[chain_key(object->instance_root)];
      if (objects.empty()) {
        in_order.push_back(&objects);
      }
      objects.push_back(object);
    }
  }
  assets_.clear();
  for (const vector<Object *> *objects : in_order) {
    if (objects->size() < 2) {
      continue;
    }
    assets_.push_back(make_unique<InstanceAsset>());
    assets_.back()->objects = *objects;
    for (Object *object : *objects) {
      object->instance_asset = assets_.back().get();
    }
  }
}

bool InstanceExpansion::chain_can_nest(const Scene *scene, const InstanceArray *root)
{
  /* A chain (each group holds one array: the delegate's per-prim chains) of up to the device's levels, without what
   * the first version flattens: prototypes whose shading keys on one object index or transform (position-dependent
   * volumes, emission without the light tree, caustics, baking). Subsurface, bevel and AO trace the placement's geometry (local queries).
   * Shadow links: a blocker's set is the chain's (instances linked one by one are no arrays: the delegate), read by
   * the object of the hit, and the shadow-linking kernels keep the hit's placement (USD Nodes plan 37 > D1). A light
   * with a shadow link puts nearly every object in a set: refusing those kept whole scenes from nesting (ALab,
   * Moana). Only an emitter with a shadow link of its own is expanded still (no host makes one of a chain: untested).
   * Per-element attributes and instanceId are per-placement attributes (ATTR_ELEMENT_INSTANCE); moving levels and a moving prototype are
   * interpolated at the ray's time; a deforming prototype's motion is its geometry's, shared by its placements. */
#if defined(WITH_EMBREE) && RTC_MAX_INSTANCE_LEVEL_COUNT > 1
  const int max_levels = std::min(RTC_MAX_INSTANCE_LEVEL_COUNT, BVH_MAX_INSTANCE_LEVELS);
#else
  const int max_levels = BVH_MAX_INSTANCE_LEVELS;
#endif
  const Object *prototype = chain_prototype(root);
  if (!prototype || !prototype->get_geometry()) {
    return false;
  }
  int levels = 0;
  for (const InstanceArray *array = root; array;) {
    if (++levels > max_levels) {
      return false;
    }
    array = array->object ? nullptr : array->group->arrays[0];
  }
  const Geometry *geom = prototype->get_geometry();
  if (geom->is_light() || prototype->get_is_bake_target() ||
      prototype->get_is_caustics_caster() || prototype->get_is_caustics_receiver() ||
      prototype->get_shadow_set_membership() != LIGHT_LINK_MASK_ALL)
  {
    return false;
  }
  /* Emission sampled as a light: an emitter per placement in the light tree; the light distribution (no light
   * tree) lists every triangle of every object. By its shaders, not usable_as_light(): a prototype outside the
   * scene has no bounds and is never traceable. */
  for (const Node *node : geom->get_used_shaders()) {
    const Shader *shader = static_cast<const Shader *>(node);
    if (shader->emission_sampling != EMISSION_SAMPLING_NONE && !scene->integrator->get_use_light_tree()) {
      return false;
    }
    /* Volumes: a placement is entered through its transform into the object's octree, shared by the placements
     * (VolumeManager), as instances share one when the shader varies by no position (texture coordinates would
     * differ per placement); ray marching's step size is the object's scale. An object-space density is each
     * placement's (object_volume_density in the kernel). */
    if (shader->has_volume &&
        (shader->has_volume_spatial_varying || scene->integrator->get_volume_ray_marching()))
    {
      return false;
    }
  }
  (void)scene;
  return true;
}

size_t InstanceExpansion::num_placements(const Object *object)
{
  return object->instance_root ?
             object->instance_root->size() * placements_per_element(object->instance_root) :
             0;
}

void InstanceExpansion::placement_transforms(const Object *object, vector<Transform> &transforms)
{
  /* Outer first, as the flattened index (outer-major); the innermost with the object's own transform. */
  transforms.assign(1, transform_identity());
  for (const InstanceArray *array = object->instance_root; array;
       array = array->object ? nullptr : array->group->arrays[0])
  {
    const vector<Transform> &centre = array->steps[array->steps.size() / 2];
    vector<Transform> next;
    next.reserve(transforms.size() * centre.size());
    for (const Transform &outer : transforms) {
      for (const Transform &element : centre) {
        next.push_back(array->object ? outer * element * object->get_tfm() : outer * element);
      }
    }
    transforms = std::move(next);
  }
}

int InstanceExpansion::num_overlapping_placements(const Object *object, const int limit)
{
  vector<Transform> transforms;
  placement_transforms(object, transforms);
  const BoundBox &local = object->get_geometry()->bounds;
  vector<BoundBox> boxes;
  boxes.reserve(transforms.size());
  BoundBox all = BoundBox::empty;
  for (const Transform &tfm : transforms) {
    boxes.push_back(local.transformed(&tfm));
    all.grow(boxes.back());
  }

  /* A sweep along the longest axis; a field too dense to sweep cheaply gets the most. */
  const float3 size = all.size();
  const int axis = (size.x >= size.y && size.x >= size.z) ? 0 : (size.y >= size.z ? 1 : 2);
  vector<int> order(boxes.size());
  for (size_t i = 0; i < order.size(); i++) {
    order[i] = int(i);
  }
  std::sort(order.begin(), order.end(), [&](const int a, const int b) {
    return boxes[a].min[axis] < boxes[b].min[axis];
  });
  vector<bool> overlapping(boxes.size(), false);
  vector<int> active;
  int count = 0;
  size_t tests = 0;
  constexpr size_t max_tests = 50000000;
  for (const int i : order) {
    active.erase(std::remove_if(active.begin(),
                                active.end(),
                                [&](const int a) { return boxes[a].max[axis] < boxes[i].min[axis]; }),
                 active.end());
    for (const int a : active) {
      if (++tests > max_tests) {
        return limit;
      }
      if (boxes[a].intersects(boxes[i])) {
        for (const int j : {a, i}) {
          if (!overlapping[j]) {
            overlapping[j] = true;
            if (++count >= limit) {
              return limit;
            }
          }
        }
      }
    }
    active.push_back(i);
  }
  return count;
}

BoundBox InstanceExpansion::chain_bounds(const Object *object, vector<vector<BoundBox>> *element_bounds)
{
  return level_bounds(
      object->instance_root, object->get_geometry()->bounds, object, element_bounds);
}

void InstanceExpansion::asset_bounds(const InstanceAsset *asset,
                                     vector<std::pair<Object *, BoundBox>> &object_bounds,
                                     vector<vector<BoundBox>> &element_bounds)
{
  BoundBox all = BoundBox::empty;
  for (Object *object : asset->objects) {
    if (!object->is_traceable()) {
      continue;
    }
    const BoundBox &local = object->get_geometry()->bounds;
    BoundBox bounds = BoundBox::empty;
    for (const Transform &tfm : object->get_motion()) {
      bounds.grow(local.transformed(&tfm));
    }
    if (object->get_motion().empty()) {
      bounds = local.transformed(&object->get_tfm());
    }
    object_bounds.emplace_back(object, bounds);
    all.grow(bounds);
  }
  level_bounds(asset->objects[0]->instance_root, all, nullptr, &element_bounds);
}

/* The bounds of a chain's placements of `child`: the geometry of `object`, placed with its own
 * transform, or without one what an asset's objects take together. */
BoundBox InstanceExpansion::level_bounds(const InstanceArray *root,
                                         BoundBox child,
                                         const Object *object,
                                         vector<vector<BoundBox>> *element_bounds)
{
  vector<const InstanceArray *> chain;
  for (const InstanceArray *array = root; array;
       array = array->object ? nullptr : array->group->arrays[0])
  {
    chain.push_back(array);
  }
  if (element_bounds) {
    element_bounds->assign(chain.size(), {});
  }
  /* Innermost first: each element's bounds are its child's (the geometry with the object's own transform, or the
   * level inside it) in its parent's space, at every motion step (the object's own steps too). */
  const array<Transform> no_motion;
  const array<Transform> &own_motion = object ? object->get_motion() : no_motion;
  const Transform own_tfm = object ? object->get_tfm() : transform_identity();
  for (int level = int(chain.size()) - 1; level >= 0; level--) {
    const vector<vector<Transform>> &steps = chain[level]->steps;
    const bool innermost = level == int(chain.size()) - 1;
    const size_t num_steps = std::max(steps.size(), innermost ? size_t(own_motion.size()) : size_t(1));
    const uint64_t revision = chain[level]->revision;
    const Transform object_tfm = innermost ? own_tfm : transform_identity();
    const bool cached = revision != 0 && !element_bounds && !(innermost && !own_motion.empty());
    InstanceArray::Bounds &known = chain[level]->bounds;
    if (cached && known.revision == revision && known.object_tfm == object_tfm &&
        known.child.min == child.min && known.child.max == child.max)
    {
      child = known.all;
      continue;
    }
    BoundBox all = BoundBox::empty;
    for (size_t e = 0; e < chain[level]->size(); e++) {
      BoundBox bounds = BoundBox::empty;
      for (size_t s = 0; s < num_steps; s++) {
        Transform tfm = element_transform(chain[level], s, e, num_steps);
        if (innermost) {
          tfm = tfm * (own_motion.empty() ?
                           own_tfm :
                           key_at(own_motion.data(), own_motion.size(), s, num_steps));
        }
        bounds.grow(child.transformed(&tfm));
      }
      all.grow(bounds);
      if (element_bounds) {
        (*element_bounds)[level].push_back(bounds);
      }
    }
    if (cached) {
      known = {revision, child, object_tfm, all};
    }
    child = all;
  }
  return child;
}

vector<InstanceExpansion::BuiltObject> InstanceExpansion::describe(const Scene *scene)
{
  static const ustring instance_id("instanceId");
  vector<BuiltObject> result;
  for (const Object *object : scene->objects) {
    if (!object->instance_root) {
      continue;
    }
    BuiltObject &built = result.emplace_back();
    built.object = object;
    built.geometry = object->get_geometry();
    built.index = object->index;
    built.levels_offset = object->instance_levels_offset;
    built.asset = object->instance_asset ? object->instance_asset->objects[0] : nullptr;
    built.tfm = object->get_tfm();
    built.emissive = false;
    for (const Node *node : object->get_geometry()->get_used_shaders()) {
      built.emissive |= static_cast<const Shader *>(node)->emission_sampling != EMISSION_SAMPLING_NONE;
    }
    built.instance_id = false;
    for (const ParamValue &attribute : object->attributes) {
      built.instance_id |= attribute.name() == instance_id;
    }
    for (const InstanceArray *array = object->instance_root; array;
         array = array->object ? nullptr : array->group->arrays[0])
    {
      built.levels.push_back({array,
                              array->revision,
                              array->size(),
                              array->keep_object_color,
                              array->steps.size() == 1 && array->colors.empty() && array->attributes.empty() &&
                                  array->random_ids.empty() && array->dupli_generated.empty() &&
                                  array->dupli_uvs.empty() && array->placement_random_ids.empty()});
    }
  }
  return result;
}

bool InstanceExpansion::update_transforms(const vector<BuiltObject> &now, DeviceScene *dscene, const Scene *scene)
{
  if (built_.empty() || now.size() != built_.size() || scene->objects.size() != built_num_objects_) {
    return false;
  }
  size_t total = 0;
  for (size_t i = 0; i < now.size(); i++) {
    const BuiltObject &a = built_[i];
    const BuiltObject &b = now[i];
    if (a.object != b.object || a.geometry != b.geometry || a.index != b.index ||
        a.levels_offset != b.levels_offset || a.asset != b.asset || a.emissive != b.emissive ||
        a.instance_id != b.instance_id || a.levels.size() != b.levels.size())
    {
      return false;
    }
    for (size_t l = 0; l < a.levels.size(); l++) {
      const BuiltLevel &was = a.levels[l];
      const BuiltLevel &is = b.levels[l];
      if (was.array != is.array || was.count != is.count || was.keep_color != is.keep_color || is.revision == 0 ||
          (was.revision != is.revision && !(was.transforms_only && is.transforms_only)))
      {
        return false;
      }
      /* An asset's tables are its first object's. */
      if (!b.asset || b.asset == b.object) {
        total += is.count;
      }
    }
  }
  if (dscene->instance_transforms.size() != std::max(total, size_t(1)) ||
      dscene->instance_inverse_transforms.size() != std::max(total, size_t(1)))
  {
    return false; /* The device's data was freed. */
  }

  Transform *transforms = dscene->instance_transforms.data();
  Transform *inverse_transforms = dscene->instance_inverse_transforms.data();
  bool changed = false;
  size_t offset = 0;
  for (size_t i = 0; i < now.size(); i++) {
    if (now[i].asset && now[i].asset != now[i].object) {
      continue;
    }
    const Transform object_tfm = now[i].tfm;
    for (size_t l = 0; l < now[i].levels.size(); l++) {
      const BuiltLevel &level = now[i].levels[l];
      /* The innermost level's inverse has the object's own transform, but for an asset's objects.
       */
      const bool innermost = level.array->object != nullptr && !now[i].asset;
      if (level.revision != built_[i].levels[l].revision || (innermost && !(object_tfm == built_[i].tfm))) {
        const vector<Transform> &centre = level.array->steps[level.array->steps.size() / 2];
        for (size_t e = 0; e < level.count; e++) {
          transforms[offset + e] = centre[e];
          inverse_transforms[offset + e] = transform_inverse(innermost ? centre[e] * object_tfm : centre[e]);
        }
        changed = true;
      }
      offset += level.count;
    }
  }
  if (changed) {
    dscene->instance_transforms.copy_to_device();
    dscene->instance_inverse_transforms.copy_to_device();
  }
  return true;
}

static bool emissive(const Object *object)
{
  for (const Node *node : object->get_geometry()->get_used_shaders()) {
    if (static_cast<const Shader *>(node)->emission_sampling != EMISSION_SAMPLING_NONE) {
      return true;
    }
  }
  return false;
}

void InstanceExpansion::device_update_emitters(DeviceScene *dscene, Scene *scene)
{
  if (dscene->object_instance.size() < scene->objects.size()) {
    return; /* no instance tables (no nested object) */
  }
  KernelObjectInstance *placed = dscene->object_instance.data();
  size_t num_instance_lights = 0;
  bool changed = false;
  for (Object *object : scene->objects) {
    int offset = -1;
    if (object->instance_root && object->get_geometry() && emissive(object)) {
      offset = int(num_instance_lights);
      num_instance_lights += num_placements(object);
    }
    if (object->instance_light_offset != offset || placed[object->index].light_offset != offset) {
      object->instance_light_offset = offset;
      placed[object->index].light_offset = offset;
      changed = true;
    }
  }
  if (changed) {
    dscene->object_instance.copy_to_device();
  }
}

void InstanceExpansion::device_update(DeviceScene *dscene, Scene *scene)
{
  InstanceExpansion *const expansion = find(scene);
  if (expansion) {
    expansion->form_assets(scene);
    vector<BuiltObject> now = describe(scene);
    if (expansion->update_transforms(now, dscene, scene)) {
      expansion->built_ = std::move(now);
      return;
    }
  }
  const size_t num_objects = scene->objects.size();
  KernelObjectInstance *object_instance = dscene->object_instance.alloc(std::max(num_objects, size_t(1)));
  vector<KernelInstanceLevel> levels;
  vector<Transform> transforms;
  vector<float> colors;
  vector<uint> random_ids;
  vector<float> dupli;
  vector<uint> placement_random_ids;
  object_instance[0] = {-1, 0, 0, -1, -1, 0, {0, 0}};
  vector<Transform> inverse_transforms;
  vector<DecomposedTransform> motion;
  vector<KernelInstanceAttribute> attributes;
  vector<float> attribute_values;
  static const ustring instance_id("instanceId");
  for (Object *object : scene->objects) {
    KernelObjectInstance &placed = object_instance[object->index];
    placed = {-1, 0, 0, -1, -1, 0, {0, 0}};
    const InstanceArray *root = object->instance_root;
    object->instance_levels_offset = root ? int(levels.size()) : -1;
    object->instance_light_offset = -1;
    object->instance_attribute_refs.clear();
    if (!root) {
      continue;
    }

    /* Per-placement attributes: each level's primvars (an inner level's wins, as when expanded), and the instanceId
     * the prototype carries when shaders read it. */
    vector<const InstanceArray *> chain;
    for (const InstanceArray *array = root; array;
         array = array->object ? nullptr : array->group->arrays[0])
    {
      chain.push_back(array);
    }
    for (int level = int(chain.size()) - 1; level >= 0; level--) {
      for (const InstanceAttribute &attribute : chain[level]->attributes) {
        const bool known = std::any_of(object->instance_attribute_refs.begin(),
                                       object->instance_attribute_refs.end(),
                                       [&](const auto &ref) { return ref.name == attribute.name; });
        if (known || attribute.width < 1 || attribute.width > 4) {
          continue;
        }
        object->instance_attribute_refs.push_back({attribute.name, int(attributes.size()), attribute.width});
        attributes.push_back({level, attribute.width, int(attribute_values.size()), 0});
        /* The kernel reads `width` values at each element's index: exactly that many per element, a host's short
         * array padded with 0 (as an expanded copy without the value reads), never read past its end (USD Nodes
         * plan 37 > D8). */
        const size_t count = size_t(attribute.width) * chain[level]->size();
        const size_t given = std::min(count, attribute.values.size());
        attribute_values.insert(attribute_values.end(), attribute.values.begin(), attribute.values.begin() + given);
        attribute_values.resize(attribute_values.size() + (count - given), 0.0f);
      }
    }
    for (const ParamValue &attribute : object->attributes) {
      if (attribute.name() == instance_id) {
        object->instance_attribute_refs.push_back({instance_id, int(attributes.size()), 1});
        attributes.push_back({-1, 1, 0, 0});
      }
    }
    placed.levels_offset = int(levels.size());
    placed.name_hash = hash_string(object->get_geometry()->name.c_str());
    if (!root->placement_random_ids.empty() && root->placement_random_ids.size() == num_placements(object)) {
      placed.placement_random_offset = int(placement_random_ids.size());
      placement_random_ids.insert(
          placement_random_ids.end(), root->placement_random_ids.begin(), root->placement_random_ids.end());
    }
    const Object *prototype = chain_prototype(root);
    const bool keep_color = prototype && [&] {
      for (const InstanceArray *array = root; array; array = array->object ? nullptr : array->group->arrays[0]) {
        if (array->object) {
          return array->keep_object_color;
        }
      }
      return false;
    }();
    /* An asset's objects have its first one's transforms (made before theirs: it is the first in
     * the scene's order). */
    const InstanceAsset *const asset = object->instance_asset;
    const bool shares = asset && !asset->is_first(object);
    placed.in_asset = asset != nullptr;
    /* Outer first; each level's stride is the product of the inner levels' counts. */
    const size_t first = levels.size();
    for (const InstanceArray *array = root; array; array = array->object ? nullptr : array->group->arrays[0]) {
      KernelInstanceLevel level;
      level.count = uint(array->size());
      level.stride = 1;
      level.transform_offset = uint(transforms.size());
      level.color_offset = -1;
      level.motion_offset = 0;
      level.num_steps = 1;
      level.random_offset = -1;
      level.dupli_offset = -1;
      if (shares) {
        const KernelInstanceLevel &known =
            levels[asset->objects[0]->instance_levels_offset + (levels.size() - first)];
        level.transform_offset = known.transform_offset;
        level.motion_offset = known.motion_offset;
        level.num_steps = known.num_steps;
      }
      /* The centre step (the frame) for still use, all steps decomposed when the elements move. */
      static const vector<Transform> nothing;
      const vector<Transform> &centre = shares ? nothing : array->steps[array->steps.size() / 2];
      transforms.insert(transforms.end(), centre.begin(), centre.end());
      if (array->steps.size() > 1 && !shares) {
        level.motion_offset = int(motion.size());
        level.num_steps = int(array->steps.size());
        /* Each element's steps decomposed together: consecutive rotations take the short way. */
        vector<Transform> element_steps(array->steps.size());
        vector<DecomposedTransform> decomposed(array->steps.size());
        for (size_t e = 0; e < array->size(); e++) {
          for (size_t s = 0; s < array->steps.size(); s++) {
            element_steps[s] = array->steps[s][e];
          }
          transform_motion_decompose(decomposed.data(), element_steps.data(), element_steps.size());
          motion.insert(motion.end(), decomposed.begin(), decomposed.end());
        }
      }
      /* Cycles' own BVH enters each element through its inverse, the innermost into the geometry's
       * space (an asset's into the asset's: each object's own transform follows). */
      for (const Transform &tfm : centre) {
        inverse_transforms.push_back(
            transform_inverse((array->object && !asset) ? tfm * object->get_tfm() : tfm));
      }
      if (array->random_ids.size() == array->size() && array->size()) {
        level.random_offset = int(random_ids.size());
        random_ids.insert(random_ids.end(), array->random_ids.begin(), array->random_ids.end());
      }
      if ((array->dupli_generated.size() == array->size() || array->dupli_uvs.size() == array->size()) &&
          array->size())
      {
        /* generated xyz, uv xy: 5 floats an element (the prototype's where one of the two is not authored) */
        level.dupli_offset = int(dupli.size());
        const Object *proto = chain_prototype(root);
        for (size_t e = 0; e < array->size(); e++) {
          const float3 g = e < array->dupli_generated.size() ? array->dupli_generated[e] :
                                                                (proto ? proto->get_dupli_generated() : zero_float3());
          const float2 uv = e < array->dupli_uvs.size() ? array->dupli_uvs[e] :
                                                           (proto ? proto->get_dupli_uv() : zero_float2());
          dupli.insert(dupli.end(), {g.x, g.y, g.z, uv.x, uv.y});
        }
      }
      if (!array->colors.empty() && !keep_color) {
        level.color_offset = int(colors.size());
        for (const float3 &color : array->colors) {
          colors.push_back(color.x);
          colors.push_back(color.y);
          colors.push_back(color.z);
        }
      }
      levels.push_back(level);
    }
    for (size_t l = levels.size() - 1; l > first; l--) {
      levels[l - 1].stride = levels[l].stride * std::max(levels[l].count, 1u);
    }
    placed.num_levels = int(levels.size() - first);
    if (asset && !shares) {
      /* One more, for the root of the asset's own BVH in instance_bvh_roots
       * (BVH2::pack_nested_asset). */
      levels.push_back({1, 1, 0, -1, 0, 1, -1, -1});
    }
  }
  /* An emissive one has an emitter per placement in the light tree. */
  device_update_emitters(dscene, scene);
  dscene->object_instance.copy_to_device();

  /* Never empty: the kernel's arrays must exist. */
  KernelInstanceLevel *klevels = dscene->instance_levels.alloc(std::max(levels.size(), size_t(1)));
  std::copy(levels.begin(), levels.end(), klevels);
  Transform *ktransforms = dscene->instance_transforms.alloc(std::max(transforms.size(), size_t(1)));
  std::copy(transforms.begin(), transforms.end(), ktransforms);
  float *kcolors = dscene->instance_colors.alloc(std::max(colors.size(), size_t(1)));
  std::copy(colors.begin(), colors.end(), kcolors);
  uint *krandom = dscene->instance_random_ids.alloc(std::max(random_ids.size(), size_t(1)));
  std::copy(random_ids.begin(), random_ids.end(), krandom);
  dscene->instance_random_ids.copy_to_device();
  float *kdupli = dscene->instance_dupli.alloc(std::max(dupli.size(), size_t(1)));
  std::copy(dupli.begin(), dupli.end(), kdupli);
  dscene->instance_dupli.copy_to_device();
  uint *kplacement = dscene->instance_placement_random_ids.alloc(std::max(placement_random_ids.size(), size_t(1)));
  std::copy(placement_random_ids.begin(), placement_random_ids.end(), kplacement);
  dscene->instance_placement_random_ids.copy_to_device();
  DecomposedTransform *kmotion = dscene->instance_motion.alloc(std::max(motion.size(), size_t(1)));
  std::copy(motion.begin(), motion.end(), kmotion);
  dscene->instance_motion.copy_to_device();
  KernelInstanceAttribute *kattributes = dscene->instance_attributes.alloc(
      std::max(attributes.size(), size_t(1)));
  std::copy(attributes.begin(), attributes.end(), kattributes);
  dscene->instance_attributes.copy_to_device();
  float *kattribute_values = dscene->instance_attribute_values.alloc(
      std::max(attribute_values.size(), size_t(1)));
  std::copy(attribute_values.begin(), attribute_values.end(), kattribute_values);
  dscene->instance_attribute_values.copy_to_device();
  Transform *kinverse = dscene->instance_inverse_transforms.alloc(
      std::max(inverse_transforms.size(), size_t(1)));
  std::copy(inverse_transforms.begin(), inverse_transforms.end(), kinverse);
  dscene->instance_inverse_transforms.copy_to_device();
  dscene->instance_levels.copy_to_device();
  dscene->instance_transforms.copy_to_device();
  dscene->instance_colors.copy_to_device();
  /* Kept for update_transforms: ObjectManager::device_free frees what needs a new allocation. */
  dscene->object_instance.clear_modified();
  dscene->instance_levels.clear_modified();
  dscene->instance_transforms.clear_modified();
  dscene->instance_colors.clear_modified();
  dscene->instance_random_ids.clear_modified();
  dscene->instance_placement_random_ids.clear_modified();
  dscene->instance_dupli.clear_modified();
  dscene->instance_motion.clear_modified();
  dscene->instance_inverse_transforms.clear_modified();
  dscene->instance_attributes.clear_modified();
  dscene->instance_attribute_values.clear_modified();
  if (expansion) {
    expansion->built_ = describe(scene); /* With the offsets just set. */
    expansion->built_num_objects_ = num_objects;
  }
}

size_t InstanceExpansion::placements_per_element(const InstanceArray *array, const size_t depth)
{
  /* As expand_element: nothing deeper than kMaxDepth. */
  if (depth >= kMaxDepth) {
    return 0;
  }
  if (array->object) {
    return 1;
  }
  const InstanceGroup *group = array->group;
  if (!group) {
    return 0;
  }
  size_t count = group->objects.size();
  for (const InstanceArray *inner : group->arrays) {
    count += inner->size() * placements_per_element(inner, depth + 1);
  }
  return count;
}

void InstanceExpansion::expand_element(const InstanceArray *array,
                                       const size_t element,
                                       vector<Level> &chain,
                                       const vector<Object *> &made,
                                       size_t &used)
{
  if (chain.size() >= kMaxDepth) {
    return;
  }
  chain.push_back({array, element});
  if (array->object) {
    place(array->object, array->keep_object_color, chain, made[used++]);
  }
  else if (const InstanceGroup *group = array->group) {
    for (const InstanceGroup::Member &member : group->objects) {
      place(member.object, member.keep_object_color, chain, made[used++]);
    }
    for (const InstanceArray *inner : group->arrays) {
      for (size_t i = 0; i < inner->size(); i++) {
        expand_element(inner, i, chain, made, used);
      }
    }
  }
  chain.pop_back();
}

/* One placement; runs in parallel with the others (no scene changes here: the caller tags the modified ones). */
void InstanceExpansion::place(Object *prototype, const bool keep_color, const vector<Level> &chain, Object *object)
{

  /* The prototype's settings, geometry and shaders; what differs per placement is set below. */
  static const ustring tfm_name("tfm"), motion_name("motion"), color_name("color"), random_name("random_id"),
      generated_name("dupli_generated"), uv_name("dupli_uv");
  for (const SocketType &socket : Object::get_node_type()->inputs) {
    if (socket.name == tfm_name || socket.name == motion_name || socket.name == color_name ||
        socket.name == random_name || socket.name == generated_name || socket.name == uv_name)
    {
      continue;
    }
    if (!object->equals_value(*prototype, socket)) {
      object->copy_value(socket, *prototype, socket);
      object->tag_modified();
    }
  }
  object->name = prototype->name;

  /* Transforms: outer × inner × the prototype's own, at the centre and at each motion step. */
  Transform tfm = prototype->get_tfm();
  size_t num_steps = prototype->get_motion().size();
  for (auto level = chain.rbegin(); level != chain.rend(); ++level) {
    const size_t steps = level->array->steps.size();
    tfm = element_transform(level->array, steps / 2, level->element, steps) * tfm;
    if (steps > 1) {
      num_steps = std::max(num_steps, steps);
    }
  }
  object->set_tfm(tfm);
  array<Transform> motion(num_steps > 1 ? num_steps : 0);
  for (size_t step = 0; step < motion.size(); step++) {
    const array<Transform> &own = prototype->get_motion();
    Transform composed = own.empty() ? prototype->get_tfm() :
                                       key_at(own.data(), own.size(), step, motion.size());
    for (auto level = chain.rbegin(); level != chain.rend(); ++level) {
      composed = element_transform(level->array, step, level->element, motion.size()) * composed;
    }
    motion[step] = composed;
  }
  object->set_motion(motion);

  /* The flattened index, outer-major (as an application multiplying the levels out orders them): random id and
   * instanceId as before. */
  uint flat = 0;
  for (const Level &level : chain) {
    flat = flat * uint(level.array->size()) + uint(level.element);
  }
  uint random_id = hash_uint2(hash_string(prototype->get_geometry()->name.c_str()), flat);
  float3 generated = prototype->get_dupli_generated();
  float2 uv = prototype->get_dupli_uv();
  bool found_random = false, found_generated = false, found_uv = false;
  for (auto level = chain.rbegin(); level != chain.rend(); ++level) {
    const InstanceArray *array = level->array;
    if (!found_random && level->element < array->random_ids.size()) {
      random_id = array->random_ids[level->element];
      found_random = true;
    }
    if (!found_generated && level->element < array->dupli_generated.size()) {
      generated = array->dupli_generated[level->element];
      found_generated = true;
    }
    if (!found_uv && level->element < array->dupli_uvs.size()) {
      uv = array->dupli_uvs[level->element];
      found_uv = true;
    }
  }
  if (const InstanceArray *root = chain.empty() ? nullptr : chain.front().array;
      root && flat < root->placement_random_ids.size())
  {
    random_id = root->placement_random_ids[flat];
  }
  object->set_random_id(random_id);
  object->set_dupli_generated(generated);
  object->set_dupli_uv(uv);

  /* Colour and attributes of the innermost level that has them. */
  float3 color = prototype->get_color();
  if (!keep_color) {
    for (auto level = chain.rbegin(); level != chain.rend(); ++level) {
      if (!level->array->colors.empty()) {
        color = level->array->colors[level->element];
        break;
      }
    }
  }
  object->set_color(color);

  static const ustring instance_id("instanceId");
  static const TypeDesc types[] = {TypeFloat, TypeFloat2, TypeVector, TypeFloat4};
  vector<ParamValue> attributes = prototype->attributes;
  for (ParamValue &attribute : attributes) {
    if (attribute.name() == instance_id) {
      const float value = float(flat);
      attribute = ParamValue(instance_id, TypeFloat, 1, &value);
    }
  }
  for (auto level = chain.rbegin(); level != chain.rend(); ++level) {
    for (const InstanceAttribute &attribute : level->array->attributes) {
      const bool known = std::any_of(attributes.begin(), attributes.end(), [&](const ParamValue &p) {
        return p.name() == attribute.name;
      });
      if (!known && attribute.width >= 1 && attribute.width <= 4) {
        attributes.emplace_back(attribute.name,
                                types[attribute.width - 1],
                                1,
                                &attribute.values[level->element * attribute.width]);
      }
    }
  }
  if (!same_attributes(attributes, object->attributes)) {
    object->attributes = std::move(attributes);
    object->tag_modified();
  }
}

CCL_NAMESPACE_END
