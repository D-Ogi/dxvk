/* Changes for Nagi (amdgpu-wddm): Copyright (c) 2026 D-Ogi. PolyForm Noncommercial License 1.0.0, see NOTICE. */

#pragma once

#include <condition_variable>
#include <mutex>
#include <queue>

#include "../util/sync/sync_signal.h"

#include "../util/thread.h"

#include "dxvk_cmdlist.h"
#include "dxvk_presenter.h"

namespace dxvk {
  
  class DxvkDevice;
  class DxvkCheckpointBuffer;

  /**
   * \brief Queue submission info
   * 
   * Stores parameters used to submit
   * a command buffer to the device.
   */
  struct DxvkSubmitInfo {
    Rc<DxvkCommandList> cmdList;
  };
  
  
  /**
   * \brief Present info
   *
   * Stores parameters used to present
   * a swap chain image on the device.
   */
  struct DxvkPresentInfo {
    Rc<Presenter> presenter = nullptr;
    uint64_t frameId        = 0u;
    uint64_t latencyFrameId = 0u;
    small_vector<VkRectLayerKHR, 4u> rects;
  };


  /**
   * \brief Submission queue entry
   */
  struct DxvkSubmitEntry {
    uint64_t            timeline = 0u;
    DxvkSubmitInfo      submit;
    DxvkPresentInfo     present;
    DxvkTimelineSemaphoreValues timelines;
  };


  /**
   * \brief Submission queue
   */
  class DxvkSubmissionQueue {

  public:
    
    DxvkSubmissionQueue(
            DxvkDevice*         device,
      const DxvkQueueCallback&  callback);

    ~DxvkSubmissionQueue();

    /**
     * \brief Retrieves estimated GPU idle time
     *
     * This is a monotonically increasing counter
     * which can be evaluated periodically in order
     * to calculate the GPU load.
     * \returns Accumulated GPU idle time, in us
     */
    uint64_t gpuIdleTicks() const {
      return m_gpuIdle.load();
    }

    /**
     * \brief Retrieves last submission error
     * 
     * In case an error occured during asynchronous command
     * submission, it will be returned by this function.
     * \returns Last error from command submission
     */
    VkResult getLastError() const {
      return m_lastError.load();
    }
    
    /**
     * \brief Submits a command list asynchronously
     * 
     * Queues a command list for submission on the
     * dedicated submission thread. Use this to take
     * the submission overhead off the calling thread.
     * \param [in] submitInfo Submission parameters
     * \param [out] status Submission feedback
     */
    void submit(
            DxvkSubmitInfo      submitInfo,
            uint64_t            submissionId);
    
    /**
     * \brief Presents an image synchronously
     *
     * Waits for queued command lists to be submitted
     * and then presents the current swap chain image
     * of the presenter. May stall the calling thread.
     * \param [in] present Present parameters
     * \param [out] status Submission feedback
     */
    void present(
            DxvkPresentInfo     presentInfo);
    
    /**
     * \brief Synchronizes with one queue submission
     * 
     * Waits for the given submission to be performed.
     * \param [in] uint64_t submissionId
     */
    void synchronizeSubmission(uint64_t submissionId);
    
    /**
     * \brief Synchronizes with queue submissions
     * 
     * Waits for all pending command lists to be
     * submitted to the GPU before returning.
     */
    void synchronize();

    /**
     * \brief Synchronizes until a given condition becomes true
     *
     * Useful to wait for the GPU without busy-waiting.
     * \param [in] pred Predicate to check
     */
    template<typename Pred>
    void synchronizeUntil(const Pred& pred) {
      if (m_inline) {
        while (!pred() && finishInline(true))
          continue;
        return;
      }

      std::unique_lock<dxvk::mutex> lock(m_mutex);
      m_finishCond.wait(lock, pred);
    }

    /**
     * \brief Retires the oldest submission in inline mode
     *
     * Only used with inline execution, where no finish thread
     * exists. Waits for the oldest pending submission if \c wait
     * is set, otherwise only retires it if the GPU already
     * completed it.
     * \param [in] wait Whether to wait for the GPU
     * \returns \c true if a submission was retired
     */
    bool finishInline(bool wait);

    /**
     * \brief Performs end-of-frame maintenance in inline mode
     *
     * Runs allocator timed tasks and retires completed submissions
     * at frame boundaries instead of on every mid-frame flush.
     */
    void notifyFrameEnd();

    /**
     * \brief Waits for all submissions to complete
     */
    void waitForIdle();

    /**
     * \brief Locks device queue
     *
     * Locks the mutex that protects the Vulkan queue
     * that DXVK uses for command buffer submission.
     * This is needed when the app submits its own
     * command buffers to the queue.
     */
    void lockDeviceQueue();

    /**
     * \brief Unlocks device queue
     *
     * Unlocks the mutex that protects the Vulkan
     * queue used for command buffer submission.
     */
    void unlockDeviceQueue();

    /**
     * \brief Sets submission timeout used to detect GPU hangs
     *
     * \param [in] timeout Desired timeout, in nanoseconds.
     *    Pass -1 to disable timeout-based hang detection.
     */
    void setSubmissionTimeout(uint64_t timeout);
    
  private:

    DxvkDevice*                 m_device;
    DxvkCheckpointBuffer*       m_checkpoints = nullptr;
    DxvkQueueCallback           m_callback;
    bool                        m_inline = false;

    DxvkTimelineSemaphores      m_semaphores;
    DxvkTimelineSemaphoreValues m_timelines;

    std::atomic<VkResult>       m_lastError = { VK_SUCCESS };
    
    std::atomic<bool>           m_stopped = { false };
    std::atomic<uint64_t>       m_gpuIdle = { 0ull };

    dxvk::mutex                 m_mutex;
    dxvk::mutex                 m_mutexQueue;
    
    dxvk::condition_variable    m_appendCond;
    dxvk::condition_variable    m_submitCond;
    dxvk::condition_variable    m_finishCond;

    std::queue<DxvkSubmitEntry> m_submitQueue;
    std::queue<DxvkSubmitEntry> m_finishQueue;

    dxvk::thread                m_submitThread;
    dxvk::thread                m_finishThread;

    sync::Fence                 m_submitTimeline;

    uint64_t                    m_submissionTimeout = 5'000'000'000ull;

    uint64_t                    m_inlineObservedGraphics = 0ull;
    uint64_t                    m_inlineObservedTransfer = 0ull;
    uint32_t                    m_inlineSubmitCount = 0u;

    void submitCmdLists();

    void finishCmdLists();

    VkResult executeEntry(
            DxvkSubmitEntry&    entry);

    bool forwardEntry(
            DxvkSubmitEntry&    entry,
            VkResult            status);

    void finishEntry(
            DxvkSubmitEntry&    entry,
            uint64_t            submissionTimeout,
            bool                waitSemaphores);

    void submitInline(
            DxvkSubmitEntry&&   entry);
    
  };
  
}
