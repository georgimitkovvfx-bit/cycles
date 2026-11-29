/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"

#include <pxr/imaging/geomUtil/cuboidMeshGenerator.h>
#include <pxr/imaging/hd/filteringSceneIndex.h>
#include <pxr/imaging/hd/overlayContainerDataSource.h>
#include <pxr/imaging/hd/primvarSchema.h>
#include <pxr/imaging/hd/primvarsSchema.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/tokens.h>

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* Gives the meshes HdsiImplicitSurfaceSceneIndex makes of Cubes their face normals (uniform), which it leaves out:
 * its cube shares 8 corners, and smoothing them darkened every face (the delegate renders uniform normals flat,
 * patch 0017). Its other shapes have their own cap points, so smooth normals are right there. ``shapes`` is the
 * scene before the conversion: there the prim is still a cube. Used by cycles_usd_render and HdCyclesStageScene. */
class CubeNormalsSceneIndex : public HdSingleInputFilteringSceneIndexBase {
 public:
  static TfRefPtr<CubeNormalsSceneIndex> New(const HdSceneIndexBaseRefPtr &input,
                                             const HdSceneIndexBaseRefPtr &shapes)
  {
    return TfCreateRefPtr(new CubeNormalsSceneIndex(input, shapes));
  }

  HdSceneIndexPrim GetPrim(const SdfPath &path) const override
  {
    HdSceneIndexPrim prim = _GetInputSceneIndex()->GetPrim(path);
    if (prim.primType != HdPrimTypeTokens->mesh || !prim.dataSource ||
        _shapes->GetPrim(path).primType != HdPrimTypeTokens->cube)
    {
      return prim;
    }
    static const HdContainerDataSourceHandle normals = [] {
      VtVec3fArray values(GeomUtilCuboidMeshGenerator::ComputeNumNormals());
      GeomUtilCuboidMeshGenerator::GenerateNormals(values.begin());
      return HdRetainedContainerDataSource::New(
          HdPrimvarsSchema::GetSchemaToken(),
          HdRetainedContainerDataSource::New(
              HdTokens->normals,
              HdPrimvarSchema::Builder()
                  .SetPrimvarValue(HdRetainedTypedSampledDataSource<VtVec3fArray>::New(values))
                  .SetInterpolation(
                      HdPrimvarSchema::BuildInterpolationDataSource(HdPrimvarSchemaTokens->uniform))
                  .SetRole(HdPrimvarSchema::BuildRoleDataSource(HdPrimvarSchemaTokens->normal))
                  .Build()));
    }();
    prim.dataSource = HdOverlayContainerDataSource::New(normals, prim.dataSource);
    return prim;
  }

  SdfPathVector GetChildPrimPaths(const SdfPath &path) const override
  {
    return _GetInputSceneIndex()->GetChildPrimPaths(path);
  }

 protected:
  CubeNormalsSceneIndex(const HdSceneIndexBaseRefPtr &input, const HdSceneIndexBaseRefPtr &shapes)
      : HdSingleInputFilteringSceneIndexBase(input), _shapes(shapes)
  {
  }

  void _PrimsAdded(const HdSceneIndexBase & /*sender*/,
                   const HdSceneIndexObserver::AddedPrimEntries &entries) override
  {
    _SendPrimsAdded(entries);
  }
  void _PrimsRemoved(const HdSceneIndexBase & /*sender*/,
                     const HdSceneIndexObserver::RemovedPrimEntries &entries) override
  {
    _SendPrimsRemoved(entries);
  }
  void _PrimsDirtied(const HdSceneIndexBase & /*sender*/,
                     const HdSceneIndexObserver::DirtiedPrimEntries &entries) override
  {
    _SendPrimsDirtied(entries);
  }

 private:
  HdSceneIndexBaseRefPtr _shapes;
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE
