// Copyright (c) 2026 D-Ogi
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "dxvk_image_usage_policy.h"

#include <cstdio>

namespace {

  int g_checks = 0;
  int g_failures = 0;

  void check(bool cond, const char* expr, int line) {
    g_checks++;
    if (!cond) {
      g_failures++;
      std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    }
  }

#define CHECK(x) check((x), #x, __LINE__)

  dxvk::DxvkUpfrontDepthSampledLimits makeValidLimits() {
    dxvk::DxvkUpfrontDepthSampledLimits lim = { };
    lim.hasFormatLimits       = true;
    lim.hasSampledFeature     = true;
    lim.extentWidth           = 256u;
    lim.extentHeight          = 256u;
    lim.extentDepth           = 1u;
    lim.maxExtentWidth        = 16384u;
    lim.maxExtentHeight       = 16384u;
    lim.maxExtentDepth        = 1u;
    lim.mipLevels             = 2u;
    lim.maxMipLevels          = 15u;
    lim.numLayers             = 1u;
    lim.maxArrayLayers        = 2048u;
    lim.sampleCount           = 1u;
    lim.supportedSampleCounts = 1u | 2u | 4u | 8u;
    return lim;
  }

  void testNeedDecision() {
    using dxvk::DxvkUpfrontDepthSampledInput;
    using dxvk::dxvkNeedsUpfrontDepthSampledUsage;

    // Relocatable depth-stencil image: preserve attachment-only fast path.
    {
      DxvkUpfrontDepthSampledInput in = { };
      in.isDepthStencil = true;
      CHECK(!dxvkNeedsUpfrontDepthSampledUsage(in));
    }

    // Sparse color image: copyImageToBufferHw uses transfer path, no forced SAMPLED_BIT.
    {
      DxvkUpfrontDepthSampledInput in = { };
      in.isDepthStencil = false;
      in.isSparse = true;
      CHECK(!dxvkNeedsUpfrontDepthSampledUsage(in));
    }

    // Sparse depth-stencil image already requesting SAMPLED_BIT: no extra work.
    {
      DxvkUpfrontDepthSampledInput in = { };
      in.isDepthStencil = true;
      in.hasSampledUsage = true;
      in.isSparse = true;
      CHECK(!dxvkNeedsUpfrontDepthSampledUsage(in));
    }

    // Externally shared depth-stencil images must never mutate VkImageUsageFlags
    // (opaque external memory compatibility requires matching producer/consumer usage).
    {
      DxvkUpfrontDepthSampledInput in = { };
      in.isDepthStencil = true;
      in.isShared = true;
      CHECK(!dxvkNeedsUpfrontDepthSampledUsage(in));
    }
    {
      DxvkUpfrontDepthSampledInput in = { };
      in.isDepthStencil = true;
      in.isSparse = true;
      in.isShared = true;
      CHECK(!dxvkNeedsUpfrontDepthSampledUsage(in));
    }
    {
      DxvkUpfrontDepthSampledInput in = { };
      in.isDepthStencil = true;
      in.isHostVisible = true;
      in.isShared = true;
      CHECK(!dxvkNeedsUpfrontDepthSampledUsage(in));
    }

    // Private non-relocatable depth-stencil images trigger upfront SAMPLED_BIT.
    {
      DxvkUpfrontDepthSampledInput in = { };
      in.isDepthStencil = true;
      in.isSparse = true;
      CHECK(dxvkNeedsUpfrontDepthSampledUsage(in));
    }
    {
      DxvkUpfrontDepthSampledInput in = { };
      in.isDepthStencil = true;
      in.isHostVisible = true;
      CHECK(dxvkNeedsUpfrontDepthSampledUsage(in));
    }
  }

  void testLimitValidation() {
    using dxvk::DxvkUpfrontDepthSampledLimits;
    using dxvk::dxvkCanEnableUpfrontDepthSampledUsage;

    // Baseline valid sparse 2D depth limits pass.
    CHECK(dxvkCanEnableUpfrontDepthSampledUsage(makeValidLimits()));

    // Valid MSAA power-of-two sample count passes.
    {
      auto lim = makeValidLimits();
      lim.sampleCount = 4u;
      CHECK(dxvkCanEnableUpfrontDepthSampledUsage(lim));
    }

    // Missing format limits or sampled feature bit refuses.
    {
      auto lim = makeValidLimits();
      lim.hasFormatLimits = false;
      CHECK(!dxvkCanEnableUpfrontDepthSampledUsage(lim));
    }
    {
      auto lim = makeValidLimits();
      lim.hasSampledFeature = false;
      CHECK(!dxvkCanEnableUpfrontDepthSampledUsage(lim));
    }

    // Zero dimensions, mip levels, layers, or sample count refuse.
    {
      auto lim = makeValidLimits();
      lim.extentWidth = 0u;
      CHECK(!dxvkCanEnableUpfrontDepthSampledUsage(lim));
    }
    {
      auto lim = makeValidLimits();
      lim.extentHeight = 0u;
      CHECK(!dxvkCanEnableUpfrontDepthSampledUsage(lim));
    }
    {
      auto lim = makeValidLimits();
      lim.extentDepth = 0u;
      CHECK(!dxvkCanEnableUpfrontDepthSampledUsage(lim));
    }
    {
      auto lim = makeValidLimits();
      lim.mipLevels = 0u;
      CHECK(!dxvkCanEnableUpfrontDepthSampledUsage(lim));
    }
    {
      auto lim = makeValidLimits();
      lim.numLayers = 0u;
      CHECK(!dxvkCanEnableUpfrontDepthSampledUsage(lim));
    }
    {
      auto lim = makeValidLimits();
      lim.sampleCount = 0u;
      CHECK(!dxvkCanEnableUpfrontDepthSampledUsage(lim));
    }

    // Multi-bit non-power-of-two sampleCount bitmask refuses.
    {
      auto lim = makeValidLimits();
      lim.sampleCount = 3u;
      CHECK(!dxvkCanEnableUpfrontDepthSampledUsage(lim));
    }

    // Exceeding any device limit refuses.
    {
      auto lim = makeValidLimits();
      lim.extentWidth = lim.maxExtentWidth + 1u;
      CHECK(!dxvkCanEnableUpfrontDepthSampledUsage(lim));
    }
    {
      auto lim = makeValidLimits();
      lim.extentHeight = lim.maxExtentHeight + 1u;
      CHECK(!dxvkCanEnableUpfrontDepthSampledUsage(lim));
    }
    {
      auto lim = makeValidLimits();
      lim.extentDepth = lim.maxExtentDepth + 1u;
      CHECK(!dxvkCanEnableUpfrontDepthSampledUsage(lim));
    }
    {
      auto lim = makeValidLimits();
      lim.mipLevels = lim.maxMipLevels + 1u;
      CHECK(!dxvkCanEnableUpfrontDepthSampledUsage(lim));
    }
    {
      auto lim = makeValidLimits();
      lim.numLayers = lim.maxArrayLayers + 1u;
      CHECK(!dxvkCanEnableUpfrontDepthSampledUsage(lim));
    }
    {
      auto lim = makeValidLimits();
      lim.sampleCount = 16u;
      CHECK(!dxvkCanEnableUpfrontDepthSampledUsage(lim));
    }
  }

}

int main() {
  testNeedDecision();
  testLimitValidation();
  std::printf("dxvk_image_usage_policy_test: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
