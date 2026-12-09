/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

/* USD's default resolver, with cycles_usd_render's path maps and `${NAME}` variables applied to every asset path
 * first (path_map.h; USD Nodes plan 38 > E). A plugin of its own in a folder only cycles_usd_render registers, and it
 * names it the preferred resolver: Blender and Houdini, which load the delegate's plugins, never get it. */

#include "hydra/path_map.h"

#include <pxr/base/tf/getenv.h>
#include <pxr/usd/ar/defaultResolver.h>
#include <pxr/usd/ar/defineResolver.h>

PXR_NAMESPACE_OPEN_SCOPE

class CyclesPathMapResolver : public ArDefaultResolver {
 public:
  CyclesPathMapResolver() : map_(ccl::path_map::parse(TfGetenv(ccl::path_map::ENV))) {}

 protected:
  std::string _CreateIdentifier(const std::string &assetPath,
                                const ArResolvedPath &anchorAssetPath) const override
  {
    return ArDefaultResolver::_CreateIdentifier(mapped(assetPath), anchorAssetPath);
  }

  std::string _CreateIdentifierForNewAsset(const std::string &assetPath,
                                           const ArResolvedPath &anchorAssetPath) const override
  {
    return ArDefaultResolver::_CreateIdentifierForNewAsset(mapped(assetPath), anchorAssetPath);
  }

  ArResolvedPath _Resolve(const std::string &assetPath) const override
  {
    return ArDefaultResolver::_Resolve(mapped(assetPath));
  }

  ArResolvedPath _ResolveForNewAsset(const std::string &assetPath) const override
  {
    return ArDefaultResolver::_ResolveForNewAsset(mapped(assetPath));
  }

 private:
  /* Mapped before the default resolver sees it: on Linux it would anchor `X:/proj/a.usd` as a relative path. */
  std::string mapped(const std::string &assetPath) const
  {
    const std::string expanded = ccl::path_map::expand(assetPath);
    return map_.empty() ? expanded : ccl::path_map::apply(map_, expanded);
  }

  ccl::path_map::Map map_;
};

AR_DEFINE_RESOLVER(CyclesPathMapResolver, ArResolver);

PXR_NAMESPACE_CLOSE_SCOPE
