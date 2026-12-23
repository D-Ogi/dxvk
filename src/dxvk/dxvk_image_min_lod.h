/* Copyright (c) 2026 D-Ogi */
/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#pragma once

#include <cmath>
#include <cstdint>

namespace dxvk {

  /**
   * \brief Resolved per-view minimum LOD clamp parameters
   */
  struct DxvkImageViewMinLodResult {
    bool     valid       = true;
    uint8_t  mipIndex    = 0u;
    uint8_t  mipCount    = 0u;
    uint16_t minLodFixed = 0u;
  };


  /**
   * \brief Sanitizes a D3D11 SetResourceMinLOD float argument
   *
   * Negative values and NaN collapse to 0.0f.
   */
  inline float dxvkSanitizeResourceMinLod(float minLod) {
    if (std::isnan(minLod) || minLod <= 0.0f)
      return 0.0f;

    return minLod;
  }


  /**
   * \brief Computes quantized 8.8 fixed-point minLod or integer mip fallback
   *
   * Follows Vulkan VUID-VkImageViewMinLodCreateInfoEXT-minLod-06456 and D3D11/12
   * per-resource clamping semantics: clamps at or below baseMipIndex leave the
   * view unclamped; clamps above the view's last accessible mip (including +Inf
   * and FLT_MAX) mark the view invalid so callers bind a NULL sampled descriptor.
   */
  inline DxvkImageViewMinLodResult dxvkComputeImageViewMinLod(
          float    resourceMinLod,
          uint8_t  baseMipIndex,
          uint8_t  mipCount,
          bool     hasExtImageViewMinLod) {
    DxvkImageViewMinLodResult result = { true, baseMipIndex, mipCount, 0u };

    if (mipCount == 0u) {
      result.valid = false;
      return result;
    }

    if (std::isnan(resourceMinLod) || resourceMinLod <= float(baseMipIndex))
      return result;

    const uint32_t maxLevel = uint32_t(baseMipIndex) + uint32_t(mipCount) - 1u;
    if (maxLevel > 255u) {
      result.valid = false;
      return result;
    }

    // Reject non-finite values and any clamp strictly past maxLevel before
    // quantization so sub-LSB values (e.g. 4.001f on 0..4, 0.001f on 0..0)
    // cannot round down into a valid mip and lroundf() cannot overflow.
    if (!std::isfinite(resourceMinLod) || resourceMinLod > float(maxLevel)) {
      result.valid = false;
      return result;
    }

    const long fixed = std::lroundf(resourceMinLod * 256.0f);
    if (fixed > long(maxLevel << 8) || fixed > 0xFFFFl) {
      result.valid = false;
      return result;
    }

    if (fixed <= long(uint32_t(baseMipIndex) << 8))
      return result;

    if (hasExtImageViewMinLod) {
      result.minLodFixed = uint16_t(fixed);
    } else {
      const uint32_t clampBase = uint32_t(fixed >> 8);
      const uint32_t endLevel = uint32_t(baseMipIndex) + uint32_t(mipCount);
      result.mipIndex = uint8_t(clampBase);
      result.mipCount = uint8_t(endLevel - clampBase);
    }

    return result;
  }

}
