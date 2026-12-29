// Changes for Nagi (amdgpu-wddm): Copyright (c) 2026 D-Ogi. PolyForm Noncommercial License 1.0.0, see NOTICE.

#include "dxvk_descriptor_worker.h"
#include "dxvk_device.h"

#include "../util/util_bit.h"

namespace dxvk {

  static force_inline void streamDescriptor16(
          void*     dst,
          uint32_t  dw0,
          uint32_t  dw1,
          uint32_t  dw2,
          uint32_t  dw3) {
    #if defined(DXVK_ARCH_X86) && (defined(__GNUC__) || defined(__clang__) || defined(_MSC_VER))
    __m128i v = _mm_set_epi32(int(dw3), int(dw2), int(dw1), int(dw0));
    _mm_stream_si128(reinterpret_cast<__m128i*>(dst), v);
    #else
    uint32_t raw[4u] = { dw0, dw1, dw2, dw3 };
    std::memcpy(dst, raw, sizeof(raw));
    #endif
  }


  static force_inline void streamCopy16(void* dst, const void* src) {
    #if defined(DXVK_ARCH_X86) && (defined(__GNUC__) || defined(__clang__) || defined(_MSC_VER))
    _mm_stream_si128(reinterpret_cast<__m128i*>(dst),
      _mm_loadu_si128(reinterpret_cast<const __m128i*>(src)));
    #else
    std::memcpy(dst, src, 16u);
    #endif
  }


  static force_inline void streamZero16(void* dst) {
    #if defined(DXVK_ARCH_X86) && (defined(__GNUC__) || defined(__clang__) || defined(_MSC_VER))
    _mm_stream_si128(reinterpret_cast<__m128i*>(dst), _mm_setzero_si128());
    #else
    std::memset(dst, 0, 16u);
    #endif
  }


  static force_inline void streamZeroTail(void* dst, size_t size) {
    auto* ptr = reinterpret_cast<char*>(dst);

    #if defined(DXVK_ARCH_X86) && (defined(__GNUC__) || defined(__clang__) || defined(_MSC_VER))
    __m128i zero = _mm_setzero_si128();

    while (size >= 16u) {
      _mm_stream_si128(reinterpret_cast<__m128i*>(ptr), zero);
      ptr += 16u;
      size -= 16u;
    }

    if (size >= 8u) {
      #if defined(DXVK_ARCH_X86_64)
      _mm_stream_si64(reinterpret_cast<long long int*>(ptr), 0ll);
      #else
      auto* p32 = reinterpret_cast<int*>(ptr);
      _mm_stream_si32(p32 + 0u, 0);
      _mm_stream_si32(p32 + 1u, 0);
      #endif
      ptr += 8u;
      size -= 8u;
    }

    if (size >= 4u) {
      _mm_stream_si32(reinterpret_cast<int*>(ptr), 0);
      ptr += 4u;
      size -= 4u;
    }

    if (unlikely(size > 0u))
      std::memset(ptr, 0, size);
    #else
    std::memset(ptr, 0, size);
    #endif
  }

  DxvkDescriptorCopyWorker::DxvkDescriptorCopyWorker(const Rc<DxvkDevice>& device)
  : m_device        (device),
    m_vkd           (device->vkd()),
    m_appendFence   (new sync::Fence()),
    m_consumeFence  (new sync::Fence()) {
    m_writeBufferDescriptorsFn = initWriteBufferDescriptorFn();

    if ((m_device->canUseDescriptorHeap() || m_device->canUseDescriptorBuffer())
     && !m_device->isInlineExecution())
      m_thread = std::thread([this] { runWorker(); });
  }


  DxvkDescriptorCopyWorker::DxvkDescriptorCopyWorker(WriteBufferDescriptorsFn* writeBufferFn)
  : m_device        (nullptr),
    m_vkd           (nullptr),
    m_appendFence   (new sync::Fence()),
    m_consumeFence  (new sync::Fence()),
    m_writeBufferDescriptorsFn(writeBufferFn),
    m_fallbackWriteFn(writeBufferFn) {
  }


  DxvkDescriptorCopyWorker::DxvkDescriptorCopyWorker(
          WriteBufferDescriptorsFn* fallbackWriteFn,
          uint32_t                  uboDescriptorSize,
          uint32_t                  ssboDescriptorSize)
  : m_device        (nullptr),
    m_vkd           (nullptr),
    m_appendFence   (new sync::Fence()),
    m_consumeFence  (new sync::Fence()),
    m_fallbackWriteFn(fallbackWriteFn) {
    if (fallbackWriteFn && probeRawBufferDescriptorLayout(
          uboDescriptorSize, ssboDescriptorSize, fallbackWriteFn, m_probedRawBuffer))
      m_writeBufferDescriptorsFn = &writeBufferDescriptorsProbedInline;
    else
      m_writeBufferDescriptorsFn = fallbackWriteFn;
  }


  DxvkDescriptorCopyWorker::~DxvkDescriptorCopyWorker() {
    if (m_thread.joinable()) {
      m_consumeFence->wait(m_appendFence->value());
      m_appendFence->signal(-1);
      m_thread.join();
    }
  }


  DxvkDescriptorCopyWorker::Block* DxvkDescriptorCopyWorker::flushBlock() {
    // No need to do anything if the block is empty
    if (!m_blocks[m_blockIndex].rangeCount)
      return &m_blocks[m_blockIndex];

    uint64_t append = m_appendFence->value() + 1u;

    if (!m_thread.joinable()) {
      // Inline execution: process the block on this thread
      if (m_writeBufferDescriptorsFn)
        processBlock(m_blocks[m_blockIndex]);

      m_appendFence->signal(append);
      m_consumeFence->signal(append);

      m_blockIndex = append % BlockCount;
      return &m_blocks[m_blockIndex];
    }

    // Ensure the next block is actually usable
    m_appendFence->signal(append);

    if (append >= BlockCount)
      m_consumeFence->wait(append - BlockCount + 1u);

    m_blockIndex = append % BlockCount;
    return &m_blocks[m_blockIndex];
  }


  WriteBufferDescriptorsFn* DxvkDescriptorCopyWorker::initWriteBufferDescriptorFn() {
    // HACK: Hard-code the RDNA2 raw buffer descriptor format for Steam Deck
    // in order to dodge significant API call overhead on 32-bit winevulkan.
    if (env::is32BitHostPlatform() && m_device->debugFlags().isClear()) {
      const auto& props = m_device->properties();

      bool isDeck = props.vk12.driverID == VK_DRIVER_ID_MESA_RADV
                 && props.core.properties.vendorID == uint16_t(DxvkGpuVendor::Amd)
                 && (props.core.properties.deviceID == 0x163fu
                  || props.core.properties.deviceID == 0x1435u);

      // Validate descriptor sizes to make sure we're *actually* a Deck and
      // not running with any layers that screw around with descriptor data.
      // This still isn't guaranteed to be reliable.
      auto uboSize = m_device->getDescriptorProperties().getDescriptorTypeInfo(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER).size;
      auto ssboSize = m_device->getDescriptorProperties().getDescriptorTypeInfo(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER).size;

      if (isDeck && uboSize == 16u && ssboSize == 16u) {
        Logger::info("Steam Deck detected, using custom buffer descriptors!");
        m_fallbackWriteFn = &writeBufferDescriptorsGeneric;
        return &writeBufferDescriptorsSteamDeck;
      }
    }

    if (m_device->canUseDescriptorHeap()) {
      m_fallbackWriteFn = &writeBufferDescriptorsGeneric;

      if (m_device->debugFlags().isClear()) {
        const auto& limits = m_device->properties().core.properties.limits;
        auto uboSize  = m_device->getDescriptorProperties().getDescriptorTypeInfo(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER).size;
        auto ssboSize = m_device->getDescriptorProperties().getDescriptorTypeInfo(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER).size;

        if (limits.minUniformBufferOffsetAlignment <= 16u
         && limits.minStorageBufferOffsetAlignment <= 16u
         && probeRawBufferDescriptorLayout(uboSize, ssboSize, &writeBufferDescriptorsGeneric, m_probedRawBuffer)) {
          Logger::info(str::format(
            "DxvkDescriptorCopyWorker: probed inline raw buffer descriptor fast path "
            "(uboVaMask=0x", std::hex, m_probedRawBuffer.ubo.vaAndMask,
            ", ssboVaMask=0x", m_probedRawBuffer.ssbo.vaAndMask,
            ", uboDw1Mask=0x", m_probedRawBuffer.ubo.dw1Mask,
            ", uboDw3=0x", m_probedRawBuffer.ubo.dw3,
            ", ssboDw3=0x", m_probedRawBuffer.ssbo.dw3,
            ", align=", std::dec, m_probedRawBuffer.sizeAlign, ")"));
          return &writeBufferDescriptorsProbedInline;
        }
      }

      return &writeBufferDescriptorsGeneric;
    }

    if (m_device->canUseDescriptorBuffer()) {
      m_fallbackWriteFn = &writeBufferDescriptorsGetDescriptorExt;
      return &writeBufferDescriptorsGetDescriptorExt;
    }

    return nullptr;
  }


  bool DxvkDescriptorCopyWorker::probeRawBufferDescriptorLayout(
          uint32_t                   uboDescriptorSize,
          uint32_t                   ssboDescriptorSize,
          WriteBufferDescriptorsFn*  probeWriteFn,
          DxvkProbedRawBufferLayout& outLayout) const {
    outLayout = { };

    if (!probeWriteFn || uboDescriptorSize != 16u || ssboDescriptorSize != 16u)
      return false;

    struct ProbeCase {
      uint64_t va;
      uint32_t size;
      bool     isNull;
    };

    // Cover every VA bit in [47:4] (both 0 and 1 across the 4 non-zero cases),
    // verify both 4-byte-aligned and unaligned sizes, and check the null descriptor.
    // Bits [43:4] must always pass through untouched; drivers may deterministically
    // clear high control bits in [47:44] (e.g. RADV PRT bit 46 on UBO descriptors).
    static constexpr uint64_t ProbedVaMask              = 0x0000FFFFFFFFFFF0ull;
    static constexpr uint64_t RequiredPassThroughVaMask = 0x00000FFFFFFFFFF0ull;
    static constexpr std::array<ProbeCase, 5u> Cases = {{
      { 0x0000123456789AB0ull, 0x00000100u, false },
      { 0x0000FEDCBA987600ull, 0x00002000u, false },
      { 0x0000AAAA55551140ull, 0x00010000u, false },
      { 0x00005555AAAA0080ull, 0x00000101u, false },
      { 0x0000000000000000ull, 0x00000000u, true  },
    }};

    constexpr uint64_t probedOnes =
      Cases[0u].va | Cases[1u].va | Cases[2u].va | Cases[3u].va;
    constexpr uint64_t probedZeros =
      ~(Cases[0u].va & Cases[1u].va & Cases[2u].va & Cases[3u].va);
    static_assert((probedOnes & probedZeros & ProbedVaMask) == ProbedVaMask,
      "Raw buffer probe VAs must exercise every bit in [47:4] as both 0 and 1");
    static_assert((probedOnes & ~ProbedVaMask) == 0ull,
      "Raw buffer probe VAs must stay 16-byte aligned and below 2^48");

    static constexpr std::array<VkDescriptorType, 2u> Types = {{
      VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
      VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    }};

    constexpr uint32_t TotalProbes = uint32_t(Cases.size() * Types.size());
    std::array<DxvkDescriptorCopyBuffer, TotalProbes> inputs = { };
    std::array<DxvkDescriptor, TotalProbes> outputs;

    // Poison output memory so partial writes cannot masquerade as valid zeros
    for (auto& out : outputs)
      std::memset(out.descriptor.data(), 0xCC, out.descriptor.size());

    uint32_t idx = 0u;
    for (VkDescriptorType type : Types) {
      for (const auto& c : Cases) {
        inputs[idx].gpuAddress = c.va;
        inputs[idx].size = c.size;
        inputs[idx].indexInSet = uint16_t(idx);
        inputs[idx].descriptorType = uint16_t(type);
        idx += 1u;
      }
    }

    probeWriteFn(this, outputs.data(), TotalProbes, inputs.data());

    auto readDwords = [] (const DxvkDescriptor& desc) {
      std::array<uint32_t, 4u> d = { };
      std::memcpy(d.data(), desc.descriptor.data(), sizeof(d));
      return d;
    };

    // Derive shared size alignment from unaligned UBO case 3
    const auto uboD3 = readDwords(outputs[3u]);
    uint32_t sizeAlign = 0u;
    if (uboD3[2u] == Cases[3u].size)
      sizeAlign = 1u;
    else if (uboD3[2u] == ((Cases[3u].size + 3u) & ~3u))
      sizeAlign = 4u;
    else
      return false;

    auto validateType = [&] (size_t typeIndex, DxvkProbedRawBufferTypeLayout& outType) -> bool {
      const size_t base = typeIndex * Cases.size();
      const auto d0 = readDwords(outputs[base]);

      if (d0[2u] != Cases[0u].size || d0[3u] == 0u)
        return false;

      const uint32_t dw1Mask = d0[1u] & ~0xFFFFu;
      const uint32_t dw3     = d0[3u];

      // Determine which high VA bits in [47:44] (if any) the driver clears.
      uint64_t clearedBits = 0u;
      for (size_t c = 0u; c < 4u; c++) {
        const auto d = readDwords(outputs[base + c]);
        const uint64_t gotVa = uint64_t(d[0u]) | (uint64_t(d[1u] & 0xFFFFu) << 32u);

        if ((gotVa & ~Cases[c].va) != 0u)
          return false;

        clearedBits |= (Cases[c].va & ~gotVa);
      }

      const uint64_t vaAndMask = ProbedVaMask & ~clearedBits;
      if ((vaAndMask & RequiredPassThroughVaMask) != RequiredPassThroughVaMask)
        return false;

      // Validate all 5 probe cases for this descriptor type against the derived parameters
      for (size_t c = 0u; c < Cases.size(); c++) {
        const auto d = readDwords(outputs[base + c]);

        if (Cases[c].isNull) {
          if (d[0u] != 0u || d[1u] != 0u || d[2u] != 0u || d[3u] != 0u)
            return false;
        } else {
          const uint64_t maskedVa    = Cases[c].va & vaAndMask;
          const uint32_t expectedDw0 = uint32_t(maskedVa);
          const uint32_t expectedDw1 = (uint32_t(maskedVa >> 32u) & 0xFFFFu) | dw1Mask;
          const uint32_t expectedDw2 = (Cases[c].size + (sizeAlign - 1u)) & ~(sizeAlign - 1u);

          if (d[0u] != expectedDw0 || d[1u] != expectedDw1 || d[2u] != expectedDw2 || d[3u] != dw3)
            return false;
        }
      }

      outType.vaAndMask = vaAndMask;
      outType.dw1Mask   = dw1Mask;
      outType.dw3       = dw3;
      return true;
    };

    DxvkProbedRawBufferTypeLayout uboLayout  = { };
    DxvkProbedRawBufferTypeLayout ssboLayout = { };

    if (!validateType(0u, uboLayout) || !validateType(1u, ssboLayout))
      return false;

    outLayout.valid     = true;
    outLayout.sizeAlign = sizeAlign;
    outLayout.ubo       = uboLayout;
    outLayout.ssbo      = ssboLayout;
    outLayout.nullDesc  = { 0u, 0u, 0u, 0u };
    return true;
  }


  no_inline void DxvkDescriptorCopyWorker::writeSingleFallback16(
          void*                     dst,
    const DxvkDescriptorCopyBuffer& buffer) const {
    DxvkDescriptor tempDesc;
    m_fallbackWriteFn(this, &tempDesc, 1u, &buffer);
    streamCopy16(dst, tempDesc.descriptor.data());
  }


  force_inline void DxvkDescriptorCopyWorker::writeRangeDirectProbed16(
    const DxvkDescriptorCopyRange&  range,
    const DxvkDescriptorCopyBuffer* buffers) const {
    const auto& layout = m_probedRawBuffer;
    const uint32_t alignMask = layout.sizeAlign - 1u;
    const uint32_t maxAlignedSize = UINT32_MAX - alignMask;

    constexpr uint64_t ProbedVaMask = 0x0000FFFFFFFFFFF0ull;

    auto* dstBase = reinterpret_cast<char*>(range.descriptorMemory);

    for (uint32_t j = 0u; j < range.bufferCount; j++) {
      const auto& buffer = buffers[j];
      char* dst = dstBase + uint32_t(buffer.indexInSet) * 16u;

      const bool isUbo = buffer.descriptorType == uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
      const bool supportedType = isUbo
        || buffer.descriptorType == uint16_t(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);

      if (unlikely(!supportedType
                || (buffer.size
                 && (!buffer.gpuAddress
                  || (buffer.gpuAddress & ~ProbedVaMask) != 0u
                  || buffer.size > maxAlignedSize)))) {
        writeSingleFallback16(dst, buffer);
        continue;
      }

      if (likely(buffer.size)) {
        const auto& typeLayout = isUbo ? layout.ubo : layout.ssbo;
        const uint64_t maskedVa = buffer.gpuAddress & typeLayout.vaAndMask;
        const uint32_t dw0 = uint32_t(maskedVa);
        const uint32_t dw1 = (uint32_t(maskedVa >> 32u) & 0xFFFFu) | typeLayout.dw1Mask;
        const uint32_t dw2 = (buffer.size + alignMask) & ~alignMask;
        const uint32_t dw3 = typeLayout.dw3;

        streamDescriptor16(dst, dw0, dw1, dw2, dw3);
      } else {
        streamZero16(dst);
      }
    }

    const size_t writtenBytes = size_t(range.descriptorCount) * 16u;
    const size_t totalBytes = size_t(range.layout->getMemorySize());

    if (totalBytes > writtenBytes)
      streamZeroTail(dstBase + writtenBytes, totalBytes - writtenBytes);
  }


  no_inline void DxvkDescriptorCopyWorker::processRangeBatchFallback(
    const Block&                    block,
          uint32_t                  startRange,
          uint32_t                  endRange,
          uint32_t                  batchBuffers,
    const DxvkDescriptor**          descriptors,
    const DxvkDescriptorCopyBuffer* buffers) {
    // Keep the 36 KiB scratch array out of processBlock's frame so the
    // hot path stays free of stack probes and 288-byte stride L1D thrash.
    std::array<DxvkDescriptor, MaxNumUniformBufferSlots> scratchDescriptors;

    if (batchBuffers > 0u) {
      m_writeBufferDescriptorsFn(this,
        scratchDescriptors.data(), batchBuffers, buffers);
    }

    uint32_t scratchOffset = 0u;

    for (uint32_t r = startRange; r < endRange; r++) {
      const auto& range = block.ranges[r];

      for (uint32_t j = 0u; j < range.bufferCount; j++)
        descriptors[buffers[j].indexInSet] = &scratchDescriptors[scratchOffset + j];

      range.layout->update(range.descriptorMemory, descriptors);

      descriptors += range.descriptorCount;
      buffers += range.bufferCount;
      scratchOffset += range.bufferCount;
    }
  }


  void DxvkDescriptorCopyWorker::processBlock(Block& block) {
    DxvkDescriptorCopy e = { };
    e.descriptors = block.descriptors.data();
    e.buffers = block.buffers.data();

    uint32_t i = 0u;

    while (i < block.rangeCount) {
      const auto& firstRange = block.ranges[i];

      if (firstRange.bufferCount == 0u) {
        firstRange.layout->update(firstRange.descriptorMemory, e.descriptors);
        e.descriptors += firstRange.descriptorCount;
        i += 1u;
        continue;
      }

      if (likely(m_probedRawBuffer.valid)
       && firstRange.bufferCount == firstRange.descriptorCount
       && firstRange.layout->isContiguousRawBuffer16()) {
        writeRangeDirectProbed16(firstRange, e.buffers);
        e.descriptors += firstRange.descriptorCount;
        e.buffers += firstRange.bufferCount;
        i += 1u;
        continue;
      }

      uint32_t batchEnd = i;
      uint32_t batchBuffers = 0u;

      while (batchEnd < block.rangeCount) {
        const auto& nextRange = block.ranges[batchEnd];

        if (m_probedRawBuffer.valid
         && nextRange.bufferCount > 0u
         && nextRange.bufferCount == nextRange.descriptorCount
         && nextRange.layout->isContiguousRawBuffer16())
          break;

        const uint32_t nextBuffers = nextRange.bufferCount;

        if (batchBuffers > 0u && batchBuffers + nextBuffers > MaxNumUniformBufferSlots)
          break;

        batchBuffers += nextBuffers;
        batchEnd += 1u;

        if (batchBuffers >= MaxNumUniformBufferSlots)
          break;
      }

      processRangeBatchFallback(block, i, batchEnd, batchBuffers, e.descriptors, e.buffers);

      for (uint32_t r = i; r < batchEnd; r++) {
        e.descriptors += block.ranges[r].descriptorCount;
        e.buffers += block.ranges[r].bufferCount;
      }

      i = batchEnd;
    }

    // Reset scalar counts only; avoid a 102 KiB zero-fill on every flush.
    block.descriptorCount = 0u;
    block.bufferCount = 0u;
    block.rangeCount = 0u;
  }


  void DxvkDescriptorCopyWorker::runWorker() {
    env::setThreadName("dxvk-descriptor");

    uint64_t consume = 0u;

    while (true) {
      m_appendFence->wait(consume + 1u);

      // Explicitly check current append counter value
      // since that's how we stop the worker thread
      uint64_t append = m_appendFence->value();

      if (append == uint64_t(-1))
        return;

      // Process all blocks that have been queued up
      auto t0 = dxvk::high_resolution_clock::now();

      while (consume < append) {
        processBlock(m_blocks[consume % BlockCount]);
        m_consumeFence->signal(++consume);
      }

      // Update stat counters
      auto t1 = dxvk::high_resolution_clock::now();
      auto td = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0);

      m_device->addStatCtr(DxvkStatCounter::DescriptorCopyBusyTicks, td.count());
    }
  }


  void DxvkDescriptorCopyWorker::writeBufferDescriptorsGeneric(
    const DxvkDescriptorCopyWorker* worker,
          DxvkDescriptor*           descriptors,
          uint32_t                  bufferCount,
    const DxvkDescriptorCopyBuffer* bufferInfos) {
    // Batch API calls with fixed stack arrays to avoid per-call overhead
    constexpr uint32_t MaxWrites = 64u;

    std::array<VkHostAddressRangeEXT,       MaxWrites> hostRanges;
    std::array<VkDeviceAddressRangeEXT,     MaxWrites> bufferRanges;
    std::array<VkResourceDescriptorInfoEXT, MaxWrites> writes;

    uint32_t writeCount = 0u;

    for (uint32_t i = 0u; i < bufferCount; i++) {
      const auto& buffer = bufferInfos[i];

      hostRanges[writeCount] = descriptors[i].getHostAddressRange();

      auto& bufferRange = bufferRanges[writeCount];
      bufferRange.address = buffer.gpuAddress;
      bufferRange.size = buffer.size;

      auto& write = writes[writeCount];
      write = { VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT };
      write.type = VkDescriptorType(buffer.descriptorType);

      if (buffer.size)
        write.data.pAddressRange = &bufferRange;

      writeCount += 1u;

      if (writeCount == MaxWrites || i + 1u == bufferCount) {
        worker->m_vkd->vkWriteResourceDescriptorsEXT(worker->m_vkd->device(),
          writeCount, writes.data(), hostRanges.data());

        writeCount = 0u;
      }
    }
  }


  void DxvkDescriptorCopyWorker::writeBufferDescriptorsProbedInline(
    const DxvkDescriptorCopyWorker* worker,
          DxvkDescriptor*           descriptors,
          uint32_t                  bufferCount,
    const DxvkDescriptorCopyBuffer* bufferInfos) {
    const auto& layout = worker->m_probedRawBuffer;
    const uint32_t alignMask = layout.sizeAlign - 1u;
    const uint32_t maxAlignedSize = UINT32_MAX - alignMask;

    constexpr uint64_t ProbedVaMask = 0x0000FFFFFFFFFFF0ull;

    for (uint32_t i = 0u; i < bufferCount; i++) {
      auto& descriptor = descriptors[i];
      const auto& buffer = bufferInfos[i];

      const bool isUbo = buffer.descriptorType == uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
      const bool supportedType = isUbo
        || buffer.descriptorType == uint16_t(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);

      if (unlikely(!supportedType
                || (buffer.size
                 && (!buffer.gpuAddress
                  || (buffer.gpuAddress & ~ProbedVaMask) != 0u
                  || buffer.size > maxAlignedSize)))) {
        worker->m_fallbackWriteFn(worker, &descriptor, 1u, &buffer);
        continue;
      }

      std::array<uint32_t, 4u> rawDescriptor;

      if (likely(buffer.size)) {
        const auto& typeLayout = isUbo ? layout.ubo : layout.ssbo;
        const uint64_t maskedVa = buffer.gpuAddress & typeLayout.vaAndMask;
        rawDescriptor[0u] = uint32_t(maskedVa);
        rawDescriptor[1u] = (uint32_t(maskedVa >> 32u) & 0xFFFFu) | typeLayout.dw1Mask;
        rawDescriptor[2u] = (buffer.size + alignMask) & ~alignMask;
        rawDescriptor[3u] = typeLayout.dw3;
      } else {
        rawDescriptor = layout.nullDesc;
      }

      std::memcpy(descriptor.descriptor.data(), rawDescriptor.data(), sizeof(rawDescriptor));
    }
  }


  void DxvkDescriptorCopyWorker::writeBufferDescriptorsGetDescriptorExt(
    const DxvkDescriptorCopyWorker* worker,
          DxvkDescriptor*           descriptors,
          uint32_t                  bufferCount,
    const DxvkDescriptorCopyBuffer* bufferInfos) {
    for (uint32_t i = 0u; i < bufferCount; i++) {
      auto& descriptor = descriptors[i];
      auto& buffer = bufferInfos[i];

      VkDescriptorAddressInfoEXT bufferInfo = { VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT };
      bufferInfo.address = buffer.gpuAddress;
      bufferInfo.range = buffer.size;

      VkDescriptorGetInfoEXT descriptorInfo = { VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT };
      descriptorInfo.type = VkDescriptorType(buffer.descriptorType);

      if (bufferInfo.range)
        descriptorInfo.data.pUniformBuffer = &bufferInfo;

      VkDeviceSize descriptorSize = worker->m_device->getDescriptorProperties().getDescriptorTypeInfo(descriptorInfo.type).size;

      worker->m_vkd->vkGetDescriptorEXT(worker->m_vkd->device(),
        &descriptorInfo, descriptorSize, descriptor.descriptor.data());
    }
  }


  void DxvkDescriptorCopyWorker::writeBufferDescriptorsSteamDeck(
    const DxvkDescriptorCopyWorker* worker,
          DxvkDescriptor*           descriptors,
          uint32_t                  bufferCount,
    const DxvkDescriptorCopyBuffer* bufferInfos) {
    for (uint32_t i = 0u; i < bufferCount; i++) {
      auto& descriptor = descriptors[i];
      auto& buffer = bufferInfos[i];

      std::array<uint32_t, 4u> rawDescriptor = { };

      if (buffer.size) {
        rawDescriptor[0u] = uint32_t(buffer.gpuAddress);
        rawDescriptor[1u] = uint32_t(buffer.gpuAddress >> 32u) & 0xffffu;
        rawDescriptor[2u] = buffer.size;
        rawDescriptor[3u] = 0x31016facu; /* don't ask */
      }

      std::memcpy(descriptor.descriptor.data(), rawDescriptor.data(), sizeof(rawDescriptor));
    }
  }

}
