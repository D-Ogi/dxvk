/* Changes for Nagi (amdgpu-wddm): Copyright (c) 2026 D-Ogi. PolyForm Noncommercial License 1.0.0, see NOTICE. */

#pragma once

#include "d3d11_context.h"

namespace dxvk {
  
  using D3D11ChunkDispatchFn = uint64_t (*)(
          void*                 pContext,
    const DxvkCsChunkRef&       Chunk,
          uint64_t              Cost,
          GpuFlushType          FlushType);

  class D3D11CommandList : public D3D11DeviceChild<ID3D11CommandList> {
    
  public:
    
    D3D11CommandList(
            D3D11Device*  pDevice,
            UINT          ContextFlags);
    
    ~D3D11CommandList();
    
    HRESULT STDMETHODCALLTYPE QueryInterface(
            REFIID  riid,
            void**  ppvObject) final;
    
    UINT STDMETHODCALLTYPE GetContextFlags() final;
    
    void AddQuery(
            D3D11Query*         pQuery);
    
    uint64_t AddChunk(
            DxvkCsChunkRef&&    Chunk,
            uint64_t            Cost);

    uint64_t AddCommandList(
            D3D11CommandList*   pCommandList);

    void EmitToCsThread(
            D3D11ChunkDispatchFn  DispatchFn,
            void*                 pContext);

    void TrackResourceUsage(
            ID3D11Resource*     pResource,
            D3D11_RESOURCE_DIMENSION ResourceType,
            UINT                Subresource,
            uint64_t            ChunkId);

    void AddResourceMinLod(
            ID3D11Resource*     pResource,
            D3D11_RESOURCE_DIMENSION ResourceType,
            float               MinLod);

  private:

    struct ChunkEntry {
      ChunkEntry() = default;
      ChunkEntry(DxvkCsChunkRef&& c, uint64_t v)
      : chunk(std::move(c)), cost(v) { }
      DxvkCsChunkRef chunk = { };
      uint64_t cost = 0u;
    };

    struct TrackedResource {
      D3D11ResourceRef  ref;
      uint64_t          chunkId;
    };

    struct ResourceMinLodEntry {
      D3D11ResourceRef  ref;
      float             minLod = 0.0f;
    };

    UINT m_contextFlags = 0u;

    std::vector<ChunkEntry>             m_chunks;
    std::vector<Com<D3D11Query, false>> m_queries;
    std::vector<TrackedResource>        m_resources;
    std::vector<ResourceMinLodEntry>    m_minLods;

    D3DDestructionNotifier              m_destructionNotifier;

    void TrackResourceSequenceNumber(
      const D3D11ResourceRef&   Resource,
            uint64_t            Seq);

    void ApplyResourceMinLod(
      const D3D11ResourceRef&   Resource,
            float               MinLod);
    
  };
  
}
