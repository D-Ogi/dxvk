/* Copyright (c) 2026 D-Ogi */
/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#pragma once

#include <cstddef>
#include <cstdint>

#include "dxvk_include.h"

namespace dxvk {

  constexpr const char*     Bc250TirQueryName              = "bc250GetTargetIndependentRasterizationContract";
  constexpr uint32_t        Bc250TirRevision               = 1u;
  constexpr VkStructureType VkStructureTypeBc250TirPipeline = VkStructureType(0x7fbc2503u);

  struct Bc250TirPipelineInfo {
    VkStructureType sType         = VkStructureTypeBc250TirPipeline;
    const void*     pNext         = nullptr;
    uint32_t        revision      = 0u;
    uint32_t        forcedSamples = 0u;
    uint32_t        outputSamples = 0u;
    uint32_t        outputMask    = 0u;
  };

  using PfnBc250TirQuery = VkResult (VKAPI_PTR*)(
          VkPhysicalDevice  physicalDevice,
          uint32_t          revision,
          size_t            structureSize);

  inline bool isValidBc250TirSamplePair(uint32_t forcedSamples, uint32_t outputSamples) {
    const bool validForced = forcedSamples == 1u
                          || forcedSamples == 4u
                          || forcedSamples == 8u
                          || forcedSamples == 16u;
    const bool validOutput = outputSamples == 1u
                          || outputSamples == 2u
                          || outputSamples == 4u
                          || outputSamples == 8u;
    return validForced && validOutput
        && forcedSamples != outputSamples
        && (forcedSamples == 1u || outputSamples == 1u);
  }

}
