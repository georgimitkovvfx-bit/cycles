/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

CCL_NAMESPACE_BEGIN

/* USDNODES: OptiX allows an IAS update only with the original instance count and the same child handle in every
 * slot (OptiX 9 guide › Dynamic updates; transforms, masks, flags, SBT offsets and ids may change). Compare the final
 * traceable list, including any nested IAS, rather than the number of scene objects. No SDK needed to test. */
class OptiXTlasLayout {
 private:
  std::vector<uint64_t> children_;

 public:
  template<typename Instance>
  bool compatible(const Instance *instances, const size_t count) const
  {
    if (count == 0 || count != children_.size()) {
      return false;
    }
    for (size_t i = 0; i < count; i++) {
      if (instances[i].traversableHandle != children_[i]) {
        return false;
      }
    }
    return true;
  }

  template<typename Instance> void remember(const Instance *instances, const size_t count)
  {
    children_.resize(count);
    for (size_t i = 0; i < count; i++) {
      children_[i] = instances[i].traversableHandle;
    }
  }

  void invalidate()
  {
    children_.clear();
  }
};

CCL_NAMESPACE_END
