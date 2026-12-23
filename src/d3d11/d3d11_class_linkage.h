/* Changes for Nagi (amdgpu-wddm): Copyright (c) 2026 D-Ogi. PolyForm Noncommercial License 1.0.0, see NOTICE. */

#pragma once

#include <mutex>
#include <unordered_map>

#include "../dxvk/dxvk_hash.h"

#include "../util/thread.h"
#include "../util/util_small_vector.h"

#include "d3d11_device_child.h"
#include "d3d11_util.h"

namespace dxvk {

  class D3D11Device;
  class D3D11ClassLinkage;
  class D3D11ClassInstance;

  struct D3D11ClassTypeInfo {
    uint32_t CbvStride = 0u;
    uint32_t SrvCount = 0u;
    uint32_t SamplerCount = 0u;
  };


  struct D3D11InterfaceType {
    uint32_t typeId = 0u;
    uint32_t functionTable = 0u;
  };


  struct D3D11InterfaceSlot {
    small_vector<D3D11InterfaceType, 16> types;
  };


  /**
   * \brief Resolved data of one interface slot
   *
   * What D3D11DDIARG_POINTERDATA holds, one field per member. The DDI path of
   * a driver on top of this engine gets these values from the runtime, which
   * has already resolved the class instances, so this is the whole input of an
   * interface slot together with its function table identifier.
   */
  struct D3D11PointerData {
    uint32_t cbOffset = 0u;
    uint32_t cbId = 0u;
    uint32_t baseSampler = 0u;
    uint32_t baseTexture = 0u;
  };


  struct D3D11InstanceData {
    /* dxbc_spv::dxbc::InstanceData::DefaultFunctionTable. Repeated here so that
     * this header stays free of the dxbc-spirv includes; a static assertion in
     * d3d11_class_linkage.cpp keeps the two in step. */
    constexpr static uint32_t DefaultFunctionTable = ~0u;

    uint32_t data = 0u;
    uint32_t functionTable = DefaultFunctionTable;
  };


  /** Packs resolved interface slot data the way the shader reads it. The field
   *  order of the packed dword is the one of dxbc_spv::dxbc::InstanceData, not
   *  the one of D3D11DDIARG_POINTERDATA, so each field is placed on its own.
   *  The values are passed through unchanged. */
  D3D11InstanceData EncodeInstanceData(
          uint32_t                    FunctionTable,
    const D3D11PointerData&           PointerData);


  /** Marks the whole shader model 5.0 binding range of one stage as used. A
   *  shader that calls through an interface reads its constant buffers, shader
   *  resources and samplers with an index it computes at run time, and declares
   *  none of them, so a mask built from the declarations alone would filter out
   *  every slot the application binds for them. */
  void SetInterfaceBindingMask(
          D3D11BindingMask&           Mask);


  class D3D11InterfaceInfo {

  public:

    D3D11InterfaceInfo();

    ~D3D11InterfaceInfo();

    D3D11InstanceData EncodeInstanceData(
            uint32_t                    SlotId,
            D3D11ClassInstance*         pInstance) const;

    void AddType(
            uint32_t                    TypeId,
      const char*                       pTypeName);

    void AddSlotInfo(
            uint32_t                    FirstSlot,
            uint32_t                    SlotCount,
            uint32_t                    TypeId,
            uint32_t                    FunctionTable);

    const char* GetTypeName(
            uint32_t                    TypeId);

  private:

    std::vector<std::string>        m_typeNames;
    std::vector<D3D11InterfaceSlot> m_interfaceSlots;

  };

  
  class D3D11ClassInstance : public D3D11DeviceObject<ID3D11ClassInstance> {

  public:

    D3D11ClassInstance(
            D3D11Device*                pDevice,
            D3D11ClassLinkage*          pLinkage,
      const D3D11_CLASS_INSTANCE_DESC*  pDesc,
      const char*                       pInstanceName,
      const char*                       pTypeName,
      const D3D11ClassTypeInfo*         pTypeInfo);

    ~D3D11ClassInstance();

    ULONG STDMETHODCALLTYPE AddRef();

    ULONG STDMETHODCALLTYPE Release();

    HRESULT STDMETHODCALLTYPE QueryInterface(
            REFIID                  riid,
            void**                  ppvObject);

    void STDMETHODCALLTYPE GetClassLinkage(
            ID3D11ClassLinkage**    ppLinkage);

    void STDMETHODCALLTYPE GetDesc(
            D3D11_CLASS_INSTANCE_DESC* pDesc);

    void STDMETHODCALLTYPE GetInstanceName(
            LPSTR                   pInstanceName,
            SIZE_T*                 pBufferLength);

    void STDMETHODCALLTYPE GetTypeName(
            LPSTR                   pTypeName,
            SIZE_T*                 pBufferLength);

    bool MatchesTypeName(
      const char*                   pName) const;

    void AddRefPrivate();

    void ReleasePrivate();

    D3D11InstanceData EncodeInstanceData(uint32_t Ft) const;

  private:

    std::atomic<uint32_t> m_refCount = { 0u };
    std::atomic<uint32_t> m_refPrivate = { 0u };

    D3D11ClassLinkage* m_linkage = nullptr;
    D3DDestructionNotifier m_destructionNotifier;

    D3D11_CLASS_INSTANCE_DESC m_desc = { };
    D3D11ClassTypeInfo m_type = { };

    std::string m_instanceName;
    std::string m_typeName;

    void ReturnName(
            LPSTR                   pName,
            SIZE_T*                 pLength,
      const std::string&            SrcName);

  };


  class D3D11ClassLinkage : public D3D11DeviceChild<ID3D11ClassLinkage> {
    struct TypeInfo {
      uint32_t typeId = 0u;
      uint32_t cbvStride = 0u;
      uint32_t srvCount = 0u;
      uint32_t samplerCount = 0u;
    };

    struct InstanceInfo {
      std::string typeName;
      TypeInfo typeInfo = { };
      D3D11_CLASS_INSTANCE_DESC desc = { };
    };
  public:
    
    D3D11ClassLinkage(
            D3D11Device*                pDevice);
    
    ~D3D11ClassLinkage();
    
    HRESULT STDMETHODCALLTYPE QueryInterface(
            REFIID  riid,
            void**  ppvObject) final;
    
    HRESULT STDMETHODCALLTYPE CreateClassInstance(
            LPCSTR              pTypeName,
            UINT                ConstantBufferOffset,
            UINT                ConstantVectorOffset,
            UINT                TextureOffset,
            UINT                SamplerOffset,
            ID3D11ClassInstance **ppInstance);
    
    HRESULT STDMETHODCALLTYPE GetClassInstance(
            LPCSTR              pInstanceName,
            UINT                InstanceIndex,
            ID3D11ClassInstance **ppInstance);

    TypeInfo AddType(
            LPCSTR              pTypeName,
            UINT                CbvStride,
            UINT                SrvCount,
            UINT                SamplerCount);

    void AddInstance(
      const D3D11_CLASS_INSTANCE_DESC* pDesc,
            LPCSTR              pTypeName,
            LPCSTR              pInstanceName);

  private:

    D3DDestructionNotifier m_destructionNotifier;

    dxvk::mutex m_mutex;

    std::unordered_map<std::string, InstanceInfo> m_instances;
    std::unordered_map<std::string, TypeInfo> m_types;

  };
  
}
