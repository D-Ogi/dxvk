/* Copyright (c) 2026 D-Ogi */
/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#pragma once

#include <cstdint>

namespace dxvk {

  /**
   * \brief Inputs for upfront depth-stencil shader-read usage selection
   *
   * Private non-relocatable depth-stencil images (sparse or host-visible)
   * cannot be recreated lazily by ensureImageCompatibility() when
   * copyImageToBufferCs() or copyImageFb() needs VK_IMAGE_USAGE_SAMPLED_BIT.
   * Externally shared images are excluded because their VkImageCreateInfo
   * usage must match the external producer or consumer.
   */
  struct DxvkUpfrontDepthSampledInput {
    bool isDepthStencil  = false;
    bool hasSampledUsage = false;
    bool isSparse        = false;
    bool isHostVisible   = false;
    bool isShared        = false;
  };


  /**
   * \brief Device format-limit check inputs for adding VK_IMAGE_USAGE_SAMPLED_BIT
   */
  struct DxvkUpfrontDepthSampledLimits {
    bool     hasFormatLimits       = false;
    bool     hasSampledFeature     = false;
    uint32_t extentWidth           = 0u;
    uint32_t extentHeight          = 0u;
    uint32_t extentDepth           = 0u;
    uint32_t maxExtentWidth        = 0u;
    uint32_t maxExtentHeight       = 0u;
    uint32_t maxExtentDepth        = 0u;
    uint32_t mipLevels             = 0u;
    uint32_t maxMipLevels          = 0u;
    uint32_t numLayers             = 0u;
    uint32_t maxArrayLayers        = 0u;
    uint32_t sampleCount           = 0u;
    uint32_t supportedSampleCounts = 0u;
  };


  /**
   * \brief Determines whether a depth-stencil image needs SAMPLED_BIT at creation
   */
  inline bool dxvkNeedsUpfrontDepthSampledUsage(const DxvkUpfrontDepthSampledInput& in) {
    if (!in.isDepthStencil || in.hasSampledUsage || in.isShared)
      return false;

    return in.isSparse || in.isHostVisible;
  }


  /**
   * \brief Checks whether device format limits allow enabling SAMPLED_BIT upfront
   */
  inline bool dxvkCanEnableUpfrontDepthSampledUsage(const DxvkUpfrontDepthSampledLimits& lim) {
    if (!lim.hasFormatLimits || !lim.hasSampledFeature)
      return false;

    if (lim.extentWidth == 0u || lim.extentHeight == 0u || lim.extentDepth == 0u ||
        lim.mipLevels == 0u || lim.numLayers == 0u || lim.sampleCount == 0u)
      return false;

    // VkSampleCountFlagBits must be a single power-of-two bit.
    if ((lim.sampleCount & (lim.sampleCount - 1u)) != 0u)
      return false;

    if (lim.extentWidth > lim.maxExtentWidth ||
        lim.extentHeight > lim.maxExtentHeight ||
        lim.extentDepth > lim.maxExtentDepth)
      return false;

    if (lim.mipLevels > lim.maxMipLevels ||
        lim.numLayers > lim.maxArrayLayers)
      return false;

    if ((lim.supportedSampleCounts & lim.sampleCount) != lim.sampleCount)
      return false;

    return true;
  }

}
