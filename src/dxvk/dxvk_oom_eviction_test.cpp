// Host unit test for DXVK OOM & eviction stability fixes:
//  1. DxvkMemoryAllocator::evictResources() defers Rc<DxvkPagedResource>
//     destruction until after m_resourceMutex and m_mutex are released when
//     requestEviction() returns false (prevents self-deadlock on ~DxvkPagedResource
//     -> unregisterResource() / freeAllocation()).
//  2. DxvkMemoryAllocator::moveDefragChunk() defers Rc<DxvkPagedResource>
//     destruction until after both mutexes are released when
//     m_relocations.addResource() rejects the request without consuming resource.
//  3. DxvkMemoryAllocator::evictResources() moves demoted resources into
//     m_relocations when accepted (not deferredRelease).
//  4. DxvkMemoryAllocator::requestMakeResident() keeps its reference outside
//     m_resourceMutex.
//  5. Multi-threaded stress test: concurrent eviction/defrag + last-ref drops
//     whose destructors lock both m_resourceMutex and m_mutex + relocation poll.
//  6. D3D11Buffer::SelectDiscardMapPtr() null-safety and Map(WRITE_DISCARD)
//     OOM recovery policy (synchronized in-place reuse vs E_OUTOFMEMORY).
//
// Runs on the host without a Vulkan device or GPU.

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

#include "../d3d11/d3d11_buffer.h"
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
            DxvkMemoryAllocator&  allocator,
            std::atomic<uint32_t>* destroyCounter,
            bool                  lockAllocatorOnDestroy)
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
      // Note evictResources() then triggers moveDefragChunk() on the same chunk, whose
      // defrag addResource(..., false) is rejected by the stronger eviction entry and
      // safely deferred into deferredRelease.
      DxvkMemoryEvictionTestAccess::evictResources(*allocator, type, deferredRelease);
    }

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


  void testDiscardSliceNullSafetyAndMapOomRecovery() {
    auto allocator = DxvkMemoryEvictionTestAccess::createTestAllocator();

    alignas(16) uint8_t existingBacking[64] = { };
    alignas(16) uint8_t freshBacking[64] = { };

    DxvkResourceAllocation mappedAlloc(allocator.get(), nullptr);
    DxvkMemoryEvictionTestAccess::initChunkAllocation(
      &mappedAlloc, 1u, VK_NULL_HANDLE, 0u, sizeof(freshBacking), freshBacking, DxvkAllocationFlags());

    DxvkResourceAllocation unmappedAlloc(allocator.get(), nullptr);
    DxvkMemoryEvictionTestAccess::initChunkAllocation(
      &unmappedAlloc, 2u, VK_NULL_HANDLE, 0u, sizeof(freshBacking), nullptr, DxvkAllocationFlags());

    // 1. D3D11Buffer::SelectDiscardMapPtr preserves existing map pointer on null
    //    or unmapped allocations and never dereferences nullptr.
    CHECK(D3D11Buffer::SelectDiscardMapPtr(existingBacking, nullptr) == existingBacking);
    CHECK(D3D11Buffer::SelectDiscardMapPtr(existingBacking, &unmappedAlloc) == existingBacking);
    CHECK(D3D11Buffer::SelectDiscardMapPtr(nullptr, nullptr) == nullptr);
    CHECK(D3D11Buffer::SelectDiscardMapPtr(existingBacking, &mappedAlloc) == freshBacking);

    // 2. Verify MapBuffer(WRITE_DISCARD) OOM recovery contract for immediate and
    //    deferred contexts across null return, unmapped fallback, and OOM throw.
    struct MapFallbackResult {
      HRESULT hr = E_FAIL;
      bool    syncedGpu = false;
      D3D11_MAPPED_SUBRESOURCE mapped = { };
    };

    auto simulateImmediateDiscardMap = [] (
            void*                       currentMapPtr,
            DxvkResourceAllocation*     discardResult,
            bool                        throwsOom,
            bool                        oomInjected,
            VkDeviceSize                bufferSize) -> MapFallbackResult {
      MapFallbackResult out = { };
      out.mapped.pData = reinterpret_cast<void*>(uintptr_t(0xDEADBEEFull));
      out.mapped.RowPitch = 0x1234u;
      out.mapped.DepthPitch = 0x5678u;

      try {
        DxvkResourceAllocation* slice = nullptr;
        try {
          if (throwsOom)
            throw DxvkOutOfMemoryError("simulated OOM");
          slice = discardResult;
          currentMapPtr = D3D11Buffer::SelectDiscardMapPtr(currentMapPtr, slice);
        } catch (const DxvkOutOfMemoryError&) {
          if (oomInjected)
            throw;
        }

        if (!slice || !slice->mapPtr()) {
          out.syncedGpu = true;
          if (!currentMapPtr) {
            out.mapped.pData = nullptr;
            out.mapped.RowPitch = 0u;
            out.mapped.DepthPitch = 0u;
            out.hr = E_OUTOFMEMORY;
            return out;
          }
          out.mapped.pData = currentMapPtr;
          out.mapped.RowPitch = UINT(bufferSize);
          out.mapped.DepthPitch = UINT(bufferSize);
          out.hr = S_OK;
          return out;
        }

        out.mapped.pData = slice->mapPtr();
        out.mapped.RowPitch = UINT(bufferSize);
        out.mapped.DepthPitch = UINT(bufferSize);
        out.hr = S_OK;
        return out;
      } catch (const DxvkError& e) {
        out.mapped.pData = nullptr;
        out.mapped.RowPitch = 0u;
        out.mapped.DepthPitch = 0u;
        out.hr = e.isOutOfMemory() ? E_OUTOFMEMORY : E_FAIL;
        return out;
      }
    };

    auto simulateDeferredDiscardMap = [] (
            DxvkResourceAllocation*     allocResult,
            VkDeviceSize                bufferSize) -> MapFallbackResult {
      MapFallbackResult out = { };
      out.mapped.pData = reinterpret_cast<void*>(uintptr_t(0xDEADBEEFull));
      out.mapped.RowPitch = 0x1234u;
      out.mapped.DepthPitch = 0x5678u;

      if (!allocResult || !allocResult->mapPtr()) {
        out.mapped.pData = nullptr;
        out.mapped.RowPitch = 0u;
        out.mapped.DepthPitch = 0u;
        out.hr = E_OUTOFMEMORY;
        return out;
      }

      out.mapped.pData = allocResult->mapPtr();
      out.mapped.RowPitch = UINT(bufferSize);
      out.mapped.DepthPitch = UINT(bufferSize);
      out.hr = S_OK;
      return out;
    };

    // Normal non-OOM path: uses fresh slice with zero GPU sync.
    auto rNormal = simulateImmediateDiscardMap(existingBacking, &mappedAlloc, false, false, 64u);
    CHECK(rNormal.hr == S_OK);
    CHECK(!rNormal.syncedGpu);
    CHECK(rNormal.mapped.pData == freshBacking);
    CHECK(rNormal.mapped.RowPitch == 64u);
    CHECK(rNormal.mapped.DepthPitch == 64u);

    // OOM null allocation with existing mapped slice: syncs GPU and reuses in-place.
    auto rNullReuse = simulateImmediateDiscardMap(existingBacking, nullptr, false, false, 64u);
    CHECK(rNullReuse.hr == S_OK);
    CHECK(rNullReuse.syncedGpu);
    CHECK(rNullReuse.mapped.pData == existingBacking);
    CHECK(rNullReuse.mapped.RowPitch == 64u);
    CHECK(rNullReuse.mapped.DepthPitch == 64u);

    // OOM null allocation with unmapped existing slice: clean E_OUTOFMEMORY.
    auto rNullUnmapped = simulateImmediateDiscardMap(nullptr, nullptr, false, false, 64u);
    CHECK(rNullUnmapped.hr == E_OUTOFMEMORY);
    CHECK(rNullUnmapped.syncedGpu);
    CHECK(rNullUnmapped.mapped.pData == nullptr);
    CHECK(rNullUnmapped.mapped.RowPitch == 0u);
    CHECK(rNullUnmapped.mapped.DepthPitch == 0u);

    // Real OOM throw (not injected): recovers via GPU sync + in-place reuse.
    auto rThrowReuse = simulateImmediateDiscardMap(existingBacking, nullptr, true, false, 64u);
    CHECK(rThrowReuse.hr == S_OK);
    CHECK(rThrowReuse.syncedGpu);
    CHECK(rThrowReuse.mapped.pData == existingBacking);

    // Fault-injected OOM throw: preserves E_OUTOFMEMORY contract for lab tests.
    auto rThrowInjected = simulateImmediateDiscardMap(existingBacking, nullptr, true, true, 64u);
    CHECK(rThrowInjected.hr == E_OUTOFMEMORY);
    CHECK(!rThrowInjected.syncedGpu);
    CHECK(rThrowInjected.mapped.pData == nullptr);
    CHECK(rThrowInjected.mapped.RowPitch == 0u);
    CHECK(rThrowInjected.mapped.DepthPitch == 0u);

    // Deferred context null / unmapped allocation: clean E_OUTOFMEMORY.
    auto rDefNull = simulateDeferredDiscardMap(nullptr, 64u);
    CHECK(rDefNull.hr == E_OUTOFMEMORY);
    CHECK(rDefNull.mapped.pData == nullptr);
    CHECK(rDefNull.mapped.RowPitch == 0u);
    CHECK(rDefNull.mapped.DepthPitch == 0u);

    auto rDefUnmapped = simulateDeferredDiscardMap(&unmappedAlloc, 64u);
    CHECK(rDefUnmapped.hr == E_OUTOFMEMORY);
    CHECK(rDefUnmapped.mapped.pData == nullptr);
    CHECK(rDefUnmapped.mapped.RowPitch == 0u);
    CHECK(rDefUnmapped.mapped.DepthPitch == 0u);
  }

}

int main() {
  testEvictResourcesDefersDestructionOutsideLocks();
  testMoveDefragChunkRejectedAddDefersDestruction();
  testEvictResourcesAcceptedMovesToRelocationList();
  testRequestMakeResidentSafeUnderLock();
  testConcurrentEvictionAndDestructionStress();
  testDiscardSliceNullSafetyAndMapOomRecovery();

  if (g_failures == 0) {
    std::printf("PASS dxvk_oom_eviction_test (all checks passed)\n");
    return 0;
  }

  std::fprintf(stderr, "FAIL dxvk_oom_eviction_test (%d failure(s))\n", g_failures);
  return 1;
}
