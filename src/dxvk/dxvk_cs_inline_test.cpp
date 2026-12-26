// PROVENANCE: DXVK fork D-Ogi/dxvk, zlib/libpng licence (see LICENSE).
//
// Host test of DxvkCsThread direct inline execution:
//   - strict FIFO order interleaved with dispatchChunk and injectChunk;
//   - re-entrant executeInlineDirect / injectChunk deferral from inside a running command;
//   - nested InlineLock batching without deadlock;
//   - zero DxvkCsChunk allocation on steady-state direct calls;
//   - virtual 16 KiB chunk accounting and GpuFlushTracker cadence;
//   - exception safety (DxvkError and unknown exceptions);
//   - mutual exclusion between concurrent direct execution and injectChunk.
//
// No Vulkan device and no GPU: commands never dereference the context pointer.
// Prints "PASSED: 0 failure(s)" or "FAILED: <n> failure(s)" and returns 0 or 1.

#include <atomic>
#include <cstdio>
#include <stdexcept>
#include <thread>
#include <vector>

#include "../util/util_flush.h"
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


  // 1. Direct calls interleaved with dispatchChunk and injectChunk execute in strict FIFO order.
  void testFifoInterleaved() {
    dxvk::DxvkCsThread cs(nullptr, true);
    dxvk::DxvkCsChunkPool pool;
    std::vector<int> order;

    check(cs.isInline(), "fifo: cs thread reports inline mode");

    uint64_t seq = 0u;
    bool ok1 = cs.executeInlineDirect([&] (dxvk::DxvkContext*) {
      order.push_back(1);
    }, true, seq);
    check(ok1, "fifo: direct 1 ran");
    check(seq == 1u && cs.lastSequenceNumber() == 1u, "fifo: seq advanced to 1");

    uint64_t seq2 = cs.dispatchChunk(makeSingleUseChunk(pool, [&] (dxvk::DxvkContext*) {
      order.push_back(2);
    }));
    check(seq2 == 2u && cs.lastSequenceNumber() == 2u, "fifo: dispatchChunk advanced seq to 2");

    cs.injectChunk(dxvk::DxvkCsQueue::HighPriority,
      makeSingleUseChunk(pool, [&] (dxvk::DxvkContext*) {
        order.push_back(3);
      }), false);
    check(cs.lastSequenceNumber() == 2u, "fifo: high-prio inject did not alter ordered seq");

    uint64_t seq3 = 0u;
    bool ok4 = cs.executeInlineDirect([&] (dxvk::DxvkContext*) {
      order.push_back(4);
    }, true, seq3);
    check(ok4 && seq3 == 3u && cs.lastSequenceNumber() == 3u, "fifo: direct 4 advanced seq to 3");

    cs.injectChunk(dxvk::DxvkCsQueue::Ordered,
      makeSingleUseChunk(pool, [&] (dxvk::DxvkContext*) {
        order.push_back(5);
      }), true);
    check(cs.lastSequenceNumber() == 4u, "fifo: ordered synced inject advanced seq to 4");

    bool ok6 = cs.executeInlineDirect([&] (dxvk::DxvkContext*) {
      order.push_back(6);
    }, false, seq3);
    check(ok6 && cs.lastSequenceNumber() == 4u, "fifo: unsequenced direct 6 kept seq at 4");

    const std::vector<int> expected = { 1, 2, 3, 4, 5, 6 };
    check(order == expected, "fifo: exact execution order 1..6");
  }


  // 2. Re-entrant executeInlineDirect and injectChunk inside a running direct callback defer in FIFO order.
  void testReentrantDeferral() {
    dxvk::DxvkCsThread cs(nullptr, true);
    dxvk::DxvkCsChunkPool pool;
    std::vector<int> order;

    auto emitDirectOrDefer = [&] (int id) {
      uint64_t seq = 0u;
      bool ran = cs.executeInlineDirect([&, id] (dxvk::DxvkContext*) {
        order.push_back(id);
      }, true, seq);

      if (!ran) {
        cs.dispatchChunk(makeSingleUseChunk(pool, [&, id] (dxvk::DxvkContext*) {
          order.push_back(id);
        }));
      }
      return ran;
    };

    uint64_t seqOuter = 0u;
    bool ranB = true;
    bool ranD = true;

    bool ranOuter = cs.executeInlineDirect([&] (dxvk::DxvkContext*) {
      order.push_back(10);

      // Re-entrant direct attempt must return false and defer via chunk.
      ranB = emitDirectOrDefer(20);

      // Interleaved re-entrant high-priority inject must defer behind 20.
      cs.injectChunk(dxvk::DxvkCsQueue::HighPriority,
        makeSingleUseChunk(pool, [&] (dxvk::DxvkContext*) {
          order.push_back(30);
        }), false);

      // Second re-entrant direct attempt must defer behind 30.
      ranD = emitDirectOrDefer(40);

      // None of the deferred commands may have executed yet.
      check(order.size() == 1u, "reentrant: deferred commands wait for outer callback");
      order.push_back(11);
    }, true, seqOuter);

    check(ranOuter, "reentrant: outer direct command ran");
    check(!ranB, "reentrant: inner direct B reported busy");
    check(!ranD, "reentrant: inner direct D reported busy");

    // Subsequent direct call after outer finishes runs directly again.
    bool ranE = emitDirectOrDefer(50);
    check(ranE, "reentrant: post-outer direct E ran immediately");

    const std::vector<int> expected = { 10, 11, 20, 30, 40, 50 };
    check(order == expected, "reentrant: exact FIFO order 10, 11, 20, 30, 40, 50");
    check(cs.lastSequenceNumber() == 4u, "reentrant: ordered sequence number advanced for outer, B, D, E");
  }


  // 3. Nested InlineLock batching keeps lock state accurate and executes commands in order.
  void testInlineLockBatching() {
    dxvk::DxvkCsThread cs(nullptr, true);
    std::vector<int> order;

    check(!cs.isInlineLockedByCurrentThread(), "batch: unlocked initially");

    { dxvk::DxvkCsThread::InlineLock outer(cs);
      check(cs.isInlineLockedByCurrentThread(), "batch: locked inside outer InlineLock");

      bool allLockedDuringCallback = true;
      bool allDirectSucceeded = true;

      for (int i = 0; i < 8; i++) {
        uint64_t seq = 0u;
        bool ok = cs.executeInlineDirect([&, i] (dxvk::DxvkContext*) {
          if (!cs.isInlineLockedByCurrentThread())
            allLockedDuringCallback = false;
          order.push_back(i);
        }, i == 0, seq);
        if (!ok)
          allDirectSucceeded = false;
      }

      check(allDirectSucceeded, "batch: all 8 direct commands succeeded inside outer lock");
      check(allLockedDuringCallback, "batch: inline lock held during every callback");

      { dxvk::DxvkCsThread::InlineLock inner(cs);
        uint64_t seq = 0u;
        cs.executeInlineDirect([&] (dxvk::DxvkContext*) {
          order.push_back(8);
        }, false, seq);
      }

      check(cs.isInlineLockedByCurrentThread(), "batch: still locked after inner InlineLock exits");
    }

    check(!cs.isInlineLockedByCurrentThread(), "batch: unlocked after outer InlineLock exits");
    const std::vector<int> expected = { 0, 1, 2, 3, 4, 5, 6, 7, 8 };
    check(order == expected, "batch: all 9 batched commands executed in order");
  }


  // 4. Steady-state direct execution serializes zero DxvkCsChunks while preserving virtual
  //    16 KiB chunk sequence accounting and GpuFlushTracker cadence.
  void testVirtualChunkFlushCadence() {
    dxvk::DxvkCsThread cs(nullptr, true);
    dxvk::GpuFlushTracker tracker(dxvk::GpuFlushType::ImplicitWeakHint);

    uint64_t csSeqNum = 0u;
    uint64_t flushSeqNum = 0u;
    uint64_t submissionId = 0u;
    size_t inlineCmdBytes = 0u;
    uint32_t chunksAllocated = 0u;
    uint32_t commandsExecuted = 0u;
    uint32_t implicitFlushes = 0u;
    uint64_t firstFlushChunkCount = 0u;

    constexpr size_t CmdSize = 64u;
    static_assert(dxvk::DxvkCsChunkSize % CmdSize == 0u);
    constexpr uint32_t CmdsPerChunk = uint32_t(dxvk::DxvkCsChunkSize / CmdSize);

    auto emitDirect = [&] () {
      bool advanceSeq = (inlineCmdBytes == 0u);
      uint64_t newSeq = 0u;
      bool ran = cs.executeInlineDirect([&] (dxvk::DxvkContext*) {
        commandsExecuted++;
      }, advanceSeq, newSeq);

      if (!ran) {
        chunksAllocated++;
        return;
      }

      if (advanceSeq)
        csSeqNum = newSeq;

      inlineCmdBytes += CmdSize;

      if (inlineCmdBytes >= dxvk::DxvkCsChunkSize) {
        inlineCmdBytes = 0u;

        // Simulate idle GPU (lastCompleteSubmissionId == submissionId)
        if (tracker.considerFlush(dxvk::GpuFlushType::ImplicitWeakHint, csSeqNum, uint32_t(submissionId), 0u)) {
          if (!firstFlushChunkCount)
            firstFlushChunkCount = csSeqNum - flushSeqNum;

          implicitFlushes++;
          submissionId++;
          flushSeqNum = csSeqNum;
          tracker.notifyFlush(flushSeqNum, submissionId);
        }
      }
    };

    // Single command must immediately register pending work (for ExplicitFlush / ImplicitSynchronization).
    emitDirect();
    check(csSeqNum - flushSeqNum == 1u, "cadence: single direct command reports 1 pending chunk");
    check(cs.lastSequenceNumber() == csSeqNum, "cadence: lastSequenceNumber matches csSeqNum immediately");
    check(tracker.considerFlush(dxvk::GpuFlushType::ImplicitSynchronization, csSeqNum, uint32_t(submissionId), 0u),
      "cadence: ImplicitSynchronization fires immediately after 1 direct command");

    // Emit 12 full virtual chunks total (already emitted 1 command).
    for (uint32_t i = 1u; i < 12u * CmdsPerChunk; i++)
      emitDirect();

    check(chunksAllocated == 0u, "cadence: zero DxvkCsChunks allocated on steady-state direct path");
    check(commandsExecuted == 12u * CmdsPerChunk, "cadence: all direct commands executed");
    check(firstFlushChunkCount == 6u, "cadence: first ImplicitWeakHint flush fires at 6 virtual chunks (2 * minChunkCount)");
    check(implicitFlushes == 2u, "cadence: 12 virtual chunks trigger exactly 2 implicit flushes");
    check(csSeqNum == flushSeqNum && inlineCmdBytes == 0u, "cadence: zero pending chunks right after flush boundary");
  }


  // 5. Exception safety: DxvkError and std::runtime_error leave inline state usable.
  void testExceptionSafety() {
    dxvk::DxvkCsThread cs(nullptr, true);
    dxvk::DxvkCsChunkPool pool;
    int deferredRan = 0;

    uint64_t seq = 0u;
    bool ok = cs.executeInlineDirect([&] (dxvk::DxvkContext*) {
      cs.dispatchChunk(makeSingleUseChunk(pool, [&] (dxvk::DxvkContext*) {
        deferredRan++;
      }));
      throw dxvk::DxvkError("simulated inline dxvk error");
    }, true, seq);

    check(ok, "exception: DxvkError handled internally and returned true");
    check(deferredRan == 0, "exception: deferred chunk skipped after DxvkError");
    check(cs.lastSequenceNumber() == 2u, "exception: sequence counters advanced past failed and deferred entries");

    int afterDxvkError = 0;
    ok = cs.executeInlineDirect([&] (dxvk::DxvkContext*) {
      afterDxvkError++;
    }, true, seq);
    check(ok && afterDxvkError == 1 && seq == 3u, "exception: direct execution recovers after DxvkError");

    bool caughtStd = false;
    try {
      cs.executeInlineDirect([] (dxvk::DxvkContext*) {
        throw std::runtime_error("unexpected exception");
      }, false, seq);
    } catch (const std::runtime_error&) {
      caughtStd = true;
    }

    check(caughtStd, "exception: non-DxvkError propagated to caller");

    int afterStdError = 0;
    ok = cs.executeInlineDirect([&] (dxvk::DxvkContext*) {
      afterStdError++;
    }, false, seq);
    check(ok && afterStdError == 1, "exception: direct execution recovers after non-DxvkError");

    // [M2] Regression 1: outer command (seq 4) succeeds and defers chunk A (seq 5, succeeds),
    // chunk B (seq 6, throws DxvkError), and chunk C (seq 7, skipped). Sequence counter must
    // stay monotonic (never regress from 5 back to 4) and finish at 7.
    int deferredARan = 0;
    int deferredCRan = 0;
    ok = cs.executeInlineDirect([&] (dxvk::DxvkContext*) {
      cs.dispatchChunk(makeSingleUseChunk(pool, [&] (dxvk::DxvkContext*) {
        deferredARan++;
      }));
      cs.dispatchChunk(makeSingleUseChunk(pool, [&] (dxvk::DxvkContext*) {
        check(cs.lastSequenceNumber() == 5u, "exception-m2: deferred chunk A advanced seq to 5");
        throw dxvk::DxvkError("deferred chunk B failed");
      }));
      cs.dispatchChunk(makeSingleUseChunk(pool, [&] (dxvk::DxvkContext*) {
        deferredCRan++;
      }));
    }, true, seq);
    check(ok && seq == 4u, "exception-m2: outer direct ran with seq 4");
    check(deferredARan == 1 && deferredCRan == 0, "exception-m2: chunk A ran once, chunk C skipped");
    check(cs.lastSequenceNumber() == 7u, "exception-m2: sequence monotonically advanced to 7 after deferred DxvkError");

    // [M2] Regression 2: non-DxvkError thrown after deferring an ordered chunk must still
    // advance the sequence counter past both the outer command (seq 8) and deferred chunk (seq 9).
    bool caughtDeferredStd = false;
    try {
      cs.executeInlineDirect([&] (dxvk::DxvkContext*) {
        cs.dispatchChunk(makeSingleUseChunk(pool, [] (dxvk::DxvkContext*) { }));
        throw std::runtime_error("outer non-dxvk error with deferred chunk");
      }, true, seq);
    } catch (const std::runtime_error&) {
      caughtDeferredStd = true;
    }
    check(caughtDeferredStd, "exception-m2: non-DxvkError with deferred chunk propagated");
    check(cs.lastSequenceNumber() == 9u, "exception-m2: sequence monotonically advanced to 9 after catch (...)");

    int afterM2 = 0;
    ok = cs.executeInlineDirect([&] (dxvk::DxvkContext*) {
      afterM2++;
    }, true, seq);
    check(ok && afterM2 == 1 && seq == 10u && cs.lastSequenceNumber() == 10u,
      "exception-m2: post-abort direct execution continues cleanly at seq 10");
  }


  // 6. Concurrent direct execution and injectChunk from another thread maintain mutual exclusion.
  void testConcurrentInjectMutualExclusion() {
    dxvk::DxvkCsThread cs(nullptr, true);
    dxvk::DxvkCsChunkPool pool;

    std::atomic<int> activeCount { 0 };
    std::atomic<bool> overlapDetected { false };
    std::atomic<int> directCount { 0 };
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

    for (int i = 0; i < Iterations; i++) {
      uint64_t seq = 0u;
      if ((i & 7) == 0) {
        dxvk::DxvkCsThread::InlineLock batch(cs);
        cs.executeInlineDirect([&] (dxvk::DxvkContext*) {
          if (activeCount.fetch_add(1, std::memory_order_acq_rel) != 0)
            overlapDetected.store(true, std::memory_order_relaxed);
          directCount.fetch_add(1, std::memory_order_relaxed);
          activeCount.fetch_sub(1, std::memory_order_acq_rel);
        }, false, seq);
      } else {
        cs.executeInlineDirect([&] (dxvk::DxvkContext*) {
          if (activeCount.fetch_add(1, std::memory_order_acq_rel) != 0)
            overlapDetected.store(true, std::memory_order_relaxed);
          directCount.fetch_add(1, std::memory_order_relaxed);
          activeCount.fetch_sub(1, std::memory_order_acq_rel);
        }, false, seq);
      }
    }

    injector.join();

    check(!overlapDetected.load(), "concurrency: zero overlapping executions on inline context");
    check(directCount.load() == Iterations, "concurrency: all direct commands executed");
    check(injectCount.load() == Iterations, "concurrency: all injected chunks executed");
  }

}


int main() {
  testFifoInterleaved();
  testReentrantDeferral();
  testInlineLockBatching();
  testVirtualChunkFlushCadence();
  testExceptionSafety();
  testConcurrentInjectMutualExclusion();

  if (g_failures == 0) {
    std::printf("PASSED: 0 failure(s)\n");
    return 0;
  }

  std::printf("FAILED: %d failure(s)\n", g_failures);
  return 1;
}
