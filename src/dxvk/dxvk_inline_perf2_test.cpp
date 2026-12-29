// Copyright (c) 2026 D-Ogi
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Host unit test for inline performance wave 2:
//  1. DxvkDescriptorCopyWorker scalar block reset + bufferCount == 0 callback skip.
//  2. DxvkSharedAllocationCache::freeAllocationChain and DxvkMemoryAllocator::releaseAllocationBatch.
//  3. DxvkLocalAllocationCache::matchesMemoryTypes / allocateFromPool fast-pop + OOM bypass.
//  4. Coalesced multi-slot SRV bind ordering and CS chunk command count reduction.
//
// Runs on the host without a Vulkan device or GPU.

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "dxvk_cs.h"
#include "dxvk_descriptor_worker.h"
#include "dxvk_memory.h"
#include "dxvk_pipelayout.h"

namespace dxvk {

  Logger Logger::s_instance("dxvk_inline_perf2_test.log");

  struct DxvkMemoryPerfTestAccess {
    static void initAllocation(
            DxvkResourceAllocation* alloc,
            DxvkAllocationFlags     flags,
            VkDeviceSize            size,
            uint32_t                useCount,
            DxvkResourceBufferViewMap* bufferViews = nullptr) {
      alloc->m_flags = flags;
      alloc->m_size = size;
      alloc->m_useCount.store(useCount, std::memory_order_relaxed);
      alloc->m_bufferViews = bufferViews;
      alloc->m_nextCached = nullptr;
    }

    static uint32_t getUseCount(const DxvkResourceAllocation* alloc) {
      return alloc->m_useCount.load(std::memory_order_relaxed);
    }

    static DxvkResourceAllocation* getNextCached(const DxvkResourceAllocation* alloc) {
      return alloc->m_nextCached;
    }

    static void setNextCached(DxvkResourceAllocation* alloc, DxvkResourceAllocation* next) {
      alloc->m_nextCached = next;
    }

    static DxvkResourceAllocation* assignLocalPool(
            DxvkLocalAllocationCache& cache,
            VkDeviceSize              size,
            DxvkResourceAllocation*   head) {
      return cache.assignCache(size, head);
    }
  };

}

using namespace dxvk;

namespace {

  int g_failures = 0;

  void check(bool cond, const char* expr, int line) {
    if (!cond) {
      std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
      g_failures += 1;
    }
  }

  #define CHECK(expr) check(bool(expr), #expr, __LINE__)

  uint32_t g_bufferWriteCalls = 0u;
  uint32_t g_bufferWriteTotal = 0u;

  void testWriteBufferDescriptors(
    const DxvkDescriptorCopyWorker*,
          DxvkDescriptor*           dst,
          uint32_t                  count,
    const DxvkDescriptorCopyBuffer* buffers) {
    g_bufferWriteCalls += 1u;
    g_bufferWriteTotal += count;

    for (uint32_t i = 0u; i < count; i++) {
      std::memset(dst[i].descriptor.data(), 0, dst[i].descriptor.size());
      uint64_t words[4] = {
        buffers[i].gpuAddress,
        uint64_t(buffers[i].size),
        uint64_t(buffers[i].indexInSet),
        uint64_t(buffers[i].descriptorType) ^ 0xA5A55A5Au
      };
      std::memcpy(dst[i].descriptor.data(), words, sizeof(words));
    }
  }

  void fillDescriptorPattern(DxvkDescriptor& desc, uint8_t seed) {
    for (size_t i = 0u; i < desc.descriptor.size(); i++)
      desc.descriptor[i] = char(uint8_t(seed + i * 7u));
  }

  size_t countChain(DxvkResourceAllocation* head) {
    size_t n = 0u;

    while (head) {
      n += 1u;
      head = DxvkMemoryPerfTestAccess::getNextCached(head);
    }

    return n;
  }

  void testDescriptorWorkerScalarReset() {
    // 4 descriptors of 32 bytes each with a 32-byte gap between slot 1 and slot 2,
    // plus trailing 32-byte padding up to 192 bytes total.
    constexpr uint32_t DescSize = 32u;
    constexpr uint32_t SetSize  = 192u;
    const std::array<DxvkDescriptorUpdateInfo, 4> infos = {{
      { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  0u },
      { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 32u },
      { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  96u },
      { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 128u },
    }};

    DxvkDescriptorSetLayout layout(DescSize, SetSize, uint32_t(infos.size()), infos.data());
    DxvkDescriptorCopyWorker worker(&testWriteBufferDescriptors);

    CHECK(!worker.hasPendingEntries());

    DxvkDescriptor d0 = { }, d1 = { }, d2 = { }, d3 = { };
    fillDescriptorPattern(d0, 0x11u);
    fillDescriptorPattern(d1, 0x22u);
    fillDescriptorPattern(d2, 0x33u);
    fillDescriptorPattern(d3, 0x44u);

    // Case A: bufferCount == 0 -> writeBufferDescriptors must NOT be called.
    alignas(64) std::array<uint8_t, SetSize> directRef;
    alignas(64) std::array<uint8_t, SetSize> workerOut;
    directRef.fill(0xCCu);
    workerOut.fill(0xDDu);

    const DxvkDescriptor* srcA[4] = { &d0, &d1, &d2, &d3 };
    layout.update(directRef.data(), srcA);

    g_bufferWriteCalls = 0u;
    g_bufferWriteTotal = 0u;

    auto copyA = worker.allocEntry(&layout, workerOut.data(), 4u, 0u);
    CHECK(worker.hasPendingEntries());
    for (uint32_t i = 0u; i < 4u; i++)
      copyA.descriptors[i] = srcA[i];

    worker.getSyncHandle();
    CHECK(!worker.hasPendingEntries());
    CHECK(g_bufferWriteCalls == 0u);
    CHECK(std::memcmp(directRef.data(), workerOut.data(), SetSize) == 0);

    // Verify padding gaps [64, 96) and [160, 192) were zeroed.
    for (uint32_t b = 64u; b < 96u; b++)
      CHECK(workerOut[b] == 0u);
    for (uint32_t b = 160u; b < 192u; b++)
      CHECK(workerOut[b] == 0u);

    // Case B: bufferCount == 2 -> materialized buffer descriptors match reference.
    directRef.fill(0xAAu);
    workerOut.fill(0xBBu);

    const std::array<DxvkDescriptorCopyBuffer, 2> bufs = {{
      { 0x1000200030004000ull, 256u, 1u, uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) },
      { 0x5000600070008000ull, 512u, 3u, uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) },
    }};

    DxvkDescriptor refBufDescs[2] = { };
    testWriteBufferDescriptors(nullptr, refBufDescs, 2u, bufs.data());
    const DxvkDescriptor* srcB[4] = { &d0, &refBufDescs[0], &d2, &refBufDescs[1] };
    layout.update(directRef.data(), srcB);

    g_bufferWriteCalls = 0u;
    g_bufferWriteTotal = 0u;

    auto copyB = worker.allocEntry(&layout, workerOut.data(), 4u, 2u);
    CHECK(worker.hasPendingEntries());
    copyB.descriptors[0] = &d0;
    copyB.descriptors[1] = nullptr;
    copyB.descriptors[2] = &d2;
    copyB.descriptors[3] = nullptr;
    copyB.buffers[0] = bufs[0];
    copyB.buffers[1] = bufs[1];

    worker.getSyncHandle();
    CHECK(!worker.hasPendingEntries());
    CHECK(g_bufferWriteCalls == 1u);
    CHECK(g_bufferWriteTotal == 2u);
    CHECK(std::memcmp(directRef.data(), workerOut.data(), SetSize) == 0);

    // Case C: wrap the entire 4-block ring (6 consecutive flushes) to verify
    // scalar block resets never leak stale counts or stale descriptors.
    for (uint32_t cycle = 0u; cycle < 6u; cycle++) {
      alignas(64) std::array<uint8_t, SetSize> cycleOut;
      cycleOut.fill(0xEEu);
      DxvkDescriptor dc = { };
      fillDescriptorPattern(dc, uint8_t(0x80u + cycle * 11u));

      g_bufferWriteCalls = 0u;
      auto copyC = worker.allocEntry(&layout, cycleOut.data(), 4u, 0u);
      copyC.descriptors[0] = &dc;
      copyC.descriptors[1] = &d1;
      copyC.descriptors[2] = &d2;
      copyC.descriptors[3] = &d3;
      worker.getSyncHandle();

      CHECK(!worker.hasPendingEntries());
      CHECK(g_bufferWriteCalls == 0u);
      CHECK(std::memcmp(cycleOut.data(), dc.descriptor.data(), DescSize) == 0);
    }
  }

  void testSharedCacheFreeChainAndBatchRelease() {
    DxvkSharedAllocationCache cacheA(nullptr);
    DxvkSharedAllocationCache cacheB(nullptr);

    DxvkMemoryType typeA = { };
    typeA.sharedCache = &cacheA;

    DxvkMemoryType typeB = { };
    typeB.sharedCache = &cacheB;

    const VkDeviceSize size0 = DxvkLocalAllocationCache::computeAllocationSize(0u);
    const uint32_t cap0 = DxvkLocalAllocationCache::computePreferredAllocationCount(size0);
    const VkDeviceSize size1 = DxvkLocalAllocationCache::computeAllocationSize(1u);
    const uint32_t cap1 = DxvkLocalAllocationCache::computePreferredAllocationCount(size1);

    auto makePoolAllocs = [] (DxvkMemoryType* type, VkDeviceSize size, size_t n, uint32_t refCount) {
      std::vector<std::unique_ptr<DxvkResourceAllocation>> vec;
      vec.reserve(n);
      for (size_t i = 0u; i < n; i++) {
        auto a = std::make_unique<DxvkResourceAllocation>(nullptr, type);
        DxvkMemoryPerfTestAccess::initAllocation(a.get(), DxvkAllocationFlag::CanCache, size, refCount);
        vec.push_back(std::move(a));
      }
      return vec;
    };

    auto linkRange = [] (const std::vector<std::unique_ptr<DxvkResourceAllocation>>& vec,
                         size_t begin, size_t count) {
      for (size_t i = 0u; i + 1u < count; i++)
        DxvkMemoryPerfTestAccess::setNextCached(vec[begin + i].get(), vec[begin + i + 1u].get());
      DxvkMemoryPerfTestAccess::setNextCached(vec[begin + count - 1u].get(), nullptr);
      return std::pair(vec[begin].get(), vec[begin + count - 1u].get());
    };

    // Part A: partial (< cap0), exact completion, and multi-chunk (2*cap0 + 17) freeAllocationChain.
    {
      auto allocs = makePoolAllocs(&typeA, size0, cap0 * 4u, 0u);
      auto [h1, t1] = linkRange(allocs, 0u, 10u);
      CHECK(cacheA.freeAllocationChain(0u, h1, t1, 10u) == nullptr);
      CHECK(cacheA.getAllocationList(size0) == nullptr);

      auto [h2, t2] = linkRange(allocs, 10u, cap0 - 10u);
      CHECK(cacheA.freeAllocationChain(0u, h2, t2, cap0 - 10u) == nullptr);
      DxvkResourceAllocation* popped = cacheA.getAllocationList(size0);
      CHECK(countChain(popped) == cap0);
      CHECK(cacheA.getAllocationList(size0) == nullptr);

      // Push 2*cap0 + 17 in a single freeAllocationChain call.
      const uint32_t multiCount = cap0 * 2u + 17u;
      auto [hm, tm] = linkRange(allocs, cap0, multiCount);
      CHECK(cacheA.freeAllocationChain(0u, hm, tm, multiCount) == nullptr);
      CHECK(countChain(cacheA.getAllocationList(size0)) == cap0);
      CHECK(countChain(cacheA.getAllocationList(size0)) == cap0);
      CHECK(cacheA.getAllocationList(size0) == nullptr);

      // Push remaining cap0 - 17 to complete the third list.
      auto [hr, tr] = linkRange(allocs, cap0 + multiCount, cap0 - 17u);
      CHECK(cacheA.freeAllocationChain(0u, hr, tr, cap0 - 17u) == nullptr);
      CHECK(countChain(cacheA.getAllocationList(size0)) == cap0);
      CHECK(cacheA.getAllocationList(size0) == nullptr);
    }

    // Part B: overflow eviction when all PoolSize slots are occupied in one pool.
    {
      constexpr uint32_t PoolCount = DxvkLocalAllocationCache::PoolCount;
      constexpr uint32_t PoolSize = PoolCount * (env::is32BitHostPlatform() ? 6u : 12u);
      const uint32_t totalLists = PoolSize + 2u;
      // Use largest pool (poolIndex = PoolCount - 1, cap == 1) for compact overflow test.
      const uint32_t topPool = PoolCount - 1u;
      const VkDeviceSize topSize = DxvkLocalAllocationCache::computeAllocationSize(topPool);
      const uint32_t topCap = DxvkLocalAllocationCache::computePreferredAllocationCount(topSize);
      CHECK(topCap == DxvkLocalAllocationCache::PoolCapacityInBytes / topSize);

      DxvkSharedAllocationCache overflowCache(nullptr);
      DxvkMemoryType overflowType = { };
      overflowType.sharedCache = &overflowCache;

      auto allocs = makePoolAllocs(&overflowType, topSize, totalLists * topCap, 0u);
      auto [h, t] = linkRange(allocs, 0u, allocs.size());
      DxvkResourceAllocation* evicted = overflowCache.freeAllocationChain(
        topPool, h, t, uint32_t(allocs.size()));
      CHECK(countChain(evicted) == 2u * topCap);

      uint32_t drained = 0u;
      while (DxvkResourceAllocation* l = overflowCache.getAllocationList(topSize)) {
        CHECK(countChain(l) == topCap);
        drained += 1u;
      }
      CHECK(drained == PoolSize);
    }

    // Part C: releaseAllocationBatch across multiple caches, pools, and refcount > 1 retention.
    {
      auto batchA0 = makePoolAllocs(&typeA, size0, cap0, 1u);
      auto keptA0  = makePoolAllocs(&typeA, size0, 2u, 2u);
      auto batchB1 = makePoolAllocs(&typeB, size1, cap1, 1u);

      std::vector<DxvkResourceAllocation*> ptrs;
      for (auto& a : batchA0) ptrs.push_back(a.get());
      for (auto& a : keptA0)  ptrs.push_back(a.get());
      for (auto& a : batchB1) ptrs.push_back(a.get());

      DxvkMemoryAllocator::releaseAllocationBatch(ptrs.data(), ptrs.size());

      CHECK(countChain(cacheA.getAllocationList(size0)) == cap0);
      CHECK(cacheA.getAllocationList(size0) == nullptr);
      CHECK(countChain(cacheB.getAllocationList(size1)) == cap1);
      CHECK(cacheB.getAllocationList(size1) == nullptr);

      for (auto& a : keptA0) {
        CHECK(DxvkMemoryPerfTestAccess::getUseCount(a.get()) == 1u);
        CHECK(a->hasSingleReference());
      }
    }

    // Part D: canBatchRelease predicate guards OfferDedicated, ClearOnFree, bufferViews, size, non-cached.
    {
      DxvkResourceAllocation ok(nullptr, &typeA);
      DxvkMemoryPerfTestAccess::initAllocation(&ok, DxvkAllocationFlag::CanCache, size0, 0u);
      CHECK(DxvkMemoryAllocator::canBatchRelease(&ok));

      DxvkResourceAllocation noCache(nullptr, &typeA);
      DxvkMemoryPerfTestAccess::initAllocation(&noCache, DxvkAllocationFlags(), size0, 0u);
      CHECK(!DxvkMemoryAllocator::canBatchRelease(&noCache));

      DxvkResourceAllocation offerDed(nullptr, &typeA);
      DxvkMemoryPerfTestAccess::initAllocation(&offerDed,
        DxvkAllocationFlags(DxvkAllocationFlag::CanCache, DxvkAllocationFlag::OfferDedicated),
        size0, 0u);
      CHECK(!DxvkMemoryAllocator::canBatchRelease(&offerDed));

      DxvkResourceAllocation clearOnFree(nullptr, &typeA);
      DxvkMemoryPerfTestAccess::initAllocation(&clearOnFree,
        DxvkAllocationFlags(DxvkAllocationFlag::CanCache, DxvkAllocationFlag::ClearOnFree),
        size0, 0u);
      CHECK(!DxvkMemoryAllocator::canBatchRelease(&clearOnFree));

      DxvkResourceAllocation withViews(nullptr, &typeA);
      auto* fakeViews = reinterpret_cast<DxvkResourceBufferViewMap*>(uintptr_t(0x1000u));
      DxvkMemoryPerfTestAccess::initAllocation(&withViews, DxvkAllocationFlag::CanCache,
        size0, 0u, fakeViews);
      CHECK(!DxvkMemoryAllocator::canBatchRelease(&withViews));
      // Clear fake pointer before destructor runs.
      DxvkMemoryPerfTestAccess::initAllocation(&withViews, DxvkAllocationFlags(), size0, 0u, nullptr);

      DxvkResourceAllocation oversized(nullptr, &typeA);
      DxvkMemoryPerfTestAccess::initAllocation(&oversized, DxvkAllocationFlag::CanCache,
        DxvkLocalAllocationCache::MaxSize + 1u, 0u);
      CHECK(!DxvkMemoryAllocator::canBatchRelease(&oversized));

      DxvkResourceAllocation noType(nullptr, nullptr);
      DxvkMemoryPerfTestAccess::initAllocation(&noType, DxvkAllocationFlag::CanCache, size0, 0u);
      CHECK(!DxvkMemoryAllocator::canBatchRelease(&noType));
    }
  }

  void testLocalCacheFastPopAndOomBypass() {
    DxvkLocalAllocationCache emptyCache(nullptr, 0u);
    CHECK(!emptyCache.matchesMemoryTypes(0xFFFFFFFFu));

    DxvkLocalAllocationCache cache(nullptr, 0b0101u);
    CHECK(cache.matchesMemoryTypes(0b0101u));
    CHECK(cache.matchesMemoryTypes(0b1111u));
    CHECK(!cache.matchesMemoryTypes(0b0001u));
    CHECK(!cache.matchesMemoryTypes(0b0010u));
    CHECK(!cache.matchesMemoryTypes(0u));

    const uint32_t pool0 = DxvkLocalAllocationCache::computePoolIndex(256u);
    const uint32_t pool3 = DxvkLocalAllocationCache::computePoolIndex(2048u);
    CHECK(pool0 == 0u);
    CHECK(pool3 == 3u);

    DxvkResourceAllocation a0(nullptr, nullptr);
    DxvkResourceAllocation a1(nullptr, nullptr);
    DxvkResourceAllocation b0(nullptr, nullptr);
    DxvkMemoryPerfTestAccess::setNextCached(&a1, &a0);
    DxvkMemoryPerfTestAccess::setNextCached(&a0, nullptr);
    DxvkMemoryPerfTestAccess::setNextCached(&b0, nullptr);

    DxvkMemoryPerfTestAccess::assignLocalPool(cache, 256u, &a1);
    DxvkMemoryPerfTestAccess::assignLocalPool(cache, 2048u, &b0);

    // Mirror DxvkBuffer::allocateStorage fast-pop predicate with OOM injection toggled.
    auto tryFastPop = [&] (bool canUseLocalCache, bool oomInjected,
                           uint32_t memTypes, uint32_t poolIdx) -> DxvkResourceAllocation* {
      if (canUseLocalCache && !oomInjected && cache.matchesMemoryTypes(memTypes))
        return cache.allocateFromPool(poolIdx);
      return nullptr;
    };

    // OOM injection enabled must bypass fast-pop without consuming the pool.
    CHECK(tryFastPop(true, true, 0b0101u, pool0) == nullptr);
    // Incompatible memory types must bypass fast-pop.
    CHECK(tryFastPop(true, false, 0b0001u, pool0) == nullptr);
    // Normal fast-pop returns LIFO order and clears m_nextCached.
    DxvkResourceAllocation* p0 = tryFastPop(true, false, 0b0101u, pool0);
    CHECK(p0 == &a1);
    CHECK(DxvkMemoryPerfTestAccess::getNextCached(p0) == nullptr);
    DxvkResourceAllocation* p1 = tryFastPop(true, false, 0b0101u, pool0);
    CHECK(p1 == &a0);
    CHECK(tryFastPop(true, false, 0b0101u, pool0) == nullptr);

    // Pool 3 remained untouched until popped.
    CHECK(tryFastPop(true, false, 0b1101u, pool3) == &b0);
    CHECK(tryFastPop(true, false, 0b1101u, pool3) == nullptr);
  }

  void testCoalescedSrvBindParity() {
    struct FakeSrv {
      bool     isBuffer = false;
      uint32_t id = 0u;
    };

    struct BindEvent {
      uint32_t slot = 0u;
      bool     isBuffer = false;
      uint32_t id = 0u;

      bool operator == (const BindEvent& other) const {
        return slot == other.slot && isBuffer == other.isBuffer && id == other.id;
      }
    };

    auto runCase = [] (const std::vector<const FakeSrv*>& initial,
                       uint32_t startSlot,
                       const std::vector<const FakeSrv*>& nextViews,
                       uint32_t expectedCoalescedCmds) {
      std::vector<BindEvent> baselineEvents;
      std::vector<BindEvent> coalescedEvents;

      // Baseline: 1 CS command per changed slot.
      {
        auto bound = initial;
        DxvkCsChunk chunk;
        chunk.init(DxvkCsChunkFlag::SingleUse);

        for (uint32_t i = 0u; i < nextViews.size(); i++) {
          const FakeSrv* v = nextViews[i];
          if (bound[startSlot + i] != v) {
            bound[startSlot + i] = v;
            uint32_t slot = startSlot + i;
            if (v) {
              chunk.push([slot, isBuf = v->isBuffer, id = v->id, &baselineEvents] (DxvkContext*) {
                baselineEvents.push_back({ slot, isBuf, id });
              });
            } else {
              chunk.push([slot, &baselineEvents] (DxvkContext*) {
                baselineEvents.push_back({ slot, false, 0u });
              });
            }
          }
        }

        chunk.executeAll(nullptr);
      }

      // Coalesced: mirrors D3D11CommonContext::SetShaderResources batching up to 4 image SRVs.
      uint32_t coalescedCmdCount = 0u;
      {
        auto bound = initial;
        DxvkCsChunk chunk;
        chunk.init(DxvkCsChunkFlag::SingleUse);

        constexpr uint32_t MaxCoalesced = 4u;
        std::array<uint32_t, MaxCoalesced> imgSlots = { };
        std::array<uint32_t, MaxCoalesced> imgIds   = { };
        uint32_t imgCount = 0u;

        auto flushImgs = [&] () {
          if (imgCount == 1u) {
            chunk.push([s0 = imgSlots[0], id0 = imgIds[0], &coalescedEvents] (DxvkContext*) {
              coalescedEvents.push_back({ s0, false, id0 });
            });
            coalescedCmdCount += 1u;
          } else if (imgCount == 2u) {
            chunk.push([s0 = imgSlots[0], s1 = imgSlots[1],
                        id0 = imgIds[0], id1 = imgIds[1], &coalescedEvents] (DxvkContext*) {
              coalescedEvents.push_back({ s0, false, id0 });
              coalescedEvents.push_back({ s1, false, id1 });
            });
            coalescedCmdCount += 1u;
          } else if (imgCount > 2u) {
            chunk.push([cnt = imgCount, slots = imgSlots, ids = imgIds, &coalescedEvents] (DxvkContext*) {
              for (uint32_t k = 0u; k < cnt; k++)
                coalescedEvents.push_back({ slots[k], false, ids[k] });
            });
            coalescedCmdCount += 1u;
          }
          imgCount = 0u;
        };

        for (uint32_t i = 0u; i < nextViews.size(); i++) {
          const FakeSrv* v = nextViews[i];
          if (bound[startSlot + i] != v) {
            bound[startSlot + i] = v;
            uint32_t slot = startSlot + i;
            if (v && !v->isBuffer) {
              if (imgCount == MaxCoalesced)
                flushImgs();
              imgSlots[imgCount] = slot;
              imgIds[imgCount] = v->id;
              imgCount += 1u;
            } else {
              if (imgCount > 0u)
                flushImgs();
              bool isBuf = v ? v->isBuffer : false;
              uint32_t id = v ? v->id : 0u;
              chunk.push([slot, isBuf, id, &coalescedEvents] (DxvkContext*) {
                coalescedEvents.push_back({ slot, isBuf, id });
              });
              coalescedCmdCount += 1u;
            }
          }
        }

        if (imgCount > 0u)
          flushImgs();

        chunk.executeAll(nullptr);
      }

      CHECK(baselineEvents == coalescedEvents);
      CHECK(coalescedCmdCount == expectedCoalescedCmds);
    };

    FakeSrv img1{ false, 101u }, img2{ false, 102u }, img3{ false, 103u };
    FakeSrv img4{ false, 104u }, img5{ false, 105u }, img6{ false, 106u };
    FakeSrv buf1{ true, 201u };

    std::vector<const FakeSrv*> empty8(8u, nullptr);

    // 2 consecutive image SRVs (PSSetShaderResources(0, 2)) -> 1 CS command.
    runCase(empty8, 0u, { &img1, &img2 }, 1u);

    // 4 consecutive image SRVs -> 1 CS command.
    runCase(empty8, 0u, { &img1, &img2, &img3, &img4 }, 1u);

    // 6 consecutive image SRVs -> 2 CS commands (4 + 2).
    runCase(empty8, 1u, { &img1, &img2, &img3, &img4, &img5, &img6 }, 2u);

    // Mixed image + buffer + image + null -> exact order preserved (3 commands: [img1,img2], buf1, [img3], null).
    std::vector<const FakeSrv*> preBound = { nullptr, nullptr, nullptr, nullptr, &img4, nullptr, nullptr, nullptr };
    runCase(preBound, 0u, { &img1, &img2, &buf1, &img3, nullptr }, 4u);

    // Unchanged slots skipped -> only changed 2 image SRVs coalesce into 1 command.
    std::vector<const FakeSrv*> partial = { &img1, &img2, &img3, &img4, nullptr, nullptr, nullptr, nullptr };
    runCase(partial, 0u, { &img1, &img5, &img3, &img6 }, 1u);
  }

  struct MockRawDriverConfig {
    uint32_t dw1Mask              = 0u;
    uint32_t dw3Ubo               = 0x31016FACu;
    uint32_t dw3Ssbo              = 0x31016FACu;
    uint32_t sizeAlign            = 4u;
    bool     corruptDw0           = false;
    bool     clearVaBit40         = false;
    bool     clearUboVaBit46      = false;
    bool     inconsistentBit46    = false;
    bool     shiftSizeGfx13       = false;
    bool     varyDw3              = false;
    bool     nonZeroNull          = false;
    uint32_t callCount            = 0u;
    uint32_t entryCount           = 0u;
  };

  MockRawDriverConfig g_mockDriver = { };

  void mockRawDriverWrite(
    const DxvkDescriptorCopyWorker*,
          DxvkDescriptor*           dst,
          uint32_t                  count,
    const DxvkDescriptorCopyBuffer* buffers) {
    g_mockDriver.callCount += 1u;
    g_mockDriver.entryCount += count;

    for (uint32_t i = 0u; i < count; i++) {
      std::array<uint32_t, 4u> raw = { };
      const auto& b = buffers[i];

      if (!b.size || !b.gpuAddress) {
        if (g_mockDriver.nonZeroNull)
          raw = { 0u, 0u, 0u, 0xDEADBEEFu };
      } else {
        uint64_t va = b.gpuAddress;
        if (g_mockDriver.clearVaBit40 && b.descriptorType == uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER))
          va &= ~(1ull << 40u);
        if (g_mockDriver.clearUboVaBit46 && b.descriptorType == uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER))
          va &= ~(1ull << 46u);
        if (g_mockDriver.inconsistentBit46 && i == 1u && b.descriptorType == uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER))
          va &= ~(1ull << 46u);

        uint32_t dw0 = uint32_t(va);
        if (g_mockDriver.corruptDw0)
          dw0 ^= 0x10u;

        uint32_t dw1 = (uint32_t(va >> 32u) & 0xFFFFu) | g_mockDriver.dw1Mask;
        uint32_t dw2 = g_mockDriver.shiftSizeGfx13
          ? (b.size >> 7u)
          : ((b.size + (g_mockDriver.sizeAlign - 1u)) & ~(g_mockDriver.sizeAlign - 1u));

        uint32_t dw3 = b.descriptorType == uint16_t(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
          ? g_mockDriver.dw3Ssbo
          : g_mockDriver.dw3Ubo;
        if (g_mockDriver.varyDw3)
          dw3 ^= (i & 3u);

        raw = { dw0, dw1, dw2, dw3 };
      }

      std::memcpy(dst[i].descriptor.data(), raw.data(), sizeof(raw));
    }
  }

  void testProbedRawBufferWriterAndBatching() {
    constexpr uint32_t DescSize = 16u;
    constexpr uint32_t SetSize  = 64u;
    const std::array<DxvkDescriptorUpdateInfo, 4> infos = {{
      { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0u  },
      { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 16u },
      { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 32u },
      { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 48u },
    }};
    DxvkDescriptorSetLayout layout(DescSize, SetSize, uint32_t(infos.size()), infos.data());

    // 1. Positive GFX10 (bc250 gfx1013) layout: dw1Mask=0, dw3=0x31016FAC, align=4.
    {
      g_mockDriver = { };
      g_mockDriver.dw3Ubo = 0x31016FACu;
      g_mockDriver.dw3Ssbo = 0x31016FACu;
      g_mockDriver.sizeAlign = 4u;

      DxvkDescriptorCopyWorker worker(&mockRawDriverWrite, 16u, 16u);
      CHECK(worker.usesProbedRawBufferWriter());
      CHECK(g_mockDriver.callCount == 1u);
      CHECK(g_mockDriver.entryCount == 10u);

      const auto& probed = worker.getProbedRawBufferLayout();
      CHECK(probed.ubo.vaAndMask == 0x0000FFFFFFFFFFF0ull);
      CHECK(probed.ssbo.vaAndMask == 0x0000FFFFFFFFFFF0ull);
      CHECK(probed.ubo.dw1Mask == 0u);
      CHECK(probed.ssbo.dw1Mask == 0u);
      CHECK(probed.ubo.dw3 == 0x31016FACu);
      CHECK(probed.ssbo.dw3 == 0x31016FACu);
      CHECK(probed.sizeAlign == 4u);

      // Reset counters: steady-state writes must make ZERO driver calls.
      g_mockDriver.callCount = 0u;
      g_mockDriver.entryCount = 0u;

      const std::array<DxvkDescriptorCopyBuffer, 4> bufs = {{
        { 0x0000100020003000ull, 80u,  0u, uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) },
        { 0x0000ABCD12345670ull, 257u, 1u, uint16_t(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) },
        { 0x0000000000000000ull, 0u,   2u, uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) },
        { 0x0000FEDCBA987650ull, 0u,   3u, uint16_t(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) },
      }};

      alignas(64) std::array<uint8_t, SetSize> probedOut;
      probedOut.fill(0xCCu);
      auto e = worker.allocEntry(&layout, probedOut.data(), 4u, 4u);
      for (uint32_t j = 0u; j < 4u; j++) {
        e.descriptors[j] = nullptr;
        e.buffers[j] = bufs[j];
      }
      worker.getSyncHandle();

      CHECK(g_mockDriver.callCount == 0u);
      CHECK(g_mockDriver.entryCount == 0u);

      // Compare bit-for-bit against direct mock driver output.
      DxvkDescriptor refDescs[4] = { };
      mockRawDriverWrite(nullptr, refDescs, 4u, bufs.data());
      const DxvkDescriptor* refPtrs[4] = { &refDescs[0], &refDescs[1], &refDescs[2], &refDescs[3] };
      alignas(64) std::array<uint8_t, SetSize> refOut;
      refOut.fill(0xDDu);
      layout.update(refOut.data(), refPtrs);
      CHECK(std::memcmp(probedOut.data(), refOut.data(), SetSize) == 0);

      // Runtime fallback guards: VA >= 2^48, sub-16B VA alignment (bits [3:0]),
      // size > UINT32_MAX - 3, and unsupported descriptor type.
      g_mockDriver.callCount = 0u;
      g_mockDriver.entryCount = 0u;
      const std::array<DxvkDescriptorCopyBuffer, 4> guardBufs = {{
        { 0x0000100020003000ull, 64u,         0u, uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) },
        { 0x0001000000001000ull, 64u,         1u, uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) },
        { 0x0000100020004000ull, 0xFFFFFFFDu, 2u, uint16_t(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) },
        { 0x0000100020005000ull, 64u,         3u, uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER) },
      }};
      alignas(64) std::array<uint8_t, SetSize> guardOut;
      guardOut.fill(0xCCu);
      auto ge = worker.allocEntry(&layout, guardOut.data(), 4u, 4u);
      for (uint32_t j = 0u; j < 4u; j++) {
        ge.descriptors[j] = nullptr;
        ge.buffers[j] = guardBufs[j];
      }
      worker.getSyncHandle();
      // Entry 0 runs inline; entries 1, 2, 3 each fall back to mockRawDriverWrite.
      CHECK(g_mockDriver.callCount == 3u);
      CHECK(g_mockDriver.entryCount == 3u);

      // Sub-16-byte-aligned VA (bits [3:0] non-zero) must fall back cleanly.
      g_mockDriver.callCount = 0u;
      g_mockDriver.entryCount = 0u;
      const std::array<DxvkDescriptorCopyBuffer, 4> alignGuardBufs = {{
        { 0x0000100020003004ull, 64u, 0u, uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) },
        { 0x0000100020003010ull, 64u, 1u, uint16_t(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) },
        { 0x0000100020003008ull, 64u, 2u, uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) },
        { 0x0000100020003020ull, 64u, 3u, uint16_t(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) },
      }};
      alignas(64) std::array<uint8_t, SetSize> alignGuardOut;
      alignGuardOut.fill(0xCCu);
      auto age = worker.allocEntry(&layout, alignGuardOut.data(), 4u, 4u);
      for (uint32_t j = 0u; j < 4u; j++) {
        age.descriptors[j] = nullptr;
        age.buffers[j] = alignGuardBufs[j];
      }
      worker.getSyncHandle();
      // Entries 0 (..04) and 2 (..08) fall back; entries 1 (..10) and 3 (..20) run inline.
      CHECK(g_mockDriver.callCount == 2u);
      CHECK(g_mockDriver.entryCount == 2u);

      DxvkDescriptor refAlignDescs[4] = { };
      mockRawDriverWrite(nullptr, refAlignDescs, 4u, alignGuardBufs.data());
      const DxvkDescriptor* refAlignPtrs[4] = { &refAlignDescs[0], &refAlignDescs[1], &refAlignDescs[2], &refAlignDescs[3] };
      alignas(64) std::array<uint8_t, SetSize> refAlignOut;
      refAlignOut.fill(0xDDu);
      layout.update(refAlignOut.data(), refAlignPtrs);
      CHECK(std::memcmp(alignGuardOut.data(), refAlignOut.data(), SetSize) == 0);
    }

    // 2. Positive RADV has_smem_with_null_prt_bug layout (UBO clears bit 46, SSBO keeps bit 46).
    {
      g_mockDriver = { };
      g_mockDriver.dw1Mask = 0x00020000u;
      g_mockDriver.dw3Ubo  = 0x31002FACu;
      g_mockDriver.dw3Ssbo = 0x31016FACu;
      g_mockDriver.sizeAlign = 4u;
      g_mockDriver.clearUboVaBit46 = true;

      DxvkDescriptorCopyWorker worker(&mockRawDriverWrite, 16u, 16u);
      CHECK(worker.usesProbedRawBufferWriter());
      const auto& probed = worker.getProbedRawBufferLayout();
      CHECK(probed.ubo.vaAndMask  == 0x0000BFFFFFFFFFF0ull);
      CHECK(probed.ssbo.vaAndMask == 0x0000FFFFFFFFFFF0ull);
      CHECK(probed.ubo.dw1Mask    == 0x00020000u);
      CHECK(probed.ssbo.dw1Mask   == 0x00020000u);
      CHECK(probed.ubo.dw3        == 0x31002FACu);
      CHECK(probed.ssbo.dw3       == 0x31016FACu);
      CHECK(probed.sizeAlign      == 4u);

      g_mockDriver.callCount = 0u;
      g_mockDriver.entryCount = 0u;

      // Include bit 46 = 1 in both UBO and SSBO VAs to verify bit-for-bit parity.
      const std::array<DxvkDescriptorCopyBuffer, 4> prtBufs = {{
        { 0x00004123456789A0ull, 80u,  0u, uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) },
        { 0x00004123456789A0ull, 257u, 1u, uint16_t(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) },
        { 0x0000FEDCBA987600ull, 128u, 2u, uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) },
        { 0x0000FEDCBA987600ull, 128u, 3u, uint16_t(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) },
      }};

      alignas(64) std::array<uint8_t, SetSize> probedOut;
      probedOut.fill(0xCCu);
      auto e = worker.allocEntry(&layout, probedOut.data(), 4u, 4u);
      for (uint32_t j = 0u; j < 4u; j++) {
        e.descriptors[j] = nullptr;
        e.buffers[j] = prtBufs[j];
      }
      worker.getSyncHandle();
      CHECK(g_mockDriver.callCount == 0u);

      DxvkDescriptor refDescs[4] = { };
      mockRawDriverWrite(nullptr, refDescs, 4u, prtBufs.data());
      const DxvkDescriptor* refPtrs[4] = { &refDescs[0], &refDescs[1], &refDescs[2], &refDescs[3] };
      alignas(64) std::array<uint8_t, SetSize> refOut;
      refOut.fill(0xDDu);
      layout.update(refOut.data(), refPtrs);
      CHECK(std::memcmp(probedOut.data(), refOut.data(), SetSize) == 0);
    }

    // 3. Positive exact-size (align=1) layout.
    {
      g_mockDriver = { };
      g_mockDriver.sizeAlign = 1u;

      DxvkDescriptorCopyWorker worker(&mockRawDriverWrite, 16u, 16u);
      CHECK(worker.usesProbedRawBufferWriter());
      CHECK(worker.getProbedRawBufferLayout().sizeAlign == 1u);
    }

    // 4. Negative controls: every unsafe layout deviation must reject the probe and fall back.
    auto checkRejected = [] (const MockRawDriverConfig& cfg, uint32_t uboSize, uint32_t ssboSize) {
      g_mockDriver = cfg;
      DxvkDescriptorCopyWorker worker(&mockRawDriverWrite, uboSize, ssboSize);
      CHECK(!worker.usesProbedRawBufferWriter());
    };

    // Non-16B descriptor sizes
    checkRejected(MockRawDriverConfig{}, 32u, 16u);
    checkRejected(MockRawDriverConfig{}, 16u, 8u);

    // Mismatched dw0
    { MockRawDriverConfig c; c.corruptDw0 = true; checkRejected(c, 16u, 16u); }
    // Truncating VA bit 40 (< bit 44): must fail closed!
    { MockRawDriverConfig c; c.clearVaBit40 = true; checkRejected(c, 16u, 16u); }
    // Non-deterministic / inconsistent clearing of bit 46 across probes: must fail closed!
    { MockRawDriverConfig c; c.inconsistentBit46 = true; checkRejected(c, 16u, 16u); }
    // Shifted size (GFX13 num_records >> 7)
    { MockRawDriverConfig c; c.shiftSizeGfx13 = true; checkRejected(c, 16u, 16u); }
    // Varying dw3 across probes
    { MockRawDriverConfig c; c.varyDw3 = true; checkRejected(c, 16u, 16u); }
    // Zero dw3
    { MockRawDriverConfig c; c.dw3Ubo = 0u; c.dw3Ssbo = 0u; checkRejected(c, 16u, 16u); }
    // Non-zero null descriptor
    { MockRawDriverConfig c; c.nonZeroNull = true; checkRejected(c, 16u, 16u); }

    // 5. Cross-range batching in processBlock (generic fallback path).
    {
      g_mockDriver = { };
      DxvkDescriptorCopyWorker worker(&mockRawDriverWrite);

      // 80 ranges x 2 buffers = 160 buffers (> MaxNumUniformBufferSlots=128)
      // interleaved with 0-buffer ranges -> must batch into exactly 2 calls (128 + 32).
      constexpr uint32_t BufRanges = 80u;
      std::array<DxvkDescriptorUpdateInfo, 2> twoInfos = {{
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0u  },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16u },
      }};
      DxvkDescriptorSetLayout twoLayout(16u, 32u, 2u, twoInfos.data());

      DxvkDescriptor imgDesc = { };
      fillDescriptorPattern(imgDesc, 0x5Au);
      std::array<DxvkDescriptorUpdateInfo, 1> oneImgInfo = {{
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 0u },
      }};
      DxvkDescriptorSetLayout imgLayout(16u, 16u, 1u, oneImgInfo.data());

      std::vector<std::array<uint8_t, 32>> bufOuts(BufRanges);
      std::vector<std::array<uint8_t, 16>> imgOuts(BufRanges);
      std::vector<DxvkDescriptorCopyBuffer> allBufs;
      allBufs.reserve(BufRanges * 2u);

      for (uint32_t r = 0u; r < BufRanges; r++) {
        auto ie = worker.allocEntry(&imgLayout, imgOuts[r].data(), 1u, 0u);
        ie.descriptors[0u] = &imgDesc;

        auto be = worker.allocEntry(&twoLayout, bufOuts[r].data(), 2u, 2u);
        be.descriptors[0u] = nullptr;
        be.descriptors[1u] = nullptr;
        be.buffers[0u] = { 0x0000100000000000ull + uint64_t(r) * 256u, 64u,  0u, uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) };
        be.buffers[1u] = { 0x0000200000000000ull + uint64_t(r) * 256u, 128u, 1u, uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) };
        allBufs.push_back(be.buffers[0u]);
        allBufs.push_back(be.buffers[1u]);
      }

      worker.getSyncHandle();
      CHECK(!worker.hasPendingEntries());
      CHECK(g_mockDriver.callCount == 2u);
      CHECK(g_mockDriver.entryCount == BufRanges * 2u);

      // Verify every image set and every buffer set matches reference byte-for-byte.
      for (uint32_t r = 0u; r < BufRanges; r++) {
        CHECK(std::memcmp(imgOuts[r].data(), imgDesc.descriptor.data(), 16u) == 0);

        DxvkDescriptor refDescs[2] = { };
        mockRawDriverWrite(nullptr, refDescs, 2u, &allBufs[r * 2u]);
        const DxvkDescriptor* refPtrs[2] = { &refDescs[0], &refDescs[1] };
        alignas(32) std::array<uint8_t, 32> refOut = { };
        twoLayout.update(refOut.data(), refPtrs);
        CHECK(std::memcmp(bufOuts[r].data(), refOut.data(), 32u) == 0);
      }
    }
  }

  // Minimal DxvkPagedResource subclass to test B1 tracking state transitions on host.
  class TestPagedResource final : public DxvkPagedResource {
  public:
    explicit TestPagedResource(DxvkMemoryAllocator& allocator)
    : DxvkPagedResource(allocator) { }

    Rc<DxvkResourceAllocation> relocateStorage(DxvkAllocationModes) override {
      return nullptr;
    }

    DxvkSparsePageTable* getSparsePageTable() override {
      return nullptr;
    }

    void setDebugName(const char*) override { }

    const char* getDebugName() const override {
      return "TestPagedResource";
    }
  };

  void testDiscardTrackingAndDirectInline() {
    // --- B1: isTrackedReadOnly, GPU-write negative controls, plain UBO predicate & WAR check ---
    {
      // TestPagedResource only stores a pointer to allocator and never dereferences it
      // unless registerResource/unregisterResource are called (not called by base ctor).
      auto* dummyAlloc = reinterpret_cast<DxvkMemoryAllocator*>(uintptr_t(0x1000u));
      TestPagedResource res(*dummyAlloc);

      // Initial state (m_trackId == 0): never tracked read-only, even for trackingId == 0.
      CHECK(!res.isTrackedReadOnly(0u));
      CHECK(!res.isTrackedReadOnly(1u));
      CHECK(!res.isTracked(1u, DxvkAccess::Read));
      CHECK(!res.isTracked(1u, DxvkAccess::Write));

      // First read in cmdlist 5 -> trackId returns true; second read returns false.
      CHECK(res.trackId(5u, DxvkAccess::Read));
      CHECK(!res.trackId(5u, DxvkAccess::Read));
      CHECK(res.isTrackedReadOnly(5u));
      CHECK(!res.isTrackedReadOnly(4u));
      CHECK(!res.isTrackedReadOnly(6u));
      CHECK(!res.isTracked(5u, DxvkAccess::Read));
      CHECK(res.isTracked(5u, DxvkAccess::Write));

      // Plain UBO discard fast path: when isTrackedReadOnly(5) is true and !hasGfxStores,
      // skipping resetTracking preserves tracking in cmdlist 5 (no duplicate DxvkResourceRef)
      // while cmdlist 6 still re-tracks on first use.
      CHECK(!res.trackId(5u, DxvkAccess::Read));
      CHECK(res.isTracked(5u, DxvkAccess::Write)); // WAR guard sees prior read in cmdlist 5!
      CHECK(!res.isTracked(6u, DxvkAccess::Write));

      // Negative control 1: GPU write in cmdlist 5 clears isTrackedReadOnly -> must resetTracking!
      CHECK(res.trackId(5u, DxvkAccess::Write));
      CHECK(!res.isTrackedReadOnly(5u));
      CHECK(res.isTracked(5u, DxvkAccess::Read));
      res.resetTracking();
      CHECK(!res.isTrackedReadOnly(5u));
      CHECK(!res.isTracked(5u, DxvkAccess::Write));

      // Negative control 2: hasGfxStores() forces resetTracking even if read-only in cmdlist 6.
      CHECK(res.trackId(6u, DxvkAccess::Read));
      CHECK(res.isTrackedReadOnly(6u));
      CHECK(!res.hasGfxStores());
      CHECK(!res.trackGfxStores());
      CHECK(res.hasGfxStores());

      // Plain uniform buffer usage predicate parity (matches DxvkBuffer ctor).
      auto isPlainUbo = [] (VkBufferCreateFlags flags, VkBufferUsageFlags usage) {
        const VkBufferUsageFlags nonTransfer = usage &
          ~(VK_BUFFER_USAGE_TRANSFER_DST_BIT |
            VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
        return !flags && nonTransfer == VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
      };

      const VkBufferUsageFlags cbBase = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT
        | VK_BUFFER_USAGE_TRANSFER_SRC_BIT
        | VK_BUFFER_USAGE_TRANSFER_DST_BIT
        | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
      CHECK(isPlainUbo(0u, cbBase));
      CHECK(!isPlainUbo(0u, cbBase | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT));
      CHECK(!isPlainUbo(0u, cbBase | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT));
      CHECK(!isPlainUbo(0u, cbBase | VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT));
      CHECK(!isPlainUbo(0u, cbBase | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT));
      CHECK(!isPlainUbo(VK_BUFFER_CREATE_SPARSE_BINDING_BIT, cbBase));
    }

    // --- B3: DxvkResourceAllocation::initRef + DxvkCsThread::executeInlineDirect ordering ---
    {
      DxvkResourceAllocation a(nullptr, nullptr);
      DxvkMemoryPerfTestAccess::initAllocation(&a, DxvkAllocationFlags(), 256u, 0u);
      CHECK(DxvkMemoryPerfTestAccess::getUseCount(&a) == 0u);
      a.initRef();
      CHECK(DxvkMemoryPerfTestAccess::getUseCount(&a) == 1u);
      CHECK(a.hasSingleReference());
      a.incRef();
      CHECK(DxvkMemoryPerfTestAccess::getUseCount(&a) == 2u);
      a.decRef();
      CHECK(DxvkMemoryPerfTestAccess::getUseCount(&a) == 1u);
    }

    {
      DxvkCsThread cs(nullptr, true);
      DxvkCsChunkPool pool;
      std::vector<int> order;

      // 1. Empty chunk -> direct inline execution runs immediately with zero chunk push.
      DxvkCsChunkRef chunk(pool.allocChunk(DxvkCsChunkFlag::SingleUse), &pool);
      CHECK(chunk->empty());
      bool ranDirect = cs.executeInlineDirect([&] (DxvkContext*) {
        order.push_back(1);
      });
      CHECK(ranDirect);
      CHECK(chunk->empty());
      CHECK(order.size() == 1u && order[0] == 1);

      // 2. Non-empty chunk (draw queued before Map(WRITE_DISCARD)) -> MUST NOT bypass chunk!
      chunk->push([&] (DxvkContext*) { order.push_back(2); });
      CHECK(!chunk->empty());
      if (!chunk->empty() || !cs.executeInlineDirect([&] (DxvkContext*) { order.push_back(3); })) {
        chunk->push([&] (DxvkContext*) { order.push_back(3); });
      }
      // Prior draw (2) and discard (3) still queued in strict FIFO order.
      CHECK(order.size() == 1u);
      cs.dispatchChunkInPlace(chunk);
      CHECK(order.size() == 3u && order[0] == 1 && order[1] == 2 && order[2] == 3);
      CHECK(chunk && chunk->empty());

      // 3. Re-entrant executeInlineDirect from inside an executing chunk must return false
      //    so caller defers it behind the outer chunk rather than executing out-of-order.
      chunk->push([&] (DxvkContext*) {
        order.push_back(10);
        bool nestedDirect = cs.executeInlineDirect([&] (DxvkContext*) {
          order.push_back(999);
        });
        CHECK(!nestedDirect);
        DxvkCsChunkRef deferred(pool.allocChunk(DxvkCsChunkFlag::SingleUse), &pool);
        deferred->push([&] (DxvkContext*) { order.push_back(12); });
        cs.dispatchChunk(std::move(deferred));
        order.push_back(11);
      });
      cs.dispatchChunkInPlace(chunk);
      CHECK(order.size() == 6u && order[3] == 10 && order[4] == 11 && order[5] == 12);

      // 4. Exception safety in executeInlineDirect: non-DxvkError resets m_inlineBusy.
      bool caught = false;
      try {
        cs.executeInlineDirect([&] (DxvkContext*) { throw 42; });
      } catch (int v) {
        caught = (v == 42);
      }
      CHECK(caught);
      CHECK(cs.executeInlineDirect([&] (DxvkContext*) { order.push_back(20); }));
      CHECK(order.back() == 20);
    }
  }

  void testDirectWcProbedDescriptorEmission() {
    // 1. Positive and negative tests for DxvkDescriptorSetLayout::isContiguousRawBuffer16().
    {
      const std::array<DxvkDescriptorUpdateInfo, 4> pure4 = {{
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0u  },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 16u },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 32u },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 48u },
      }};
      DxvkDescriptorSetLayout layoutPure4(16u, 64u, 4u, pure4.data());
      CHECK(layoutPure4.isContiguousRawBuffer16());
      CHECK(layoutPure4.getMemorySize() == 64u);

      const std::array<DxvkDescriptorUpdateInfo, 2> pure2Padded = {{
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0u  },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16u },
      }};
      DxvkDescriptorSetLayout layoutPure2Padded(16u, 64u, 2u, pure2Padded.data());
      CHECK(layoutPure2Padded.isContiguousRawBuffer16());
      CHECK(layoutPure2Padded.getMemorySize() == 64u);

      const std::array<DxvkDescriptorUpdateInfo, 2> mixedImgBuf = {{
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  0u  },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16u },
      }};
      DxvkDescriptorSetLayout layoutMixed(16u, 64u, 2u, mixedImgBuf.data());
      CHECK(!layoutMixed.isContiguousRawBuffer16());

      DxvkDescriptorSetLayout layoutWrongSize(32u, 64u, 2u, pure2Padded.data());
      CHECK(!layoutWrongSize.isContiguousRawBuffer16());

      const std::array<DxvkDescriptorUpdateInfo, 2> gapped = {{
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0u  },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 32u },
      }};
      DxvkDescriptorSetLayout layoutGapped(16u, 64u, 2u, gapped.data());
      CHECK(!layoutGapped.isContiguousRawBuffer16());

      const std::array<DxvkDescriptorUpdateInfo, 2> nonZeroBase = {{
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16u },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 32u },
      }};
      DxvkDescriptorSetLayout layoutNonZeroBase(16u, 64u, 2u, nonZeroBase.data());
      CHECK(!layoutNonZeroBase.isContiguousRawBuffer16());

      DxvkDescriptorSetLayout layoutEmpty(16u, 64u, 0u, nullptr);
      CHECK(!layoutEmpty.isContiguousRawBuffer16());

      DxvkDescriptorSetLayout layoutTooSmall(16u, 16u, 2u, pure2Padded.data());
      CHECK(!layoutTooSmall.isContiguousRawBuffer16());
    }

    // 2. Direct-to-WC probed emission with tail zeroing, permuted indexInSet,
    //    single-descriptor fallback guards, and mixed-range blocks.
    {
      g_mockDriver = { };
      g_mockDriver.dw1Mask = 0x00020000u;
      g_mockDriver.dw3Ubo  = 0x31002FACu;
      g_mockDriver.dw3Ssbo = 0x31016FACu;
      g_mockDriver.sizeAlign = 4u;
      g_mockDriver.clearUboVaBit46 = true;

      DxvkDescriptorCopyWorker worker(&mockRawDriverWrite, 16u, 16u);
      CHECK(worker.usesProbedRawBufferWriter());

      // Case A: 3 buffers (48 bytes) in a 128-byte set with 80 bytes of tail padding,
      // plus permuted indexInSet ordering.
      constexpr uint32_t PaddedSetSize = 128u;
      const std::array<DxvkDescriptorUpdateInfo, 3> buf3Infos = {{
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0u  },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 16u },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 32u },
      }};
      DxvkDescriptorSetLayout buf3Layout(16u, PaddedSetSize, 3u, buf3Infos.data());
      CHECK(buf3Layout.isContiguousRawBuffer16());

      g_mockDriver.callCount = 0u;
      g_mockDriver.entryCount = 0u;

      const std::array<DxvkDescriptorCopyBuffer, 3> permBufs = {{
        { 0x00004123456789A0ull, 257u, 2u, uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) },
        { 0x0000100020003000ull, 80u,  0u, uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) },
        { 0x00004FEDCBA98760ull, 513u, 1u, uint16_t(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) },
      }};

      alignas(64) std::array<uint8_t, PaddedSetSize> directOut;
      directOut.fill(0xCCu);
      auto e = worker.allocEntry(&buf3Layout, directOut.data(), 3u, 3u);
      for (uint32_t j = 0u; j < 3u; j++) {
        e.descriptors[j] = nullptr;
        e.buffers[j] = permBufs[j];
      }
      worker.getSyncHandle();

      CHECK(g_mockDriver.callCount == 0u);
      CHECK(g_mockDriver.entryCount == 0u);

      // Reference output ordered by indexInSet.
      DxvkDescriptor refDescs[3] = { };
      mockRawDriverWrite(nullptr, refDescs, 3u, permBufs.data());
      const DxvkDescriptor* refPtrs[3] = { nullptr, nullptr, nullptr };
      for (uint32_t j = 0u; j < 3u; j++)
        refPtrs[permBufs[j].indexInSet] = &refDescs[j];

      alignas(64) std::array<uint8_t, PaddedSetSize> refOut;
      refOut.fill(0xDDu);
      buf3Layout.update(refOut.data(), refPtrs);
      CHECK(std::memcmp(directOut.data(), refOut.data(), PaddedSetSize) == 0);

      for (uint32_t b = 48u; b < PaddedSetSize; b++)
        CHECK(directOut[b] == 0u);

      // Case B: Fallback guards on direct-to-WC path (zero VA with non-zero size,
      // VA >= 2^48, sub-16B VA, size overflow, unsupported type) + tail zeroing.
      constexpr uint32_t GuardSetSize = 128u;
      const std::array<DxvkDescriptorUpdateInfo, 6> guardInfos = {{
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0u  },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16u },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 32u },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 48u },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 64u },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 80u },
      }};
      DxvkDescriptorSetLayout guardLayout(16u, GuardSetSize, 6u, guardInfos.data());
      CHECK(guardLayout.isContiguousRawBuffer16());

      const std::array<DxvkDescriptorCopyBuffer, 6> guardBufs = {{
        { 0x0000100020003000ull, 64u,         0u, uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) },
        { 0x0000000000000000ull, 64u,         1u, uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) },
        { 0x0001000000001000ull, 64u,         2u, uint16_t(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) },
        { 0x0000100020003004ull, 64u,         3u, uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) },
        { 0x0000100020004000ull, 0xFFFFFFFDu, 4u, uint16_t(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) },
        { 0x0000100020005000ull, 64u,         5u, uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER) },
      }};

      g_mockDriver.callCount = 0u;
      g_mockDriver.entryCount = 0u;

      alignas(64) std::array<uint8_t, GuardSetSize> guardOut;
      guardOut.fill(0xAAu);
      auto ge = worker.allocEntry(&guardLayout, guardOut.data(), 6u, 6u);
      for (uint32_t j = 0u; j < 6u; j++) {
        ge.descriptors[j] = nullptr;
        ge.buffers[j] = guardBufs[j];
      }
      worker.getSyncHandle();

      // Slot 0 runs inline; slots 1..5 each trigger single-descriptor fallback.
      CHECK(g_mockDriver.callCount == 5u);
      CHECK(g_mockDriver.entryCount == 5u);

      DxvkDescriptor refGuardDescs[6] = { };
      mockRawDriverWrite(nullptr, refGuardDescs, 6u, guardBufs.data());
      const DxvkDescriptor* refGuardPtrs[6] = {
        &refGuardDescs[0], &refGuardDescs[1], &refGuardDescs[2],
        &refGuardDescs[3], &refGuardDescs[4], &refGuardDescs[5],
      };
      alignas(64) std::array<uint8_t, GuardSetSize> refGuardOut;
      refGuardOut.fill(0xBBu);
      guardLayout.update(refGuardOut.data(), refGuardPtrs);
      CHECK(std::memcmp(guardOut.data(), refGuardOut.data(), GuardSetSize) == 0);
      for (uint32_t b = 96u; b < GuardSetSize; b++)
        CHECK(guardOut[b] == 0u);

      // Case C: Single block mixing pure image range (bufferCount == 0),
      // mixed image+buffer range (fallback batch), and direct-to-WC buffer range.
      const std::array<DxvkDescriptorUpdateInfo, 1> imgOnlyInfo = {{
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 0u },
      }};
      DxvkDescriptorSetLayout imgOnlyLayout(16u, 64u, 1u, imgOnlyInfo.data());
      CHECK(!imgOnlyLayout.isContiguousRawBuffer16());

      const std::array<DxvkDescriptorUpdateInfo, 2> mixedInfos = {{
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  0u  },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16u },
      }};
      DxvkDescriptorSetLayout mixedLayout(16u, 64u, 2u, mixedInfos.data());
      CHECK(!mixedLayout.isContiguousRawBuffer16());

      DxvkDescriptor imgDesc = { };
      fillDescriptorPattern(imgDesc, 0x37u);

      alignas(64) std::array<uint8_t, 64> outImg;
      alignas(64) std::array<uint8_t, 64> outMixed;
      alignas(64) std::array<uint8_t, PaddedSetSize> outDirect;
      outImg.fill(0xEEu);
      outMixed.fill(0xEEu);
      outDirect.fill(0xEEu);

      const DxvkDescriptorCopyBuffer mixedBuf = {
        0x0000123456789AB0ull, 128u, 1u, uint16_t(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)
      };

      g_mockDriver.callCount = 0u;
      g_mockDriver.entryCount = 0u;

      auto r0 = worker.allocEntry(&imgOnlyLayout, outImg.data(), 1u, 0u);
      r0.descriptors[0] = &imgDesc;

      auto r1 = worker.allocEntry(&mixedLayout, outMixed.data(), 2u, 1u);
      r1.descriptors[0] = &imgDesc;
      r1.descriptors[1] = nullptr;
      r1.buffers[0] = mixedBuf;

      auto r2 = worker.allocEntry(&buf3Layout, outDirect.data(), 3u, 3u);
      for (uint32_t j = 0u; j < 3u; j++) {
        r2.descriptors[j] = nullptr;
        r2.buffers[j] = permBufs[j];
      }

      worker.getSyncHandle();
      CHECK(g_mockDriver.callCount == 0u);
      CHECK(std::memcmp(outImg.data(), imgDesc.descriptor.data(), 16u) == 0);
      for (uint32_t b = 16u; b < 64u; b++)
        CHECK(outImg[b] == 0u);

      DxvkDescriptor refMixedBuf = { };
      mockRawDriverWrite(nullptr, &refMixedBuf, 1u, &mixedBuf);
      const DxvkDescriptor* refMixedPtrs[2] = { &imgDesc, &refMixedBuf };
      alignas(64) std::array<uint8_t, 64> refMixedOut;
      refMixedOut.fill(0xDDu);
      mixedLayout.update(refMixedOut.data(), refMixedPtrs);
      CHECK(std::memcmp(outMixed.data(), refMixedOut.data(), 64u) == 0);
      CHECK(std::memcmp(outDirect.data(), refOut.data(), PaddedSetSize) == 0);
    }
  }

}

int main() {
  testDescriptorWorkerScalarReset();
  testSharedCacheFreeChainAndBatchRelease();
  testLocalCacheFastPopAndOomBypass();
  testCoalescedSrvBindParity();
  testProbedRawBufferWriterAndBatching();
  testDiscardTrackingAndDirectInline();
  testDirectWcProbedDescriptorEmission();

  if (g_failures) {
    std::fprintf(stderr, "dxvk_inline_perf2_test FAILED (%d failures)\n", g_failures);
    return 1;
  }

  std::printf("dxvk_inline_perf2_test PASSED\n");
  return 0;
}
