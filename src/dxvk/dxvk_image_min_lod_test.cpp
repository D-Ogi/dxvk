// Copyright (c) 2026 D-Ogi
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cmath>
#include <cfloat>
#include <cstdio>
#include <cstdint>
#include <limits>

#include "dxvk_image_min_lod.h"

namespace {

  unsigned g_checks = 0;
  unsigned g_failures = 0;

  void check(bool cond, const char* expr, int line) {
    g_checks++;
    if (!cond) {
      g_failures++;
      std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    }
  }

  #define CHECK(expr) check((expr), #expr, __LINE__)

  void testSanitize() {
    CHECK(dxvk::dxvkSanitizeResourceMinLod(0.0f) == 0.0f);
    CHECK(dxvk::dxvkSanitizeResourceMinLod(-0.0f) == 0.0f);
    CHECK(dxvk::dxvkSanitizeResourceMinLod(-1.25f) == 0.0f);
    CHECK(dxvk::dxvkSanitizeResourceMinLod(-std::numeric_limits<float>::infinity()) == 0.0f);
    CHECK(dxvk::dxvkSanitizeResourceMinLod(std::numeric_limits<float>::quiet_NaN()) == 0.0f);
    CHECK(dxvk::dxvkSanitizeResourceMinLod(4.0f) == 4.0f);
    CHECK(dxvk::dxvkSanitizeResourceMinLod(2.5f) == 2.5f);
    CHECK(dxvk::dxvkSanitizeResourceMinLod(FLT_MAX) == FLT_MAX);
  }

  void testExtMinLodSupported() {
    // Unclamped cases: <= baseMipIndex, negative, NaN.
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(0.0f, 0, 5, true);
      CHECK(r.valid && r.mipIndex == 0 && r.mipCount == 5 && r.minLodFixed == 0);
    }
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(-0.25f, 0, 5, true);
      CHECK(r.valid && r.mipIndex == 0 && r.mipCount == 5 && r.minLodFixed == 0);
    }
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(std::numeric_limits<float>::quiet_NaN(), 2, 3, true);
      CHECK(r.valid && r.mipIndex == 2 && r.mipCount == 3 && r.minLodFixed == 0);
    }
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(2.0f, 2, 3, true);
      CHECK(r.valid && r.mipIndex == 2 && r.mipCount == 3 && r.minLodFixed == 0);
    }

    // Exact HLK WGF11Filter case 1823: Num_Mips=5 (0..4), Resource_MinLOD=4.0.
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(4.0f, 0, 5, true);
      CHECK(r.valid && r.mipIndex == 0 && r.mipCount == 5 && r.minLodFixed == 4u * 256u);
    }

    // Sub-LSB just below maxLevel rounds to maxLevel and remains valid.
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(3.999f, 0, 5, true);
      CHECK(r.valid && r.mipIndex == 0 && r.mipCount == 5 && r.minLodFixed == 4u * 256u);
    }

    // Fractional clamp inside view range.
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(1.5f, 0, 5, true);
      CHECK(r.valid && r.mipIndex == 0 && r.mipCount == 5 && r.minLodFixed == 384u);
    }
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(3.25f, 2, 3, true);
      CHECK(r.valid && r.mipIndex == 2 && r.mipCount == 3 && r.minLodFixed == 832u);
    }

    // Sub-LSB delta above baseMipIndex rounds to baseMipIndex -> unclamped.
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(2.001f, 2, 3, true);
      CHECK(r.valid && r.mipIndex == 2 && r.mipCount == 3 && r.minLodFixed == 0u);
    }

    // Clamped-out cases: strictly > maxLevel (including sub-LSB), +Inf, FLT_MAX -> NULL descriptor.
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(std::nextafter(4.0f, 5.0f), 0, 5, true);
      CHECK(!r.valid);
    }
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(4.001f, 0, 5, true);
      CHECK(!r.valid);
    }
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(4.003f, 0, 5, true);
      CHECK(!r.valid);
    }
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(5.0f, 0, 5, true);
      CHECK(!r.valid);
    }
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(3.0f, 0, 3, true);
      CHECK(!r.valid);
    }
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(std::numeric_limits<float>::infinity(), 0, 5, true);
      CHECK(!r.valid);
    }
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(FLT_MAX, 0, 5, true);
      CHECK(!r.valid);
    }

    // Single-mip / MSAA view: 0.0f stays unclamped, any strictly positive clamp -> NULL.
    {
      auto r0 = dxvk::dxvkComputeImageViewMinLod(0.0f, 0, 1, true);
      CHECK(r0.valid && r0.minLodFixed == 0u);
      auto rEps = dxvk::dxvkComputeImageViewMinLod(std::nextafter(0.0f, 1.0f), 0, 1, true);
      CHECK(!rEps.valid);
      auto rSub = dxvk::dxvkComputeImageViewMinLod(0.001f, 0, 1, true);
      CHECK(!rSub.valid);
      auto r1 = dxvk::dxvkComputeImageViewMinLod(0.5f, 0, 1, true);
      CHECK(!r1.valid);
    }

    // Zero mipCount and out-of-range base+count defensive guards.
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(0.0f, 0, 0, true);
      CHECK(!r.valid);
    }
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(256.0f, 200, 100, true);
      CHECK(!r.valid);
    }
  }

  void testFallbackWithoutExt() {
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(4.0f, 0, 5, false);
      CHECK(r.valid && r.mipIndex == 4 && r.mipCount == 1 && r.minLodFixed == 0);
    }
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(1.75f, 0, 5, false);
      CHECK(r.valid && r.mipIndex == 1 && r.mipCount == 4 && r.minLodFixed == 0);
    }
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(0.5f, 0, 5, false);
      CHECK(r.valid && r.mipIndex == 0 && r.mipCount == 5 && r.minLodFixed == 0);
    }
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(3.5f, 2, 3, false);
      CHECK(r.valid && r.mipIndex == 3 && r.mipCount == 2 && r.minLodFixed == 0);
    }
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(4.001f, 0, 5, false);
      CHECK(!r.valid);
    }
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(0.001f, 0, 1, false);
      CHECK(!r.valid);
    }
    {
      auto r = dxvk::dxvkComputeImageViewMinLod(5.0f, 0, 5, false);
      CHECK(!r.valid);
    }
  }

}

int main() {
  testSanitize();
  testExtMinLodSupported();
  testFallbackWithoutExt();
  std::printf("dxvk_image_min_lod_test: %u checks, %u failures\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
