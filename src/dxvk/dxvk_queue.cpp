// Changes for Nagi (amdgpu-wddm): Copyright (c) 2026 D-Ogi. PolyForm Noncommercial License 1.0.0, see NOTICE.

#include "dxvk_device.h"
#include "dxvk_queue.h"

namespace dxvk {
  
  DxvkSubmissionQueue::DxvkSubmissionQueue(DxvkDevice* device, const DxvkQueueCallback& callback)
  : m_device        (device),
    m_checkpoints   (device->getCheckpointBuffer()),
    m_callback      (callback),
    m_inline        (device->isInlineExecution()) {
    auto vk = m_device->vkd();

    VkSemaphoreTypeCreateInfo semaphoreType = { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
    semaphoreType.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;

    VkSemaphoreCreateInfo semaphoreInfo = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &semaphoreType };

    VkResult vrGraphics = vk->vkCreateSemaphore(vk->device(), &semaphoreInfo, nullptr, &m_semaphores.graphics);
    VkResult vrTransfer = vk->vkCreateSemaphore(vk->device(), &semaphoreInfo, nullptr, &m_semaphores.transfer);

    if (vrGraphics || vrTransfer) {
      throw DxvkError(str::format("Failed to create timeline semaphores: ",
        vrGraphics > vrTransfer ? vrGraphics : vrTransfer));
    }

    // Start threads only when everything else is initialized.
    // In inline mode, the calling thread submits and retires
    // command lists itself, see submitInline and finishInline.
    if (!m_inline) {
      m_submitThread = dxvk::thread([this] () { submitCmdLists(); });
      m_finishThread = dxvk::thread([this] () { finishCmdLists(); });
    }
  }


  DxvkSubmissionQueue::~DxvkSubmissionQueue() {
    auto vk = m_device->vkd();

    { std::unique_lock<dxvk::mutex> lock(m_mutex);
      m_stopped.store(true);
    }

    m_appendCond.notify_all();
    m_submitCond.notify_all();

    if (m_submitThread.joinable())
      m_submitThread.join();

    if (m_finishThread.joinable())
      m_finishThread.join();

    if (m_inline) {
      while (finishInline(true))
        continue;
    }

    vk->vkDestroySemaphore(vk->device(), m_semaphores.graphics, nullptr);
    vk->vkDestroySemaphore(vk->device(), m_semaphores.transfer, nullptr);
  }
  
  
  void DxvkSubmissionQueue::submit(
          DxvkSubmitInfo            submitInfo,
          uint64_t                  submissionId) {
    if (m_inline) {
      DxvkSubmitEntry entry = { };
      entry.timeline = submissionId;
      entry.submit = std::move(submitInfo);

      submitInline(std::move(entry));
      return;
    }
    std::unique_lock<dxvk::mutex> lock(m_mutex);

    m_finishCond.wait(lock, [this] {
      return m_submitQueue.size() + m_finishQueue.size() <= MaxNumQueuedCommandBuffers;
    });

    DxvkSubmitEntry entry = { };
    entry.timeline = submissionId;
    entry.submit = std::move(submitInfo);

    m_submitQueue.push(std::move(entry));
    m_appendCond.notify_all();
  }


  void DxvkSubmissionQueue::present(
          DxvkPresentInfo           presentInfo) {
    DxvkSubmitEntry entry = { };
    entry.present = std::move(presentInfo);

    if (m_inline) {
      submitInline(std::move(entry));
      return;
    }

    std::unique_lock<dxvk::mutex> lock(m_mutex);

    m_submitQueue.push(std::move(entry));
    m_appendCond.notify_all();
  }


  void DxvkSubmissionQueue::synchronizeSubmission(uint64_t submissionId) {
    // Inline submissions complete before submit returns
    if (m_inline)
      return;

    m_submitTimeline.wait(submissionId);
  }


  void DxvkSubmissionQueue::synchronize() {
    if (m_inline)
      return;

    std::unique_lock<dxvk::mutex> lock(m_mutex);

    m_submitCond.wait(lock, [this] {
      return m_submitQueue.empty();
    });
  }


  void DxvkSubmissionQueue::waitForIdle() {
    if (m_inline) {
      while (finishInline(true))
        continue;
      return;
    }

    std::unique_lock<dxvk::mutex> lock(m_mutex);

    m_submitCond.wait(lock, [this] {
      return m_submitQueue.empty();
    });

    m_finishCond.wait(lock, [this] {
      return m_finishQueue.empty();
    });
  }


  void DxvkSubmissionQueue::lockDeviceQueue() {
    m_mutexQueue.lock();

    if (m_callback)
      m_callback(true);
  }


  void DxvkSubmissionQueue::unlockDeviceQueue() {
    if (m_callback)
      m_callback(false);

    m_mutexQueue.unlock();
  }


  void DxvkSubmissionQueue::setSubmissionTimeout(uint64_t timeout) {
    std::unique_lock<dxvk::mutex> lock(m_mutex);
    m_submissionTimeout = timeout;
  }


  VkResult DxvkSubmissionQueue::executeEntry(
          DxvkSubmitEntry&    entry) {
    // Submit command buffer to device. Don't submit anything after
    // device loss so that drivers get a chance to recover
    VkResult status = m_lastError;

    if (status != VK_ERROR_DEVICE_LOST) {
      std::lock_guard<dxvk::mutex> lock(m_mutexQueue);

      if (m_callback)
        m_callback(true);

      if (entry.submit.cmdList != nullptr) {
        status = entry.submit.cmdList->submit(
          m_semaphores, m_timelines);
        entry.timelines = m_timelines;
      } else if (entry.present.presenter != nullptr) {
        status = entry.present.presenter->presentImage(entry.present.frameId,
          entry.present.latencyFrameId, entry.present.rects.size(),
          entry.present.rects.data());
      }

      if (m_callback)
        m_callback(false);
    }

    if (entry.timeline)
      m_submitTimeline.signal(entry.timeline);

    if (status == VK_ERROR_DEVICE_LOST && m_checkpoints)
      m_checkpoints->printHangInfo();

    return status;
  }


  bool DxvkSubmissionQueue::forwardEntry(
          DxvkSubmitEntry&    entry,
          VkResult            status) {
    bool doForward = (status == VK_SUCCESS) ||
      (entry.present.presenter && status != VK_ERROR_DEVICE_LOST);

    if (!doForward) {
      Logger::err(str::format("DxvkSubmissionQueue: Command submission failed: ", status));
      m_lastError = status;
    }

    return doForward;
  }


  void DxvkSubmissionQueue::submitInline(
          DxvkSubmitEntry&&   entry) {
    bool isPresent = entry.present.presenter != nullptr;

    // Keep the same bound on command lists in flight as the threaded
    // path, retiring the oldest ones on this thread if necessary.
    while (true) {
      size_t pending;

      { std::lock_guard<dxvk::mutex> lock(m_mutex);
        pending = m_finishQueue.size();
      }

      if (pending <= MaxNumQueuedCommandBuffers || !finishInline(true))
        break;
    }

    VkResult status = executeEntry(entry);

    size_t queued = 0u;
    bool runTimedTasks = isPresent;

    if (forwardEntry(entry, status)) {
      std::lock_guard<dxvk::mutex> lock(m_mutex);
      m_finishQueue.push(std::move(entry));
      queued = m_finishQueue.size();

      // Defer allocator timed tasks out of every mid-frame flush:
      // frame boundaries call notifyFrameEnd(), while this periodic
      // fallback covers compute-only or headless workloads that never
      // end a frame through present or EndFrameAndFlush.
      if ((++m_inlineSubmitCount & 31u) == 0u)
        runTimedTasks = true;
    } else if (status != VK_ERROR_DEVICE_LOST) {
      m_device->waitForIdle();
    }

    if (runTimedTasks)
      m_device->m_objects.memoryManager().performTimedTasks();

    // Retire completed older submissions. Skip polling when the only
    // entry in flight is the non-present submission just dispatched.
    if (queued > 1u || isPresent) {
      while (finishInline(false))
        continue;
    }
  }


  void DxvkSubmissionQueue::notifyFrameEnd() {
    if (!m_inline)
      return;

    { std::lock_guard<dxvk::mutex> lock(m_mutex);
      m_inlineSubmitCount = 0u;
    }

    m_device->m_objects.memoryManager().performTimedTasks();

    while (finishInline(false))
      continue;
  }


  bool DxvkSubmissionQueue::finishInline(bool wait) {
    DxvkSubmitEntry entry;
    uint64_t submissionTimeout = ~0ull;

    { std::lock_guard<dxvk::mutex> lock(m_mutex);
      submissionTimeout = m_submissionTimeout;

      if (m_finishQueue.empty())
        return false;

      auto& front = m_finishQueue.front();

      if (!wait && front.submit.cmdList != nullptr && m_lastError.load() != VK_ERROR_DEVICE_LOST) {
        auto vk = m_device->vkd();

        if (front.timelines.graphics > m_inlineObservedGraphics) {
          uint64_t graphics = 0u;

          // Leave errors to a waiting call, which reports them
          if (vk->vkGetSemaphoreCounterValue(vk->device(), m_semaphores.graphics, &graphics))
            return false;

          if (graphics > m_inlineObservedGraphics)
            m_inlineObservedGraphics = graphics;

          if (m_inlineObservedGraphics < front.timelines.graphics)
            return false;
        }

        if (front.timelines.transfer > m_inlineObservedTransfer) {
          uint64_t transfer = 0u;

          if (vk->vkGetSemaphoreCounterValue(vk->device(), m_semaphores.transfer, &transfer))
            return false;

          if (transfer > m_inlineObservedTransfer)
            m_inlineObservedTransfer = transfer;

          if (m_inlineObservedTransfer < front.timelines.transfer)
            return false;
        }
      }

      entry = std::move(front);
    }

    finishEntry(entry, submissionTimeout, wait);
    return true;
  }


  void DxvkSubmissionQueue::submitCmdLists() {
    env::setThreadName("dxvk-submit");

    while (!m_stopped.load()) {
      DxvkSubmitEntry entry;

      { std::unique_lock<dxvk::mutex> lock(m_mutex);

        m_appendCond.wait(lock, [this] {
          return m_stopped.load() || !m_submitQueue.empty();
        });

        if (m_stopped.load())
          return;

        entry = std::move(m_submitQueue.front());
      }

      VkResult status = executeEntry(entry);

      // On success, pass it on to the queue thread
      { std::unique_lock<dxvk::mutex> lock(m_mutex);

        if (forwardEntry(entry, status)) {
          m_finishQueue.push(std::move(entry));
        } else if (status != VK_ERROR_DEVICE_LOST) {
          m_device->waitForIdle();
        }

        m_submitQueue.pop();
        m_submitCond.notify_all();
      }

      // Good time to invoke allocator tasks now since we
      // expect this to get called somewhat periodically.
      m_device->m_objects.memoryManager().performTimedTasks();
    }
  }
  
  
  void DxvkSubmissionQueue::finishCmdLists() {
    env::setThreadName("dxvk-queue");

    while (!m_stopped.load()) {
      std::unique_lock<dxvk::mutex> lock(m_mutex);
      uint64_t submissionTimeout = m_submissionTimeout;

      if (m_finishQueue.empty()) {
        auto t0 = dxvk::high_resolution_clock::now();

        m_submitCond.wait(lock, [this] {
          return m_stopped.load() || !m_finishQueue.empty();
        });

        auto t1 = dxvk::high_resolution_clock::now();
        m_gpuIdle += std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
      }

      if (m_stopped.load())
        return;
      
      DxvkSubmitEntry entry = std::move(m_finishQueue.front());
      lock.unlock();

      finishEntry(entry, submissionTimeout, true);
    }
  }


  void DxvkSubmissionQueue::finishEntry(
          DxvkSubmitEntry&    entry,
          uint64_t            submissionTimeout,
          bool                waitSemaphores) {
    auto vk = m_device->vkd();
    bool waitSucceeded = false;

    if (entry.submit.cmdList != nullptr) {
      VkResult status = m_lastError.load();

      if (status != VK_ERROR_DEVICE_LOST) {
        if (waitSemaphores) {
          std::array<VkSemaphore, 2> semaphores = { m_semaphores.graphics, m_semaphores.transfer };
          std::array<uint64_t, 2> timelines = { entry.timelines.graphics, entry.timelines.transfer };

          VkSemaphoreWaitInfo waitInfo = { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
          waitInfo.semaphoreCount = semaphores.size();
          waitInfo.pSemaphores = semaphores.data();
          waitInfo.pValues = timelines.data();

          // Treat a timeout here as DEVICE_LOST. Sometimes we just don't get
          // DEVICE_LOST from the driver for some reason.
          status = vk->vkWaitSemaphores(vk->device(), &waitInfo, submissionTimeout);

          if (status == VK_SUCCESS) {
            waitSucceeded = true;
          } else if (status == VK_TIMEOUT) {
            Logger::err("DxvkSubmissionQueue: Timeout occured, GPU likely hung.");
            status = VK_ERROR_DEVICE_LOST;
          }
        } else {
          // finishInline(false) already observed both timelines complete
          status = VK_SUCCESS;
          waitSucceeded = true;
        }
      }

      if (status == VK_ERROR_DEVICE_LOST && m_checkpoints)
        m_checkpoints->printHangInfo();

      if (status != VK_SUCCESS) {
        m_lastError = status;

        // Inline mode retires on this thread; waiting for idle
        // here would recurse into the entry being retired.
        if (status != VK_ERROR_DEVICE_LOST && !m_inline)
          m_device->waitForIdle();
      }
    } else if (entry.present.presenter != nullptr) {
      // Signal the frame and then immediately destroy the reference.
      // This is necessary since the front-end may want to explicitly
      // destroy the presenter object. 
      entry.present.presenter->signalFrame(entry.present.frameId);
      entry.present.presenter = nullptr;
    }

    // Release resources and signal events, then immediately wake
    // up any thread that's currently waiting on a resource in
    // order to reduce delays as much as possible.
    if (entry.submit.cmdList != nullptr)
      entry.submit.cmdList->notifyObjects();

    { std::unique_lock<dxvk::mutex> lock(m_mutex);
      if (m_inline && waitSucceeded && entry.submit.cmdList != nullptr) {
        if (entry.timelines.graphics > m_inlineObservedGraphics)
          m_inlineObservedGraphics = entry.timelines.graphics;
        if (entry.timelines.transfer > m_inlineObservedTransfer)
          m_inlineObservedTransfer = entry.timelines.transfer;
      }

      m_finishQueue.pop();
      m_finishCond.notify_all();
    }

    // Free the command list and associated objects now
    if (entry.submit.cmdList != nullptr) {
      entry.submit.cmdList->reset();
      m_device->recycleCommandList(entry.submit.cmdList);
    }
  }

}
