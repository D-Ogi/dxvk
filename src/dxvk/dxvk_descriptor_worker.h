/* Changes for Nagi (amdgpu-wddm): Copyright (c) 2026 D-Ogi. PolyForm Noncommercial License 1.0.0, see NOTICE. */

#pragma once

#include <array>

#include "dxvk_descriptor_heap.h"
#include "dxvk_pipelayout.h"

#include "../util/thread.h"

namespace dxvk {

  class DxvkDevice;
  class DxvkDescriptorCopyWorker;

  /**
   * \brief Buffer descriptor update
   *
   * Stores the address range and descriptor
   * metadata for a uniform buffer update.
   */
  struct DxvkDescriptorCopyBuffer {
    VkDeviceAddress gpuAddress      = 0u;
    uint32_t        size            = 0u;
    uint16_t        indexInSet      = 0u;
    uint16_t        descriptorType  = 0u;
  };


  /**
   * \brief Descriptor copy metadata
   *
   * Stores info for a single descriptor set update.
   */
  struct DxvkDescriptorCopyRange {
    const DxvkDescriptorSetLayout* layout = nullptr;
    void*    descriptorMemory = nullptr;
    uint32_t descriptorCount = 0u;
    uint32_t bufferCount = 0u;
  };


  /**
   * \brief Allocated descriptor copy
   *
   * Stores pointers to the allocated descriptor and
   * buffer arrays. Both arrays are tightly packed.
   */
  struct DxvkDescriptorCopy {
    const DxvkDescriptor** descriptors = nullptr;
    DxvkDescriptorCopyBuffer* buffers = nullptr;
  };


  /** Function type to process buffer descriptors */
  using WriteBufferDescriptorsFn = void (const DxvkDescriptorCopyWorker*, DxvkDescriptor*, uint32_t, const DxvkDescriptorCopyBuffer*);


  /**
   * \brief Per-descriptor-type probed 16-byte raw buffer descriptor parameters
   */
  struct DxvkProbedRawBufferTypeLayout {
    uint64_t vaAndMask = 0u;
    uint32_t dw1Mask   = 0u;
    uint32_t dw3       = 0u;
  };


  /**
   * \brief Probed 16-byte raw buffer descriptor layout
   *
   * Populated at worker construction via a runtime self-probe against
   * \c vkWriteResourceDescriptorsEXT. Valid only when both uniform and
   * storage buffer descriptors are 16 bytes, pass VA bits [43:4] untouched
   * with any cleared high bits in [47:44] consistent across all probes,
   * encode masked VA[31:0] in dword 0, masked VA[47:32] plus constant upper
   * bits in dword 1, exact or 4-byte-aligned size in dword 2, a non-zero
   * constant in dword 3 per type, and all zeros for null.
   */
  struct DxvkProbedRawBufferLayout {
    bool                          valid     = false;
    uint32_t                      sizeAlign = 1u;
    DxvkProbedRawBufferTypeLayout ubo       = { };
    DxvkProbedRawBufferTypeLayout ssbo      = { };
    std::array<uint32_t, 4>       nullDesc  = { };
  };


  /**
   * \brief Descriptor copy worker
   *
   * Off-loads descriptor uploads to a worker thread using a small
   * ring buffer. This is useful for moving the API call overhead
   * from uniform buffer updates away from the main worker thread,
   * without adding much latency to the command submission.
   */
  class DxvkDescriptorCopyWorker {
    constexpr static size_t DescriptorCount = 4096u;
    constexpr static size_t RangeCount      = 256u;
    constexpr static size_t BlockCount      = 4u;
  public:

    DxvkDescriptorCopyWorker(const Rc<DxvkDevice>& device);

    /**
     * \brief Creates an inline-only descriptor copy worker without a device
     *
     * Used by host unit tests to verify inline descriptor writes and
     * block flushing parity without a Vulkan device.
     * \param [in] writeBufferFn Callback used to materialize buffer descriptors
     */
    explicit DxvkDescriptorCopyWorker(WriteBufferDescriptorsFn* writeBufferFn);

    /**
     * \brief Creates a host-only worker that runs the raw buffer self-probe
     *
     * Used by host unit tests to exercise the production self-probe, inline
     * 4-dword emitter, and fallback guards without a Vulkan device.
     * \param [in] fallbackWriteFn Callback invoked by the probe and fallbacks
     * \param [in] uboDescriptorSize Reported uniform buffer descriptor size
     * \param [in] ssboDescriptorSize Reported storage buffer descriptor size
     */
    DxvkDescriptorCopyWorker(
            WriteBufferDescriptorsFn* fallbackWriteFn,
            uint32_t                  uboDescriptorSize,
            uint32_t                  ssboDescriptorSize);

    ~DxvkDescriptorCopyWorker();

    /**
     * \brief Allocates ring buffer entry for a descriptor update
     *
     * \param [in] layout Descriptor set layout
     * \param [in] descriptorMemory Allocated descriptor storage
     * \param [in] descriptorCount Total number of descriptors
     * \param [in] bufferCount Number of uniform buffer descriptors
     * \returns Allocated descriptor update range
     */
    DxvkDescriptorCopy allocEntry(
      const DxvkDescriptorSetLayout*  layout,
            void*                     descriptorMemory,
            uint32_t                  descriptorCount,
            uint32_t                  bufferCount) {
      auto* block = getBlock();

      if (unlikely(block->descriptorCount + descriptorCount > DescriptorCount || block->rangeCount == RangeCount))
        block = flushBlock();

      DxvkDescriptorCopy result = { };
      result.descriptors = &block->descriptors[block->descriptorCount];
      result.buffers = &block->buffers[block->bufferCount];

      block->descriptorCount += descriptorCount;
      block->bufferCount += bufferCount;

      auto& range = block->ranges[block->rangeCount++];
      range.layout = layout;
      range.descriptorMemory = descriptorMemory;
      range.descriptorCount = descriptorCount;
      range.bufferCount = bufferCount;
      return result;
    }

    /**
     * \brief Queries whether the current ring block has queued entries
     * \returns \c true if at least one descriptor range is queued
     */
    bool hasPendingEntries() const {
      return m_blocks[m_blockIndex].rangeCount != 0u;
    }

    /**
     * \brief Queries whether the runtime self-probed raw buffer writer is active
     * \returns \c true if raw buffer descriptors are written inline without API calls
     */
    bool usesProbedRawBufferWriter() const {
      return m_probedRawBuffer.valid;
    }

    /**
     * \brief Returns the probed raw buffer descriptor parameters
     * \returns Probed layout (valid only if \c usesProbedRawBufferWriter is true)
     */
    const DxvkProbedRawBufferLayout& getProbedRawBufferLayout() const {
      return m_probedRawBuffer;
    }

    /**
     * \brief Flushes pending copies and retrieves sync handle
     *
     * The sync point can be used to ensure that all previously recorded
     * descriptor updates complete before submitting a command list.
     * \returns Sync handle
     */
    sync::SyncPoint getSyncHandle() {
      flushBlock();

      return sync::SyncPoint(
        m_consumeFence,
        m_appendFence->value());
    }

  private:

    Rc<DxvkDevice>    m_device;
    Rc<vk::DeviceFn>  m_vkd;

    Rc<sync::Fence> m_appendFence;
    Rc<sync::Fence> m_consumeFence;

    WriteBufferDescriptorsFn* m_writeBufferDescriptorsFn = nullptr;
    WriteBufferDescriptorsFn* m_fallbackWriteFn          = nullptr;
    DxvkProbedRawBufferLayout m_probedRawBuffer          = { };

    struct alignas(CACHE_LINE_SIZE) Block {
      size_t descriptorCount  = 0u;
      size_t bufferCount      = 0u;
      size_t rangeCount       = 0u;

      std::array<const DxvkDescriptor*,     DescriptorCount> descriptors  = { };
      std::array<DxvkDescriptorCopyBuffer,  DescriptorCount> buffers      = { };
      std::array<DxvkDescriptorCopyRange,   RangeCount>      ranges       = { };
    };

    std::array<Block, BlockCount> m_blocks = { };
    size_t                        m_blockIndex = 0u;

    std::thread m_thread;

    Block* getBlock() {
      return &m_blocks[m_blockIndex];
    }

    Block* flushBlock();

    WriteBufferDescriptorsFn* initWriteBufferDescriptorFn();

    bool probeRawBufferDescriptorLayout(
            uint32_t                  uboDescriptorSize,
            uint32_t                  ssboDescriptorSize,
            WriteBufferDescriptorsFn* probeWriteFn,
            DxvkProbedRawBufferLayout& outLayout) const;

    void processBlock(Block& block);

    no_inline void processRangeBatchFallback(
      const Block&                    block,
            uint32_t                  startRange,
            uint32_t                  endRange,
            uint32_t                  batchBuffers,
      const DxvkDescriptor**          descriptors,
      const DxvkDescriptorCopyBuffer* buffers);

    no_inline void writeSingleFallback16(
            void*                     dst,
      const DxvkDescriptorCopyBuffer& buffer) const;

    force_inline void writeRangeDirectProbed16(
      const DxvkDescriptorCopyRange&  range,
      const DxvkDescriptorCopyBuffer* buffers) const;

    void runWorker();

    static void writeBufferDescriptorsGeneric(
      const DxvkDescriptorCopyWorker* worker,
            DxvkDescriptor*           descriptors,
            uint32_t                  bufferCount,
      const DxvkDescriptorCopyBuffer* bufferInfos);

    static void writeBufferDescriptorsProbedInline(
      const DxvkDescriptorCopyWorker* worker,
            DxvkDescriptor*           descriptors,
            uint32_t                  bufferCount,
      const DxvkDescriptorCopyBuffer* bufferInfos);

    static void writeBufferDescriptorsGetDescriptorExt(
      const DxvkDescriptorCopyWorker* worker,
            DxvkDescriptor*           descriptors,
            uint32_t                  bufferCount,
      const DxvkDescriptorCopyBuffer* bufferInfos);

    static void writeBufferDescriptorsSteamDeck(
      const DxvkDescriptorCopyWorker* worker,
            DxvkDescriptor*           descriptors,
            uint32_t                  bufferCount,
      const DxvkDescriptorCopyBuffer* bufferInfos);

  };

}
