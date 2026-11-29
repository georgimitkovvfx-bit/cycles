/* SPDX-FileCopyrightText: 2026 USD Nodes
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/stage_scene.h"
#include "hydra/render_delegate.h"

#include "util/unique_ptr.h"

#include <pxr/imaging/hd/flatteningSceneIndex.h>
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
#include <pxr/usd/usdGeom/metrics.h>
#include <pxr/usdImaging/usdImaging/flattenedDataSourceProviders.h>
#include <pxr/usdImaging/usdImaging/materialBindingsResolvingSceneIndex.h>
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

  /* As HdCyclesFileReader: skinning and other computations, flattening, resolved material bindings. */
  impl->stage_si = UsdImagingStageSceneIndex::New(nullptr);
  impl->stage_si->SetStage(stage);
  HdSceneIndexBaseRefPtr filtered = impl->stage_si;
  filtered = HdSiExtComputationPrimvarPruningSceneIndex::New(filtered);
  filtered = HdFlatteningSceneIndex::New(filtered, UsdImagingFlattenedDataSourceProviders());
  filtered = UsdImagingMaterialBindingsResolvingSceneIndex::New(filtered, nullptr);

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
