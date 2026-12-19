/* SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "bvh/optix_tlas.h"

CCL_NAMESPACE_BEGIN

TEST(OptiXTlasLayout, transform_only)
{
  struct Instance {
    uint64_t traversableHandle;
    float translation;
  };
  Instance instances[] = {{11, 0}, {22, 1}, {11, 2}};
  OptiXTlasLayout layout;
  EXPECT_FALSE(layout.compatible(instances, 0));
  EXPECT_FALSE(layout.compatible(instances, 3));
  layout.remember(instances, 3);
  instances[0].translation = 5;
  EXPECT_TRUE(layout.compatible(instances, 3));
  EXPECT_FALSE(layout.compatible(instances, 2));
  std::swap(instances[1], instances[2]);
  EXPECT_FALSE(layout.compatible(instances, 3));
  std::swap(instances[1], instances[2]);
  instances[2].traversableHandle = 33;
  EXPECT_FALSE(layout.compatible(instances, 3));
  layout.remember(instances, 3);
  EXPECT_TRUE(layout.compatible(instances, 3));
  layout.invalidate();
  EXPECT_FALSE(layout.compatible(instances, 3));
}

CCL_NAMESPACE_END
