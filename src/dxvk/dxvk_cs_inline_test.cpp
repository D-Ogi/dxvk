// Copyright (c) 2026 D-Ogi
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// PROVENANCE: DXVK fork D-Ogi/dxvk, zlib/libpng licence (see LICENSE).
//
// Host test of inline CS chunk fast-path (dispatchChunkInPlace + execSingleUse):
//   - in-place chunk reuse with zero pool alloc/free in steady-state inline mode;
//   - single-dispatch execSingleUse lifetime for trivial, non-trivial, and data commands;
//   - strict FIFO order interleaved with dispatchChunk and injectChunk;
//   - re-entrant dispatchChunkInPlace deferral (chunk moved out, FIFO drain);
//   - monotonic sequence advancement on deferred DxvkError and non-DxvkError catch (...);
//   - mutual exclusion between concurrent dispatchChunkInPlace and injectChunk.
//
// No Vulkan device and no GPU: commands never dereference the context pointer.
// Prints "PASSED: 0 failure(s)" or "FAILED: <n> failure(s)" and returns 0 or 1.

#include <atomic>
#include <cstdio>
#include <stdexcept>
#include <thread>
#include <vector>

#include "dxvk_cs.h"

namespace dxvk {

  Logger Logger::s_instance("dxvk_cs_inline_test.log", true);

}

namespace {

  int g_failures = 0;

  void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok" : "FAIL", what);

    if (!ok)
      g_failures++;
  }


  template<typename Fn>
  dxvk::DxvkCsChunkRef makeSingleUseChunk(dxvk::DxvkCsChunkPool& pool, Fn&& fn) {
    dxvk::DxvkCsChunk* raw = pool.allocChunk(dxvk::DxvkCsChunkFlag::SingleUse);
    dxvk::DxvkCsChunkRef chunk(raw, &pool);
    bool pushed = chunk->push(std::forward<Fn>(fn));
    if (!pushed)
      check(false, "chunk push succeeded");
    return chunk;
  }


  // 1. Steady-state dispatchChunkInPlace reuses the exact same DxvkCsChunk buffer with zero pool churn.
  void testInPlaceReuseAndFifo() {
    dxvk::DxvkCsThread cs(nullptr, true);
    dxvk::DxvkCsChunkPool pool;
    std::vector<int> order;

    check(cs.isInline(), "reuse: cs thread reports inline mode");

    dxvk::DxvkCsChunk* raw = pool.allocChunk(dxvk::DxvkCsChunkFlag::SingleUse);
    dxvk::DxvkCsChunkRef chunk(raw, &pool);

    chunk->push([&] (dxvk::DxvkContext*) { order.push_back(1); });
    chunk->push([&] (dxvk::DxvkContext*) { order.push_back(2); });

    uint64_t seq1 = cs.dispatchChunkInPlace(chunk);
    check(seq1 == 1u && cs.lastSequenceNumber() == 1u, "reuse: first in-place dispatch seq 1");
    check(chunk.operator->() == raw && chunk->empty(), "reuse: same chunk pointer kept and reset to empty");

    // Interleave with HighPriority injectChunk and standard dispatchChunk.
    cs.injectChunk(dxvk::DxvkCsQueue::HighPriority,
      makeSingleUseChunk(pool, [&] (dxvk::DxvkContext*) { order.push_back(3); }), false);
    check(cs.lastSequenceNumber() == 1u, "reuse: high-prio inject did not alter ordered seq");

    uint64_t seq2 = cs.dispatchChunk(makeSingleUseChunk(pool, [&] (dxvk::DxvkContext*) {
      order.push_back(4);
    }));
    check(seq2 == 2u && cs.lastSequenceNumber() == 2u, "reuse: dispatchChunk seq 2");

    // Reuse the same chunk 100 more times without reallocating.
    bool pointerStable = true;
    for (int i = 0; i < 100; i++) {
      chunk->push([&, i] (dxvk::DxvkContext*) {
        if (i == 0)
          order.push_back(5);
      });
      cs.dispatchChunkInPlace(chunk);
      if (chunk.operator->() != raw || !chunk->empty())
        pointerStable = false;
    }

    check(pointerStable, "reuse: 100 consecutive in-place dispatches reused the exact same chunk");
    check(cs.lastSequenceNumber() == 102u, "reuse: sequence advanced cleanly to 102");

    const std::vector<int> expected = { 1, 2, 3, 4, 5 };
    check(order == expected, "reuse: exact FIFO execution order 1..5");
  }


  // 2. execSingleUse handles non-trivial DxvkCsTypedCmd and DxvkCsDataCmd lifetimes cleanly.
  void testExecSingleUseDataCmd() {
    dxvk::DxvkCsThread cs(nullptr, true);
    dxvk::DxvkCsChunkPool pool;

    int payloadAlive = 0;
    int sum = 0;

    struct Item {
      int value;
      int* alive;

      Item(int v, int* a) : value(v), alive(a) { (*alive)++; }
      Item(const Item& o) : value(o.value), alive(o.alive) { (*alive)++; }
      ~Item() { (*alive)--; }
    };

    dxvk::DxvkCsChunkRef chunk(pool.allocChunk(dxvk::DxvkCsChunkFlag::SingleUse), &pool);
    auto cmd = [&sum] (dxvk::DxvkContext*, const Item* items, size_t count) {
      for (size_t i = 0u; i < count; i++)
        sum += items[i].value;
    };
    auto* block = chunk->pushCmd<Item>(cmd, 3u);
    check(block != nullptr, "datacmd: pushCmd succeeded");

    for (uint32_t i = 0u; i < 3u; i++)
      new (block->at(i)) Item(int(i + 1u) * 10, &payloadAlive);

    check(payloadAlive == 3, "datacmd: 3 items constructed");
    cs.dispatchChunkInPlace(chunk);
    check(sum == 60, "datacmd: execSingleUse ran over all 3 items");
    check(payloadAlive == 0, "datacmd: execSingleUse destroyed all 3 items exactly once");
    check(chunk->empty(), "datacmd: chunk reset to empty");
  }


  // 3. Re-entrant dispatchChunkInPlace inside an executing chunk hands ownership to m_inlineDeferred.
  void testReentrantInPlaceDeferral() {
    dxvk::DxvkCsThread cs(nullptr, true);
    dxvk::DxvkCsChunkPool pool;
    std::vector<int> order;

    dxvk::DxvkCsChunkRef outer(pool.allocChunk(dxvk::DxvkCsChunkFlag::SingleUse), &pool);
    dxvk::DxvkCsChunk* outerRaw = outer.operator->();
    bool innerMovedOut = false;

    outer->push([&] (dxvk::DxvkContext*) {
      order.push_back(10);

      dxvk::DxvkCsChunkRef inner = makeSingleUseChunk(pool, [&] (dxvk::DxvkContext*) {
        order.push_back(20);
      });
      cs.dispatchChunkInPlace(inner);
      innerMovedOut = !inner;

      cs.injectChunk(dxvk::DxvkCsQueue::HighPriority,
        makeSingleUseChunk(pool, [&] (dxvk::DxvkContext*) {
          order.push_back(30);
        }), false);

      check(order.size() == 1u, "reentrant: deferred chunks wait for outer chunk");
      order.push_back(11);
    });

    cs.dispatchChunkInPlace(outer);

    check(innerMovedOut, "reentrant: inner in-place dispatch moved chunk out for deferral");
    check(outer.operator->() == outerRaw && outer->empty(), "reentrant: outer chunk kept and reset");

    outer->push([&] (dxvk::DxvkContext*) { order.push_back(40); });
    cs.dispatchChunkInPlace(outer);

    const std::vector<int> expected = { 10, 11, 20, 30, 40 };
    check(order == expected, "reentrant: exact FIFO order 10, 11, 20, 30, 40");
    check(cs.lastSequenceNumber() == 3u, "reentrant: ordered sequence number advanced to 3");
  }


  // 4. Exception safety + [M2] monotonic sequence counters on deferred DxvkError and catch (...).
  void testExceptionSafetyAndMonotonicAbort() {
    dxvk::DxvkCsThread cs(nullptr, true);
    dxvk::DxvkCsChunkPool pool;

    dxvk::DxvkCsChunkRef chunk(pool.allocChunk(dxvk::DxvkCsChunkFlag::SingleUse), &pool);
    int deferredARan = 0;
    int deferredCRan = 0;

    // Outer chunk (seq 1) succeeds and defers A (seq 2, ok), B (seq 3, throws DxvkError), C (seq 4, skipped).
    chunk->push([&] (dxvk::DxvkContext*) {
      cs.dispatchChunk(makeSingleUseChunk(pool, [&] (dxvk::DxvkContext*) {
        deferredARan++;
      }));
      cs.dispatchChunk(makeSingleUseChunk(pool, [&] (dxvk::DxvkContext*) {
        check(cs.lastSequenceNumber() == 2u, "exception-m2: deferred chunk A advanced seq to 2");
        throw dxvk::DxvkError("deferred chunk B failed");
      }));
      cs.dispatchChunk(makeSingleUseChunk(pool, [&] (dxvk::DxvkContext*) {
        deferredCRan++;
      }));
    });

    uint64_t seq1 = cs.dispatchChunkInPlace(chunk);
    check(seq1 == 1u, "exception-m2: outer chunk returned seq 1");
    check(deferredARan == 1 && deferredCRan == 0, "exception-m2: chunk A ran once, chunk C skipped");
    check(cs.lastSequenceNumber() == 4u, "exception-m2: sequence monotonically advanced to 4");
    check(chunk->empty(), "exception-m2: chunk reset cleanly after DxvkError");

    // Non-DxvkError thrown after deferring an ordered chunk must still advance counters monotonically.
    bool caughtStd = false;
    chunk->push([&] (dxvk::DxvkContext*) {
      cs.dispatchChunk(makeSingleUseChunk(pool, [] (dxvk::DxvkContext*) { }));
      throw std::runtime_error("unexpected exception");
    });

    try {
      cs.dispatchChunkInPlace(chunk);
    } catch (const std::runtime_error&) {
      caughtStd = true;
    }

    check(caughtStd, "exception-m2: non-DxvkError propagated to caller");
    check(cs.lastSequenceNumber() == 6u, "exception-m2: sequence monotonically advanced to 6 after catch (...)");
    check(!chunk, "exception-m2: detached chunk released back to pool on catch (...) rethrow");

    chunk = dxvk::DxvkCsChunkRef(pool.allocChunk(dxvk::DxvkCsChunkFlag::SingleUse), &pool);
    int afterAbort = 0;
    chunk->push([&] (dxvk::DxvkContext*) { afterAbort++; });
    uint64_t seq7 = cs.dispatchChunkInPlace(chunk);
    check(afterAbort == 1 && seq7 == 7u && cs.lastSequenceNumber() == 7u,
      "exception-m2: inline thread recovers cleanly at seq 7");

    // [L1] Mid-chunk exception in a SingleUse chunk: cmd #0 runs, cmd #1 throws,
    // cmd #2 does not run and is destroyed by reset(). Each payload must be
    // destroyed exactly once (zero double-destroy, zero leak).
    int constructed[3] = { };
    int destroyed[3]   = { };
    int executed[3]    = { };

    struct Probe {
      int id;
      int* c;
      int* d;
      Probe(int i, int* cp, int* dp) : id(i), c(cp), d(dp) { c[id]++; }
      Probe(const Probe& o) : id(o.id), c(o.c), d(o.d) { c[id]++; }
      Probe(Probe&& o) : id(o.id), c(o.c), d(o.d) { c[id]++; }
      ~Probe() { d[id]++; }
    };

    for (int i = 0; i < 3; i++) {
      chunk->push([p = Probe(i, constructed, destroyed), &executed, fail = (i == 1)] (dxvk::DxvkContext*) {
        executed[p.id]++;
        if (fail)
          throw dxvk::DxvkError("mid-chunk throw");
      });
    }

    cs.dispatchChunkInPlace(chunk);
    check(executed[0] == 1 && executed[1] == 1 && executed[2] == 0,
      "exception-l1: cmd #0 and #1 ran, cmd #2 did not run");
    check(constructed[0] == destroyed[0] && constructed[1] == destroyed[1] && constructed[2] == destroyed[2],
      "exception-l1: cmd #0, #1, #2 each destroyed exactly once (no double-destroy, no leak)");
    check(chunk && chunk->empty(), "exception-l1: chunk restored and empty after mid-chunk throw");

    // [L1] Non-SingleUse chunk falls back to dispatchChunk and moves chunk out.
    dxvk::DxvkCsChunkRef multi(pool.allocChunk(dxvk::DxvkCsChunkFlags()), &pool);
    int multiRan = 0;
    multi->push([&] (dxvk::DxvkContext*) { multiRan++; });
    cs.dispatchChunkInPlace(multi);
    check(multiRan == 1 && !multi, "fallback-l1: non-SingleUse chunk ran and moved out");
  }


  // 4b. [H1] Ping-pong 2-chunk reuse with re-entrant push/flush has zero aliasing and strict FIFO order.
  void testPingPongReentrantFlush() {
    dxvk::DxvkCsThread cs(nullptr, true);
    dxvk::DxvkCsChunkPool pool;
    std::vector<int> order;

    dxvk::DxvkCsChunkRef current(pool.allocChunk(dxvk::DxvkCsChunkFlag::SingleUse), &pool);
    dxvk::DxvkCsChunkRef spare;

    auto flushPingPong = [&] () {
      dxvk::DxvkCsChunkRef active = std::move(current);
      current = spare ? std::move(spare) : dxvk::DxvkCsChunkRef(pool.allocChunk(dxvk::DxvkCsChunkFlag::SingleUse), &pool);
      cs.dispatchChunkInPlace(active);
      if (active && !spare)
        spare = std::move(active);
    };

    current->push([&] (dxvk::DxvkContext*) {
      order.push_back(1);
      // Re-entrant push into current (which is already detached from active!) and flush.
      current->push([&] (dxvk::DxvkContext*) { order.push_back(3); });
      flushPingPong();
      order.push_back(2);
    });

    flushPingPong();

    // Steady-state ping-pong after re-entrant flush must reuse the two chunks cleanly.
    dxvk::DxvkCsChunk* ptrA = current.operator->();
    dxvk::DxvkCsChunk* ptrB = spare.operator->();
    check(ptrA != nullptr && ptrB != nullptr && ptrA != ptrB,
      "pingpong-h1: two distinct chunks active after re-entrant flush");

    current->push([&] (dxvk::DxvkContext*) { order.push_back(4); });
    flushPingPong();
    check(current.operator->() == ptrB && spare.operator->() == ptrA,
      "pingpong-h1: chunks swapped cleanly without pool allocation");

    current->push([&] (dxvk::DxvkContext*) { order.push_back(5); });
    flushPingPong();
    check(current.operator->() == ptrA && spare.operator->() == ptrB,
      "pingpong-h1: second swap returned to original pointers");

    check(current->empty() && spare->empty(), "pingpong-h1: both chunks clean and empty");
    const std::vector<int> expected = { 1, 2, 3, 4, 5 };
    check(order == expected, "pingpong-h1: strict FIFO order 1..5");
  }


  // 5. Concurrent dispatchChunkInPlace and injectChunk from another thread maintain mutual exclusion.
  void testConcurrentInjectMutualExclusion() {
    dxvk::DxvkCsThread cs(nullptr, true);
    dxvk::DxvkCsChunkPool pool;

    std::atomic<int> activeCount { 0 };
    std::atomic<bool> overlapDetected { false };
    std::atomic<int> orderedCount { 0 };
    std::atomic<int> injectCount { 0 };

    constexpr int Iterations = 2000;

    std::thread injector([&] () {
      for (int i = 0; i < Iterations; i++) {
        cs.injectChunk(dxvk::DxvkCsQueue::HighPriority,
          makeSingleUseChunk(pool, [&] (dxvk::DxvkContext*) {
            if (activeCount.fetch_add(1, std::memory_order_acq_rel) != 0)
              overlapDetected.store(true, std::memory_order_relaxed);
            injectCount.fetch_add(1, std::memory_order_relaxed);
            activeCount.fetch_sub(1, std::memory_order_acq_rel);
          }), false);
      }
    });

    dxvk::DxvkCsChunkRef chunk(pool.allocChunk(dxvk::DxvkCsChunkFlag::SingleUse), &pool);

    for (int i = 0; i < Iterations; i++) {
      chunk->push([&] (dxvk::DxvkContext*) {
        if (activeCount.fetch_add(1, std::memory_order_acq_rel) != 0)
          overlapDetected.store(true, std::memory_order_relaxed);
        orderedCount.fetch_add(1, std::memory_order_relaxed);
        activeCount.fetch_sub(1, std::memory_order_acq_rel);
      });
      cs.dispatchChunkInPlace(chunk);
    }

    injector.join();

    check(!overlapDetected.load(), "concurrency: zero overlapping executions on inline context");
    check(orderedCount.load() == Iterations, "concurrency: all in-place chunks executed");
    check(injectCount.load() == Iterations, "concurrency: all injected chunks executed");
  }

}


int main() {
  testInPlaceReuseAndFifo();
  testExecSingleUseDataCmd();
  testReentrantInPlaceDeferral();
  testExceptionSafetyAndMonotonicAbort();
  testPingPongReentrantFlush();
  testConcurrentInjectMutualExclusion();

  if (g_failures == 0) {
    std::printf("PASSED: 0 failure(s)\n");
    return 0;
  }

  std::printf("FAILED: %d failure(s)\n", g_failures);
  return 1;
}
