// Copyright (c) 2026 D-Ogi
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Host unit test for dxvk::ddi::MemoryReporter (B2):
//  1. Offset-only fast path (same VkDeviceMemory, reporting OFF): zero extra
//     ResolveMemory calls, zero events, exact latest offset visible to Read()/Report().
//  2. Multi-slab 4-entry MRU memory cache: rotating across 4 slabs calls
//     ResolveMemory once per slab (100% cache hit on rotations).
//  3. Negative control: vkFreeMemory epoch increment invalidates cached entries
//     so a recycled VkDeviceMemory handle NEVER returns a stale KMT allocation.
//  4. SetReporting(false -> true) + Report() exact rundown parity and live
//     MAP-before-UNMAP rename events on the offset-only fast path.
//  5. Kept storage (BD-379 retainedStorages) path parity when keptCount transitions
//     between 0 and > 0.
//
// Runs on the host without a Vulkan device or GPU.

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <unordered_map>
#include <vector>

#include "ddi_memory_report.h"

namespace dxvk {
  Logger Logger::s_instance("ddi_memory_report_test.log");

  D3D11CommonTexture* GetCommonTexture(ID3D11Resource*) {
    return nullptr;
  }
}

namespace dxvk::ddi {

  struct MemoryReporterTestAccess {
    using Mapping = MemoryReporter::Mapping;
    using Record  = MemoryReporter::Record;
    using Slot    = MemoryReporter::Slot;

    static void initAlloc(
            DxvkResourceAllocation* alloc,
            VkDeviceMemory          memory,
            VkDeviceSize            offset,
            VkDeviceSize            size) {
      alloc->m_memory  = memory;
      alloc->m_address = offset;
      alloc->m_size    = size;
    }

    static std::unique_ptr<Record> makeRecord(
            MemoryReporter* reporter,
            UINT64          cookie,
            bool            renames,
            uint32_t        keptCap = 0u) {
      auto rec = std::make_unique<Record>();
      rec->reporter = reporter;
      rec->cookie   = cookie;
      rec->renames  = renames;
      rec->count    = 1u;
      rec->slots    = std::make_unique<Slot[]>(1u);
      rec->slots[0].record = rec.get();
      rec->slots[0].keptCapacity = keptCap;
      if (keptCap) {
        rec->slots[0].kept = std::make_unique<MemoryReporter::Instance[]>(keptCap);
        rec->slots[0].m_keptShared = std::make_unique<MemoryReporter::SharedMapping[]>(keptCap);
      }
      return rec;
    }

    static void insertRecord(
            MemoryReporter&         reporter,
            ID3D11Resource*         key,
            std::unique_ptr<Record> rec) {
      std::lock_guard lock(reporter.m_registryMutex);
      reporter.m_records.emplace(key, std::move(rec));
    }

    static void attachSlot(
            Slot&                   slot,
            DxvkPagedResource*      obj,
            DxvkResourceAllocation* storage,
            bool                    renamed) {
      slot.Attach(obj, storage, renamed);
    }

    static void detachSlot(Slot& slot) {
      slot.Detach();
    }

    static void clearRecords(MemoryReporter& reporter) {
      std::lock_guard lock(reporter.m_registryMutex);
      for (auto& e : reporter.m_records)
        e.second->slots[0].Detach();
      reporter.m_records.clear();
    }

    static uint32_t readSlot(const Slot& slot, Mapping* out) {
      return slot.Read(out);
    }

    static void seedKept(
            Slot&                   slot,
            DxvkResourceAllocation* storage,
            VkDeviceMemory          mem,
            const Mapping&          mapping) {
      slot.kept[slot.keptCount++] = { storage, mem, mapping };
      slot.Publish();
    }

    static void setKeeper(Slot& slot, DxvkBuffer* keeper) {
      slot.keeper = keeper;
    }
  };

}

using namespace dxvk;
using namespace dxvk::ddi;

namespace {

  int g_failures = 0;

  void check(bool cond, const char* expr, int line) {
    if (!cond) {
      std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
      g_failures += 1;
    }
  }

  #define CHECK(expr) check(bool(expr), #expr, __LINE__)

  class DummyPagedResource final : public DxvkPagedResource {
  public:
    explicit DummyPagedResource(DxvkMemoryAllocator& alloc)
    : DxvkPagedResource(alloc) { }

    Rc<DxvkResourceAllocation> relocateStorage(DxvkAllocationModes) override {
      return nullptr;
    }

    DxvkSparsePageTable* getSparsePageTable() override {
      return nullptr;
    }

    void setDebugName(const char*) override { }

    const char* getDebugName() const override {
      return "DummyPagedResource";
    }
  };

  struct MockShell {
    struct Entry {
      UINT64 allocation = 0u;
      UINT64 bytes      = 0u;
    };

    std::unordered_map<VkDeviceMemory, Entry> table;
    uint32_t resolveCalls = 0u;
    std::vector<BC250_DXVK_MEMORY_EVENT> events;
  };

  UINT64 APIENTRY mockResolve(void* shell, VkDeviceMemory memory, UINT64* bytes) {
    auto* s = static_cast<MockShell*>(shell);
    s->resolveCalls += 1u;
    auto it = s->table.find(memory);
    if (it == s->table.end()) {
      if (bytes) *bytes = 0u;
      return 0u;
    }
    if (bytes) *bytes = it->second.bytes;
    return it->second.allocation;
  }

  void APIENTRY mockEvents(void* shell, const BC250_DXVK_MEMORY_EVENT* events, UINT32 count) {
    auto* s = static_cast<MockShell*>(shell);
    for (UINT32 i = 0u; i < count; i++)
      s->events.push_back(events[i]);
  }

  VkDeviceMemory fakeMem(uintptr_t v) {
    return reinterpret_cast<VkDeviceMemory>(v);
  }

  void testOffsetFastPathAndMultiSlabCache() {
    MockShell shell;
    const VkDeviceMemory m0 = fakeMem(0x1000u);
    const VkDeviceMemory m1 = fakeMem(0x2000u);
    const VkDeviceMemory m2 = fakeMem(0x3000u);
    const VkDeviceMemory m3 = fakeMem(0x4000u);

    shell.table[m0] = { 0xA000u, 4ull << 20 };
    shell.table[m1] = { 0xA100u, 4ull << 20 };
    shell.table[m2] = { 0xA200u, 4ull << 20 };
    shell.table[m3] = { 0xA300u, 4ull << 20 };

    BC250_DXVK_SHELL_SERVICES services = { };
    services.Shell         = &shell;
    services.ResolveMemory = &mockResolve;
    services.MemoryEvents  = &mockEvents;

    std::atomic<uint64_t> freeState{ 1ull << 32u };
    MemoryReporter reporter(services);
    reporter.SetMemoryFreeState(&freeState);
    CHECK(reporter.Available());

    auto* dummyAlloc = reinterpret_cast<DxvkMemoryAllocator*>(uintptr_t(0x1000u));
    Rc<DummyPagedResource> obj = new DummyPagedResource(*dummyAlloc);

    DxvkResourceAllocation s0(nullptr, nullptr);
    MemoryReporterTestAccess::initAlloc(&s0, m0, 0u, 256u);

    auto rec = MemoryReporterTestAccess::makeRecord(&reporter, 0xCAFEu, true);
    auto* slot = &rec->slots[0];
    MemoryReporterTestAccess::attachSlot(*slot, obj.ptr(), &s0, false);
    auto* fakeKey = reinterpret_cast<ID3D11Resource*>(uintptr_t(0x5000u));
    MemoryReporterTestAccess::insertRecord(reporter, fakeKey, std::move(rec));

    CHECK(shell.resolveCalls == 1u);
    CHECK(shell.events.empty());

    // 1. Offset-only fast path (100 discards on same slab m0, reporting OFF).
    std::vector<std::unique_ptr<DxvkResourceAllocation>> slices;
    slices.reserve(100u);
    for (uint32_t i = 1u; i <= 100u; i++) {
      auto s = std::make_unique<DxvkResourceAllocation>(nullptr, nullptr);
      MemoryReporterTestAccess::initAlloc(s.get(), m0, uint64_t(i) * 256u, 256u);
      slot->storageChanged(*obj, s.get());
      slices.push_back(std::move(s));
    }

    CHECK(shell.resolveCalls == 1u);
    CHECK(shell.events.empty());

    MemoryReporterTestAccess::Mapping out[4] = { };
    CHECK(MemoryReporterTestAccess::readSlot(*slot, out) == 1u);
    CHECK(out[0].allocation == 0xA000u);
    CHECK(out[0].offset == 100u * 256u);
    CHECK(out[0].size == 256u);
    CHECK(out[0].bytes == (4ull << 20));
    CHECK(out[0].flags == BC250_DXVK_MEMORY_RENAMED);

    // 2. Rotate across 4 slabs (m0..m3) 5 full rounds -> only 3 additional ResolveMemory calls!
    DxvkResourceAllocation slabS[4] = {
      DxvkResourceAllocation(nullptr, nullptr),
      DxvkResourceAllocation(nullptr, nullptr),
      DxvkResourceAllocation(nullptr, nullptr),
      DxvkResourceAllocation(nullptr, nullptr),
    };
    MemoryReporterTestAccess::initAlloc(&slabS[0], m0, 512u,  256u);
    MemoryReporterTestAccess::initAlloc(&slabS[1], m1, 1024u, 256u);
    MemoryReporterTestAccess::initAlloc(&slabS[2], m2, 2048u, 256u);
    MemoryReporterTestAccess::initAlloc(&slabS[3], m3, 4096u, 256u);

    for (uint32_t round = 0u; round < 5u; round++) {
      for (uint32_t idx = 0u; idx < 4u; idx++) {
        slot->storageChanged(*obj, &slabS[idx]);
        CHECK(MemoryReporterTestAccess::readSlot(*slot, out) == 1u);
        CHECK(out[0].allocation == (0xA000u + idx * 0x100u));
        CHECK(out[0].offset == (512u << idx));
      }
    }
    CHECK(shell.resolveCalls == 4u);

    // 3. Negative control (ABA mid-vkFreeMemory window): beginMemoryFree() sets
    //    inFlight = 1 while another thread recycles m0 -> 0xBEEF before endMemoryFree().
    //    Current storage is slabS[3] (m3). Slot MUST bypass and clear memoryCache,
    //    resolve directly without caching, and record 0xBEEF (never stale 0xA000).
    freeState.fetch_add(1ull, std::memory_order_acq_rel); // beginMemoryFree: inFlight = 1
    shell.table[m0] = { 0xBEEFu, 8ull << 20 };

    DxvkResourceAllocation recycledM0(nullptr, nullptr);
    MemoryReporterTestAccess::initAlloc(&recycledM0, m0, 768u, 256u);
    slot->storageChanged(*obj, &recycledM0);

    CHECK(shell.resolveCalls == 5u);
    CHECK(MemoryReporterTestAccess::readSlot(*slot, out) == 1u);
    CHECK(out[0].allocation == 0xBEEFu);
    CHECK(out[0].bytes == (8ull << 20));
    CHECK(out[0].offset == 768u);

    // While inFlight > 0, switching to m1 and back to m0 must NOT cache either entry.
    slot->storageChanged(*obj, &slabS[1]);
    CHECK(shell.resolveCalls == 6u);
    slot->storageChanged(*obj, &recycledM0);
    CHECK(shell.resolveCalls == 7u);

    // Complete vkFreeMemory (endMemoryFree): inFlight -> 0, completedEpoch -> 2.
    // Caching resumes cleanly under epoch 2 (m1 misses once, then m1 <-> m0 hit cache).
    freeState.fetch_add((1ull << 32u) - 1ull, std::memory_order_acq_rel);
    slot->storageChanged(*obj, &slabS[1]);
    CHECK(shell.resolveCalls == 8u);
    slot->storageChanged(*obj, &recycledM0);
    CHECK(shell.resolveCalls == 9u);
    slot->storageChanged(*obj, &slabS[1]);
    CHECK(shell.resolveCalls == 9u);
    slot->storageChanged(*obj, &recycledM0);
    CHECK(shell.resolveCalls == 9u);
    CHECK(MemoryReporterTestAccess::readSlot(*slot, out) == 1u);
    CHECK(out[0].allocation == 0xBEEFu);
    CHECK(out[0].bytes == (8ull << 20));
    CHECK(out[0].offset == 768u);

    // 4. Toggle SetReporting(true) + Report(): must emit RUNDOWN with latest state (recycledM0).
    reporter.SetReporting(true);
    reporter.Report();
    CHECK(shell.events.size() == 1u);
    CHECK(shell.events[0].Kind == BC250_DXVK_MEMORY_EVENT_RUNDOWN);
    CHECK(shell.events[0].Resource == 0xCAFEu);
    CHECK(shell.events[0].Allocation == 0xBEEFu);
    CHECK(shell.events[0].Offset == 768u);
    CHECK(shell.events[0].Size == 256u);
    CHECK(shell.events[0].AllocationSize == (8ull << 20));
    CHECK(shell.events[0].Flags == BC250_DXVK_MEMORY_RENAMED);

    // 5. Offset-only fast path with reporting ON: must emit MAP(new) BEFORE UNMAP(old)!
    shell.events.clear();
    DxvkResourceAllocation nextSameSlab(nullptr, nullptr);
    MemoryReporterTestAccess::initAlloc(&nextSameSlab, m0, 1280u, 256u);
    slot->storageChanged(*obj, &nextSameSlab);

    CHECK(shell.resolveCalls == 9u); // still cached!
    CHECK(shell.events.size() == 2u);
    CHECK(shell.events[0].Kind == BC250_DXVK_MEMORY_EVENT_MAP);
    CHECK(shell.events[0].Allocation == 0xBEEFu);
    CHECK(shell.events[0].Offset == 1280u);
    CHECK(shell.events[0].Flags == BC250_DXVK_MEMORY_RENAMED);
    CHECK(shell.events[1].Kind == BC250_DXVK_MEMORY_EVENT_UNMAP);
    CHECK(shell.events[1].Allocation == 0xBEEFu);
    CHECK(shell.events[1].Offset == 768u);
    CHECK(shell.events[1].Flags == BC250_DXVK_MEMORY_RENAMED);

    // 6. Null-storage transition (storageChangedSlow null branch) + recovery to valid storage.
    shell.events.clear();
    slot->storageChanged(*obj, nullptr);
    CHECK(MemoryReporterTestAccess::readSlot(*slot, out) == 1u);
    CHECK(out[0].allocation == 0u);
    CHECK(shell.events.size() == 1u);
    CHECK(shell.events[0].Kind == BC250_DXVK_MEMORY_EVENT_UNMAP);
    CHECK(shell.events[0].Allocation == 0xBEEFu);
    CHECK(shell.events[0].Offset == 1280u);

    shell.events.clear();
    slot->storageChanged(*obj, &recycledM0);
    CHECK(MemoryReporterTestAccess::readSlot(*slot, out) == 1u);
    CHECK(out[0].allocation == 0xBEEFu);
    CHECK(out[0].offset == 768u);
    CHECK(shell.events.size() == 1u);
    CHECK(shell.events[0].Kind == BC250_DXVK_MEMORY_EVENT_MAP);
    CHECK(shell.events[0].Allocation == 0xBEEFu);
    CHECK(shell.events[0].Offset == 768u);

    MemoryReporterTestAccess::clearRecords(reporter);
  }

  void testKeptStorageReuseParity() {
    MockShell shell;
    const VkDeviceMemory m0 = fakeMem(0x9000u);
    const VkDeviceMemory m1 = fakeMem(0x9100u);
    shell.table[m0] = { 0xD000u, 512ull << 10 };
    shell.table[m1] = { 0xD100u, 512ull << 10 };

    BC250_DXVK_SHELL_SERVICES services = { };
    services.Shell         = &shell;
    services.ResolveMemory = &mockResolve;
    services.MemoryEvents  = &mockEvents;

    std::atomic<uint64_t> freeState{ 1ull << 32u };
    MemoryReporter reporter(services);
    reporter.SetMemoryFreeState(&freeState);
    reporter.SetReporting(true);

    auto* dummyAlloc = reinterpret_cast<DxvkMemoryAllocator*>(uintptr_t(0x1000u));
    Rc<DummyPagedResource> obj = new DummyPagedResource(*dummyAlloc);

    DxvkResourceAllocation s0(nullptr, nullptr);
    DxvkResourceAllocation s1(nullptr, nullptr);
    MemoryReporterTestAccess::initAlloc(&s0, m0, 0u, 512ull << 10);
    MemoryReporterTestAccess::initAlloc(&s1, m1, 0u, 512ull << 10);

    auto rec = MemoryReporterTestAccess::makeRecord(&reporter, 0x7777u, true, 2u);
    auto* slot = &rec->slots[0];
    MemoryReporterTestAccess::attachSlot(*slot, obj.ptr(), &s0, false);

    // Seed s1 as a kept mapped storage and enable non-null keeper marker (we only switch
    // back to s1, so retainsStorage(s0) will not be called if old.mapping.allocation == 0;
    // test keptCount > 0 reuse lookup without dereferencing keeper by detaching current first
    // or checking Read() of both instances).
    MemoryReporterTestAccess::Mapping keptMap = { 0xD100u, 0u, 512ull << 10, 512ull << 10, BC250_DXVK_MEMORY_RENAMED };
    MemoryReporterTestAccess::seedKept(*slot, &s1, m1, keptMap);

    MemoryReporterTestAccess::Mapping out[4] = { };
    CHECK(MemoryReporterTestAccess::readSlot(*slot, out) == 2u);
    CHECK(out[0].allocation == 0xD000u);
    CHECK(out[1].allocation == 0xD100u);

    MemoryReporterTestAccess::detachSlot(*slot);
  }

  void testSharedSlabSubOffsetAndToggle() {
    MockShell shell;
    const VkDeviceMemory mSlab = fakeMem(0xA000u);
    const VkDeviceMemory mSolo = fakeMem(0xB000u);
    shell.table[mSlab] = { 0xE000u, 16ull << 20 };
    shell.table[mSolo] = { 0xE100u, 4ull << 20 };

    BC250_DXVK_SHELL_SERVICES services = { };
    services.Shell         = &shell;
    services.ResolveMemory = &mockResolve;
    services.MemoryEvents  = &mockEvents;

    std::atomic<uint64_t> freeState{ 1ull << 32u };
    MemoryReporter reporter(services);
    reporter.SetMemoryFreeState(&freeState);
    CHECK(reporter.EnabledFlag() != nullptr);
    CHECK(!reporter.EnabledFlag()->load(std::memory_order_relaxed));

    auto* dummyAlloc = reinterpret_cast<DxvkMemoryAllocator*>(uintptr_t(0x1000u));
    Rc<DummyPagedResource> obj = new DummyPagedResource(*dummyAlloc);

    // Initial standalone allocation at attach (256 B on mSolo).
    DxvkResourceAllocation initialAlloc(nullptr, nullptr);
    MemoryReporterTestAccess::initAlloc(&initialAlloc, mSolo, 1024u, 256u);

    auto rec = MemoryReporterTestAccess::makeRecord(&reporter, 0x4242u, true);
    auto* slot = &rec->slots[0];
    MemoryReporterTestAccess::attachSlot(*slot, obj.ptr(), &initialAlloc, false);
    auto* fakeKey = reinterpret_cast<ID3D11Resource*>(uintptr_t(0x6000u));
    MemoryReporterTestAccess::insertRecord(reporter, fakeKey, std::move(rec));
    CHECK(shell.resolveCalls == 1u);

    // Move onto a 512 KiB shared bump-ring slab and advance subOffset 64 times with reporting OFF.
    DxvkResourceAllocation sharedSlab(nullptr, nullptr);
    MemoryReporterTestAccess::initAlloc(&sharedSlab, mSlab, 65536u, 512ull << 10);

    for (uint32_t i = 0u; i < 64u; i++)
      slot->storageChanged(*obj, &sharedSlab, uint64_t(i) * 256u, 256u);

    // Only 1 additional ResolveMemory for mSlab; zero events while reporting is off.
    CHECK(shell.resolveCalls == 2u);
    CHECK(shell.events.empty());

    // Toggle reporting ON mid-frame and run Report(): RUNDOWN must match exact slab+subOffset+subSize.
    reporter.SetReporting(true);
    CHECK(reporter.EnabledFlag()->load(std::memory_order_relaxed));
    reporter.Report();

    CHECK(shell.events.size() == 1u);
    CHECK(shell.events[0].Kind == BC250_DXVK_MEMORY_EVENT_RUNDOWN);
    CHECK(shell.events[0].Resource == 0x4242u);
    CHECK(shell.events[0].Allocation == 0xE000u);
    CHECK(shell.events[0].Offset == 65536u + 63u * 256u);
    CHECK(shell.events[0].Size == 256u);
    CHECK(shell.events[0].AllocationSize == (16ull << 20));
    CHECK(shell.events[0].Flags == BC250_DXVK_MEMORY_RENAMED);

    // Next Map(DISCARD) bypasses bump ring and switches to standalone allocation:
    // MAP(standalone) must precede UNMAP(sharedSlab + latestSubOffset, 256).
    shell.events.clear();
    DxvkResourceAllocation postToggleAlloc(nullptr, nullptr);
    MemoryReporterTestAccess::initAlloc(&postToggleAlloc, mSolo, 2048u, 256u);
    slot->storageChanged(*obj, &postToggleAlloc, 0u, 0u);

    CHECK(shell.events.size() == 2u);
    CHECK(shell.events[0].Kind == BC250_DXVK_MEMORY_EVENT_MAP);
    CHECK(shell.events[0].Allocation == 0xE100u);
    CHECK(shell.events[0].Offset == 2048u);
    CHECK(shell.events[0].Size == 256u);
    CHECK(shell.events[1].Kind == BC250_DXVK_MEMORY_EVENT_UNMAP);
    CHECK(shell.events[1].Allocation == 0xE000u);
    CHECK(shell.events[1].Offset == 65536u + 63u * 256u);
    CHECK(shell.events[1].Size == 256u);

    MemoryReporterTestAccess::clearRecords(reporter);
  }

}

int main() {
  testOffsetFastPathAndMultiSlabCache();
  testKeptStorageReuseParity();
  testSharedSlabSubOffsetAndToggle();

  if (g_failures) {
    std::fprintf(stderr, "ddi_memory_report_test FAILED (%d failures)\n", g_failures);
    return 1;
  }

  std::printf("ddi_memory_report_test PASSED\n");
  return 0;
}
