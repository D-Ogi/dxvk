// Parts of this file come from DXVK, src/d3d11/d3d11_device.cpp and src/d3d11/d3d11_interop.cpp,
// which carry no notice of their own: DXVK states the zlib licence once, in LICENSE.
// Copyright (c) 2026 D-Ogi
// SPDX-License-Identifier: Zlib AND PolyForm-Noncommercial-1.0.0

#include "ddi_device.h"

#include "../d3d11/d3d11_buffer.h"
#include "../d3d11/d3d11_input_layout.h"
#include "../d3d11/d3d11_texture.h"

#include <algorithm>
#include <atomic>

namespace dxvk::ddi {

  ShellLogSink::ShellLogSink(const BC250_DXVK_SHELL_SERVICES& Services)
  : m_shell(Services.Shell), m_log(Services.Log) {
    Logger::addSink({ this, &ShellLogSink::Emit });
  }


  ShellLogSink::~ShellLogSink() {
    Logger::removeSink(this);
  }


  void ShellLogSink::Emit(void* context, LogLevel level, const char* line) {
    auto sink = static_cast<ShellLogSink*>(context);

    // ABI levels: 1 error, 2 warning, 3 info, 4 debug
    UINT32 abiLevel = 4u;

    switch (level) {
      case LogLevel::Error: abiLevel = 1u; break;
      case LogLevel::Warn:  abiLevel = 2u; break;
      case LogLevel::Info:  abiLevel = 3u; break;
      default: break;
    }

    sink->m_log(sink->m_shell, abiLevel, line);
  }


  Bc250DxvkDevice::Bc250DxvkDevice(
          D3D11DXGIDevice*                  pContainer,
    const BC250_DXVK_SHELL_SERVICES&        Services,
          std::unique_ptr<ShellLogSink>&&   LogSink)
  : m_container(pContainer), m_services(Services), m_logSink(std::move(LogSink)),
    m_memoryReporter(std::make_unique<MemoryReporter>(Services)) {
    Com<ID3D11Device5> device;
    m_container->QueryInterface(__uuidof(ID3D11Device5), reinterpret_cast<void**>(&device));

    m_device     = static_cast<D3D11Device*>(device.ptr());
    m_context    = m_device->GetContext();
    m_dxvkDevice = m_device->GetDXVKDevice();
    m_memoryReporter->SetMemoryFreeState(m_dxvkDevice->memoryFreeState());
    m_device->SetMemoryReportingFlag(m_memoryReporter->EnabledFlag());

    // The HUD a DXVK swap chain would draw (DXVK_HUD, else dxvk.hud). The system DXGI owns the swap chain
    // here, so SubmitForPresent draws it into the presented surface. The shell sets dxvk.hud through
    // DXVK_CONFIG for its per-application PerformanceOverlay setting.
    Rc<hud::Hud> hud = hud::Hud::createHud(m_dxvkDevice);

    if (hud != nullptr && !hud->empty()) {
      hud->addItem<hud::HudClientApiItem>("api", 1, "D3D11");
      m_hud = std::move(hud);

      Logger::info(str::format("amdgpu_wddm_dxvk: HUD on (", m_dxvkDevice->config().hud, ")"));
    }
  }


  Bc250DxvkDevice::~Bc250DxvkDevice() {

  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::QueryInterface(
          REFIID                            riid,
          void**                            ppvObject) {
    if (!ppvObject)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown)
     || riid == __uuidof(IBc250DxvkDevice)
     || riid == __uuidof(IBc250DxvkDevice1)
     || riid == __uuidof(IBc250DxvkDevice2)
     || riid == __uuidof(IBc250DxvkDevice3)
     || riid == __uuidof(IBc250DxvkDevice4)
     || riid == __uuidof(IBc250DxvkDevice5)
     || riid == __uuidof(IBc250DxvkDevice6)
     || riid == __uuidof(IBc250DxvkDevice7)
     || riid == __uuidof(IBc250DxvkDevice8)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    return E_NOINTERFACE;
  }


  ULONG STDMETHODCALLTYPE Bc250DxvkDevice::Release() {
    uint32_t refCount = --m_refCount;

    if (refCount)
      return refCount;

    // Final release (E4). Submit and drain everything, then drop the D3D11 device. If the shell
    // still holds D3D11 objects, the device survives this call; report that instead of 0 so the
    // shell keeps the VkDevice alive.
    ULONG leaked = 0u;

    try {
      m_context->Flush();
      m_dxvkDevice->waitForIdle();
    } catch (const DxvkError& e) {
      Logger::err(str::format("amdgpu_wddm_dxvk: final release: ", e.message()));
    }

    // The HUD holds Vulkan objects of the device: they go while the shell's VkDevice still exists
    if (m_hud != nullptr) {
      Logger::info(str::format("amdgpu_wddm_dxvk: HUD drawn into ", m_hudFrames, " presented surfaces"));
      m_hud = nullptr;
    }

    LogShaderStats();
    LogMemoryStats();

    // The reporter's references to DXVK objects go while the DXVK device still exists (1.8). The reporter
    // itself stays until the destructor, for a SetMemoryReporting or ReportMemory on another thread.
    m_memoryReporter->Clear();

    m_device  = nullptr;
    m_context = nullptr;
    m_dxvkDevice = nullptr;

    // With the device go its translation workers and, with the last device, the shader cache's writer
    // (both joined here, E2): no engine thread outlives the last device.
    D3D11DXGIDevice* container = m_container.ref();
    m_container = nullptr;
    leaked = container->Release();

    if (leaked)
      Logger::err(str::format("amdgpu_wddm_dxvk: D3D11 device still has ", leaked, " references at final release"));

    // Their last lines, while the shell's Log service is still there: it may go away with its device
    Logger::flushDeferred();
    m_logSink = nullptr;

    ReleasePrivate();
    return leaked;
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::GetD3D11Device(
          REFIID                            riid,
          void**                            ppDevice) {
    if (!ppDevice)
      return E_POINTER;

    *ppDevice = nullptr;
    return m_device->QueryInterface(riid, ppDevice);
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::GetImmediateContext(
          REFIID                            riid,
          void**                            ppContext) {
    if (!ppContext)
      return E_POINTER;

    *ppContext = nullptr;
    return m_context->QueryInterface(riid, ppContext);
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::CreateShader(
    const BC250_DXVK_SHADER_DESC*           pDesc,
          REFIID                            riid,
          void**                            ppShader) {
    if (!pDesc || pDesc->Size < sizeof(*pDesc) || !ppShader)
      return E_INVALIDARG;

    *ppShader = nullptr;

    // Lines of the translation workers; and, unless a frame would wait for it (CompileLibrariesOnCreate),
    // the pipeline libraries of shaders they translated since the last call, compiled while the application
    // creates shaders rather than at its first draw with them (DxvkPipelineWorkers::compileDeferred). The
    // new shader's translation goes to a worker. With dxvk.compilePipelinesOnWorkers, the workers also
    // compile the libraries, outside the runtime's device lock (BD-216), and only those that failed on a
    // worker are queued here.
    Logger::flushDeferred();

    if (CompileLibrariesOnCreate())
      CompileDeferred(DxvkDeferredScope::Libraries);

    uint32_t programType = GetProgramType(pDesc->Code);

    // Stream output always arrives as a geometry shader request. Without a geometry program the runtime
    // passes no code or the vertex or domain program's code; DXVK makes a pass-through geometry shader of
    // either (BuildShaderContainer supplies a program for the first).
    if (pDesc->StreamOutput) {
      if (pDesc->Code && programType != 1u && programType != 2u && programType != 4u)
        return E_INVALIDARG;

      programType = 2u;
    }

    std::vector<uint8_t> container;
    std::vector<D3D11_SO_DECLARATION_ENTRY> soEntries;
    std::vector<std::string> soNames;

    HRESULT hr = BuildShaderContainer(pDesc, &container, &soEntries, &soNames);

    if (FAILED(hr))
      return hr;

    const void* code = container.data();
    SIZE_T size = container.size();

    Com<ID3D11DeviceChild> shader;

    switch (programType) {
      case 0u: {
        Com<ID3D11PixelShader> ps;
        hr = m_device->CreatePixelShader(code, size, nullptr, &ps);
        shader = ps.ptr();
      } break;

      case 1u: {
        Com<ID3D11VertexShader> vs;
        hr = m_device->CreateVertexShader(code, size, nullptr, &vs);
        shader = vs.ptr();
      } break;

      case 2u: {
        Com<ID3D11GeometryShader> gs;

        if (pDesc->StreamOutput) {
          const BC250_DXVK_STREAM_OUTPUT& so = *pDesc->StreamOutput;
          hr = m_device->CreateGeometryShaderWithStreamOutput(code, size,
            soEntries.data(), UINT(soEntries.size()), so.BufferStrides, so.NumStrides,
            so.RasterizedStream, nullptr, &gs);
        } else {
          hr = m_device->CreateGeometryShader(code, size, nullptr, &gs);
        }

        shader = gs.ptr();
      } break;

      case 3u: {
        Com<ID3D11HullShader> hs;
        hr = m_device->CreateHullShader(code, size, nullptr, &hs);
        shader = hs.ptr();
      } break;

      case 4u: {
        Com<ID3D11DomainShader> ds;
        hr = m_device->CreateDomainShader(code, size, nullptr, &ds);
        shader = ds.ptr();
      } break;

      case 5u: {
        Com<ID3D11ComputeShader> cs;
        hr = m_device->CreateComputeShader(code, size, nullptr, &cs);
        shader = cs.ptr();
      } break;

      default:
        return E_INVALIDARG;
    }

    if (FAILED(hr))
      return hr;

    return shader->QueryInterface(riid, ppShader);
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::CreateInputLayout(
    const BC250_DXVK_INPUT_LAYOUT*          pLayout,
          ID3D11InputLayout**               ppInputLayout) {
    if (!pLayout || !ppInputLayout
     || pLayout->NumAttributes > MaxNumVertexAttributes
     || pLayout->NumBindings > MaxNumVertexBindings)
      return E_INVALIDARG;

    *ppInputLayout = nullptr;

    std::array<DxvkVertexAttribute, MaxNumVertexAttributes> attributes = { };
    std::array<DxvkVertexBinding, MaxNumVertexBindings> bindings = { };

    for (uint32_t i = 0u; i < pLayout->NumAttributes; i++) {
      const auto& a = pLayout->Attributes[i];
      attributes[i] = { a.Location, a.Binding, a.Format, a.Offset };
    }

    for (uint32_t i = 0u; i < pLayout->NumBindings; i++) {
      const auto& b = pLayout->Bindings[i];
      bindings[i] = { b.Binding, b.Extent, b.InputRate, b.Divisor };
    }

    try {
      *ppInputLayout = ref(new D3D11InputLayout(m_device,
        pLayout->NumAttributes, attributes.data(),
        pLayout->NumBindings, bindings.data()));
      return S_OK;
    } catch (const DxvkError& e) {
      Logger::err(e.message());
      return GetErrorResult(e, E_INVALIDARG);
    }
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::GetVertexFormat(
          DXGI_FORMAT                       Format,
          VkFormat*                         pVkFormat,
          UINT*                             pElementSize) {
    if (!pVkFormat || !pElementSize)
      return E_INVALIDARG;

    VkFormat format = m_device->LookupFormat(Format, DXGI_VK_FORMAT_MODE_COLOR).Format;

    if (format == VK_FORMAT_UNDEFINED)
      return E_INVALIDARG;

    const DxvkFormatInfo* info = lookupFormatInfo(format);

    if (!info || !(info->aspectMask & VK_IMAGE_ASPECT_COLOR_BIT))
      return E_INVALIDARG;

    // A vertex format: the device reads it from vertex buffers, and it fits the 7-bit format field of
    // DXVK's packed attribute state (DxvkIlAttribute).
    if (!(m_dxvkDevice->getFormatFeatures(format).buffer & VK_FORMAT_FEATURE_2_VERTEX_BUFFER_BIT)
     || uint32_t(format) >= (1u << 7))
      return E_INVALIDARG;

    *pVkFormat = format;
    *pElementSize = UINT(info->elementSize);
    return S_OK;
  }


  // Sharing belongs to the shell's runtime allocations; given to DXVK, these flags would export Vulkan memory.
  constexpr UINT ShellSharingFlags = D3D11_RESOURCE_MISC_SHARED
                                   | D3D11_RESOURCE_MISC_SHARED_NTHANDLE
                                   | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;


  // A wrapped image uses imported DEVICE_LOCAL memory. DEFAULT textures with valid CPUAccessFlags
  // use D3D11_COMMON_TEXTURE_MAP_MODE_BUFFER (staging buffer paired with the imported VkImage);
  // IMMUTABLE textures cannot be CPU-accessible, and tiled resources want sparse binding.
  static bool IsImportable(const D3D11_TEXTURE2D_DESC1* pDesc) {
    constexpr UINT ValidCpuAccessFlags = D3D11_CPU_ACCESS_WRITE | D3D11_CPU_ACCESS_READ;

    if (pDesc->MiscFlags & D3D11_RESOURCE_MISC_TILED)
      return false;

    if (pDesc->Usage == D3D11_USAGE_DEFAULT)
      return !(pDesc->CPUAccessFlags & ~ValidCpuAccessFlags);

    if (pDesc->Usage == D3D11_USAGE_IMMUTABLE)
      return !pDesc->CPUAccessFlags;

    return false;
  }


  static HRESULT GetCommonDesc(
    const D3D11_TEXTURE2D_DESC1*            pDesc,
          D3D11_COMMON_TEXTURE_DESC*        pCommon) {
    if (!IsImportable(pDesc))
      return E_INVALIDARG;

    D3D11_COMMON_TEXTURE_DESC desc = { };
    desc.Width          = pDesc->Width;
    desc.Height         = pDesc->Height;
    desc.Depth          = 1;
    desc.MipLevels      = pDesc->MipLevels;
    desc.ArraySize      = pDesc->ArraySize;
    desc.Format         = pDesc->Format;
    desc.SampleDesc     = pDesc->SampleDesc;
    desc.Usage          = pDesc->Usage;
    desc.BindFlags      = pDesc->BindFlags;
    desc.CPUAccessFlags = pDesc->CPUAccessFlags;
    desc.MiscFlags      = pDesc->MiscFlags & ~ShellSharingFlags;
    desc.TextureLayout  = pDesc->TextureLayout;

    HRESULT hr = D3D11CommonTexture::NormalizeTextureProperties(&desc);

    if (SUCCEEDED(hr))
      *pCommon = desc;

    return hr;
  }


  // D3D11CommonTexture::IsR32UavCompatibleFormat, which is private.
  static bool IsR32UavCompatibleFormat(DXGI_FORMAT Format) {
    return Format == DXGI_FORMAT_R8G8B8A8_TYPELESS
        || Format == DXGI_FORMAT_B8G8R8A8_TYPELESS
        || Format == DXGI_FORMAT_B8G8R8X8_TYPELESS
        || Format == DXGI_FORMAT_R10G10B10A2_TYPELESS
        || Format == DXGI_FORMAT_R16G16_TYPELESS
        || Format == DXGI_FORMAT_R32_TYPELESS;
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::GetImageCreateInfo(
    const D3D11_TEXTURE2D_DESC1*            pDesc,
          VkImageCreateInfo*                pInfo) {
    if (!pDesc || !pInfo)
      return E_INVALIDARG;

    D3D11_COMMON_TEXTURE_DESC desc;
    HRESULT hr = GetCommonDesc(pDesc, &desc);

    if (FAILED(hr))
      return hr;

    // The image half of the D3D11CommonTexture constructor for a 2D texture with DXGI_USAGE_BACK_BUFFER, which
    // is how CreateTexture2DFromImage wraps it. Keep the two in step when DXVK is rebased.
    DXGI_VK_FORMAT_MODE mode = DXGI_VK_FORMAT_MODE_ANY;

    if (desc.BindFlags & D3D11_BIND_RENDER_TARGET)
      mode = DXGI_VK_FORMAT_MODE_COLOR;
    else if (desc.BindFlags & D3D11_BIND_DEPTH_STENCIL)
      mode = DXGI_VK_FORMAT_MODE_DEPTH;

    DXGI_VK_FORMAT_INFO   format = m_device->LookupFormat(desc.Format, mode);
    DXGI_VK_FORMAT_FAMILY family = m_device->LookupFamily(desc.Format, mode);

    if (format.Format == VK_FORMAT_UNDEFINED)
      return E_INVALIDARG;

    VkImageCreateInfo info = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    info.imageType     = VK_IMAGE_TYPE_2D;
    info.format        = format.Format;
    info.extent        = { desc.Format == DXGI_FORMAT_YUY2 ? desc.Width / 2 : desc.Width, desc.Height, 1u };
    info.mipLevels     = desc.MipLevels;
    info.arrayLayers   = desc.ArraySize;
    info.samples       = VK_SAMPLE_COUNT_1_BIT;
    info.tiling        = VK_IMAGE_TILING_OPTIMAL;
    info.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    // SAMPLED: DXGI_USAGE_BACK_BUFFER makes every wrapped image shader readable
    info.usage         = VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                       | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                       | VK_IMAGE_USAGE_SAMPLED_BIT;

    if (!m_device->GetOptions()->disableMsaa)
      DecodeSampleCount(desc.SampleDesc.Count, &info.samples);

    if ((desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) && IsR32UavCompatibleFormat(desc.Format)) {
      family.Add(format.Format);
      family.Add(VK_FORMAT_R32_SFLOAT);
      family.Add(VK_FORMAT_R32_UINT);
      family.Add(VK_FORMAT_R32_SINT);
    }

    const DxvkFormatInfo* formatProperties = lookupFormatInfo(format.Format);

    bool isMultiPlane  = (formatProperties->aspectMask & VK_IMAGE_ASPECT_PLANE_0_BIT) != 0;
    bool isColorFormat = (formatProperties->aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) != 0;

    if (family.FormatCount > 1u && (isColorFormat || isMultiPlane)) {
      info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
      info.pNext  = GetViewFormatList(family);
    }

    if (desc.BindFlags & D3D11_BIND_RENDER_TARGET)
      info.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

    if (desc.BindFlags & D3D11_BIND_DEPTH_STENCIL)
      info.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;

    if (desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) {
      info.usage |= VK_IMAGE_USAGE_STORAGE_BIT;

      if (formatProperties->flags.test(DxvkFormatFlag::ColorSpaceSrgb))
        info.flags |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    }

    if (isMultiPlane) {
      info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT
                 |  VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    }

    if (desc.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE)
      info.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;

    // Formats such as R32G32B32 only support linear tiling on most GPUs
    if (!CheckImageSupport(info, VK_IMAGE_TILING_OPTIMAL))
      info.tiling = VK_IMAGE_TILING_LINEAR;

    if (!CheckImageSupport(info, info.tiling))
      return E_INVALIDARG;

    *pInfo = info;
    return S_OK;
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::CreateTexture2DFromImage(
    const D3D11_TEXTURE2D_DESC1*            pDesc,
          VkImage                           Image,
          ID3D11Texture2D**                 ppTexture) {
    return WrapImage(pDesc, Image, VK_IMAGE_TILING_MAX_ENUM, ppTexture);
  }


  static const VkImageFormatListCreateInfo* FindViewFormatList(const void* pNext) {
    for (auto s = static_cast<const VkBaseInStructure*>(pNext); s; s = s->pNext) {
      if (s->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO)
        return reinterpret_cast<const VkImageFormatListCreateInfo*>(s);
    }

    return nullptr;
  }


  static bool HasSameViewFormats(
    const VkImageFormatListCreateInfo*      pExpected,
    const VkImageFormatListCreateInfo*      pActual) {
    if (!pExpected)
      return true;

    if (!pActual || pActual->viewFormatCount != pExpected->viewFormatCount || !pActual->pViewFormats)
      return false;

    std::vector<VkFormat> expected(pExpected->pViewFormats, pExpected->pViewFormats + pExpected->viewFormatCount);
    std::vector<VkFormat> actual(pActual->pViewFormats, pActual->pViewFormats + pActual->viewFormatCount);
    std::sort(expected.begin(), expected.end());
    std::sort(actual.begin(), actual.end());
    return expected == actual;
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::CreateTexture2DFromImage2(
    const D3D11_TEXTURE2D_DESC1*            pDesc,
    const VkImageCreateInfo*                pInfo,
          VkImage                           Image,
          ID3D11Texture2D**                 ppTexture) {
    if (!pDesc || !pInfo || !ppTexture || Image == VK_NULL_HANDLE)
      return E_INVALIDARG;

    *ppTexture = nullptr;

    VkImageCreateInfo expected = { };
    HRESULT hr = GetImageCreateInfo(pDesc, &expected);

    if (FAILED(hr))
      return hr;

    const VkImageCreateInfo& actual = *pInfo;

    bool compatible = actual.sType == VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO
      && actual.imageType     == expected.imageType
      && actual.format        == expected.format
      && actual.extent.width  == expected.extent.width
      && actual.extent.height == expected.extent.height
      && actual.extent.depth  == expected.extent.depth
      && actual.mipLevels     == expected.mipLevels
      && actual.arrayLayers   == expected.arrayLayers
      && actual.samples       == expected.samples
      && (actual.usage & expected.usage) == expected.usage
      && (actual.flags & expected.flags) == expected.flags
      && (actual.tiling == VK_IMAGE_TILING_LINEAR
       || (actual.tiling == VK_IMAGE_TILING_OPTIMAL && expected.tiling == VK_IMAGE_TILING_OPTIMAL))
      && HasSameViewFormats(FindViewFormatList(expected.pNext), FindViewFormatList(actual.pNext));

    if (!compatible || !CheckImageSupport(expected, actual.tiling))
      return E_INVALIDARG;

    return WrapImage(pDesc, Image, actual.tiling, ppTexture);
  }


  HRESULT Bc250DxvkDevice::WrapImage(
    const D3D11_TEXTURE2D_DESC1*            pDesc,
          VkImage                           Image,
          VkImageTiling                     Tiling,
          ID3D11Texture2D**                 ppTexture) {
    if (!pDesc || !ppTexture || Image == VK_NULL_HANDLE)
      return E_INVALIDARG;

    *ppTexture = nullptr;

    D3D11_COMMON_TEXTURE_DESC desc;
    HRESULT hr = GetCommonDesc(pDesc, &desc);

    if (FAILED(hr))
      return hr;

    try {
      // DXGI_USAGE_BACK_BUFFER keeps the image sampleable and marks it shared, as for DXVK's own
      // swap chain images: the runtime owns this memory.
      Com<D3D11Texture2D> texture = new D3D11Texture2D(m_device, &desc, DXGI_USAGE_BACK_BUFFER, Image, Tiling);
      *ppTexture = texture.ref();
      return S_OK;
    } catch (const DxvkError& e) {
      Logger::err(e.message());
      return GetErrorResult(e, E_INVALIDARG);
    }
  }


  // E5 for buffers (ABI 1.9): the description of a GPU-only buffer that CreateBuffer would accept, without the sharing
  // flags, which are the shell's.
  static HRESULT GetImportableBufferDesc(
    const D3D11_BUFFER_DESC*                pDesc,
          D3D11_BUFFER_DESC*                pResult) {
    D3D11_BUFFER_DESC desc = *pDesc;
    desc.MiscFlags &= ~(D3D11_RESOURCE_MISC_SHARED
                      | D3D11_RESOURCE_MISC_SHARED_NTHANDLE
                      | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX);

    if ((desc.Usage != D3D11_USAGE_DEFAULT && desc.Usage != D3D11_USAGE_IMMUTABLE)
     || desc.CPUAccessFlags || !desc.ByteWidth
     || (desc.MiscFlags & (D3D11_RESOURCE_MISC_TILED | D3D11_RESOURCE_MISC_TILE_POOL)))
      return E_INVALIDARG;

    HRESULT hr = D3D11Buffer::NormalizeBufferProperties(&desc);

    if (FAILED(hr))
      return hr;

    *pResult = desc;
    return S_OK;
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::GetBufferCreateInfo(
    const D3D11_BUFFER_DESC*                pDesc,
          VkBufferCreateInfo*               pInfo) {
    if (!pDesc || !pInfo)
      return E_INVALIDARG;

    D3D11_BUFFER_DESC desc;
    HRESULT hr = GetImportableBufferDesc(pDesc, &desc);

    if (FAILED(hr))
      return hr;

    // The buffer half of the D3D11Buffer constructor; DXVK's own buffers get the same usage.
    DxvkBufferCreateInfo buffer = D3D11Buffer::DescribeBuffer(m_device, &desc);

    VkBufferCreateInfo info = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    info.flags       = buffer.flags;
    info.size        = buffer.size;
    info.usage       = buffer.usage;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    *pInfo = info;
    return S_OK;
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::CreateBufferFromVkBuffer(
    const D3D11_BUFFER_DESC*                pDesc,
    const VkBufferCreateInfo*               pInfo,
          VkBuffer                          Buffer,
          ID3D11Buffer**                    ppBuffer) {
    if (!ppBuffer)
      return E_INVALIDARG;

    *ppBuffer = nullptr;

    if (!pDesc || !pInfo || Buffer == VK_NULL_HANDLE)
      return E_INVALIDARG;

    VkBufferCreateInfo expected = { };
    HRESULT hr = GetBufferCreateInfo(pDesc, &expected);

    if (FAILED(hr))
      return hr;

    const VkBufferCreateInfo& actual = *pInfo;

    // The engine reads none of pNext; it refuses structures that could change what the buffer is.
    bool chainKnown = true;

    for (auto s = reinterpret_cast<const VkBaseInStructure*>(actual.pNext); s; s = s->pNext)
      chainKnown &= s->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;

    bool compatible = actual.sType == VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO
      && chainKnown
      && actual.size       == expected.size
      && actual.flags       == expected.flags
      && actual.sharingMode == expected.sharingMode
      && (actual.usage & expected.usage) == expected.usage;

    if (!compatible)
      return E_INVALIDARG;

    D3D11_BUFFER_DESC desc;
    hr = GetImportableBufferDesc(pDesc, &desc);

    if (FAILED(hr))
      return hr;

    try {
      // No initializer: the content is what the runtime memory holds (E5).
      Com<D3D11Buffer> buffer = new D3D11Buffer(m_device, &desc, nullptr, Buffer);
      *ppBuffer = buffer.ref();
      return S_OK;
    } catch (const DxvkError& e) {
      Logger::err(e.message());
      return GetErrorResult(e, E_INVALIDARG);
    }
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::SetShaderWithIfaces(
          REFIID                            riid,
          IUnknown*                         pShader,
          UINT32                            Count,
    const UINT32*                           pFunctionTables,
    const BC250_DXVK_POINTER_DATA*          pPointerData) {
    if (Count && (!pFunctionTables || !pPointerData))
      return E_INVALIDARG;

    if (Count > GetMaxIfaceSlots())
      return E_INVALIDARG;

    // No shader, no interface slots: the same rule SetClassInstances follows.
    if (!pShader)
      Count = 0u;

    D3D11ShaderType stage = D3D11ShaderType::eVertex;

    if (riid == __uuidof(ID3D11VertexShader))        stage = D3D11ShaderType::eVertex;
    else if (riid == __uuidof(ID3D11HullShader))     stage = D3D11ShaderType::eHull;
    else if (riid == __uuidof(ID3D11DomainShader))   stage = D3D11ShaderType::eDomain;
    else if (riid == __uuidof(ID3D11GeometryShader)) stage = D3D11ShaderType::eGeometry;
    else if (riid == __uuidof(ID3D11PixelShader))    stage = D3D11ShaderType::ePixel;
    else if (riid == __uuidof(ID3D11ComputeShader))  stage = D3D11ShaderType::eCompute;
    else return E_INVALIDARG;

    // The field order of the packed dword is not the one of the runtime's
    // structure, so each field travels on its own (bc250_dxvk_engine.h).
    std::vector<D3D11PointerData> pointerData(Count);

    for (uint32_t i = 0u; i < Count; i++) {
      pointerData[i].cbOffset    = pPointerData[i].CbOffset;
      pointerData[i].cbId        = pPointerData[i].CbId;
      pointerData[i].baseSampler = pPointerData[i].BaseSampler;
      pointerData[i].baseTexture = pPointerData[i].BaseTexture;
    }

    // The shader object comes in as IUnknown, so ask it for the stage
    // interface rather than casting down to it. A shader of another stage
    // answers E_NOINTERFACE and changes nothing.
    Com<ID3D11DeviceChild> shader;

    if (pShader && FAILED(pShader->QueryInterface(riid,
        reinterpret_cast<void**>(&shader))))
      return E_INVALIDARG;

    // Set the shader first: every XSSetShader clears the interface slots of
    // its stage, so the slot data has to follow it.
    switch (stage) {
      case D3D11ShaderType::eVertex:
        m_context->VSSetShader(static_cast<ID3D11VertexShader*>(shader.ptr()), nullptr, 0u);
        break;

      case D3D11ShaderType::eHull:
        m_context->HSSetShader(static_cast<ID3D11HullShader*>(shader.ptr()), nullptr, 0u);
        break;

      case D3D11ShaderType::eDomain:
        m_context->DSSetShader(static_cast<ID3D11DomainShader*>(shader.ptr()), nullptr, 0u);
        break;

      case D3D11ShaderType::eGeometry:
        m_context->GSSetShader(static_cast<ID3D11GeometryShader*>(shader.ptr()), nullptr, 0u);
        break;

      case D3D11ShaderType::ePixel:
        m_context->PSSetShader(static_cast<ID3D11PixelShader*>(shader.ptr()), nullptr, 0u);
        break;

      case D3D11ShaderType::eCompute:
        m_context->CSSetShader(static_cast<ID3D11ComputeShader*>(shader.ptr()), nullptr, 0u);
        break;
    }

    m_context->SetShaderIfacesForStage(stage, Count,
      pFunctionTables, pointerData.data());
    return S_OK;
  }


  UINT32 STDMETHODCALLTYPE Bc250DxvkDevice::GetMaxIfaceSlots() {
    return D3D11ImmediateContext::MaxIfaceSlots();
  }


  static std::vector<Rc<DxvkPagedResource>> GetPagedResources(
          ID3D11Resource*                   pResource,
          UINT                              Subresource,
          bool                              AllSubresources) {
    std::vector<Rc<DxvkPagedResource>> result;

    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    pResource->GetType(&dimension);

    if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
      result.push_back(static_cast<D3D11Buffer*>(pResource)->GetBuffer().ptr());
      return result;
    }

    D3D11CommonTexture* texture = GetCommonTexture(pResource);

    if (!texture)
      return result;

    if (texture->GetMapMode() == D3D11_COMMON_TEXTURE_MAP_MODE_STAGING) {
      // Staging textures live in one buffer per subresource
      UINT first = AllSubresources ? 0u : Subresource;
      UINT count = AllSubresources ? texture->CountSubresources() : 1u;

      for (UINT i = first; i < first + count; i++) {
        Rc<DxvkBuffer> buffer = texture->GetMappedBuffer(i);

        if (buffer != nullptr)
          result.push_back(buffer.ptr());
      }
    } else {
      result.push_back(texture->GetImage().ptr());
    }

    return result;
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::WaitForResourceIdle(
          ID3D11Resource*                   pResource) {
    if (!pResource)
      return E_INVALIDARG;

    for (const auto& resource : GetPagedResources(pResource, 0u, true))
      m_context->WaitForResourceIdle(*resource, false);

    return CheckDeviceStatus();
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::IsResourceBusy(
          ID3D11Resource*                   pResource,
          UINT                              Subresource) {
    if (!pResource)
      return E_INVALIDARG;

    for (const auto& resource : GetPagedResources(pResource, Subresource, false)) {
      if (!m_context->WaitForResourceIdle(*resource, true))
        return S_FALSE;
    }

    return S_OK;
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::SubmitForPresent(
          ID3D11Resource*                   pSource,
          UINT                              Subresource) {
    if (m_hud != nullptr && pSource)
      RenderHud(pSource, Subresource);

    SubmitFrame();
    return CheckDeviceStatus();
  }


  void Bc250DxvkDevice::RenderHud(
          ID3D11Resource*                   pSource,
          UINT                              Subresource) {
    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    pSource->GetType(&dimension);

    if (dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
      return;

    D3D11CommonTexture* texture = GetCommonTexture(pSource);

    if (!texture || texture->GetMapMode() != D3D11_COMMON_TEXTURE_MAP_MODE_NONE
     || Subresource >= texture->CountSubresources())
      return;

    Rc<DxvkImage> image = texture->GetImage();

    // The HUD draws as a color attachment: an image without that usage, multisampled or of a format that
    // cannot be one presents without it
    if (!(image->info().usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
     || image->info().sampleCount != VK_SAMPLE_COUNT_1_BIT)
      return;

    DxvkFormatFeatures features = m_dxvkDevice->getFormatFeatures(image->info().format);
    VkFormatFeatureFlags2 tilingFeatures = image->info().tiling == VK_IMAGE_TILING_OPTIMAL
      ? features.optimal : features.linear;

    if (!(tilingFeatures & VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BLEND_BIT))
      return;

    VkImageSubresource subresource = texture->GetSubresourceFromIndex(VK_IMAGE_ASPECT_COLOR_BIT, Subresource);

    DxvkImageViewKey key;
    key.viewType   = VK_IMAGE_VIEW_TYPE_2D;
    key.usage      = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    key.format     = image->info().format;
    key.aspects    = VK_IMAGE_ASPECT_COLOR_BIT;
    key.mipIndex   = subresource.mipLevel;
    key.mipCount   = 1u;
    key.layerIndex = subresource.arrayLayer;
    key.layerCount = 1u;

    m_context->RenderHud(m_hud, image->createView(key));

    if (!m_hudFrames++) {
      VkExtent3D extent = image->mipLevelExtent(subresource.mipLevel);
      Logger::info(str::format("amdgpu_wddm_dxvk: HUD drawn into the first presented surface ",
        extent.width, "x", extent.height, " format ", image->info().format));
    }
  }


  static bool AreImagesRotationCompatible(
    const DxvkImage&                        A,
    const DxvkImage&                        B) {
    const DxvkImageCreateInfo& ia = A.info();
    const DxvkImageCreateInfo& ib = B.info();

    if (ia.type != ib.type
     || ia.sampleCount != ib.sampleCount
     || ia.extent.width != ib.extent.width
     || ia.extent.height != ib.extent.height
     || ia.extent.depth != ib.extent.depth
     || ia.numLayers != ib.numLayers
     || ia.mipLevels != ib.mipLevels)
      return false;

    if (ia.format == ib.format)
      return true;

    const DxvkFormatInfo* fa = A.formatInfo();
    const DxvkFormatInfo* fb = B.formatInfo();

    if (!fa || !fb || fa->aspectMask != fb->aspectMask)
      return false;

    // Multi-plane and depth/stencil formats require an exact Vulkan format match.
    if (fa->aspectMask != VK_IMAGE_ASPECT_COLOR_BIT)
      return false;

    // Single-plane color formats are compatible when texel block size and geometry match.
    return fa->elementSize == fb->elementSize
        && fa->blockSize.width == fb->blockSize.width
        && fa->blockSize.height == fb->blockSize.height
        && fa->blockSize.depth == fb->blockSize.depth;
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::RotateResourceIdentities(
          ID3D11Resource* const*            ppResources,
          UINT                              Count) {
    if (!ppResources || !Count)
      return E_INVALIDARG;

    // WDDM 2.4 eFSE heterogeneous RotateResourceIdentities rotates textures whose
    // dimensions, mips, layers, samples, and format block geometry agree, even when
    // bind flags, usage, view formats, layout, or tiling differ.
    small_vector<Rc<DxvkImage>, 4> images;

    for (UINT i = 0u; i < Count; i++) {
      D3D11CommonTexture* texture = ppResources[i] ? GetCommonTexture(ppResources[i]) : nullptr;

      if (!texture || texture->GetMapMode() != D3D11_COMMON_TEXTURE_MAP_MODE_NONE)
        return E_INVALIDARG;

      Rc<DxvkImage> image = texture->GetImage();

      if (!image || (image->info().flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT))
        return E_INVALIDARG;

      if (i) {
        if (!AreImagesRotationCompatible(*images[0], *image))
          return E_INVALIDARG;

        for (const auto& other : images) {
          if (other == image)
            return E_INVALIDARG;
        }
      }

      images.push_back(std::move(image));
    }

    if (Count == 1u)
      return S_OK;

    m_context->RotateImageStorage(images.data(), images.size());
    return CheckDeviceStatus();
  }


  // A DXGI Blt surface: one subresource of a GPU-only 2D texture
  static D3D11CommonTexture* GetBltTexture(
          ID3D11Resource*                   pResource,
          UINT                              Subresource) {
    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    pResource->GetType(&dimension);

    if (dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
      return nullptr;

    D3D11CommonTexture* texture = GetCommonTexture(pResource);

    if (!texture || texture->GetMapMode() != D3D11_COMMON_TEXTURE_MAP_MODE_NONE
     || Subresource >= texture->CountSubresources())
      return nullptr;

    return texture;
  }


  static Rc<DxvkImageView> CreateBltView(
    const Rc<DxvkImage>&                    Image,
    const VkImageSubresource&               Subresource,
          VkFormat                          Format,
          VkImageUsageFlagBits              Usage) {
    DxvkImageViewKey key;
    key.viewType   = VK_IMAGE_VIEW_TYPE_2D;
    key.usage      = Usage;
    key.format     = Format;
    key.aspects    = VK_IMAGE_ASPECT_COLOR_BIT;
    key.mipIndex   = Subresource.mipLevel;
    key.mipCount   = 1u;
    key.layerIndex = Subresource.arrayLayer;
    key.layerCount = 1u;
    return Image->createView(key);
  }


  static HRESULT BltNotImplemented(const char* What) {
    Logger::err(str::format("amdgpu_wddm_dxvk: Blt: ", What, " not implemented"));
    return E_NOTIMPL;
  }


  // A rectangle that is non-empty and inside a subresource of the given extent
  static bool IsBltRect(
    const RECT&                             Rect,
    const VkExtent3D&                       Extent) {
    return Rect.left >= 0 && Rect.top >= 0 && Rect.left < Rect.right && Rect.top < Rect.bottom
        && UINT(Rect.right) <= Extent.width && UINT(Rect.bottom) <= Extent.height;
  }


  // The colour formats that DXGI calls floating point. DxvkFormatInfo names the integer sampled types only,
  // so the type that the gamma rule of a Blt asks for is read here.
  static bool IsFloatColorFormat(
          VkFormat                          Format) {
    switch (Format) {
      case VK_FORMAT_R16_SFLOAT:
      case VK_FORMAT_R16G16_SFLOAT:
      case VK_FORMAT_R16G16B16_SFLOAT:
      case VK_FORMAT_R16G16B16A16_SFLOAT:
      case VK_FORMAT_R32_SFLOAT:
      case VK_FORMAT_R32G32_SFLOAT:
      case VK_FORMAT_R32G32B32_SFLOAT:
      case VK_FORMAT_R32G32B32A32_SFLOAT:
      case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
      case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
        return true;

      default:
        return false;
    }
  }


  // The part of the gamma rule that a Blt could not do
  enum class BltGammaGap {
    None,
    NoSrgbForm,   // the integer format has no sRGB form in Vulkan
    NoSrgbView,   // the image of the integer format does not allow a view of its sRGB form
  };


  struct BltViewFormats {
    VkFormat    src = VK_FORMAT_UNDEFINED;
    VkFormat    dst = VK_FORMAT_UNDEFINED;
    BltGammaGap gap = BltGammaGap::None;
  };


  // The view formats of a Blt between two colour images, by the gamma rule of the DXGI contract. The rule is
  // in the remarks of BltDXGI, Blt1DXGI and PresentDXGI (DXGI_DDI_BASE_FUNCTIONS and
  // DXGI1_2_DDI_BASE_FUNCTIONS, dxgiddi.h):
  //  - A Blt from a floating-point format to an integer format encodes gamma into the result.
  //  - A Blt from an integer format to a floating-point format removes the gamma.
  //  - A Blt of sRGB content to a destination that is not sRGB moves the content unchanged. Thus the stored
  //    values move unchanged between two integer formats, sRGB or not.
  // A view of an sRGB format decodes on a read and encodes on a write, and a view of the plain format does
  // neither. So the integer side of a Blt with a floating-point format gets the sRGB form of its format, and
  // two integer formats get views of one kind: plain if both images allow it, otherwise sRGB.
  // Vulkan has an sRGB form for some 8-bit formats only. If the integer side of a Blt with a floating-point
  // format has none, or its image does not allow that view, the two views keep the formats of the images:
  // the values move without the gamma step, and the gap is named for the log.
  // False: two integer formats, one of them sRGB, whose images allow no views of one kind.
  static bool GetBltViewFormats(
    const Rc<DxvkImage>&                    Src,
    const Rc<DxvkImage>&                    Dst,
          BltViewFormats&                   Formats) {
    struct Side {
      VkFormat format      = VK_FORMAT_UNDEFINED;
      VkFormat plain       = VK_FORMAT_UNDEFINED; // the view that moves stored values, if the image allows it
      VkFormat srgb        = VK_FORMAT_UNDEFINED; // the view that decodes and encodes, if the image allows it
      bool     isSrgb      = false;
      bool     isFloat     = false;
      bool     hasSrgbForm = false;
    };

    auto describe = [] (const Rc<DxvkImage>& Image) {
      Side side;
      side.format  = Image->info().format;
      side.isSrgb  = lookupFormatInfo(side.format)->flags.test(DxvkFormatFlag::ColorSpaceSrgb);
      side.isFloat = IsFloatColorFormat(side.format);

      // The plain and the sRGB format, or VK_FORMAT_UNDEFINED two times for a format without an sRGB form
      auto pair = vk::getSrgbFormatPair(side.format);

      VkFormat plain = side.isSrgb ? pair.first : side.format;
      VkFormat srgb  = side.isSrgb ? side.format : pair.second;

      side.hasSrgbForm = srgb != VK_FORMAT_UNDEFINED;

      if (plain != VK_FORMAT_UNDEFINED && Image->isViewCompatible(plain))
        side.plain = plain;

      if (srgb != VK_FORMAT_UNDEFINED && Image->isViewCompatible(srgb))
        side.srgb = srgb;

      return side;
    };

    Side src = describe(Src);
    Side dst = describe(Dst);

    Formats.src = src.format;
    Formats.dst = dst.format;
    Formats.gap = BltGammaGap::None;

    if (src.isFloat != dst.isFloat) {
      const Side& integer = src.isFloat ? dst : src;
      VkFormat&   view    = src.isFloat ? Formats.dst : Formats.src;

      if (integer.srgb != VK_FORMAT_UNDEFINED)
        view = integer.srgb;
      else
        Formats.gap = integer.hasSrgbForm ? BltGammaGap::NoSrgbView : BltGammaGap::NoSrgbForm;

      return true;
    }

    if (src.isSrgb == dst.isSrgb)
      return true;

    if (src.plain != VK_FORMAT_UNDEFINED && dst.plain != VK_FORMAT_UNDEFINED) {
      Formats.src = src.plain;
      Formats.dst = dst.plain;
      return true;
    }

    if (src.srgb != VK_FORMAT_UNDEFINED && dst.srgb != VK_FORMAT_UNDEFINED) {
      Formats.src = src.srgb;
      Formats.dst = dst.srgb;
      return true;
    }

    return false;
  }


  // A present can meet a gap at each frame, so each kind of gap gets a few lines in the life of the process
  static void ReportBltGammaGap(
          BltGammaGap                       Gap,
          VkFormat                          SrcFormat,
          VkFormat                          DstFormat) {
    static std::atomic<uint32_t> s_reports[2] = { };
    std::atomic<uint32_t>& reports = s_reports[Gap == BltGammaGap::NoSrgbView ? 1u : 0u];

    if (reports.load(std::memory_order_relaxed) >= 4u || reports.fetch_add(1u, std::memory_order_relaxed) >= 4u)
      return;

    Logger::warn(str::format("amdgpu_wddm_dxvk: Blt: ", SrcFormat, " to ", DstFormat, " without the gamma step: ",
      Gap == BltGammaGap::NoSrgbView
        ? "the image of the integer format does not allow a view of its sRGB form"
        : "the integer format has no sRGB form"));
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::Blt(
    const BC250_DXVK_BLT*                   pBlt) {
    if (!pBlt)
      return E_INVALIDARG;

    return BltRegion(pBlt->Destination, pBlt->DestinationSubresource, pBlt->DestinationRect,
      pBlt->Source, pBlt->SourceSubresource, nullptr, pBlt->Flags, pBlt->Rotation);
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::Blt1(
    const BC250_DXVK_BLT1*                  pBlt) {
    if (!pBlt)
      return E_INVALIDARG;

    return BltRegion(pBlt->Destination, pBlt->DestinationSubresource, pBlt->DestinationRect,
      pBlt->Source, pBlt->SourceSubresource, &pBlt->SourceRect, pBlt->Flags, pBlt->Rotation);
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::CheckFeatureSupportAtLevel(
          D3D_FEATURE_LEVEL                 FeatureLevel,
          D3D11_FEATURE                     Feature,
          void*                             pFeatureData,
          UINT                              FeatureDataSize) {
    // The bound CreateDevice applies, so every answer is one a device of this engine could give
    if (!pFeatureData || FeatureLevel < D3D_FEATURE_LEVEL_9_1
     || FeatureLevel > D3D11Device::GetMaxFeatureLevel(*m_dxvkDevice))
      return E_INVALIDARG;

    if (Feature == D3D11_FEATURE_FORMAT_SUPPORT || Feature == D3D11_FEATURE_FORMAT_SUPPORT2)
      return E_INVALIDARG;

    // What D3D11Device builds at creation, with the same options, at another level
    D3D11DeviceFeatures features(*m_dxvkDevice, *m_device->GetOptions(), FeatureLevel);
    return features.GetFeatureData(Feature, FeatureDataSize, pFeatureData);
  }


  HRESULT Bc250DxvkDevice::BltRegion(
          ID3D11Resource*                   pDestination,
          UINT                              DestinationSubresource,
    const RECT&                             DestinationRect,
          ID3D11Resource*                   pSource,
          UINT                              SourceSubresource,
    const RECT*                             pSourceRect,
          UINT                              Flags,
          UINT                              Rotation) {
    if (!pDestination || !pSource)
      return E_INVALIDARG;

    D3D11CommonTexture* dstTexture = GetBltTexture(pDestination, DestinationSubresource);
    D3D11CommonTexture* srcTexture = GetBltTexture(pSource, SourceSubresource);

    if (!dstTexture || !srcTexture)
      return E_INVALIDARG;

    Rc<DxvkImage> dst = dstTexture->GetImage();
    Rc<DxvkImage> src = srcTexture->GetImage();

    VkImageSubresource dstSubresource = dstTexture->GetSubresourceFromIndex(
      VK_IMAGE_ASPECT_COLOR_BIT, DestinationSubresource);
    VkImageSubresource srcSubresource = srcTexture->GetSubresourceFromIndex(
      VK_IMAGE_ASPECT_COLOR_BIT, SourceSubresource);

    if (dst == src && dstSubresource.mipLevel == srcSubresource.mipLevel
     && dstSubresource.arrayLayer == srcSubresource.arrayLayer)
      return E_INVALIDARG;

    // The runtime asks for this only from drivers that scan out multisampled primaries
    if (dst->info().sampleCount != VK_SAMPLE_COUNT_1_BIT)
      return BltNotImplemented("multisampled destination");

    // Blt takes the whole source subresource, Blt1 a source rectangle
    VkExtent3D dstExtent = dst->mipLevelExtent(dstSubresource.mipLevel);
    VkExtent3D srcExtent = src->mipLevelExtent(srcSubresource.mipLevel);

    const RECT& rect = DestinationRect;
    const RECT srcRect = pSourceRect ? *pSourceRect : RECT { 0, 0, LONG(srcExtent.width), LONG(srcExtent.height) };

    if (!IsBltRect(rect, dstExtent) || !IsBltRect(srcRect, srcExtent))
      return E_INVALIDARG;

    std::array<VkOffset3D, 2> dstOffsets = {{
      { rect.left,  rect.top,    0 },
      { rect.right, rect.bottom, 1 } }};

    std::array<VkOffset3D, 2> srcOffsets = {{
      { srcRect.left,  srcRect.top,    0 },
      { srcRect.right, srcRect.bottom, 1 } }};

    // DXGI_DDI_MODE_ROTATION has the values of DXGI_MODE_ROTATION. Rotating by 180 degrees mirrors both
    // axes, which a blit expresses with swapped corners; 90 and 270 degrees would need a transposing pass.
    switch (Rotation) {
      case DXGI_MODE_ROTATION_UNSPECIFIED:
      case DXGI_MODE_ROTATION_IDENTITY:
        break;

      case DXGI_MODE_ROTATION_ROTATE180:
        std::swap(dstOffsets[0].x, dstOffsets[1].x);
        std::swap(dstOffsets[0].y, dstOffsets[1].y);
        break;

      case DXGI_MODE_ROTATION_ROTATE90:
      case DXGI_MODE_ROTATION_ROTATE270:
        return BltNotImplemented("90 or 270 degree rotation");

      default:
        return E_INVALIDARG;
    }

    VkFormat dstFormat = dst->info().format;
    VkFormat srcFormat = src->info().format;

    const DxvkFormatInfo* dstInfo = lookupFormatInfo(dstFormat);
    const DxvkFormatInfo* srcInfo = lookupFormatInfo(srcFormat);

    if (!dstInfo || !srcInfo || dstInfo->aspectMask != VK_IMAGE_ASPECT_COLOR_BIT
     || srcInfo->aspectMask != VK_IMAGE_ASPECT_COLOR_BIT)
      return E_INVALIDARG;

    bool srcIsInteger = srcInfo->flags.any(DxvkFormatFlag::SampledUInt, DxvkFormatFlag::SampledSInt);
    bool dstIsInteger = dstInfo->flags.any(DxvkFormatFlag::SampledUInt, DxvkFormatFlag::SampledSInt);

    if ((srcIsInteger || dstIsInteger) && srcFormat != dstFormat)
      return E_INVALIDARG;

    // The views carry the gamma rule of a Blt: each side is read or written through the format that the rule gives
    BltViewFormats views;

    if (!GetBltViewFormats(src, dst, views)) {
      Logger::err(str::format("amdgpu_wddm_dxvk: Blt: no common encoding for ", srcFormat, " and ", dstFormat));
      return E_INVALIDARG;
    }

    if (views.gap != BltGammaGap::None)
      ReportBltGammaGap(views.gap, srcFormat, dstFormat);

    srcFormat = views.src;
    dstFormat = views.dst;

    auto getFeatures = [this] (VkFormat Format, VkImageTiling Tiling) {
      DxvkFormatFeatures features = m_dxvkDevice->getFormatFeatures(Format);
      return Tiling == VK_IMAGE_TILING_OPTIMAL ? features.optimal : features.linear;
    };

    VkFormatFeatureFlags2 srcFeatures = getFeatures(srcFormat, src->info().tiling);
    VkFormatFeatureFlags2 dstFeatures = getFeatures(dstFormat, dst->info().tiling);

    bool isStretch = rect.right - rect.left != srcRect.right - srcRect.left
                  || rect.bottom - rect.top != srcRect.bottom - srcRect.top;

    VkFilter filter = isStretch && !srcIsInteger && (srcFeatures & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT)
      ? VK_FILTER_LINEAR
      : VK_FILTER_NEAREST;

    // Mirrors the choice in DxvkContext::blitImageView. Its render pass path draws into the destination and
    // samples the source; DXVK adds missing usage by moving an image to new memory, which an image on a
    // runtime allocation cannot do, and the blit would then be skipped with only a log line.
    bool needsRenderPass = src->info().sampleCount != VK_SAMPLE_COUNT_1_BIT
      || srcFormat != src->info().format || dstFormat != dst->info().format
      || !(srcFeatures & VK_FORMAT_FEATURE_2_BLIT_SRC_BIT) || !(dstFeatures & VK_FORMAT_FEATURE_2_BLIT_DST_BIT);

    if (needsRenderPass) {
      if ((!(dst->info().usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && !dst->canRelocate())
       || (!(src->info().usage & VK_IMAGE_USAGE_SAMPLED_BIT) && !src->canRelocate())
       || !(dstFeatures & VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT)
       || !(srcFeatures & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT))
        return E_INVALIDARG;
    }

    m_context->BlitImageView(
      CreateBltView(dst, dstSubresource, dstFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT), dstOffsets.data(),
      CreateBltView(src, srcSubresource, srcFormat, VK_IMAGE_USAGE_SAMPLED_BIT), srcOffsets.data(), filter);

    // A presenting Blt writes the surface the compositor reads: submit it, as for a present (E3)
    if (Flags & BC250_DXVK_BLT_PRESENT)
      SubmitFrame();

    return CheckDeviceStatus();
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::TrimMemory() {
    auto allocated = [this] {
      VkDeviceSize sum = 0u;
      uint32_t heaps = m_dxvkDevice->adapter()->memoryProperties().memoryHeapCount;

      for (uint32_t i = 0u; i < heaps; i++)
        sum += m_dxvkDevice->getMemoryStats(i).memoryAllocated;

      return sum;
    };

    try {
      // Completed command lists release the storage their retired resources kept; only then can the
      // allocator find those chunks empty. Pending initialization (zeroing new resources) holds its
      // resources too, and a context flush with nothing recorded does not submit it.
      m_device->SubmitInitCommands();
      m_context->Flush();
      m_dxvkDevice->waitForIdle();

      VkDeviceSize before = allocated();
      m_dxvkDevice->trimMemory();
      VkDeviceSize after = allocated();

      Logger::info(str::format("amdgpu_wddm_dxvk: TrimMemory: device memory ", before >> 20u, " MiB -> ",
        after >> 20u, " MiB, offer_dedicated_live=", m_dxvkDevice->getOfferDedicatedStats().live));
    } catch (const DxvkError& e) {
      Logger::err(str::format("amdgpu_wddm_dxvk: TrimMemory: ", e.message()));
      return GetErrorResult(e, E_FAIL);
    }

    return CheckDeviceStatus();
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::TakeDeferredError() {
    switch (m_dxvkDevice->takeDeferredError()) {
      case DxvkDeferredError::None:        return S_OK;
      case DxvkDeferredError::OutOfMemory: return E_OUTOFMEMORY;
      default:                             return E_FAIL;
    }
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::TrackResourceMemory(
          ID3D11Resource*                   pResource,
          UINT64                            Cookie) {
    if (!pResource)
      return E_INVALIDARG;

    try {
      return Cookie
        ? m_memoryReporter->Track(pResource, Cookie)
        : m_memoryReporter->Untrack(pResource);
    } catch (const std::bad_alloc&) {
      return E_OUTOFMEMORY;
    }
  }


  void STDMETHODCALLTYPE Bc250DxvkDevice::SetMemoryReporting(
          BOOL                              Enabled) {
    m_memoryReporter->SetReporting(Enabled != FALSE);
  }


  void STDMETHODCALLTYPE Bc250DxvkDevice::ReportMemory() {
    m_memoryReporter->Report();
  }


  HRESULT Bc250DxvkDevice::GetOfferTargets(
          ID3D11Resource*                   pResource,
          OfferTargets*                     pTargets) {
    constexpr UINT SharedFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX
      | D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_TILED | D3D11_RESOURCE_MISC_TILE_POOL;

    D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    pResource->GetType(&dimension);

    if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
      auto buffer = static_cast<D3D11Buffer*>(pResource);

      if ((buffer->Desc()->MiscFlags & SharedFlags) || buffer->GetBuffer() == nullptr)
        return S_FALSE;

      pTargets->d3d11Buffer = buffer;
      pTargets->buffers.push_back(buffer->GetBuffer());
      return S_OK;
    }

    D3D11CommonTexture* texture = GetCommonTexture(pResource);

    if (!texture || (texture->Desc()->MiscFlags & SharedFlags))
      return S_FALSE;

    switch (texture->GetMapMode()) {
      case D3D11_COMMON_TEXTURE_MAP_MODE_NONE:
        pTargets->images.push_back(texture->GetImage());
        return S_OK;

      case D3D11_COMMON_TEXTURE_MAP_MODE_STAGING:
        for (UINT i = 0u; i < texture->CountSubresources(); i++) {
          Rc<DxvkBuffer> buffer = texture->GetMappedBuffer(i);

          // A subresource the application holds mapped keeps its pointer
          if (buffer == nullptr || texture->GetMapType(i) != D3D11CommonTexture::UnmappedSubresource)
            return S_FALSE;

          pTargets->buffers.push_back(std::move(buffer));
        }

        return S_OK;

      default:
        // Dynamic and directly mapped textures live in suballocated host memory
        return S_FALSE;
    }
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::PrepareOffer(
          ID3D11Resource*                   pResource,
          UINT                              Capacity,
          BC250_DXVK_OFFER_MEMORY*          pMemory,
          UINT*                             pCount) {
    if (!pResource || !pCount || (Capacity && !pMemory))
      return E_INVALIDARG;

    *pCount = 0u;

    try {
      OfferTargets targets;

      if (GetOfferTargets(pResource, &targets) != S_OK)
        return S_FALSE;

      size_t total = targets.buffers.size() + targets.images.size();

      if (!total || total > Capacity)
        return S_FALSE;

      // BD-373: only storage that owns its memory is offered (created so by d3d11.offerDedicatedSize, by
      // d3d11.offerDedicatedStagingSize, or dedicated by the allocator). Suballocated storage is packed: it
      // has no kernel allocation of its own, and the offer is a hint. PrepareOffer does not move storage, so
      // nothing is unmapped and the memory logging keeps its mapping (the HLK OfferReclaim tests find the
      // resource by the allocation that the logging named at its creation).
      // BD-379: a buffer that keeps storages for its renames (d3d11.renameDedicatedSize) has more than one memory
      // object, and its kept storages stay mapped; it is not offered, as before the rule.
      for (const auto& buffer : targets.buffers) {
        if (buffer->isSharedStorage() || !buffer->storage()->isDedicatedMemory() || buffer->info().retainedStorages)
          return S_FALSE;
      }

      for (const auto& image : targets.images) {
        if (!image->storage()->isDedicatedMemory())
          return S_FALSE;
      }

      // Pending work that reads CPU-mapped storage must have run before its map goes (E3)
      m_context->Flush();

      UINT count = 0u;

      for (const auto& buffer : targets.buffers) {
        buffer->releaseStorageMapping();

        DxvkResourceMemoryInfo info = buffer->storage()->getMemoryInfo();
        pMemory[count++] = { info.memory, info.size };
      }

      for (const auto& image : targets.images) {
        DxvkResourceMemoryInfo info = image->storage()->getMemoryInfo();
        pMemory[count++] = { info.memory, info.size };
      }

      if (targets.d3d11Buffer)
        targets.d3d11Buffer->RefreshMapPtr();

      *pCount = count;
    } catch (const DxvkError& e) {
      Logger::err(str::format("amdgpu_wddm_dxvk: PrepareOffer: ", e.message()));
      *pCount = 0u;
      return GetErrorResult(e, E_FAIL);
    }

    HRESULT status = CheckDeviceStatus();
    return FAILED(status) ? status : S_OK;
  }


  HRESULT STDMETHODCALLTYPE Bc250DxvkDevice::EndOffer(
          ID3D11Resource*                   pResource,
          UINT                              Flags) {
    if (!pResource)
      return E_INVALIDARG;

    HRESULT result = S_OK;

    try {
      OfferTargets targets;

      if (GetOfferTargets(pResource, &targets) != S_OK)
        return CheckDeviceStatus();

      for (const auto& buffer : targets.buffers) {
        if (!buffer->storage()->isMapReleased())
          continue;

        VkResult vr = buffer->restoreStorageMapping();

        if (vr != VK_SUCCESS) {
          Logger::err(str::format("amdgpu_wddm_dxvk: EndOffer: vkMapMemory failed: ", vr));
          result = E_OUTOFMEMORY;
        }
      }

      if (targets.d3d11Buffer)
        targets.d3d11Buffer->RefreshMapPtr();

      if (Flags & BC250_DXVK_END_OFFER_DISCARDED) {
        // Only images that PrepareOffer put on memory of their own can have been offered
        std::vector<Rc<DxvkImage>> images;

        for (const auto& image : targets.images) {
          if (image->storage()->isDedicatedMemory())
            images.push_back(image);
        }

        if (!images.empty())
          m_context->InitDiscardedImages(images.data(), images.size());
      }
    } catch (const DxvkError& e) {
      Logger::err(str::format("amdgpu_wddm_dxvk: EndOffer: ", e.message()));
      return GetErrorResult(e, E_FAIL);
    }

    HRESULT status = CheckDeviceStatus();
    return FAILED(status) ? status : result;
  }


  HRESULT Bc250DxvkDevice::CheckDeviceStatus() const {
    return m_device->GetDeviceRemovedReason();
  }


  void Bc250DxvkDevice::SubmitFrame() {
    m_context->EndFrameAndFlush();

    // Inline execution defers optimized pipelines to here (DxvkPipelineWorkers::compileDeferred): the
    // frame is already on the GPU, and the drawing thread did not pay for them. Pipeline libraries of
    // shaders translated on workers come first; a draw that needs one sooner compiles it itself. With
    // dxvk.compilePipelinesOnWorkers, workers compile both, and only their failures are queued here.
    CompileDeferred(DxvkDeferredScope::All);

    m_presentThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
    m_lastPresent.store(dxvk::high_resolution_clock::now().time_since_epoch().count(), std::memory_order_relaxed);

    Logger::flushDeferred();
  }


  void Bc250DxvkDevice::CompileDeferred(DxvkDeferredScope Scope) {
    int32_t budget = m_dxvkDevice->config().inlinePipelineBudget;

    if (budget > 0)
      m_dxvkDevice->compileDeferredPipelines(std::chrono::microseconds(budget), Scope);
  }


  bool Bc250DxvkDevice::CompileLibrariesOnCreate() const {
    switch (m_dxvkDevice->config().compileLibrariesOnCreate) {
      case Tristate::True:  return true;
      case Tristate::False: return false;
      default:              break;
    }

    // The runtime lets one thread into the device at a time (no FREETHREADED). On the thread that presents,
    // a compile here comes out of that thread's own time, before or between its frames, as one at the first
    // draw would, only sooner. On another thread, a loading thread, it holds the presenting thread up at its
    // next call, a stall in the middle of a frame for shaders that thread may not draw for a while: then the
    // libraries wait for SubmitFrame's budget or the draw that needs them. Unless nothing is presented: before
    // the first frame, or after a second without one (a loading screen that does not present).
    constexpr int64_t IdleNs = 1'000'000'000;

    int64_t last = m_lastPresent.load(std::memory_order_relaxed);

    return !last
        || GetCurrentThreadId() == m_presentThread.load(std::memory_order_relaxed)
        || dxvk::high_resolution_clock::now().time_since_epoch().count() - last > IdleNs;
  }


  void Bc250DxvkDevice::LogShaderStats() {
    if (Logger::logLevel() > LogLevel::Info)
      return;

    // The translation counts are the process's (DxvkIrShader keeps them for all devices), the rest this device's;
    // the line says so. The cache logs its own at its end.
    DxvkIrTranslationStats translation = DxvkIrShader::getTranslationStats();
    DxvkDeferredCompileStats deferred = m_dxvkDevice->getDeferredCompileStats();

    // BD-327 diagnostics: the line goes to this device's own sink, so the shell gets it with this device's Shell.
    // Through Logger::info it would go to the sink registered first, which is the oldest live device of the
    // process, and the shell would name that device (RotTR, 2026-11-09: two closes named a third device).
    Logger::logToSink(m_logSink.get(), LogLevel::Info, str::format("amdgpu_wddm_dxvk: Shader stats:",
      " process translated=", translation.count, " translate_ms=", translation.micros / 1000u,
      " on_workers=", translation.workerCount, " workers_ms=", translation.workerMicros / 1000u,
      "; device queued=", deferred.translationsQueued, " pending=", deferred.translationsPending,
      " libraries_queued=", deferred.librariesQueued, " libraries_deferred=", deferred.librariesCompiled,
      " libraries_ready=", deferred.librariesReady, " libraries_on_demand=", deferred.librariesOnDemand,
      " optimized_queued=", deferred.optimizedQueued, " optimized_deferred=", deferred.optimizedCompiled,
      " optimized_ms=", deferred.optimizedMicros / 1000u, " optimized_max_slice_ms=", deferred.optimizedMaxMicros / 1000u,
      " optimized_held=", deferred.optimizedHeld, " libraries_on_workers=", deferred.librariesOnWorkers,
      " optimized_on_workers=", deferred.optimizedOnWorkers, " worker_failures=", deferred.workerFailures,
      " errors=", deferred.compileErrors));
  }


  void Bc250DxvkDevice::LogMemoryStats() {
    if (Logger::logLevel() > LogLevel::Info)
      return;

    // BD-373: the cost of d3d11.offerDedicatedSize and d3d11.offerDedicatedStagingSize, and (BD-379) of
    // d3d11.renameDedicatedSize. Each allocation of the
    // rule is one VkDeviceMemory object, which is one kernel allocation. At the final release most resources are
    // gone, so peak and total are the values to compare between two settings of the option.
    DxvkOfferDedicatedStats offer = m_dxvkDevice->getOfferDedicatedStats();

    Logger::logToSink(m_logSink.get(), LogLevel::Info, str::format("amdgpu_wddm_dxvk: Memory stats:",
      " offer_dedicated_total=", offer.total, " offer_dedicated_peak=", offer.peak,
      " offer_dedicated_live=", offer.live, " offer_dedicated_live_mib=", offer.liveBytes >> 20u));
  }


  // D3D11CommonTexture::CheckImageSupport for an image without D3D12 interop.
  bool Bc250DxvkDevice::CheckImageSupport(
    const VkImageCreateInfo&                info,
          VkImageTiling                     tiling) const {
    DxvkFormatQuery query = { };
    query.format = info.format;
    query.type   = info.imageType;
    query.tiling = tiling;
    query.usage  = info.usage;
    query.flags  = info.flags;

    if (info.flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT)
      query.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

    auto limits = m_dxvkDevice->getFormatLimits(query);

    return limits
        && info.extent.width  <= limits->maxExtent.width
        && info.extent.height <= limits->maxExtent.height
        && info.extent.depth  <= limits->maxExtent.depth
        && info.arrayLayers   <= limits->maxArrayLayers
        && info.mipLevels     <= limits->maxMipLevels
        && (info.samples & limits->sampleCounts);
  }


  const VkImageFormatListCreateInfo* Bc250DxvkDevice::GetViewFormatList(
    const DXGI_VK_FORMAT_FAMILY&            family) {
    std::lock_guard<dxvk::mutex> lock(m_viewFormatMutex);

    for (const auto& list : m_viewFormatLists) {
      if (list->info.viewFormatCount == family.FormatCount
       && std::equal(family.Formats, family.Formats + family.FormatCount, list->formats.begin()))
        return &list->info;
    }

    auto list = std::make_unique<ViewFormatList>();
    std::copy(family.Formats, family.Formats + family.FormatCount, list->formats.begin());
    list->info.viewFormatCount = family.FormatCount;
    list->info.pViewFormats    = list->formats.data();

    m_viewFormatLists.push_back(std::move(list));
    return &m_viewFormatLists.back()->info;
  }

}
