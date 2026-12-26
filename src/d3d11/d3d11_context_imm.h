#pragma once

#include <exception>

#include "../util/util_time.h"

#include "../util/sync/sync_signal.h"

#include "d3d11_context.h"
#include "d3d11_state_object.h"
#include "d3d11_video.h"

namespace dxvk {

  class D3D11Buffer;
  class D3D11CommonTexture;

  namespace hud {
    class Hud;
  }

  class D3D11ImmediateContext : public D3D11CommonContext<D3D11ImmediateContext> {
    friend class D3D11CommonContext<D3D11ImmediateContext>;
    friend class D3D11SwapChain;
    friend class D3D11VideoContext;
    friend class D3D11DXGIKeyedMutex;
  public:
    
    D3D11ImmediateContext(
            D3D11Device*    pParent,
      const Rc<DxvkDevice>& Device);
    ~D3D11ImmediateContext();
    
    HRESULT STDMETHODCALLTYPE QueryInterface(
            REFIID  riid,
            void**  ppvObject);

    HRESULT STDMETHODCALLTYPE GetData(
            ID3D11Asynchronous*         pAsync,
            void*                       pData,
            UINT                        DataSize,
            UINT                        GetDataFlags);
    
    void STDMETHODCALLTYPE Begin(
            ID3D11Asynchronous*         pAsync);
    
    void STDMETHODCALLTYPE End(
            ID3D11Asynchronous*         pAsync);
    
    void STDMETHODCALLTYPE Flush();
    
    void STDMETHODCALLTYPE Flush1(
            D3D11_CONTEXT_TYPE          ContextType,
            HANDLE                      hEvent);

    HRESULT STDMETHODCALLTYPE Signal(
            ID3D11Fence*                pFence,
            UINT64                      Value);
    
    HRESULT STDMETHODCALLTYPE Wait(
            ID3D11Fence*                pFence,
            UINT64                      Value);

    void STDMETHODCALLTYPE ExecuteCommandList(
            ID3D11CommandList*  pCommandList,
            BOOL                RestoreContextState);
    
    HRESULT STDMETHODCALLTYPE FinishCommandList(
            BOOL                RestoreDeferredContextState,
            ID3D11CommandList   **ppCommandList);
    
    HRESULT STDMETHODCALLTYPE Map(
            ID3D11Resource*             pResource,
            UINT                        Subresource,
            D3D11_MAP                   MapType,
            UINT                        MapFlags,
            D3D11_MAPPED_SUBRESOURCE*   pMappedResource);
    
    void STDMETHODCALLTYPE Unmap(
            ID3D11Resource*             pResource,
            UINT                        Subresource);
            
    void STDMETHODCALLTYPE SwapDeviceContextState(
            ID3DDeviceContextState*           pState,
            ID3DDeviceContextState**          ppPreviousState);

    void Acquire11on12Resource(
            ID3D11Resource*             pResource,
            VkImageLayout               SrcLayout);

    void Release11on12Resource(
            ID3D11Resource*             pResource,
            VkImageLayout               DstLayout);

    void SynchronizeCsThread(
            uint64_t                          SequenceNumber);

    void ExecuteFlush(
            GpuFlushType                FlushType,
            HANDLE                      hEvent,
            BOOL                        Synchronize);

    D3D10Multithread& GetMultithread() {
        return m_multithread;
    }

    D3D10DeviceLock LockContext() {
      return m_multithread.AcquireLock();
    }

    /**
     * \brief Number of flushes that submitted work
     *
     * Grows with every flush of the immediate context that submits
     * commands. Any thread may read it. d2d1.dll reads it through
     * ID2DPrivateInfo to see whether the context was flushed (BD-241).
     * \returns The submission ID of the last flush
     */
    uint64_t GetFlushCount() const {
      return m_flushCount.load(std::memory_order_acquire);
    }

    void InjectCsChunk(
            DxvkCsQueue                 Queue,
            DxvkCsChunkRef&&            Chunk,
            bool                        Synchronize);

    template<typename Fn>
    void InjectCs(
            DxvkCsQueue                 Queue,
            Fn&&                        Command) {
      auto chunk = AllocCsChunk();
      chunk->push(std::move(Command));

      InjectCsChunk(Queue, std::move(chunk), false);
    }

    /**
     * \brief Ends the frame and submits all recorded work
     *
     * Used by a user-mode driver engine (amdgpu_wddm_dxvk) before the
     * runtime presents a surface. With inline execution, the
     * submission has happened when this returns.
     */
    void EndFrameAndFlush();

    /**
     * \brief Waits for or checks GPU use of a resource
     *
     * Used by a user-mode driver engine (amdgpu_wddm_dxvk). Flushes
     * pending work that uses the resource if it has to wait.
     * \param [in] Resource DXVK resource
     * \param [in] DoNotWait Only check, never wait
     * \returns \c true if the resource is idle
     */
    bool WaitForResourceIdle(
      const DxvkPagedResource&          Resource,
            bool                        DoNotWait);

    /**
     * \brief Rotates the storage of images
     *
     * Used by a user-mode driver engine (amdgpu_wddm_dxvk) for DXGI
     * RotateResourceIdentities, in command order: image i takes
     * the storage of image i + 1, the last one that of the first.
     * \param [in] pImages Images, all with the same properties
     * \param [in] Count Number of images, at least 2
     */
    void RotateImageStorage(
      const Rc<DxvkImage>*              pImages,
            size_t                      Count);

    /**
     * \brief bc250 (BD-309): starts images again whose content the OS discarded
     *
     * Used by a user-mode driver engine (amdgpu_wddm_dxvk) after a reclaim
     * that reported the content discarded: in command order, each image
     * leaves the undefined layout, so its metadata is valid again, and
     * reads zero (DxvkContext::initImage).
     */
    void InitDiscardedImages(
      const Rc<DxvkImage>*              pImages,
            size_t                      Count);

    /**
     * \brief Blits one image view onto another
     *
     * Used by a user-mode driver engine (amdgpu_wddm_dxvk) for DXGI Blt:
     * DxvkContext::blitImageView stretches, converts formats,
     * resolves and mirrors as the offsets and views require.
     * \param [in] DstView Destination view
     * \param [in] pDstOffsets Two destination corners
     * \param [in] SrcView Source view
     * \param [in] pSrcOffsets Two source corners
     * \param [in] Filter Filter for stretching
     */
    void BlitImageView(
      const Rc<DxvkImageView>&          DstView,
      const VkOffset3D*                 pDstOffsets,
      const Rc<DxvkImageView>&          SrcView,
      const VkOffset3D*                 pSrcOffsets,
            VkFilter                    Filter);

    /**
     * \brief Draws the HUD into an image that is about to be presented
     *
     * Used by a user-mode driver engine (amdgpu_wddm_dxvk), which has
     * no DXVK swap chain: the system DXGI presents the image itself.
     * Updates the HUD once and draws it over the image content, in
     * command order. Does nothing if the subresources of the view
     * are not all in one layout.
     * \param [in] Hud The HUD
     * \param [in] DstView Color attachment view of the image
     */
    void RenderHud(
      const Rc<hud::Hud>&               Hud,
      const Rc<DxvkImageView>&          DstView);

  private:

    DxvkCsThread            m_csThread;
    uint64_t                m_csSeqNum = 0ull;

    bool                    m_inlineExecution = false;
    bool                    m_inlineFlushPending = false;
    size_t                  m_inlineCmdBytes = 0u;
    const std::atomic<bool>* m_initHasPending = nullptr;

    uint32_t                m_mappedImageCount = 0u;

    Rc<sync::CallbackFence> m_submissionFence;
    uint64_t                m_submissionId = 0ull;
    std::atomic<uint64_t>   m_flushCount = { 0ull };

    uint64_t                m_flushSeqNum = 0ull;
    GpuFlushTracker         m_flushTracker;

    Rc<sync::Fence>         m_stagingBufferFence;

    VkDeviceSize            m_discardMemoryCounter = 0u;
    VkDeviceSize            m_discardMemoryOnFlush = 0u;

    D3D10Multithread        m_multithread;
    D3D11VideoContext       m_videoContext;

    Com<D3D11DeviceContextState, false> m_stateObject;

    D3DDestructionNotifier  m_destructionNotifier;

    std::string             m_flushReason;

    bool                    m_hasPendingUnresolvedPass = false;

    HRESULT MapBuffer(
            D3D11Buffer*                pResource,
            D3D11_MAP                   MapType,
            UINT                        MapFlags,
            D3D11_MAPPED_SUBRESOURCE*   pMappedResource);
    
    HRESULT MapImage(
            D3D11CommonTexture*         pResource,
            UINT                        Subresource,
            D3D11_MAP                   MapType,
            UINT                        MapFlags,
            D3D11_MAPPED_SUBRESOURCE*   pMappedResource);
    
    void UnmapImage(
            D3D11CommonTexture*         pResource,
            UINT                        Subresource);
    
    void ReadbackImageBuffer(
            D3D11CommonTexture*         pResource,
            UINT                        Subresource);

    void UpdateDirtyImageRegion(
            D3D11CommonTexture*         pResource,
            UINT                        Subresource,
      const D3D11_COMMON_TEXTURE_REGION* pRegion);

    void UpdateMappedBuffer(
            D3D11Buffer*                pDstBuffer,
            UINT                        Offset,
            UINT                        Length,
      const void*                       pSrcData,
            UINT                        CopyFlags);

    void SynchronizeDevice();

    bool EvaluatePredicate(
            D3D11Query*                 pPredicate,
            BOOL                        Value);

    void EndFrame();
    
    bool WaitForResource(
      const DxvkPagedResource&          Resource,
            uint64_t                    SequenceNumber,
            D3D11_MAP                   MapType,
            UINT                        MapFlags);
    
    void EmitCsChunk(DxvkCsChunkRef&& chunk);

    void FlushPendingInitCommands();

    bool CanEmitCsInline() const {
      return m_inlineExecution;
    }

    bool IsInlineLockedByCurrentThread() const {
      return m_csThread.isInlineLockedByCurrentThread();
    }

    void MarkInlineFlushPending() {
      m_inlineFlushPending = true;
    }

    class InlineBatchGuard {
    public:
      explicit InlineBatchGuard(D3D11ImmediateContext* ctx)
      : m_ctx(ctx->CanEmitCsInline() ? ctx : nullptr) {
        if (m_ctx != nullptr) {
          m_wasLocked = m_ctx->m_csThread.isInlineLockedByCurrentThread();

          if (!m_wasLocked) {
            if (unlikely(!m_ctx->m_csChunk->empty()))
              m_ctx->FlushCsChunk();

            if (unlikely(m_ctx->m_initHasPending->load(std::memory_order_acquire)))
              m_ctx->FlushPendingInitCommands();
          }

          m_ctx->m_csThread.lockInline();
        }
      }

      ~InlineBatchGuard() {
        if (m_ctx != nullptr) {
          m_ctx->m_csThread.unlockInline();

          if (!m_wasLocked && unlikely(m_ctx->m_inlineFlushPending)) {
            m_ctx->m_inlineFlushPending = false;

            if (likely(std::uncaught_exceptions() == 0))
              m_ctx->ConsiderFlush(GpuFlushType::ImplicitWeakHint);
          }
        }
      }

      InlineBatchGuard             (const InlineBatchGuard&) = delete;
      InlineBatchGuard& operator = (const InlineBatchGuard&) = delete;

    private:
      D3D11ImmediateContext* m_ctx;
      bool                   m_wasLocked = false;
    };

    template<bool AllowFlush, typename Cmd>
    bool TryEmitCsInline(size_t cmdSize, Cmd&& command) {
      if (unlikely(!m_csChunk->empty()))
        FlushCsChunk();

      bool lockedBySelf = m_csThread.isInlineLockedByCurrentThread();

      if (!lockedBySelf && unlikely(m_initHasPending->load(std::memory_order_acquire)))
        FlushPendingInitCommands();

      bool advanceSeq = (m_inlineCmdBytes == 0u);
      uint64_t newSeq = 0u;

      if (unlikely(!m_csThread.executeInlineDirect(command, advanceSeq, newSeq)))
        return false;

      if (unlikely(advanceSeq))
        m_csSeqNum = newSeq;

      m_inlineCmdBytes += cmdSize;

      if (unlikely(m_inlineCmdBytes >= DxvkCsChunkSize)) {
        m_inlineCmdBytes = 0u;

        if constexpr (AllowFlush) {
          if (unlikely(lockedBySelf))
            m_inlineFlushPending = true;
          else
            ConsiderFlush(GpuFlushType::ImplicitWeakHint);
        }
      }

      return true;
    }

    void TrackTextureSequenceNumber(
            D3D11CommonTexture*         pResource,
            UINT                        Subresource);

    void TrackBufferSequenceNumber(
            D3D11Buffer*                pResource);

    uint64_t GetCurrentSequenceNumber();

    uint64_t GetPendingCsChunks();

    void ApplyDirtyNullBindings();

    void ConsiderFlush(
            GpuFlushType                FlushType);

    void ThrottleAllocation();

    void ThrottleDiscard(
            VkDeviceSize                Size);

    void NotifyRenderPassBoundary(
            bool                        IsMultisampled);

    void NotifyResolve();

    void RequestFlush(
            D3D11_CONTEXT_TYPE          ContextType,
            HANDLE                      hEvent);

    DxvkStagingBufferStats GetStagingMemoryStatistics();

    static GpuFlushType GetMaxFlushType(
            D3D11Device*    pParent,
      const Rc<DxvkDevice>& Device);

  };
  
}
