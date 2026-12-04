/* SPDX-FileCopyrightText: 2019 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2019-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#ifdef WITH_OPTIX

#  include "bvh/bvh.h"
#  include "bvh/params.h"

#  include "device/memory.h"

#  include "util/map.h"
#  include "util/transform.h"
#  include "util/unique_ptr.h"
#  include "util/vector.h"

CCL_NAMESPACE_BEGIN

class BVHOptiX : public BVH {
 public:
  Device *device;
  uint64_t traversable_handle;
  unique_ptr<device_only_memory<char>> as_data;
  unique_ptr<device_only_memory<char>> motion_transform_data;
  /* The TLAS's nested objects (USD Nodes ADR 0082 › E5): an IAS per instance array level, with its elements' motion
   * transforms, by the array's revision; freed with the TLAS (each is delayed freed by its destructor). The next build
   * of the TLAS takes those it would build the same: an edit elsewhere does not build a forest's again. */
  struct NestedLevel {
    uint64_t child;
    Transform object_tfm;
    uint visibility_mask, flags, sbt_offset;
    bool moving;
    unique_ptr<BVHOptiX> bvh;
  };
  unordered_multimap<uint64_t, NestedLevel> nested_levels;

  BVHOptiX(const BVHParams &params,
           const vector<Geometry *> &geometry,
           const vector<Object *> &objects,
           Device *device);
  ~BVHOptiX() override;
};

CCL_NAMESPACE_END

#endif /* WITH_OPTIX */
