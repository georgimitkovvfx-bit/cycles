/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/render_settings.h"
#include "hydra/session.h"

HDCYCLES_NAMESPACE_OPEN_SCOPE

HdCyclesRenderSettings::HdCyclesRenderSettings(const SdfPath &bprimId) : HdRenderSettings(bprimId)
{
}

void HdCyclesRenderSettings::Finalize(HdRenderParam *renderParam)
{
  const SceneLock lock(renderParam);
  static_cast<HdCyclesSession *>(renderParam)->SetRenderSettingsAovs(GetId(), false, {}, {}, {});
  static_cast<HdCyclesSession *>(renderParam)->SetRenderSettingsMotionPass(GetId(), false, false);

  HdRenderSettings::Finalize(renderParam);
}

void HdCyclesRenderSettings::_Sync(HdSceneDelegate * /*sceneDelegate*/,
                                   HdRenderParam *renderParam,
                                   const HdDirtyBits *dirtyBits)
{
  if (!(*dirtyBits & (DirtyActive | DirtyRenderProducts))) {
    return;
  }

  std::vector<std::pair<std::string, std::string>> primvarAovs;
  std::vector<TfToken> idAovs;
  std::map<std::string, std::pair<std::string, TfToken>> vars;
  bool motionPass = false;
  for (const RenderProduct &product : GetRenderProducts()) {
    for (const RenderProduct::RenderVar &var : product.renderVars) {
      vars[var.varPath.GetName()] = {var.sourceName, var.sourceType};
      motionPass |= HdCyclesSession::GetPassType(TfToken(var.sourceName)) == PASS_MOTION;
      // AOVs are bound under the name of the render var prim
      const std::string primvar = HdCyclesSession::GetPrimvar(var.sourceName, var.sourceType);
      const std::pair<std::string, std::string> aov(var.varPath.GetName(), primvar);
      if (!primvar.empty() &&
          std::find(primvarAovs.begin(), primvarAovs.end(), aov) == primvarAovs.end())
      {
        primvarAovs.push_back(aov);
      }
      const TfToken idAov = HdCyclesSession::GetIdAov(TfToken(var.sourceName));
      if (!idAov.IsEmpty() && std::find(idAovs.begin(), idAovs.end(), idAov) == idAovs.end()) {
        idAovs.push_back(idAov);
      }
    }
  }

  const SceneLock lock(renderParam);
  static_cast<HdCyclesSession *>(renderParam)
      ->SetRenderSettingsAovs(
          GetId(), IsActive(), std::move(primvarAovs), std::move(idAovs), std::move(vars));
  static_cast<HdCyclesSession *>(renderParam)
      ->SetRenderSettingsMotionPass(GetId(), IsActive(), motionPass);
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
