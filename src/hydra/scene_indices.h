/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"

#include <pxr/imaging/hd/sceneIndex.h>

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* Registers the Cycles scene indices with HdSceneIndexPluginRegistry for the renderer "Cycles"
 * (all but the implicit surfaces, which plugin.cpp registers as a plugin class), once per
 * process. Call before the render index is created. */
void HdCyclesRegisterSceneIndices();

/* The same scene indices after ``input``, made here rather than through HdSceneIndexPluginRegistry: for a delegate
 * embedded in a host that may also load the Hydra plugin (Blender's Cycles with USD proxies, HdCyclesStageScene),
 * where registering them again would add every one twice to the plugin's chain. Keep both in step. */
PXR_NS::HdSceneIndexBaseRefPtr HdCyclesAppendSceneIndices(const PXR_NS::HdSceneIndexBaseRefPtr &input);

HDCYCLES_NAMESPACE_CLOSE_SCOPE
