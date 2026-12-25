# SPDX-FileCopyrightText: 2026 Blender Foundation
#
# SPDX-License-Identifier: Apache-2.0

"""Frames of a stage as a viewer renders them, one after the other in one interactive session of the Hydra plugin
(USD's imaging engine as usdrecord runs it: no window, no GPU). The image is the last frame's.

    viewer_frames.py <stage> <image> <frame> [<frame> ...]        (run_tests.py: test_viewers_do_not_split_again)
"""

import sys

from pxr import Usd, UsdAppUtils, UsdGeom

path, image, *frames = sys.argv[1:]
stage = Usd.Stage.Open(path)
recorder = UsdAppUtils.FrameRecorder("HdCyclesPlugin", False)
recorder.SetImageWidth(96)
recorder.SetColorCorrectionMode("disabled")
camera = UsdGeom.Camera(stage.GetPrimAtPath("/world/cam"))
for frame in frames:
    if not recorder.Record(stage, camera, Usd.TimeCode(float(frame)), image):
        sys.exit(f"frame {frame} was not recorded")
