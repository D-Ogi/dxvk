// Copyright (c) 2026 D-Ogi
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// PROVENANCE: DXVK fork D-Ogi/dxvk, zlib/libpng licence (see LICENSE).
//
// Host test of the exception safety of DxvkCsChunk: a command whose exec throws
// must be destroyed exactly once, like every command before and after it, and the
// chunk must stay consistent so that a later reset destroys only the commands that
// did not run. A query released twice this way is an access violation in the
// process that executes the command stream.
// No Vulkan device and no GPU: the commands never touch the context pointer.
// Prints "PASSED: 0 failure(s)" or "FAILED: <n> failure(s)" and returns 0 or 1.

#include <cstdio>
#include <memory>

#include "dxvk_cs.h"

namespace dxvk {

  // Every binary that links the engine owns the logger of its process.
  // requireLogPath keeps the test from writing a file of its own.
  Logger Logger::s_instance("dxvk_cs_test.log", true);

}

namespace {

  constexpr size_t MaxProbes = 8u;

  struct ProbeCounters {
    unsigned constructed[MaxProbes] = { };
    unsigned destroyed[MaxProbes]   = { };
    unsigned executed[MaxProbes]    = { };
  };

  ProbeCounters g_counters;

  int g_failures = 0;

  void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok" : "FAIL", what);

    if (!ok)
      g_failures++;
  }

  /**
   * \brief Captured object that counts its own lifetime
   *
   * Counts every constructor and every destructor call for its id. A command
   * that is destroyed twice runs one destructor too many for the same id, so
   * the counts no longer balance. This stands in for the COM references that
   * real commands capture.
   */
  class Probe {

  public:

    explicit Probe(size_t id)
    : m_id(id) {
      g_counters.constructed[m_id]++;
    }

    Probe(const Probe& other)
    : m_id(other.m_id) {
      g_counters.constructed[m_id]++;
    }

    Probe(Probe&& other)
    : m_id(other.m_id) {
      g_counters.constructed[m_id]++;
    }

    ~Probe() {
      g_counters.destroyed[m_id]++;
    }

    size_t id() const {
      return m_id;
    }

  private:

    size_t m_id;

  };


  bool countsBalance(size_t count) {
    for (size_t i = 0u; i < count; i++) {
      if (g_counters.constructed[i] != g_counters.destroyed[i])
        return false;
    }

    return true;
  }


  void resetCounters() {
    g_counters = ProbeCounters();
  }


  std::unique_ptr<dxvk::DxvkCsChunk> makeChunk(dxvk::DxvkCsChunkFlags flags) {
    auto chunk = std::make_unique<dxvk::DxvkCsChunk>();
    chunk->init(flags);
    return chunk;
  }


  // Records a command that counts its execution, and that throws
  // on execution if it is the designated failing command.
  void pushProbeCommand(dxvk::DxvkCsChunk* chunk, size_t id, bool fail) {
    bool pushed = chunk->push([cProbe = Probe(id), cFail = fail] (dxvk::DxvkContext*) {
      g_counters.executed[cProbe.id()]++;

      if (cFail)
        throw dxvk::DxvkError("probe command failed");
    });

    check(pushed, "command recorded into the chunk");
  }


  // A command in the middle of a single-use chunk throws. The commands
  // before it have run and must be gone, the ones after it must still be
  // in the chunk, and the reset must leave every command destroyed once.
  void testSingleUseThrow() {
    resetCounters();

    auto chunk = makeChunk(dxvk::DxvkCsChunkFlag::SingleUse);

    for (size_t i = 0u; i < 3u; i++)
      pushProbeCommand(chunk.get(), i, i == 1u);

    bool caught = false;

    try {
      chunk->executeAll(nullptr);
    } catch (const dxvk::DxvkError&) {
      caught = true;
    }

    check(caught, "single use: the exception leaves executeAll");
    check(g_counters.executed[0] == 1u, "single use: the first command ran");
    check(g_counters.executed[1] == 1u, "single use: the failing command ran");
    check(g_counters.executed[2] == 0u, "single use: the command after it did not run");

    chunk->reset();

    check(countsBalance(3u), "single use: every command destroyed exactly once");
    check(g_counters.executed[0] == 1u
       && g_counters.executed[1] == 1u
       && g_counters.executed[2] == 0u, "single use: no command ran a second time");
  }


  // The chunk takes new commands after an exception and a reset: the
  // head and the tail pointer of the command chain are consistent.
  void testReuseAfterThrow() {
    resetCounters();

    auto chunk = makeChunk(dxvk::DxvkCsChunkFlag::SingleUse);

    for (size_t i = 0u; i < 3u; i++)
      pushProbeCommand(chunk.get(), i, i == 1u);

    try {
      chunk->executeAll(nullptr);
    } catch (const dxvk::DxvkError&) {
      // expected
    }

    chunk->reset();
    check(chunk->empty(), "reuse: the chunk is empty after the reset");

    chunk->init(dxvk::DxvkCsChunkFlag::SingleUse);

    for (size_t i = 3u; i < 5u; i++)
      pushProbeCommand(chunk.get(), i, false);

    chunk->executeAll(nullptr);

    check(g_counters.executed[3] == 1u
       && g_counters.executed[4] == 1u, "reuse: the new commands ran once each");
    check(countsBalance(5u), "reuse: every command destroyed exactly once");
  }


  // Nothing changes on the path without an exception: every command runs
  // once and is destroyed once, and the chunk is empty afterwards.
  void testSingleUseSuccess() {
    resetCounters();

    auto chunk = makeChunk(dxvk::DxvkCsChunkFlag::SingleUse);

    for (size_t i = 0u; i < 3u; i++)
      pushProbeCommand(chunk.get(), i, false);

    chunk->executeAll(nullptr);

    check(g_counters.executed[0] == 1u
       && g_counters.executed[1] == 1u
       && g_counters.executed[2] == 1u, "success: every command ran once");
    check(countsBalance(3u), "success: every command destroyed exactly once");
    check(chunk->empty(), "success: the chunk is empty after execution");

    chunk->reset();
    check(countsBalance(3u), "success: the reset destroys nothing again");
  }


  // A chunk without the single-use flag keeps its commands. It must survive
  // an exception as well, and its destructor must destroy each command once.
  void testMultiUseThrow() {
    resetCounters();

    { auto chunk = makeChunk(dxvk::DxvkCsChunkFlags());

      for (size_t i = 0u; i < 3u; i++)
        pushProbeCommand(chunk.get(), i, i == 1u);

      bool caught = false;

      try {
        chunk->executeAll(nullptr);
      } catch (const dxvk::DxvkError&) {
        caught = true;
      }

      check(caught, "multi use: the exception leaves executeAll");
      check(g_counters.executed[2] == 0u, "multi use: the command after it did not run");
    }

    check(countsBalance(3u), "multi use: every command destroyed exactly once");
  }


  // The path of the immediate context: the chunk comes from the pool and
  // goes back to it while the exception travels up the stack. The pool
  // resets the chunk, which must not destroy an executed command again.
  void testPooledChunkThrow() {
    resetCounters();

    dxvk::DxvkCsChunkPool pool;

    dxvk::DxvkCsChunk* chunk = pool.allocChunk(dxvk::DxvkCsChunkFlag::SingleUse);

    { dxvk::DxvkCsChunkRef ref(chunk, &pool);

      for (size_t i = 0u; i < 3u; i++)
        pushProbeCommand(chunk, i, i == 1u);

      try {
        chunk->executeAll(nullptr);
      } catch (const dxvk::DxvkError&) {
        // The chunk reference goes out of scope here, which returns
        // the chunk to the pool and resets it.
      }
    }

    check(countsBalance(3u), "pooled chunk: every command destroyed exactly once");
  }

}


int main() {
  testSingleUseThrow();
  testReuseAfterThrow();
  testSingleUseSuccess();
  testMultiUseThrow();
  testPooledChunkThrow();

  std::printf("%s: %d failure(s)\n", g_failures ? "FAILED" : "PASSED", g_failures);
  return g_failures ? 1 : 0;
}
