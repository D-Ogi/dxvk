// Changes for Nagi (amdgpu-wddm): Copyright (c) 2026 D-Ogi. PolyForm Noncommercial License 1.0.0, see NOTICE.

#include <algorithm>

#include "dxvk_cs.h"

namespace dxvk {

  DxvkCsChunk::DxvkCsChunk() {
    
  }
  
  
  DxvkCsChunk::~DxvkCsChunk() {
    this->reset();
  }
  
  
  void DxvkCsChunk::init(DxvkCsChunkFlags flags) {
    m_flags = flags;
  }


  void DxvkCsChunk::executeAll(DxvkContext* ctx) {
    auto cmd = m_head;
    
    if (m_flags.test(DxvkCsChunkFlag::SingleUse)) {
      while (cmd != nullptr) {
        auto next = cmd->next();

        // Unlink the command before it runs, and destroy it in any case
        // inside execSingleUse. If execution throws, the chunk keeps only
        // the commands that have not run yet, so a later reset destroys
        // each of them exactly once.
        m_head = next;

        if (unlikely(!next))
          m_next = &m_head;

        cmd->execSingleUse(ctx);
        cmd = next;
      }

      m_head = nullptr;
      m_next = &m_head;

      m_commandOffset = 0;
    } else {
      while (cmd != nullptr) {
        cmd->exec(ctx);
        cmd = cmd->next();
      }
    }
  }
  
  
  void DxvkCsChunk::reset() {
    auto cmd = m_head;

    while (cmd != nullptr) {
      auto next = cmd->next();
      cmd->~DxvkCsCmd();
      cmd = next;
    }
    
    m_head = nullptr;
    m_next = &m_head;

    m_commandOffset = 0;
  }
  
  
  DxvkCsChunkPool::DxvkCsChunkPool() {
    
  }
  
  
  DxvkCsChunkPool::~DxvkCsChunkPool() {
    for (DxvkCsChunk* chunk : m_chunks)
      delete chunk;
  }
  
  
  DxvkCsChunk* DxvkCsChunkPool::allocChunk(DxvkCsChunkFlags flags) {
    DxvkCsChunk* chunk = nullptr;

    { std::lock_guard<dxvk::mutex> lock(m_mutex);
      
      if (m_chunks.size() != 0) {
        chunk = m_chunks.back();
        m_chunks.pop_back();
      }
    }
    
    if (!chunk)
      chunk = new DxvkCsChunk();
    
    chunk->init(flags);
    return chunk;
  }
  
  
  void DxvkCsChunkPool::freeChunk(DxvkCsChunk* chunk) {
    chunk->reset();
    
    std::lock_guard<dxvk::mutex> lock(m_mutex);
    m_chunks.push_back(chunk);
  }
  
  
  DxvkCsThread::DxvkCsThread(
    const Rc<DxvkDevice>&   device,
    const Rc<DxvkContext>&  context)
  : m_device(device), m_context(context),
    m_inline(device->isInlineExecution()) {
    if (!m_inline)
      m_thread = dxvk::thread([this] { threadFunc(); });
  }


  DxvkCsThread::DxvkCsThread(
    const Rc<DxvkContext>&  context,
          bool              inlineExecution)
  : m_device(nullptr), m_context(context),
    m_inline(inlineExecution) {
    if (!m_inline)
      m_thread = dxvk::thread([this] { threadFunc(); });
  }


  DxvkCsThread::~DxvkCsThread() {
    { std::unique_lock<dxvk::mutex> lock(m_mutex);
      m_stopped.store(true);
    }

    m_condOnAdd.notify_one();

    if (m_thread.joinable())
      m_thread.join();
  }


  void DxvkCsThread::drainInlineDeferred() {
    // Deferred chunks may add more deferred chunks, so index
    // the vector instead of iterating over it.
    for (size_t i = 0u; i < m_inlineDeferred.size(); i++) {
      DxvkCsQueue entryQueue = m_inlineDeferred[i].first;
      DxvkCsQueuedChunk entry = std::move(m_inlineDeferred[i].second);

      if (m_context != nullptr)
        m_context->addStatCtr(DxvkStatCounter::CsChunkCount, 1);

      entry.chunk->executeAll(m_context.ptr());

      if (entry.seq)
        getCounter(entryQueue).store(entry.seq);
    }

    m_inlineDeferred.clear();
  }


  void DxvkCsThread::advanceInlineCountersOnAbort(
          DxvkCsQueue       queue,
          uint64_t          seq) {
    // Neither this command nor any chunk deferred behind it will execute,
    // but their sequence numbers were handed out already. Advance each
    // queue counter once to its monotonic maximum so that counters never
    // regress backwards and nothing waits for a dropped chunk.
    uint64_t currOrdered = m_seqOrdered.load(std::memory_order_relaxed);
    uint64_t currHighPrio = m_seqHighPrio.load(std::memory_order_relaxed);
    uint64_t maxOrdered = currOrdered;
    uint64_t maxHighPrio = currHighPrio;

    if (seq) {
      if (queue == DxvkCsQueue::Ordered)
        maxOrdered = std::max(maxOrdered, seq);
      else
        maxHighPrio = std::max(maxHighPrio, seq);
    }

    for (const auto& entry : m_inlineDeferred) {
      if (entry.second.seq) {
        if (entry.first == DxvkCsQueue::Ordered)
          maxOrdered = std::max(maxOrdered, entry.second.seq);
        else
          maxHighPrio = std::max(maxHighPrio, entry.second.seq);
      }
    }

    m_inlineDeferred.clear();

    if (maxOrdered > currOrdered)
      m_seqOrdered.store(maxOrdered, std::memory_order_release);

    if (maxHighPrio > currHighPrio)
      m_seqHighPrio.store(maxHighPrio, std::memory_order_release);
  }


  void DxvkCsThread::handleInlineError(
          DxvkCsQueue       queue,
          uint64_t          seq,
    const DxvkError&        error) {
    Logger::err("Exception executing CS chunk inline!");
    Logger::err(error.message());

    advanceInlineCountersOnAbort(queue, seq);

    if (m_device != nullptr)
      m_device->setDeferredError(DxvkDeferredError::Failed);
  }


  uint64_t DxvkCsThread::executeInline(
          DxvkCsQueue       queue,
          DxvkCsChunkRef&&  chunk,
          bool              sequenced) {
    InlineLock lock(*this);

    uint64_t seq = sequenced ? ++getQueue(queue).seqDispatch : 0u;

    if (m_inlineBusy) {
      // Dispatched from within a chunk on this thread: run it
      // after the current chunk rather than in the middle of it.
      auto& entry = m_inlineDeferred.emplace_back();
      entry.first = queue;
      entry.second.chunk = std::move(chunk);
      entry.second.seq = seq;
      return seq;
    }

    m_inlineBusy = true;

    try {
      if (m_context != nullptr)
        m_context->addStatCtr(DxvkStatCounter::CsChunkCount, 1);

      chunk->executeAll(m_context.ptr());

      if (seq)
        getCounter(queue).store(seq);

      chunk = DxvkCsChunkRef();

      if (unlikely(!m_inlineDeferred.empty()))
        drainInlineDeferred();
    } catch (const DxvkError& e) {
      // Release the chunk as the path without an exception does, so that
      // the caller does not hold on to the resources it references.
      chunk = DxvkCsChunkRef();
      handleInlineError(queue, seq, e);
    } catch (...) {
      // An exception that this function does not handle must not leave the
      // thread marked as busy or drop handed-out sequence numbers.
      chunk = DxvkCsChunkRef();
      advanceInlineCountersOnAbort(queue, seq);
      m_inlineBusy = false;
      throw;
    }

    m_inlineBusy = false;
    return seq;
  }


  uint64_t DxvkCsThread::dispatchChunkInPlace(DxvkCsChunkRef& chunk) {
    if (!m_inline || !chunk->isSingleUse())
      return dispatchChunk(std::move(chunk));

    InlineLock lock(*this);

    uint64_t seq = ++m_queueOrdered.seqDispatch;

    if (unlikely(m_inlineBusy)) {
      // Dispatched from within a chunk on this thread: defer it behind the
      // outer chunk. Moving chunk out tells the caller to allocate a new one.
      auto& entry = m_inlineDeferred.emplace_back();
      entry.first = DxvkCsQueue::Ordered;
      entry.second.chunk = std::move(chunk);
      entry.second.seq = seq;
      return seq;
    }

    DxvkCsChunkRef active = std::move(chunk);
    m_inlineBusy = true;

    try {
      if (m_context != nullptr)
        m_context->addStatCtr(DxvkStatCounter::CsChunkCount, 1);

      active->executeAll(m_context.ptr());
      m_seqOrdered.store(seq, std::memory_order_release);

      if (unlikely(!m_inlineDeferred.empty()))
        drainInlineDeferred();
    } catch (const DxvkError& e) {
      active->reset();
      handleInlineError(DxvkCsQueue::Ordered, seq, e);
    } catch (...) {
      active->reset();
      advanceInlineCountersOnAbort(DxvkCsQueue::Ordered, seq);
      m_inlineBusy = false;
      throw;
    }

    m_inlineBusy = false;

    if (likely(!chunk))
      chunk = std::move(active);

    return seq;
  }


  uint64_t DxvkCsThread::dispatchChunk(DxvkCsChunkRef&& chunk) {
    if (m_inline)
      return executeInline(DxvkCsQueue::Ordered, std::move(chunk), true);

    uint64_t seq;

    { std::unique_lock<dxvk::mutex> lock(m_mutex);
      seq = ++m_queueOrdered.seqDispatch;

      auto& entry = m_queueOrdered.queue.emplace_back();
      entry.chunk = std::move(chunk);
      entry.seq = seq;

      m_condOnAdd.notify_one();
    }

    if (seq >= MaxQueuedCsChunks)
      synchronize(seq - MaxQueuedCsChunks);
    
    return seq;
  }


  void DxvkCsThread::injectChunk(DxvkCsQueue queue, DxvkCsChunkRef&& chunk, bool synchronize) {
    if (m_inline) {
      executeInline(queue, std::move(chunk), synchronize);
      return;
    }

    uint64_t timeline = 0u;

    { std::unique_lock<dxvk::mutex> lock(m_mutex);
      auto& q = getQueue(queue);

      if (synchronize)
        timeline = ++q.seqDispatch;

      auto& entry = q.queue.emplace_back();
      entry.chunk = std::move(chunk);
      entry.seq = timeline;

      m_condOnAdd.notify_one();

      if (queue == DxvkCsQueue::HighPriority) {
        // Worker will check this flag after executing any
        // chunk without causing additional lock contention
        m_hasHighPrio.store(true);
      }
    }

    if (synchronize) {
      std::unique_lock<dxvk::mutex> lock(m_counterMutex);

      m_condOnSync.wait(lock, [this, queue, timeline] {
        return getCounter(queue).load() >= timeline
            || m_stopped.load();
      });
    }
  }


  void DxvkCsThread::synchronize(uint64_t seq) {
    // Inline chunks have executed by the time dispatch returns,
    // except chunks deferred behind the one that is executing on
    // this thread, which waiting here could never complete.
    if (m_inline)
      return;

    // Avoid locking if we know the sync is a no-op, may
    // reduce overhead if this is being called frequently
    if (seq > m_seqOrdered.load()) {
      // We don't need to lock the queue here, if synchronization
      // happens while another thread is submitting then there is
      // an inherent race anyway
      if (seq == SynchronizeAll)
        seq = m_queueOrdered.seqDispatch;

      auto t0 = dxvk::high_resolution_clock::now();

      { std::unique_lock<dxvk::mutex> lock(m_counterMutex);
        m_condOnSync.wait(lock, [this, seq] {
          return m_seqOrdered.load() >= seq
              || m_stopped.load();
        });
      }

      auto t1 = dxvk::high_resolution_clock::now();
      auto ticks = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0);

      m_device->addStatCtr(DxvkStatCounter::CsSyncCount, 1);
      m_device->addStatCtr(DxvkStatCounter::CsSyncTicks, ticks.count());
    }
  }
  
  
  void DxvkCsThread::threadFunc() {
    env::setThreadName("dxvk-cs");

    // Local chunk queues, we use two queues and swap between
    // them in order to potentially reduce lock contention.
    std::vector<DxvkCsQueuedChunk> ordered;
    std::vector<DxvkCsQueuedChunk> highPrio;

    try {
      while (!m_stopped.load()) {
        { std::unique_lock<dxvk::mutex> lock(m_mutex);

          auto pred = [this] { return
              !m_queueOrdered.queue.empty()
              || !m_queueHighPrio.queue.empty()
              || m_stopped.load();
          };

          if (unlikely(!pred())) {
            auto t0 = dxvk::high_resolution_clock::now();

            m_condOnAdd.wait(lock, [&] {
              return pred();
            });

            auto t1 = dxvk::high_resolution_clock::now();
            m_device->addStatCtr(DxvkStatCounter::CsIdleTicks, std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());
          }

          std::swap(ordered, m_queueOrdered.queue);
          std::swap(highPrio, m_queueHighPrio.queue);

          m_hasHighPrio.store(false);
        }

        size_t orderedIndex = 0u;
        size_t highPrioIndex = 0u;

        while (highPrioIndex < highPrio.size() || orderedIndex < ordered.size()) {
          // Re-fill local high-priority queue if the app has queued anything up
          // in the meantime, we want to reduce possible synchronization delays.
          if (highPrioIndex >= highPrio.size() && m_hasHighPrio.load()) {
            highPrio.clear();
            highPrioIndex = 0u;

            std::unique_lock<dxvk::mutex> lock(m_mutex);
            std::swap(highPrio, m_queueHighPrio.queue);

            m_hasHighPrio.store(false);
          }

          // Drain high-priority queue first
          bool isHighPrio = highPrioIndex < highPrio.size();
          auto& entry = isHighPrio ? highPrio[highPrioIndex++] : ordered[orderedIndex++];

          m_context->addStatCtr(DxvkStatCounter::CsChunkCount, 1);

          entry.chunk->executeAll(m_context.ptr());

          if (entry.seq) {
            // Use a separate mutex for the chunk counter, this will only
            // ever be contested if synchronization is actually necessary.
            std::lock_guard lock(m_counterMutex);

            auto& counter = isHighPrio ? m_seqHighPrio : m_seqOrdered;
            counter.store(entry.seq);

            m_condOnSync.notify_all();
          }

          // Immediately free the chunk to release
          // references to any resources held by it
          entry.chunk = DxvkCsChunkRef();
        }

        ordered.clear();
        highPrio.clear();
      }
    } catch (const DxvkError& e) {
      Logger::err("Exception on CS thread!");
      Logger::err(e.message());
      m_device->setDeferredError(DxvkDeferredError::Failed);

      // The thread executes no further chunk, so the sequence counters
      // will not advance again. Mark the thread as stopped and wake every
      // waiter, or synchronization would wait for a chunk that can no
      // longer execute. The waiters see the error on their next API call.
      { std::lock_guard<dxvk::mutex> lock(m_counterMutex);
        m_stopped.store(true);
      }

      m_condOnSync.notify_all();
    }
  }
  
}
