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

    // 2 consecutive image SRVs (nagi_bench PSSetShaderResources(0, 2)) -> 1 CS command.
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

}

int main() {
  testDescriptorWorkerScalarReset();
  testSharedCacheFreeChainAndBatchRelease();
  testLocalCacheFastPopAndOomBypass();
  testCoalescedSrvBindParity();

  if (g_failures) {
    std::fprintf(stderr, "dxvk_inline_perf2_test FAILED (%d failures)\n", g_failures);
    return 1;
  }

  std::printf("dxvk_inline_perf2_test PASSED\n");
  return 0;
}
