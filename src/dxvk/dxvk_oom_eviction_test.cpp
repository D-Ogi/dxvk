// Copyright (c) 2026 D-Ogi
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Host unit test for DXVK OOM & eviction stability fixes:
//  1. DxvkMemoryAllocator::evictResources() defers Rc<DxvkPagedResource>
//     destruction until after m_resourceMutex and m_mutex are released when
//     requestEviction() returns false (prevents self-deadlock on ~DxvkPagedResource
//     -> unregisterResource() / freeAllocation()).
//  2. DxvkMemoryAllocator::moveDefragChunk() defers Rc<DxvkPagedResource>
//     destruction until after both mutexes are released when
//     m_relocations.addResource() rejects the request without consuming resource.
//  3. DxvkMemoryAllocator::evictResources() moves demoted resources into
//     m_relocations when accepted, and defers duplicate defrag rejections.
//  4. Inline capacity bound: evictResources() and moveDefragChunk() stop once
//     deferredRelease fills its reserved 64-entry inline buffer so push_back
//     never heap-allocates or throws std::bad_alloc under locks.
//  5. DxvkMemoryAllocator::requestMakeResident() keeps its reference outside
//     m_resourceMutex.
//  6. Multi-threaded stress test: concurrent eviction/defrag + last-ref drops
//     whose destructors lock both m_resourceMutex and m_mutex + relocation poll.
//  7. Real D3D11Buffer and D3D11CommonTexture discard-slice null-safety helpers
//     (SelectDiscardMapPtr / HasValidMappedSlice).
//
// Runs on the host without a Vulkan device or GPU.

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

#include "../d3d11/d3d11_buffer.h"
#include "../d3d11/d3d11_texture.h"
#include "../util/util_error.h"
#include "dxvk_memory.h"
#include "dxvk_sparse.h"

namespace dxvk {

  Logger Logger::s_instance("dxvk_oom_eviction_test.log");

  struct DxvkMemoryEvictionTestAccess {
    static std::unique_ptr<DxvkMemoryAllocator> createTestAllocator() {
      return std::unique_ptr<DxvkMemoryAllocator>(new DxvkMemoryAllocator(nullptr));
    }

    static DxvkMemoryType& setupDeviceLocalType(
            DxvkMemoryAllocator&  allocator,
            VkDeviceSize          chunkSize,
            VkDeviceSize          budgetSize) {
      auto& heap = allocator.m_memHeaps[0];
      heap.index = 0u;
      heap.memoryTypes = 1u;
      heap.memoryBudget = budgetSize;
      heap.properties.size = budgetSize;
      heap.properties.flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
      heap.enforceBudget = true;

      auto& type = allocator.m_memTypes[0];
      type.index = 0u;
      type.properties.heapIndex = 0u;
      type.properties.propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
      type.heap = &heap;
      type.stats.memoryAllocated = budgetSize;
      type.stats.memoryUsed = chunkSize;
      type.devicePool.maxChunkSize = chunkSize;
      type.devicePool.nextChunkSize = chunkSize;
      type.devicePool.nextDefragChunk = ~0u;
      type.devicePool.nextEvictChunk = ~0u;

      uint32_t chunkIdx = type.devicePool.pageAllocator.addChunk(chunkSize);
      int64_t addr = type.devicePool.pageAllocator.alloc(DxvkPageAllocator::PageSize, DxvkPageAllocator::PageSize);
      (void)addr;

      if (chunkIdx >= type.devicePool.chunks.size())
        type.devicePool.chunks.resize(chunkIdx + 1u);

      type.devicePool.chunks[chunkIdx].memory.memory = VkDeviceMemory(uintptr_t(0x1000u));
      type.devicePool.chunks[chunkIdx].memory.size = chunkSize;
      type.devicePool.chunks[chunkIdx].canMove = true;
      return type;
    }

    static void initChunkAllocation(
            DxvkResourceAllocation* alloc,
            uint64_t                cookie,
            VkDeviceMemory          memory,
            VkDeviceSize            offset,
            VkDeviceSize            size,
            void*                   mapPtr,
            DxvkAllocationFlags     flags) {
      alloc->m_flags = flags;
      alloc->m_memory = memory;
      alloc->m_address = offset;
      alloc->m_size = size;
      alloc->m_mapPtr = mapPtr;
      alloc->m_resourceCookie.store(cookie, std::memory_order_relaxed);
    }

    static dxvk::mutex& allocatorMutex(DxvkMemoryAllocator& allocator) {
      return allocator.m_mutex;
    }

    static size_t resourceMapSize(DxvkMemoryAllocator& allocator) {
      std::lock_guard lock(allocator.m_resourceMutex);
      return allocator.m_resourceMap.size();
    }

    static bool addRelocation(
            DxvkMemoryAllocator&          allocator,
            Rc<DxvkPagedResource>&&       resource,
      const DxvkResourceAllocation*       allocation,
            DxvkAllocationModes           mode,
            bool                          changesResidency) {
      return allocator.m_relocations.addResource(
        std::move(resource), allocation, mode, changesResidency);
    }

    static void clearRelocations(DxvkMemoryAllocator& allocator) {
      allocator.m_relocations.clear();
    }

    static void evictResources(
            DxvkMemoryAllocator&                      allocator,
            DxvkMemoryType&                           type,
            small_vector<Rc<DxvkPagedResource>, 64u>& deferredRelease) {
      allocator.evictResources(type, deferredRelease);
    }

    static void moveDefragChunk(
            DxvkMemoryAllocator&                      allocator,
            DxvkMemoryType&                           type,
            small_vector<Rc<DxvkPagedResource>, 64u>& deferredRelease) {
      allocator.moveDefragChunk(type, deferredRelease);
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

  class TestPagedResource final : public DxvkPagedResource {
  public:
    TestPagedResource(
            DxvkMemoryAllocator&   allocator,
            std::atomic<uint32_t>* destroyCounter,
            bool                   lockAllocatorOnDestroy)
    : DxvkPagedResource(allocator),
      m_destroyCounter(destroyCounter),
      m_lockAllocatorOnDestroy(lockAllocatorOnDestroy) {
      m_allocator->registerResource(this);
    }

    ~TestPagedResource() override {
      // Mirrors ~DxvkBuffer() / ~DxvkImage():
      // 1. unregisterResource() acquires m_resourceMutex.
      // 2. Destroying m_storage -> freeAllocation() acquires m_mutex.
      // Either lock would self-deadlock if ~TestPagedResource() ran while
      // evictResources() or moveDefragChunk() still held those mutexes.
      m_allocator->unregisterResource(this);

      if (m_lockAllocatorOnDestroy) {
        std::lock_guard lock(DxvkMemoryEvictionTestAccess::allocatorMutex(*m_allocator));
        m_destroyCounter->fetch_add(1u, std::memory_order_relaxed);
      } else {
        m_destroyCounter->fetch_add(1u, std::memory_order_relaxed);
      }
    }

    void setResidency(DxvkResourceResidency residency) {
      updateResidencyStatus(residency);
    }

    DxvkSparsePageTable* getSparsePageTable() override { return nullptr; }

    Rc<DxvkResourceAllocation> relocateStorage(DxvkAllocationModes) override {
      return nullptr;
    }

    void setDebugName(const char*) override { }

    const char* getDebugName() const override { return "TestPagedResource"; }

  private:
    std::atomic<uint32_t>* m_destroyCounter = nullptr;
    bool                   m_lockAllocatorOnDestroy = true;
  };


  void testEvictResourcesDefersDestructionOutsideLocks() {
    auto allocator = DxvkMemoryEvictionTestAccess::createTestAllocator();
    constexpr VkDeviceSize ChunkSize = 4ull << 20;
    constexpr VkDeviceSize BudgetSize = 16ull << 20;
    auto& type = DxvkMemoryEvictionTestAccess::setupDeviceLocalType(*allocator, ChunkSize, BudgetSize);

    std::atomic<uint32_t> destroyed = { 0u };
    Rc<TestPagedResource> res = new TestPagedResource(*allocator, &destroyed, true);
    res->setResidency(DxvkResourceResidency::Resident);

    DxvkResourceAllocation alloc(allocator.get(), &type);
    DxvkMemoryEvictionTestAccess::initChunkAllocation(
      &alloc, res->cookie(), VkDeviceMemory(uintptr_t(0x1000u)),
      0x10000u, 0x10000u, nullptr, DxvkAllocationFlag::CanMove);

    type.devicePool.chunks[0].allocations.add(&alloc);
    CHECK(DxvkMemoryEvictionTestAccess::resourceMapSize(*allocator) == 1u);

    small_vector<Rc<DxvkPagedResource>, 64u> deferredRelease;
    {
      std::unique_lock lock(DxvkMemoryEvictionTestAccess::allocatorMutex(*allocator));

      // Resident resource: requestEviction() transitions to Demoted and returns false.
      // The acquired Rc must be placed in deferredRelease rather than destroyed under
      // m_resourceMutex / m_mutex.
      DxvkMemoryEvictionTestAccess::evictResources(*allocator, type, deferredRelease);

      CHECK(deferredRelease.size() == 1u);
      CHECK(deferredRelease[0].ptr() == res.ptr());
      CHECK(deferredRelease.is_embedded());
      CHECK(destroyed.load(std::memory_order_relaxed) == 0u);

      // Simulate another thread dropping the last external reference while m_mutex is held.
      res = nullptr;
      CHECK(destroyed.load(std::memory_order_relaxed) == 0u);
    }

    // Releasing deferredRelease outside both mutexes runs ~TestPagedResource()
    // which acquires m_resourceMutex and m_mutex without deadlocking.
    deferredRelease.clear();
    CHECK(destroyed.load(std::memory_order_relaxed) == 1u);
    CHECK(DxvkMemoryEvictionTestAccess::resourceMapSize(*allocator) == 0u);

    type.devicePool.chunks[0].allocations.remove(&alloc);
  }


  void testMoveDefragChunkRejectedAddDefersDestruction() {
    auto allocator = DxvkMemoryEvictionTestAccess::createTestAllocator();
    constexpr VkDeviceSize ChunkSize = 4ull << 20;
    constexpr VkDeviceSize BudgetSize = 16ull << 20;
    auto& type = DxvkMemoryEvictionTestAccess::setupDeviceLocalType(*allocator, ChunkSize, BudgetSize);

    std::atomic<uint32_t> destroyed = { 0u };
    Rc<TestPagedResource> res = new TestPagedResource(*allocator, &destroyed, true);

    DxvkResourceAllocation alloc(allocator.get(), &type);
    DxvkMemoryEvictionTestAccess::initChunkAllocation(
      &alloc, res->cookie(), VkDeviceMemory(uintptr_t(0x1000u)),
      0x20000u, 0x10000u, nullptr, DxvkAllocationFlag::CanMove);

    type.devicePool.chunks[0].allocations.add(&alloc);

    // Pre-insert a stronger residency-changing entry with a different mode so
    // moveDefragChunk()'s addResource(..., changesResidency = false) returns false
    // without consuming the acquired Rc.
    CHECK(DxvkMemoryEvictionTestAccess::addRelocation(
      *allocator, Rc<DxvkPagedResource>(res.ptr()), &alloc,
      DxvkAllocationMode::NoDeviceMemory, true));

    type.devicePool.pageAllocator.killChunk(0u);
    type.devicePool.nextDefragChunk = 0u;

    small_vector<Rc<DxvkPagedResource>, 64u> deferredRelease;
    {
      std::unique_lock lock(DxvkMemoryEvictionTestAccess::allocatorMutex(*allocator));
      DxvkMemoryEvictionTestAccess::moveDefragChunk(*allocator, type, deferredRelease);

      CHECK(deferredRelease.size() == 1u);
      CHECK(deferredRelease[0].ptr() == res.ptr());
      CHECK(deferredRelease.is_embedded());

      // Simulate CS thread polling the relocation list and app dropping external ref
      // while m_mutex is still held.
      auto polled = allocator->pollRelocationList(8u, VkDeviceSize(-1));
      CHECK(polled.size() == 1u);
      polled.clear();
      res = nullptr;

      CHECK(destroyed.load(std::memory_order_relaxed) == 0u);
    }

    deferredRelease.clear();
    CHECK(destroyed.load(std::memory_order_relaxed) == 1u);
    CHECK(DxvkMemoryEvictionTestAccess::resourceMapSize(*allocator) == 0u);

    type.devicePool.chunks[0].allocations.remove(&alloc);
  }


  void testEvictResourcesAcceptedMovesToRelocationList() {
    auto allocator = DxvkMemoryEvictionTestAccess::createTestAllocator();
    constexpr VkDeviceSize ChunkSize = 4ull << 20;
    constexpr VkDeviceSize BudgetSize = 16ull << 20;
    auto& type = DxvkMemoryEvictionTestAccess::setupDeviceLocalType(*allocator, ChunkSize, BudgetSize);

    std::atomic<uint32_t> destroyed = { 0u };
    Rc<TestPagedResource> res = new TestPagedResource(*allocator, &destroyed, true);
    res->setResidency(DxvkResourceResidency::Demoted);

    DxvkResourceAllocation alloc(allocator.get(), &type);
    DxvkMemoryEvictionTestAccess::initChunkAllocation(
      &alloc, res->cookie(), VkDeviceMemory(uintptr_t(0x1000u)),
      0x30000u, 0x10000u, nullptr, DxvkAllocationFlag::CanMove);

    type.devicePool.chunks[0].allocations.add(&alloc);

    small_vector<Rc<DxvkPagedResource>, 64u> deferredRelease;
    {
      std::unique_lock lock(DxvkMemoryEvictionTestAccess::allocatorMutex(*allocator));
      // Demoted resource: requestEviction() returns true and addResource() consumes it.
      // evictResources() then runs moveDefragChunk() on the same chunk, whose defrag
      // addResource(..., false) is rejected by the stronger eviction entry and
      // safely deferred into deferredRelease.
      DxvkMemoryEvictionTestAccess::evictResources(*allocator, type, deferredRelease);
    }

    CHECK(deferredRelease.size() == 1u);
    CHECK(deferredRelease[0].ptr() == res.ptr());

    auto polled = allocator->pollRelocationList(8u, VkDeviceSize(-1));
    CHECK(polled.size() == 1u);
    CHECK(polled[0].resource.ptr() == res.ptr());
    CHECK(polled[0].changesResidency);

    polled.clear();
    res = nullptr;
    deferredRelease.clear();

    CHECK(destroyed.load(std::memory_order_relaxed) == 1u);
    type.devicePool.chunks[0].allocations.remove(&alloc);
  }


  void testDeferredReleaseRespectsInlineCapacityBound() {
    auto allocator = DxvkMemoryEvictionTestAccess::createTestAllocator();
    constexpr VkDeviceSize ChunkSize = 8ull << 20;
    constexpr VkDeviceSize BudgetSize = 16ull << 20;
    auto& type = DxvkMemoryEvictionTestAccess::setupDeviceLocalType(*allocator, ChunkSize, BudgetSize);

    constexpr uint32_t ResourceCount = 96u;
    std::atomic<uint32_t> destroyed = { 0u };

    std::vector<Rc<TestPagedResource>> resources;
    std::vector<std::unique_ptr<DxvkResourceAllocation>> allocs;
    resources.reserve(ResourceCount);
    allocs.reserve(ResourceCount);

    for (uint32_t i = 0u; i < ResourceCount; i++) {
      Rc<TestPagedResource> res = new TestPagedResource(*allocator, &destroyed, true);
      res->setResidency(DxvkResourceResidency::Resident);

      auto alloc = std::make_unique<DxvkResourceAllocation>(allocator.get(), &type);
      DxvkMemoryEvictionTestAccess::initChunkAllocation(
        alloc.get(), res->cookie(), VkDeviceMemory(uintptr_t(0x1000u)),
        VkDeviceSize(i + 1u) * 0x10000u, 0x10000u, nullptr, DxvkAllocationFlag::CanMove);

      type.devicePool.chunks[0].allocations.add(alloc.get());
      resources.push_back(std::move(res));
      allocs.push_back(std::move(alloc));
    }

    // 1. Pre-reserved deferredRelease scans all 96 (>64) resources in a single
    //    chunk completely without starvation and without growing under locks.
    {
      small_vector<Rc<DxvkPagedResource>, 64u> reservedDeferred;
      reservedDeferred.reserve(ResourceCount + 64u);
      const size_t capacityBefore = reservedDeferred.capacity();

      {
        std::unique_lock lock(DxvkMemoryEvictionTestAccess::allocatorMutex(*allocator));
        DxvkMemoryEvictionTestAccess::evictResources(*allocator, type, reservedDeferred);

        CHECK(reservedDeferred.size() == ResourceCount);
        CHECK(reservedDeferred.capacity() == capacityBefore);
        CHECK(destroyed.load(std::memory_order_relaxed) == 0u);
      }

      reservedDeferred.clear();
      CHECK(destroyed.load(std::memory_order_relaxed) == 0u);
    }

    // Reset residency to Resident to test bounded inline capacity fallback.
    for (auto& res : resources)
      res->setResidency(DxvkResourceResidency::Resident);
    type.devicePool.nextEvictChunk = ~0u;

    // 2. Unreserved deferredRelease stops at its 64-entry inline capacity
    //    without heap-allocating under locks.
    small_vector<Rc<DxvkPagedResource>, 64u> deferredRelease;
    {
      std::unique_lock lock(DxvkMemoryEvictionTestAccess::allocatorMutex(*allocator));
      DxvkMemoryEvictionTestAccess::evictResources(*allocator, type, deferredRelease);

      CHECK(deferredRelease.size() == 64u);
      CHECK(deferredRelease.is_embedded());
      CHECK(destroyed.load(std::memory_order_relaxed) == 0u);
    }

    deferredRelease.clear();
    CHECK(destroyed.load(std::memory_order_relaxed) == 0u);

    // 3. moveDefragChunk() hitting capacity mid-chunk or on entry preserves
    //    pool.nextDefragChunk so a killed chunk is never abandoned, and
    //    completes normally once pre-reserved.
    for (uint32_t i = 0u; i < ResourceCount; i++) {
      CHECK(DxvkMemoryEvictionTestAccess::addRelocation(
        *allocator, Rc<DxvkPagedResource>(resources[i].ptr()), allocs[i].get(),
        DxvkAllocationMode::NoDeviceMemory, true));
    }

    type.devicePool.pageAllocator.killChunk(0u);
    type.devicePool.nextDefragChunk = 0u;

    {
      std::unique_lock lock(DxvkMemoryEvictionTestAccess::allocatorMutex(*allocator));
      DxvkMemoryEvictionTestAccess::moveDefragChunk(*allocator, type, deferredRelease);

      CHECK(deferredRelease.size() == 64u);
      CHECK(deferredRelease.is_embedded());
      CHECK(type.devicePool.nextDefragChunk == 0u);

      // Calling moveDefragChunk() when deferredRelease is already full on entry
      // must also leave pool.nextDefragChunk untouched.
      DxvkMemoryEvictionTestAccess::moveDefragChunk(*allocator, type, deferredRelease);

      CHECK(deferredRelease.size() == 64u);
      CHECK(deferredRelease.is_embedded());
      CHECK(type.devicePool.nextDefragChunk == 0u);
    }

    deferredRelease.clear();
    deferredRelease.reserve(ResourceCount + 64u);

    {
      std::unique_lock lock(DxvkMemoryEvictionTestAccess::allocatorMutex(*allocator));
      DxvkMemoryEvictionTestAccess::moveDefragChunk(*allocator, type, deferredRelease);

      CHECK(deferredRelease.size() == ResourceCount);
      CHECK(type.devicePool.nextDefragChunk == ~0u);
    }

    deferredRelease.clear();
    DxvkMemoryEvictionTestAccess::clearRelocations(*allocator);
    resources.clear();

    CHECK(destroyed.load(std::memory_order_relaxed) == ResourceCount);
    CHECK(DxvkMemoryEvictionTestAccess::resourceMapSize(*allocator) == 0u);

    for (auto& a : allocs)
      type.devicePool.chunks[0].allocations.remove(a.get());
  }


  void testRequestMakeResidentSafeUnderLock() {
    auto allocator = DxvkMemoryEvictionTestAccess::createTestAllocator();
    std::atomic<uint32_t> destroyed = { 0u };

    {
      Rc<TestPagedResource> res = new TestPagedResource(*allocator, &destroyed, true);
      allocator->requestMakeResident(res.ptr(), DxvkAllocationMode::NoFallback);
      allocator->requestMakeResident(res.ptr(), DxvkAllocationMode::NoFallback);

      auto polled = allocator->pollRelocationList(8u, VkDeviceSize(-1));
      CHECK(polled.size() == 1u);
      CHECK(polled[0].resource.ptr() == res.ptr());
    }

    CHECK(destroyed.load(std::memory_order_relaxed) == 1u);
    CHECK(DxvkMemoryEvictionTestAccess::resourceMapSize(*allocator) == 0u);
  }


  void testConcurrentEvictionAndDestructionStress() {
    auto allocator = DxvkMemoryEvictionTestAccess::createTestAllocator();
    constexpr VkDeviceSize ChunkSize = 4ull << 20;
    constexpr VkDeviceSize BudgetSize = 16ull << 20;
    auto& type = DxvkMemoryEvictionTestAccess::setupDeviceLocalType(*allocator, ChunkSize, BudgetSize);

    constexpr uint32_t SlotCount = 16u;
    constexpr uint32_t TotalResources = 2000u;

    std::vector<std::unique_ptr<DxvkResourceAllocation>> allocs;
    allocs.reserve(SlotCount);
    for (uint32_t i = 0u; i < SlotCount; i++) {
      auto a = std::make_unique<DxvkResourceAllocation>(allocator.get(), &type);
      DxvkMemoryEvictionTestAccess::initChunkAllocation(
        a.get(), 0u, VkDeviceMemory(uintptr_t(0x2000u)),
        VkDeviceSize(i + 1u) * 0x10000u, 0x10000u, nullptr, DxvkAllocationFlag::CanMove);
      type.devicePool.chunks[0].allocations.add(a.get());
      allocs.push_back(std::move(a));
    }

    std::atomic<bool> done = { false };
    std::atomic<uint32_t> destroyed = { 0u };

    std::thread evictThread([&] () {
      while (!done.load(std::memory_order_acquire)) {
        small_vector<Rc<DxvkPagedResource>, 64u> deferredRelease;
        {
          std::unique_lock lock(DxvkMemoryEvictionTestAccess::allocatorMutex(*allocator));
          DxvkMemoryEvictionTestAccess::evictResources(*allocator, type, deferredRelease);
          type.devicePool.pageAllocator.killChunk(0u);
          type.devicePool.nextDefragChunk = 0u;
          DxvkMemoryEvictionTestAccess::moveDefragChunk(*allocator, type, deferredRelease);
          type.devicePool.pageAllocator.reviveChunk(0u);
        }
        // deferredRelease destroyed here with both mutexes unlocked.
      }
    });

    std::thread pollThread([&] () {
      while (!done.load(std::memory_order_acquire)) {
        auto entries = allocator->pollRelocationList(16u, VkDeviceSize(-1));
        entries.clear();
        std::this_thread::yield();
      }
    });

    for (uint32_t i = 0u; i < TotalResources; i++) {
      Rc<TestPagedResource> res = new TestPagedResource(*allocator, &destroyed, true);
      if ((i & 1u) == 0u)
        res->setResidency(DxvkResourceResidency::Resident);
      else
        res->setResidency(DxvkResourceResidency::Demoted);

      uint32_t slot = i % SlotCount;
      allocs[slot]->assignResource(res->cookie());

      if ((i & 7u) == 0u)
        std::this_thread::yield();

      // Drop external reference while evictThread may hold a tryAcquire() ref.
      res = nullptr;
    }

    done.store(true, std::memory_order_release);
    evictThread.join();
    pollThread.join();

    DxvkMemoryEvictionTestAccess::clearRelocations(*allocator);

    CHECK(destroyed.load(std::memory_order_relaxed) == TotalResources);
    CHECK(DxvkMemoryEvictionTestAccess::resourceMapSize(*allocator) == 0u);

    for (auto& a : allocs)
      type.devicePool.chunks[0].allocations.remove(a.get());
  }


  void testBufferAndTextureDiscardNullSafety() {
    auto allocator = DxvkMemoryEvictionTestAccess::createTestAllocator();

    alignas(16) uint8_t existingBacking[64] = { };
    alignas(16) uint8_t freshBacking[64] = { };

    DxvkResourceAllocation mappedAlloc(allocator.get(), nullptr);
    DxvkMemoryEvictionTestAccess::initChunkAllocation(
      &mappedAlloc, 1u, VK_NULL_HANDLE, 0u, sizeof(freshBacking), freshBacking, DxvkAllocationFlags());

    DxvkResourceAllocation unmappedAlloc(allocator.get(), nullptr);
    DxvkMemoryEvictionTestAccess::initChunkAllocation(
      &unmappedAlloc, 2u, VK_NULL_HANDLE, 0u, sizeof(freshBacking), nullptr, DxvkAllocationFlags());

    // D3D11Buffer::SelectDiscardMapPtr preserves existing map pointer on null
    // or unmapped allocations and never dereferences nullptr.
    CHECK(D3D11Buffer::SelectDiscardMapPtr(existingBacking, nullptr) == existingBacking);
    CHECK(D3D11Buffer::SelectDiscardMapPtr(existingBacking, &unmappedAlloc) == existingBacking);
    CHECK(D3D11Buffer::SelectDiscardMapPtr(nullptr, nullptr) == nullptr);
    CHECK(D3D11Buffer::SelectDiscardMapPtr(nullptr, &unmappedAlloc) == nullptr);
    CHECK(D3D11Buffer::SelectDiscardMapPtr(existingBacking, &mappedAlloc) == freshBacking);
    CHECK(D3D11Buffer::SelectDiscardMapPtr(nullptr, &mappedAlloc) == freshBacking);

    // D3D11CommonTexture::SelectDiscardMapPtr and HasValidMappedSlice guard both
    // DiscardStorage() and DiscardSlice() against null and unmapped allocations.
    CHECK(D3D11CommonTexture::SelectDiscardMapPtr(existingBacking, nullptr) == existingBacking);
    CHECK(D3D11CommonTexture::SelectDiscardMapPtr(existingBacking, &unmappedAlloc) == existingBacking);
    CHECK(D3D11CommonTexture::SelectDiscardMapPtr(nullptr, nullptr) == nullptr);
    CHECK(D3D11CommonTexture::SelectDiscardMapPtr(existingBacking, &mappedAlloc) == freshBacking);

    CHECK(!D3D11CommonTexture::HasValidMappedSlice(nullptr));
    CHECK(!D3D11CommonTexture::HasValidMappedSlice(&unmappedAlloc));
    CHECK(D3D11CommonTexture::HasValidMappedSlice(&mappedAlloc));
  }

}

int main() {
  testEvictResourcesDefersDestructionOutsideLocks();
  testMoveDefragChunkRejectedAddDefersDestruction();
  testEvictResourcesAcceptedMovesToRelocationList();
  testDeferredReleaseRespectsInlineCapacityBound();
  testRequestMakeResidentSafeUnderLock();
  testConcurrentEvictionAndDestructionStress();
  testBufferAndTextureDiscardNullSafety();

  if (g_failures == 0) {
    std::printf("PASS dxvk_oom_eviction_test (all checks passed)\n");
    return 0;
  }

  std::fprintf(stderr, "FAIL dxvk_oom_eviction_test (%d failure(s))\n", g_failures);
  return 1;
}
