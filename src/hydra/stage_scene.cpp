/* SPDX-FileCopyrightText: 2026 USD Nodes
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/stage_scene.h"
#include "hydra/cube_normals_scene_index.h"
#include "hydra/render_delegate.h"
#include "hydra/resync_scene_index.h"
#include "hydra/scene_indices.h"

#include "util/unique_ptr.h"

#include <pxr/imaging/hd/legacyTaskFactory.h>
#include <pxr/imaging/hd/legacyTaskSchema.h>
#include <pxr/imaging/hd/mergingSceneIndex.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/retainedSceneIndex.h>
#include <pxr/imaging/hd/rprimCollection.h>
#include <pxr/imaging/hd/task.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/imaging/hdsi/extComputationPrimvarPruningSceneIndex.h>
#include <pxr/imaging/hdsi/implicitSurfaceSceneIndex.h>
#include <pxr/usd/usdGeom/metrics.h>
#include <pxr/usdImaging/usdImaging/materialBindingsResolvingSceneIndex.h>
#include <pxr/usdImaging/usdImaging/sceneIndices.h>
#include <pxr/usdImaging/usdImaging/stageSceneIndex.h>

HDCYCLES_NAMESPACE_OPEN_SCOPE

namespace {

/* Gives the render index its render tags (geometry and render purposes: what a final render shows). */
class StageSceneTask : public HdTask {
 public:
  StageSceneTask(HdSceneDelegate * /*delegate*/, const SdfPath &id)
      : HdTask(id), tags({HdRenderTagTokens->geometry, HdRenderTagTokens->render})
  {
  }

 protected:
  void Sync(HdSceneDelegate * /*delegate*/, HdTaskContext * /*ctx*/, HdDirtyBits * /*dirtyBits*/) override {}
  void Prepare(HdTaskContext * /*ctx*/, HdRenderIndex * /*render_index*/) override {}
  void Execute(HdTaskContext * /*ctx*/) override {}

  const TfTokenVector &GetRenderTags() const override
  {
    return tags;
  }

  TfTokenVector tags;
};

}  // namespace

struct HdCyclesStageScene::Impl {
  UsdStageRefPtr stage;
  /* Destroyed after the render index, which removes its prims through it. */
  unique_ptr<HdCyclesDelegate> delegate;
  unique_ptr<HdRenderIndex> render_index;
  UsdImagingStageSceneIndexRefPtr stage_si;
  HdRprimCollection collection;
  SdfPath task_path{"/_hdCyclesStageScene/Task"};
};

HdCyclesStageScene::HdCyclesStageScene(Session *session, const UsdStageRefPtr &stage)
    : impl(make_unique<Impl>())
{
  impl->stage = stage;

  HdRenderSettingsMap settings;
  settings[HdCyclesRenderSettingsTokens->stageMetersPerUnit] = VtValue(UsdGeomGetStageMetersPerUnit(stage));
  settings[HdCyclesRenderSettingsTokens->stageUpAxis] = VtValue(UsdGeomGetStageUpAxis(stage));
  impl->delegate = make_unique<HdCyclesDelegate>(settings, session, false, true);
  impl->render_index.reset(HdRenderIndex::New(impl->delegate.get(), {}));

  /* As cycles_usd_render: USD's standard chain (native and point instancing, draw modes, flattening), the delegate's
   * scene indices (made here, not registered: the host may load the Hydra plugin too), resolved material bindings,
   * implicit shapes as meshes (the delegate draws meshes only) with the cubes' face normals. */
  UsdImagingCreateSceneIndicesInfo create_info;
  const UsdImagingSceneIndices scene_indices = UsdImagingCreateSceneIndices(create_info);
  impl->stage_si = scene_indices.stageSceneIndex;
  if (scene_indices.postInstancingNoticeBatchingSceneIndex) {
    /* Every change at once: a frame's time change must reach the render index before it syncs. */
    scene_indices.postInstancingNoticeBatchingSceneIndex->SetBatchingEnabled(false);
  }
  HdSceneIndexBaseRefPtr filtered = HdCyclesAppendSceneIndices(scene_indices.finalSceneIndex);
  if (const HdCyclesResyncSceneIndexRefPtr resync = TfDynamic_cast<HdCyclesResyncSceneIndexRefPtr>(filtered)) {
    resync->SetTimeCodesPerSecond(stage->GetTimeCodesPerSecond());
  }
  filtered = HdSiExtComputationPrimvarPruningSceneIndex::New(filtered);
  filtered = UsdImagingMaterialBindingsResolvingSceneIndex::New(filtered, nullptr);
  const HdSceneIndexBaseRefPtr shapes = filtered;
  const HdDataSourceBaseHandle to_mesh = HdRetainedTypedSampledDataSource<TfToken>::New(
      HdsiImplicitSurfaceSceneIndexTokens->toMesh);
  filtered = HdsiImplicitSurfaceSceneIndex::New(filtered,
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
  filtered = CubeNormalsSceneIndex::New(filtered, shapes);

  const SdfPath root = SdfPath::AbsoluteRootPath();
  impl->collection = HdRprimCollection(HdTokens->geometry, HdReprSelector(HdReprTokens->smoothHull));
  impl->collection.SetRootPath(root);
  const TfTokenVector render_tags = {HdRenderTagTokens->geometry, HdRenderTagTokens->render};
  HdContainerDataSourceHandle task_ds =
      HdLegacyTaskSchema::Builder()
          .SetFactory(HdRetainedTypedSampledDataSource<HdLegacyTaskFactorySharedPtr>::New(
              HdMakeLegacyTaskFactory<StageSceneTask>()))
          .SetCollection(HdRetainedTypedSampledDataSource<HdRprimCollection>::New(impl->collection))
          .SetRenderTags(HdRetainedTypedSampledDataSource<TfTokenVector>::New(render_tags))
          .Build();
  HdRetainedSceneIndexRefPtr task_si = HdRetainedSceneIndex::New();
  task_si->AddPrims({{impl->task_path,
                      HdPrimTypeTokens->task,
                      HdRetainedContainerDataSource::New(HdLegacyTaskSchema::GetSchemaToken(), task_ds)}});

  HdMergingSceneIndexRefPtr merging_si = HdMergingSceneIndex::New();
  merging_si->AddInputScene(filtered, root);
  merging_si->AddInputScene(task_si, root);
  impl->render_index->InsertSceneIndex(merging_si, root, false);
  impl->stage_si->SetStage(stage);
}

HdCyclesStageScene::~HdCyclesStageScene()
{
  /* The render index removes its prims (their nodes queued for deletion), then the delegate's session deletes them. */
  impl->render_index.reset();
  impl->delegate.reset();
}

void HdCyclesStageScene::sync(const double time)
{
  impl->stage_si->SetTime(UsdTimeCode(time));
  impl->stage_si->ApplyPendingUpdates();
  impl->render_index->EnqueueCollectionToSync(impl->collection);

  HdTaskContext task_context;
  HdTaskSharedPtrVector tasks;
  if (HdTaskSharedPtr const &task = impl->render_index->GetTask(impl->task_path)) {
    tasks.push_back(task);
  }
  impl->render_index->SyncAll(&tasks, &task_context);
  impl->delegate->CommitResources(&impl->render_index->GetChangeTracker());
}

const UsdStageRefPtr &HdCyclesStageScene::stage() const
{
  return impl->stage;
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
