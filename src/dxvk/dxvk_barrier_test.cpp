// Copyright (c) 2026 D-Ogi
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// PROVENANCE: DXVK fork D-Ogi/dxvk, zlib/libpng licence (see LICENSE).
//
// Host test of DxvkBarrierBatch image barrier preservation for shared images
// written by shaders (UAV / storage image writes in GENERAL -> GENERAL layout).
// Drives DxvkBarrierBatch directly without a Vulkan device or GPU.
// Prints "PASSED: 0 failure(s)" or "FAILED: <n> failure(s)" and returns 0 or 1.

#include <cstdint>
#include <cstdio>
#include <type_traits>

#include "dxvk_barrier.h"

namespace dxvk {

  // Every binary that links the engine owns the logger of its process.
  // requireLogPath keeps the test from writing a file of its own.
  Logger Logger::s_instance("dxvk_barrier_test.log", true);

}

namespace {

  int g_failures = 0;

  void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok" : "FAIL", what);

    if (!ok)
      g_failures++;
  }


  template<typename T = VkImage>
  T makeFakeImageHandle(uintptr_t tag) {
    if constexpr (std::is_pointer_v<T>)
      return reinterpret_cast<T>(tag);
    else
      return static_cast<T>(tag);
  }


  VkImageMemoryBarrier2 makeImageBarrier(
          VkImage                   image,
          VkImageLayout             oldLayout,
          VkImageLayout             newLayout,
          VkPipelineStageFlags2     srcStages,
          VkAccessFlags2            srcAccess,
          VkPipelineStageFlags2     dstStages,
          VkAccessFlags2            dstAccess) {
    VkImageMemoryBarrier2 barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
    barrier.srcStageMask = srcStages;
    barrier.srcAccessMask = srcAccess;
    barrier.dstStageMask = dstStages;
    barrier.dstAccessMask = dstAccess;
    barrier.oldLayout = oldLayout;
    barrier.newLayout = newLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.baseMipLevel = 0u;
    barrier.subresourceRange.levelCount = 1u;
    barrier.subresourceRange.baseArrayLayer = 0u;
    barrier.subresourceRange.layerCount = 1u;
    return barrier;
  }


  // Case 1 (failing-first core): shared image written by a shader in GENERAL -> GENERAL
  // must stay an explicit VkImageMemoryBarrier2 carrying the shader-write source access.
  void testSharedImageShaderWritePreserved() {
    const VkImage fakeImg = makeFakeImageHandle(0x12340000u);

    { dxvk::DxvkBarrierBatch batch(dxvk::DxvkCmdBuffer::ExecBuffer);
      auto barrier = makeImageBarrier(
        fakeImg,
        VK_IMAGE_LAYOUT_GENERAL,
        VK_IMAGE_LAYOUT_GENERAL,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        VK_ACCESS_2_SHADER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);

      bool keep = dxvk::DxvkBarrierBatch::shouldKeepImageBarrier(true, barrier.srcAccessMask);
      check(keep, "shared shader write (SHADER_WRITE): shouldKeepImageBarrier returns true");

      batch.addImageBarrier(barrier, keep);

      const auto& imgBarriers = batch.imageBarriers();
      check(imgBarriers.size() == 1u,
        "shared shader write (SHADER_WRITE): preserved as image barrier");
      if (imgBarriers.size() == 1u) {
        check(imgBarriers[0].image == fakeImg,
          "shared shader write (SHADER_WRITE): keeps image handle");
        check(imgBarriers[0].oldLayout == VK_IMAGE_LAYOUT_GENERAL
           && imgBarriers[0].newLayout == VK_IMAGE_LAYOUT_GENERAL,
          "shared shader write (SHADER_WRITE): keeps GENERAL -> GENERAL layout");
        check((imgBarriers[0].srcAccessMask & VK_ACCESS_2_SHADER_WRITE_BIT) != 0u,
          "shared shader write (SHADER_WRITE): keeps shader write srcAccessMask");
      }
      check(batch.memoryBarrier().srcAccessMask == 0u
         && batch.memoryBarrier().srcStageMask == 0u
         && batch.memoryBarrier().dstStageMask == 0u,
        "shared shader write (SHADER_WRITE): not collapsed into memory barrier");
    }

    { dxvk::DxvkBarrierBatch batch(dxvk::DxvkCmdBuffer::ExecBuffer);
      auto barrier = makeImageBarrier(
        fakeImg,
        VK_IMAGE_LAYOUT_GENERAL,
        VK_IMAGE_LAYOUT_GENERAL,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);

      bool keep = dxvk::DxvkBarrierBatch::shouldKeepImageBarrier(true, barrier.srcAccessMask);
      check(keep, "shared shader write (SHADER_STORAGE_WRITE): shouldKeepImageBarrier returns true");

      batch.addImageBarrier(barrier, keep);

      const auto& imgBarriers = batch.imageBarriers();
      check(imgBarriers.size() == 1u,
        "shared shader write (SHADER_STORAGE_WRITE): preserved as image barrier");
      if (imgBarriers.size() == 1u) {
        check(imgBarriers[0].image == fakeImg,
          "shared shader write (SHADER_STORAGE_WRITE): keeps image handle");
        check(imgBarriers[0].oldLayout == VK_IMAGE_LAYOUT_GENERAL
           && imgBarriers[0].newLayout == VK_IMAGE_LAYOUT_GENERAL,
          "shared shader write (SHADER_STORAGE_WRITE): keeps GENERAL -> GENERAL layout");
        check((imgBarriers[0].srcAccessMask & VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT) != 0u,
          "shared shader write (SHADER_STORAGE_WRITE): keeps storage write srcAccessMask");
      }
      check(batch.memoryBarrier().srcAccessMask == 0u
         && batch.memoryBarrier().srcStageMask == 0u
         && batch.memoryBarrier().dstStageMask == 0u,
        "shared shader write (SHADER_STORAGE_WRITE): not collapsed into memory barrier");
    }
  }


  // Case 2 (read-only SRV deadlock guard): shared image with read-only srcAccess
  // must collapse into the global memory barrier even when dstAccess includes
  // VK_ACCESS_2_SHADER_WRITE_BIT (as UAV-capable swapchain backbuffers always do).
  void testSharedImageReadOnlySrvCollapses() {
    const VkImage fakeImg = makeFakeImageHandle(0x12340000u);

    dxvk::DxvkBarrierBatch batch(dxvk::DxvkCmdBuffer::ExecBuffer);
    auto barrier = makeImageBarrier(
      fakeImg,
      VK_IMAGE_LAYOUT_GENERAL,
      VK_IMAGE_LAYOUT_GENERAL,
      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
      VK_ACCESS_2_SHADER_READ_BIT,
      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      VK_ACCESS_2_SHADER_WRITE_BIT);

    bool keep = dxvk::DxvkBarrierBatch::shouldKeepImageBarrier(true, barrier.srcAccessMask);
    check(!keep, "shared read-only SRV: shouldKeepImageBarrier returns false");

    batch.addImageBarrier(barrier, keep);

    check(batch.imageBarriers().empty(),
      "shared read-only SRV: collapses to global memory barrier");
    check((batch.memoryBarrier().dstAccessMask & VK_ACCESS_2_SHADER_WRITE_BIT) != 0u,
      "shared read-only SRV: dstAccessMask folded into memory barrier");
  }


  // Case 3 (private texture perf guard): non-shared image written by a shader
  // in GENERAL -> GENERAL must keep collapsing into the global memory barrier.
  void testPrivateImageShaderWriteCollapses() {
    const VkImage fakeImg = makeFakeImageHandle(0x56780000u);

    dxvk::DxvkBarrierBatch batch(dxvk::DxvkCmdBuffer::ExecBuffer);
    auto barrier = makeImageBarrier(
      fakeImg,
      VK_IMAGE_LAYOUT_GENERAL,
      VK_IMAGE_LAYOUT_GENERAL,
      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      VK_ACCESS_2_SHADER_WRITE_BIT,
      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
      VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);

    bool keep = dxvk::DxvkBarrierBatch::shouldKeepImageBarrier(false, barrier.srcAccessMask);
    check(!keep, "private shader write: shouldKeepImageBarrier returns false");

    batch.addImageBarrier(barrier, keep);

    check(batch.imageBarriers().empty(),
      "private shader write: collapses to global memory barrier");
    check((batch.memoryBarrier().srcAccessMask & VK_ACCESS_2_SHADER_WRITE_BIT) != 0u,
      "private shader write: srcAccessMask folded into memory barrier");
  }


  // Case 4 (layout transition unchanged): UNDEFINED -> GENERAL on a non-shared
  // image must remain in imageBarriers().
  void testLayoutTransitionPreserved() {
    const VkImage fakeImg = makeFakeImageHandle(0x9abc0000u);

    dxvk::DxvkBarrierBatch batch(dxvk::DxvkCmdBuffer::ExecBuffer);
    auto barrier = makeImageBarrier(
      fakeImg,
      VK_IMAGE_LAYOUT_UNDEFINED,
      VK_IMAGE_LAYOUT_GENERAL,
      VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
      VK_ACCESS_2_NONE,
      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      VK_ACCESS_2_SHADER_WRITE_BIT);

    bool keep = dxvk::DxvkBarrierBatch::shouldKeepImageBarrier(false, barrier.srcAccessMask);
    check(!keep, "layout transition: shouldKeepImageBarrier returns false");

    batch.addImageBarrier(barrier, keep);

    const auto& imgBarriers = batch.imageBarriers();
    check(imgBarriers.size() == 1u,
      "layout transition: preserved as image barrier");
    if (imgBarriers.size() == 1u) {
      check(imgBarriers[0].image == fakeImg,
        "layout transition: keeps image handle");
      check(imgBarriers[0].oldLayout == VK_IMAGE_LAYOUT_UNDEFINED
         && imgBarriers[0].newLayout == VK_IMAGE_LAYOUT_GENERAL,
        "layout transition: keeps UNDEFINED -> GENERAL layout");
    }
  }


  // Case 5 (region write path): verify shouldKeepImageBarrier policy for
  // accessImageRegion inputs and explicit subresource range preservation.
  void testRegionWritePolicy() {
    check(dxvk::DxvkBarrierBatch::shouldKeepImageBarrier(true, VK_ACCESS_2_SHADER_WRITE_BIT),
      "region policy: shared + SHADER_WRITE -> true");
    check(dxvk::DxvkBarrierBatch::shouldKeepImageBarrier(true, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT),
      "region policy: shared + SHADER_STORAGE_WRITE -> true");
    check(dxvk::DxvkBarrierBatch::shouldKeepImageBarrier(
        true, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT),
      "region policy: shared + SHADER_READ|SHADER_WRITE -> true");
    check(!dxvk::DxvkBarrierBatch::shouldKeepImageBarrier(false, VK_ACCESS_2_SHADER_WRITE_BIT),
      "region policy: private + SHADER_WRITE -> false");
    check(!dxvk::DxvkBarrierBatch::shouldKeepImageBarrier(false, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT),
      "region policy: private + SHADER_STORAGE_WRITE -> false");
    check(!dxvk::DxvkBarrierBatch::shouldKeepImageBarrier(true, VK_ACCESS_2_SHADER_READ_BIT),
      "region policy: shared + read-only SHADER_READ -> false");
    check(!dxvk::DxvkBarrierBatch::shouldKeepImageBarrier(true, VK_ACCESS_2_TRANSFER_WRITE_BIT),
      "region policy: shared + TRANSFER_WRITE -> false");
    check(!dxvk::DxvkBarrierBatch::shouldKeepImageBarrier(true, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT),
      "region policy: shared + COLOR_ATTACHMENT_WRITE -> false");
    check(!dxvk::DxvkBarrierBatch::shouldKeepImageBarrier(true, VK_ACCESS_2_MEMORY_WRITE_BIT),
      "region policy: shared + MEMORY_WRITE -> false");
    check(!dxvk::DxvkBarrierBatch::shouldKeepImageBarrier(true, VK_ACCESS_2_NONE),
      "region policy: shared + NONE -> false");

    const VkImage fakeImg = makeFakeImageHandle(0xdef00000u);
    VkImageSubresourceLayers layers = { };
    layers.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    layers.mipLevel = 2u;
    layers.baseArrayLayer = 1u;
    layers.layerCount = 3u;

    dxvk::DxvkBarrierBatch batch(dxvk::DxvkCmdBuffer::ExecBuffer);
    auto barrier = makeImageBarrier(
      fakeImg,
      VK_IMAGE_LAYOUT_GENERAL,
      VK_IMAGE_LAYOUT_GENERAL,
      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      VK_ACCESS_2_SHADER_WRITE_BIT,
      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
      VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
    barrier.subresourceRange = dxvk::vk::makeSubresourceRange(layers);

    bool keep = dxvk::DxvkBarrierBatch::shouldKeepImageBarrier(true, barrier.srcAccessMask);
    batch.addImageBarrier(barrier, keep);

    const auto& imgBarriers = batch.imageBarriers();
    check(imgBarriers.size() == 1u,
      "region write: preserved as image barrier");
    if (imgBarriers.size() == 1u) {
      const auto& range = imgBarriers[0].subresourceRange;
      check(range.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT
         && range.baseMipLevel == 2u
         && range.levelCount == 1u
         && range.baseArrayLayer == 1u
         && range.layerCount == 3u,
        "region write: preserves subresource range");
    }
  }

  // Case 6: addMemoryBarrier preserves 64-bit sync2 shader storage access bits.
  void testMemoryBarrierPreservesAccess2Bits() {
    dxvk::DxvkBarrierBatch batch(dxvk::DxvkCmdBuffer::ExecBuffer);

    VkMemoryBarrier2 barrier = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    barrier.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;

    batch.addMemoryBarrier(barrier);

    check((batch.memoryBarrier().srcAccessMask & VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT) != 0u,
      "memory barrier: preserves VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT in srcAccessMask");
    check((batch.memoryBarrier().dstAccessMask & VK_ACCESS_2_SHADER_STORAGE_READ_BIT) != 0u,
      "memory barrier: preserves VK_ACCESS_2_SHADER_STORAGE_READ_BIT in dstAccessMask");
    check((batch.memoryBarrier().dstAccessMask & VK_ACCESS_2_SHADER_SAMPLED_READ_BIT) != 0u,
      "memory barrier: preserves VK_ACCESS_2_SHADER_SAMPLED_READ_BIT in dstAccessMask");
  }

}


int main() {
  testSharedImageShaderWritePreserved();
  testSharedImageReadOnlySrvCollapses();
  testPrivateImageShaderWriteCollapses();
  testLayoutTransitionPreserved();
  testRegionWritePolicy();
  testMemoryBarrierPreservesAccess2Bits();

  std::printf("%s: %d failure(s)\n", g_failures ? "FAILED" : "PASSED", g_failures);
  return g_failures ? 1 : 0;
}
