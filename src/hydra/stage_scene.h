/* SPDX-FileCopyrightText: 2026 USD Nodes
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"

#include "session/session.h"

#include <pxr/usd/usd/stage.h>

#include <memory>

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* A USD stage kept in a host's Cycles scene (USD Nodes ADR 0087 › F2: USD proxies in Blender's Cycles). Its prims
 * become nodes of the host's session through the Hydra delegate in embedded mode: the host keeps its world,
 * background, integrator, camera and light sets. sync() brings the scene up to the stage's changes since the last
 * one (Hydra's change tracking: a moved prim updates one transform). The host calls sync() and destroys this with
 * the scene locked, as it holds the lock during its own sync. */
class HdCyclesStageScene {
 public:
  HdCyclesStageScene(CCL_NS::Session *session, const PXR_NS::UsdStageRefPtr &stage);
  ~HdCyclesStageScene();

  HdCyclesStageScene(const HdCyclesStageScene &) = delete;
  HdCyclesStageScene &operator=(const HdCyclesStageScene &) = delete;

  void sync(double time);

  const PXR_NS::UsdStageRefPtr &stage() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl;
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE
