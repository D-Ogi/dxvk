// Copyright (c) 2026 D-Ogi
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Offline positive control for amdgpu_wddm_dxvk.dll (engine ABI 1.4) on any Vulkan 1.3 GPU. No window; exits.
//
// Plays the UMD shell: owns the VkInstance and VkDevice (E1), creates the device from the engine's
// requirements, allocates the render target image itself (E5), and feeds shaders in DDI form: the token
// stream plus register-only signatures, with every semantic name thrown away. Checks the pixels of one
// clear and one draw, storage rotation, DXGI Blt onto an imported image, and that the engine's queue submissions, waits, allocations and
// object creation all ran on the calling thread (E2), by wrapping the Vulkan entry points it is given.
//
// Usage: amdgpu_wddm_dxvk_engine_test.exe <path to amdgpu_wddm_dxvk.dll> [adapter substring] [--icd <path>]
//        [--bench] [--bench-tiling] [--bench-shaders <dir> [--bench-pattern load|stream|loader]] [--keep-shader-cache]
// Exit code 0 = all checks passed. --bench adds a CPU-bound draw benchmark that prints timings (see RunBench).
// --bench-tiling adds a GPU benchmark of LINEAR against OPTIMAL render targets (see RunTilingBench).
// --bench-shaders creates and draws the *.dxbc programs of a directory and prints what shader creation costs
// the calling thread and the frames (see RunShaderBench).
// --icd loads that Vulkan driver DLL directly, as the UMD shell loads its bc250radv.dll, instead of going
// through the Vulkan loader (vulkan-1.dll). Either way the "icd:" lines name every loaded driver and its SHA-256.
// --cache-root <absolute directory> is required. The harness stubs only the loaded engine's
// LocalAppData service to keep cache files there, and observes its unchanged file I/O. The shipped
// policy and cache execute in both flavours; cache checks never depend on a log line.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <bcrypt.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <KnownFolders.h>
#include <vulkan/vulkan.h>

#include "bc250_dxvk_engine.h"

#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <filesystem>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {

  int g_failures = 0;

  // The shader bench's loader pattern also calls the engine from a second test thread, as a game's loading
  // thread does, one thread inside the engine at a time as the runtime enforces without FREETHREADED. E2 then
  // means: Vulkan calls and shell services only on the test's two threads, never on an engine thread.
  thread_local bool t_secondCaller = false;

  bool IsCallerThread(DWORD caller) {
    return t_secondCaller || GetCurrentThreadId() == caller;
  }

  void Check(bool ok, const char* what) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
      g_failures++;
  }

  bool CheckHr(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
      std::printf("FAIL  %s: hr=0x%08lX\n", what, static_cast<unsigned long>(hr));
      g_failures++;
      return false;
    }
    std::printf("ok    %s\n", what);
    return true;
  }

  // Process-local OS dependency stub for the unmodified shipped engine. Only its LocalAppData
  // lookup is redirected; token admission remains production code. File observers delegate every
  // operation unchanged and count only handles below this test's directory. No registry/profile
  // mutation, cache override in the driver, or log-dependent test admission is involved.
  struct CacheProbe {
    struct Import { ULONG_PTR* slot; ULONG_PTR saved; };
    std::vector<Import> imports;
    std::filesystem::path root;
    static inline CacheProbe* active = nullptr;
    static inline std::atomic<uint64_t> binReadBytes{0}, writeBytes{0}, folders{0};
    using FolderFn = HRESULT (WINAPI*)(REFGUID,DWORD,HANDLE,PWSTR*);
    using ReadFn = BOOL (WINAPI*)(HANDLE,LPVOID,DWORD,LPDWORD,LPOVERLAPPED);
    using WriteFn = BOOL (WINAPI*)(HANDLE,LPCVOID,DWORD,LPDWORD,LPOVERLAPPED);
    static inline FolderFn folder = nullptr;
    static inline ReadFn read = nullptr;
    static inline WriteFn write = nullptr;

    static HRESULT WINAPI Folder(REFGUID id,DWORD flags,HANDLE token,PWSTR* path) {
      if (!IsEqualGUID(id,FOLDERID_LocalAppData)) return folder(id,flags,token,path);
      if (!active || !path || !token || token==INVALID_HANDLE_VALUE) return E_INVALIDARG;
      const auto value=active->root.wstring();
      *path=static_cast<PWSTR>(CoTaskMemAlloc((value.size()+1)*sizeof(wchar_t)));
      if (!*path) return E_OUTOFMEMORY;
      std::memcpy(*path,value.c_str(),(value.size()+1)*sizeof(wchar_t));
      ++folders;return S_OK;
    }
    static bool IsCache(HANDLE handle,bool binary) {
      wchar_t name[32768];
      DWORD size=GetFinalPathNameByHandleW(handle,name,DWORD(std::size(name)),FILE_NAME_NORMALIZED);
      if (!active || !size || size>=std::size(name)) return false;
      std::wstring value(name,size);
      if (value.rfind(L"\\\\?\\",0)==0) value.erase(0,4);
      auto prefix=active->root.wstring()+L"\\";
      if (value.size()<prefix.size() || _wcsnicmp(value.c_str(),prefix.c_str(),prefix.size())) return false;
      const std::wstring suffix=binary ? L".dxvk.bin" : L".dxvk.";
      return binary ? value.size()>=suffix.size() && value.compare(value.size()-suffix.size(),suffix.size(),suffix)==0
                    : value.find(suffix)!=std::wstring::npos;
    }
    static BOOL WINAPI Read(HANDLE h,LPVOID p,DWORD n,LPDWORD done,LPOVERLAPPED ov) {
      BOOL result=read(h,p,n,done,ov);DWORD error=GetLastError();
      if (result && done && IsCache(h,true)) binReadBytes+=*done;
      SetLastError(error);return result;
    }
    static BOOL WINAPI Write(HANDLE h,LPCVOID p,DWORD n,LPDWORD done,LPOVERLAPPED ov) {
      BOOL result=write(h,p,n,done,ov);DWORD error=GetLastError();
      if (result && done && IsCache(h,false)) writeBytes+=*done;
      SetLastError(error);return result;
    }
    bool install(HMODULE module,const std::filesystem::path& directory) {
      root=std::filesystem::absolute(directory).lexically_normal();
      if (root==root.root_path()) return false;
      active=this;
      auto base=reinterpret_cast<BYTE*>(module);
      auto dos=reinterpret_cast<IMAGE_DOS_HEADER*>(base);
      auto nt=reinterpret_cast<IMAGE_NT_HEADERS*>(base+dos->e_lfanew);
      auto desc=reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base+nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
      for (;desc->Name;++desc) {
        if (!desc->OriginalFirstThunk) continue;
        auto names=reinterpret_cast<IMAGE_THUNK_DATA*>(base+desc->OriginalFirstThunk);
        auto values=reinterpret_cast<IMAGE_THUNK_DATA*>(base+desc->FirstThunk);
        for (;names->u1.AddressOfData;++names,++values) {
          if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
          auto name=reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base+names->u1.AddressOfData)->Name;
          ULONG_PTR replacement=0;
          if (!std::strcmp(reinterpret_cast<char*>(name),"SHGetKnownFolderPath")) {
            folder=reinterpret_cast<FolderFn>(values->u1.Function);replacement=reinterpret_cast<ULONG_PTR>(&Folder);
          } else if (!std::strcmp(reinterpret_cast<char*>(name),"ReadFile")) {
            read=reinterpret_cast<ReadFn>(values->u1.Function);replacement=reinterpret_cast<ULONG_PTR>(&Read);
          } else if (!std::strcmp(reinterpret_cast<char*>(name),"WriteFile")) {
            write=reinterpret_cast<WriteFn>(values->u1.Function);replacement=reinterpret_cast<ULONG_PTR>(&Write);
          }
          if (!replacement) continue;
          DWORD old=0,unused=0;
          if (!VirtualProtect(&values->u1.Function,sizeof(ULONG_PTR),PAGE_READWRITE,&old)) return false;
          imports.push_back({&values->u1.Function,values->u1.Function});
          values->u1.Function=replacement;
          if (!VirtualProtect(&values->u1.Function,sizeof(ULONG_PTR),old,&unused)) return false;
        }
      }
      return folder && read && write && imports.size()==3;
    }
    bool restore() {
      bool good=true;
      for (auto it=imports.rbegin();it!=imports.rend();++it) {
        DWORD old=0,unused=0;
        if (!VirtualProtect(it->slot,sizeof(ULONG_PTR),PAGE_READWRITE,&old)) { good=false;continue; }
        *it->slot=it->saved;
        good=VirtualProtect(it->slot,sizeof(ULONG_PTR),old,&unused)!=FALSE && good;
      }
      imports.clear();active=nullptr;return good;
    }
    ~CacheProbe() { restore(); }
    static void resetCounts() { binReadBytes=0;writeBytes=0; }
    std::vector<std::filesystem::path> files(const char* extension) const {
      std::vector<std::filesystem::path> result;
      if (!std::filesystem::exists(root)) return result;
      for (const auto& item:std::filesystem::recursive_directory_iterator(root))
        if (item.is_regular_file() && item.path().extension()==extension) result.push_back(item.path());
      return result;
    }
    bool damageBins() const {
      auto bins=files(".bin");
      if (bins.empty()) return false;
      for (const auto& path:bins) {
        auto size=std::filesystem::file_size(path);
        if (!size || size>384ull*1024*1024) return false;
        std::fstream f(path,std::ios::binary|std::ios::in|std::ios::out);
        std::array<char,4096> bad;
        bad.fill(static_cast<char>(static_cast<unsigned char>(0xa5u)));
        while(size) { auto n=std::min<uint64_t>(size,bad.size());f.write(bad.data(),std::streamsize(n));size-=n; }
        if (!f) return false;
      }
      return true;
    }
  };

  // ---- shell services -------------------------------------------------------------------------

  struct Shell {
    CRITICAL_SECTION      queueLock;
    DWORD                 mainThread     = 0;
    std::atomic<uint32_t> lockCalls      { 0u };
    std::atomic<uint32_t> foreignCalls   { 0u };
    std::atomic<uint32_t> logLines       { 0u };
    std::atomic<uint32_t> foreignLogs    { 0u };
    std::atomic<uint32_t> malformedLogs  { 0u };
    // 1.7 (BD-327): WorkerScope calls, and the threads that entered and did not leave yet
    std::mutex            scopeMutex;
    std::set<DWORD>       scopeThreads;
    std::atomic<uint32_t> scopeEnters    { 0u };
    std::atomic<uint32_t> scopeLeaves    { 0u };
    std::atomic<uint32_t> scopeOnCaller  { 0u };
    std::atomic<uint32_t> scopeUnpaired  { 0u };
    // 1.8 (BD-373): ResolveMemory calls, and the events of MemoryEvents in their order
    std::atomic<uint32_t> resolveCalls   { 0u };
    std::atomic<uint32_t> resolveForeign { 0u };
    std::mutex            memoryMutex;
    std::vector<BC250_DXVK_MEMORY_EVENT> memoryEvents;
    std::vector<std::string> errors;
    std::vector<std::string> lines;

    std::vector<BC250_DXVK_MEMORY_EVENT> TakeMemoryEvents() {
      std::lock_guard<std::mutex> lock(memoryMutex);
      std::vector<BC250_DXVK_MEMORY_EVENT> result;
      result.swap(memoryEvents);
      return result;
    }

    bool HasError(const char* text) const {
      for (const auto& e : errors) {
        if (e.find(text) != std::string::npos)
          return true;
      }

      return false;
    }
  };

  void APIENTRY QueueLock(void* shell, BOOL lock) {
    auto s = static_cast<Shell*>(shell);
    s->lockCalls++;

    if (!IsCallerThread(s->mainThread))
      s->foreignCalls++;

    if (lock)
      EnterCriticalSection(&s->queueLock);
    else
      LeaveCriticalSection(&s->queueLock);
  }

  // 1.8 (BD-373): a test shell has no kernel allocations; the memory handle stands for one of 1 GiB
  UINT64 APIENTRY ResolveMemory(void* shell, VkDeviceMemory memory, UINT64* bytes) {
    auto s = static_cast<Shell*>(shell);
    s->resolveCalls++;

    if (!IsCallerThread(s->mainThread))
      s->resolveForeign++;

    *bytes = UINT64(1u) << 30;
    return (UINT64)(memory);
  }

  void APIENTRY MemoryEvents(void* shell, const BC250_DXVK_MEMORY_EVENT* events, UINT32 count) {
    auto s = static_cast<Shell*>(shell);
    std::lock_guard<std::mutex> lock(s->memoryMutex);
    s->memoryEvents.insert(s->memoryEvents.end(), events, events + count);
  }

  // 1.7 (BD-327): a pipeline worker enters once when it starts and leaves once on the same thread before it ends
  void APIENTRY WorkerScope(void* shell, BOOL enter) {
    auto s = static_cast<Shell*>(shell);

    if (IsCallerThread(s->mainThread))
      s->scopeOnCaller++;

    std::lock_guard<std::mutex> lock(s->scopeMutex);
    const DWORD tid = GetCurrentThreadId();

    if (enter) {
      s->scopeEnters++;

      if (!s->scopeThreads.insert(tid).second)
        s->scopeUnpaired++;
    } else {
      s->scopeLeaves++;

      if (!s->scopeThreads.erase(tid))
        s->scopeUnpaired++;
    }
  }

  void APIENTRY Log(void* shell, UINT32 level, const char* message) {
    auto s = static_cast<Shell*>(shell);
    s->logLines++;

    if (!IsCallerThread(s->mainThread))
      s->foreignLogs++;

    if (level < 1u || level > 4u || std::strchr(message, '\n'))
      s->malformedLogs++;

    // Called with the engine's log lock held, so no other Log call runs concurrently
    if (level == 1u)
      s->errors.push_back(message);

    s->lines.push_back(std::to_string(level) + ": " + message);

    // Errors and warnings go to the receipt at once. The rest is kept for engine_sink.log: stdout is
    // unbuffered, and a write per line into a redirected pipe costs milliseconds, which would swamp
    // the timings.
    if (level <= 2u)
      std::printf("engine[%u]: %s\n", level, message);
  }

  // The engine's log file for this executable, as DXVK names it (Logger::getFileName, with the logger name of
  // ddi_engine.cpp): <DXVK_LOG_PATH>/<exe base name>_amdgpu_wddm_dxvk.log
  std::string EngineLogFile() {
    char dir[MAX_PATH] = { };
    char exe[MAX_PATH] = { };

    if (!GetEnvironmentVariableA("DXVK_LOG_PATH", dir, MAX_PATH) || !GetModuleFileNameA(nullptr, exe, MAX_PATH))
      return std::string();

    std::string name = exe;
    name = name.substr(name.find_last_of("\\/") + 1u);
    name = name.substr(0u, name.rfind('.'));
    return std::string(dir) + "/" + name + "_amdgpu_wddm_dxvk.log";
  }

  std::string ReadFileText(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
  }

  // The amdgpu-wddm release flavour of the engine reads no DXVK_LOG_PATH and writes no log file (BD-167); the
  // name is absent from its DLL, which is what the bc250-win flavour gate checks.
  bool EngineReadsLogPath(const char* dllPath) {
    return ReadFileText(dllPath).find("DXVK_LOG_PATH") != std::string::npos;
  }

  // ---- Vulkan call census -------------------------------------------------------------------------

  // The engine resolves every Vulkan entry point through the vkGetInstanceProcAddr the shell hands it,
  // so the test can wrap the calls that E2 is about and record which thread makes them. Only the
  // engine's calls go through the wrappers; the test's own calls use the loader's pointers directly.
  DWORD g_callerThread = 0u;

  std::string ThreadName(DWORD tid);

  // DXVK's pipeline workers (dxvk-shader-*), which name themselves before any work. With
  // dxvk.compilePipelinesOnWorkers they create pipelines outside an engine call, E2's one exception (BD-216).
  bool IsPipelineWorker() {
    thread_local int known = -1;

    if (known < 0)
      known = ThreadName(GetCurrentThreadId()).rfind("dxvk-shader-", 0u) == 0u ? 1 : 0;

    return known == 1;
  }

  struct VkCallStats {
    std::atomic<uint32_t> calls   { 0u };
    std::atomic<uint32_t> worker  { 0u };   // from a pipeline worker
    std::atomic<uint32_t> foreign { 0u };   // from any other thread
  };

  template<int Id, typename Fn>
  struct VkHook;

  template<int Id, typename R, typename... A>
  struct VkHook<Id, R (VKAPI_PTR*)(A...)> {
    static inline VkCallStats stats;
    static inline R (VKAPI_PTR* real)(A...) = nullptr;

    static R VKAPI_CALL Call(A... args) {
      stats.calls++;

      if (!IsCallerThread(g_callerThread)) {
        if (IsPipelineWorker())
          stats.worker++;
        else
          stats.foreign++;
      }

      return real(args...);
    }

    // Instance and device queries may both return the function; either pointer is valid for our one device
    static PFN_vkVoidFunction Install(PFN_vkVoidFunction fn) {
      real = reinterpret_cast<R (VKAPI_PTR*)(A...)>(fn);
      return reinterpret_cast<PFN_vkVoidFunction>(&Call);
    }
  };

  struct VkHookEntry {
    const char*           name;
    PFN_vkVoidFunction  (*install)(PFN_vkVoidFunction);
    const VkCallStats*    stats;
  };

  // One entry per line: the line number keeps aliases with the same type apart
#define BC250_VK_HOOK(fn) { #fn, &VkHook<__LINE__, PFN_##fn>::Install, &VkHook<__LINE__, PFN_##fn>::stats }

  const VkHookEntry g_vkHooks[] = {
    BC250_VK_HOOK(vkQueueSubmit),
    BC250_VK_HOOK(vkQueueSubmit2),
    BC250_VK_HOOK(vkQueueSubmit2KHR),
    BC250_VK_HOOK(vkQueueWaitIdle),
    BC250_VK_HOOK(vkDeviceWaitIdle),
    BC250_VK_HOOK(vkWaitSemaphores),
    BC250_VK_HOOK(vkWaitSemaphoresKHR),
    BC250_VK_HOOK(vkGetSemaphoreCounterValue),
    BC250_VK_HOOK(vkGetSemaphoreCounterValueKHR),
    BC250_VK_HOOK(vkWaitForFences),
    BC250_VK_HOOK(vkGetFenceStatus),
    BC250_VK_HOOK(vkAllocateMemory),
    BC250_VK_HOOK(vkFreeMemory),
    BC250_VK_HOOK(vkMapMemory),
    BC250_VK_HOOK(vkCreateBuffer),
    BC250_VK_HOOK(vkDestroyBuffer),
    BC250_VK_HOOK(vkCreateImage),
    BC250_VK_HOOK(vkDestroyImage),
    BC250_VK_HOOK(vkCreateImageView),
    BC250_VK_HOOK(vkCreateShaderModule),
    BC250_VK_HOOK(vkCreateGraphicsPipelines),
    BC250_VK_HOOK(vkCreateComputePipelines),
    BC250_VK_HOOK(vkDestroyPipeline),
    BC250_VK_HOOK(vkCreateDescriptorSetLayout),
    BC250_VK_HOOK(vkCreatePipelineLayout),
    BC250_VK_HOOK(vkGetShaderModuleCreateInfoIdentifierEXT),
    BC250_VK_HOOK(vkAllocateCommandBuffers),
    BC250_VK_HOOK(vkBeginCommandBuffer),
    BC250_VK_HOOK(vkEndCommandBuffer),
    BC250_VK_HOOK(vkResetCommandPool),
  };

#undef BC250_VK_HOOK

  PFN_vkGetInstanceProcAddr g_realGetInstanceProcAddr = nullptr;
  PFN_vkGetDeviceProcAddr   g_realGetDeviceProcAddr   = nullptr;

  PFN_vkVoidFunction HookVk(const char* name, PFN_vkVoidFunction fn) {
    if (fn && name) {
      for (const auto& e : g_vkHooks) {
        if (!std::strcmp(e.name, name))
          return e.install(fn);
      }
    }

    return fn;
  }

  PFN_vkVoidFunction HookVkClassified(const char* name, PFN_vkVoidFunction fn);

  PFN_vkVoidFunction VKAPI_CALL HookedGetDeviceProcAddr(VkDevice device, const char* name) {
    return HookVkClassified(name, g_realGetDeviceProcAddr(device, name));
  }

  // BD-452: optional host-side probe for the private BC-250 TIR pipeline contract.
  // Off by default so the main device proves no private struct is chained on standard drivers / VVL;
  // enabled only for the dedicated TIR contract verification device.
  constexpr VkStructureType kBc250TirStructureType = static_cast<VkStructureType>(0x7fbc2503u);

  struct TestBc250TirPipelineInfo {
    VkStructureType sType;
    const void*     pNext;
    uint32_t        revision;
    uint32_t        forcedSamples;
    uint32_t        outputSamples;
    uint32_t        outputMask;
  };

  struct TirCapture {
    uint32_t                           revision             = 0u;
    uint32_t                           forcedSamples        = 0u;
    uint32_t                           outputSamples        = 0u;
    uint32_t                           outputMask           = 0u;
    bool                               isLibrary            = false;
    bool                               isLinked             = false;
    VkSampleCountFlagBits              rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkConservativeRasterizationModeEXT conservativeMode     = VK_CONSERVATIVE_RASTERIZATION_MODE_DISABLED_EXT;
    uint32_t                           colorAttachmentCount = 0u;
    bool                               hasDepthOrStencil    = false;
  };

  bool                     g_advertiseTirContract = false;
  std::atomic<uint32_t>    g_tirQueryCalls        { 0u };
  std::atomic<uint32_t>    g_tirStructsSeen       { 0u };
  std::mutex               g_tirMutex;
  std::vector<TirCapture>  g_tirCaptures;

  VkResult VKAPI_CALL FakeBc250TirQuery(VkPhysicalDevice physicalDevice, uint32_t revision, size_t structSize) {
    (void)physicalDevice;
    g_tirQueryCalls++;
    if (revision == 1u && structSize == sizeof(TestBc250TirPipelineInfo))
      return VK_SUCCESS;
    return VK_ERROR_FEATURE_NOT_PRESENT;
  }

  PFN_vkVoidFunction VKAPI_CALL HookedGetInstanceProcAddr(VkInstance instance, const char* name) {
    if (g_advertiseTirContract && instance == VK_NULL_HANDLE && name
     && !std::strcmp(name, "bc250GetTargetIndependentRasterizationContract"))
      return reinterpret_cast<PFN_vkVoidFunction>(&FakeBc250TirQuery);

    PFN_vkVoidFunction fn = g_realGetInstanceProcAddr(instance, name);

    if (!fn || !name)
      return fn;

    if (!std::strcmp(name, "vkGetInstanceProcAddr"))
      return reinterpret_cast<PFN_vkVoidFunction>(&HookedGetInstanceProcAddr);

    if (!std::strcmp(name, "vkGetDeviceProcAddr")) {
      g_realGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(fn);
      return reinterpret_cast<PFN_vkVoidFunction>(&HookedGetDeviceProcAddr);
    }

    return HookVkClassified(name, fn);
  }

  const VkCallStats& HookStats(const char* name) {
    for (const auto& e : g_vkHooks) {
      if (!std::strcmp(e.name, name))
        return *e.stats;
    }

    std::abort();
  }

  // Graphics pipelines by kind: with pipeline libraries, a draw with new state fast-links a base pipeline,
  // and inline mode must leave the optimized variant for SubmitForPresent.
  struct PipelineKinds {
    uint32_t libraries = 0u;   // LIBRARY flag: shader, vertex input and fragment output parts
    uint32_t fastLinks = 0u;   // linked from libraries without link-time optimization
    uint32_t optimized = 0u;   // monolithic, or linked with link-time optimization
    double   libraryMs = 0.0;  // wall time of the calls that created libraries, in the driver
    double   linkMs    = 0.0;  // the same for fast links
    double   optimizedMs = 0.0;
    uint32_t refused   = 0u;   // pipeline workers only: creates that the test refused (g_refuseWorkerPipelines)
  };

  PipelineKinds g_pipelineKinds;
  thread_local PipelineKinds* t_pipelineKinds = &g_pipelineKinds;   // the loader thread counts its own
  PFN_vkCreateGraphicsPipelines g_hookedCreateGraphicsPipelines = nullptr;

  // The pipeline workers' sums, which several workers add to at once
  std::mutex    g_workerKindsMutex;
  PipelineKinds g_workerKinds;

  PipelineKinds WorkerKinds() {
    std::lock_guard lock(g_workerKindsMutex);
    return g_workerKinds;
  }

  // ENGINE_TEST_REFUSE_WORKER_PIPELINES=1 (read by this test, not by the engine) fails every graphics pipeline
  // create of a pipeline worker with VK_ERROR_OUT_OF_DEVICE_MEMORY before the driver sees it. On the BC-250 the
  // shell refuses a worker's runtime callbacks, so a worker create that needs a new shader arena fails that way;
  // the engine must then repeat the compile on the calling thread.
  bool g_refuseWorkerPipelines = false;

  // How the engine compiles in this run, from DXVK_CONFIG as DXVK reads it and the variable above
  enum class CompileMode { CallingThread, Workers, RefusedWorkers };

  bool TranslationOnWorkersOff();
  bool ConfigSays(const char* setting);

  CompileMode PipelineCompileMode() {
    if (TranslationOnWorkersOff() || ConfigSays("dxvk.compilepipelinesonworkers=false"))
      return CompileMode::CallingThread;

    return g_refuseWorkerPipelines ? CompileMode::RefusedWorkers : CompileMode::Workers;
  }

  double QpcMs() {
    static const double freq = [] {
      LARGE_INTEGER f;
      QueryPerformanceFrequency(&f);
      return double(f.QuadPart);
    } ();

    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return 1e3 * double(t.QuadPart) / freq;
  }

  VkResult VKAPI_CALL ClassifyGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t count,
      const VkGraphicsPipelineCreateInfo* infos, const VkAllocationCallbacks* allocator, VkPipeline* pipelines) {
    const bool worker = IsPipelineWorker();

    if (worker && g_refuseWorkerPipelines) {
      for (uint32_t i = 0u; i < count; i++)
        pipelines[i] = VK_NULL_HANDLE;

      std::lock_guard lock(g_workerKindsMutex);
      g_workerKinds.refused += count;
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    PipelineKinds workerKinds;
    PipelineKinds& kinds = worker ? workerKinds : *t_pipelineKinds;
    double* time = nullptr;

    std::vector<VkGraphicsPipelineCreateInfo> strippedInfos;
    std::vector<VkPipelineCreateFlags2CreateInfo> strippedFlags;
    bool strippedAny = false;

    for (uint32_t i = 0u; i < count; i++) {
      VkPipelineCreateFlags2 flags = infos[i].flags;
      bool linked = false;
      const TestBc250TirPipelineInfo* tir = nullptr;
      const VkPipelineRenderingCreateInfo* rtInfo = nullptr;

      for (auto s = static_cast<const VkBaseInStructure*>(infos[i].pNext); s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO)
          flags = reinterpret_cast<const VkPipelineCreateFlags2CreateInfo*>(s)->flags;
        else if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR)
          linked = reinterpret_cast<const VkPipelineLibraryCreateInfoKHR*>(s)->libraryCount != 0u;
        else if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO)
          rtInfo = reinterpret_cast<const VkPipelineRenderingCreateInfo*>(s);
        else if (s->sType == kBc250TirStructureType)
          tir = reinterpret_cast<const TestBc250TirPipelineInfo*>(s);
      }

      if (tir) {
        g_tirStructsSeen++;
        TirCapture cap;
        cap.revision      = tir->revision;
        cap.forcedSamples = tir->forcedSamples;
        cap.outputSamples = tir->outputSamples;
        cap.outputMask    = tir->outputMask;
        cap.isLibrary     = (flags & VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR) != 0u;
        cap.isLinked      = linked;
        if (infos[i].pMultisampleState)
          cap.rasterizationSamples = infos[i].pMultisampleState->rasterizationSamples;
        if (infos[i].pRasterizationState) {
          for (auto rs = static_cast<const VkBaseInStructure*>(infos[i].pRasterizationState->pNext); rs; rs = rs->pNext) {
            if (rs->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_CONSERVATIVE_STATE_CREATE_INFO_EXT)
              cap.conservativeMode = reinterpret_cast<const VkPipelineRasterizationConservativeStateCreateInfoEXT*>(rs)->conservativeRasterizationMode;
          }
        }
        if (rtInfo) {
          cap.colorAttachmentCount = rtInfo->colorAttachmentCount;
          cap.hasDepthOrStencil = rtInfo->depthAttachmentFormat != VK_FORMAT_UNDEFINED
                               || rtInfo->stencilAttachmentFormat != VK_FORMAT_UNDEFINED;
        }
        {
          std::lock_guard lock(g_tirMutex);
          g_tirCaptures.push_back(cap);
        }

        if (!strippedAny) {
          strippedInfos.assign(infos, infos + count);
          strippedFlags.resize(count);
          strippedAny = true;
        }

        auto head = static_cast<const VkBaseInStructure*>(strippedInfos[i].pNext);
        if (head && head->sType == kBc250TirStructureType) {
          strippedInfos[i].pNext = tir->pNext;
        } else if (head && head->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO) {
          strippedFlags[i] = *reinterpret_cast<const VkPipelineCreateFlags2CreateInfo*>(head);
          if (strippedFlags[i].pNext == tir)
            strippedFlags[i].pNext = tir->pNext;
          strippedInfos[i].pNext = &strippedFlags[i];
        }
      }

      if (flags & VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR) {
        kinds.libraries++;
        time = time ? time : &kinds.libraryMs;
      } else if (linked && !(flags & VK_PIPELINE_CREATE_2_LINK_TIME_OPTIMIZATION_BIT_EXT)) {
        kinds.fastLinks++;
        time = time ? time : &kinds.linkMs;
      } else {
        kinds.optimized++;
        time = time ? time : &kinds.optimizedMs;
      }
    }

    // The engine makes these calls on a test thread inside an engine call (E2), each with its own sums, or on a
    // pipeline worker (BD-216), whose sums go to g_workerKinds
    double t0 = QpcMs();
    VkResult vr = g_hookedCreateGraphicsPipelines(device, cache, count,
      strippedAny ? strippedInfos.data() : infos, allocator, pipelines);

    if (time)
      *time += QpcMs() - t0;

    if (worker) {
      std::lock_guard lock(g_workerKindsMutex);
      g_workerKinds.libraries   += workerKinds.libraries;
      g_workerKinds.fastLinks   += workerKinds.fastLinks;
      g_workerKinds.optimized   += workerKinds.optimized;
      g_workerKinds.libraryMs   += workerKinds.libraryMs;
      g_workerKinds.linkMs      += workerKinds.linkMs;
      g_workerKinds.optimizedMs += workerKinds.optimizedMs;
    }

    return vr;
  }

  // BD-214: a GPU that is behind while the engine looks. While the hold is on, the engine reads no timeline
  // semaphore value above the one it read last before the hold, so the GPU work it submits then looks unfinished
  // to it; the true values come back with the end of the hold. The engine's queue reads these values to retire
  // submissions without waiting (finishInline); its waits stay real.
  struct CounterHold {
    std::mutex                      mutex;
    bool                            on = false;
    std::map<VkSemaphore, uint64_t> seen;
    std::map<VkSemaphore, uint64_t> held;
  };

  CounterHold g_counterHold;
  PFN_vkGetSemaphoreCounterValue g_hookedGetSemaphoreCounterValue = nullptr;
  PFN_vkGetSemaphoreCounterValue g_hookedGetSemaphoreCounterValueKHR = nullptr;

  void HoldCounters(bool on) {
    std::lock_guard lock(g_counterHold.mutex);

    if (on)
      g_counterHold.held = g_counterHold.seen;

    g_counterHold.on = on;
  }

  VkResult HeldCounterValue(PFN_vkGetSemaphoreCounterValue fn, VkDevice device, VkSemaphore semaphore, uint64_t* value) {
    VkResult vr = fn(device, semaphore, value);

    if (vr != VK_SUCCESS)
      return vr;

    std::lock_guard lock(g_counterHold.mutex);

    if (g_counterHold.on) {
      auto entry = g_counterHold.held.find(semaphore);
      *value = std::min(*value, entry != g_counterHold.held.end() ? entry->second : 0u);
    } else {
      g_counterHold.seen[semaphore] = *value;
    }

    return vr;
  }

  VkResult VKAPI_CALL HeldGetSemaphoreCounterValue(VkDevice device, VkSemaphore semaphore, uint64_t* value) {
    return HeldCounterValue(g_hookedGetSemaphoreCounterValue, device, semaphore, value);
  }

  VkResult VKAPI_CALL HeldGetSemaphoreCounterValueKHR(VkDevice device, VkSemaphore semaphore, uint64_t* value) {
    return HeldCounterValue(g_hookedGetSemaphoreCounterValueKHR, device, semaphore, value);
  }

  PFN_vkVoidFunction HookVkClassified(const char* name, PFN_vkVoidFunction fn) {
    fn = HookVk(name, fn);

    if (fn && name && !std::strcmp(name, "vkCreateGraphicsPipelines")) {
      g_hookedCreateGraphicsPipelines = reinterpret_cast<PFN_vkCreateGraphicsPipelines>(fn);
      return reinterpret_cast<PFN_vkVoidFunction>(&ClassifyGraphicsPipelines);
    }

    // The census hook stays in the chain: the held value goes through it, so E2 still counts these calls
    if (fn && name && !std::strcmp(name, "vkGetSemaphoreCounterValue")) {
      g_hookedGetSemaphoreCounterValue = reinterpret_cast<PFN_vkGetSemaphoreCounterValue>(fn);
      return reinterpret_cast<PFN_vkVoidFunction>(&HeldGetSemaphoreCounterValue);
    }

    if (fn && name && !std::strcmp(name, "vkGetSemaphoreCounterValueKHR")) {
      g_hookedGetSemaphoreCounterValueKHR = reinterpret_cast<PFN_vkGetSemaphoreCounterValue>(fn);
      return reinterpret_cast<PFN_vkVoidFunction>(&HeldGetSemaphoreCounterValueKHR);
    }

    return fn;
  }

  // ---- threads ----------------------------------------------------------------------------------

  std::set<DWORD> ProcessThreads() {
    std::set<DWORD> result;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);

    if (snap == INVALID_HANDLE_VALUE)
      return result;

    THREADENTRY32 te = { sizeof(te) };
    DWORD pid = GetCurrentProcessId();

    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
      if (te.th32OwnerProcessID == pid)
        result.insert(te.th32ThreadID);
    }

    CloseHandle(snap);
    return result;
  }

  using PFN_NtQueryInformationThread = LONG (WINAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);

  // Start address of a thread, to attribute it to a module (ThreadQuerySetWin32StartAddress = 9)
  void* ThreadStartAddress(DWORD tid) {
    static auto query = reinterpret_cast<PFN_NtQueryInformationThread>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));

    HANDLE h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, tid);
    void* start = nullptr;

    if (h && query)
      query(h, 9, &start, sizeof(start), nullptr);

    if (h)
      CloseHandle(h);

    return start;
  }

  std::string ModuleOf(void* address) {
    HMODULE module = nullptr;

    if (!address || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
        | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(address), &module))
      return "?";

    char name[MAX_PATH] = { };
    GetModuleBaseNameA(GetCurrentProcess(), module, name, MAX_PATH);
    return name;
  }

  // The name DXVK gives its threads (SetThreadDescription), as ASCII
  std::string ThreadName(DWORD tid) {
    HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
    std::string result;
    PWSTR name = nullptr;

    if (h && SUCCEEDED(GetThreadDescription(h, &name)) && name) {
      for (const wchar_t* c = name; *c; c++)
        result += *c < 0x80 ? char(*c) : '?';

      LocalFree(name);
    }

    if (h)
      CloseHandle(h);

    return result;
  }

  // The name of an engine thread. A DXVK thread names itself when it first runs (the pipeline workers at the
  // lowest priority), so a census can see a new thread before it has a name. Under full CPU load a ready thread
  // can wait some seconds for the CPU; Windows boosts a starved ready thread after about 4 s. One census waits
  // for its names until one shared deadline of 10 s; an empty result after that is a thread without a name.
  std::string EngineThreadName(DWORD tid, ULONGLONG deadline) {
    std::string result = ThreadName(tid);

    while (result.empty() && GetTickCount64() < deadline) {
      Sleep(10);
      result = ThreadName(tid);
    }

    return result;
  }

  constexpr ULONGLONG ThreadNameWaitMs = 10000u;

  // Threads that started in the engine DLL since a census, by name
  std::vector<std::string> EngineThreadsSince(const std::set<DWORD>& before) {
    std::vector<std::string> result;
    const ULONGLONG deadline = GetTickCount64() + ThreadNameWaitMs;

    for (DWORD tid : ProcessThreads()) {
      if (before.count(tid))
        continue;

      if (_stricmp(ModuleOf(ThreadStartAddress(tid)).c_str(), "amdgpu_wddm_dxvk.dll") == 0)
        result.push_back(EngineThreadName(tid, deadline));
    }

    return result;
  }

  // ---- engine statistics lines (r9) ----------------------------------------------------------------

  // Value of " key=" in the first line with the given prefix, or -1
  long long StatValue(const std::vector<std::string>& lines, const char* prefix, const char* key, size_t from = 0u) {
    std::string needle = std::string(" ") + key + "=";

    for (size_t i = from; i < lines.size(); i++) {
      const std::string& line = lines[i];

      if (line.find(prefix) == std::string::npos)
        continue;

      size_t pos = line.find(needle);

      if (pos == std::string::npos)
        return -1;

      return std::atoll(line.c_str() + pos + needle.size());
    }

    return -1;
  }

  bool HasLine(const std::vector<std::string>& lines, const char* text, size_t from = 0u) {
    for (size_t i = from; i < lines.size(); i++) {
      if (lines[i].find(text) != std::string::npos)
        return true;
    }

    return false;
  }

  // Whether DXVK_CONFIG holds a setting, given in lower case without spaces (as DXVK reads it)
  bool ConfigSays(const char* setting) {
    char config[1024] = { };

    if (!GetEnvironmentVariableA("DXVK_CONFIG", config, sizeof(config)))
      return false;

    std::string text = config;
    text.erase(std::remove(text.begin(), text.end(), ' '), text.end());
    std::transform(text.begin(), text.end(), text.begin(), [] (char c) { return char(std::tolower(c)); });
    return text.find(setting) != std::string::npos;
  }

  // Whether the configuration turns translation on workers off
  bool TranslationOnWorkersOff() {
    return ConfigSays("dxvk.translateshadersonworkers=false");
  }

  // ---- DDI-form shaders -------------------------------------------------------------------------

  // What the runtime gives a driver: the program tokens and signatures without names.
  struct DdiShader {
    Microsoft::WRL::ComPtr<ID3DBlob>        blob;
    const UINT*                             tokens = nullptr;
    std::vector<BC250_DXVK_SIGNATURE_ENTRY> input;
    std::vector<BC250_DXVK_SIGNATURE_ENTRY> output;
    std::vector<UINT>                       outputStreams;  // from reflection; the DDI entries carry 0
  };

  const UINT* FindProgramChunk(const void* dxbc, size_t size) {
    auto bytes = static_cast<const uint8_t*>(dxbc);
    uint32_t count = 0u;
    std::memcpy(&count, bytes + 28, 4);

    for (uint32_t i = 0u; i < count; i++) {
      uint32_t offset = 0u;
      std::memcpy(&offset, bytes + 32 + 4 * i, 4);

      if (offset + 8 > size)
        return nullptr;

      if (!std::memcmp(bytes + offset, "SHEX", 4) || !std::memcmp(bytes + offset, "SHDR", 4))
        return reinterpret_cast<const UINT*>(bytes + offset + 8);
    }

    return nullptr;
  }

  // D3D_NAME values below D3D_NAME_TARGET equal D3D10_SB_NAME; targets, depth and coverage have no
  // D3D10_SB_NAME, so the runtime passes UNDEFINED (targets) or no register (depth, coverage). Stream stays 0,
  // as in the D3D11_1DDIARG_SIGNATURE_ENTRY the shell receives.
  BC250_DXVK_SIGNATURE_ENTRY ToDdi(const D3D11_SIGNATURE_PARAMETER_DESC& p) {
    BC250_DXVK_SIGNATURE_ENTRY e = { };
    e.SystemValue   = p.SystemValueType < D3D_NAME_TARGET ? UINT(p.SystemValueType) : 0u;
    e.Register      = p.Register;
    e.Mask          = p.Mask;
    e.ComponentType = UINT(p.ComponentType);
    e.MinPrecision  = UINT(p.MinPrecision);
    return e;
  }

  // Tokens and signatures of the DXBC container in out->blob
  bool ReflectDdi(DdiShader* out) {
    out->tokens = FindProgramChunk(out->blob->GetBufferPointer(), out->blob->GetBufferSize());

    Microsoft::WRL::ComPtr<ID3D11ShaderReflection> reflection;
    HRESULT hr = D3DReflect(out->blob->GetBufferPointer(), out->blob->GetBufferSize(), IID_PPV_ARGS(&reflection));

    if (FAILED(hr) || !out->tokens)
      return false;

    D3D11_SHADER_DESC desc = { };
    reflection->GetDesc(&desc);

    for (UINT i = 0u; i < desc.InputParameters; i++) {
      D3D11_SIGNATURE_PARAMETER_DESC p = { };
      reflection->GetInputParameterDesc(i, &p);
      out->input.push_back(ToDdi(p));
    }

    for (UINT i = 0u; i < desc.OutputParameters; i++) {
      D3D11_SIGNATURE_PARAMETER_DESC p = { };
      reflection->GetOutputParameterDesc(i, &p);
      out->output.push_back(ToDdi(p));
      out->outputStreams.push_back(p.Stream);
    }

    return true;
  }

  bool CompileDdi(const char* source, const char* entry, const char* target, DdiShader* out) {
    Microsoft::WRL::ComPtr<ID3DBlob> errors;
    HRESULT hr = D3DCompile(source, std::strlen(source), entry, nullptr, nullptr, entry, target,
      D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &out->blob, &errors);

    if (FAILED(hr)) {
      std::printf("D3DCompile %s: %s\n", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
      return false;
    }

    return ReflectDdi(out);
  }

  // A compiled DXBC container from a file, as fxc writes it
  bool LoadDdi(const std::string& path, DdiShader* out) {
    std::string bytes = ReadFileText(path);

    if (bytes.size() < 32u || bytes.compare(0u, 4u, "DXBC") || FAILED(D3DCreateBlob(bytes.size(), &out->blob)))
      return false;

    std::memcpy(out->blob->GetBufferPointer(), bytes.data(), bytes.size());
    return ReflectDdi(out);
  }

  BC250_DXVK_SHADER_DESC MakeDesc(const DdiShader& s) {
    BC250_DXVK_SHADER_DESC d = { };
    d.Size              = sizeof(d);
    d.Code              = s.tokens;
    d.Input.Entries     = s.input.data();
    d.Input.NumEntries  = UINT(s.input.size());
    d.Output.Entries    = s.output.data();
    d.Output.NumEntries = UINT(s.output.size());
    return d;
  }

  // Semantic names are deliberately unusual: none of them can reach the engine.
  const char* g_hlsl = R"(
    struct VsOut {
      float4 pos : SV_Position;
      float3 col : QUUX7;
    };

    VsOut vs(float2 pos : FROB3, float3 col : ZORK1) {
      VsOut o;
      o.pos = float4(pos, 0.0f, 1.0f);
      o.col = col;
      return o;
    }

    float4 ps(VsOut i) : SV_Target {
      return float4(i.col, 1.0f);
    }
  )";

  // Two output streams. fxc allocates output registers per stream, so the value on stream 1 reuses o0.
  const char* g_streamsHlsl = R"(
    struct VsOut {
      float4 pos : SV_Position;
      float3 col : QUUX7;
    };

    struct Second {
      float4 value : BLARG2;
    };

    [maxvertexcount(2)]
    void gs(point VsOut i[1], inout PointStream<VsOut> first, inout PointStream<Second> second) {
      first.Append(i[0]);

      Second o;
      o.value = float4(i[0].col * 2.0f + 1.0f, i[0].pos.x + 5.0f);
      second.Append(o);
    }

    // The position is on stream 1, in the register that stream 0 has for its own value
    [maxvertexcount(2)]
    void gsPositionOnStream1(point VsOut i[1], inout PointStream<Second> first, inout PointStream<VsOut> second) {
      Second o;
      o.value = float4(i[0].col * 2.0f + 1.0f, i[0].pos.x + 5.0f);
      first.Append(o);
      second.Append(i[0]);
    }
  )";

  // ---- CPU-bound draw benchmark (--bench) ---------------------------------------------------------

  // Many small draws, each with a constant buffer update and a texture switch, as games issue them. Compares
  // the engine's inline mode (E2) with DXVK's worker threads (BC250DXVK_MEASURE_WORKER_THREADS=1) on one
  // machine. Prints numbers; not a pass/fail check.
  const char* g_benchHlsl = R"(
    cbuffer Draw : register(b0) {
      float4 offset;
      float4 tint;
    };

    Texture2D    tex  : register(t0);
    SamplerState samp : register(s0);

    struct VsOut {
      float4 pos : SV_Position;
      float3 col : QUUX7;
    };

    VsOut vs(float2 pos : FROB3, float3 col : ZORK1) {
      VsOut o;
      o.pos = float4(pos * 0.25f + offset.xy, 0.0f, 1.0f);
      o.col = col * tint.rgb;
      return o;
    }

    float4 ps(VsOut i) : SV_Target {
      return float4(i.col * tex.Sample(samp, i.pos.xy / 64.0f).rgb, 1.0f);
    }
  )";

  double ProcessCpuMs() {
    FILETIME created, exited, kernel, user;
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);

    auto ms = [] (const FILETIME& ft) {
      return double((uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime) / 1e4;
    };

    return ms(kernel) + ms(user);
  }

  void RunBench(IBc250DxvkDevice* engine, ID3D11Device* d3d, ID3D11DeviceContext* ctx, ID3D11Resource* rt,
      ID3D11RenderTargetView* rtv, ID3D11InputLayout* layout, ID3D11Buffer* vb, UINT stride, UINT size) {
    using Microsoft::WRL::ComPtr;
    constexpr UINT DrawsPerFrame = 1000u, WarmupFrames = 30u, Frames = 300u, Latency = 3u;

    DdiShader vsDdi, psDdi;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader>  ps;

    if (!CompileDdi(g_benchHlsl, "vs", "vs_5_0", &vsDdi) || !CompileDdi(g_benchHlsl, "ps", "ps_5_0", &psDdi)) {
      Check(false, "bench: compile shaders");
      return;
    }

    BC250_DXVK_SHADER_DESC vsDesc = MakeDesc(vsDdi);
    BC250_DXVK_SHADER_DESC psDesc = MakeDesc(psDdi);

    if (!CheckHr(engine->CreateShader(&vsDesc, IID_PPV_ARGS(&vs)), "bench: CreateShader (VS)")
     || !CheckHr(engine->CreateShader(&psDesc, IID_PPV_ARGS(&ps)), "bench: CreateShader (PS)"))
      return;

    D3D11_BUFFER_DESC cbDesc = { 32u, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE };
    ComPtr<ID3D11Buffer> cb;

    if (!CheckHr(d3d->CreateBuffer(&cbDesc, nullptr, &cb), "bench: CreateBuffer (constants)"))
      return;

    // Two textures to alternate between
    ComPtr<ID3D11ShaderResourceView> srv[2];

    for (UINT i = 0u; i < 2u; i++) {
      uint32_t texels[16];

      for (uint32_t& t : texels)
        t = i ? 0xff80c0ffu : 0xffffc080u;

      D3D11_TEXTURE2D_DESC td = { 4u, 4u, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, { 1u, 0u },
        D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE };
      D3D11_SUBRESOURCE_DATA data = { texels, 16u };
      ComPtr<ID3D11Texture2D> tex;

      if (!CheckHr(d3d->CreateTexture2D(&td, &data, &tex), "bench: CreateTexture2D")
       || !CheckHr(d3d->CreateShaderResourceView(tex.Get(), nullptr, &srv[i]), "bench: CreateShaderResourceView"))
        return;
    }

    D3D11_SAMPLER_DESC sd = { };
    sd.Filter         = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU       = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.AddressV       = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.AddressW       = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD         = D3D11_FLOAT32_MAX;
    ComPtr<ID3D11SamplerState> sampler;

    if (!CheckHr(d3d->CreateSamplerState(&sd, &sampler), "bench: CreateSamplerState"))
      return;

    ComPtr<ID3D11Query> events[Latency];
    D3D11_QUERY_DESC qd = { D3D11_QUERY_EVENT, 0u };

    for (auto& e : events) {
      if (!CheckHr(d3d->CreateQuery(&qd, &e), "bench: CreateQuery (event)"))
        return;
    }

    // The same vertex inputs as the test's first draw, so its layout and vertices fit
    ctx->ClearState();

    UINT offset = 0u;
    D3D11_VIEWPORT viewport = { 0.0f, 0.0f, float(size), float(size), 0.0f, 1.0f };
    ctx->IASetInputLayout(layout);
    ctx->IASetVertexBuffers(0u, 1u, &vb, &stride, &offset);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->RSSetViewports(1u, &viewport);

    ID3D11Buffer* cbs[] = { cb.Get() };
    ID3D11SamplerState* samplers[] = { sampler.Get() };
    ctx->VSSetShader(vs.Get(), nullptr, 0u);
    ctx->PSSetShader(ps.Get(), nullptr, 0u);
    ctx->VSSetConstantBuffers(0u, 1u, cbs);
    ctx->PSSetSamplers(0u, 1u, samplers);
    ctx->OMSetRenderTargets(1u, &rtv, nullptr);

    const float clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

    auto frame = [&] (UINT index) -> HRESULT {
      // Frame latency limit, like DXGI's maximum frame latency: wait for the frame issued Latency frames ago
      ID3D11Query* event = events[index % Latency].Get();

      if (index >= Latency) {
        ULONGLONG deadline = GetTickCount64() + 2000u;
        HRESULT hr;
        BOOL done = FALSE;

        while ((hr = ctx->GetData(event, &done, sizeof(done), 0u)) == S_FALSE) {
          if (GetTickCount64() > deadline)
            return E_FAIL;

          YieldProcessor();
        }

        if (FAILED(hr))
          return hr;
      }

      ctx->ClearRenderTargetView(rtv, clear);

      for (UINT d = 0u; d < DrawsPerFrame; d++) {
        D3D11_MAPPED_SUBRESOURCE mapped = { };
        HRESULT hr = ctx->Map(cb.Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped);

        if (FAILED(hr))
          return hr;

        const float constants[8] = {
          float(d % 7u) * 0.25f - 0.75f, float(d % 5u) * 0.25f - 0.5f, 0.0f, 0.0f,
          1.0f, 1.0f, 1.0f, 1.0f,
        };

        std::memcpy(mapped.pData, constants, sizeof(constants));
        ctx->Unmap(cb.Get(), 0u);

        ID3D11ShaderResourceView* view = srv[d & 1u].Get();
        ctx->PSSetShaderResources(0u, 1u, &view);
        ctx->Draw(3u, 0u);
      }

      ctx->End(event);
      return engine->SubmitForPresent(rt, 0u);
    };

    HRESULT hr = S_OK;

    for (UINT i = 0u; i < WarmupFrames && SUCCEEDED(hr); i++)
      hr = frame(i);

    LARGE_INTEGER freq, t0, t1;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    double cpu0 = ProcessCpuMs();

    for (UINT i = WarmupFrames; i < WarmupFrames + Frames && SUCCEEDED(hr); i++)
      hr = frame(i);

    if (SUCCEEDED(hr))
      hr = engine->WaitForResourceIdle(rt);

    QueryPerformanceCounter(&t1);
    double cpu1 = ProcessCpuMs();

    if (!CheckHr(hr, "bench: frames"))
      return;

    double wallUs = 1e6 * double(t1.QuadPart - t0.QuadPart) / double(freq.QuadPart) / Frames;
    double cpuUs  = 1e3 * (cpu1 - cpu0) / Frames;

#ifdef AMDGPU_WDDM_LAB_FLAVOUR
    char mode[8] = { };
    bool workers = GetEnvironmentVariableA("BC250DXVK_MEASURE_WORKER_THREADS", mode, sizeof(mode)) && mode[0] == '1';
#else
    bool workers = false;  // BD-167: a release engine has no measurement switch and always runs inline
#endif

    std::printf("      bench (%s): %u draws per frame, %u frames, latency %u: %.0f us wall, %.0f us process CPU "
      "per frame; %.2f us wall per draw\n", workers ? "DXVK worker threads" : "inline", DrawsPerFrame, Frames,
      Latency, wallUs, cpuUs, wallUs / DrawsPerFrame);
  }

  // ---- shader creation benchmark (--bench-shaders) -----------------------------------------------------

  // fxc-compiled vs_5_0 and ps_5_0 programs (*.dxbc in a directory, in name order) created in DDI form and drawn,
  // as a game creates and first uses its shaders. Each pixel program is drawn with the vertex program created
  // last before it; every vertex program has the same outputs and every pixel program the same inputs, so any
  // pair links. Pattern "load" creates all programs, then draws each pair once, a few new pairs per frame (a
  // loading screen, then the first frames of a level). Pattern "stream" creates a few programs per frame and
  // draws a pair first two frames after both programs were created (assets streamed in during play), among
  // pairs drawn before. Pattern "loader" draws the same way while a second thread creates every program as
  // fast as it can (a game's loading thread, as Rise of the Tomb Raider streams its shaders); a lock lets one
  // thread at a time into the engine, per call, as the runtime does for a driver without FREETHREADED.
  // Prints the wall time of each CreateShader on the creating thread, the present-to-present times, the
  // end-to-end time, and the driver's pipeline compiles per thread; the engine's stats lines at its release
  // add the translations. Numbers, not checks: the development PC says nothing absolute about the BC-250.
  struct Spread {
    size_t n = 0u;
    double mean = 0.0, p50 = 0.0, p95 = 0.0, max = 0.0, total = 0.0;
  };

  Spread SpreadOf(std::vector<double> v) {
    Spread s;
    s.n = v.size();

    if (v.empty())
      return s;

    std::sort(v.begin(), v.end());

    for (double x : v)
      s.total += x;

    s.mean = s.total / double(v.size());
    s.p50  = v[v.size() / 2u];
    s.p95  = v[std::min(v.size() - 1u, (v.size() * 95u) / 100u)];
    s.max  = v.back();
    return s;
  }

  void PrintSpread(const char* what, const Spread& s) {
    std::printf("      %s ms: n=%zu mean=%.3f p50=%.3f p95=%.3f max=%.3f total=%.1f\n",
      what, s.n, s.mean, s.p50, s.p95, s.max, s.total);
  }

  // Vertex buffer format for an input of a vertex program, from its signature entry
  DXGI_FORMAT InputFormat(const BC250_DXVK_SIGNATURE_ENTRY& e) {
    static const DXGI_FORMAT formats[3][4] = {
      { DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32B32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT },
      { DXGI_FORMAT_R32_UINT,  DXGI_FORMAT_R32G32_UINT,  DXGI_FORMAT_R32G32B32_UINT,  DXGI_FORMAT_R32G32B32A32_UINT  },
      { DXGI_FORMAT_R32_SINT,  DXGI_FORMAT_R32G32_SINT,  DXGI_FORMAT_R32G32B32_SINT,  DXGI_FORMAT_R32G32B32A32_SINT  },
    };

    UINT components = (e.Mask & 8u) ? 4u : (e.Mask & 4u) ? 3u : (e.Mask & 2u) ? 2u : 1u;
    UINT type = e.ComponentType == D3D_REGISTER_COMPONENT_UINT32 ? 1u
              : e.ComponentType == D3D_REGISTER_COMPONENT_SINT32 ? 2u : 0u;
    return formats[type][components - 1u];
  }

  // One test thread inside the engine at a time, per call, as the runtime enforces for a driver without
  // FREETHREADED, with a critical section as the runtime's; it is recursive, so a call may nest inside a held
  // scope. Each thread sums the time it waited for the other.
  thread_local double t_ddiWaitMs = 0.0;

  struct DdiCall {
    CRITICAL_SECTION* cs;

    explicit DdiCall(CRITICAL_SECTION* c) : cs(c) {
      if (!TryEnterCriticalSection(cs)) {
        double t0 = QpcMs();
        EnterCriticalSection(cs);
        t_ddiWaitMs += QpcMs() - t0;
      }
    }

    ~DdiCall() {
      LeaveCriticalSection(cs);
    }

    DdiCall             (const DdiCall&) = delete;
    DdiCall& operator = (const DdiCall&) = delete;
  };

  void RunShaderBench(IBc250DxvkDevice* engine, ID3D11Device* d3d, ID3D11DeviceContext* ctx, const std::string& dir,
      const std::string& pattern) {
    using Microsoft::WRL::ComPtr;
    constexpr UINT Size = 64u, Latency = 3u, VertexStride = 256u;
    constexpr UINT NewPairsPerFrame = 8u;                                 // load, loader
    constexpr UINT CreatesPerFrame = 4u, Lag = 2u, OldPairsPerFrame = 16u;  // stream; Lag, old pairs: loader
    constexpr double LoaderGapMs = 0.2;                                   // loader

    struct Program {
      std::string               name;
      DdiShader                 ddi;
      bool                      vertex = false;
      UINT                      createFrame = 0u;
      ComPtr<ID3D11DeviceChild> object;
      ComPtr<ID3D11InputLayout> layout;
    };

    // ---- corpus ----
    std::vector<std::string> files;
    WIN32_FIND_DATAA found = { };
    HANDLE find = FindFirstFileA((dir + "\\*.dxbc").c_str(), &found);

    if (find != INVALID_HANDLE_VALUE) {
      do {
        files.push_back(found.cFileName);
      } while (FindNextFileA(find, &found));

      FindClose(find);
    }

    std::sort(files.begin(), files.end());

    std::vector<Program> programs;
    std::vector<std::pair<size_t, size_t>> pairs;   // vertex, pixel program
    size_t vertexCount = 0u, skipped = 0u, lastVertex = SIZE_MAX;
    uint64_t tokens = 0u;

    for (const auto& file : files) {
      Program p;
      p.name = file;

      if (!LoadDdi(dir + "\\" + file, &p.ddi)) {
        Check(false, ("shader bench: load " + file).c_str());
        return;
      }

      // D3D10_SB_TOKENIZED_PROGRAM_TYPE in the version token: 0 pixel, 1 vertex; the second token is the length
      UINT type = p.ddi.tokens[0] >> 16;

      if (type > 1u) {
        skipped++;
        continue;
      }

      p.vertex = type == 1u;
      tokens += p.ddi.tokens[1];

      if (p.vertex) {
        lastVertex = programs.size();
        vertexCount++;
      } else {
        pairs.emplace_back(lastVertex, programs.size());
      }

      programs.push_back(std::move(p));
    }

    // Pixel programs before the first vertex program take the first one
    size_t firstVertex = SIZE_MAX;

    for (size_t i = 0u; i < programs.size() && firstVertex == SIZE_MAX; i++) {
      if (programs[i].vertex)
        firstVertex = i;
    }

    for (auto& pair : pairs) {
      if (pair.first == SIZE_MAX)
        pair.first = firstVertex;
    }

    std::printf("      shader bench (%s): %s: %zu vertex, %zu pixel programs, %llu tokens, %zu other programs skipped\n",
      pattern.c_str(), dir.c_str(), vertexCount, pairs.size(), static_cast<unsigned long long>(tokens), skipped);

    if (!vertexCount || pairs.empty()) {
      Check(false, "shader bench: the directory has vertex and pixel programs");
      return;
    }

    // ---- what every program may use: t0-t7, s0-s1, b0-b3, one render target ----
    std::vector<uint8_t> zeros(65536u);
    D3D11_SUBRESOURCE_DATA zeroData = { zeros.data(), 4096u };

    D3D11_BUFFER_DESC cbDesc = { 65536u, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER };
    D3D11_BUFFER_DESC vbDesc = { 3u * VertexStride, D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER };
    ComPtr<ID3D11Buffer> cb, vb;

    D3D11_TEXTURE2D_DESC texDesc = { 4u, 4u, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, { 1u, 0u },
      D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE };
    D3D11_SUBRESOURCE_DATA texData = { zeros.data(), 16u };
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv;

    D3D11_TEXTURE2D_DESC rtDesc = { Size, Size, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, { 1u, 0u },
      D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET };
    ComPtr<ID3D11Texture2D> rt;
    ComPtr<ID3D11RenderTargetView> rtv;

    D3D11_SAMPLER_DESC sd = { };
    sd.Filter         = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU       = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.AddressV       = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.AddressW       = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD         = D3D11_FLOAT32_MAX;
    ComPtr<ID3D11SamplerState> sampler;

    ComPtr<ID3D11Query> events[Latency];
    D3D11_QUERY_DESC qd = { D3D11_QUERY_EVENT, 0u };
    bool ready = SUCCEEDED(d3d->CreateBuffer(&cbDesc, &zeroData, &cb))
              && SUCCEEDED(d3d->CreateBuffer(&vbDesc, &zeroData, &vb))
              && SUCCEEDED(d3d->CreateTexture2D(&texDesc, &texData, &tex))
              && SUCCEEDED(d3d->CreateShaderResourceView(tex.Get(), nullptr, &srv))
              && SUCCEEDED(d3d->CreateTexture2D(&rtDesc, nullptr, &rt))
              && SUCCEEDED(d3d->CreateRenderTargetView(rt.Get(), nullptr, &rtv))
              && SUCCEEDED(d3d->CreateSamplerState(&sd, &sampler));

    for (auto& e : events)
      ready = ready && SUCCEEDED(d3d->CreateQuery(&qd, &e));

    if (!ready) {
      Check(false, "shader bench: resources");
      return;
    }

    ctx->ClearState();

    UINT offset = 0u, stride = VertexStride;
    D3D11_VIEWPORT viewport = { 0.0f, 0.0f, float(Size), float(Size), 0.0f, 1.0f };
    ID3D11Buffer* vbs[] = { vb.Get() };
    ID3D11Buffer* cbs[4] = { cb.Get(), cb.Get(), cb.Get(), cb.Get() };
    ID3D11ShaderResourceView* srvs[8] = { };
    ID3D11SamplerState* samplers[2] = { sampler.Get(), sampler.Get() };

    for (auto& s : srvs)
      s = srv.Get();

    ctx->IASetVertexBuffers(0u, 1u, vbs, &stride, &offset);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->RSSetViewports(1u, &viewport);
    ctx->VSSetConstantBuffers(0u, 4u, cbs);
    ctx->PSSetConstantBuffers(0u, 4u, cbs);
    ctx->VSSetShaderResources(0u, 8u, srvs);
    ctx->PSSetShaderResources(0u, 8u, srvs);
    ctx->VSSetSamplers(0u, 2u, samplers);
    ctx->PSSetSamplers(0u, 2u, samplers);
    ctx->OMSetRenderTargets(1u, rtv.GetAddressOf(), nullptr);

    // ---- one test thread inside the engine at a time, per call (see DdiCall) ----
    struct DdiLock {
      CRITICAL_SECTION cs;
      DdiLock()  { InitializeCriticalSection(&cs); }
      ~DdiLock() { DeleteCriticalSection(&cs); }
    } ddiLock;

    auto locked = [&] (auto fn) {
      DdiCall call(&ddiLock.cs);
      return fn();
    };

    // ---- creation, timed on the creating thread: the call itself, not the wait for the lock ----
    std::vector<double> vertexMs, pixelMs;

    auto create = [&] (Program& p) -> bool {
      BC250_DXVK_SHADER_DESC desc = MakeDesc(p.ddi);
      void* object = nullptr;
      HRESULT hr;
      double ms;

      { DdiCall call(&ddiLock.cs);
        double t0 = QpcMs();
        hr = engine->CreateShader(&desc,
          p.vertex ? __uuidof(ID3D11VertexShader) : __uuidof(ID3D11PixelShader), &object);
        ms = QpcMs() - t0;
      }

      if (FAILED(hr)) {
        std::printf("FAIL  shader bench: CreateShader %s: hr=0x%08lX\n", p.name.c_str(), static_cast<unsigned long>(hr));
        g_failures++;
        return false;
      }

      // Both stage interfaces derive from ID3D11DeviceChild alone
      p.object.Attach(static_cast<ID3D11DeviceChild*>(object));
      (p.vertex ? vertexMs : pixelMs).push_back(ms);

      if (!p.vertex)
        return true;

      // The program's own inputs, packed; the zeroed vertices fit any of them
      std::vector<BC250_DXVK_VERTEX_ATTRIBUTE> attrs;
      UINT attrOffset = 0u;
      DdiCall call(&ddiLock.cs);

      for (const auto& e : p.ddi.input) {
        if (e.SystemValue)   // vertex and instance IDs come from the input assembler
          continue;

        VkFormat format = VK_FORMAT_UNDEFINED;
        UINT size = 0u;

        if (FAILED(engine->GetVertexFormat(InputFormat(e), &format, &size)))
          return false;

        attrs.push_back({ e.Register, 0u, format, attrOffset });
        attrOffset += size;
      }

      BC250_DXVK_VERTEX_BINDING binding = { 0u, VertexStride, VK_VERTEX_INPUT_RATE_VERTEX, 0u };
      BC250_DXVK_INPUT_LAYOUT layoutDesc = { UINT(attrs.size()), attrs.data(), 1u, &binding };
      hr = engine->CreateInputLayout(&layoutDesc, &p.layout);

      if (FAILED(hr)) {
        std::printf("FAIL  shader bench: input layout of %s: hr=0x%08lX\n", p.name.c_str(), static_cast<unsigned long>(hr));
        g_failures++;
        return false;
      }

      return true;
    };

    // ---- frames, with a frame latency of 3 as DXGI's default ----
    std::vector<double> presentMs;
    double lastPresent = 0.0;
    UINT frameIndex = 0u;   // written under the lock: the loading thread reads it
    const float clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

    auto beginFrame = [&] () -> HRESULT {
      if (frameIndex >= Latency) {
        ID3D11Query* event = events[frameIndex % Latency].Get();
        ULONGLONG deadline = GetTickCount64() + 60000u;   // GPU or lock waits
        BOOL done = FALSE;
        HRESULT hr;

        while ((hr = locked([&] { return ctx->GetData(event, &done, sizeof(done), 0u); })) == S_FALSE) {
          if (GetTickCount64() > deadline)
            return E_FAIL;

          YieldProcessor();
        }

        if (FAILED(hr))
          return hr;
      }

      locked([&] { ctx->ClearRenderTargetView(rtv.Get(), clear); });
      return S_OK;
    };

    auto draw = [&] (const std::pair<size_t, size_t>& pair) {
      Program& v = programs[pair.first];
      locked([&] { ctx->IASetInputLayout(v.layout.Get()); });
      locked([&] { ctx->VSSetShader(static_cast<ID3D11VertexShader*>(v.object.Get()), nullptr, 0u); });
      locked([&] { ctx->PSSetShader(static_cast<ID3D11PixelShader*>(programs[pair.second].object.Get()), nullptr, 0u); });
      locked([&] { ctx->Draw(3u, 0u); });
    };

    auto endFrame = [&] () -> HRESULT {
      HRESULT hr = locked([&] {
        ctx->End(events[frameIndex % Latency].Get());
        HRESULT result = engine->SubmitForPresent(rt.Get(), 0u);
        frameIndex++;
        return result;
      });

      double now = QpcMs();
      presentMs.push_back(now - lastPresent);
      lastPresent = now;
      return hr;
    };

    // Stream and loader: a pair is drawn first once both of its programs exist and are Lag frames old, up to
    // newLimit new pairs a frame; then the steady part of the frame, pairs drawn before
    std::vector<bool> drawn(pairs.size(), false);
    size_t drawnCount = 0u, oldPair = 0u;

    auto drawPairs = [&] (size_t created, size_t newLimit) {
      for (size_t j = 0u; j < pairs.size() && newLimit; j++) {
        const auto& pair = pairs[j];

        if (drawn[j] || pair.first >= created || pair.second >= created
         || frameIndex < programs[pair.first].createFrame + Lag
         || frameIndex < programs[pair.second].createFrame + Lag)
          continue;

        draw(pair);
        drawn[j] = true;
        drawnCount++;
        newLimit--;
      }

      for (UINT k = 0u; k < OldPairsPerFrame && drawnCount; k++) {
        while (!drawn[oldPair % pairs.size()])
          oldPair++;

        draw(pairs[oldPair++ % pairs.size()]);
      }
    };

    const PipelineKinds kindsBefore = g_pipelineKinds;
    const PipelineKinds workerBefore = WorkerKinds();
    PipelineKinds loaderKinds;
    double tStart = QpcMs(), cpuStart = ProcessCpuMs(), tCreated = 0.0;
    double drawWaitBefore = t_ddiWaitMs, loaderWaitMs = 0.0;
    HRESULT hr = S_OK;

    if (pattern == "load") {
      for (auto& p : programs) {
        if (!create(p))
          return;
      }

      tCreated = QpcMs();
      lastPresent = tCreated;

      for (size_t first = 0u; first < pairs.size() && SUCCEEDED(hr); first += NewPairsPerFrame) {
        hr = beginFrame();

        for (size_t j = first; j < std::min(pairs.size(), first + NewPairsPerFrame) && SUCCEEDED(hr); j++)
          draw(pairs[j]);

        if (SUCCEEDED(hr))
          hr = endFrame();
      }
    } else if (pattern == "stream") {
      size_t created = 0u;
      lastPresent = tStart;

      while (drawnCount < pairs.size() && SUCCEEDED(hr)) {
        for (UINT c = 0u; c < CreatesPerFrame && created < programs.size(); c++, created++) {
          programs[created].createFrame = frameIndex;

          if (!create(programs[created]))
            return;
        }

        if (created == programs.size() && tCreated == 0.0)
          tCreated = QpcMs();

        hr = beginFrame();

        if (SUCCEEDED(hr)) {
          drawPairs(created, SIZE_MAX);
          hr = endFrame();
        }
      }
    } else {
      // Under the lock: programs[0, created) exist (their createFrame and objects are set), or the loader failed
      size_t created = 0u;
      bool loaderFailed = false;
      lastPresent = tStart;

      std::thread loader([&] {
        t_secondCaller = true;
        t_pipelineKinds = &loaderKinds;

        for (auto& p : programs) {
          bool ok;

          { DdiCall call(&ddiLock.cs);
            p.createFrame = frameIndex;
            ok = create(p);
            created += ok ? 1u : 0u;
            loaderFailed = !ok;
          }

          if (!ok)
            break;

          // The thread's own work per program, outside the engine (reading, decompressing), which also lets
          // the drawing thread in: a critical section is not fair to a waiter woken while its owner re-enters
          for (double until = QpcMs() + LoaderGapMs; QpcMs() < until; )
            YieldProcessor();
        }

        tCreated = QpcMs();
        loaderWaitMs = t_ddiWaitMs;
      });

      while (SUCCEEDED(hr)) {
        size_t available = 0u;
        bool failed = false;

        locked([&] {
          available = created;
          failed = loaderFailed;
        });

        if (failed || drawnCount == pairs.size())
          break;

        hr = beginFrame();

        if (SUCCEEDED(hr)) {
          drawPairs(available, NewPairsPerFrame);
          hr = endFrame();
        }
      }

      loader.join();

      if (loaderFailed)
        return;
    }

    double tFrames = QpcMs();

    if (SUCCEEDED(hr))
      hr = engine->WaitForResourceIdle(rt.Get());

    double tEnd = QpcMs(), cpuEnd = ProcessCpuMs();

    if (!CheckHr(hr, "shader bench: frames"))
      return;

    PrintSpread("CreateShader vertex", SpreadOf(vertexMs));
    PrintSpread("CreateShader pixel", SpreadOf(pixelMs));
    PrintSpread("present to present", SpreadOf(presentMs));

    std::printf("      end to end %.1f ms (programs created at %.1f ms, last frame submitted at %.1f ms), %u frames, "
      "process CPU %.1f ms\n", tEnd - tStart, tCreated - tStart, tFrames - tStart, frameIndex, cpuEnd - cpuStart);

    auto printKinds = [] (const char* thread, const PipelineKinds& now, const PipelineKinds& before) {
      std::printf("      driver pipeline creation on the %s thread: %u libraries %.1f ms, %u fast links %.1f ms, "
        "%u optimized %.1f ms\n", thread,
        now.libraries - before.libraries, now.libraryMs - before.libraryMs,
        now.fastLinks - before.fastLinks, now.linkMs - before.linkMs,
        now.optimized - before.optimized, now.optimizedMs - before.optimizedMs);
    };

    if (pattern == "loader") {
      printKinds("drawing", g_pipelineKinds, kindsBefore);
      printKinds("loading", loaderKinds, PipelineKinds());
      std::printf("      waits for the other thread to leave the engine: drawing thread %.1f ms, loading thread %.1f ms\n",
        t_ddiWaitMs - drawWaitBefore, loaderWaitMs);
    } else {
      printKinds("calling", g_pipelineKinds, kindsBefore);
    }

    // BD-216: with dxvk.compilePipelinesOnWorkers, in parallel with the threads above; may still be running
    const PipelineKinds workerNow = WorkerKinds();
    printKinds("pipeline worker", workerNow, workerBefore);

    if (workerNow.refused != workerBefore.refused)
      std::printf("      worker creates refused by the test: %u\n", workerNow.refused - workerBefore.refused);
  }

  // ---- Vulkan -------------------------------------------------------------------------------------

  struct Vk {
    PFN_vkGetInstanceProcAddr                   getInstanceProcAddr = nullptr;
    PFN_vkCreateInstance                        createInstance = nullptr;
    PFN_vkDestroyInstance                       destroyInstance = nullptr;
    PFN_vkEnumeratePhysicalDevices              enumeratePhysicalDevices = nullptr;
    PFN_vkGetPhysicalDeviceProperties           getPhysicalDeviceProperties = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties     getPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties     getPhysicalDeviceFormatProperties = nullptr;
    PFN_vkGetPhysicalDeviceImageFormatProperties getPhysicalDeviceImageFormatProperties = nullptr;
    PFN_vkCreateDevice                          createDevice = nullptr;
    PFN_vkGetDeviceProcAddr                     getDeviceProcAddr = nullptr;
    PFN_vkDestroyDevice                         destroyDevice = nullptr;
    PFN_vkGetDeviceQueue                        getDeviceQueue = nullptr;
    PFN_vkCreateImage                           createImage = nullptr;
    PFN_vkDestroyImage                          destroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements            getImageMemoryRequirements = nullptr;
    PFN_vkAllocateMemory                        allocateMemory = nullptr;
    PFN_vkFreeMemory                            freeMemory = nullptr;
    PFN_vkBindImageMemory                       bindImageMemory = nullptr;
    PFN_vkCreateBuffer                          createBuffer = nullptr;
    PFN_vkDestroyBuffer                         destroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements           getBufferMemoryRequirements = nullptr;
    PFN_vkBindBufferMemory                      bindBufferMemory = nullptr;
  };

  // DXVK's IDXGIVkInteropSurface (src/dxgi/dxgi_interfaces.h), declared here to keep the test on the ABI header
  // and the SDK: it shows the tiling the engine uses for a wrapped image.
  MIDL_INTERFACE("5546cf8c-77e7-4341-b05d-8d4d5000e77d")
  DxvkInteropSurface : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetDevice(IUnknown** ppDevice) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetVulkanImageInfo(VkImage* pHandle, VkImageLayout* pLayout,
                                                         VkImageCreateInfo* pInfo) = 0;
  };

  template<typename T>
  void LoadInstance(Vk& vk, VkInstance instance, T* fn, const char* name) {
    *fn = reinterpret_cast<T>(vk.getInstanceProcAddr(instance, name));
  }

  // ---- GPU cost of LINEAR runtime surfaces (--bench-tiling) ------------------------------------------

  // The shell allocates runtime surfaces LINEAR. Per-application DXVK renders into its own OPTIMAL back buffer
  // and copies it to the presentable image once per frame. On the GPU it runs on, this prints the costs that
  // decide between drawing into a LINEAR runtime image and drawing into an OPTIMAL image copied at present:
  // blended full-screen draws into each tiling, the copy, and a 1:1 read of each tiling as composition does.
  // Prints numbers; not a pass/fail check.
  const char* g_tilingHlsl = R"(
    Texture2D src : register(t0);

    float4 vs(uint id : SV_VertexID) : SV_Position {
      float2 uv = float2((id << 1) & 2, id & 2);
      return float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    }

    float4 fill(float4 pos : SV_Position) : SV_Target {
      return float4(frac(pos.xy / 256.0f), 0.5f, 0.25f);
    }

    float4 load(float4 pos : SV_Position) : SV_Target {
      return src.Load(int3(pos.xy, 0));
    }
  )";

  void RunTilingBench(Vk& vk, VkPhysicalDevice physDev, VkDevice device,
      const VkPhysicalDeviceMemoryProperties& memProps, IBc250DxvkDevice2* engine, ID3D11Device* d3d,
      ID3D11DeviceContext* ctx) {
    using Microsoft::WRL::ComPtr;
    constexpr UINT Width = 1920u, Height = 1080u, DrawsPerFrame = 8u, Frames = 100u;

    struct Target {
      VkImage                           image  = VK_NULL_HANDLE;
      VkDeviceMemory                    memory = VK_NULL_HANDLE;
      ComPtr<ID3D11Texture2D>           texture;
      ComPtr<ID3D11RenderTargetView>    rtv;
      ComPtr<ID3D11ShaderResourceView>  srv;
    };

    D3D11_TEXTURE2D_DESC1 desc = { };
    desc.Width      = Width;
    desc.Height     = Height;
    desc.MipLevels  = 1u;
    desc.ArraySize  = 1u;
    desc.Format     = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    desc.SampleDesc = { 1u, 0u };
    desc.Usage      = D3D11_USAGE_DEFAULT;
    desc.BindFlags  = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    D3D11_RENDER_TARGET_VIEW_DESC rtvDesc = { DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_RTV_DIMENSION_TEXTURE2D };
    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = { DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_SRV_DIMENSION_TEXTURE2D };
    srvDesc.Texture2D.MipLevels = 1u;

    // [0] OPTIMAL, [1] LINEAR, both shell images as a runtime surface would be; [2] an engine texture to read into
    const VkImageTiling tilings[2] = { VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_TILING_LINEAR };
    Target targets[3];
    bool ready = true;

    for (UINT i = 0u; i < 2u && ready; i++) {
      Target& t = targets[i];
      VkImageCreateInfo info = { };
      ready = SUCCEEDED(engine->GetImageCreateInfo(&desc, &info));
      info.tiling = tilings[i];

      VkMemoryRequirements req = { };
      ready = ready && vk.createImage(device, &info, nullptr, &t.image) == VK_SUCCESS;

      if (ready) {
        vk.getImageMemoryRequirements(device, t.image, &req);
        uint32_t type = ~0u;

        for (uint32_t m = 0u; m < memProps.memoryTypeCount && type == ~0u; m++) {
          if ((req.memoryTypeBits & (1u << m)) && (memProps.memoryTypes[m].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            type = m;
        }

        VkMemoryAllocateInfo alloc = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        alloc.allocationSize  = req.size;
        alloc.memoryTypeIndex = type;

        ready = type != ~0u
          && vk.allocateMemory(device, &alloc, nullptr, &t.memory) == VK_SUCCESS
          && vk.bindImageMemory(device, t.image, t.memory, 0u) == VK_SUCCESS
          && SUCCEEDED(engine->CreateTexture2DFromImage2(&desc, &info, t.image, &t.texture));
      }
    }

    D3D11_TEXTURE2D_DESC sinkDesc = { Width, Height, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, { 1u, 0u },
      D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET };
    ready = ready && SUCCEEDED(d3d->CreateTexture2D(&sinkDesc, nullptr, &targets[2].texture));

    for (UINT i = 0u; i < 3u && ready; i++) {
      ready = SUCCEEDED(d3d->CreateRenderTargetView(targets[i].texture.Get(), &rtvDesc, &targets[i].rtv))
        && (i == 2u || SUCCEEDED(d3d->CreateShaderResourceView(targets[i].texture.Get(), &srvDesc, &targets[i].srv)));
    }

    DdiShader vsDdi, fillDdi, loadDdi;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> fillPs, loadPs;
    ready = ready && CompileDdi(g_tilingHlsl, "vs", "vs_5_0", &vsDdi) && CompileDdi(g_tilingHlsl, "fill", "ps_5_0", &fillDdi)
      && CompileDdi(g_tilingHlsl, "load", "ps_5_0", &loadDdi);

    if (ready) {
      BC250_DXVK_SHADER_DESC vsDesc = MakeDesc(vsDdi), fillDesc = MakeDesc(fillDdi), loadDesc = MakeDesc(loadDdi);
      ready = SUCCEEDED(engine->CreateShader(&vsDesc, IID_PPV_ARGS(&vs)))
        && SUCCEEDED(engine->CreateShader(&fillDesc, IID_PPV_ARGS(&fillPs)))
        && SUCCEEDED(engine->CreateShader(&loadDesc, IID_PPV_ARGS(&loadPs)));
    }

    D3D11_BLEND_DESC blendDesc = { };
    blendDesc.RenderTarget[0].BlendEnable           = TRUE;
    blendDesc.RenderTarget[0].SrcBlend              = D3D11_BLEND_SRC_ALPHA;
    blendDesc.RenderTarget[0].DestBlend             = D3D11_BLEND_INV_SRC_ALPHA;
    blendDesc.RenderTarget[0].BlendOp               = D3D11_BLEND_OP_ADD;
    blendDesc.RenderTarget[0].SrcBlendAlpha         = D3D11_BLEND_ONE;
    blendDesc.RenderTarget[0].DestBlendAlpha        = D3D11_BLEND_ZERO;
    blendDesc.RenderTarget[0].BlendOpAlpha          = D3D11_BLEND_OP_ADD;
    blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ComPtr<ID3D11BlendState> blend;

    D3D11_QUERY_DESC disjointDesc = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0u }, stampDesc = { D3D11_QUERY_TIMESTAMP, 0u };
    ComPtr<ID3D11Query> disjoint, stamp0, stamp1;

    ready = ready && SUCCEEDED(d3d->CreateBlendState(&blendDesc, &blend))
      && SUCCEEDED(d3d->CreateQuery(&disjointDesc, &disjoint))
      && SUCCEEDED(d3d->CreateQuery(&stampDesc, &stamp0)) && SUCCEEDED(d3d->CreateQuery(&stampDesc, &stamp1));

    Check(ready, "tiling bench: 1920x1080 OPTIMAL and LINEAR shell images, shaders, queries");

    if (ready) {
      ctx->ClearState();

      D3D11_VIEWPORT viewport = { 0.0f, 0.0f, float(Width), float(Height), 0.0f, 1.0f };
      ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      ctx->VSSetShader(vs.Get(), nullptr, 0u);
      ctx->RSSetViewports(1u, &viewport);

      // GPU milliseconds per frame of work(), which records Frames frames; -1 if the timestamps are unusable
      auto gpuMs = [&] (auto&& work) {
        ctx->Begin(disjoint.Get());
        ctx->End(stamp0.Get());
        work();
        ctx->End(stamp1.Get());
        ctx->End(disjoint.Get());
        ctx->Flush();

        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = { };
        UINT64 t0 = 0u, t1 = 0u;
        ULONGLONG deadline = GetTickCount64() + 20000u;

        while (ctx->GetData(disjoint.Get(), &dj, sizeof(dj), 0u) == S_FALSE) {
          if (GetTickCount64() > deadline)
            return -1.0;

          YieldProcessor();
        }

        if (ctx->GetData(stamp0.Get(), &t0, sizeof(t0), 0u) != S_OK || ctx->GetData(stamp1.Get(), &t1, sizeof(t1), 0u) != S_OK
         || dj.Disjoint || !dj.Frequency)
          return -1.0;

        return 1e3 * double(t1 - t0) / double(dj.Frequency) / double(Frames);
      };

      const float grey[4] = { 0.5f, 0.5f, 0.5f, 1.0f };

      auto fill = [&] (UINT i) {
        return gpuMs([&] {
          ID3D11RenderTargetView* rtv = targets[i].rtv.Get();
          ctx->OMSetRenderTargets(1u, &rtv, nullptr);
          ctx->OMSetBlendState(blend.Get(), nullptr, ~0u);
          ctx->PSSetShader(fillPs.Get(), nullptr, 0u);

          for (UINT f = 0u; f < Frames; f++) {
            ctx->ClearRenderTargetView(rtv, grey);

            for (UINT d = 0u; d < DrawsPerFrame; d++)
              ctx->Draw(3u, 0u);
          }

          ctx->OMSetRenderTargets(0u, nullptr, nullptr);
        });
      };

      auto copy = [&] {
        return gpuMs([&] {
          for (UINT f = 0u; f < Frames; f++)
            ctx->CopyResource(targets[1].texture.Get(), targets[0].texture.Get());
        });
      };

      auto read = [&] (UINT i) {
        return gpuMs([&] {
          ID3D11RenderTargetView* rtv = targets[2].rtv.Get();
          ID3D11ShaderResourceView* srv = targets[i].srv.Get();
          ctx->OMSetRenderTargets(1u, &rtv, nullptr);
          ctx->OMSetBlendState(nullptr, nullptr, ~0u);
          ctx->PSSetShader(loadPs.Get(), nullptr, 0u);
          ctx->PSSetShaderResources(0u, 1u, &srv);

          for (UINT f = 0u; f < Frames; f++)
            ctx->Draw(3u, 0u);

          srv = nullptr;
          ctx->PSSetShaderResources(0u, 1u, &srv);
          ctx->OMSetRenderTargets(0u, nullptr, nullptr);
        });
      };

      // One unmeasured round compiles the pipelines; SubmitForPresent then builds the optimized variants
      fill(0u); fill(1u); copy(); read(0u); read(1u);
      engine->SubmitForPresent(targets[2].texture.Get(), 0u);

      double fillOptimal = fill(0u), fillLinear = fill(1u), copyMs = copy(), readOptimal = read(0u), readLinear = read(1u);

      std::printf("      tiling bench %ux%u RGBA8, GPU ms per frame, %u frames each:\n", Width, Height, Frames);
      std::printf("      clear + %u blended full-screen draws: OPTIMAL %.3f, LINEAR %.3f\n", DrawsPerFrame, fillOptimal, fillLinear);
      std::printf("      copy OPTIMAL -> LINEAR (present from an OPTIMAL shadow): %.3f\n", copyMs);
      std::printf("      1:1 read into an OPTIMAL target (composition): from OPTIMAL %.3f, from LINEAR %.3f\n",
        readOptimal, readLinear);
      Check(fillOptimal > 0.0 && fillLinear > 0.0 && copyMs > 0.0 && readOptimal > 0.0 && readLinear > 0.0,
        "tiling bench: every timestamp pair usable");

      ctx->ClearState();
    }

    for (auto& t : targets) {
      t.rtv.Reset();
      t.srv.Reset();

      if (t.texture)
        engine->WaitForResourceIdle(t.texture.Get());

      t.texture.Reset();

      if (t.image)
        vk.destroyImage(device, t.image, nullptr);

      if (t.memory)
        vk.freeMemory(device, t.memory, nullptr);
    }
  }

  // SHA-256 of a file in upper-case hex, as Get-FileHash prints it; empty on any failure.
  std::string FileSha256(const wchar_t* path) {
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);

    if (file == INVALID_HANDLE_VALUE)
      return std::string();

    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    UCHAR digest[32] = { };
    bool ok = BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0))
           && BCRYPT_SUCCESS(BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0));
    std::vector<UCHAR> buffer(1u << 20);

    while (ok) {
      DWORD read = 0;

      if (!ReadFile(file, buffer.data(), DWORD(buffer.size()), &read, nullptr))
        ok = false;
      else if (!read)
        break;
      else
        ok = BCRYPT_SUCCESS(BCryptHashData(hash, buffer.data(), read, 0));
    }

    ok = ok && BCRYPT_SUCCESS(BCryptFinishHash(hash, digest, sizeof(digest), 0));

    if (hash)
      BCryptDestroyHash(hash);
    if (alg)
      BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(file);

    std::string hex;

    for (UCHAR b : digest) {
      static const char digits[] = "0123456789ABCDEF";
      hex += digits[b >> 4];
      hex += digits[b & 15];
    }

    return ok ? hex : std::string();
  }

  // Which Vulkan driver answers: every loaded module that exports the ICD entry point, with the SHA-256 of its
  // file (a mapped image cannot change on disk while it is loaded). An environment setting alone does not say:
  // the Vulkan loader ignores VK_DRIVER_FILES and VK_ICD_FILENAMES in an elevated process (loader_secure_getenv).
  void PrintIcdModules() {
    std::vector<HMODULE> modules(1024);
    DWORD needed = 0;

    if (!EnumProcessModules(GetCurrentProcess(), modules.data(), DWORD(modules.size() * sizeof(HMODULE)), &needed)) {
      std::printf("icd: module list unavailable (%lu)\n", GetLastError());
      return;
    }

    modules.resize(std::min<size_t>(modules.size(), needed / sizeof(HMODULE)));

    for (HMODULE m : modules) {
      if (!GetProcAddress(m, "vk_icdGetInstanceProcAddr"))
        continue;

      std::wstring path(32768, L'\0');
      path.resize(GetModuleFileNameW(m, path.data(), DWORD(path.size())));
      std::printf("icd: %ls sha256 %s\n", path.c_str(), FileSha256(path.c_str()).c_str());
    }
  }

}

int main(int argc, char** argv) {
  if (argc < 2) {
    std::printf("usage: amdgpu_wddm_dxvk_engine_test <amdgpu_wddm_dxvk.dll> [adapter substring] [--icd <path>]"
                " [--bench] [--bench-tiling] [--bench-shaders <dir> [--bench-pattern load|stream|loader]]"
                " [--keep-shader-cache]\n");
    return 2;
  }

  std::setvbuf(stdout, nullptr, _IONBF, 0);
  const char* adapterFilter = nullptr;
  const char* icdPath = nullptr;
  const char* benchShaders = nullptr;
  std::string benchPattern = "load";
  std::filesystem::path cacheRoot;
  bool bench = false, benchTiling = false, keepShaderCache = false;

  for (int i = 2; i < argc; i++) {
    if (!std::strcmp(argv[i], "--bench"))
      bench = true;
    else if (!std::strcmp(argv[i], "--bench-tiling"))
      benchTiling = true;
    else if (!std::strcmp(argv[i], "--cache-root") && i+1<argc)
      cacheRoot=argv[++i];
    else if (!std::strcmp(argv[i], "--keep-shader-cache"))
      keepShaderCache = true;
    else if ((!std::strcmp(argv[i], "--icd") || !std::strcmp(argv[i], "--bench-shaders")
           || !std::strcmp(argv[i], "--bench-pattern")) && i + 1 >= argc) {
      std::printf("FAIL  %s needs a value\n", argv[i]);
      return 2;
    } else if (!std::strcmp(argv[i], "--icd"))
      icdPath = argv[++i];
    else if (!std::strcmp(argv[i], "--bench-shaders"))
      benchShaders = argv[++i];
    else if (!std::strcmp(argv[i], "--bench-pattern"))
      benchPattern = argv[++i];
    else
      adapterFilter = argv[i];
  }

  if (benchPattern != "load" && benchPattern != "stream" && benchPattern != "loader") {
    std::printf("FAIL  --bench-pattern is load or stream\n");
    return 2;
  }

  if (cacheRoot.empty() || !cacheRoot.is_absolute() || cacheRoot==cacheRoot.root_path()) {
    std::printf("FAIL  --cache-root must name an absolute test directory\n");
    return 2;
  }
  cacheRoot=cacheRoot.lexically_normal();
  std::filesystem::create_directories(cacheRoot);
  const auto cacheFiles=cacheRoot/"amdgpu-wddm"/"dxvk";
  if (!keepShaderCache && std::filesystem::exists(cacheFiles)) {
    for (const auto& file:std::filesystem::directory_iterator(cacheFiles))
      if (file.is_regular_file() && (file.path().extension()==".lut" || file.path().extension()==".bin"))
        std::filesystem::remove(file.path());
  }
#ifdef AMDGPU_WDDM_LAB_FLAVOUR
  SetEnvironmentVariableA("DXVK_SHADER_CACHE",nullptr);
  SetEnvironmentVariableA("DXVK_SHADER_CACHE_PATH",nullptr);
#else
  // Release must stay enabled at the OS-chosen location even with forbidden override names set.
  SetEnvironmentVariableA("DXVK_SHADER_CACHE","0");
  SetEnvironmentVariableA("DXVK_SHADER_CACHE_PATH",(cacheRoot/"forbidden-override").string().c_str());
#endif

  // ---- Vulkan instance and device, owned by the "shell" ----
  Vk vk;

  if (icdPath) {
    // The shell's load (EngineModules::open): absolute path, dependencies only from the DLL's own directory and
    // System32, entry point vk_icdGetInstanceProcAddr, no loader and no interface negotiation.
    char fullPath[MAX_PATH] = { };
    const DWORD n = GetFullPathNameA(icdPath, MAX_PATH, fullPath, nullptr);
    HMODULE icdDll = n && n < MAX_PATH
      ? LoadLibraryExA(fullPath, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32)
      : nullptr;

    if (!icdDll) {
      std::printf("FAIL  LoadLibrary %s: %lu\n", icdPath, GetLastError());
      return 1;
    }

    vk.getInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(icdDll, "vk_icdGetInstanceProcAddr"));

    if (!vk.getInstanceProcAddr)
      vk.getInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(icdDll, "vkGetInstanceProcAddr"));
  } else {
    HMODULE vulkanDll = LoadLibraryW(L"vulkan-1.dll");

    if (!vulkanDll) {
      std::printf("FAIL  vulkan-1.dll not found\n");
      return 1;
    }

    vk.getInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(vulkanDll, "vkGetInstanceProcAddr"));
  }

  if (!vk.getInstanceProcAddr) {
    std::printf("FAIL  no vkGetInstanceProcAddr\n");
    return 1;
  }

  LoadInstance(vk, nullptr, &vk.createInstance, "vkCreateInstance");

  VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
  app.pApplicationName = "amdgpu-wddm-dxvk-engine-test";
  app.apiVersion       = VK_API_VERSION_1_3;

  VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
  ici.pApplicationInfo = &app;

  VkInstance instance = VK_NULL_HANDLE;

  if (vk.createInstance(&ici, nullptr, &instance) != VK_SUCCESS) {
    std::printf("FAIL  vkCreateInstance\n");
    return 1;
  }

  LoadInstance(vk, instance, &vk.destroyInstance, "vkDestroyInstance");
  LoadInstance(vk, instance, &vk.enumeratePhysicalDevices, "vkEnumeratePhysicalDevices");
  LoadInstance(vk, instance, &vk.getPhysicalDeviceProperties, "vkGetPhysicalDeviceProperties");
  LoadInstance(vk, instance, &vk.getPhysicalDeviceMemoryProperties, "vkGetPhysicalDeviceMemoryProperties");
  LoadInstance(vk, instance, &vk.getPhysicalDeviceFormatProperties, "vkGetPhysicalDeviceFormatProperties");
  LoadInstance(vk, instance, &vk.getPhysicalDeviceImageFormatProperties, "vkGetPhysicalDeviceImageFormatProperties");
  LoadInstance(vk, instance, &vk.createDevice, "vkCreateDevice");
  LoadInstance(vk, instance, &vk.getDeviceProcAddr, "vkGetDeviceProcAddr");

  uint32_t physCount = 0u;
  vk.enumeratePhysicalDevices(instance, &physCount, nullptr);
  std::vector<VkPhysicalDevice> phys(physCount);
  vk.enumeratePhysicalDevices(instance, &physCount, phys.data());

  VkPhysicalDevice physDev = VK_NULL_HANDLE;

  for (auto p : phys) {
    VkPhysicalDeviceProperties props = { };
    vk.getPhysicalDeviceProperties(p, &props);
    std::printf("adapter: %s (api %u.%u.%u)\n", props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion),
      VK_API_VERSION_MINOR(props.apiVersion), VK_API_VERSION_PATCH(props.apiVersion));

    if (!physDev && (!adapterFilter || std::strstr(props.deviceName, adapterFilter)))
      physDev = p;
  }

  PrintIcdModules();

  if (!physDev) {
    std::printf("FAIL  no matching physical device\n");
    return 1;
  }

  // The driver behind the chosen device; for Mesa, driverInfo carries the build's version and commit.
  auto getProperties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
    vk.getInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties2"));

  if (getProperties2) {
    VkPhysicalDeviceDriverProperties driver = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
    VkPhysicalDeviceProperties2 props2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
    props2.pNext = &driver;
    getProperties2(physDev, &props2);
    std::printf("driver: %s, %s\n", driver.driverName, driver.driverInfo);
  }

  // ---- engine ----
  // A log file of an earlier run would hide whether this engine writes one.
  if (!EngineLogFile().empty())
    DeleteFileA(EngineLogFile().c_str());

  HMODULE engineDll = LoadLibraryA(argv[1]);

  if (!engineDll) {
    std::printf("FAIL  LoadLibrary %s: %lu\n", argv[1], GetLastError());
    return 1;
  }

  CacheProbe cacheProbe;
  if (!cacheProbe.install(engineDll,cacheRoot)) {
    std::printf("FAIL  cache test could not bind exactly the three OS dependency imports\n");
    return 1;
  }

  auto getFuncs = reinterpret_cast<PFN_BC250_DXVK_ENGINE_GET_FUNCS>(
    GetProcAddress(engineDll, BC250_DXVK_ENGINE_GET_FUNCS_NAME));

  BC250_DXVK_ENGINE_FUNCS funcs = { sizeof(funcs) };

  if (!getFuncs || !CheckHr(getFuncs(BC250_DXVK_ENGINE_ABI_VERSION, &funcs), "Bc250DxvkEngineGetFuncs"))
    return 1;

  g_callerThread = GetCurrentThreadId();
  g_realGetInstanceProcAddr = vk.getInstanceProcAddr;

  { char refuse[8] = { };
    g_refuseWorkerPipelines = GetEnvironmentVariableA("ENGINE_TEST_REFUSE_WORKER_PIPELINES", refuse, sizeof(refuse))
                           && refuse[0] == '1';
  }

  const CompileMode compileMode = PipelineCompileMode();
  std::printf("      pipeline compiles: %s\n", compileMode == CompileMode::CallingThread ? "on the calling thread"
    : compileMode == CompileMode::Workers ? "on pipeline workers" : "on pipeline workers, refused by the test");

  BC250_DXVK_VULKAN_INSTANCE vkInstance = { sizeof(vkInstance) };
  vkInstance.GetInstanceProcAddr = &HookedGetInstanceProcAddr;
  vkInstance.Instance            = instance;
  vkInstance.ApiVersion          = app.apiVersion;
  vkInstance.PhysicalDevice      = physDev;

  // Wall time of the adapter-level calls and of device creation, each of which imports its own DxvkInstance.
  // Informational: the development GPU says little about the BC-250.
  auto nowMs = [] {
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    return 1e3 * double(t.QuadPart) / double(f.QuadPart);
  };

  BC250_DXVK_ADAPTER_INFO adapterInfo = { sizeof(adapterInfo) };
  double tAdapter = nowMs();

  if (!CheckHr(funcs.GetAdapterInfo(&vkInstance, &adapterInfo), "GetAdapterInfo"))
    return 1;

  std::printf("      MaxFeatureLevel 0x%x, %.1f ms\n", adapterInfo.MaxFeatureLevel, nowMs() - tAdapter);

  BC250_DXVK_DEVICE_REQUIREMENTS req = { sizeof(req) };
  double tRequirements = nowMs();

  if (!CheckHr(funcs.QueryDeviceRequirements(&vkInstance, &req), "QueryDeviceRequirements"))
    return 1;

  std::printf("      %u device extensions, queue family %u, %.1f ms\n", req.ExtensionCount, req.QueueFamily,
    nowMs() - tRequirements);

  float priority = 1.0f;
  VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
  qci.queueFamilyIndex = req.QueueFamily;
  qci.queueCount       = 1u;
  qci.pQueuePriorities = &priority;

  VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
  dci.pNext                   = req.Features;
  dci.queueCreateInfoCount    = 1u;
  dci.pQueueCreateInfos       = &qci;
  dci.enabledExtensionCount   = req.ExtensionCount;
  dci.ppEnabledExtensionNames = req.ExtensionNames;

  VkDevice device = VK_NULL_HANDLE;
  VkResult vr = vk.createDevice(physDev, &dci, nullptr, &device);
  Check(vr == VK_SUCCESS, "vkCreateDevice with the engine's requirements");

  if (vr != VK_SUCCESS) {
    std::printf("      VkResult %d\n", vr);
    return 1;
  }

  auto dev = [&] (const char* name) { return vk.getDeviceProcAddr(device, name); };
  vk.destroyDevice              = reinterpret_cast<PFN_vkDestroyDevice>(dev("vkDestroyDevice"));
  vk.getDeviceQueue             = reinterpret_cast<PFN_vkGetDeviceQueue>(dev("vkGetDeviceQueue"));
  vk.createImage                = reinterpret_cast<PFN_vkCreateImage>(dev("vkCreateImage"));
  vk.destroyImage               = reinterpret_cast<PFN_vkDestroyImage>(dev("vkDestroyImage"));
  vk.getImageMemoryRequirements = reinterpret_cast<PFN_vkGetImageMemoryRequirements>(dev("vkGetImageMemoryRequirements"));
  vk.allocateMemory             = reinterpret_cast<PFN_vkAllocateMemory>(dev("vkAllocateMemory"));
  vk.freeMemory                 = reinterpret_cast<PFN_vkFreeMemory>(dev("vkFreeMemory"));
  vk.bindImageMemory            = reinterpret_cast<PFN_vkBindImageMemory>(dev("vkBindImageMemory"));
  vk.createBuffer               = reinterpret_cast<PFN_vkCreateBuffer>(dev("vkCreateBuffer"));
  vk.destroyBuffer              = reinterpret_cast<PFN_vkDestroyBuffer>(dev("vkDestroyBuffer"));
  vk.getBufferMemoryRequirements = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(dev("vkGetBufferMemoryRequirements"));
  vk.bindBufferMemory           = reinterpret_cast<PFN_vkBindBufferMemory>(dev("vkBindBufferMemory"));

  VkQueue queue = VK_NULL_HANDLE;
  vk.getDeviceQueue(device, req.QueueFamily, 0u, &queue);

  BC250_DXVK_VULKAN_DEVICE vkDevice = { sizeof(vkDevice) };
  vkDevice.Device         = device;
  vkDevice.Queue          = queue;
  vkDevice.QueueFamily    = req.QueueFamily;
  vkDevice.ExtensionCount = req.ExtensionCount;
  vkDevice.ExtensionNames = req.ExtensionNames;
  vkDevice.Features       = req.Features;

  Shell shell;
  InitializeCriticalSection(&shell.queueLock);
  shell.mainThread = GetCurrentThreadId();

  BC250_DXVK_SHELL_SERVICES services = { sizeof(services) };
  services.Shell     = &shell;
  services.QueueLock = &QueueLock;
  services.Log       = &Log;
  services.WorkerScope = &WorkerScope;
  services.ResolveMemory = &ResolveMemory;
  services.MemoryEvents  = &MemoryEvents;

  BC250_DXVK_DEVICE_CREATE_INFO createInfo = { sizeof(createInfo) };
  createInfo.AbiVersion   = BC250_DXVK_ENGINE_ABI_VERSION;
  createInfo.Instance     = &vkInstance;
  createInfo.Device       = &vkDevice;
  createInfo.Services     = &services;
  createInfo.FeatureLevel = adapterInfo.MaxFeatureLevel;
  createInfo.Threading    = BC250_DXVK_THREADING_INLINE;

  // A failed CreateDevice reports its reason through Log and leaves no sink behind: the real device's
  // lines below must then reach its own shell, not this one.
  {
    Shell probe;
    probe.mainThread = GetCurrentThreadId();

    BC250_DXVK_SHELL_SERVICES probeServices = { sizeof(probeServices) };
    probeServices.Shell = &probe;
    probeServices.Log   = &Log;

    BC250_DXVK_VULKAN_INSTANCE outside = vkInstance;
    outside.PhysicalDevice = reinterpret_cast<VkPhysicalDevice>(uintptr_t(0x10u));

    BC250_DXVK_DEVICE_CREATE_INFO probeInfo = createInfo;
    probeInfo.Instance = &outside;
    probeInfo.Services = &probeServices;

    IBc250DxvkDevice* none = nullptr;
    Check(funcs.CreateDevice(&probeInfo, &none) == E_INVALIDARG && !none,
      "CreateDevice rejects a physical device outside the instance");
    Check(probe.HasError("Physical device not in the imported instance"),
      "the failed CreateDevice reports its reason through Log, level 1");
  }

  std::set<DWORD> threadsBefore = ProcessThreads();

  // Arms the engine's out-of-memory injection (test switch outside the ABI) for the ABI 1.4 cases. It costs an
  // environment lookup per allocation, so benchmark runs leave it off, and so does the shader bench,
  // whose numbers an injected failure would make meaningless. A release-flavour engine has no
  // injection (BD-167), so the release build of this test skips those cases.
#ifdef AMDGPU_WDDM_LAB_FLAVOUR
  const bool releaseEngine = false;
#else
  const bool releaseEngine = true;
#endif
  const bool injectOutOfMemory = !bench && !benchTiling && !benchShaders && !releaseEngine;

  if (injectOutOfMemory)
    SetEnvironmentVariableA("BC250DXVK_TEST_OOM", "1");

  IBc250DxvkDevice* engine = nullptr;
  double tCreate = nowMs();

  if (!CheckHr(funcs.CreateDevice(&createInfo, &engine), "CreateDevice"))
    return 1;

  std::printf("      %.1f ms\n", nowMs() - tCreate);

  Check(shell.logLines.load() > 0u, "CreateDevice's own lines (device import) reach the shell's Log");

  Check(CacheProbe::folders.load()>0,"cache policy queried the process-token LocalAppData service");

  Microsoft::WRL::ComPtr<ID3D11Device> d3d;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
  CheckHr(engine->GetD3D11Device(IID_PPV_ARGS(&d3d)), "GetD3D11Device");
  CheckHr(engine->GetImmediateContext(IID_PPV_ARGS(&ctx)), "GetImmediateContext");

  if (!d3d || !ctx)
    return 1;

  Check(d3d->GetFeatureLevel() == adapterInfo.MaxFeatureLevel, "device feature level as requested");

  // ---- ABI 1.3: feature answers at other levels, for the shell's GetCaps check ----
  {
    Microsoft::WRL::ComPtr<IBc250DxvkDevice3> engine3;

    if (CheckHr(engine->QueryInterface(IID_PPV_ARGS(&engine3)), "QueryInterface IBc250DxvkDevice3")) {
      struct FeatureCase { D3D11_FEATURE feature; UINT size; };
      static const FeatureCase s_features[] = {
        { D3D11_FEATURE_THREADING,                      sizeof(D3D11_FEATURE_DATA_THREADING) },
        { D3D11_FEATURE_DOUBLES,                        sizeof(D3D11_FEATURE_DATA_DOUBLES) },
        { D3D11_FEATURE_D3D10_X_HARDWARE_OPTIONS,       sizeof(D3D11_FEATURE_DATA_D3D10_X_HARDWARE_OPTIONS) },
        { D3D11_FEATURE_D3D11_OPTIONS,                  sizeof(D3D11_FEATURE_DATA_D3D11_OPTIONS) },
        { D3D11_FEATURE_ARCHITECTURE_INFO,              sizeof(D3D11_FEATURE_DATA_ARCHITECTURE_INFO) },
        { D3D11_FEATURE_D3D9_OPTIONS,                   sizeof(D3D11_FEATURE_DATA_D3D9_OPTIONS) },
        { D3D11_FEATURE_SHADER_MIN_PRECISION_SUPPORT,   sizeof(D3D11_FEATURE_DATA_SHADER_MIN_PRECISION_SUPPORT) },
        { D3D11_FEATURE_D3D9_SHADOW_SUPPORT,            sizeof(D3D11_FEATURE_DATA_D3D9_SHADOW_SUPPORT) },
        { D3D11_FEATURE_D3D11_OPTIONS1,                 sizeof(D3D11_FEATURE_DATA_D3D11_OPTIONS1) },
        { D3D11_FEATURE_D3D9_SIMPLE_INSTANCING_SUPPORT, sizeof(D3D11_FEATURE_DATA_D3D9_SIMPLE_INSTANCING_SUPPORT) },
        { D3D11_FEATURE_MARKER_SUPPORT,                 sizeof(D3D11_FEATURE_DATA_MARKER_SUPPORT) },
        { D3D11_FEATURE_D3D9_OPTIONS1,                  sizeof(D3D11_FEATURE_DATA_D3D9_OPTIONS1) },
        { D3D11_FEATURE_D3D11_OPTIONS2,                 sizeof(D3D11_FEATURE_DATA_D3D11_OPTIONS2) },
        { D3D11_FEATURE_D3D11_OPTIONS3,                 sizeof(D3D11_FEATURE_DATA_D3D11_OPTIONS3) },
        { D3D11_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT,    sizeof(D3D11_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT) },
        { D3D11_FEATURE_D3D11_OPTIONS4,                 sizeof(D3D11_FEATURE_DATA_D3D11_OPTIONS4) },
        { D3D11_FEATURE_SHADER_CACHE,                   sizeof(D3D11_FEATURE_DATA_SHADER_CACHE) },
        { D3D11_FEATURE_D3D11_OPTIONS5,                 sizeof(D3D11_FEATURE_DATA_D3D11_OPTIONS5) },
      };

      // Positive control: at the device's own level every answer is the device's, byte for byte
      bool same = true;

      for (const auto& f : s_features) {
        std::array<BYTE, 128> atLevel = { }, fromDevice = { };

        HRESULT hrLevel = f.size <= atLevel.size()
          ? engine3->CheckFeatureSupportAtLevel(d3d->GetFeatureLevel(), f.feature, atLevel.data(), f.size)
          : E_FAIL;
        HRESULT hrDevice = f.size <= fromDevice.size()
          ? d3d->CheckFeatureSupport(f.feature, fromDevice.data(), f.size)
          : E_FAIL;

        if (hrLevel != S_OK || hrDevice != S_OK || std::memcmp(atLevel.data(), fromDevice.data(), f.size)) {
          std::printf("      feature %d: hr 0x%08lX, device hr 0x%08lX, data %s\n", f.feature,
            static_cast<unsigned long>(hrLevel), static_cast<unsigned long>(hrDevice),
            std::memcmp(atLevel.data(), fromDevice.data(), f.size) ? "differ" : "same");
          same = false;
        }
      }

      Check(same, "CheckFeatureSupportAtLevel at the device's level: 18 features as the device answers them");

      // The record a static GetCaps table must agree with: the answers at MaxFeatureLevel of GetAdapterInfo
      D3D_FEATURE_LEVEL max = adapterInfo.MaxFeatureLevel;
      D3D11_FEATURE_DATA_DOUBLES doubles = { };
      D3D11_FEATURE_DATA_D3D10_X_HARDWARE_OPTIONS d3d10 = { };
      D3D11_FEATURE_DATA_D3D11_OPTIONS options = { };
      D3D11_FEATURE_DATA_ARCHITECTURE_INFO arch = { };
      D3D11_FEATURE_DATA_SHADER_MIN_PRECISION_SUPPORT precision = { };
      D3D11_FEATURE_DATA_D3D11_OPTIONS1 options1 = { };
      D3D11_FEATURE_DATA_D3D11_OPTIONS2 options2 = { };
      D3D11_FEATURE_DATA_D3D11_OPTIONS3 options3 = { };
      D3D11_FEATURE_DATA_D3D11_OPTIONS5 options5 = { };

      bool record = SUCCEEDED(engine3->CheckFeatureSupportAtLevel(max, D3D11_FEATURE_DOUBLES, &doubles, sizeof(doubles)))
        && SUCCEEDED(engine3->CheckFeatureSupportAtLevel(max, D3D11_FEATURE_D3D10_X_HARDWARE_OPTIONS, &d3d10, sizeof(d3d10)))
        && SUCCEEDED(engine3->CheckFeatureSupportAtLevel(max, D3D11_FEATURE_D3D11_OPTIONS, &options, sizeof(options)))
        && SUCCEEDED(engine3->CheckFeatureSupportAtLevel(max, D3D11_FEATURE_ARCHITECTURE_INFO, &arch, sizeof(arch)))
        && SUCCEEDED(engine3->CheckFeatureSupportAtLevel(max, D3D11_FEATURE_SHADER_MIN_PRECISION_SUPPORT, &precision, sizeof(precision)))
        && SUCCEEDED(engine3->CheckFeatureSupportAtLevel(max, D3D11_FEATURE_D3D11_OPTIONS1, &options1, sizeof(options1)))
        && SUCCEEDED(engine3->CheckFeatureSupportAtLevel(max, D3D11_FEATURE_D3D11_OPTIONS2, &options2, sizeof(options2)))
        && SUCCEEDED(engine3->CheckFeatureSupportAtLevel(max, D3D11_FEATURE_D3D11_OPTIONS3, &options3, sizeof(options3)))
        && SUCCEEDED(engine3->CheckFeatureSupportAtLevel(max, D3D11_FEATURE_D3D11_OPTIONS5, &options5, sizeof(options5)));

      Check(record, "CheckFeatureSupportAtLevel at MaxFeatureLevel: the GetCaps record");

      if (record) {
        std::printf("      caps at 0x%x: doubles %d, compute+raw %d, logic op %d, extended doubles %d, "
          "min precision %u/%u, TBDR %d\n", max, doubles.DoublePrecisionFloatShaderOps,
          d3d10.ComputeShaders_Plus_RawAndStructuredBuffers_Via_Shader_4_x, options.OutputMergerLogicOp,
          options.ExtendedDoublesShaderInstructions, unsigned(precision.PixelShaderMinPrecision),
          unsigned(precision.AllOtherShaderStagesMinPrecision), arch.TileBasedDeferredRenderer);
        std::printf("      typed UAV loads %d, ROVs %d, stencil ref %d, tiled tier %d, min/max filtering %d, "
          "conservative tier %d, VP/RT index anywhere %d, shared tier %d\n",
          options2.TypedUAVLoadAdditionalFormats, options2.ROVsSupported, options2.PSSpecifiedStencilRefSupported,
          int(options2.TiledResourcesTier), options1.MinMaxFiltering, int(options2.ConservativeRasterizationTier),
          options3.VPAndRTArrayIndexFromAnyShaderFeedingRasterizer, int(options5.SharedResourceTier));
      }

      // The level applies: doubles need 11_0 in DXVK, whatever the hardware has
      D3D11_FEATURE_DATA_DOUBLES doubles10 = { TRUE };
      Check(engine3->CheckFeatureSupportAtLevel(D3D_FEATURE_LEVEL_10_0, D3D11_FEATURE_DOUBLES, &doubles10,
          sizeof(doubles10)) == S_OK && !doubles10.DoublePrecisionFloatShaderOps,
        "CheckFeatureSupportAtLevel 10_0: no doubles below 11_0");

      D3D11_FEATURE_DATA_FORMAT_SUPPORT format = { DXGI_FORMAT_R8G8B8A8_UNORM };
      Check(engine3->CheckFeatureSupportAtLevel(D3D_FEATURE_LEVEL(0xf000), D3D11_FEATURE_DOUBLES, &doubles,
          sizeof(doubles)) == E_INVALIDARG
        && engine3->CheckFeatureSupportAtLevel(D3D_FEATURE_LEVEL(0x1000), D3D11_FEATURE_DOUBLES, &doubles,
          sizeof(doubles)) == E_INVALIDARG
        && engine3->CheckFeatureSupportAtLevel(max, D3D11_FEATURE_FORMAT_SUPPORT, &format, sizeof(format)) == E_INVALIDARG
        && engine3->CheckFeatureSupportAtLevel(max, D3D11_FEATURE_DOUBLES, nullptr, sizeof(doubles)) == E_INVALIDARG
        && engine3->CheckFeatureSupportAtLevel(max, D3D11_FEATURE_DOUBLES, &options, sizeof(options)) == E_INVALIDARG,
        "CheckFeatureSupportAtLevel rejects levels out of range, format queries, NULL data and a wrong size");
    }
  }

  // ---- ABI 1.4: out of memory, deferred errors, trim ----
  {
    Microsoft::WRL::ComPtr<IBc250DxvkDevice4> engine4;

    if (CheckHr(engine->QueryInterface(IID_PPV_ARGS(&engine4)), "QueryInterface IBc250DxvkDevice4")) {
      Check(engine4->TakeDeferredError() == S_OK, "TakeDeferredError: nothing recorded after CreateDevice");

      // 1 MiB each: above the local allocation cache and twice the context's staging buffer, so every call
      // below reaches the allocator.
      D3D11_BUFFER_DESC dynDesc = { 1u << 20, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE };
      D3D11_BUFFER_DESC defDesc = { 1u << 20, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER };
      Microsoft::WRL::ComPtr<ID3D11Buffer> dyn, def;
      CheckHr(d3d->CreateBuffer(&dynDesc, nullptr, &dyn), "CreateBuffer (1 MiB dynamic)");
      CheckHr(d3d->CreateBuffer(&defDesc, nullptr, &def), "CreateBuffer (1 MiB default)");

      std::vector<uint8_t> upload(1u << 20, 0x5au);

      if (!injectOutOfMemory) {
        std::printf("SKIP  injected out of memory (%s)\n",
          releaseEngine ? "release flavour: the engine has no injection" : "benchmark run");
      } else if (dyn && def) {
        SetEnvironmentVariableA("BC250DXVK_TEST_OOM_NOW", "1");

        Microsoft::WRL::ComPtr<ID3D11Buffer> noBuffer;
        HRESULT hrBuffer = d3d->CreateBuffer(&defDesc, nullptr, &noBuffer);

        D3D11_TEXTURE2D_DESC texDesc = { 256u, 256u, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, { 1u, 0u },
          D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE };
        Microsoft::WRL::ComPtr<ID3D11Texture2D> noTexture;
        HRESULT hrTexture = d3d->CreateTexture2D(&texDesc, nullptr, &noTexture);

        D3D11_MAPPED_SUBRESOURCE mapped = { };
        mapped.pData = upload.data();
        HRESULT hrMap = ctx->Map(dyn.Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped);

        ctx->UpdateSubresource(def.Get(), 0u, nullptr, upload.data(), 0u, 0u);

        SetEnvironmentVariableA("BC250DXVK_TEST_OOM_NOW", nullptr);

        Check(hrBuffer == E_OUTOFMEMORY && !noBuffer, "out of memory: CreateBuffer returns E_OUTOFMEMORY, no buffer");
        Check(hrTexture == E_OUTOFMEMORY && !noTexture,
          "out of memory: CreateTexture2D returns E_OUTOFMEMORY, no texture");
        Check(hrMap == E_OUTOFMEMORY && !mapped.pData,
          "out of memory: Map(WRITE_DISCARD) returns E_OUTOFMEMORY with pData NULL");
        Check(engine4->TakeDeferredError() == E_OUTOFMEMORY,
          "out of memory: UpdateSubresource records E_OUTOFMEMORY for TakeDeferredError");
        Check(engine4->TakeDeferredError() == S_OK, "TakeDeferredError clears what it returned");

        // Memory is back: the same calls succeed and the device lives
        HRESULT hrRemap = ctx->Map(dyn.Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped);

        if (SUCCEEDED(hrRemap))
          ctx->Unmap(dyn.Get(), 0u);

        ctx->UpdateSubresource(def.Get(), 0u, nullptr, upload.data(), 0u, 0u);
        ctx->Flush();

        Check(hrRemap == S_OK && engine4->TakeDeferredError() == S_OK && d3d->GetDeviceRemovedReason() == S_OK,
          "after out of memory: Map and UpdateSubresource succeed, device not removed");
      }

      // TrimMemory returns released memory to the driver. Usage as the driver reports it for the process
      // (VK_EXT_memory_budget) counts Vulkan memory blocks, which is what a trim can change. The query needs
      // the physical device to support the extension, not the device to enable it.
      bool haveBudget = false;
      auto enumerateExtensions = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
        vk.getInstanceProcAddr(instance, "vkEnumerateDeviceExtensionProperties"));

      if (enumerateExtensions) {
        uint32_t extCount = 0u;
        enumerateExtensions(physDev, nullptr, &extCount, nullptr);
        std::vector<VkExtensionProperties> exts(extCount);
        enumerateExtensions(physDev, nullptr, &extCount, exts.data());

        for (const auto& e : exts)
          haveBudget |= !std::strcmp(e.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
      }

      auto getMemoryProperties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2>(
        vk.getInstanceProcAddr(instance, "vkGetPhysicalDeviceMemoryProperties2"));

      auto usage = [&] {
        VkPhysicalDeviceMemoryBudgetPropertiesEXT budget = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT };
        VkPhysicalDeviceMemoryProperties2 props = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &budget };
        getMemoryProperties2(physDev, &props);

        VkDeviceSize sum = 0u;

        for (uint32_t i = 0u; i < props.memoryProperties.memoryHeapCount; i++)
          sum += budget.heapUsage[i];

        return sum;
      };

      constexpr UINT TrimBuffers = 256u;
      constexpr VkDeviceSize MiB = VkDeviceSize(1u) << 20;

      if (!haveBudget || !getMemoryProperties2) {
        std::printf("SKIP  TrimMemory measurement: VK_EXT_memory_budget not supported\n");
        Check(engine4->TrimMemory() == S_OK, "TrimMemory");
      } else {
        VkDeviceSize before = usage();
        std::vector<Microsoft::WRL::ComPtr<ID3D11Buffer>> buffers(TrimBuffers);
        bool created = true;

        for (auto& b : buffers)
          created &= SUCCEEDED(d3d->CreateBuffer(&defDesc, nullptr, &b));

        ctx->Flush();
        VkDeviceSize allocated = usage();

        buffers.clear();
        ctx->Flush();
        VkDeviceSize released = usage();

        double t0 = nowMs();
        HRESULT hrTrim = engine4->TrimMemory();
        double trimMs = nowMs() - t0;
        VkDeviceSize trimmed = usage();

        std::printf("      heap usage MiB: before %llu, %u x 1 MiB buffers %llu, released %llu, trimmed %llu (%.1f ms)\n",
          (unsigned long long)(before / MiB), TrimBuffers, (unsigned long long)(allocated / MiB),
          (unsigned long long)(released / MiB), (unsigned long long)(trimmed / MiB), trimMs);

        // The engine's own count of Vulkan memory it holds, from its info line
        for (const auto& line : shell.lines) {
          if (line.find("TrimMemory: device memory") != std::string::npos)
            std::printf("      %s\n", line.c_str());
        }

        Check(created && allocated >= before + (TrimBuffers / 2u) * MiB,
          "TrimMemory setup: 256 MiB of default buffers show in the driver's heap usage");
        Check(hrTrim == S_OK && trimmed + (TrimBuffers * 3u / 4u) * MiB <= allocated,
          "TrimMemory gives at least 3/4 of the released buffers' memory back to the driver");
      }

      Check(engine4->TakeDeferredError() == S_OK && d3d->GetDeviceRemovedReason() == S_OK,
        "after TrimMemory: no deferred error, device not removed");
    }
  }

  // ---- ABI 1.6: offerable memory (BD-309) ----
  {
    // The hosted ICD's private query (Mesa src/amd/vulkan/radv_bc250_memory.h, revision 1), declared here as the
    // shell declares it. Only a driver loaded with --icd has it; through the loader the kernel half is skipped.
    struct MemoryAllocation {
      uint32_t revision;
      uint32_t size;
      uint32_t allocation;
      uint32_t flags;
      uint64_t bytes;
    };

    typedef VkResult (VKAPI_PTR *PFN_GetMemoryAllocation)(VkDevice, VkDeviceMemory, MemoryAllocation*);
    constexpr uint32_t CpuMapped = 0x1u;

    auto getAllocation = icdPath ? reinterpret_cast<PFN_GetMemoryAllocation>(
      vk.getInstanceProcAddr(VK_NULL_HANDLE, "bc250GetMemoryAllocation")) : nullptr;

    // VK_SUCCESS and the allocation, or the VkResult; flags in *pFlags
    auto queryAllocation = [&] (VkDeviceMemory memory, uint32_t* pFlags) -> uint32_t {
      MemoryAllocation info = { 1u, uint32_t(sizeof(MemoryAllocation)) };
      VkResult vr = getAllocation(device, memory, &info);
      *pFlags = info.flags;
      return vr == VK_SUCCESS ? info.allocation : 0u;
    };

    Microsoft::WRL::ComPtr<IBc250DxvkDevice5> engine5;

    if (CheckHr(engine->QueryInterface(IID_PPV_ARGS(&engine5)), "QueryInterface IBc250DxvkDevice5")) {
      if (!getAllocation)
        std::printf("SKIP  kernel allocations of offerable memory: %s\n",
          icdPath ? "the ICD has no bc250GetMemoryAllocation" : "no --icd, the loader does not pass private queries");

      constexpr UINT Side = 1024u;                  // 4 MiB of RGBA8, the size of the HLK Working Set texture
      constexpr UINT Bytes = Side * Side * 4u;

      auto fill = [] (UINT seed) {
        std::vector<uint32_t> data(Bytes / 4u);

        for (size_t i = 0u; i < data.size(); i++)
          data[i] = uint32_t(i * 2654435761u) ^ seed;

        return data;
      };

      // Reads a 2D texture or a buffer back through a staging copy; empty on failure
      auto readBack = [&] (ID3D11Resource* resource) {
        std::vector<uint32_t> result;
        D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        resource->GetType(&dim);

        Microsoft::WRL::ComPtr<ID3D11Resource> staging;

        if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
          D3D11_BUFFER_DESC desc = { };
          static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
          desc.Usage = D3D11_USAGE_STAGING; desc.BindFlags = 0u; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
          desc.MiscFlags = 0u;
          Microsoft::WRL::ComPtr<ID3D11Buffer> b;

          if (SUCCEEDED(d3d->CreateBuffer(&desc, nullptr, &b)))
            staging = b;
        } else {
          D3D11_TEXTURE2D_DESC desc = { };
          static_cast<ID3D11Texture2D*>(resource)->GetDesc(&desc);
          desc.Usage = D3D11_USAGE_STAGING; desc.BindFlags = 0u; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
          desc.MiscFlags = 0u;
          Microsoft::WRL::ComPtr<ID3D11Texture2D> t;

          if (SUCCEEDED(d3d->CreateTexture2D(&desc, nullptr, &t)))
            staging = t;
        }

        if (!staging)
          return result;

        ctx->CopyResource(staging.Get(), resource);

        D3D11_MAPPED_SUBRESOURCE mapped = { };

        if (FAILED(ctx->Map(staging.Get(), 0u, D3D11_MAP_READ, 0u, &mapped)))
          return result;

        result.resize(Bytes / 4u);

        if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
          std::memcpy(result.data(), mapped.pData, Bytes);
        } else {
          for (UINT y = 0u; y < Side; y++)
            std::memcpy(&result[y * Side], static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch, Side * 4u);
        }

        ctx->Unmap(staging.Get(), 0u);
        return result;
      };

      // PrepareOffer with four entries; checks the kernel half when the ICD answers
      struct Prepared {
        HRESULT hr = E_FAIL;
        UINT count = ~0u;
        BC250_DXVK_OFFER_MEMORY memory[4] = { };
        bool allocations = true;          // every memory is a kernel allocation with no CPU lock
      };

      auto prepare = [&] (ID3D11Resource* resource, UINT capacity = 4u) {
        Prepared p;
        p.hr = engine5->PrepareOffer(resource, capacity, p.memory, &p.count);

        if (p.hr == S_OK && getAllocation) {
          for (UINT i = 0u; i < p.count; i++) {
            uint32_t flags = 0u;
            p.allocations &= queryAllocation(p.memory[i].Memory, &flags) != 0u && !(flags & CpuMapped);
          }
        }

        return p;
      };

      BC250_DXVK_OFFER_MEMORY none[1] = { };
      UINT noneCount = 7u;
      Check(engine5->PrepareOffer(nullptr, 1u, none, &noneCount) == E_INVALIDARG
         && engine5->EndOffer(nullptr, 0u) == E_INVALIDARG,
        "PrepareOffer and EndOffer reject a NULL resource");

      // 1. The Working Set case: a staging texture the CPU wrote. Its memory is its own (created so at the
      //    default d3d11.offerDedicatedStagingSize), the CPU map goes for the offer and comes back after it.
      D3D11_TEXTURE2D_DESC stagingDesc = { Side, Side, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, { 1u, 0u },
        D3D11_USAGE_STAGING, 0u, D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE };
      Microsoft::WRL::ComPtr<ID3D11Texture2D> stagingTex;
      std::vector<uint32_t> pattern = fill(0x5a5a0001u);

      if (CheckHr(d3d->CreateTexture2D(&stagingDesc, nullptr, &stagingTex), "CreateTexture2D (4 MiB staging)")) {
        D3D11_MAPPED_SUBRESOURCE mapped = { };

        if (CheckHr(ctx->Map(stagingTex.Get(), 0u, D3D11_MAP_WRITE, 0u, &mapped), "Map WRITE (staging)")) {
          for (UINT y = 0u; y < Side; y++)
            std::memcpy(static_cast<uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch, &pattern[y * Side], Side * 4u);

          // Negative control: a subresource the application holds mapped is not offerable
          Prepared held = prepare(stagingTex.Get());
          Check(held.hr == S_FALSE && held.count == 0u, "PrepareOffer: a mapped staging texture is S_FALSE, count 0");

          ctx->Unmap(stagingTex.Get(), 0u);
        }

        Prepared p = prepare(stagingTex.Get());
        Check(p.hr == S_OK && p.count == 1u && p.memory[0].Memory && p.memory[0].Size >= Bytes,
          "PrepareOffer: a 4 MiB staging texture is one memory object of at least 4 MiB");

        if (getAllocation) {
          Check(p.allocations, "PrepareOffer: the staging memory is a kernel allocation, not CPU-locked");

          uint32_t flagsAfter = 0u;
          Check(engine5->EndOffer(stagingTex.Get(), 0u) == S_OK
             && queryAllocation(p.memory[0].Memory, &flagsAfter) != 0u && (flagsAfter & CpuMapped),
            "EndOffer: the staging memory is CPU-mapped again (control for the unmap)");
        } else {
          Check(engine5->EndOffer(stagingTex.Get(), 0u) == S_OK, "EndOffer (staging)");
        }

        D3D11_MAPPED_SUBRESOURCE again = { };
        bool same = false;

        if (SUCCEEDED(ctx->Map(stagingTex.Get(), 0u, D3D11_MAP_READ, 0u, &again)) && again.pData) {
          same = true;

          for (UINT y = 0u; y < Side && same; y++)
            same = !std::memcmp(static_cast<const uint8_t*>(again.pData) + size_t(y) * again.RowPitch, &pattern[y * Side], Side * 4u);

          ctx->Unmap(stagingTex.Get(), 0u);
        }

        Check(same, "after EndOffer: Map READ of the staging texture returns what the CPU wrote");

        Prepared second = prepare(stagingTex.Get());
        Check(second.hr == S_OK && second.count == 1u && second.memory[0].Memory == p.memory[0].Memory,
          "PrepareOffer again: the same memory object (nothing moves twice)");
        Check(engine5->EndOffer(stagingTex.Get(), 0u) == S_OK, "EndOffer (second offer)");
      }

      // 2. Negative control for the size rule: a small staging texture shares memory and is not offerable
      D3D11_TEXTURE2D_DESC smallDesc = stagingDesc;
      smallDesc.Width = smallDesc.Height = 64u;
      Microsoft::WRL::ComPtr<ID3D11Texture2D> smallTex;

      if (CheckHr(d3d->CreateTexture2D(&smallDesc, nullptr, &smallTex), "CreateTexture2D (16 KiB staging)")) {
        Prepared p = prepare(smallTex.Get());
        Check(p.hr == S_FALSE && p.count == 0u, "PrepareOffer: a 16 KiB staging texture is S_FALSE (suballocated, mapped)");
        Check(engine5->EndOffer(smallTex.Get(), 0u) == S_OK, "EndOffer without a PrepareOffer leaves it as it is");

        D3D11_MAPPED_SUBRESOURCE mapped = { };
        bool mapsAgain = SUCCEEDED(ctx->Map(smallTex.Get(), 0u, D3D11_MAP_WRITE, 0u, &mapped)) && mapped.pData;

        if (mapsAgain)
          ctx->Unmap(smallTex.Get(), 0u);

        Check(mapsAgain, "the small staging texture still maps after the refused offer");
      }

      // 3. GPU-only textures on memory of their own from their creation (4 MiB, at least d3d11.offerDedicatedSize,
      //    BD-373); smaller ones are suballocated and not offerable (the ABI 1.8 block below). One keeps its content
      //    (EndOffer without DISCARDED), the other starts again from zero (DISCARDED); each is the control of the other.
      D3D11_TEXTURE2D_DESC defaultDesc = { Side, Side, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, { 1u, 0u },
        D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET };
      Microsoft::WRL::ComPtr<ID3D11Texture2D> kept, discarded;
      std::vector<uint32_t> keptPattern = fill(0x11110002u);

      if (CheckHr(d3d->CreateTexture2D(&defaultDesc, nullptr, &kept), "CreateTexture2D (4 MiB default, kept)")
       && CheckHr(d3d->CreateTexture2D(&defaultDesc, nullptr, &discarded), "CreateTexture2D (4 MiB default, discarded)")) {
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        CheckHr(d3d->CreateShaderResourceView(kept.Get(), nullptr, &srv), "CreateShaderResourceView (offered texture)");

        ctx->UpdateSubresource(kept.Get(), 0u, nullptr, keptPattern.data(), Side * 4u, 0u);
        ctx->UpdateSubresource(discarded.Get(), 0u, nullptr, keptPattern.data(), Side * 4u, 0u);

        Prepared pk = prepare(kept.Get());
        Prepared pd = prepare(discarded.Get());
        Check(pk.hr == S_OK && pk.count == 1u && pk.memory[0].Size >= Bytes
           && pd.hr == S_OK && pd.count == 1u && pd.memory[0].Memory != pk.memory[0].Memory,
          "PrepareOffer: each 4 MiB default texture is one memory object of its own");

        if (getAllocation)
          Check(pk.allocations && pd.allocations, "PrepareOffer: the default textures' memory is a kernel allocation each");

        Check(engine5->EndOffer(kept.Get(), 0u) == S_OK
           && engine5->EndOffer(discarded.Get(), BC250_DXVK_END_OFFER_DISCARDED) == S_OK,
          "EndOffer: kept and discarded");

        std::vector<uint32_t> keptData = readBack(kept.Get());
        std::vector<uint32_t> discardedData = readBack(discarded.Get());

        Check(keptData == keptPattern, "after EndOffer: the kept texture holds its content");
        Check(!discardedData.empty() && std::all_of(discardedData.begin(), discardedData.end(),
          [] (uint32_t v) { return v == 0u; }), "after EndOffer(DISCARDED): the texture reads zero");

        Prepared again = prepare(kept.Get());
        Check(again.hr == S_OK && again.count == 1u && again.memory[0].Memory == pk.memory[0].Memory,
          "PrepareOffer again: the texture keeps its memory");
        Check(engine5->EndOffer(kept.Get(), 0u) == S_OK, "EndOffer (second offer of the default texture)");

        // A read through CopyResource after the second offer is the check; a copy through a draw is out of scope
        Check(readBack(kept.Get()) == keptPattern, "after the second offer: the kept texture still holds its content");
      }

      // 4. A 4 MiB default buffer (memory of its own since its creation) keeps its content; a dynamic buffer is
      //    suballocated and mapped: S_FALSE
      D3D11_BUFFER_DESC defBufDesc = { Bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE };
      D3D11_BUFFER_DESC dynBufDesc = { 1u << 16, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE };
      Microsoft::WRL::ComPtr<ID3D11Buffer> defBuf, dynBuf;
      std::vector<uint32_t> bufPattern = fill(0x22220003u);
      D3D11_SUBRESOURCE_DATA bufData = { bufPattern.data() };

      if (CheckHr(d3d->CreateBuffer(&defBufDesc, &bufData, &defBuf), "CreateBuffer (4 MiB default)")) {
        Prepared p = prepare(defBuf.Get());
        Check(p.hr == S_OK && p.count == 1u && p.memory[0].Size >= Bytes, "PrepareOffer: a default buffer is one memory object");

        if (getAllocation)
          Check(p.allocations, "PrepareOffer: the default buffer's memory is a kernel allocation");

        Check(engine5->EndOffer(defBuf.Get(), 0u) == S_OK, "EndOffer (default buffer)");
        Check(readBack(defBuf.Get()) == bufPattern, "after EndOffer: the default buffer holds its content");

        // Negative control for the capacity: no room for the one memory object
        Prepared tight = prepare(defBuf.Get(), 0u);
        Check(tight.hr == S_FALSE && tight.count == 0u, "PrepareOffer with capacity 0 is S_FALSE, count 0");
      }

      if (CheckHr(d3d->CreateBuffer(&dynBufDesc, nullptr, &dynBuf), "CreateBuffer (64 KiB dynamic)")) {
        Prepared p = prepare(dynBuf.Get());
        Check(p.hr == S_FALSE && p.count == 0u, "PrepareOffer: a dynamic buffer is S_FALSE (suballocated, mapped)");

        D3D11_MAPPED_SUBRESOURCE mapped = { };
        bool maps = SUCCEEDED(ctx->Map(dynBuf.Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)) && mapped.pData;

        if (maps)
          ctx->Unmap(dynBuf.Get(), 0u);

        Check(maps, "the dynamic buffer still maps after the refused offer");
      }

      // 5. A large staging buffer: its own memory, D3D11Buffer's cached map pointer follows the release
      D3D11_BUFFER_DESC stagingBufDesc = { 2u << 20, D3D11_USAGE_STAGING, 0u, D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE };
      Microsoft::WRL::ComPtr<ID3D11Buffer> stagingBuf;

      if (CheckHr(d3d->CreateBuffer(&stagingBufDesc, nullptr, &stagingBuf), "CreateBuffer (2 MiB staging)")) {
        D3D11_MAPPED_SUBRESOURCE mapped = { };

        if (SUCCEEDED(ctx->Map(stagingBuf.Get(), 0u, D3D11_MAP_WRITE, 0u, &mapped))) {
          std::memset(mapped.pData, 0x3c, 2u << 20);
          ctx->Unmap(stagingBuf.Get(), 0u);
        }

        Prepared p = prepare(stagingBuf.Get());
        Check(p.hr == S_OK && p.count == 1u, "PrepareOffer: a 2 MiB staging buffer is one memory object");

        if (getAllocation)
          Check(p.allocations, "PrepareOffer: the staging buffer's memory is a kernel allocation, not CPU-locked");

        Check(engine5->EndOffer(stagingBuf.Get(), 0u) == S_OK, "EndOffer (staging buffer)");

        D3D11_MAPPED_SUBRESOURCE again = { };
        bool same = SUCCEEDED(ctx->Map(stagingBuf.Get(), 0u, D3D11_MAP_READ, 0u, &again)) && again.pData;

        if (same) {
          const uint8_t* bytes = static_cast<const uint8_t*>(again.pData);
          same = bytes[0] == 0x3c && bytes[(2u << 20) - 1u] == 0x3c;
          ctx->Unmap(stagingBuf.Get(), 0u);
        }

        Check(same, "after EndOffer: the staging buffer maps again with its content");
      }

      // 6. Negative control: a shared texture is never offered with its memory
      D3D11_TEXTURE2D_DESC sharedDesc = defaultDesc;
      sharedDesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
      Microsoft::WRL::ComPtr<ID3D11Texture2D> sharedTex;

      if (SUCCEEDED(d3d->CreateTexture2D(&sharedDesc, nullptr, &sharedTex))) {
        Prepared p = prepare(sharedTex.Get());
        Check(p.hr == S_FALSE && p.count == 0u, "PrepareOffer: a shared texture is S_FALSE");
      } else {
        std::printf("SKIP  shared texture offer: CreateTexture2D(MISC_SHARED) failed on this adapter\n");
      }

      Check(d3d->GetDeviceRemovedReason() == S_OK, "after the offer cases: device not removed");
    }
  }

  // ---- ABI 1.6: the memory that an offer leaves behind (BD-372, HLK OfferReclaim11 Lower Commit) ----
  {
    // The HLK test per try: 60 pairs of a 4 MiB DEFAULT texture with a view and a 4 MiB staging texture that the
    // CPU fills, a snapshot of the system commit, an offer with ALLOW_DECOMMIT of every resource, a GPU drain,
    // a kernel trim pass that decommits the offered memory, and the commit again. It passes when
    //   commit after <= snapshot - decommitted + 32 MiB.
    // The trim is a kernel pass: the UMD gets no Trim call. The decommit takes away exactly the memory that
    // PrepareOffer reported, so the rule is the same as: the Vulkan memory that the process holds after the
    // offers (offered memory included) is not more than 32 MiB above the snapshot. Since BD-373 an offer never
    // moves storage: the textures have memory of their own from their creation (d3d11.offerDedicatedSize, the
    // staging rule), so the offers leave no memory behind. This model is the guard of that. Here the driver's heap usage
    // (VK_EXT_memory_budget) is the commit, and the kernel half is not needed: nothing is offered to a kernel.
    Microsoft::WRL::ComPtr<IBc250DxvkDevice5> engine5;
    bool haveBudget = false;
    auto enumerateExtensions = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
      vk.getInstanceProcAddr(instance, "vkEnumerateDeviceExtensionProperties"));
    auto getMemoryProperties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2>(
      vk.getInstanceProcAddr(instance, "vkGetPhysicalDeviceMemoryProperties2"));

    if (enumerateExtensions) {
      uint32_t extCount = 0u;
      enumerateExtensions(physDev, nullptr, &extCount, nullptr);
      std::vector<VkExtensionProperties> exts(extCount);
      enumerateExtensions(physDev, nullptr, &extCount, exts.data());

      for (const auto& e : exts)
        haveBudget |= !std::strcmp(e.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    }

    if (!haveBudget || !getMemoryProperties2) {
      std::printf("SKIP  offer leftover (Lower Commit model): VK_EXT_memory_budget not supported\n");
    } else if (CheckHr(engine->QueryInterface(IID_PPV_ARGS(&engine5)), "QueryInterface IBc250DxvkDevice5 (Lower Commit model)")) {
      constexpr UINT Pairs = 60u;
      constexpr UINT Side = 1024u;                          // 4 MiB of RGBA8: 60 x 2 x 4 MiB = TOTAL_SIZE_MANY
      constexpr UINT Tries = 5u;
      constexpr VkDeviceSize MiB = VkDeviceSize(1u) << 20;
      constexpr VkDeviceSize Margin = 32u * MiB;            // the test's margin

      struct HeapUsage {
        uint32_t count = 0u;
        VkDeviceSize heap[VK_MAX_MEMORY_HEAPS] = { };
        VkDeviceSize total = 0u;
      };

      auto usage = [&] {
        VkPhysicalDeviceMemoryBudgetPropertiesEXT budget = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT };
        VkPhysicalDeviceMemoryProperties2 props = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &budget };
        getMemoryProperties2(physDev, &props);

        HeapUsage u;
        u.count = props.memoryProperties.memoryHeapCount;

        for (uint32_t i = 0u; i < u.count; i++) {
          u.heap[i] = budget.heapUsage[i];
          u.total += budget.heapUsage[i];
        }

        return u;
      };

      auto heaps = [&] (const HeapUsage& u) {
        std::string text;

        for (uint32_t i = 0u; i < u.count; i++) {
          char part[48];
          std::snprintf(part, sizeof(part), "%sheap %u %llu", i ? ", " : "", i, (unsigned long long)(u.heap[i] / MiB));
          text += part;
        }

        return text;
      };

      // The GPU has done all the work of the context (the HLK test waits on its drain event)
      Microsoft::WRL::ComPtr<ID3D11Query> drainQuery;
      D3D11_QUERY_DESC queryDesc = { D3D11_QUERY_EVENT, 0u };
      CheckHr(d3d->CreateQuery(&queryDesc, &drainQuery), "CreateQuery (event, Lower Commit model)");

      auto drain = [&] {
        if (!drainQuery)
          return;

        ctx->End(drainQuery.Get());
        BOOL done = FALSE;

        while (ctx->GetData(drainQuery.Get(), &done, sizeof(done), 0u) == S_FALSE)
          Sleep(0u);
      };

      D3D11_TEXTURE2D_DESC texDesc = { Side, Side, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, { 1u, 0u },
        D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE };
      D3D11_TEXTURE2D_DESC stagingDesc = { Side, Side, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, { 1u, 0u },
        D3D11_USAGE_STAGING, 0u, D3D11_CPU_ACCESS_WRITE };

      UINT passed = 0u;
      bool allOffered = true;

      for (UINT t = 0u; t < Tries; t++) {
        struct Pair {
          Microsoft::WRL::ComPtr<ID3D11Texture2D> texture, staging;
          Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        };

        std::vector<Pair> pairs(Pairs);
        bool created = true;

        for (UINT i = 0u; i < Pairs && created; i++) {
          created = SUCCEEDED(d3d->CreateTexture2D(&texDesc, nullptr, &pairs[i].texture))
                 && SUCCEEDED(d3d->CreateShaderResourceView(pairs[i].texture.Get(), nullptr, &pairs[i].srv))
                 && SUCCEEDED(d3d->CreateTexture2D(&stagingDesc, nullptr, &pairs[i].staging));

          D3D11_MAPPED_SUBRESOURCE mapped = { };

          if (created && SUCCEEDED(ctx->Map(pairs[i].staging.Get(), 0u, D3D11_MAP_WRITE, 0u, &mapped))) {
            for (UINT y = 0u; y < Side; y++)
              std::memset(static_cast<uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch, int(0x40u + i), Side * 4u);

            ctx->Unmap(pairs[i].staging.Get(), 0u);
            ctx->CopyResource(pairs[i].texture.Get(), pairs[i].staging.Get());
          }
        }

        if (!created) {
          Check(false, "Lower Commit model: 60 pairs of 4 MiB textures created");
          break;
        }

        ctx->Flush();
        drain();
        HeapUsage snapshot = usage();

        VkDeviceSize offered = 0u;
        UINT offeredCount = 0u;
        double tOffers = nowMs();

        for (const auto& pair : pairs) {
          for (ID3D11Resource* resource : { static_cast<ID3D11Resource*>(pair.texture.Get()),
                                            static_cast<ID3D11Resource*>(pair.staging.Get()) }) {
            BC250_DXVK_OFFER_MEMORY memory[4] = { };
            UINT count = 0u;

            if (engine5->PrepareOffer(resource, 4u, memory, &count) == S_OK) {
              offeredCount += 1u;

              for (UINT m = 0u; m < count; m++)
                offered += memory[m].Size;
            }
          }
        }

        double offersMs = nowMs() - tOffers;
        drain();
        HeapUsage atDrain = usage();

        // Read at once after the drain, with no settle time: nothing else calls the driver in the test either
        long long growth = (long long)(atDrain.total / MiB) - (long long)(snapshot.total / MiB);
        bool pass = offeredCount == 2u * Pairs && atDrain.total <= snapshot.total + Margin;
        allOffered &= offeredCount == 2u * Pairs;
        passed += pass ? 1u : 0u;

        std::printf("      try %u: %u of %u offered in %.1f ms, %llu MiB reported; heap usage MiB: snapshot %llu (%s), "
                    "after the drain %llu (%s); growth %lld MiB (limit 32): %s\n",
          t + 1u, offeredCount, 2u * Pairs, offersMs, (unsigned long long)(offered / MiB),
          (unsigned long long)(snapshot.total / MiB), heaps(snapshot).c_str(), (unsigned long long)(atDrain.total / MiB),
          heaps(atDrain).c_str(), growth, pass ? "pass" : "FAIL");

        for (const auto& pair : pairs) {
          engine5->EndOffer(pair.texture.Get(), 0u);
          engine5->EndOffer(pair.staging.Get(), 0u);
        }

        pairs.clear();
        ctx->Flush();
        drain();
      }

      Check(allOffered, "Lower Commit model: PrepareOffer is S_OK for every texture and staging texture");
      char what[128];
      std::snprintf(what, sizeof(what), "Lower Commit model: %u of %u tries keep the memory after the offers within "
        "32 MiB of the snapshot", passed, Tries);
      Check(passed == Tries, what);
      Check(d3d->GetDeviceRemovedReason() == S_OK, "after the Lower Commit model: device not removed");
    }
  }

  // ---- ABI 1.8: allocation events of engine resources (BD-373) ----
  {
    Microsoft::WRL::ComPtr<IBc250DxvkDevice6> engine6;

    if (CheckHr(engine->QueryInterface(IID_PPV_ARGS(&engine6)), "QueryInterface IBc250DxvkDevice6")) {
      using Event = BC250_DXVK_MEMORY_EVENT;

      // The trace as a consumer reads it: the live mappings of each cookie. A MAP or RUNDOWN adds one, an UNMAP
      // must name a live one with the values of its map. Returns false at the first event that breaks this.
      std::map<UINT64, std::vector<Event>> live;
      auto same = [] (const Event& a, const Event& b) {
        return a.Allocation == b.Allocation && a.Offset == b.Offset && a.Size == b.Size;
      };
      auto apply = [&] (const std::vector<Event>& events) {
        for (const Event& e : events) {
          auto& list = live[e.Resource];

          if (e.Kind == BC250_DXVK_MEMORY_EVENT_UNMAP) {
            auto at = std::find_if(list.begin(), list.end(), [&] (const Event& m) { return same(m, e); });

            if (at == list.end())
              return false;

            list.erase(at);
          } else if (e.Kind == BC250_DXVK_MEMORY_EVENT_MAP || e.Kind == BC250_DXVK_MEMORY_EVENT_RUNDOWN) {
            if (!e.Allocation || !e.Size || e.AllocationSize != (UINT64(1u) << 30))
              return false;

            list.push_back(e);
          } else {
            return false;
          }
        }

        return true;
      };
      auto only = [] (const std::vector<Event>& events, UINT64 cookie) {
        return std::all_of(events.begin(), events.end(), [&] (const Event& e) { return e.Resource == cookie; });
      };
      auto discard = [&] (ID3D11Resource* resource, UINT count) {
        for (UINT i = 0u; i < count; i++) {
          D3D11_MAPPED_SUBRESOURCE m = { };

          if (SUCCEEDED(ctx->Map(resource, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &m))) {
            static_cast<uint8_t*>(m.pData)[0] = uint8_t(i);
            ctx->Unmap(resource, 0u);
          }
        }

        ctx->Flush();
      };

      constexpr UINT64 BufferCookie = 0x10010u, TextureCookie = 0x10020u, PackedCookie = 0x10030u, OwnCookie = 0x10040u,
                       OwnBufferCookie = 0x10050u;

      D3D11_BUFFER_DESC dynDesc = { };
      dynDesc.ByteWidth      = 64u << 10;
      dynDesc.Usage          = D3D11_USAGE_DYNAMIC;
      dynDesc.BindFlags      = D3D11_BIND_VERTEX_BUFFER;
      dynDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

      D3D11_TEXTURE2D_DESC dynTexDesc = { };
      dynTexDesc.Width = dynTexDesc.Height = 256u;
      dynTexDesc.MipLevels = dynTexDesc.ArraySize = 1u;
      dynTexDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      dynTexDesc.SampleDesc.Count = 1u;
      dynTexDesc.Usage          = D3D11_USAGE_DYNAMIC;
      dynTexDesc.BindFlags      = D3D11_BIND_SHADER_RESOURCE;
      dynTexDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

      // A 256 KiB default texture is below the default d3d11.offerDedicatedSize (1 MiB): suballocated (packed), it
      // is not offerable. A default texture and a default buffer of exactly 1 MiB have memory of their own from
      // their creation (BD-373) and are offered with it.
      D3D11_TEXTURE2D_DESC packedDesc = dynTexDesc;
      packedDesc.Usage          = D3D11_USAGE_DEFAULT;
      packedDesc.CPUAccessFlags = 0u;

      D3D11_TEXTURE2D_DESC ownDesc = packedDesc;
      ownDesc.Width = ownDesc.Height = 512u;

      D3D11_BUFFER_DESC ownBufDesc = { };
      ownBufDesc.ByteWidth = 1u << 20;
      ownBufDesc.Usage     = D3D11_USAGE_DEFAULT;
      ownBufDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;

      Microsoft::WRL::ComPtr<ID3D11Buffer> dyn, plain, ownBuf;
      Microsoft::WRL::ComPtr<ID3D11Texture2D> dynTex, packed, own;
      bool made = CheckHr(d3d->CreateBuffer(&dynDesc, nullptr, &dyn), "1.8: dynamic buffer")
               && CheckHr(d3d->CreateBuffer(&dynDesc, nullptr, &plain), "1.8: untracked dynamic buffer")
               && CheckHr(d3d->CreateTexture2D(&dynTexDesc, nullptr, &dynTex), "1.8: dynamic texture")
               && CheckHr(d3d->CreateTexture2D(&packedDesc, nullptr, &packed), "1.8: 256 KiB default texture")
               && CheckHr(d3d->CreateTexture2D(&ownDesc, nullptr, &own), "1.8: 1 MiB default texture")
               && CheckHr(d3d->CreateBuffer(&ownBufDesc, nullptr, &ownBuf), "1.8: 1 MiB default buffer");

      if (made) {
        shell.TakeMemoryEvents();
        Check(engine6->TrackResourceMemory(nullptr, BufferCookie) == E_INVALIDARG, "TrackResourceMemory(NULL) is E_INVALIDARG");
        Check(engine6->TrackResourceMemory(dyn.Get(), BufferCookie) == S_OK, "TrackResourceMemory: a dynamic buffer");
        Check(engine6->TrackResourceMemory(dyn.Get(), BufferCookie) == S_FALSE, "a second TrackResourceMemory of it is S_FALSE");
        Check(engine6->TrackResourceMemory(dynTex.Get(), TextureCookie) == S_OK, "TrackResourceMemory: a dynamic texture");
        Check(engine6->TrackResourceMemory(packed.Get(), PackedCookie) == S_OK, "TrackResourceMemory: a default texture");
        Check(engine6->TrackResourceMemory(own.Get(), OwnCookie) == S_OK, "TrackResourceMemory: a 1 MiB default texture");
        Check(engine6->TrackResourceMemory(ownBuf.Get(), OwnBufferCookie) == S_OK, "TrackResourceMemory: a 1 MiB default buffer");
        Check(engine6->TrackResourceMemory(plain.Get(), 0u) == S_FALSE, "TrackResourceMemory(0) of an untracked resource is S_FALSE");

        uint32_t resolves = shell.resolveCalls.load();
        discard(dyn.Get(), 64u);
        discard(dynTex.Get(), 4u);
        Check(shell.TakeMemoryEvents().empty(), "reporting off: no event at track, nor for Map DISCARD of tracked resources");
        std::printf("      reporting off: %u ResolveMemory calls for 68 renames\n", shell.resolveCalls.load() - resolves);

        // The ETW callback thread: enable, then a capture-state rundown
        std::thread([&] { engine6->SetMemoryReporting(TRUE); engine6->ReportMemory(); }).join();
        std::vector<Event> rundown = shell.TakeMemoryEvents();
        bool rundownKinds = std::all_of(rundown.begin(), rundown.end(),
          [] (const Event& e) { return e.Kind == BC250_DXVK_MEMORY_EVENT_RUNDOWN; });
        Check(rundownKinds && apply(rundown) && live[BufferCookie].size() == 1u && live[PackedCookie].size() == 1u
           && live[OwnCookie].size() == 1u && live[OwnBufferCookie].size() == 1u
           && live[BufferCookie][0].Size >= dynDesc.ByteWidth,
          "ReportMemory on another thread: RUNDOWN of the buffer and of the default textures, with their cookies");

        Event before = live[BufferCookie].empty() ? Event() : live[BufferCookie][0];
        discard(dyn.Get(), 1u);
        std::vector<Event> rename = shell.TakeMemoryEvents();
        Check(rename.size() == 2u && rename[0].Kind == BC250_DXVK_MEMORY_EVENT_MAP
           && (rename[0].Flags & BC250_DXVK_MEMORY_RENAMED) && rename[1].Kind == BC250_DXVK_MEMORY_EVENT_UNMAP
           && same(rename[1], before) && (rename[1].Flags & BC250_DXVK_MEMORY_RENAMED)
           && only(rename, BufferCookie) && apply(rename),
          "Map DISCARD of a 64 KiB dynamic buffer while on: MAP of the new range, then UNMAP of the old one, both RENAMED");

        // BD-379: the HLK UMDLoggingRenamedSurface model. A DYNAMIC buffer of at least d3d11.renameDedicatedSize
        // (512 KiB by default) has memory of its own for each storage: each renamed instance is one allocation, at
        // offset 0, and gets MAP with RENAMED while the previous instance stays mapped. The buffer keeps these
        // storages and uses a free one again, so a discard after the GPU is idle makes no allocation and no event.
        // When DXVK_CONFIG sets d3d11.renameDedicatedSize to 0 or above 512 KiB, the buffer is suballocated like the
        // 64 KiB one.
        {
          constexpr UINT64 RenameCookie = 0x10070u;
          constexpr size_t MaxKept = 8u;
          bool ruleOff = false;
          char config[1024] = { };

          if (GetEnvironmentVariableA("DXVK_CONFIG", config, sizeof(config))) {
            std::string text = config;
            text.erase(std::remove(text.begin(), text.end(), ' '), text.end());
            std::transform(text.begin(), text.end(), text.begin(), [] (char c) { return char(std::tolower(c)); });

            const std::string key = "d3d11.renamededicatedsize=";
            size_t at = text.find(key);

            if (at != std::string::npos) {
              long long threshold = std::atoll(text.c_str() + at + key.size());
              ruleOff = threshold <= 0 || threshold > (512 << 10);
            }
          }

          D3D11_BUFFER_DESC bigDesc = dynDesc;
          bigDesc.ByteWidth = 512u << 10;

          D3D11_QUERY_DESC idleDesc = { D3D11_QUERY_EVENT, 0u };
          Microsoft::WRL::ComPtr<ID3D11Buffer> big;
          Microsoft::WRL::ComPtr<ID3D11Query> idle;

          // Submits, waits for the GPU, then gives the queue thread time to release what the command lists held
          auto waitIdle = [&] {
            ctx->End(idle.Get());
            ctx->Flush();

            ULONGLONG deadline = GetTickCount64() + 2000u;
            BOOL done = FALSE;

            while (ctx->GetData(idle.Get(), &done, sizeof(done), 0u) == S_FALSE && GetTickCount64() < deadline)
              Sleep(1u);

            Sleep(5u);
          };

          auto allocations = [&] (UINT64 cookie) {
            std::vector<UINT64> result;

            for (const Event& e : live[cookie])
              result.push_back(e.Allocation);

            std::sort(result.begin(), result.end());
            result.erase(std::unique(result.begin(), result.end()), result.end());
            return result.size();
          };

          if (CheckHr(d3d->CreateBuffer(&bigDesc, nullptr, &big), "1.8: 512 KiB dynamic buffer")
           && CheckHr(d3d->CreateQuery(&idleDesc, &idle), "1.8: CreateQuery (event)")) {
            Check(engine6->TrackResourceMemory(big.Get(), RenameCookie) == S_OK, "TrackResourceMemory: a 512 KiB dynamic buffer");
            std::vector<Event> first = shell.TakeMemoryEvents();
            Check(first.size() == 1u && first[0].Kind == BC250_DXVK_MEMORY_EVENT_MAP
               && (first[0].Flags & BC250_DXVK_MEMORY_RENAMED) && first[0].Size >= bigDesc.ByteWidth
               && only(first, RenameCookie) && apply(first),
              "track of a 512 KiB dynamic buffer while on: MAP with RENAMED (each storage of a dynamic resource)");

            // Four discards in one submission, as the HLK test does for one resource
            discard(big.Get(), 4u);
            std::vector<Event> renames = shell.TakeMemoryEvents();
            bool renamesApply = apply(renames);
            size_t maps = std::count_if(renames.begin(), renames.end(),
              [] (const Event& e) { return e.Kind == BC250_DXVK_MEMORY_EVENT_MAP; });
            bool allRenamed = std::all_of(renames.begin(), renames.end(),
              [] (const Event& e) { return (e.Flags & BC250_DXVK_MEMORY_RENAMED) != 0u; });
            bool ownMemory = std::all_of(live[RenameCookie].begin(), live[RenameCookie].end(),
              [] (const Event& e) { return e.Offset == 0u; });

            if (!ruleOff) {
              Check(renamesApply && allRenamed && only(renames, RenameCookie) && maps == 4u && renames.size() == 4u
                 && live[RenameCookie].size() == 5u && allocations(RenameCookie) == 5u && ownMemory,
                "4 discards of the 512 KiB dynamic buffer: 4 MAP with RENAMED and no UNMAP; 5 mapped instances, each "
                "an allocation of its own at offset 0");
            } else {
              Check(renamesApply && allRenamed && only(renames, RenameCookie) && maps == 4u && renames.size() == 8u
                 && live[RenameCookie].size() == 1u,
                "d3d11.renameDedicatedSize 0 or above 512 KiB: 4 discards of the 512 KiB dynamic buffer give MAP and "
                "UNMAP each");
            }

            // Rundown: each mapped instance
            engine6->ReportMemory();
            std::vector<Event> instances = shell.TakeMemoryEvents();
            size_t rundowns = std::count_if(instances.begin(), instances.end(), [&] (const Event& e) {
              return e.Resource == RenameCookie && e.Kind == BC250_DXVK_MEMORY_EVENT_RUNDOWN
                  && std::any_of(live[RenameCookie].begin(), live[RenameCookie].end(),
                       [&] (const Event& m) { return same(m, e); });
            });
            Check(rundowns == live[RenameCookie].size(), "ReportMemory: a RUNDOWN of each mapped instance of the 512 KiB buffer");

            // A buffer with kept storages is not offered: its kept storages stay mapped
            Microsoft::WRL::ComPtr<IBc250DxvkDevice5> offerer;

            if (SUCCEEDED(engine->QueryInterface(IID_PPV_ARGS(&offerer)))) {
              BC250_DXVK_OFFER_MEMORY none[4] = { };
              UINT noneCount = 7u;
              HRESULT hr = offerer->PrepareOffer(big.Get(), 4u, none, &noneCount);
              Check(hr == S_FALSE && noneCount == 0u && shell.TakeMemoryEvents().empty(),
                "PrepareOffer of the 512 KiB dynamic buffer: S_FALSE, no event");
              Check(offerer->EndOffer(big.Get(), 0u) == S_OK, "1.8: EndOffer of the 512 KiB dynamic buffer");
            }

            // Steady state: one discard per idle GPU, 32 times
            uint32_t resolves = shell.resolveCalls.load();
            size_t steadyMaps = 0u, steadyUnmaps = 0u;
            bool steadyApply = true;

            for (UINT round = 0u; round < 32u; round++) {
              waitIdle();
              discard(big.Get(), 1u);

              std::vector<Event> step = shell.TakeMemoryEvents();
              steadyApply = steadyApply && apply(step);

              for (const Event& e : step) {
                steadyMaps   += e.Kind == BC250_DXVK_MEMORY_EVENT_MAP ? 1u : 0u;
                steadyUnmaps += e.Kind == BC250_DXVK_MEMORY_EVENT_UNMAP ? 1u : 0u;
              }
            }

            std::printf("      512 KiB dynamic buffer, 32 discards on an idle GPU: %zu MAP, %zu UNMAP, %u ResolveMemory "
              "calls, %zu mapped instances\n", steadyMaps, steadyUnmaps, shell.resolveCalls.load() - resolves,
              live[RenameCookie].size());

            if (!ruleOff) {
              Check(steadyApply && steadyUnmaps == 0u && live[RenameCookie].size() <= MaxKept,
                "steady state: a discard on an idle GPU uses a kept storage again (no UNMAP, at most 8 instances)");
            }

            Check(engine6->TrackResourceMemory(big.Get(), 0u) == S_OK, "TrackResourceMemory(0) of the 512 KiB buffer");
            std::vector<Event> end = shell.TakeMemoryEvents();
            size_t unmaps = end.size();
            size_t mapped = live[RenameCookie].size();
            Check(apply(end) && live[RenameCookie].empty() && unmaps == mapped,
              "end of tracking of the 512 KiB buffer: an UNMAP of each mapped instance");
          }
        }

        discard(dynTex.Get(), 2u);
        std::vector<Event> texEvents = shell.TakeMemoryEvents();
        Check(!texEvents.empty() && only(texEvents, TextureCookie) && apply(texEvents),
          "Map DISCARD of a dynamic texture while on: its events pair up");
        std::printf("      dynamic texture: %zu events for 2 Map/Unmap\n", texEvents.size());

        Microsoft::WRL::ComPtr<IBc250DxvkDevice5> engine5;
        BC250_DXVK_OFFER_MEMORY offer[4] = { };
        UINT offerCount = 0u;

        // BD-373: suballocated (packed) storage is not offered and does not move: S_FALSE, no event, and the
        // logging keeps the range of the RUNDOWN
        Check(SUCCEEDED(engine->QueryInterface(IID_PPV_ARGS(&engine5))), "1.8: QueryInterface IBc250DxvkDevice5");

        if (engine5) {
          Event packedBefore = live[PackedCookie].empty() ? Event() : live[PackedCookie][0];
          offerCount = 7u;
          HRESULT hr = engine5->PrepareOffer(packed.Get(), 4u, offer, &offerCount);
          std::vector<Event> stay = shell.TakeMemoryEvents();
          Check(hr == S_FALSE && offerCount == 0u && stay.empty() && live[PackedCookie].size() == 1u
             && same(live[PackedCookie][0], packedBefore),
            "PrepareOffer of the 256 KiB default texture: S_FALSE, no move, no event, the packed range stays");
          Check(engine5->EndOffer(packed.Get(), 0u) == S_OK, "1.8: EndOffer without an offer");
        }

        // BD-373: the HLK OfferReclaimPending test maps the D3D resource to the allocation that the logging names
        // at its creation and counts the offer events of that allocation. A resource at the threshold does not
        // move: the offer names the memory of its RUNDOWN, and no event changes it.
        auto offerInPlace = [&] (ID3D11Resource* resource, UINT64 cookie, const std::string& what) {
          Event ownBefore = live[cookie].empty() ? Event() : live[cookie][0];
          offerCount = 0u;

          if (engine5 && engine5->PrepareOffer(resource, 4u, offer, &offerCount) == S_OK) {
            std::vector<Event> stay = shell.TakeMemoryEvents();
            Check(stay.empty() && offerCount == 1u && ownBefore.Offset == 0u
               && (VkDeviceMemory)(ownBefore.Allocation) == offer[0].Memory,
              ("PrepareOffer of the " + what + ": memory of its own since its creation, no move, no event").c_str());
            Check(engine5->EndOffer(resource, 0u) == S_OK, ("1.8: EndOffer (" + what + ")").c_str());
          } else {
            Check(false, ("PrepareOffer of the " + what + " is S_OK").c_str());
          }
        };

        offerInPlace(own.Get(), OwnCookie, "1 MiB default texture");
        offerInPlace(ownBuf.Get(), OwnBufferCookie, "1 MiB default buffer");

        // BD-373: the HLK OfferReclaimCreateDestroy fill of a default buffer: CopyResource of the full buffer from a
        // staging buffer with initial data, right after the creation. DXVK discards a full write of a buffer in use
        // (an SDMA upload has no size limit). With reporting on, a default buffer keeps its storage: a new one gave
        // UNMAP and MAP without RENAMED, and the test lost its key for the D3D resource ("Can't find allocation").
        {
          constexpr UINT64 FillCookie = 0x10060u;
          const UINT sizes[] = { 16u, 70000u, 1234567u };
          bool kept = true;

          for (UINT n = 0u; n < 3u; n++) {
            std::vector<uint8_t> data(sizes[n], uint8_t(0x5au + n));
            D3D11_SUBRESOURCE_DATA init = { data.data(), sizes[n], sizes[n] };

            D3D11_BUFFER_DESC fillDesc = { };
            fillDesc.ByteWidth = sizes[n];
            fillDesc.Usage     = D3D11_USAGE_DEFAULT;
            fillDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;

            D3D11_BUFFER_DESC stageDesc = fillDesc;
            stageDesc.Usage          = D3D11_USAGE_STAGING;
            stageDesc.BindFlags      = 0u;
            stageDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;

            Microsoft::WRL::ComPtr<ID3D11Buffer> target, stage;

            if (!CheckHr(d3d->CreateBuffer(&fillDesc, nullptr, &target), "1.8: default buffer to fill")
             || !CheckHr(d3d->CreateBuffer(&stageDesc, &init, &stage), "1.8: staging buffer with initial data")) {
              kept = false;
              continue;
            }

            UINT64 cookie = FillCookie + n;
            Check(engine6->TrackResourceMemory(target.Get(), cookie) == S_OK, "TrackResourceMemory: a default buffer to fill");
            std::vector<Event> map = shell.TakeMemoryEvents();
            bool mapped = map.size() == 1u && map[0].Kind == BC250_DXVK_MEMORY_EVENT_MAP && only(map, cookie) && apply(map);

            // Two fills in one submission: the second one writes a buffer that the first one uses
            ctx->CopyResource(target.Get(), stage.Get());
            ctx->CopyResource(target.Get(), stage.Get());
            ctx->Flush();
            std::vector<Event> fill = shell.TakeMemoryEvents();

            char what[128];
            std::snprintf(what, sizeof(what), "fill of a %u-byte default buffer while on: no new storage, no event "
              "(%zu events)", sizes[n], fill.size());
            Check(mapped && fill.empty(), what);
            kept = kept && mapped && fill.empty();

            Check(engine6->TrackResourceMemory(target.Get(), 0u) == S_OK, "TrackResourceMemory(0) of the filled buffer");
            std::vector<Event> end = shell.TakeMemoryEvents();
            Check(apply(end) && live[cookie].empty(), "end of tracking of the filled buffer: UNMAP of its range");
          }

          std::printf("      CreateDestroy fill model: %s\n", kept ? "storage kept" : "FAIL");
        }

        // Off again: nothing more, and the next rundown still knows the current ranges
        engine6->SetMemoryReporting(FALSE);
        discard(dyn.Get(), 8u);
        Check(shell.TakeMemoryEvents().empty(), "reporting off again: no event");

        // The UNMAP of the next rename names the range that the changes while off left; a rundown then has the new one
        engine6->SetMemoryReporting(TRUE);
        discard(dyn.Get(), 1u);
        std::vector<Event> next = shell.TakeMemoryEvents();
        live.clear();
        engine6->ReportMemory();
        std::vector<Event> again = shell.TakeMemoryEvents();
        Check(next.size() == 2u && next[0].Kind == BC250_DXVK_MEMORY_EVENT_MAP && apply(again)
           && live[BufferCookie].size() == 1u && same(live[BufferCookie][0], next[0]),
          "after changes made while off: a rename and a rundown name the current range");

        Check(engine6->TrackResourceMemory(dyn.Get(), 0u) == S_OK
           && engine6->TrackResourceMemory(dynTex.Get(), 0u) == S_OK
           && engine6->TrackResourceMemory(packed.Get(), 0u) == S_OK
           && engine6->TrackResourceMemory(own.Get(), 0u) == S_OK
           && engine6->TrackResourceMemory(ownBuf.Get(), 0u) == S_OK, "TrackResourceMemory(0) ends tracking");
        std::vector<Event> ends = shell.TakeMemoryEvents();
        Check(apply(ends) && live[BufferCookie].empty() && live[TextureCookie].empty() && live[PackedCookie].empty()
           && live[OwnCookie].empty() && live[OwnBufferCookie].empty(),
          "end of tracking while on: an UNMAP of each live range");

        engine6->ReportMemory();
        Check(shell.TakeMemoryEvents().empty(), "no RUNDOWN after the end of tracking");
        engine6->SetMemoryReporting(FALSE);

        Check(shell.resolveForeign.load() == 0u, "ResolveMemory only on the thread inside the engine call (E2)");

        // Off-cost: Map DISCARD of the same buffer, tracked and untracked in turn, with reporting off; best of
        // ten rounds of each
        constexpr UINT Maps = 20000u;
        double best[2] = { 1e30, 1e30 };
        bool toggled = true;

        for (UINT round = 0u; round < 10u; round++) {
          for (UINT which = 0u; which < 2u; which++) {
            ID3D11Buffer* b = dyn.Get();
            toggled = toggled && engine6->TrackResourceMemory(b, which ? 0u : BufferCookie) == S_OK;
            double t0 = nowMs();

            for (UINT i = 0u; i < Maps; i++) {
              D3D11_MAPPED_SUBRESOURCE m = { };

              if (SUCCEEDED(ctx->Map(b, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &m)))
                ctx->Unmap(b, 0u);

              if ((i & 255u) == 255u)
                ctx->Flush();
            }

            ctx->Flush();
            best[which] = std::min(best[which], (nowMs() - t0) * 1e6 / Maps);
          }
        }

        std::printf("      Map DISCARD + Unmap, reporting off: tracked %.1f ns, untracked %.1f ns per map\n",
          best[0], best[1]);
        Check(toggled && shell.TakeMemoryEvents().empty(), "1.8: tracking on and off in the timing rounds, no event");
      }

      Check(d3d->GetDeviceRemovedReason() == S_OK, "after the 1.8 cases: device not removed");
    }
  }

  // ---- shaders in DDI form ----
  DdiShader vsDdi, psDdi;
  Check(CompileDdi(g_hlsl, "vs", "vs_5_0", &vsDdi), "compile VS, strip to tokens and register signatures");
  Check(CompileDdi(g_hlsl, "ps", "ps_5_0", &psDdi), "compile PS, strip to tokens and register signatures");

  Microsoft::WRL::ComPtr<ID3D11VertexShader> vs;
  Microsoft::WRL::ComPtr<ID3D11PixelShader>  ps;
  BC250_DXVK_SHADER_DESC vsDesc = MakeDesc(vsDdi);
  BC250_DXVK_SHADER_DESC psDesc = MakeDesc(psDdi);
  CheckHr(engine->CreateShader(&vsDesc, IID_PPV_ARGS(&vs)), "CreateShader (VS, DDI form)");
  CheckHr(engine->CreateShader(&psDesc, IID_PPV_ARGS(&ps)), "CreateShader (PS, DDI form)");

  // ---- input layout in DDI form: registers, not names ----
  VkFormat posFormat = VK_FORMAT_UNDEFINED, colFormat = VK_FORMAT_UNDEFINED;
  UINT posSize = 0u, colSize = 0u;
  CheckHr(engine->GetVertexFormat(DXGI_FORMAT_R32G32_FLOAT, &posFormat, &posSize), "GetVertexFormat R32G32_FLOAT");
  CheckHr(engine->GetVertexFormat(DXGI_FORMAT_R32G32B32_FLOAT, &colFormat, &colSize), "GetVertexFormat R32G32B32_FLOAT");
  Check(posSize == 8u && colSize == 12u, "vertex element sizes 8 and 12");

  VkFormat notVertex = VK_FORMAT_UNDEFINED;
  UINT notVertexSize = 0u;
  Check(engine->GetVertexFormat(DXGI_FORMAT_BC1_UNORM, &notVertex, &notVertexSize) == E_INVALIDARG
     && engine->GetVertexFormat(DXGI_FORMAT_D32_FLOAT, &notVertex, &notVertexSize) == E_INVALIDARG,
    "GetVertexFormat rejects formats that are not vertex formats (BC1, D32)");

  BC250_DXVK_VERTEX_ATTRIBUTE attrs[2] = {
    { vsDdi.input.at(0).Register, 0u, posFormat, 0u },
    { vsDdi.input.at(1).Register, 0u, colFormat, posSize },
  };
  BC250_DXVK_VERTEX_BINDING binding = { 0u, posSize + colSize, VK_VERTEX_INPUT_RATE_VERTEX, 0u };
  BC250_DXVK_INPUT_LAYOUT layoutDesc = { 2u, attrs, 1u, &binding };

  Microsoft::WRL::ComPtr<ID3D11InputLayout> layout;
  CheckHr(engine->CreateInputLayout(&layoutDesc, &layout), "CreateInputLayout (DDI form)");

  // ---- render target: shell-allocated VkImage (E5) ----
  constexpr UINT W = 64u, H = 64u;

  D3D11_TEXTURE2D_DESC1 rtDesc = { };
  rtDesc.Width          = W;
  rtDesc.Height         = H;
  rtDesc.MipLevels      = 1u;
  rtDesc.ArraySize      = 1u;
  // TYPELESS with a UNORM view: a mutable image, as a DXGI back buffer that is also viewed as sRGB would be
  rtDesc.Format         = DXGI_FORMAT_R8G8B8A8_TYPELESS;
  rtDesc.SampleDesc     = { 1u, 0u };
  rtDesc.Usage          = D3D11_USAGE_DEFAULT;
  rtDesc.BindFlags      = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

  VkImageCreateInfo imageInfo = { };
  CheckHr(engine->GetImageCreateInfo(&rtDesc, &imageInfo), "GetImageCreateInfo");

  auto formatList = static_cast<const VkImageFormatListCreateInfo*>(imageInfo.pNext);
  Check((imageInfo.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) && formatList
     && formatList->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO && formatList->viewFormatCount > 1u,
    "TYPELESS target: mutable image with the engine's view format list in pNext");

  if (formatList)
    std::printf("      view formats: %u, image format %d, usage 0x%x, tiling %d\n", formatList->viewFormatCount,
      imageInfo.format, imageInfo.usage, imageInfo.tiling);

  D3D11_TEXTURE2D_DESC1 stagingLike = rtDesc;
  stagingLike.Usage          = D3D11_USAGE_STAGING;
  stagingLike.BindFlags      = 0u;
  stagingLike.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  VkImageCreateInfo rejected = { };
  Check(engine->GetImageCreateInfo(&stagingLike, &rejected) == E_INVALIDARG,
    "GetImageCreateInfo rejects a STAGING CPU-accessible texture");

  // Shared DEFAULT + CPUAccessFlags (UNDEFINED and ROW_MAJOR) is importable via MAP_MODE_BUFFER;
  // IMMUTABLE + CPUAccessFlags and unknown CPUAccessFlags bits stay rejected.
  {
    D3D11_TEXTURE2D_DESC1 cpuDefault = rtDesc;
    cpuDefault.Format         = DXGI_FORMAT_R8G8B8A8_UNORM;
    cpuDefault.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
    cpuDefault.TextureLayout  = D3D11_TEXTURE_LAYOUT_ROW_MAJOR;
    VkImageCreateInfo cpuInfo = { };
    CheckHr(engine->GetImageCreateInfo(&cpuDefault, &cpuInfo),
      "GetImageCreateInfo admits DEFAULT + CPUAccessFlags + ROW_MAJOR");

    D3D11_TEXTURE2D_DESC1 badCpu = cpuDefault;
    badCpu.CPUAccessFlags |= 0x40000u;
    Check(engine->GetImageCreateInfo(&badCpu, &rejected) == E_INVALIDARG,
      "GetImageCreateInfo rejects unknown CPUAccessFlags bits");

    D3D11_TEXTURE2D_DESC1 immCpu = cpuDefault;
    immCpu.Usage          = D3D11_USAGE_IMMUTABLE;
    immCpu.TextureLayout  = D3D11_TEXTURE_LAYOUT_UNDEFINED;
    Check(engine->GetImageCreateInfo(&immCpu, &rejected) == E_INVALIDARG,
      "GetImageCreateInfo rejects IMMUTABLE + CPUAccessFlags");
  }

  // The public resource keeps its logical width. The shell must allocate the
  // same packed-pair image that the engine later wraps, not twice its bytes.
  D3D11_TEXTURE2D_DESC1 yuy2Desc = rtDesc;
  yuy2Desc.Format = DXGI_FORMAT_YUY2;
  VkImageCreateInfo yuy2Info = { };
  CheckHr(engine->GetImageCreateInfo(&yuy2Desc, &yuy2Info), "YUY2 image description");
  Check(yuy2Info.format == VK_FORMAT_R8G8B8A8_UNORM && yuy2Info.extent.width == W / 2
     && yuy2Info.extent.height == H && yuy2Desc.Width == W,
    "YUY2: physical pair width and unchanged logical descriptor");
  auto yuy2Views = static_cast<const VkImageFormatListCreateInfo*>(yuy2Info.pNext);
  Check(yuy2Views && yuy2Views->viewFormatCount == 3
     && (yuy2Info.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT),
    "YUY2: RGBA8 and R32 integer view family");
  yuy2Desc.Width++;
  Check(engine->GetImageCreateInfo(&yuy2Desc, &rejected) == E_INVALIDARG,
    "YUY2: odd logical width is refused before allocating");

  // YUY2 caps and views agree (Deep3 T003 F1): the caps are the YUY2 row of the D3D11.1 format table, and shader
  // access goes through the DXGI view formats of YUY2 (RGBA8 UNORM/UINT), never through a view of format YUY2.
  {
    UINT support = 0u;
    CheckHr(d3d->CheckFormatSupport(DXGI_FORMAT_YUY2, &support), "CheckFormatSupport YUY2");
    const UINT required = D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_SHADER_LOAD
      | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE | D3D11_FORMAT_SUPPORT_SHADER_GATHER | D3D11_FORMAT_SUPPORT_CPU_LOCKABLE
      | D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW | D3D11_FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT;
    const UINT disallowed = D3D11_FORMAT_SUPPORT_RENDER_TARGET | D3D11_FORMAT_SUPPORT_MIP | D3D11_FORMAT_SUPPORT_TEXTURECUBE
      | D3D11_FORMAT_SUPPORT_TEXTURE1D | D3D11_FORMAT_SUPPORT_TEXTURE3D | D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET;
    Check((support & required) == required && !(support & disallowed),
      "YUY2 caps: ld, sample, gather4, typed UAV, CPU lockable, video input; no render target, mips, cube, 1D/3D, MSAA");

    D3D11_FEATURE_DATA_FORMAT_SUPPORT2 support2 = { DXGI_FORMAT_YUY2, 0u };
    CheckHr(d3d->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &support2, sizeof(support2)), "CheckFeatureSupport FORMAT_SUPPORT2 YUY2");
    Check(!(support2.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD),
      "YUY2 caps: no UAV typed load (the R32_UINT UAV view reads and writes)");

    D3D11_TEXTURE2D_DESC texDesc = { };
    texDesc.Width = W; texDesc.Height = H; texDesc.MipLevels = 1u; texDesc.ArraySize = 1u;
    texDesc.Format = DXGI_FORMAT_YUY2; texDesc.SampleDesc = { 1u, 0u };
    texDesc.Usage = D3D11_USAGE_DEFAULT; texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> yuy2Tex;
    if (CheckHr(d3d->CreateTexture2D(&texDesc, nullptr, &yuy2Tex), "CreateTexture2D YUY2 shader resource")) {
      D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = { };
      srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
      srvDesc.Texture2D.MipLevels = 1u;
      Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> pairView, yuy2View;
      srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      CheckHr(d3d->CreateShaderResourceView(yuy2Tex.Get(), &srvDesc, &pairView), "YUY2: R8G8B8A8_UNORM pair SRV");
      srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UINT;
      pairView.Reset();
      CheckHr(d3d->CreateShaderResourceView(yuy2Tex.Get(), &srvDesc, &pairView), "YUY2: R8G8B8A8_UINT pair SRV");
      srvDesc.Format = DXGI_FORMAT_YUY2;
      Check(d3d->CreateShaderResourceView(yuy2Tex.Get(), &srvDesc, &yuy2View) == E_INVALIDARG && !yuy2View,
        "YUY2: an SRV of format YUY2 is not a DXGI view format of YUY2 (E_INVALIDARG)");
    }
  }

  VkImage image = VK_NULL_HANDLE;
  vr = vk.createImage(device, &imageInfo, nullptr, &image);
  Check(vr == VK_SUCCESS, "shell vkCreateImage from GetImageCreateInfo");

  VkMemoryRequirements memReq = { };
  vk.getImageMemoryRequirements(device, image, &memReq);

  VkPhysicalDeviceMemoryProperties memProps = { };
  vk.getPhysicalDeviceMemoryProperties(physDev, &memProps);

  uint32_t memType = ~0u;

  for (uint32_t i = 0u; i < memProps.memoryTypeCount && memType == ~0u; i++) {
    if ((memReq.memoryTypeBits & (1u << i))
     && (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
      memType = i;
  }

  VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
  mai.allocationSize  = memReq.size;
  mai.memoryTypeIndex = memType;

  VkDeviceMemory memory = VK_NULL_HANDLE;
  vr = vk.allocateMemory(device, &mai, nullptr, &memory);
  Check(vr == VK_SUCCESS && vk.bindImageMemory(device, image, memory, 0u) == VK_SUCCESS,
    "shell allocates and binds device-local memory");

  Microsoft::WRL::ComPtr<ID3D11Texture2D> rt;
  CheckHr(engine->CreateTexture2DFromImage(&rtDesc, image, &rt), "CreateTexture2DFromImage");

  Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
  D3D11_RENDER_TARGET_VIEW_DESC rtvDesc = { };
  rtvDesc.Format        = DXGI_FORMAT_R8G8B8A8_UNORM;
  rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
  CheckHr(d3d->CreateRenderTargetView(rt.Get(), &rtvDesc, &rtv), "CreateRenderTargetView (UNORM view)");

  // ---- vertex buffer ----
  // Upper-left half of the target in pixel space, one colour per corner.
  const float vertices[] = {
    -1.0f,  1.0f,   1.0f, 0.0f, 0.0f,   // top left: red
     1.0f,  1.0f,   0.0f, 1.0f, 0.0f,   // top right: green
    -1.0f, -1.0f,   0.0f, 0.0f, 1.0f,   // bottom left: blue
  };

  D3D11_BUFFER_DESC vbDesc = { sizeof(vertices), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER };
  D3D11_SUBRESOURCE_DATA vbData = { vertices };
  Microsoft::WRL::ComPtr<ID3D11Buffer> vb;
  CheckHr(d3d->CreateBuffer(&vbDesc, &vbData, &vb), "CreateBuffer (vertices)");

  // ---- staging copy for readback ----
  D3D11_TEXTURE2D_DESC stDesc = { };
  stDesc.Width          = W;
  stDesc.Height         = H;
  stDesc.MipLevels      = 1u;
  stDesc.ArraySize      = 1u;
  stDesc.Format         = DXGI_FORMAT_R8G8B8A8_UNORM;
  stDesc.SampleDesc     = { 1u, 0u };
  stDesc.Usage          = D3D11_USAGE_STAGING;
  stDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

  Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
  CheckHr(d3d->CreateTexture2D(&stDesc, nullptr, &staging), "CreateTexture2D (staging)");

  if (g_failures)
    return 1;

  // ---- draw ----
  const float clear[4] = { 0.2f, 0.4f, 0.6f, 1.0f };
  ctx->ClearRenderTargetView(rtv.Get(), clear);

  UINT stride = posSize + colSize, offset = 0u;
  ID3D11Buffer* vbs[] = { vb.Get() };
  ID3D11RenderTargetView* rtvs[] = { rtv.Get() };
  D3D11_VIEWPORT viewport = { 0.0f, 0.0f, float(W), float(H), 0.0f, 1.0f };

  ctx->IASetInputLayout(layout.Get());
  ctx->IASetVertexBuffers(0u, 1u, vbs, &stride, &offset);
  ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ctx->VSSetShader(vs.Get(), nullptr, 0u);
  ctx->PSSetShader(ps.Get(), nullptr, 0u);
  ctx->RSSetViewports(1u, &viewport);
  ctx->OMSetRenderTargets(1u, rtvs, nullptr);

  // The first draw with this state. Executing it (Flush, E3) fast-links a base pipeline when the device has
  // pipeline libraries; in inline mode the optimized variant waits for SubmitForPresent, or with
  // dxvk.compilePipelinesOnWorkers a pipeline worker compiles it (BD-216).
  const PipelineKinds kindsBefore = g_pipelineKinds;
  const PipelineKinds workerBefore = WorkerKinds();
  ctx->Draw(3u, 0u);
  ctx->Flush();
  const PipelineKinds kindsDraw = g_pipelineKinds;

  // Present path: flush and submit (E3), then the idle queries the shell uses for its fences.
  CheckHr(engine->SubmitForPresent(rt.Get(), 0u), "SubmitForPresent");
  const PipelineKinds kindsPresent = g_pipelineKinds;

  const uint32_t drawLinks        = kindsDraw.fastLinks - kindsBefore.fastLinks;
  const uint32_t drawOptimized    = kindsDraw.optimized - kindsBefore.optimized;
  const uint32_t presentOptimized = kindsPresent.optimized - kindsDraw.optimized;
  std::printf("      first draw: %u fast-linked, %u optimized pipelines; SubmitForPresent: %u optimized\n",
    drawLinks, drawOptimized, presentOptimized);

  // A worker's compile runs alongside this thread: wait for it, up to 10 s
  auto waitForWorkers = [&workerBefore] (uint32_t optimized) {
    for (double start = QpcMs(); WorkerKinds().optimized - workerBefore.optimized < optimized
                              && QpcMs() - start < 10000.0; )
      Sleep(1);

    return WorkerKinds().optimized - workerBefore.optimized;
  };

  if (drawLinks) {
    Check(drawOptimized == 0u, "the draw fast-links and compiles no optimized pipeline (inline mode)");

    if (compileMode == CompileMode::Workers) {
      const uint32_t workerOptimized = waitForWorkers(1u);
      std::printf("      pipeline workers: %u optimized\n", workerOptimized);
      Check(presentOptimized == 0u && workerOptimized >= 1u && workerOptimized <= drawLinks,
        "a pipeline worker compiles the optimized pipeline, SubmitForPresent none (dxvk.compilePipelinesOnWorkers)");
    } else if (compileMode == CompileMode::RefusedWorkers) {
      // The worker's refusal and its requeue race with this present; the catch-up check below decides
      std::printf("      worker compiles refused: SubmitForPresent repeats them once a worker gave them back\n");
    } else {
      Check(presentOptimized >= 1u && presentOptimized <= drawLinks,
        "SubmitForPresent compiles the deferred optimized pipeline");
    }
  } else {
    std::printf("      no fast-linked pipeline on this device: deferred compiles not exercised\n");
  }

  HRESULT busy = engine->IsResourceBusy(rt.Get(), 0u);
  std::printf("      IsResourceBusy after submit: %s\n", busy == S_OK ? "idle" : busy == S_FALSE ? "busy" : "error");
  CheckHr(engine->WaitForResourceIdle(rt.Get()), "WaitForResourceIdle");
  Check(engine->IsResourceBusy(rt.Get(), 0u) == S_OK, "IsResourceBusy == idle after WaitForResourceIdle");

  ctx->CopyResource(staging.Get(), rt.Get());

  D3D11_MAPPED_SUBRESOURCE mapped = { };
  if (!CheckHr(ctx->Map(staging.Get(), 0u, D3D11_MAP_READ, 0u, &mapped), "Map staging (READ)"))
    return 1;

  auto pixel = [&] (UINT x, UINT y) {
    const uint8_t* p = static_cast<const uint8_t*>(mapped.pData) + y * mapped.RowPitch + x * 4u;
    return std::array<int, 4>{ p[0], p[1], p[2], p[3] };
  };

  auto similar = [] (std::array<int, 4> a, int r, int g, int b, int tol) {
    return std::abs(a[0] - r) <= tol && std::abs(a[1] - g) <= tol && std::abs(a[2] - b) <= tol && a[3] == 255;
  };

  const int cr = 51, cg = 102, cb = 153;   // clear colour in UNORM8

  uint32_t covered = 0u;
  for (UINT y = 0u; y < H; y++) {
    for (UINT x = 0u; x < W; x++) {
      if (!similar(pixel(x, y), cr, cg, cb, 1))
        covered++;
    }
  }

  auto tl = pixel(0u, 0u), tr = pixel(W - 3u, 0u), bl = pixel(0u, H - 3u), br = pixel(W - 1u, H - 1u);
  std::printf("      pixels: (0,0)=%d,%d,%d  (61,0)=%d,%d,%d  (0,61)=%d,%d,%d  (63,63)=%d,%d,%d  covered=%u\n",
    tl[0], tl[1], tl[2], tr[0], tr[1], tr[2], bl[0], bl[1], bl[2], br[0], br[1], br[2], covered);

  Check(similar(br, cr, cg, cb, 1), "clear colour outside the triangle");
  Check(tl[0] > 230 && tl[1] < 25 && tl[2] < 25, "red near the red vertex (VS input register 1 reaches PS)");
  Check(tr[1] > 200 && tr[0] < 25, "green near the green vertex");
  Check(bl[2] > 200 && bl[0] < 25, "blue near the blue vertex");
  // Pixel centres with x + y < 63 are inside; the 64 centres on the hypotenuse depend on the fill rule.
  Check(covered >= 2016u && covered <= 2080u, "covered pixel count matches the half-target triangle");

  ctx->Unmap(staging.Get(), 0u);

  // ---- sustained frames: inline retirement keeps up and memory stays bounded ----
  // Not a performance measurement: a 64x64 target on the development GPU says nothing about the BC-250.
  constexpr UINT FrameCount = 500u;

  PROCESS_MEMORY_COUNTERS_EX memBefore = { sizeof(memBefore) }, memAfter = { sizeof(memAfter) };
  GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memBefore), sizeof(memBefore));

  LARGE_INTEGER freq, t0, t1;
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&t0);

  HRESULT frameHr = S_OK;

  for (UINT i = 0u; i < FrameCount && SUCCEEDED(frameHr); i++) {
    ctx->ClearRenderTargetView(rtv.Get(), clear);
    ctx->Draw(3u, 0u);
    frameHr = engine->SubmitForPresent(rt.Get(), 0u);
  }

  CheckHr(frameHr, "500 x (clear, draw, SubmitForPresent)");
  CheckHr(engine->WaitForResourceIdle(rt.Get()), "WaitForResourceIdle after the frames");
  QueryPerformanceCounter(&t1);

  GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memAfter), sizeof(memAfter));

  double frameUs = 1e6 * double(t1.QuadPart - t0.QuadPart) / double(freq.QuadPart) / FrameCount;
  double growthMb = (double(memAfter.PrivateUsage) - double(memBefore.PrivateUsage)) / (1024.0 * 1024.0);
  std::printf("      %.1f us per frame (wall, submit-bound), private bytes %+.1f MB\n", frameUs, growthMb);
  Check(growthMb < 64.0, "private bytes grow by less than 64 MB over 500 frames");

  ctx->CopyResource(staging.Get(), rt.Get());

  if (CheckHr(ctx->Map(staging.Get(), 0u, D3D11_MAP_READ, 0u, &mapped), "Map staging after the frames")) {
    Check(similar(pixel(W - 1u, H - 1u), cr, cg, cb, 1) && pixel(0u, 0u)[0] > 230,
      "last frame has the same clear and triangle");
    ctx->Unmap(staging.Get(), 0u);
  }

  // The frames reuse the first draw's state, so by now every fast-linked pipeline has its optimized variant,
  // and the last frame above was drawn with it.
  // With compiles on workers, the optimized pipelines of both threads count.
  if (drawLinks) {
    const uint32_t links = g_pipelineKinds.fastLinks - kindsBefore.fastLinks;
    const uint32_t calling = g_pipelineKinds.optimized - kindsBefore.optimized;
    const uint32_t onWorkers = compileMode == CompileMode::Workers ? waitForWorkers(links - calling) : 0u;

    Check(calling + onWorkers == links, "the deferred compiles caught up: one optimized pipeline per fast-linked one");

    if (compileMode == CompileMode::RefusedWorkers) {
      Check(WorkerKinds().refused > workerBefore.refused && WorkerKinds().optimized == workerBefore.optimized,
        "refused worker compiles: the calling thread repeated every one (control: the test refused some)");
    }
  }

  // ---- BD-216: deferred optimized compiles keep to their share of the presenting thread ----
  // CS2 on the BC-250 presented every other frame 50-250 ms late while a backlog of optimized pipelines lasted:
  // each SubmitForPresent started a compile within the budget, and one compile takes far longer than the
  // budget. After a slice of optimized compiles that took T, the next slice must wait T * (100 - share) / share
  // (dxvk.inlineOptimizedShare, default 10). Distinct blend states give distinct pipelines with the same shaders.
  // With dxvk.compilePipelinesOnWorkers the pipeline workers compile them, and presents must compile none; the
  // spacing then holds for the compiles that workers give back, which ENGINE_TEST_REFUSE_WORKER_PIPELINES=1 forces.
  char shareConfig[1024] = { };
  GetEnvironmentVariableA("DXVK_CONFIG", shareConfig, sizeof(shareConfig));
  std::string shareText = shareConfig;
  std::transform(shareText.begin(), shareText.end(), shareText.begin(), [] (char c) { return char(std::tolower(c)); });

  if (!drawLinks) {
    std::printf("      no fast-linked pipeline on this device: compile spacing not exercised\n");
  } else if (shareText.find("inlineoptimizedshare") != std::string::npos
          || shareText.find("inlinepipelinebudget") != std::string::npos) {
    std::printf("      DXVK_CONFIG sets the compile budget or share: compile spacing not checked\n");
  } else {
    constexpr UINT StateCount = 32u;
    constexpr double Factor = 9.0;   // (100 - 10) / 10

    const D3D11_BLEND srcBlends[] = { D3D11_BLEND_ONE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_SRC_COLOR, D3D11_BLEND_INV_SRC_ALPHA };
    const D3D11_BLEND dstBlends[] = { D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_DEST_COLOR };
    const D3D11_BLEND_OP blendOps[] = { D3D11_BLEND_OP_ADD, D3D11_BLEND_OP_REV_SUBTRACT };

    std::vector<Microsoft::WRL::ComPtr<ID3D11BlendState>> blends(StateCount);
    bool blendsOk = true;

    for (UINT i = 0u; i < StateCount; i++) {
      D3D11_BLEND_DESC desc = { };
      desc.RenderTarget[0].BlendEnable           = TRUE;
      desc.RenderTarget[0].SrcBlend              = srcBlends[i % 4u];
      desc.RenderTarget[0].DestBlend             = dstBlends[(i / 4u) % 4u];
      desc.RenderTarget[0].BlendOp               = blendOps[(i / 16u) % 2u];
      desc.RenderTarget[0].SrcBlendAlpha         = D3D11_BLEND_ONE;
      desc.RenderTarget[0].DestBlendAlpha        = D3D11_BLEND_ZERO;
      desc.RenderTarget[0].BlendOpAlpha          = D3D11_BLEND_OP_ADD;
      desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
      blendsOk = blendsOk && SUCCEEDED(d3d->CreateBlendState(&desc, &blends[i]));
    }

    Check(blendsOk, "compile spacing: 32 blend states");

    const PipelineKinds spacingBefore = g_pipelineKinds;
    const PipelineKinds workerSpacingBefore = WorkerKinds();

    for (const auto& blend : blends) {
      ctx->OMSetBlendState(blend.Get(), nullptr, ~0u);
      ctx->Draw(3u, 0u);
    }

    ctx->Flush();
    ctx->OMSetBlendState(nullptr, nullptr, ~0u);

    const uint32_t queued = g_pipelineKinds.fastLinks - spacingBefore.fastLinks;

    if (compileMode == CompileMode::Workers) {
      // BD-216: the pipeline workers compile them, and presents meanwhile compile none
      const double start = QpcMs();
      double maxPresentMs = 0.0;
      uint32_t presents = 0u;
      HRESULT spacingHr = S_OK;

      while (WorkerKinds().optimized - workerSpacingBefore.optimized < queued && QpcMs() - start < 10000.0
          && SUCCEEDED(spacingHr)) {
        const double t = QpcMs();
        spacingHr = engine->SubmitForPresent(rt.Get(), 0u);
        maxPresentMs = std::max(maxPresentMs, QpcMs() - t);
        presents++;
      }

      CheckHr(spacingHr, "compile on workers: SubmitForPresent");

      const PipelineKinds workerKinds = WorkerKinds();
      std::printf("      compile on workers: %u fast-linked, %u optimized on workers (%.1f ms) in %.1f ms wall, "
        "%u presents, longest %.2f ms\n", queued, workerKinds.optimized - workerSpacingBefore.optimized,
        workerKinds.optimizedMs - workerSpacingBefore.optimizedMs, QpcMs() - start, presents, maxPresentMs);

      Check(workerKinds.optimized - workerSpacingBefore.optimized == queued,
        "compile on workers: every optimized pipeline compiles on a pipeline worker within 10 s");
      Check(g_pipelineKinds.optimized == spacingBefore.optimized,
        "compile on workers: the presenting thread compiles no optimized pipeline");
    } else {
      // One record per present that compiled optimized pipelines: when it returned, and its compile time
      struct Slice { double end; double compileMs; };
      std::vector<Slice> slices;

      const double start = QpcMs();
      uint32_t presents = 0u;
      HRESULT spacingHr = S_OK;

      while (g_pipelineKinds.optimized - spacingBefore.optimized < queued && QpcMs() - start < 10000.0
          && SUCCEEDED(spacingHr)) {
        const PipelineKinds kinds = g_pipelineKinds;
        spacingHr = engine->SubmitForPresent(rt.Get(), 0u);
        presents++;

        // No pause between presents: an empty frame takes far less than a hold, so a present that comes too
        // soon after a slice shows up even where the development GPU compiles in tens of microseconds
        if (g_pipelineKinds.optimized != kinds.optimized)
          slices.push_back({ QpcMs(), g_pipelineKinds.optimizedMs - kinds.optimizedMs });
      }

      CheckHr(spacingHr, "compile spacing: SubmitForPresent");

      const double wallMs = QpcMs() - start;
      const double compileMs = g_pipelineKinds.optimizedMs - spacingBefore.optimizedMs;

      // From one slice's return to the next's, the engine held for Factor times the earlier slice, which took at
      // least its compile time; the later slice's own compile comes on top. Slack for the work around the slice.
      uint32_t shortGaps = 0u;
      double minRatio = 1e9;

      for (size_t i = 1u; i < slices.size(); i++) {
        double gap = slices[i].end - slices[i - 1u].end - slices[i].compileMs;
        double need = Factor * slices[i - 1u].compileMs;
        minRatio = std::min(minRatio, need > 0.0 ? gap / need : 1e9);

        if (gap < 0.9 * need - 0.2)
          shortGaps++;
      }

      std::printf("      compile spacing: %u fast-linked, %u optimized in %zu slices over %u presents, "
        "%.1f ms compiling in %.1f ms wall, smallest gap/hold %.2f\n",
        queued, g_pipelineKinds.optimized - spacingBefore.optimized, slices.size(), presents,
        compileMs, wallMs, slices.size() > 1u ? minRatio : 0.0);

      Check(g_pipelineKinds.optimized - spacingBefore.optimized == queued,
        "compile spacing: every deferred optimized pipeline compiles within 10 s");

      if (slices.size() > 1u) {
        Check(shortGaps == 0u, "compile spacing: each slice waits 9 times the previous slice (share 10 %)");
        Check(presents > slices.size(), "compile spacing: presents inside a hold compile nothing");
      } else
        std::printf("      all optimized pipelines fit one slice on this device: spacing not exercised\n");
    }
  }

  // ---- BD-214: a poll sees the GPU progress that no submission retired ----
  // GOG Galaxy hung at login on the system driver: Qt WebEngine's ANGLE ends an event query in glFinish and polls
  // GetData until S_OK (Renderer11::finish: flags 0 on every 100th call, DONOTFLUSH on the others, a yield after
  // each S_FALSE), with nothing else to submit. In its dump the End was still in the pending CS chunk, and the
  // engine had two submissions in its queue that the GPU had completed: in inline mode nothing retired them, so
  // the flush heuristic counted two submissions in flight for ever and never submitted the End. The counter hold
  // makes the GPU look two submissions behind while they are made, as on the lab; then the GPU finishes them
  // and the hold ends, with no further submission. A Map with DO_NOT_WAIT of a copy in such a submission, and
  // IsResourceBusy, which the shell's staging-busy query polls, wait for the same retirement.
  {
    auto deviceWaitIdle = reinterpret_cast<PFN_vkDeviceWaitIdle>(vk.getDeviceProcAddr(device, "vkDeviceWaitIdle"));
    constexpr double BoundMs = 2000.0;

    // Two submissions the engine sees unfinished, then the GPU finishes them. The test's own vkDeviceWaitIdle is
    // not one of the engine's calls; the engine is inline, so nothing else uses its queue meanwhile.
    auto submitBehind = [&] (ID3D11Resource* copyTo) {
      ctx->Flush();
      CheckHr(engine->WaitForResourceIdle(rt.Get()), "BD-214: the target idle before the counter hold");
      HoldCounters(true);

      for (UINT i = 0u; i < 2u; i++) {
        const float color[4] = { 0.25f * float(i), 0.5f, 0.75f, 1.0f };
        ctx->ClearRenderTargetView(rtv.Get(), color);

        if (copyTo && i == 0u)
          ctx->CopyResource(copyTo, rt.Get());

        ctx->Flush();
      }

      Check(deviceWaitIdle && deviceWaitIdle(device) == VK_SUCCESS, "BD-214: the GPU completed both submissions");
      HoldCounters(false);
    };

    submitBehind(nullptr);

    D3D11_QUERY_DESC eventDesc = { D3D11_QUERY_EVENT, 0u };
    Microsoft::WRL::ComPtr<ID3D11Query> event;

    if (CheckHr(d3d->CreateQuery(&eventDesc, &event), "BD-214: CreateQuery (event)")) {
      ctx->End(event.Get());

      HRESULT hr = S_FALSE;
      uint32_t calls = 0u;
      const double t0 = QpcMs();

      while (hr == S_FALSE && QpcMs() - t0 < BoundMs) {
        UINT flags = calls % 100u ? D3D11_ASYNC_GETDATA_DONOTFLUSH : 0u;
        calls++;
        hr = ctx->GetData(event.Get(), nullptr, 0u, flags);

        if (hr == S_FALSE)
          std::this_thread::yield();
      }

      std::printf("      event query: hr=0x%08lX after %u GetData calls, %.1f ms\n",
        static_cast<unsigned long>(hr), calls, QpcMs() - t0);
      Check(hr == S_OK, "BD-214: the event query ended after two unretired submissions completes in ANGLE's glFinish loop");
    }

    submitBehind(staging.Get());

    HRESULT hr = DXGI_ERROR_WAS_STILL_DRAWING;
    uint32_t calls = 0u;
    const double t0 = QpcMs();

    while (hr == DXGI_ERROR_WAS_STILL_DRAWING && QpcMs() - t0 < BoundMs) {
      calls++;
      hr = ctx->Map(staging.Get(), 0u, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);

      if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
        std::this_thread::yield();
    }

    if (hr == S_OK)
      ctx->Unmap(staging.Get(), 0u);

    std::printf("      Map DO_NOT_WAIT: hr=0x%08lX after %u calls, %.1f ms\n",
      static_cast<unsigned long>(hr), calls, QpcMs() - t0);
    Check(hr == S_OK, "BD-214: Map with DO_NOT_WAIT of a copy in an unretired completed submission succeeds");

    submitBehind(nullptr);

    hr = S_FALSE;
    calls = 0u;
    const double t1 = QpcMs();

    while (hr == S_FALSE && QpcMs() - t1 < BoundMs) {
      calls++;
      hr = engine->IsResourceBusy(rt.Get(), 0u);

      if (hr == S_FALSE)
        std::this_thread::yield();
    }

    std::printf("      IsResourceBusy: hr=0x%08lX after %u calls, %.1f ms\n",
      static_cast<unsigned long>(hr), calls, QpcMs() - t1);
    Check(hr == S_OK, "BD-214: IsResourceBusy reports idle for a target whose submissions completed unretired");
  }

  // ---- RotateResourceIdentities: storage moves, views follow ----
  constexpr UINT RotCount = 3u;
  VkImage rotImages[RotCount] = { };
  VkDeviceMemory rotMemory[RotCount] = { };
  Microsoft::WRL::ComPtr<ID3D11Texture2D> rotTex[RotCount];
  Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rotRtv[RotCount];
  const float rotColors[RotCount][4] = { { 1.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 1.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 1.0f, 1.0f } };
  bool rotReady = true;

  for (UINT i = 0u; i < RotCount; i++) {
    VkMemoryRequirements rotReq = { };
    bool ok = vk.createImage(device, &imageInfo, nullptr, &rotImages[i]) == VK_SUCCESS;

    if (ok) {
      vk.getImageMemoryRequirements(device, rotImages[i], &rotReq);

      VkMemoryAllocateInfo rotAlloc = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
      rotAlloc.allocationSize  = rotReq.size;
      rotAlloc.memoryTypeIndex = memType;

      ok = vk.allocateMemory(device, &rotAlloc, nullptr, &rotMemory[i]) == VK_SUCCESS
        && vk.bindImageMemory(device, rotImages[i], rotMemory[i], 0u) == VK_SUCCESS
        && SUCCEEDED(engine->CreateTexture2DFromImage(&rtDesc, rotImages[i], &rotTex[i]))
        && SUCCEEDED(d3d->CreateRenderTargetView(rotTex[i].Get(), &rtvDesc, &rotRtv[i]));
    }

    if (ok)
      ctx->ClearRenderTargetView(rotRtv[i].Get(), rotColors[i]);

    rotReady = rotReady && ok;
  }

  Check(rotReady, "rotation set: three shell images, textures and RTVs, cleared red, green, blue");

  auto readPixel = [&] (ID3D11Texture2D* texture) {
    std::array<int, 4> result = { -1, -1, -1, -1 };
    D3D11_MAPPED_SUBRESOURCE m = { };
    ctx->CopyResource(staging.Get(), texture);

    if (SUCCEEDED(ctx->Map(staging.Get(), 0u, D3D11_MAP_READ, 0u, &m))) {
      const uint8_t* p = static_cast<const uint8_t*>(m.pData) + 5u * m.RowPitch + 5u * 4u;
      result = { p[0], p[1], p[2], p[3] };
      ctx->Unmap(staging.Get(), 0u);
    }

    return result;
  };

  if (rotReady) {
    ID3D11Resource* rotation[RotCount] = { rotTex[0].Get(), rotTex[1].Get(), rotTex[2].Get() };
    CheckHr(engine->RotateResourceIdentities(rotation, RotCount), "RotateResourceIdentities (3 textures)");

    auto r0 = readPixel(rotTex[0].Get()), r1 = readPixel(rotTex[1].Get()), r2 = readPixel(rotTex[2].Get());
    std::printf("      after rotation: %d,%d,%d  %d,%d,%d  %d,%d,%d\n",
      r0[0], r0[1], r0[2], r1[0], r1[1], r1[2], r2[0], r2[1], r2[2]);
    Check(similar(r0, 0, 255, 0, 1) && similar(r1, 0, 0, 255, 1) && similar(r2, 255, 0, 0, 1),
      "texture i shows the former storage of texture i + 1, the last one that of the first");

    const float white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    ctx->ClearRenderTargetView(rotRtv[0].Get(), white);
    Check(similar(readPixel(rotTex[0].Get()), 255, 255, 255, 1) && similar(readPixel(rotTex[1].Get()), 0, 0, 255, 1),
      "an RTV created before the rotation writes the new storage only");

    ID3D11Resource* mixed[2] = { rotTex[0].Get(), staging.Get() };
    Check(engine->RotateResourceIdentities(mixed, 2u) == E_INVALIDARG, "rotation rejects a staging texture");

    ID3D11Resource* twice[2] = { rotTex[1].Get(), rotTex[1].Get() };
    Check(engine->RotateResourceIdentities(twice, 2u) == E_INVALIDARG, "rotation rejects the same texture twice");
  }

  // ---- BD-447: Heterogeneous RotateResourceIdentities (WDDM 2.4 eFSE) ----
  {
    const UINT hetW = rtDesc.Width;
    const UINT hetH = rtDesc.Height;
    Microsoft::WRL::ComPtr<IBc250DxvkDevice2> dev2;
    engine->QueryInterface(__uuidof(IBc250DxvkDevice2), reinterpret_cast<void**>(dev2.GetAddressOf()));

    auto makeTex2D = [&] (UINT w, UINT h, UINT mips, UINT arr, DXGI_FORMAT fmt, UINT samples, UINT bind, UINT misc = 0u) {
      D3D11_TEXTURE2D_DESC d = { };
      d.Width          = w;
      d.Height         = h;
      d.MipLevels      = mips;
      d.ArraySize      = arr;
      d.Format         = fmt;
      d.SampleDesc     = { samples, 0u };
      d.Usage          = D3D11_USAGE_DEFAULT;
      d.BindFlags      = bind;
      d.CPUAccessFlags = 0u;
      d.MiscFlags      = misc;
      Microsoft::WRL::ComPtr<ID3D11Texture2D> t;
      d3d->CreateTexture2D(&d, nullptr, &t);
      return t;
    };

    auto uploadSolid = [&] (ID3D11Texture2D* dst, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
      D3D11_TEXTURE2D_DESC d = { };
      dst->GetDesc(&d);
      std::vector<uint32_t> pixels(size_t(d.Width) * d.Height,
        uint32_t(r) | (uint32_t(g) << 8) | (uint32_t(b) << 16) | (uint32_t(a) << 24));
      ctx->UpdateSubresource(dst, 0u, nullptr, pixels.data(), d.Width * 4u, 0u);
    };

    // 1. Heterogeneous BindFlags: RT+SRV vs SRV+UAV vs copy-only (BindFlags == 0)
    auto texRt   = makeTex2D(hetW, hetH, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    auto texUav  = makeTex2D(hetW, hetH, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
    auto texCopy = makeTex2D(hetW, hetH, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u, 0u);
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> hetRtv;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> hetUav;
    bool bindReady = texRt && texUav && texCopy
      && SUCCEEDED(d3d->CreateRenderTargetView(texRt.Get(), nullptr, &hetRtv))
      && SUCCEEDED(d3d->CreateUnorderedAccessView(texUav.Get(), nullptr, &hetUav));
    Check(bindReady, "BD-447: heterogeneous bind-flag textures (RT+SRV, SRV+UAV, copy-only) created");

    if (bindReady) {
      const float red[4]   = { 1.0f, 0.0f, 0.0f, 1.0f };
      const float green[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
      ctx->ClearRenderTargetView(hetRtv.Get(), red);
      ctx->ClearUnorderedAccessViewFloat(hetUav.Get(), green);
      uploadSolid(texCopy.Get(), 0u, 0u, 255u, 255u);

      ID3D11Resource* hetBind[3] = { texRt.Get(), texUav.Get(), texCopy.Get() };
      if (CheckHr(engine->RotateResourceIdentities(hetBind, 3u),
            "BD-447: RotateResourceIdentities across RT+SRV, SRV+UAV, and BindFlags=0")) {
        auto p0 = readPixel(texRt.Get());
        auto p1 = readPixel(texUav.Get());
        auto p2 = readPixel(texCopy.Get());
        Check(similar(p0, 0, 255, 0, 1) && similar(p1, 0, 0, 255, 1) && similar(p2, 255, 0, 0, 1),
          "BD-447: heterogeneous bind-flag rotation moves contents accurately");

        // Pre-existing RTV and UAV views must continue working cleanly on the rotated textures
        const float yellow[4] = { 1.0f, 1.0f, 0.0f, 1.0f };
        const float cyan[4]   = { 0.0f, 1.0f, 1.0f, 1.0f };
        ctx->ClearRenderTargetView(hetRtv.Get(), yellow);
        ctx->ClearUnorderedAccessViewFloat(hetUav.Get(), cyan);
        auto a0 = readPixel(texRt.Get());
        auto a1 = readPixel(texUav.Get());
        auto a2 = readPixel(texCopy.Get());
        Check(similar(a0, 255, 255, 0, 1) && similar(a1, 0, 255, 255, 1) && similar(a2, 255, 0, 0, 1),
          "BD-447: pre-existing RTV and UAV write only their own logical textures after rotation");
      }
    }

    // 2. Differing compatible formats: R8G8B8A8_TYPELESS vs R8G8B8A8_UNORM vs R8G8B8A8_UNORM_SRGB
    auto texTypeless = makeTex2D(hetW, hetH, 1u, 1u, DXGI_FORMAT_R8G8B8A8_TYPELESS, 1u,
      D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
    auto texUnorm = makeTex2D(hetW, hetH, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u,
      D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    auto texSrgb = makeTex2D(hetW, hetH, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 1u,
      D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    D3D11_RENDER_TARGET_VIEW_DESC typelessRtvDesc = { };
    typelessRtvDesc.Format        = DXGI_FORMAT_R8G8B8A8_UNORM;
    typelessRtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtvTypeless, rtvUnorm, rtvSrgb;
    bool fmtReady = texTypeless && texUnorm && texSrgb
      && SUCCEEDED(d3d->CreateRenderTargetView(texTypeless.Get(), &typelessRtvDesc, &rtvTypeless))
      && SUCCEEDED(d3d->CreateRenderTargetView(texUnorm.Get(), nullptr, &rtvUnorm))
      && SUCCEEDED(d3d->CreateRenderTargetView(texSrgb.Get(), nullptr, &rtvSrgb));
    Check(fmtReady, "BD-447: compatible format family textures (TYPELESS, UNORM, UNORM_SRGB) created");

    if (fmtReady) {
      const float c0[4] = { 0.25f, 0.50f, 0.75f, 1.0f };
      const float c1[4] = { 0.75f, 0.25f, 0.50f, 1.0f };
      const float c2[4] = { 0.50f, 0.00f, 0.25f, 1.0f };
      ctx->ClearRenderTargetView(rtvTypeless.Get(), c0);
      ctx->ClearRenderTargetView(rtvUnorm.Get(), c1);
      ctx->ClearRenderTargetView(rtvSrgb.Get(), c2);
      auto before0 = readPixel(texTypeless.Get());
      auto before1 = readPixel(texUnorm.Get());
      auto before2 = readPixel(texSrgb.Get());

      ID3D11Resource* hetFmt[3] = { texTypeless.Get(), texUnorm.Get(), texSrgb.Get() };
      if (CheckHr(engine->RotateResourceIdentities(hetFmt, 3u),
            "BD-447: RotateResourceIdentities across TYPELESS, UNORM, and UNORM_SRGB")) {
        auto after0 = readPixel(texTypeless.Get());
        auto after1 = readPixel(texUnorm.Get());
        auto after2 = readPixel(texSrgb.Get());
        Check(after0 == before1 && after1 == before2 && after2 == before0,
          "BD-447: compatible format family rotation preserves raw pixel bits");

        const float magenta[4] = { 1.0f, 0.0f, 1.0f, 1.0f };
        ctx->ClearRenderTargetView(rtvSrgb.Get(), magenta);
        Check(similar(readPixel(texSrgb.Get()), 255, 0, 255, 1) && readPixel(texTypeless.Get()) == before1,
          "BD-447: pre-existing sRGB RTV works cleanly after format-heterogeneous rotation");
      }
    }

    // 3. LINEAR imported shell image <-> OPTIMAL DXVK-owned texture
    {
      D3D11_TEXTURE2D_DESC1 linDesc = { };
      linDesc.Width         = hetW;
      linDesc.Height        = hetH;
      linDesc.MipLevels     = 1u;
      linDesc.ArraySize     = 1u;
      linDesc.Format        = DXGI_FORMAT_R8G8B8A8_UNORM;
      linDesc.SampleDesc    = { 1u, 0u };
      linDesc.Usage         = D3D11_USAGE_DEFAULT;
      linDesc.BindFlags     = D3D11_BIND_SHADER_RESOURCE;
      linDesc.TextureLayout = D3D11_TEXTURE_LAYOUT_UNDEFINED;

      VkImageCreateInfo linInfo = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
      VkImage linVkImg = VK_NULL_HANDLE;
      VkDeviceMemory linVkMem = VK_NULL_HANDLE;
      Microsoft::WRL::ComPtr<ID3D11Texture2D> linTex;
      auto optTex = makeTex2D(hetW, hetH, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u,
        D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
      Microsoft::WRL::ComPtr<ID3D11RenderTargetView> optRtv;
      bool linReady = dev2 && optTex && SUCCEEDED(d3d->CreateRenderTargetView(optTex.Get(), nullptr, &optRtv))
        && SUCCEEDED(engine->GetImageCreateInfo(&linDesc, &linInfo));

      if (linReady) {
        linInfo.tiling = VK_IMAGE_TILING_LINEAR;
        VkMemoryRequirements req = { };
        linReady = vk.createImage(device, &linInfo, nullptr, &linVkImg) == VK_SUCCESS;
        if (linReady) {
          vk.getImageMemoryRequirements(device, linVkImg, &req);
          VkMemoryAllocateInfo alloc = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
          alloc.allocationSize  = req.size;
          alloc.memoryTypeIndex = memType;
          linReady = vk.allocateMemory(device, &alloc, nullptr, &linVkMem) == VK_SUCCESS
            && vk.bindImageMemory(device, linVkImg, linVkMem, 0u) == VK_SUCCESS
            && SUCCEEDED(dev2->CreateTexture2DFromImage2(&linDesc, &linInfo, linVkImg, &linTex));
        }
      }

      Check(linReady, "BD-447: LINEAR imported image and OPTIMAL engine texture created");

      if (linReady) {
        uploadSolid(linTex.Get(), 40u, 80u, 120u, 255u);
        const float orange[4] = { 1.0f, 0.5f, 0.0f, 1.0f };
        ctx->ClearRenderTargetView(optRtv.Get(), orange);

        ID3D11Resource* pair[2] = { linTex.Get(), optTex.Get() };
        if (CheckHr(engine->RotateResourceIdentities(pair, 2u),
              "BD-447: RotateResourceIdentities between LINEAR imported and OPTIMAL texture")) {
          auto lAfter = readPixel(linTex.Get());
          auto oAfter = readPixel(optTex.Get());
          Check(similar(lAfter, 255, 128, 0, 2) && similar(oAfter, 40, 80, 120, 1),
            "BD-447: LINEAR <-> OPTIMAL rotation swaps contents accurately");

          // Rotate back: linTex regains imported LINEAR image, optTex regains OPTIMAL RTV-capable storage
          if (CheckHr(engine->RotateResourceIdentities(pair, 2u),
                "BD-447: second LINEAR <-> OPTIMAL rotation restores ownership")) {
            auto lBack = readPixel(linTex.Get());
            auto oBack = readPixel(optTex.Get());
            Check(similar(lBack, 40, 80, 120, 1) && similar(oBack, 255, 128, 0, 2),
              "BD-447: round-trip LINEAR <-> OPTIMAL rotation preserves contents");

            const float teal[4] = { 0.0f, 0.5f, 0.5f, 1.0f };
            ctx->ClearRenderTargetView(optRtv.Get(), teal);
            Check(similar(readPixel(optTex.Get()), 0, 128, 128, 2) && similar(readPixel(linTex.Get()), 40, 80, 120, 1),
              "BD-447: OPTIMAL RTV works cleanly after round-trip with LINEAR imported image");
          }
        }

        engine->WaitForResourceIdle(linTex.Get());
        engine->WaitForResourceIdle(optTex.Get());
      }

      optRtv.Reset();
      optTex.Reset();
      linTex.Reset();
      if (linVkImg) vk.destroyImage(device, linVkImg, nullptr);
      if (linVkMem) vk.freeMemory(device, linVkMem, nullptr);
    }

    // 4. Invalid heterogeneous rotations must still return E_INVALIDARG
    {
      auto baseTex   = makeTex2D(hetW, hetH, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u, D3D11_BIND_SHADER_RESOURCE);
      auto diffSize  = makeTex2D(hetW * 2u, hetH, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u, D3D11_BIND_SHADER_RESOURCE);
      auto diffMips  = makeTex2D(hetW, hetH, 2u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u, D3D11_BIND_SHADER_RESOURCE);
      auto diffArray = makeTex2D(hetW, hetH, 1u, 2u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u, D3D11_BIND_SHADER_RESOURCE);
      auto diffMsaa  = makeTex2D(hetW, hetH, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 4u, D3D11_BIND_RENDER_TARGET);
      auto diffBpp   = makeTex2D(hetW, hetH, 1u, 1u, DXGI_FORMAT_R16G16B16A16_FLOAT, 1u, D3D11_BIND_SHADER_RESOURCE);
      auto depthTex  = makeTex2D(hetW, hetH, 1u, 1u, DXGI_FORMAT_D32_FLOAT, 1u, D3D11_BIND_DEPTH_STENCIL);
      D3D11_BUFFER_DESC bufDesc = { 256u, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0u, 0u, 0u };
      Microsoft::WRL::ComPtr<ID3D11Buffer> buf;
      d3d->CreateBuffer(&bufDesc, nullptr, &buf);

      ID3D11Resource* nullElem[2]   = { baseTex.Get(), nullptr };
      ID3D11Resource* badSize[2]    = { baseTex.Get(), diffSize.Get() };
      ID3D11Resource* badMips[2]    = { baseTex.Get(), diffMips.Get() };
      ID3D11Resource* badArray[2]   = { baseTex.Get(), diffArray.Get() };
      ID3D11Resource* badMsaa[2]    = { baseTex.Get(), diffMsaa.Get() };
      ID3D11Resource* badBpp[2]     = { baseTex.Get(), diffBpp.Get() };
      ID3D11Resource* badDepth[2]   = { baseTex.Get(), depthTex.Get() };
      ID3D11Resource* badBuf[2]     = { baseTex.Get(), buf.Get() };

      Check(engine->RotateResourceIdentities(nullptr, 2u) == E_INVALIDARG, "BD-447: rejects null array");
      Check(engine->RotateResourceIdentities(nullElem, 0u) == E_INVALIDARG, "BD-447: rejects zero count");
      Check(engine->RotateResourceIdentities(nullElem, 2u) == E_INVALIDARG, "BD-447: rejects null element");
      Check(engine->RotateResourceIdentities(badSize, 2u) == E_INVALIDARG, "BD-447: rejects mismatched extent");
      Check(engine->RotateResourceIdentities(badMips, 2u) == E_INVALIDARG, "BD-447: rejects mismatched mipLevels");
      Check(engine->RotateResourceIdentities(badArray, 2u) == E_INVALIDARG, "BD-447: rejects mismatched arraySize");
      Check(engine->RotateResourceIdentities(badMsaa, 2u) == E_INVALIDARG, "BD-447: rejects mismatched sampleCount");
      Check(engine->RotateResourceIdentities(badBpp, 2u) == E_INVALIDARG, "BD-447: rejects mismatched format byte size");
      Check(engine->RotateResourceIdentities(badDepth, 2u) == E_INVALIDARG, "BD-447: rejects color vs depth-stencil");
      Check(engine->RotateResourceIdentities(badBuf, 2u) == E_INVALIDARG, "BD-447: rejects buffer");
    }
  }

  // ---- ClearView on buffer RTVs: element ranges, swizzled and packed formats, the rest of the buffer kept ----
  {
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> ctx1;
    CheckHr(ctx.As(&ctx1), "QueryInterface ID3D11DeviceContext1 (buffer ClearView)");

    // The engine clears a buffer RTV in the buffer when its format has storage texel buffer support, otherwise
    // through the 1D proxy image it renders to. The test prints which path each format takes on this adapter.
    struct Case {
      DXGI_FORMAT           format;
      VkFormat              vkFormat;
      UINT                  size;
      float                 color[4];
      std::array<int, 4>    cleared;
      bool                  required;
      const char*           what;
    };

    const Case cases[3] = {
      // Clamped per component: 1, 0, 1 and 0.5 rounded to 128
      { DXGI_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, 4u, { 1.0f, -1.0f, 2.0f, 0.5f }, { 255, 0, 255, 128 }, true, "R8G8B8A8_UNORM" },
      // Stored as R8 with an alpha swizzle: the byte is alpha (255), not red (51)
      { DXGI_FORMAT_A8_UNORM, VK_FORMAT_R8_UNORM, 1u, { 0.2f, 0.4f, 0.6f, 1.0f }, { 255, 0, 0, 0 }, false, "A8_UNORM" },
      // Red is bits 11..15 of the little-endian word: 0xF800
      { DXGI_FORMAT_B5G6R5_UNORM, VK_FORMAT_R5G6B5_UNORM_PACK16, 2u, { 1.0f, 0.0f, 0.0f, 1.0f }, { 0x00, 0xF8, 0, 0 }, false, "B5G6R5_UNORM" },
    };

    constexpr UINT elements = 64u;
    constexpr UINT first    = 8u;
    constexpr UINT count    = 32u;

    for (const auto& c : cases) {
      UINT support = 0u;
      d3d->CheckFormatSupport(c.format, &support);

      const UINT needed = D3D11_FORMAT_SUPPORT_BUFFER | D3D11_FORMAT_SUPPORT_RENDER_TARGET;

      if ((support & needed) != needed) {
        if (c.required)
          Check(false, "R8G8B8A8_UNORM supports buffer render targets");
        else
          std::printf("      buffer ClearView %s: no buffer render target support, skipped\n", c.what);
        continue;
      }

      VkFormatProperties vkProps = { };
      vk.getPhysicalDeviceFormatProperties(physDev, c.vkFormat, &vkProps);
      bool typed = (vkProps.bufferFeatures & VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT) != 0u;
      std::printf("      buffer ClearView %s: %s\n", c.what, typed ? "typed buffer view" : "proxy image");

      std::vector<uint8_t> fill(elements * c.size, 0x11u);
      D3D11_SUBRESOURCE_DATA init = { fill.data(), 0u, 0u };

      D3D11_BUFFER_DESC bufDesc = { };
      bufDesc.ByteWidth = elements * c.size;
      bufDesc.Usage     = D3D11_USAGE_DEFAULT;
      bufDesc.BindFlags = D3D11_BIND_RENDER_TARGET;

      D3D11_BUFFER_DESC readDesc = bufDesc;
      readDesc.Usage          = D3D11_USAGE_STAGING;
      readDesc.BindFlags      = 0u;
      readDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

      D3D11_RENDER_TARGET_VIEW_DESC rtvDesc = { };
      rtvDesc.Format              = c.format;
      rtvDesc.ViewDimension       = D3D11_RTV_DIMENSION_BUFFER;
      rtvDesc.Buffer.FirstElement = first;
      rtvDesc.Buffer.NumElements  = count;

      Microsoft::WRL::ComPtr<ID3D11Buffer> buffer, readBack;
      Microsoft::WRL::ComPtr<ID3D11RenderTargetView> bufRtv;

      if (!ctx1
       || !CheckHr(d3d->CreateBuffer(&bufDesc, &init, &buffer), "CreateBuffer (buffer render target)")
       || !CheckHr(d3d->CreateBuffer(&readDesc, nullptr, &readBack), "CreateBuffer (buffer ClearView read-back)")
       || !CheckHr(d3d->CreateRenderTargetView(buffer.Get(), &rtvDesc, &bufRtv), "CreateRenderTargetView (buffer, elements 8..40)"))
        continue;

      // Counts the elements that differ from the expectation: element e holds the cleared value if
      // inRange(e), else the initial fill
      auto mismatches = [&] (auto inRange) {
        D3D11_MAPPED_SUBRESOURCE m = { };
        ctx->CopyResource(readBack.Get(), buffer.Get());

        if (FAILED(ctx->Map(readBack.Get(), 0u, D3D11_MAP_READ, 0u, &m)))
          return int(elements);

        int bad = 0;
        auto bytes = static_cast<const uint8_t*>(m.pData);

        for (UINT e = 0u; e < elements; e++) {
          bool ok = true;

          for (UINT b = 0u; b < c.size; b++) {
            int expected = inRange(e) ? c.cleared[b] : 0x11;
            ok &= std::abs(int(bytes[e * c.size + b]) - expected) <= 1;
          }

          bad += ok ? 0 : 1;
        }

        ctx->Unmap(readBack.Get(), 0u);
        return bad;
      };

      // View elements 4..12 and 20..24 are buffer elements 12..20 and 28..32; the third rectangle is empty
      const D3D11_RECT rects[3] = { { 4, 0, 12, 1 }, { 20, 0, 24, 1 }, { 30, 0, 30, 1 } };
      ctx1->ClearView(bufRtv.Get(), c.color, rects, 3u);

      int bad = mismatches([] (UINT e) { return (e >= 12u && e < 20u) || (e >= 28u && e < 32u); });
      std::printf("      buffer ClearView %s, two rectangles: %d mismatching elements\n", c.what, bad);
      Check(bad == 0, "ClearView on a buffer RTV writes its rectangles' elements, converted, and nothing else");

      ctx1->ClearView(bufRtv.Get(), c.color, nullptr, 0u);

      bad = mismatches([] (UINT e) { return e >= first && e < first + count; });
      std::printf("      buffer ClearView %s, whole view: %d mismatching elements\n", c.what, bad);
      Check(bad == 0, "ClearView on a buffer RTV without rectangles writes the view's elements only");
    }
  }

  // ---- DXGI Blt onto the shell image, as onto a runtime-allocated shared or proxy surface ----
  {
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> ctx1;
    CheckHr(ctx.As(&ctx1), "QueryInterface ID3D11DeviceContext1");

    auto readAt = [&] (ID3D11Texture2D* stagingTexture, ID3D11Texture2D* texture, UINT x, UINT y) {
      std::array<int, 4> result = { -1, -1, -1, -1 };
      D3D11_MAPPED_SUBRESOURCE m = { };
      ctx->CopyResource(stagingTexture, texture);

      if (SUCCEEDED(ctx->Map(stagingTexture, 0u, D3D11_MAP_READ, 0u, &m))) {
        const uint8_t* p = static_cast<const uint8_t*>(m.pData) + y * m.RowPitch + x * 4u;
        result = { p[0], p[1], p[2], p[3] };
        ctx->Unmap(stagingTexture, 0u);
      }

      return result;
    };

    auto same = [&] (std::array<int, 4> a, std::array<int, 4> b) {
      return similar(a, b[0], b[1], b[2], 1);
    };

    // Source: an engine texture in an sRGB format, with red, green and blue quadrants and a grey one whose
    // stored sRGB encoding (about 188) differs from its linear value, so a decoding Blt would show
    D3D11_TEXTURE2D_DESC srcDesc = { };
    srcDesc.Width      = 32u;
    srcDesc.Height     = 32u;
    srcDesc.MipLevels  = 1u;
    srcDesc.ArraySize  = 1u;
    srcDesc.Format     = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    srcDesc.SampleDesc = { 1u, 0u };
    srcDesc.Usage      = D3D11_USAGE_DEFAULT;
    srcDesc.BindFlags  = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    D3D11_TEXTURE2D_DESC srcStagingDesc = srcDesc;
    srcStagingDesc.Usage          = D3D11_USAGE_STAGING;
    srcStagingDesc.BindFlags      = 0u;
    srcStagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> src, srcStaging;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> srcRtv;
    bool bltReady = CheckHr(d3d->CreateTexture2D(&srcDesc, nullptr, &src), "CreateTexture2D (Blt source, sRGB)")
      && CheckHr(d3d->CreateTexture2D(&srcStagingDesc, nullptr, &srcStaging), "CreateTexture2D (Blt source staging)")
      && CheckHr(d3d->CreateRenderTargetView(src.Get(), nullptr, &srcRtv), "CreateRenderTargetView (Blt source)");

    if (bltReady) {
      const float grey[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
      const float quadColors[3][4] = { { 1.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 1.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 1.0f, 1.0f } };
      const D3D11_RECT quads[4] = { { 0, 0, 16, 16 }, { 16, 0, 32, 16 }, { 0, 16, 16, 32 }, { 16, 16, 32, 32 } };

      ctx->ClearRenderTargetView(srcRtv.Get(), grey);

      for (UINT i = 0u; i < 3u; i++)
        ctx1->ClearView(srcRtv.Get(), quadColors[i], &quads[i], 1u);

      std::array<int, 4> q[4];

      for (UINT i = 0u; i < 4u; i++)
        q[i] = readAt(srcStaging.Get(), src.Get(), UINT(quads[i].left) + 8u, UINT(quads[i].top) + 8u);

      std::printf("      Blt source quadrants: %d,%d,%d  %d,%d,%d  %d,%d,%d  %d,%d,%d\n",
        q[0][0], q[0][1], q[0][2], q[1][0], q[1][1], q[1][2], q[2][0], q[2][1], q[2][2], q[3][0], q[3][1], q[3][2]);
      Check(similar(q[0], 255, 0, 0, 1) && similar(q[1], 0, 255, 0, 1) && similar(q[2], 0, 0, 255, 1)
         && similar(q[3], 188, 188, 188, 2), "Blt source: three colour quadrants and an sRGB-encoded grey one");

      BC250_DXVK_BLT blt = { };
      blt.Destination     = rt.Get();
      blt.DestinationRect = { 0, 0, LONG(W), LONG(H) };
      blt.Source          = src.Get();
      blt.Flags           = BC250_DXVK_BLT_STRETCH | BC250_DXVK_BLT_CONVERT | BC250_DXVK_BLT_PRESENT;
      blt.Rotation        = DXGI_MODE_ROTATION_IDENTITY;

      // Destination pixel (x, y) samples source (x / 2, y / 2); read the middle of each 32x32 quadrant
      if (CheckHr(engine->Blt(&blt), "Blt: 32x32 sRGB source stretched onto the 64x64 UNORM shell image, presenting")) {
        Check(same(readAt(staging.Get(), rt.Get(), 16u, 16u), q[0]) && same(readAt(staging.Get(), rt.Get(), 48u, 16u), q[1])
           && same(readAt(staging.Get(), rt.Get(), 16u, 48u), q[2]) && same(readAt(staging.Get(), rt.Get(), 48u, 48u), q[3]),
          "stretched Blt moves the encoded values unchanged, quadrant by quadrant");
      }

      blt.Flags    = BC250_DXVK_BLT_STRETCH | BC250_DXVK_BLT_CONVERT;
      blt.Rotation = DXGI_MODE_ROTATION_ROTATE180;

      if (CheckHr(engine->Blt(&blt), "Blt rotated by 180 degrees")) {
        Check(same(readAt(staging.Get(), rt.Get(), 16u, 16u), q[3]) && same(readAt(staging.Get(), rt.Get(), 48u, 16u), q[2])
           && same(readAt(staging.Get(), rt.Get(), 16u, 48u), q[1]) && same(readAt(staging.Get(), rt.Get(), 48u, 48u), q[0]),
          "180 degrees: each destination quadrant shows the opposite source quadrant");
      }

      const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
      ctx->ClearRenderTargetView(rtv.Get(), black);

      blt.DestinationRect = { 16, 16, 48, 48 };
      blt.Flags           = BC250_DXVK_BLT_CONVERT;
      blt.Rotation        = DXGI_MODE_ROTATION_IDENTITY;

      if (CheckHr(engine->Blt(&blt), "Blt into a 32x32 destination rectangle, unscaled")) {
        Check(same(readAt(staging.Get(), rt.Get(), 20u, 20u), q[0]) && same(readAt(staging.Get(), rt.Get(), 44u, 44u), q[3])
           && similar(readAt(staging.Get(), rt.Get(), 8u, 8u), 0, 0, 0, 0) && similar(readAt(staging.Get(), rt.Get(), 56u, 56u), 0, 0, 0, 0),
          "an unscaled Blt writes its destination rectangle and nothing else");
      }

      // Blt1 (ABI 1.1): source rectangles. Checked pixels stay two texels inside each source quadrant, so
      // that linear filtering at a rectangle's edge cannot blend in a neighbouring quadrant.
      Microsoft::WRL::ComPtr<IBc250DxvkDevice1> engine1;

      if (CheckHr(engine->QueryInterface(IID_PPV_ARGS(&engine1)), "QueryInterface IBc250DxvkDevice1")) {
        ctx->ClearRenderTargetView(rtv.Get(), black);

        BC250_DXVK_BLT1 blt1 = { };
        blt1.Destination     = rt.Get();
        blt1.Source          = src.Get();
        blt1.SourceRect      = { 16, 0, 32, 16 };
        blt1.DestinationRect = { 0, 0, 32, 32 };
        blt1.Flags           = BC250_DXVK_BLT_STRETCH | BC250_DXVK_BLT_CONVERT;
        blt1.Rotation        = DXGI_MODE_ROTATION_IDENTITY;

        if (CheckHr(engine1->Blt1(&blt1), "Blt1: the green source quadrant stretched onto 32x32")) {
          Check(same(readAt(staging.Get(), rt.Get(), 4u, 4u), q[1]) && same(readAt(staging.Get(), rt.Get(), 27u, 27u), q[1])
             && similar(readAt(staging.Get(), rt.Get(), 40u, 20u), 0, 0, 0, 0),
            "Blt1 stretches its source rectangle onto its destination rectangle and writes nothing else");
        }

        blt1.SourceRect      = { 0, 16, 32, 32 };
        blt1.DestinationRect = { 16, 40, 48, 56 };
        blt1.Flags           = BC250_DXVK_BLT_CONVERT;

        if (CheckHr(engine1->Blt1(&blt1), "Blt1: the lower half of the source, unscaled")) {
          Check(same(readAt(staging.Get(), rt.Get(), 20u, 48u), q[2]) && same(readAt(staging.Get(), rt.Get(), 44u, 48u), q[3])
             && similar(readAt(staging.Get(), rt.Get(), 8u, 48u), 0, 0, 0, 0) && similar(readAt(staging.Get(), rt.Get(), 20u, 36u), 0, 0, 0, 0),
            "an unscaled Blt1 moves its source rectangle to its destination rectangle");
        }

        blt1.SourceRect      = { 0, 0, 32, 16 };
        blt1.DestinationRect = { 32, 0, 64, 16 };
        blt1.Rotation        = DXGI_MODE_ROTATION_ROTATE180;

        if (CheckHr(engine1->Blt1(&blt1), "Blt1: the upper half of the source, rotated by 180 degrees")) {
          Check(same(readAt(staging.Get(), rt.Get(), 36u, 8u), q[1]) && same(readAt(staging.Get(), rt.Get(), 60u, 8u), q[0]),
            "180 degrees: the content turns within the destination rectangle");
        }

        BC250_DXVK_BLT1 bad1 = blt1;
        bad1.Rotation   = DXGI_MODE_ROTATION_IDENTITY;
        bad1.SourceRect = { 0, 0, 33, 16 };
        Check(engine1->Blt1(&bad1) == E_INVALIDARG, "Blt1 rejects a source rectangle outside the source");

        bad1.SourceRect = { 4, 4, 4, 8 };
        Check(engine1->Blt1(&bad1) == E_INVALIDARG, "Blt1 rejects an empty source rectangle");

        bad1.SourceRect = { -1, 0, 8, 8 };
        Check(engine1->Blt1(&bad1) == E_INVALIDARG, "Blt1 rejects a source rectangle with a negative corner");
      }

      // Resolve: a 4x engine render target onto the shell image at the same size
      UINT msQuality = 0u;
      d3d->CheckMultisampleQualityLevels(DXGI_FORMAT_R8G8B8A8_UNORM, 4u, &msQuality);

      D3D11_TEXTURE2D_DESC msDesc = srcDesc;
      msDesc.Format     = DXGI_FORMAT_R8G8B8A8_UNORM;
      msDesc.SampleDesc = { 4u, 0u };
      msDesc.BindFlags  = D3D11_BIND_RENDER_TARGET;

      Microsoft::WRL::ComPtr<ID3D11Texture2D> ms;
      Microsoft::WRL::ComPtr<ID3D11RenderTargetView> msRtv;

      if (msQuality && CheckHr(d3d->CreateTexture2D(&msDesc, nullptr, &ms), "CreateTexture2D (4x Blt source)")
       && CheckHr(d3d->CreateRenderTargetView(ms.Get(), nullptr, &msRtv), "CreateRenderTargetView (4x Blt source)")) {
        const float msColor[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
        ctx->ClearRenderTargetView(msRtv.Get(), msColor);

        blt.Source          = ms.Get();
        blt.DestinationRect = { 0, 0, 32, 32 };
        blt.Flags           = BC250_DXVK_BLT_RESOLVE;

        if (CheckHr(engine->Blt(&blt), "Blt resolving a 4x source")) {
          Check(similar(readAt(staging.Get(), rt.Get(), 10u, 10u), 64, 128, 191, 2)
             && similar(readAt(staging.Get(), rt.Get(), 50u, 50u), 0, 0, 0, 0),
            "resolving Blt writes the cleared colour into its rectangle");
        }
      } else {
        Check(false, "4x R8G8B8A8_UNORM render target for the resolving Blt");
      }

      // One format on both sides takes vkCmdBlitImage rather than a render pass; the second rotation
      // texture holds the blue storage
      if (rotReady) {
        blt.Source          = rotTex[1].Get();
        blt.DestinationRect = { 0, 0, 32, 32 };
        blt.Flags           = BC250_DXVK_BLT_STRETCH;

        if (CheckHr(engine->Blt(&blt), "Blt between two shell images of one format, scaled down")) {
          Check(similar(readAt(staging.Get(), rt.Get(), 10u, 10u), 0, 0, 255, 1)
             && similar(readAt(staging.Get(), rt.Get(), 50u, 50u), 0, 0, 0, 0),
            "same-format Blt fills its rectangle from the other shell image");
        }
      }

      BC250_DXVK_BLT bad = blt;
      bad.Source   = src.Get();
      bad.Flags    = 0u;
      bad.Rotation = DXGI_MODE_ROTATION_ROTATE90;
      Check(engine->Blt(&bad) == E_NOTIMPL, "Blt reports 90 degree rotation as not implemented");

      bad = blt;
      bad.Source          = src.Get();
      bad.DestinationRect = { 0, 0, LONG(W) + 1, LONG(H) };
      Check(engine->Blt(&bad) == E_INVALIDARG, "Blt rejects a rectangle outside the destination");

      bad = blt;
      bad.Source = srcStaging.Get();
      Check(engine->Blt(&bad) == E_INVALIDARG, "Blt rejects a staging source");

      bad = blt;
      bad.Source = rt.Get();
      Check(engine->Blt(&bad) == E_INVALIDARG, "Blt rejects the destination subresource as its own source");
    }

    CheckHr(engine->WaitForResourceIdle(rt.Get()), "WaitForResourceIdle after the Blt checks");
  }

  // ---- BD-440: Blt between a 10-bit or a half-float surface and an 8-bit surface ----
  // A windowed present of a blt-model back buffer ends in a Blt of this kind. The source has the format of the
  // swap chain, and the destination is the 8-bit surface that the compositor reads. The DXGI contract
  // (DXGI_DDI_ARG_BLT, dxgiddi.h): a conversion from a floating-point format to an integer format encodes
  // gamma into the result, the reverse conversion removes it, and two integer formats exchange their stored
  // values. The cases run two times: on images with the tiling of GetImageCreateInfo, and on LINEAR images, as
  // the shell makes a back buffer and the shadow that it presents.
  {
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> ctx1;
    Microsoft::WRL::ComPtr<IBc250DxvkDevice2> engine2;
    CheckHr(ctx.As(&ctx1), "QueryInterface ID3D11DeviceContext1 (format Blt)");
    CheckHr(engine->QueryInterface(IID_PPV_ARGS(&engine2)), "QueryInterface IBc250DxvkDevice2 (format Blt)");

    struct Surface {
      DXGI_FORMAT                                    format    = DXGI_FORMAT_UNKNOWN;
      UINT                                           size      = 0u;
      bool                                           supported = false;
      VkImage                                        image     = VK_NULL_HANDLE;
      VkDeviceMemory                                 memory    = VK_NULL_HANDLE;
      Microsoft::WRL::ComPtr<ID3D11Texture2D>        texture;
      Microsoft::WRL::ComPtr<ID3D11Texture2D>        staging;
      Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
    };

    // False for a failure. An image that the adapter does not have with this tiling is not a failure: the
    // surface stays unsupported, and each case that needs it says so.
    auto create = [&] (Surface& s, DXGI_FORMAT format, UINT size, VkImageTiling tiling) {
      D3D11_TEXTURE2D_DESC1 desc = { };
      desc.Width      = size;
      desc.Height     = size;
      desc.MipLevels  = 1u;
      desc.ArraySize  = 1u;
      desc.Format     = format;
      desc.SampleDesc = { 1u, 0u };
      desc.Usage      = D3D11_USAGE_DEFAULT;
      desc.BindFlags  = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

      s.format = format;
      s.size   = size;

      VkImageCreateInfo info = { };

      if (!engine2 || FAILED(engine->GetImageCreateInfo(&desc, &info)))
        return false;

      info.tiling = tiling;

      VkImageFormatProperties props = { };

      if (vk.getPhysicalDeviceImageFormatProperties(physDev, info.format, info.imageType,
          info.tiling, info.usage, info.flags, &props) != VK_SUCCESS) {
        std::printf("      format Blt: no image of DXGI format %u with tiling %d on this adapter\n",
          unsigned(format), int(tiling));
        return true;
      }

      if (vk.createImage(device, &info, nullptr, &s.image) != VK_SUCCESS)
        return false;

      VkMemoryRequirements req = { };
      vk.getImageMemoryRequirements(device, s.image, &req);

      uint32_t type = ~0u;

      for (uint32_t m = 0u; m < memProps.memoryTypeCount && type == ~0u; m++) {
        if ((req.memoryTypeBits & (1u << m))
         && (memProps.memoryTypes[m].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
          type = m;
      }

      VkMemoryAllocateInfo alloc = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
      alloc.allocationSize  = req.size;
      alloc.memoryTypeIndex = type;

      D3D11_TEXTURE2D_DESC stagingDesc = { };
      stagingDesc.Width          = size;
      stagingDesc.Height         = size;
      stagingDesc.MipLevels      = 1u;
      stagingDesc.ArraySize      = 1u;
      stagingDesc.Format         = format;
      stagingDesc.SampleDesc     = { 1u, 0u };
      stagingDesc.Usage          = D3D11_USAGE_STAGING;
      stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

      s.supported = type != ~0u
        && vk.allocateMemory(device, &alloc, nullptr, &s.memory) == VK_SUCCESS
        && vk.bindImageMemory(device, s.image, s.memory, 0u) == VK_SUCCESS
        && SUCCEEDED(engine2->CreateTexture2DFromImage2(&desc, &info, s.image, &s.texture))
        && SUCCEEDED(d3d->CreateTexture2D(&stagingDesc, nullptr, &s.staging))
        && SUCCEEDED(d3d->CreateRenderTargetView(s.texture.Get(), nullptr, &s.rtv));
      return s.supported;
    };

    auto halfToFloat = [] (uint16_t h) {
      const int exponent = (h >> 10) & 0x1f;
      const int mantissa = h & 0x3ff;
      const float value = exponent
        ? std::ldexp(float(mantissa | 0x400), exponent - 25)
        : std::ldexp(float(mantissa), -24);
      return (h & 0x8000) ? -value : value;
    };

    // The stored red, green and blue of one texel, each as a fraction of the full scale of the format.
    // A half-float texel gives its values as they are.
    auto stored = [&] (Surface& s, UINT x, UINT y) {
      std::array<float, 3> result = { -1.0f, -1.0f, -1.0f };
      D3D11_MAPPED_SUBRESOURCE m = { };
      ctx->CopyResource(s.staging.Get(), s.texture.Get());

      if (FAILED(ctx->Map(s.staging.Get(), 0u, D3D11_MAP_READ, 0u, &m)))
        return result;

      const uint8_t* row = static_cast<const uint8_t*>(m.pData) + y * m.RowPitch;

      switch (s.format) {
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: {
          const uint8_t* p = row + x * 4u;
          result = { p[2] / 255.0f, p[1] / 255.0f, p[0] / 255.0f };
        } break;

        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: {
          const uint8_t* p = row + x * 4u;
          result = { p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f };
        } break;

        case DXGI_FORMAT_R10G10B10A2_UNORM: {
          uint32_t v = 0u;
          std::memcpy(&v, row + x * 4u, sizeof(v));
          result = { (v & 0x3ffu) / 1023.0f, ((v >> 10u) & 0x3ffu) / 1023.0f, ((v >> 20u) & 0x3ffu) / 1023.0f };
        } break;

        case DXGI_FORMAT_R16G16B16A16_FLOAT: {
          uint16_t h[4] = { };
          std::memcpy(h, row + x * 8u, sizeof(h));
          result = { halfToFloat(h[0]), halfToFloat(h[1]), halfToFloat(h[2]) };
        } break;

        default:
          break;
      }

      ctx->Unmap(s.staging.Get(), 0u);
      return result;
    };

    // Three colour quadrants and a grey one. The first quadrant of a half-float source is brighter than 1.0.
    auto fill = [&] (Surface& s, const float colors[4][4]) {
      const LONG h = LONG(s.size / 2u), f = LONG(s.size);
      const D3D11_RECT quads[3] = { { 0, 0, h, h }, { h, 0, f, h }, { 0, h, h, f } };

      ctx->ClearRenderTargetView(s.rtv.Get(), colors[3]);

      for (UINT i = 0u; i < 3u; i++)
        ctx1->ClearView(s.rtv.Get(), colors[i], &quads[i], 1u);
    };

    auto clamp01 = [] (float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; };
    auto encode  = [] (float v) { return v <= 0.0031308f ? 12.92f * v : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f; };
    auto decode  = [] (float v) { return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); };

    // 0.012 is three steps of an 8-bit channel
    auto near3 = [] (std::array<float, 3> a, std::array<float, 3> b) {
      return std::fabs(a[0] - b[0]) <= 0.012f && std::fabs(a[1] - b[1]) <= 0.012f && std::fabs(a[2] - b[2]) <= 0.012f;
    };

    const float linearFill[4][4] = { { 2.0f, 0.25f, 0.0f, 1.0f }, { 0.0f, 1.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 1.0f, 1.0f }, { 0.5f, 0.5f, 0.5f, 1.0f } };
    const float storedFill[4][4] = { { 1.0f, 0.25f, 0.0f, 1.0f }, { 0.0f, 1.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 1.0f, 1.0f }, { 0.5f, 0.5f, 0.5f, 1.0f } };
    const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

    constexpr UINT SourceSize = 32u, DestinationSize = 64u;

    // Sources: [0] 10-bit, [1] half-float, [2] 8-bit, [3] 8-bit sRGB. Destinations: [0] 8-bit, [1] 8-bit sRGB,
    // [2] 10-bit, [3] half-float
    const DXGI_FORMAT sourceFormats[4] = { DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT,
      DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB };
    const DXGI_FORMAT destinationFormats[4] = { DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
      DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT };

    auto runCases = [&] (Surface* sources, Surface* destinations, const std::string& tiling, bool drawable) {
      // The reader and the fill, on values that the test wrote. The grey is 512 of 1023, 128 of 255 and the half
      // 0.5, and 188 of 255 in the sRGB source, whose render target view encodes the 0.5 of the fill.
      const float (*fills[4])[4] = { storedFill, linearFill, storedFill, storedFill };
      const float greys[4] = { 0.5f, 0.5f, 0.5f, encode(0.5f) };
      const float seconds[4] = { 0.25f, 0.25f, 0.25f, encode(0.25f) };
      bool pattern = true;

      for (UINT i = 0u; i < 4u; i++) {
        if (!sources[i].supported)
          continue;

        fill(sources[i], fills[i]);

        const auto first = stored(sources[i], 8u, 8u), grey = stored(sources[i], 24u, 24u);
        std::printf("      format Blt source of DXGI format %u, %s: first quadrant %.3f,%.3f,%.3f, grey %.4f\n",
          unsigned(sources[i].format), tiling.c_str(), first[0], first[1], first[2], grey[0]);
        pattern = pattern && near3(grey, { greys[i], greys[i], greys[i] })
          && near3(first, { fills[i][0][0], seconds[i], 0.0f });
      }

      Check(pattern, (tiling + ": format Blt sources hold the pattern that the test wrote").c_str());

      // Gap: the format that would carry the gamma does not exist, so only the quadrants whose values are 0.0
      // and 1.0 are compared. These values are the same with and without gamma.
      enum Rule : UINT { Same, Encode, Decode, Gap };

      // otherView: the rule reads or writes one of the two images through a view of another format than the
      // image's. Such a Blt draws into the destination.
      struct Case {
        UINT        source;
        UINT        destination;
        Rule        rule;
        bool        otherView;
        const char* name;
      };

      const Case cases[] = {
        { 0u, 0u, Same,   false, "R10G10B10A2_UNORM to B8G8R8A8_UNORM: the stored values move unchanged" },
        { 0u, 1u, Same,   true,  "R10G10B10A2_UNORM to B8G8R8A8_UNORM_SRGB: the stored values move unchanged" },
        { 1u, 0u, Encode, true,  "R16G16B16A16_FLOAT to B8G8R8A8_UNORM: the result has gamma" },
        { 1u, 1u, Encode, false, "R16G16B16A16_FLOAT to B8G8R8A8_UNORM_SRGB: the result has gamma" },
        { 2u, 2u, Same,   false, "B8G8R8A8_UNORM to R10G10B10A2_UNORM: the stored values move unchanged" },
        { 2u, 3u, Decode, true,  "B8G8R8A8_UNORM to R16G16B16A16_FLOAT: the result is linear" },
        { 3u, 2u, Same,   true,  "R8G8B8A8_UNORM_SRGB to R10G10B10A2_UNORM: the stored values move unchanged" },
        { 3u, 3u, Decode, false, "R8G8B8A8_UNORM_SRGB to R16G16B16A16_FLOAT: the result is linear" },
        { 1u, 2u, Gap,    false, "R16G16B16A16_FLOAT to R10G10B10A2_UNORM: the Blt completes, 0.0 and 1.0 arrive" },
      };

      for (const Case& c : cases) {
        Surface& src = sources[c.source];
        Surface& dst = destinations[c.destination];

        if (!src.supported || !dst.supported) {
          std::printf("      format Blt, %s: NOT RUN, the adapter has no image for it (%s)\n", tiling.c_str(), c.name);
          continue;
        }

        // An adapter that cannot draw into an image of this tiling cannot do a Blt through another view. The
        // engine then refuses the Blt and leaves the destination as it is. The case is not proven on such an adapter.
        if (c.otherView && !drawable) {
          BC250_DXVK_BLT refused = { };
          refused.Destination     = dst.texture.Get();
          refused.Source          = src.texture.Get();
          refused.Rotation        = DXGI_MODE_ROTATION_IDENTITY;
          refused.DestinationRect = { 16, 16, 48, 48 };
          refused.Flags           = BC250_DXVK_BLT_CONVERT;

          ctx->ClearRenderTargetView(dst.rtv.Get(), black);
          const HRESULT hr = engine->Blt(&refused);
          std::printf("      format Blt, %s: REFUSED hr 0x%08lx, this adapter cannot draw into such an image; NOT PROVEN here (%s)\n",
            tiling.c_str(), static_cast<unsigned long>(hr), c.name);
          Check(hr == E_INVALIDARG && near3(stored(dst, 32u, 32u), { 0.0f, 0.0f, 0.0f }),
            (tiling + ", the adapter cannot draw into such an image: the Blt is refused and writes nothing, " + c.name).c_str());
          continue;
        }

        // The middle of each source quadrant, and the value that the rule gives for it
        const UINT centres[4][2] = { { 8u, 8u }, { 24u, 8u }, { 8u, 24u }, { 24u, 24u } };
        const UINT begin = c.rule == Gap ? 1u : 0u, end = c.rule == Gap ? 3u : 4u;
        std::array<float, 3> expected[4];

        for (UINT i = 0u; i < 4u; i++) {
          expected[i] = stored(src, centres[i][0], centres[i][1]);

          for (float& v : expected[i])
            v = c.rule == Encode ? encode(clamp01(v)) : c.rule == Decode ? decode(v) : clamp01(v);
        }

        BC250_DXVK_BLT blt = { };
        blt.Destination = dst.texture.Get();
        blt.Source      = src.texture.Get();
        blt.Rotation    = DXGI_MODE_ROTATION_IDENTITY;

        // Unscaled, into the middle of the destination: destination (16 + x, 16 + y) is source (x, y)
        ctx->ClearRenderTargetView(dst.rtv.Get(), black);
        blt.DestinationRect = { 16, 16, 48, 48 };
        blt.Flags           = BC250_DXVK_BLT_CONVERT;

        HRESULT hr = engine->Blt(&blt);
        bool moved = SUCCEEDED(hr);

        for (UINT i = begin; i < end && moved; i++)
          moved = near3(stored(dst, 16u + centres[i][0], 16u + centres[i][1]), expected[i]);

        const auto grey = SUCCEEDED(hr) ? stored(dst, 40u, 40u) : std::array<float, 3>{ -1.0f, -1.0f, -1.0f };
        std::printf("      format Blt, %s, unscaled: hr 0x%08lx, grey %.4f against %.4f (%s)\n", tiling.c_str(),
          static_cast<unsigned long>(hr), grey[0], expected[3][0], c.name);
        Check(moved && near3(stored(dst, 4u, 4u), { 0.0f, 0.0f, 0.0f }), (tiling + ", unscaled Blt, " + c.name).c_str());

        // Stretched and presenting, onto the whole destination: destination (x, y) is source (x / 2, y / 2)
        ctx->ClearRenderTargetView(dst.rtv.Get(), black);
        blt.DestinationRect = { 0, 0, LONG(DestinationSize), LONG(DestinationSize) };
        blt.Flags           = BC250_DXVK_BLT_STRETCH | BC250_DXVK_BLT_CONVERT | BC250_DXVK_BLT_PRESENT;

        hr    = engine->Blt(&blt);
        moved = SUCCEEDED(hr);

        for (UINT i = begin; i < end && moved; i++)
          moved = near3(stored(dst, 2u * centres[i][0], 2u * centres[i][1]), expected[i]);

        std::printf("      format Blt, %s, stretched: hr 0x%08lx (%s)\n", tiling.c_str(),
          static_cast<unsigned long>(hr), c.name);
        Check(moved, (tiling + ", stretched Blt, " + c.name).c_str());
      }
    };

    struct Tiling {
      VkImageTiling tiling;
      const char*   name;
    };

    const Tiling tilings[] = { { VK_IMAGE_TILING_OPTIMAL, "OPTIMAL images" }, { VK_IMAGE_TILING_LINEAR, "LINEAR images" } };

    for (const Tiling& t : tilings) {
      // What the adapter does with the formats of the cases in this tiling. A Blt through a view of another
      // format than the image's draws into the destination and samples the source.
      const VkFormat viewFormats[] = { VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_R16G16B16A16_SFLOAT,
        VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB };
      bool drawable = true;

      for (VkFormat format : viewFormats) {
        VkFormatProperties properties = { };
        vk.getPhysicalDeviceFormatProperties(physDev, format, &properties);

        const VkFormatFeatureFlags features = t.tiling == VK_IMAGE_TILING_LINEAR
          ? properties.linearTilingFeatures : properties.optimalTilingFeatures;
        std::printf("      format Blt, %s: VkFormat %d has sampled image %u, colour attachment %u, blit source %u, blit destination %u\n",
          t.name, int(format), unsigned((features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0u),
          unsigned((features & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0u),
          unsigned((features & VK_FORMAT_FEATURE_BLIT_SRC_BIT) != 0u),
          unsigned((features & VK_FORMAT_FEATURE_BLIT_DST_BIT) != 0u));
        drawable = drawable && (features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
          && (features & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT);
      }

      if (!drawable)
        std::printf("      format Blt, %s: this adapter cannot draw into such images, so each Blt through another view is refused\n", t.name);

      Surface sources[4], destinations[4];
      bool created = true;

      for (UINT i = 0u; i < 4u; i++) {
        created = create(sources[i], sourceFormats[i], SourceSize, t.tiling) && created;
        created = create(destinations[i], destinationFormats[i], DestinationSize, t.tiling) && created;
      }

      Check(created, (std::string(t.name) + ": format Blt surfaces, each with a staging texture and a render target view").c_str());

      if (created)
        runCases(sources, destinations, t.name, drawable);

      for (Surface* set : { sources, destinations }) {
        for (UINT i = 0u; i < 4u; i++) {
          Surface& s = set[i];
          s.rtv.Reset();
          s.staging.Reset();

          if (s.texture)
            engine->WaitForResourceIdle(s.texture.Get());

          s.texture.Reset();

          if (s.image)
            vk.destroyImage(device, s.image, nullptr);

          if (s.memory)
            vk.freeMemory(device, s.memory, nullptr);
        }
      }
    }
  }

  // ---- a runtime image with the shell's own tiling (ABI 1.2): LINEAR, as the shell allocates surfaces ----
  VkImage linImage = VK_NULL_HANDLE;
  VkDeviceMemory linMemory = VK_NULL_HANDLE;
  {
    Microsoft::WRL::ComPtr<IBc250DxvkDevice2> engine2;

    VkImageCreateInfo linInfo = imageInfo;
    linInfo.tiling = VK_IMAGE_TILING_LINEAR;

    // The shell's own copy of the view format list, in another order, behind another structure: the engine
    // compares formats, not pointers or order
    std::vector<VkFormat> shellFormats;

    if (formatList)
      shellFormats.assign(formatList->pViewFormats, formatList->pViewFormats + formatList->viewFormatCount);

    std::reverse(shellFormats.begin(), shellFormats.end());

    VkImageFormatListCreateInfo shellList = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO };
    shellList.viewFormatCount = uint32_t(shellFormats.size());
    shellList.pViewFormats    = shellFormats.data();

    VkExternalMemoryImageCreateInfo external = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO };
    external.pNext = &shellList;
    linInfo.pNext = &external;

    VkImageFormatProperties linProps = { };
    bool linSupported = vk.getPhysicalDeviceImageFormatProperties(physDev, linInfo.format, linInfo.imageType,
      linInfo.tiling, linInfo.usage, linInfo.flags, &linProps) == VK_SUCCESS;

    if (!CheckHr(engine->QueryInterface(IID_PPV_ARGS(&engine2)), "QueryInterface IBc250DxvkDevice2")) {
      // An older engine: nothing below applies
    } else if (!linSupported) {
      std::printf("      LINEAR render target image not supported on this adapter: ABI 1.2 checks skipped\n");
    } else {
      VkMemoryRequirements linReq = { };
      bool ok = vk.createImage(device, &linInfo, nullptr, &linImage) == VK_SUCCESS;

      if (ok) {
        vk.getImageMemoryRequirements(device, linImage, &linReq);

        uint32_t linType = ~0u;

        for (uint32_t i = 0u; i < memProps.memoryTypeCount && linType == ~0u; i++) {
          if ((linReq.memoryTypeBits & (1u << i))
           && (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            linType = i;
        }

        VkMemoryAllocateInfo linAlloc = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        linAlloc.allocationSize  = linReq.size;
        linAlloc.memoryTypeIndex = linType;

        ok = linType != ~0u
          && vk.allocateMemory(device, &linAlloc, nullptr, &linMemory) == VK_SUCCESS
          && vk.bindImageMemory(device, linImage, linMemory, 0u) == VK_SUCCESS;
      }

      Check(ok, "shell creates and binds a LINEAR image from GetImageCreateInfo, with its own view format list");

      auto rejects = [&] (const VkImageCreateInfo& info, const char* what) {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> none;
        Check(engine2->CreateTexture2DFromImage2(&rtDesc, &info, linImage, &none) == E_INVALIDARG && !none, what);
      };

      VkImageCreateInfo bad = linInfo;
      bad.format = VK_FORMAT_B8G8R8A8_UNORM;
      rejects(bad, "CreateTexture2DFromImage2 rejects another format");

      bad = linInfo;
      bad.extent.width++;
      rejects(bad, "CreateTexture2DFromImage2 rejects another extent");

      bad = linInfo;
      bad.usage &= ~VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
      rejects(bad, "CreateTexture2DFromImage2 rejects a removed usage bit");

      bad = linInfo;
      bad.flags &= ~VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
      rejects(bad, "CreateTexture2DFromImage2 rejects a removed flag");

      if (formatList) {
        bad = linInfo;
        bad.pNext = nullptr;
        rejects(bad, "CreateTexture2DFromImage2 rejects a mutable image without the view format list");
      }

      bad = linInfo;
      bad.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
      rejects(bad, "CreateTexture2DFromImage2 rejects a tiling other than OPTIMAL and LINEAR");

      // The tiling the engine gives the wrapped image, as DXVK's interop interface reports it
      auto engineTiling = [] (ID3D11Texture2D* texture) {
        Microsoft::WRL::ComPtr<DxvkInteropSurface> interop;
        VkImageCreateInfo seen = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };

        if (!texture || FAILED(texture->QueryInterface(IID_PPV_ARGS(&interop)))
         || FAILED(interop->GetVulkanImageInfo(nullptr, nullptr, &seen)))
          return VK_IMAGE_TILING_MAX_ENUM;

        return seen.tiling;
      };

      Microsoft::WRL::ComPtr<ID3D11Texture2D> linTex, assumed;
      Microsoft::WRL::ComPtr<ID3D11RenderTargetView> linRtv;

      if (ok && CheckHr(engine2->CreateTexture2DFromImage2(&rtDesc, &linInfo, linImage, &linTex),
          "CreateTexture2DFromImage2 (LINEAR)")) {
        Check(engineTiling(linTex.Get()) == VK_IMAGE_TILING_LINEAR, "the engine uses the image with LINEAR tiling");

        // Control for the probe above: the 1.0 call takes GetImageCreateInfo's tiling, whatever the image has
        if (SUCCEEDED(engine->CreateTexture2DFromImage(&rtDesc, linImage, &assumed)))
          Check(engineTiling(assumed.Get()) == imageInfo.tiling, "CreateTexture2DFromImage keeps GetImageCreateInfo's tiling (probe control)");

        assumed.Reset();

        // The first draw again, into the LINEAR image
        if (CheckHr(d3d->CreateRenderTargetView(linTex.Get(), &rtvDesc, &linRtv), "CreateRenderTargetView (LINEAR image)")) {
          ID3D11RenderTargetView* linRtvs[] = { linRtv.Get() };
          ctx->ClearRenderTargetView(linRtv.Get(), clear);
          ctx->IASetInputLayout(layout.Get());
          ctx->IASetVertexBuffers(0u, 1u, vbs, &stride, &offset);
          ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
          ctx->VSSetShader(vs.Get(), nullptr, 0u);
          ctx->PSSetShader(ps.Get(), nullptr, 0u);
          ctx->RSSetViewports(1u, &viewport);
          ctx->OMSetRenderTargets(1u, linRtvs, nullptr);
          ctx->Draw(3u, 0u);
          ctx->OMSetRenderTargets(1u, rtvs, nullptr);

          auto readAt = [&] (ID3D11Texture2D* texture, UINT x, UINT y) {
            std::array<int, 4> result = { -1, -1, -1, -1 };
            D3D11_MAPPED_SUBRESOURCE m = { };
            ctx->CopyResource(staging.Get(), texture);

            if (SUCCEEDED(ctx->Map(staging.Get(), 0u, D3D11_MAP_READ, 0u, &m))) {
              const uint8_t* p = static_cast<const uint8_t*>(m.pData) + y * m.RowPitch + x * 4u;
              result = { p[0], p[1], p[2], p[3] };
              ctx->Unmap(staging.Get(), 0u);
            }

            return result;
          };

          ctx->CopyResource(staging.Get(), linTex.Get());
          D3D11_MAPPED_SUBRESOURCE m = { };

          if (CheckHr(ctx->Map(staging.Get(), 0u, D3D11_MAP_READ, 0u, &m), "Map staging (LINEAR image)")) {
            auto at = [&] (UINT x, UINT y) {
              const uint8_t* p = static_cast<const uint8_t*>(m.pData) + y * m.RowPitch + x * 4u;
              return std::array<int, 4>{ p[0], p[1], p[2], p[3] };
            };

            uint32_t linCovered = 0u;

            for (UINT y = 0u; y < H; y++) {
              for (UINT x = 0u; x < W; x++)
                linCovered += similar(at(x, y), cr, cg, cb, 1) ? 0u : 1u;
            }

            auto l0 = at(0u, 0u);
            std::printf("      LINEAR image: (0,0)=%d,%d,%d  covered=%u\n", l0[0], l0[1], l0[2], linCovered);
            Check(similar(at(W - 1u, H - 1u), cr, cg, cb, 1) && l0[0] > 230 && l0[1] < 25
               && linCovered >= 2016u && linCovered <= 2080u,
              "clear and triangle in the LINEAR image as in the first draw");
            ctx->Unmap(staging.Get(), 0u);
          }

          // Blt with the LINEAR image as source, then as destination of a rectangle
          const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
          ctx->ClearRenderTargetView(rtv.Get(), black);

          BC250_DXVK_BLT1 blt1 = { };
          blt1.Destination     = rt.Get();
          blt1.Source          = linTex.Get();
          blt1.SourceRect      = { 0, 0, LONG(W), LONG(H) };
          blt1.DestinationRect = { 0, 0, LONG(W), LONG(H) };
          blt1.Rotation        = DXGI_MODE_ROTATION_IDENTITY;

          if (CheckHr(engine2->Blt1(&blt1), "Blt1 from the LINEAR image")) {
            Check(readAt(rt.Get(), 0u, 0u)[0] > 230 && similar(readAt(rt.Get(), W - 1u, H - 1u), cr, cg, cb, 1),
              "Blt1 copies the LINEAR image's triangle and clear");
          }

          // The lower right quarter of rt holds the clear colour only (x + y >= 64 there)
          ctx->ClearRenderTargetView(linRtv.Get(), black);
          blt1.Destination     = linTex.Get();
          blt1.Source          = rt.Get();
          blt1.SourceRect      = { LONG(W / 2u), LONG(H / 2u), LONG(W), LONG(H) };
          blt1.DestinationRect = { 0, 0, LONG(W / 2u), LONG(H / 2u) };

          if (CheckHr(engine2->Blt1(&blt1), "Blt1 into a rectangle of the LINEAR image")) {
            Check(similar(readAt(linTex.Get(), 10u, 10u), cr, cg, cb, 1)
               && similar(readAt(linTex.Get(), 40u, 40u), 0, 0, 0, 0),
              "Blt1 writes its rectangle of the LINEAR image and nothing else");
          }
        }

        CheckHr(engine->WaitForResourceIdle(linTex.Get()), "WaitForResourceIdle (LINEAR image)");

        // DEFAULT + CPUAccessFlags + ROW_MAJOR wrapped over a LINEAR VkImage via MAP_MODE_BUFFER:
        // verify CreateTexture2DFromImage2 + Map(WRITE)/Unmap + Map(READ)/Unmap round-trip.
        {
          D3D11_TEXTURE2D_DESC1 cpuLinDesc = rtDesc;
          cpuLinDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
          cpuLinDesc.TextureLayout  = D3D11_TEXTURE_LAYOUT_ROW_MAJOR;
          Microsoft::WRL::ComPtr<ID3D11Texture2D> cpuLinTex;
          if (CheckHr(engine2->CreateTexture2DFromImage2(&cpuLinDesc, &linInfo, linImage, &cpuLinTex),
              "CreateTexture2DFromImage2 (LINEAR DEFAULT + CPUAccessFlags + ROW_MAJOR)")) {
            D3D11_MAPPED_SUBRESOURCE mapped = { };
            if (CheckHr(ctx->Map(cpuLinTex.Get(), 0u, D3D11_MAP_WRITE, 0u, &mapped),
                "Map WRITE on wrapped DEFAULT + CPUAccessFlags + ROW_MAJOR texture")) {
              uint8_t* p = static_cast<uint8_t*>(mapped.pData);
              p[0] = 0x12u; p[1] = 0x34u; p[2] = 0x56u; p[3] = 0x78u;
              ctx->Unmap(cpuLinTex.Get(), 0u);
            }
            mapped = { };
            if (CheckHr(ctx->Map(cpuLinTex.Get(), 0u, D3D11_MAP_READ, 0u, &mapped),
                "Map READ on wrapped DEFAULT + CPUAccessFlags + ROW_MAJOR texture")) {
              const uint8_t* p = static_cast<const uint8_t*>(mapped.pData);
              Check(p[0] == 0x12u && p[1] == 0x34u && p[2] == 0x56u && p[3] == 0x78u,
                "wrapped DEFAULT + CPUAccessFlags + ROW_MAJOR preserves CPU Map/Unmap bytes");
              ctx->Unmap(cpuLinTex.Get(), 0u);
            }
            CheckHr(engine->WaitForResourceIdle(cpuLinTex.Get()), "WaitForResourceIdle (LINEAR CPU-accessible image)");
          }
        }
      }
    }
  }

  // ---- a shared buffer on a shell-owned VkBuffer (ABI 1.9) ----
  // The shell's part of E5 for a buffer: one memory, a VkBuffer of the creator and a second VkBuffer of an opener
  // on the same memory, each wrapped as its own D3D11 buffer.
  VkBuffer sharedBuffer = VK_NULL_HANDLE;
  VkBuffer openedBuffer = VK_NULL_HANDLE;
  VkDeviceMemory sharedMemory = VK_NULL_HANDLE;
  {
    Microsoft::WRL::ComPtr<IBc250DxvkDevice7> engine7;

    if (CheckHr(engine->QueryInterface(IID_PPV_ARGS(&engine7)), "QueryInterface IBc250DxvkDevice7")) {
      constexpr UINT Words = 64u;

      D3D11_BUFFER_DESC sharedDesc = { };
      sharedDesc.ByteWidth           = Words * sizeof(uint32_t);
      sharedDesc.Usage               = D3D11_USAGE_DEFAULT;
      sharedDesc.BindFlags           = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
      sharedDesc.MiscFlags           = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
      sharedDesc.StructureByteStride = 16u;

      auto refusesDesc = [&] (const D3D11_BUFFER_DESC& desc, const char* what) {
        VkBufferCreateInfo none = { };
        Check(engine7->GetBufferCreateInfo(&desc, &none) == E_INVALIDARG, what);
      };

      D3D11_BUFFER_DESC badDesc = sharedDesc;
      badDesc.Usage          = D3D11_USAGE_DYNAMIC;
      badDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
      badDesc.BindFlags      = D3D11_BIND_SHADER_RESOURCE;
      refusesDesc(badDesc, "GetBufferCreateInfo refuses a DYNAMIC buffer");

      badDesc = sharedDesc;
      badDesc.Usage          = D3D11_USAGE_STAGING;
      badDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      badDesc.BindFlags      = 0u;
      refusesDesc(badDesc, "GetBufferCreateInfo refuses a STAGING buffer");

      badDesc = sharedDesc;
      badDesc.ByteWidth = 0u;
      refusesDesc(badDesc, "GetBufferCreateInfo refuses ByteWidth 0");

      badDesc = sharedDesc;
      badDesc.MiscFlags |= D3D11_RESOURCE_MISC_TILED;
      refusesDesc(badDesc, "GetBufferCreateInfo refuses a TILED buffer");

      badDesc = sharedDesc;
      badDesc.StructureByteStride = 3u;
      refusesDesc(badDesc, "GetBufferCreateInfo refuses a description CreateBuffer refuses (stride 3)");

      VkBufferCreateInfo bufInfo = { };
      bool ok = CheckHr(engine7->GetBufferCreateInfo(&sharedDesc, &bufInfo), "GetBufferCreateInfo (shared structured buffer)");

      D3D11_BUFFER_DESC plainDesc = sharedDesc;
      plainDesc.MiscFlags &= ~D3D11_RESOURCE_MISC_SHARED;
      VkBufferCreateInfo plainInfo = { };

      if (ok) {
        Check(bufInfo.sType == VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO && !bufInfo.pNext
           && bufInfo.size >= sharedDesc.ByteWidth && bufInfo.sharingMode == VK_SHARING_MODE_EXCLUSIVE
           && (bufInfo.usage & VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)
           && (bufInfo.usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT),
          "GetBufferCreateInfo gives size, EXCLUSIVE sharing, storage and device address usage");

        Check(SUCCEEDED(engine7->GetBufferCreateInfo(&plainDesc, &plainInfo))
           && plainInfo.size == bufInfo.size && plainInfo.usage == bufInfo.usage && plainInfo.flags == bufInfo.flags,
          "GetBufferCreateInfo ignores the SHARED flag");
      }

      // The shell's buffers: the import structure in pNext, as for runtime memory
      VkExternalMemoryBufferCreateInfo bufExternal = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO };
      VkBufferCreateInfo shellInfo = bufInfo;
      shellInfo.pNext = &bufExternal;
      shellInfo.usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;

      VkMemoryRequirements bufReq = { };

      if (ok) {
        ok = vk.createBuffer(device, &shellInfo, nullptr, &sharedBuffer) == VK_SUCCESS
          && vk.createBuffer(device, &shellInfo, nullptr, &openedBuffer) == VK_SUCCESS;
      }

      if (ok) {
        vk.getBufferMemoryRequirements(device, sharedBuffer, &bufReq);

        uint32_t bufType = ~0u;

        for (uint32_t i = 0u; i < memProps.memoryTypeCount && bufType == ~0u; i++) {
          if ((bufReq.memoryTypeBits & (1u << i))
           && (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            bufType = i;
        }

        VkMemoryAllocateFlagsInfo bufFlags = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO };
        bufFlags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;

        VkMemoryAllocateInfo bufAlloc = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        bufAlloc.pNext           = &bufFlags;
        bufAlloc.allocationSize  = bufReq.size;
        bufAlloc.memoryTypeIndex = bufType;

        ok = bufType != ~0u
          && vk.allocateMemory(device, &bufAlloc, nullptr, &sharedMemory) == VK_SUCCESS
          && vk.bindBufferMemory(device, sharedBuffer, sharedMemory, 0u) == VK_SUCCESS
          && vk.bindBufferMemory(device, openedBuffer, sharedMemory, 0u) == VK_SUCCESS;
      }

      Check(ok, "shell creates two buffers from GetBufferCreateInfo and binds both to one device address memory");

      if (ok) {
        auto rejects = [&] (const VkBufferCreateInfo& info, const char* what) {
          Microsoft::WRL::ComPtr<ID3D11Buffer> none;
          Check(engine7->CreateBufferFromVkBuffer(&sharedDesc, &info, sharedBuffer, &none) == E_INVALIDARG && !none, what);
        };

        VkBufferCreateInfo bad = shellInfo;
        bad.size += 256u;
        rejects(bad, "CreateBufferFromVkBuffer rejects another size");

        bad = shellInfo;
        bad.usage &= ~VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        rejects(bad, "CreateBufferFromVkBuffer rejects a removed usage bit");

        bad = shellInfo;
        bad.flags |= VK_BUFFER_CREATE_SPARSE_BINDING_BIT;
        rejects(bad, "CreateBufferFromVkBuffer rejects another flag");

        bad = shellInfo;
        bad.sharingMode = VK_SHARING_MODE_CONCURRENT;
        rejects(bad, "CreateBufferFromVkBuffer rejects another sharing mode");

        VkBufferUsageFlags2CreateInfoKHR usage2 = { VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO_KHR };
        bad = shellInfo;
        bad.pNext = &usage2;
        rejects(bad, "CreateBufferFromVkBuffer rejects an unknown structure in pNext");

        Microsoft::WRL::ComPtr<ID3D11Buffer> none;
        Check(engine7->CreateBufferFromVkBuffer(&sharedDesc, &shellInfo, VK_NULL_HANDLE, &none) == E_INVALIDARG && !none,
          "CreateBufferFromVkBuffer rejects a null VkBuffer");

        Microsoft::WRL::ComPtr<ID3D11Buffer> creator, opener, readBack;

        D3D11_BUFFER_DESC readDesc = { sharedDesc.ByteWidth, D3D11_USAGE_STAGING, 0u, D3D11_CPU_ACCESS_READ };

        // The first word of the memory before the wrap: the engine must not write it at creation
        if (CheckHr(engine7->CreateBufferFromVkBuffer(&sharedDesc, &shellInfo, sharedBuffer, &creator),
              "CreateBufferFromVkBuffer (creator)")
         && CheckHr(engine7->CreateBufferFromVkBuffer(&sharedDesc, &shellInfo, openedBuffer, &opener),
              "CreateBufferFromVkBuffer (opener, second VkBuffer on the same memory)")
         && CheckHr(d3d->CreateBuffer(&readDesc, nullptr, &readBack), "CreateBuffer (staging read back)")) {
          D3D11_BUFFER_DESC seen = { };
          creator->GetDesc(&seen);
          Check(seen.ByteWidth == sharedDesc.ByteWidth && seen.BindFlags == sharedDesc.BindFlags
             && seen.StructureByteStride == sharedDesc.StructureByteStride
             && (seen.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED),
            "the wrapped buffer has the description");

          auto readWords = [&] (ID3D11Buffer* src, std::array<uint32_t, Words>& words) {
            ctx->CopyResource(readBack.Get(), src);
            D3D11_MAPPED_SUBRESOURCE m = { };

            if (FAILED(ctx->Map(readBack.Get(), 0u, D3D11_MAP_READ, 0u, &m)))
              return false;

            std::memcpy(words.data(), m.pData, sizeof(words));
            ctx->Unmap(readBack.Get(), 0u);
            return true;
          };

          auto pattern = [] (uint32_t seed, uint32_t i) { return 0x9e3779b9u * (i + 1u) ^ seed; };
          std::array<uint32_t, Words> data = { }, words = { };

          for (uint32_t i = 0u; i < Words; i++)
            data[i] = pattern(0x5eed0001u, i);

          // The engine tracks hazards per buffer object, not per memory: two objects on one memory are two devices
          // of an application, which order their work through a flush and a wait (a query or a keyed mutex)
          ctx->UpdateSubresource(creator.Get(), 0u, nullptr, data.data(), 0u, 0u);
          CheckHr(engine->WaitForResourceIdle(creator.Get()), "WaitForResourceIdle (creator after its write)");
          bool same = readWords(opener.Get(), words) && words == data;
          Check(same, "the opener's buffer reads what the creator's buffer wrote (one memory)");

          for (uint32_t i = 0u; i < Words; i++)
            data[i] = pattern(0x5eed0002u, i);

          // A copy into the opener's buffer, read through the creator's
          D3D11_SUBRESOURCE_DATA init = { data.data() };
          D3D11_BUFFER_DESC srcDesc = { sharedDesc.ByteWidth, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE };
          Microsoft::WRL::ComPtr<ID3D11Buffer> src;

          if (CheckHr(d3d->CreateBuffer(&srcDesc, &init, &src), "CreateBuffer (copy source)")) {
            ctx->CopyResource(opener.Get(), src.Get());
            CheckHr(engine->WaitForResourceIdle(opener.Get()), "WaitForResourceIdle (opener after its write)");
            Check(readWords(creator.Get(), words) && words == data,
              "the creator's buffer reads a copy into the opener's buffer");
          }

          // A third wrap on the creator's VkBuffer: no initialization at creation, the content stays
          Microsoft::WRL::ComPtr<ID3D11Buffer> again;

          if (CheckHr(engine7->CreateBufferFromVkBuffer(&sharedDesc, &shellInfo, sharedBuffer, &again),
                "CreateBufferFromVkBuffer (a later open)")) {
            Check(readWords(again.Get(), words) && words == data,
              "CreateBufferFromVkBuffer does not write the buffer at creation");
            CheckHr(engine->WaitForResourceIdle(again.Get()), "WaitForResourceIdle (later open)");
          }

          // Views of the wrapped buffer, as the runtime creates them for SRV and UAV binds
          D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = { };
          srvDesc.Format             = DXGI_FORMAT_UNKNOWN;
          srvDesc.ViewDimension      = D3D11_SRV_DIMENSION_BUFFER;
          srvDesc.Buffer.NumElements = sharedDesc.ByteWidth / sharedDesc.StructureByteStride;

          D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = { };
          uavDesc.Format             = DXGI_FORMAT_UNKNOWN;
          uavDesc.ViewDimension      = D3D11_UAV_DIMENSION_BUFFER;
          uavDesc.Buffer.NumElements = srvDesc.Buffer.NumElements;

          Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> sharedSrv;
          Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> sharedUav;
          CheckHr(d3d->CreateShaderResourceView(opener.Get(), &srvDesc, &sharedSrv), "CreateShaderResourceView (wrapped buffer)");
          CheckHr(d3d->CreateUnorderedAccessView(opener.Get(), &uavDesc, &sharedUav), "CreateUnorderedAccessView (wrapped buffer)");

          // Map of a GPU-only buffer is not possible
          D3D11_MAPPED_SUBRESOURCE m = { };
          Check(FAILED(ctx->Map(creator.Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &m)), "Map of the wrapped buffer fails");
        }

        if (creator)
          CheckHr(engine->WaitForResourceIdle(creator.Get()), "WaitForResourceIdle (creator buffer)");

        if (opener)
          CheckHr(engine->WaitForResourceIdle(opener.Get()), "WaitForResourceIdle (opener buffer)");
      }
    }
  }

  // ---- a LINEAR mip chain array on shell-owned memory (ABI 1.2), as the shell shares one (BD-373) ----
  // The creator's image and an opener's image with the same create info on one memory: every subresource
  // the creator writes reads back through the opener, and GenerateMips works on the LINEAR chain.
  VkImage chainImages[2] = { };
  VkDeviceMemory chainMemory = VK_NULL_HANDLE;
  {
    Microsoft::WRL::ComPtr<IBc250DxvkDevice2> engine2;
    constexpr UINT ChainW = 64u, ChainH = 32u, ChainMips = 4u, ChainLayers = 3u;

    D3D11_TEXTURE2D_DESC1 chainDesc = { };
    chainDesc.Width          = ChainW;
    chainDesc.Height         = ChainH;
    chainDesc.MipLevels      = ChainMips;
    chainDesc.ArraySize      = ChainLayers;
    chainDesc.Format         = DXGI_FORMAT_R8G8B8A8_UNORM;
    chainDesc.SampleDesc     = { 1u, 0u };
    chainDesc.Usage          = D3D11_USAGE_DEFAULT;
    chainDesc.BindFlags      = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    chainDesc.MiscFlags      = D3D11_RESOURCE_MISC_GENERATE_MIPS;

    VkImageCreateInfo chainInfo = { };
    VkImageFormatProperties chainProps = { };
    bool ok = SUCCEEDED(engine->QueryInterface(IID_PPV_ARGS(&engine2)))
      && CheckHr(engine->GetImageCreateInfo(&chainDesc, &chainInfo), "GetImageCreateInfo (mip chain array)");

    if (ok) {
      Check(chainInfo.mipLevels == ChainMips && chainInfo.arrayLayers == ChainLayers,
        "GetImageCreateInfo keeps the mip levels and array layers");
      chainInfo.tiling = VK_IMAGE_TILING_LINEAR;
      ok = vk.getPhysicalDeviceImageFormatProperties(physDev, chainInfo.format, chainInfo.imageType, chainInfo.tiling,
        chainInfo.usage, chainInfo.flags, &chainProps) == VK_SUCCESS
        && chainProps.maxMipLevels >= ChainMips && chainProps.maxArrayLayers >= ChainLayers;

      if (!ok)
        std::printf("      LINEAR mip chain array not supported on this adapter: checks skipped\n");
    }

    VkMemoryRequirements chainReq[2] = { };

    if (ok) {
      ok = vk.createImage(device, &chainInfo, nullptr, &chainImages[0]) == VK_SUCCESS
        && vk.createImage(device, &chainInfo, nullptr, &chainImages[1]) == VK_SUCCESS;

      if (ok) {
        vk.getImageMemoryRequirements(device, chainImages[0], &chainReq[0]);
        vk.getImageMemoryRequirements(device, chainImages[1], &chainReq[1]);

        uint32_t chainType = ~0u;

        for (uint32_t i = 0u; i < memProps.memoryTypeCount && chainType == ~0u; i++) {
          if ((chainReq[0].memoryTypeBits & (1u << i))
           && (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            chainType = i;
        }

        VkMemoryAllocateInfo chainAlloc = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        chainAlloc.allocationSize  = chainReq[0].size;
        chainAlloc.memoryTypeIndex = chainType;

        ok = chainType != ~0u && chainReq[0].size == chainReq[1].size
          && vk.allocateMemory(device, &chainAlloc, nullptr, &chainMemory) == VK_SUCCESS
          && vk.bindImageMemory(device, chainImages[0], chainMemory, 0u) == VK_SUCCESS
          && vk.bindImageMemory(device, chainImages[1], chainMemory, 0u) == VK_SUCCESS;
      }

      Check(ok, "shell creates two LINEAR mip chain arrays with one create info and binds both to one memory");
    }

    Microsoft::WRL::ComPtr<ID3D11Texture2D> creatorTex, openerTex, chainStaging;

    if (ok
     && CheckHr(engine2->CreateTexture2DFromImage2(&chainDesc, &chainInfo, chainImages[0], &creatorTex),
          "CreateTexture2DFromImage2 (LINEAR mip chain array, creator)")
     && CheckHr(engine2->CreateTexture2DFromImage2(&chainDesc, &chainInfo, chainImages[1], &openerTex),
          "CreateTexture2DFromImage2 (LINEAR mip chain array, opener)")) {
      D3D11_TEXTURE2D_DESC stagingDesc = { ChainW, ChainH, ChainMips, ChainLayers, chainDesc.Format, { 1u, 0u },
        D3D11_USAGE_STAGING, 0u, D3D11_CPU_ACCESS_READ, 0u };
      ok = CheckHr(d3d->CreateTexture2D(&stagingDesc, nullptr, &chainStaging), "CreateTexture2D (mip chain staging)");

      auto texel = [] (UINT layer, UINT mip, UINT x, UINT y) {
        return uint32_t(0xff000000u | (layer << 20) | (mip << 16) | ((y & 0xffu) << 8) | (x & 0xffu));
      };

      for (UINT layer = 0u; layer < ChainLayers && ok; layer++) {
        for (UINT mip = 0u; mip < ChainMips; mip++) {
          const UINT w = std::max(1u, ChainW >> mip), h = std::max(1u, ChainH >> mip);
          std::vector<uint32_t> pixels(w * h);

          for (UINT y = 0u; y < h; y++)
            for (UINT x = 0u; x < w; x++)
              pixels[y * w + x] = texel(layer, mip, x, y);

          ctx->UpdateSubresource(creatorTex.Get(), D3D11CalcSubresource(mip, layer, ChainMips), nullptr,
            pixels.data(), w * 4u, 0u);
        }
      }

      CheckHr(engine->WaitForResourceIdle(creatorTex.Get()), "WaitForResourceIdle (mip chain creator)");

      auto readsBack = [&] (ID3D11Texture2D* texture) {
        ctx->CopyResource(chainStaging.Get(), texture);
        uint32_t wrong = 0u;

        for (UINT layer = 0u; layer < ChainLayers; layer++) {
          for (UINT mip = 0u; mip < ChainMips; mip++) {
            const UINT sub = D3D11CalcSubresource(mip, layer, ChainMips);
            const UINT w = std::max(1u, ChainW >> mip), h = std::max(1u, ChainH >> mip);
            D3D11_MAPPED_SUBRESOURCE m = { };

            if (FAILED(ctx->Map(chainStaging.Get(), sub, D3D11_MAP_READ, 0u, &m)))
              return ~0u;

            for (UINT y = 0u; y < h; y++) {
              const uint32_t* row = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(m.pData) + y * m.RowPitch);

              for (UINT x = 0u; x < w; x++)
                wrong += row[x] != texel(layer, mip, x, y) ? 1u : 0u;
            }

            ctx->Unmap(chainStaging.Get(), sub);
          }
        }

        return wrong;
      };

      if (ok) {
        uint32_t creatorWrong = readsBack(creatorTex.Get());
        uint32_t openerWrong = readsBack(openerTex.Get());
        std::printf("      LINEAR mip chain array: %u wrong texels through the creator, %u through the opener\n",
          creatorWrong, openerWrong);
        Check(!creatorWrong, "every subresource of the LINEAR mip chain array reads back through the creator");
        Check(!openerWrong, "every subresource reads back through the opener's image on the same memory");

        // GenerateMips on the opener's object: a uniform mip 0 of layer 1 gives the same colour on every level
        std::vector<uint32_t> flat(ChainW * ChainH, 0xff3060c0u);
        ctx->UpdateSubresource(openerTex.Get(), D3D11CalcSubresource(0u, 1u, ChainMips), nullptr, flat.data(), ChainW * 4u, 0u);

        D3D11_SHADER_RESOURCE_VIEW_DESC chainSrvDesc = { };
        chainSrvDesc.Format                         = chainDesc.Format;
        chainSrvDesc.ViewDimension                  = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        chainSrvDesc.Texture2DArray.MipLevels       = ChainMips;
        chainSrvDesc.Texture2DArray.ArraySize       = ChainLayers;

        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> chainSrv;

        if (CheckHr(d3d->CreateShaderResourceView(openerTex.Get(), &chainSrvDesc, &chainSrv), "CreateShaderResourceView (mip chain)")) {
          ctx->GenerateMips(chainSrv.Get());
          CheckHr(engine->WaitForResourceIdle(openerTex.Get()), "WaitForResourceIdle (mip chain opener)");
          ctx->CopyResource(chainStaging.Get(), creatorTex.Get());

          const UINT last = D3D11CalcSubresource(ChainMips - 1u, 1u, ChainMips);
          D3D11_MAPPED_SUBRESOURCE m = { };

          if (CheckHr(ctx->Map(chainStaging.Get(), last, D3D11_MAP_READ, 0u, &m), "Map (last mip of layer 1)")) {
            const uint8_t* p = static_cast<const uint8_t*>(m.pData);
            std::printf("      GenerateMips on LINEAR: last mip of layer 1 = %u,%u,%u,%u\n", p[0], p[1], p[2], p[3]);
            Check(similar({ int(p[0]), int(p[1]), int(p[2]), int(p[3]) }, 0xc0, 0x60, 0x30, 2),
              "GenerateMips through the opener fills the LINEAR chain, seen by the creator");
            ctx->Unmap(chainStaging.Get(), last);
          }
        }
      }

      CheckHr(engine->WaitForResourceIdle(creatorTex.Get()), "WaitForResourceIdle (mip chain creator, end)");
      CheckHr(engine->WaitForResourceIdle(openerTex.Get()), "WaitForResourceIdle (mip chain opener, end)");
    }
  }

  // ---- BD-561: WaitForResourceIdle flushes deferred clears, discards, and active render passes ----
  // ResolveSharedResourceDXGI (GDI GetDC and KeyedMutex ReleaseSync) calls WaitForResourceIdle before
  // handing a surface to an external writer. A deferred clear or discard must execute and retire before
  // WaitForResourceIdle returns, so it is visible externally and cannot replay later over external writes.
  {
    Microsoft::WRL::ComPtr<IBc250DxvkDevice2> engine2;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> ctx1;

    auto fnMapMemory = reinterpret_cast<PFN_vkMapMemory>(dev("vkMapMemory"));
    auto fnUnmapMemory = reinterpret_cast<PFN_vkUnmapMemory>(dev("vkUnmapMemory"));
    auto fnGetSubresourceLayout = reinterpret_cast<PFN_vkGetImageSubresourceLayout>(dev("vkGetImageSubresourceLayout"));

    VkImage bdImages[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
    VkDeviceMemory bdMemory = VK_NULL_HANDLE;
    bool bdHostMapped = false;
    VkSubresourceLayout bdLayout = { };

    VkImageCreateInfo bdInfo = imageInfo;
    VkImageFormatProperties bdProps = { };
    const bool bdLinear = vk.getPhysicalDeviceImageFormatProperties(physDev, bdInfo.format, bdInfo.imageType,
      VK_IMAGE_TILING_LINEAR, bdInfo.usage, bdInfo.flags, &bdProps) == VK_SUCCESS;
    if (bdLinear)
      bdInfo.tiling = VK_IMAGE_TILING_LINEAR;

    bool ok = SUCCEEDED(engine->QueryInterface(IID_PPV_ARGS(&engine2)))
      && CheckHr(ctx.As(&ctx1), "BD-561: QueryInterface ID3D11DeviceContext1")
      && vk.createImage(device, &bdInfo, nullptr, &bdImages[0]) == VK_SUCCESS
      && vk.createImage(device, &bdInfo, nullptr, &bdImages[1]) == VK_SUCCESS;

    if (ok) {
      VkMemoryRequirements bdReq[2] = { };
      vk.getImageMemoryRequirements(device, bdImages[0], &bdReq[0]);
      vk.getImageMemoryRequirements(device, bdImages[1], &bdReq[1]);

      uint32_t bdType = ~0u;
      if (bdLinear && fnMapMemory && fnUnmapMemory && fnGetSubresourceLayout) {
        const VkMemoryPropertyFlags hostFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        for (uint32_t i = 0u; i < memProps.memoryTypeCount && bdType == ~0u; i++) {
          if ((bdReq[0].memoryTypeBits & (1u << i))
           && (memProps.memoryTypes[i].propertyFlags & hostFlags) == hostFlags) {
            bdType = i;
            bdHostMapped = true;
          }
        }
      }

      if (bdType == ~0u) {
        for (uint32_t i = 0u; i < memProps.memoryTypeCount && bdType == ~0u; i++) {
          if ((bdReq[0].memoryTypeBits & (1u << i))
           && (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            bdType = i;
        }
      }

      VkMemoryAllocateInfo bdAlloc = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
      bdAlloc.allocationSize  = bdReq[0].size;
      bdAlloc.memoryTypeIndex = bdType;

      ok = bdType != ~0u && bdReq[0].size == bdReq[1].size
        && vk.allocateMemory(device, &bdAlloc, nullptr, &bdMemory) == VK_SUCCESS
        && vk.bindImageMemory(device, bdImages[0], bdMemory, 0u) == VK_SUCCESS
        && vk.bindImageMemory(device, bdImages[1], bdMemory, 0u) == VK_SUCCESS;

      if (ok && bdHostMapped) {
        VkImageSubresource sub = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u };
        fnGetSubresourceLayout(device, bdImages[0], &sub, &bdLayout);
      }
    }

    Check(ok, "BD-561: shell creates two images bound to one memory for shared-surface sync");

    Microsoft::WRL::ComPtr<ID3D11Texture2D> texA, texB;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtvA;

    if (ok
     && CheckHr(engine2->CreateTexture2DFromImage2(&rtDesc, &bdInfo, bdImages[0], &texA),
          "BD-561: CreateTexture2DFromImage2 (creator)")
     && CheckHr(engine2->CreateTexture2DFromImage2(&rtDesc, &bdInfo, bdImages[1], &texB),
          "BD-561: CreateTexture2DFromImage2 (external alias)")
     && CheckHr(d3d->CreateRenderTargetView(texA.Get(), &rtvDesc, &rtvA),
          "BD-561: CreateRenderTargetView (creator)")) {
      auto readPixel = [&] (ID3D11Texture2D* tex, UINT x, UINT y) {
        std::array<int, 4> px = { -1, -1, -1, -1 };
        ctx->CopyResource(staging.Get(), tex);
        D3D11_MAPPED_SUBRESOURCE m = { };
        if (SUCCEEDED(ctx->Map(staging.Get(), 0u, D3D11_MAP_READ, 0u, &m))) {
          const uint8_t* p = static_cast<const uint8_t*>(m.pData) + y * m.RowPitch + x * 4u;
          px = { p[0], p[1], p[2], p[3] };
          ctx->Unmap(staging.Get(), 0u);
        }
        return px;
      };

      auto readExternalPixel = [&] (UINT x, UINT y) {
        if (bdHostMapped) {
          std::array<int, 4> px = { -1, -1, -1, -1 };
          void* mapped = nullptr;
          if (fnMapMemory(device, bdMemory, 0u, VK_WHOLE_SIZE, 0u, &mapped) == VK_SUCCESS) {
            const uint8_t* p = static_cast<const uint8_t*>(mapped) + bdLayout.offset + y * bdLayout.rowPitch + x * 4u;
            px = { p[0], p[1], p[2], p[3] };
            fnUnmapMemory(device, bdMemory);
          }
          return px;
        }
        return readPixel(texB.Get(), x, y);
      };

      auto writeExternalSolid = [&] (uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        if (bdHostMapped) {
          void* mapped = nullptr;
          const bool mappedOk = fnMapMemory(device, bdMemory, 0u, VK_WHOLE_SIZE, 0u, &mapped) == VK_SUCCESS;
          Check(mappedOk, "BD-561: vkMapMemory external CPU write");
          if (mappedOk) {
            uint8_t* base = static_cast<uint8_t*>(mapped) + bdLayout.offset;
            for (UINT y = 0u; y < H; y++) {
              uint8_t* row = base + y * bdLayout.rowPitch;
              for (UINT x = 0u; x < W; x++) {
                row[x * 4u + 0u] = r;
                row[x * 4u + 1u] = g;
                row[x * 4u + 2u] = b;
                row[x * 4u + 3u] = a;
              }
            }
            fnUnmapMemory(device, bdMemory);
          }
          return;
        }
        const uint32_t color = uint32_t(r) | (uint32_t(g) << 8) | (uint32_t(b) << 16) | (uint32_t(a) << 24);
        std::vector<uint32_t> pixels(W * H, color);
        ctx->UpdateSubresource(texB.Get(), 0u, nullptr, pixels.data(), W * 4u, 0u);
        CheckHr(engine->WaitForResourceIdle(texB.Get()), "BD-561: WaitForResourceIdle after solid write");
      };

      const float red[4]     = { 1.0f, 0.0f, 0.0f, 1.0f };
      const float yellow[4]  = { 1.0f, 1.0f, 0.0f, 1.0f };
      const float magenta[4] = { 1.0f, 0.0f, 1.0f, 1.0f };

      // Case 1: Deferred clear -> WaitForResourceIdle -> direct external read and direct external write (GDI GetDC)
      {
        const uint32_t blueColor = 0xffff0000u;
        std::vector<uint32_t> bluePixels(W * H, blueColor);
        ctx->UpdateSubresource(texA.Get(), 0u, nullptr, bluePixels.data(), W * 4u, 0u);
        CheckHr(engine->WaitForResourceIdle(texA.Get()), "BD-561: WaitForResourceIdle after blue init");
      }
      ctx->ClearRenderTargetView(rtvA.Get(), red);
      CheckHr(engine->WaitForResourceIdle(texA.Get()), "BD-561: WaitForResourceIdle after deferred ClearRenderTargetView");
      Check(engine->IsResourceBusy(texA.Get(), 0u) == S_OK, "BD-561: resource is idle after WaitForResourceIdle");

      auto afterClear = readExternalPixel(0u, 0u);
      std::printf("      BD-561 case 1a (external read after deferred clear, hostMapped=%d): (%d,%d,%d)\n",
        int(bdHostMapped), afterClear[0], afterClear[1], afterClear[2]);
      Check(similar(afterClear, 255, 0, 0, 2),
        "BD-561: deferred clear is flushed and visible externally after WaitForResourceIdle");

      // External writer draws green directly to memory (no D3D11 Flush in between);
      // subsequent D3D11 read through creator must NOT replay the stale red clear over green.
      writeExternalSolid(0u, 255u, 0u, 255u);
      auto afterExtWrite = readPixel(texA.Get(), 0u, 0u);
      std::printf("      BD-561 case 1b (creator read after external green write): (%d,%d,%d)\n",
        afterExtWrite[0], afterExtWrite[1], afterExtWrite[2]);
      Check(similar(afterExtWrite, 0, 255, 0, 2),
        "BD-561: external write after WaitForResourceIdle is not overwritten by stale deferred clear");

      // Case 2: Deferred discard -> WaitForResourceIdle -> external write -> partial draw preserves external pixels
      ctx1->DiscardView(rtvA.Get());
      CheckHr(engine->WaitForResourceIdle(texA.Get()), "BD-561: WaitForResourceIdle after deferred DiscardView");
      Check(engine->IsResourceBusy(texA.Get(), 0u) == S_OK, "BD-561: resource is idle after deferred DiscardView wait");

      writeExternalSolid(0u, 255u, 0u, 255u);
      ID3D11RenderTargetView* bdRtvs[] = { rtvA.Get() };
      ctx->IASetInputLayout(layout.Get());
      ctx->IASetVertexBuffers(0u, 1u, vbs, &stride, &offset);
      ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      ctx->VSSetShader(vs.Get(), nullptr, 0u);
      ctx->PSSetShader(ps.Get(), nullptr, 0u);
      ctx->RSSetViewports(1u, &viewport);
      ctx->OMSetRenderTargets(1u, bdRtvs, nullptr);
      ctx->Draw(3u, 0u);
      ctx->OMSetRenderTargets(1u, rtvs, nullptr);

      auto afterDiscardDrawCorner = readPixel(texA.Get(), W - 1u, H - 1u);
      auto afterDiscardDrawTri    = readPixel(texA.Get(), 0u, 0u);
      std::printf("      BD-561 case 2 (after discard + wait + green + draw): tri=(%d,%d,%d) corner=(%d,%d,%d)\n",
        afterDiscardDrawTri[0], afterDiscardDrawTri[1], afterDiscardDrawTri[2],
        afterDiscardDrawCorner[0], afterDiscardDrawCorner[1], afterDiscardDrawCorner[2]);
      Check(similar(afterDiscardDrawCorner, 0, 255, 0, 2) && afterDiscardDrawTri[0] > 230,
        "BD-561: deferred discard retired by WaitForResourceIdle does not wipe later external writes");

      // Case 3: Active render pass + deferred clear -> WaitForResourceIdle -> external read and write
      ctx->OMSetRenderTargets(1u, bdRtvs, nullptr);
      ctx->Draw(3u, 0u);
      ctx->ClearRenderTargetView(rtvA.Get(), yellow);
      CheckHr(engine->WaitForResourceIdle(texA.Get()), "BD-561: WaitForResourceIdle with active pass + deferred clear");
      Check(engine->IsResourceBusy(texA.Get(), 0u) == S_OK, "BD-561: resource idle after active pass + deferred clear wait");
      ctx->OMSetRenderTargets(1u, rtvs, nullptr);

      auto afterActivePassTri    = readExternalPixel(0u, 0u);
      auto afterActivePassCorner = readExternalPixel(W - 1u, H - 1u);
      std::printf("      BD-561 case 3a (active pass + yellow clear): (0,0)=(%d,%d,%d) corner=(%d,%d,%d)\n",
        afterActivePassTri[0], afterActivePassTri[1], afterActivePassTri[2],
        afterActivePassCorner[0], afterActivePassCorner[1], afterActivePassCorner[2]);
      Check(similar(afterActivePassTri, 255, 255, 0, 2) && similar(afterActivePassCorner, 255, 255, 0, 2),
        "BD-561: active render pass ends cleanly and deferred clear executes before WaitForResourceIdle returns");

      writeExternalSolid(0u, 255u, 255u, 255u);
      auto afterActiveExt = readPixel(texA.Get(), 0u, 0u);
      Check(similar(afterActiveExt, 0, 255, 255, 2),
        "BD-561: external cyan write after active-pass WaitForResourceIdle is preserved");

      // Case 4: Already-idle resource with an unrelated deferred clear pending on rt
      ctx->ClearRenderTargetView(rtv.Get(), magenta);
      CheckHr(engine->WaitForResourceIdle(texA.Get()), "BD-561: WaitForResourceIdle on already-idle resource");
      Check(engine->IsResourceBusy(texA.Get(), 0u) == S_OK, "BD-561: already-idle resource remains idle");
      Check(similar(readPixel(texA.Get(), 0u, 0u), 0, 255, 255, 2),
        "BD-561: already-idle resource contents unchanged");
      Check(similar(readPixel(rt.Get(), 0u, 0u), 255, 0, 255, 2),
        "BD-561: unrelated deferred clear on rt remains intact");

      // Case 5: Engine-private (non-shared) render target with active pass + deferred clear
      D3D11_TEXTURE2D_DESC privDesc = { W, H, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, { 1u, 0u },
        D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0u, 0u };
      Microsoft::WRL::ComPtr<ID3D11Texture2D> privTex;
      Microsoft::WRL::ComPtr<ID3D11RenderTargetView> privRtv;
      if (CheckHr(d3d->CreateTexture2D(&privDesc, nullptr, &privTex), "BD-561: CreateTexture2D (non-shared RT)")
       && CheckHr(d3d->CreateRenderTargetView(privTex.Get(), &rtvDesc, &privRtv), "BD-561: CreateRenderTargetView (non-shared RT)")) {
        ID3D11RenderTargetView* privRtvs[] = { privRtv.Get() };
        ctx->OMSetRenderTargets(1u, privRtvs, nullptr);
        ctx->Draw(3u, 0u);
        ctx->ClearRenderTargetView(privRtv.Get(), magenta);
        CheckHr(engine->WaitForResourceIdle(privTex.Get()), "BD-561: WaitForResourceIdle on non-shared RT");
        Check(engine->IsResourceBusy(privTex.Get(), 0u) == S_OK, "BD-561: non-shared RT is idle after WaitForResourceIdle");
        ctx->OMSetRenderTargets(1u, rtvs, nullptr);
        Check(similar(readPixel(privTex.Get(), 0u, 0u), 255, 0, 255, 2),
          "BD-561: non-shared RT active pass + deferred clear produces magenta");
      }

      rtvA.Reset();
      CheckHr(engine->WaitForResourceIdle(texA.Get()), "BD-561: WaitForResourceIdle (creator, cleanup)");
      CheckHr(engine->WaitForResourceIdle(texB.Get()), "BD-561: WaitForResourceIdle (alias, cleanup)");
      texA.Reset();
      texB.Reset();
    }

    for (VkImage bdImage : bdImages) {
      if (bdImage)
        vk.destroyImage(device, bdImage, nullptr);
    }
    if (bdMemory)
      vk.freeMemory(device, bdMemory, nullptr);
  }

  // ---- WDDM 2.0 TextureLayout validation & MapOnDefault / STAGING / DYNAMIC ROW_MAJOR (c9edf01d, caa1894d) ----
  {
    Microsoft::WRL::ComPtr<ID3D11Device3> d3d3;
    if (CheckHr(d3d.As(&d3d3), "TextureLayout: QueryInterface ID3D11Device3")) {
      auto make2d = [] (UINT w, UINT h, UINT mips, UINT arr, DXGI_FORMAT fmt, UINT samples,
                        D3D11_USAGE usage, UINT bind, UINT cpu, UINT misc, D3D11_TEXTURE_LAYOUT layout) {
        D3D11_TEXTURE2D_DESC1 d = { };
        d.Width = w; d.Height = h; d.MipLevels = mips; d.ArraySize = arr;
        d.Format = fmt; d.SampleDesc = { samples, 0u };
        d.Usage = usage; d.BindFlags = bind; d.CPUAccessFlags = cpu; d.MiscFlags = misc;
        d.TextureLayout = layout;
        return d;
      };
      auto make3d = [] (UINT w, UINT h, UINT depth, UINT mips, DXGI_FORMAT fmt,
                        D3D11_USAGE usage, UINT bind, UINT cpu, UINT misc, D3D11_TEXTURE_LAYOUT layout) {
        D3D11_TEXTURE3D_DESC1 d = { };
        d.Width = w; d.Height = h; d.Depth = depth; d.MipLevels = mips;
        d.Format = fmt;
        d.Usage = usage; d.BindFlags = bind; d.CPUAccessFlags = cpu; d.MiscFlags = misc;
        d.TextureLayout = layout;
        return d;
      };

      // 1. 2D STAGING + ROW_MAJOR (multi-mip, multi-array, RGBA8, depth/stencil, NV12, P010, YUY2)
      {
        auto d = make2d(16u, 16u, 3u, 2u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u,
          D3D11_USAGE_STAGING, 0u, D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, 0u, D3D11_TEXTURE_LAYOUT_ROW_MAJOR);
        Check(d3d3->CreateTexture2D1(&d, nullptr, nullptr) == S_FALSE,
          "TextureLayout: 2D STAGING + ROW_MAJOR m3 a2 probe returns S_FALSE");
        Microsoft::WRL::ComPtr<ID3D11Texture2D1> tex;
        if (CheckHr(d3d3->CreateTexture2D1(&d, nullptr, &tex),
            "TextureLayout: 2D STAGING + ROW_MAJOR m3 a2 RGBA8")) {
          D3D11_MAPPED_SUBRESOURCE m = { };
          if (CheckHr(ctx->Map(tex.Get(), 5u, D3D11_MAP_WRITE, 0u, &m), "TextureLayout: Map WRITE 2D STAGING ROW_MAJOR sub5")) {
            auto* p = static_cast<uint8_t*>(m.pData);
            p[0] = 0xAAu; p[1] = 0xBBu; p[2] = 0xCCu; p[3] = 0xDDu;
            ctx->Unmap(tex.Get(), 5u);
          }
          m = { };
          if (CheckHr(ctx->Map(tex.Get(), 5u, D3D11_MAP_READ, 0u, &m), "TextureLayout: Map READ 2D STAGING ROW_MAJOR sub5")) {
            const auto* p = static_cast<const uint8_t*>(m.pData);
            Check(p[0] == 0xAAu && p[1] == 0xBBu && p[2] == 0xCCu && p[3] == 0xDDu,
              "TextureLayout: 2D STAGING ROW_MAJOR sub5 round-trip preserves bytes");
            ctx->Unmap(tex.Get(), 5u);
          }
        }

        const DXGI_FORMAT stagingDsFormats[] = {
          DXGI_FORMAT_D16_UNORM,
          DXGI_FORMAT_D24_UNORM_S8_UINT,
          DXGI_FORMAT_D32_FLOAT,
          DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
        };
        for (DXGI_FORMAT fmt : stagingDsFormats) {
          auto ds = make2d(16u, 16u, 2u, 2u, fmt, 1u,
            D3D11_USAGE_STAGING, 0u, D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, 0u, D3D11_TEXTURE_LAYOUT_ROW_MAJOR);
          Microsoft::WRL::ComPtr<ID3D11Texture2D1> dsTex;
          if (CheckHr(d3d3->CreateTexture2D1(&ds, nullptr, &dsTex), "TextureLayout: 2D STAGING + ROW_MAJOR depth/stencil")) {
            D3D11_MAPPED_SUBRESOURCE m = { };
            if (CheckHr(ctx->Map(dsTex.Get(), 0u, D3D11_MAP_WRITE, 0u, &m), "TextureLayout: Map WRITE 2D STAGING ROW_MAJOR DS")) {
              static_cast<uint8_t*>(m.pData)[0] = 0x5Au;
              ctx->Unmap(dsTex.Get(), 0u);
            }
            if (CheckHr(ctx->Map(dsTex.Get(), 0u, D3D11_MAP_READ, 0u, &m), "TextureLayout: Map READ 2D STAGING ROW_MAJOR DS")) {
              Check(static_cast<const uint8_t*>(m.pData)[0] == 0x5Au,
                "TextureLayout: 2D STAGING ROW_MAJOR DS round-trip preserves byte");
              ctx->Unmap(dsTex.Get(), 0u);
            }
          }
        }

        struct VideoStagingCase { DXGI_FORMAT fmt; UINT arr; const char* name; };
        const VideoStagingCase videoCases[] = {
          { DXGI_FORMAT_NV12, 2u, "NV12" },
          { DXGI_FORMAT_P010, 2u, "P010" },
          { DXGI_FORMAT_YUY2, 1u, "YUY2" },
        };
        for (const auto& vc : videoCases) {
          UINT fmtSupport = 0u;
          if (FAILED(d3d->CheckFormatSupport(vc.fmt, &fmtSupport)) || !(fmtSupport & D3D11_FORMAT_SUPPORT_TEXTURE2D))
            continue;
          auto vd = make2d(16u, 16u, 1u, vc.arr, vc.fmt, 1u,
            D3D11_USAGE_STAGING, 0u, D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, 0u, D3D11_TEXTURE_LAYOUT_ROW_MAJOR);
          Microsoft::WRL::ComPtr<ID3D11Texture2D1> vTex;
          if (CheckHr(d3d3->CreateTexture2D1(&vd, nullptr, &vTex), "TextureLayout: 2D STAGING + ROW_MAJOR video format")) {
            D3D11_MAPPED_SUBRESOURCE m = { };
            if (CheckHr(ctx->Map(vTex.Get(), 0u, D3D11_MAP_WRITE, 0u, &m), "TextureLayout: Map WRITE 2D STAGING ROW_MAJOR video")) {
              static_cast<uint8_t*>(m.pData)[0] = 0x7Eu;
              ctx->Unmap(vTex.Get(), 0u);
            }
            if (CheckHr(ctx->Map(vTex.Get(), 0u, D3D11_MAP_READ, 0u, &m), "TextureLayout: Map READ 2D STAGING ROW_MAJOR video")) {
              Check(static_cast<const uint8_t*>(m.pData)[0] == 0x7Eu,
                "TextureLayout: 2D STAGING ROW_MAJOR video round-trip preserves byte");
              ctx->Unmap(vTex.Get(), 0u);
            }
          }
        }
      }

      // 2. 2D & 3D STAGING + 64K_STANDARD_SWIZZLE (Windows d3d11.dll ignores TextureLayout on STAGING)
      {
        auto s2 = make2d(16u, 16u, 2u, 2u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u,
          D3D11_USAGE_STAGING, 0u, D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, 0u, D3D11_TEXTURE_LAYOUT_64K_STANDARD_SWIZZLE);
        Microsoft::WRL::ComPtr<ID3D11Texture2D1> t2;
        CheckHr(d3d3->CreateTexture2D1(&s2, nullptr, &t2), "TextureLayout: 2D STAGING + 64K_STANDARD_SWIZZLE admitted");

        auto s3 = make3d(8u, 8u, 4u, 2u, DXGI_FORMAT_R8G8B8A8_UNORM,
          D3D11_USAGE_STAGING, 0u, D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, 0u, D3D11_TEXTURE_LAYOUT_64K_STANDARD_SWIZZLE);
        Microsoft::WRL::ComPtr<ID3D11Texture3D1> t3;
        CheckHr(d3d3->CreateTexture3D1(&s3, nullptr, &t3), "TextureLayout: 3D STAGING + 64K_STANDARD_SWIZZLE admitted");
      }

      // 3. 3D STAGING + ROW_MAJOR (multi-mip)
      {
        auto s3 = make3d(8u, 8u, 4u, 2u, DXGI_FORMAT_R8G8B8A8_UNORM,
          D3D11_USAGE_STAGING, 0u, D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, 0u, D3D11_TEXTURE_LAYOUT_ROW_MAJOR);
        Microsoft::WRL::ComPtr<ID3D11Texture3D1> t3;
        if (CheckHr(d3d3->CreateTexture3D1(&s3, nullptr, &t3), "TextureLayout: 3D STAGING + ROW_MAJOR m2")) {
          D3D11_MAPPED_SUBRESOURCE m = { };
          if (CheckHr(ctx->Map(t3.Get(), 0u, D3D11_MAP_WRITE, 0u, &m), "TextureLayout: Map WRITE 3D STAGING ROW_MAJOR")) {
            auto* slice3 = static_cast<uint8_t*>(m.pData) + 3u * m.DepthPitch;
            slice3[0] = 0x31u; slice3[1] = 0x41u; slice3[2] = 0x59u; slice3[3] = 0x26u;
            ctx->Unmap(t3.Get(), 0u);
          }
          m = { };
          if (CheckHr(ctx->Map(t3.Get(), 0u, D3D11_MAP_READ, 0u, &m), "TextureLayout: Map READ 3D STAGING ROW_MAJOR")) {
            const auto* slice3 = static_cast<const uint8_t*>(m.pData) + 3u * m.DepthPitch;
            Check(slice3[0] == 0x31u && slice3[1] == 0x41u && slice3[2] == 0x59u && slice3[3] == 0x26u,
              "TextureLayout: 3D STAGING ROW_MAJOR slice 3 round-trip preserves bytes");
            ctx->Unmap(t3.Get(), 0u);
          }
        }
      }

      // 4. 2D & 3D DYNAMIC + ROW_MAJOR (m1 a1)
      {
        auto dyn2 = make2d(16u, 16u, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u,
          D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE, 0u, D3D11_TEXTURE_LAYOUT_ROW_MAJOR);
        Microsoft::WRL::ComPtr<ID3D11Texture2D1> t2;
        if (CheckHr(d3d3->CreateTexture2D1(&dyn2, nullptr, &t2), "TextureLayout: 2D DYNAMIC + ROW_MAJOR m1 a1")) {
          D3D11_MAPPED_SUBRESOURCE m = { };
          if (CheckHr(ctx->Map(t2.Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &m), "TextureLayout: Map WRITE_DISCARD 2D DYNAMIC ROW_MAJOR")) {
            static_cast<uint8_t*>(m.pData)[0] = 0x42u;
            ctx->Unmap(t2.Get(), 0u);
          }
        }

        auto dyn3 = make3d(4u, 4u, 4u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM,
          D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE, 0u, D3D11_TEXTURE_LAYOUT_ROW_MAJOR);
        Microsoft::WRL::ComPtr<ID3D11Texture3D1> t3;
        if (CheckHr(d3d3->CreateTexture3D1(&dyn3, nullptr, &t3), "TextureLayout: 3D DYNAMIC + ROW_MAJOR m1")) {
          D3D11_MAPPED_SUBRESOURCE m = { };
          if (CheckHr(ctx->Map(t3.Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &m), "TextureLayout: Map WRITE_DISCARD 3D DYNAMIC ROW_MAJOR")) {
            static_cast<uint8_t*>(m.pData)[0] = 0x43u;
            ctx->Unmap(t3.Get(), 0u);
          }
        }
      }

      // 5. 2D DEFAULT + ROW_MAJOR + BindFlags=0 + CPU_READ|WRITE with depth/stencil & typeless DS formats
      {
        const DXGI_FORMAT defaultDsFormats[] = {
          DXGI_FORMAT_D16_UNORM,
          DXGI_FORMAT_D24_UNORM_S8_UINT,
          DXGI_FORMAT_D32_FLOAT,
          DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
          DXGI_FORMAT_R24G8_TYPELESS,
          DXGI_FORMAT_R32G8X24_TYPELESS,
        };
        for (DXGI_FORMAT fmt : defaultDsFormats) {
          auto d = make2d(16u, 16u, 1u, 1u, fmt, 1u,
            D3D11_USAGE_DEFAULT, 0u, D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, 0u, D3D11_TEXTURE_LAYOUT_ROW_MAJOR);
          Microsoft::WRL::ComPtr<ID3D11Texture2D1> dsTex;
          if (CheckHr(d3d3->CreateTexture2D1(&d, nullptr, &dsTex), "TextureLayout: 2D DEFAULT + ROW_MAJOR + Bind=0 DS format")) {
            D3D11_MAPPED_SUBRESOURCE m = { };
            if (CheckHr(ctx->Map(dsTex.Get(), 0u, D3D11_MAP_WRITE, 0u, &m), "TextureLayout: Map WRITE 2D DEFAULT ROW_MAJOR DS")) {
              std::memset(m.pData, 0, m.DepthPitch);
              if (fmt == DXGI_FORMAT_D32_FLOAT) {
                float v = 0.5f;
                std::memcpy(m.pData, &v, sizeof(v));
              } else if (fmt == DXGI_FORMAT_D16_UNORM) {
                uint16_t v = 0x8000u;
                std::memcpy(m.pData, &v, sizeof(v));
              }
              ctx->Unmap(dsTex.Get(), 0u);
            }
            m = { };
            if (CheckHr(ctx->Map(dsTex.Get(), 0u, D3D11_MAP_READ, 0u, &m), "TextureLayout: Map READ 2D DEFAULT ROW_MAJOR DS")) {
              if (fmt == DXGI_FORMAT_D32_FLOAT) {
                float v = 0.0f;
                std::memcpy(&v, m.pData, sizeof(v));
                Check(v == 0.5f, "TextureLayout: 2D DEFAULT ROW_MAJOR D32_FLOAT round-trip preserves 0.5f");
              } else if (fmt == DXGI_FORMAT_D16_UNORM) {
                uint16_t v = 0u;
                std::memcpy(&v, m.pData, sizeof(v));
                Check(v == 0x8000u, "TextureLayout: 2D DEFAULT ROW_MAJOR D16_UNORM round-trip preserves 0x8000");
              }
              ctx->Unmap(dsTex.Get(), 0u);
            }
          }
        }
      }

      // 6. 3D DEFAULT + ROW_MAJOR + BindFlags=0 + CPU_READ|WRITE (4x4x4 m1)
      {
        auto d3 = make3d(4u, 4u, 4u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM,
          D3D11_USAGE_DEFAULT, 0u, D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, 0u, D3D11_TEXTURE_LAYOUT_ROW_MAJOR);
        Check(d3d3->CreateTexture3D1(&d3, nullptr, nullptr) == S_FALSE,
          "TextureLayout: 3D DEFAULT + ROW_MAJOR m1 probe returns S_FALSE");
        Microsoft::WRL::ComPtr<ID3D11Texture3D1> t3;
        if (CheckHr(d3d3->CreateTexture3D1(&d3, nullptr, &t3), "TextureLayout: 3D DEFAULT + ROW_MAJOR 4x4x4 m1")) {
          D3D11_MAPPED_SUBRESOURCE m = { };
          if (CheckHr(ctx->Map(t3.Get(), 0u, D3D11_MAP_WRITE, 0u, &m), "TextureLayout: Map WRITE 3D DEFAULT ROW_MAJOR")) {
            for (UINT z = 0u; z < 4u; z++) {
              auto* slice = static_cast<uint8_t*>(m.pData) + z * m.DepthPitch;
              slice[0] = uint8_t(0x10u + z);
              slice[1] = uint8_t(0x20u + z);
              slice[2] = uint8_t(0x30u + z);
              slice[3] = 0xffu;
            }
            ctx->Unmap(t3.Get(), 0u);
          }
          m = { };
          if (CheckHr(ctx->Map(t3.Get(), 0u, D3D11_MAP_READ, 0u, &m), "TextureLayout: Map READ 3D DEFAULT ROW_MAJOR")) {
            bool allSlicesOk = true;
            for (UINT z = 0u; z < 4u; z++) {
              const auto* slice = static_cast<const uint8_t*>(m.pData) + z * m.DepthPitch;
              allSlicesOk &= slice[0] == uint8_t(0x10u + z) && slice[1] == uint8_t(0x20u + z)
                          && slice[2] == uint8_t(0x30u + z) && slice[3] == 0xffu;
            }
            Check(allSlicesOk, "TextureLayout: 3D DEFAULT ROW_MAJOR 4x4x4 round-trip preserves all 4 slices");
            ctx->Unmap(t3.Get(), 0u);
          }
        }
      }

      // 7. Negative controls (E_INVALIDARG)
      {
        const uint32_t initPixels[16 * 16] = { };
        const D3D11_SUBRESOURCE_DATA init2d = { initPixels, 16u * 4u, 0u };
        const D3D11_SUBRESOURCE_DATA init3d = { initPixels, 4u * 4u, 16u * 4u };

        auto immRow2 = make2d(16u, 16u, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u,
          D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0u, 0u, D3D11_TEXTURE_LAYOUT_ROW_MAJOR);
        Check(d3d3->CreateTexture2D1(&immRow2, &init2d, nullptr) == E_INVALIDARG,
          "TextureLayout: 2D IMMUTABLE + ROW_MAJOR rejected");

        auto immRow3 = make3d(4u, 4u, 4u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM,
          D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0u, 0u, D3D11_TEXTURE_LAYOUT_ROW_MAJOR);
        Check(d3d3->CreateTexture3D1(&immRow3, &init3d, nullptr) == E_INVALIDARG,
          "TextureLayout: 3D IMMUTABLE + ROW_MAJOR rejected");

        auto immSwiz2 = immRow2; immSwiz2.TextureLayout = D3D11_TEXTURE_LAYOUT_64K_STANDARD_SWIZZLE;
        Check(d3d3->CreateTexture2D1(&immSwiz2, &init2d, nullptr) == E_INVALIDARG,
          "TextureLayout: 2D IMMUTABLE + 64K_STANDARD_SWIZZLE rejected");

        auto defM2 = make2d(16u, 16u, 2u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u,
          D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0u, 0u, D3D11_TEXTURE_LAYOUT_ROW_MAJOR);
        Check(d3d3->CreateTexture2D1(&defM2, nullptr, nullptr) == E_INVALIDARG,
          "TextureLayout: 2D DEFAULT + ROW_MAJOR m2 rejected");

        auto defA2 = make2d(16u, 16u, 1u, 2u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u,
          D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0u, 0u, D3D11_TEXTURE_LAYOUT_ROW_MAJOR);
        Check(d3d3->CreateTexture2D1(&defA2, nullptr, nullptr) == E_INVALIDARG,
          "TextureLayout: 2D DEFAULT + ROW_MAJOR a2 rejected");

        auto defMs2 = make2d(16u, 16u, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 2u,
          D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0u, 0u, D3D11_TEXTURE_LAYOUT_ROW_MAJOR);
        Check(d3d3->CreateTexture2D1(&defMs2, nullptr, nullptr) == E_INVALIDARG,
          "TextureLayout: 2D DEFAULT + ROW_MAJOR samples=2 rejected");

        auto defBindDs = make2d(16u, 16u, 1u, 1u, DXGI_FORMAT_D32_FLOAT, 1u,
          D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL, 0u, 0u, D3D11_TEXTURE_LAYOUT_ROW_MAJOR);
        Check(d3d3->CreateTexture2D1(&defBindDs, nullptr, nullptr) == E_INVALIDARG,
          "TextureLayout: 2D DEFAULT + ROW_MAJOR + BIND_DEPTH_STENCIL rejected");

        auto defTiled = make2d(16u, 16u, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u,
          D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0u, D3D11_RESOURCE_MISC_TILED, D3D11_TEXTURE_LAYOUT_ROW_MAJOR);
        Check(d3d3->CreateTexture2D1(&defTiled, nullptr, nullptr) == E_INVALIDARG,
          "TextureLayout: 2D DEFAULT + ROW_MAJOR + TILED rejected");

        auto def3M2 = make3d(4u, 4u, 4u, 2u, DXGI_FORMAT_R8G8B8A8_UNORM,
          D3D11_USAGE_DEFAULT, 0u, D3D11_CPU_ACCESS_READ, 0u, D3D11_TEXTURE_LAYOUT_ROW_MAJOR);
        Check(d3d3->CreateTexture3D1(&def3M2, nullptr, nullptr) == E_INVALIDARG,
          "TextureLayout: 3D DEFAULT + ROW_MAJOR m2 rejected");

        auto dynM2 = make2d(16u, 16u, 2u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u,
          D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE, 0u, D3D11_TEXTURE_LAYOUT_ROW_MAJOR);
        Check(d3d3->CreateTexture2D1(&dynM2, nullptr, nullptr) == E_INVALIDARG,
          "TextureLayout: 2D DYNAMIC + ROW_MAJOR m2 rejected");

        auto dynA2 = make2d(16u, 16u, 1u, 2u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u,
          D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE, 0u, D3D11_TEXTURE_LAYOUT_ROW_MAJOR);
        Check(d3d3->CreateTexture2D1(&dynA2, nullptr, nullptr) == E_INVALIDARG,
          "TextureLayout: 2D DYNAMIC + ROW_MAJOR a2 rejected");

        auto defSwiz2 = make2d(16u, 16u, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u,
          D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0u, 0u, D3D11_TEXTURE_LAYOUT_64K_STANDARD_SWIZZLE);
        Check(d3d3->CreateTexture2D1(&defSwiz2, nullptr, nullptr) == E_INVALIDARG,
          "TextureLayout: 2D DEFAULT + 64K_STANDARD_SWIZZLE rejected");

        auto defSwiz3 = make3d(4u, 4u, 4u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM,
          D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0u, 0u, D3D11_TEXTURE_LAYOUT_64K_STANDARD_SWIZZLE);
        Check(d3d3->CreateTexture3D1(&defSwiz3, nullptr, nullptr) == E_INVALIDARG,
          "TextureLayout: 3D DEFAULT + 64K_STANDARD_SWIZZLE rejected");

        auto dynSwiz2 = make2d(16u, 16u, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u,
          D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE, 0u, D3D11_TEXTURE_LAYOUT_64K_STANDARD_SWIZZLE);
        Check(d3d3->CreateTexture2D1(&dynSwiz2, nullptr, nullptr) == E_INVALIDARG,
          "TextureLayout: 2D DYNAMIC + 64K_STANDARD_SWIZZLE rejected");

        const auto invalidLayout = static_cast<D3D11_TEXTURE_LAYOUT>(3);
        auto badDef2 = make2d(16u, 16u, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u,
          D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0u, 0u, invalidLayout);
        Check(d3d3->CreateTexture2D1(&badDef2, nullptr, nullptr) == E_INVALIDARG,
          "TextureLayout: 2D DEFAULT + invalid enum 3 rejected");

        auto badStg2 = make2d(16u, 16u, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u,
          D3D11_USAGE_STAGING, 0u, D3D11_CPU_ACCESS_READ, 0u, invalidLayout);
        Check(d3d3->CreateTexture2D1(&badStg2, nullptr, nullptr) == E_INVALIDARG,
          "TextureLayout: 2D STAGING + invalid enum 3 rejected");

        auto badDef3 = make3d(4u, 4u, 4u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM,
          D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0u, 0u, invalidLayout);
        Check(d3d3->CreateTexture3D1(&badDef3, nullptr, nullptr) == E_INVALIDARG,
          "TextureLayout: 3D DEFAULT + invalid enum 3 rejected");
      }
    }
  }

  // ---- stream output of the vertex program, without a geometry program ----
  {
    UINT posReg = ~0u, colReg = ~0u;

    for (const auto& e : vsDdi.output)
      (e.SystemValue == 1u ? posReg : colReg) = e.Register;

    // Position xyzw, a one-component hole, then only the colour's y and z: the last entry starts at
    // component 1 of its register, and the hole must stay unwritten
    const BC250_DXVK_SO_ENTRY soEntries[] = {
      { 0u, 0u, posReg, 0xfu },
      { 0u, 0u, ~0u,    0x1u },
      { 0u, 0u, colReg, 0x6u },
    };

    constexpr UINT SoFloats = 7u;
    const UINT soStride = SoFloats * sizeof(float);
    const BC250_DXVK_STREAM_OUTPUT soDecl = { soEntries, 3u, &soStride, 1u, D3D11_SO_NO_RASTERIZED_STREAM };

    // What the runtime passes for stream output of the vertex stage: no code, the stage's output signature
    BC250_DXVK_SHADER_DESC noCodeDesc = { };
    noCodeDesc.Size         = sizeof(noCodeDesc);
    noCodeDesc.Input        = { vsDdi.output.data(), UINT(vsDdi.output.size()) };
    noCodeDesc.Output       = { vsDdi.output.data(), UINT(vsDdi.output.size()) };
    noCodeDesc.StreamOutput = &soDecl;

    BC250_DXVK_SHADER_DESC vsCodeDesc = MakeDesc(vsDdi);
    vsCodeDesc.StreamOutput = &soDecl;

    BC250_DXVK_SHADER_DESC psCodeDesc = MakeDesc(psDdi);
    psCodeDesc.StreamOutput = &soDecl;

    const BC250_DXVK_STREAM_OUTPUT soRastDecl = { soEntries, 3u, &soStride, 1u, 0u };
    BC250_DXVK_SHADER_DESC rastDesc = noCodeDesc;
    rastDesc.StreamOutput = &soRastDecl;

    Microsoft::WRL::ComPtr<ID3D11GeometryShader> soNoCode, soVsCode, soPsCode, soRast;
    CheckHr(engine->CreateShader(&noCodeDesc, IID_PPV_ARGS(&soNoCode)), "CreateShader (stream output, no code)");
    CheckHr(engine->CreateShader(&vsCodeDesc, IID_PPV_ARGS(&soVsCode)), "CreateShader (stream output, VS code)");
    CheckHr(engine->CreateShader(&rastDesc, IID_PPV_ARGS(&soRast)), "CreateShader (stream output, rasterized stream 0)");

    // Without a rasterized stream, the runtime gives a program with an empty output signature (BD-593)
    BC250_DXVK_SHADER_DESC vsNoOutputsDesc = vsCodeDesc;
    vsNoOutputsDesc.Output = { };
    Microsoft::WRL::ComPtr<ID3D11GeometryShader> soVsNoOutputs;
    CheckHr(engine->CreateShader(&vsNoOutputsDesc, IID_PPV_ARGS(&soVsNoOutputs)),
      "CreateShader (stream output, VS code, empty output signature)");
    Check(engine->CreateShader(&psCodeDesc, IID_PPV_ARGS(&soPsCode)) == E_INVALIDARG,
      "CreateShader rejects stream output with pixel shader code");

    D3D11_BUFFER_DESC soBufDesc = { 3u * soStride, D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT };
    D3D11_BUFFER_DESC soReadDesc = { 3u * soStride, D3D11_USAGE_STAGING, 0u, D3D11_CPU_ACCESS_READ };
    Microsoft::WRL::ComPtr<ID3D11Buffer> soBuf, soRead;
    bool soReady = soNoCode.Get() && soVsCode.Get() && soRast.Get()
      && CheckHr(d3d->CreateBuffer(&soBufDesc, nullptr, &soBuf), "CreateBuffer (stream output target)")
      && CheckHr(d3d->CreateBuffer(&soReadDesc, nullptr, &soRead), "CreateBuffer (stream output readback)");

    constexpr float Hole = -7.0f;

    // The triangle's three vertices as the VS writes them: position (x, y, 0, 1), colour (r, g, b)
    auto expected = [&] (UINT v, UINT i) {
      const float* in = &vertices[5u * v];
      const float record[SoFloats] = { in[0], in[1], 0.0f, 1.0f, Hole, in[3], in[4] };
      return record[i];
    };

    // Draws the three vertices with the given topology into the zero-offset target and reads back all
    // three records. Returns how many leading records match the vertices; the rest must stay untouched.
    auto capture = [&] (ID3D11GeometryShader* gs, D3D11_PRIMITIVE_TOPOLOGY topology, const char* what) {
      std::array<float, 3u * SoFloats> data;
      data.fill(Hole);
      ctx->UpdateSubresource(soBuf.Get(), 0u, nullptr, data.data(), 0u, 0u);

      UINT offset = 0u;
      ID3D11Buffer* targets[] = { soBuf.Get() };
      ctx->IASetPrimitiveTopology(topology);
      ctx->SOSetTargets(1u, targets, &offset);
      ctx->GSSetShader(gs, nullptr, 0u);
      ctx->Draw(3u, 0u);
      ctx->GSSetShader(nullptr, nullptr, 0u);
      ctx->SOSetTargets(0u, nullptr, nullptr);
      ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      ctx->CopyResource(soRead.Get(), soBuf.Get());

      D3D11_MAPPED_SUBRESOURCE m = { };
      data.fill(0.0f);

      if (SUCCEEDED(ctx->Map(soRead.Get(), 0u, D3D11_MAP_READ, 0u, &m))) {
        std::memcpy(data.data(), m.pData, sizeof(data));
        ctx->Unmap(soRead.Get(), 0u);
      }

      UINT written = 0u;
      bool untouched = true;

      for (UINT v = 0u; v < 3u; v++) {
        const float* r = &data[v * SoFloats];
        bool match = true;

        for (UINT i = 0u; i < SoFloats; i++)
          match = match && r[i] == expected(v, i);

        if (match && written == v)
          written++;

        std::printf("      %s: record %u = %.1f %.1f %.1f %.1f [%.1f] %.1f %.1f\n", what, v,
          r[0], r[1], r[2], r[3], r[4], r[5], r[6]);
      }

      for (UINT i = written * SoFloats; i < data.size(); i++)
        untouched = untouched && data[i] == Hole;

      return untouched ? written : ~0u;
    };

    if (soReady) {
      Check(capture(soNoCode.Get(), D3D11_PRIMITIVE_TOPOLOGY_POINTLIST, "no code") == 3u,
        "stream output without code captures position, the hole and colour.yz of each point");
      Check(capture(soVsCode.Get(), D3D11_PRIMITIVE_TOPOLOGY_POINTLIST, "VS code") == 3u,
        "stream output with the VS code captures the same records");
      Check(soVsNoOutputs && capture(soVsNoOutputs.Get(), D3D11_PRIMITIVE_TOPOLOGY_POINTLIST, "VS code, no outputs") == 3u,
        "stream output with the VS code and an empty output signature captures the same records");

      // Without a geometry program, stream output receives whole primitives, strips expanded to lists, and
      // writes only primitives that fit: the three-record target takes one line of a strip, not two.
      Check(capture(soNoCode.Get(), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST, "triangle list") == 3u,
        "a triangle list streams out all three vertices of its triangle");
      Check(capture(soVsCode.Get(), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP, "triangle strip") == 3u,
        "a triangle strip streams out its triangle (VS code)");
      Check(capture(soNoCode.Get(), D3D11_PRIMITIVE_TOPOLOGY_LINELIST, "line list") == 2u,
        "a line list streams out its complete line and drops the lone third vertex");
      Check(capture(soNoCode.Get(), D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP, "line strip") == 2u,
        "a line strip's second line does not fit and is dropped whole");

      // The rasterized stream draws what the pass-through receives: the triangle, not a point. The same
      // draw without a geometry program is the control for the state at this point of the test.
      auto coveredBy = [&] (ID3D11GeometryShader* gs, const char* what) {
        ctx->ClearRenderTargetView(rtv.Get(), clear);

        ID3D11Buffer* targets[] = { soBuf.Get() };
        UINT soOffset = 0u;
        ctx->SOSetTargets(gs ? 1u : 0u, gs ? targets : nullptr, gs ? &soOffset : nullptr);
        ctx->GSSetShader(gs, nullptr, 0u);
        ctx->Draw(3u, 0u);
        ctx->GSSetShader(nullptr, nullptr, 0u);
        ctx->SOSetTargets(0u, nullptr, nullptr);
        ctx->CopyResource(staging.Get(), rt.Get());

        uint32_t count = 0u;

        if (CheckHr(ctx->Map(staging.Get(), 0u, D3D11_MAP_READ, 0u, &mapped), what)) {
          for (UINT y = 0u; y < H; y++) {
            for (UINT x = 0u; x < W; x++) {
              if (!similar(pixel(x, y), cr, cg, cb, 1))
                count++;
            }
          }

          ctx->Unmap(staging.Get(), 0u);
        }

        std::printf("      %s: covered=%u\n", what, count);
        return count;
      };

      uint32_t plainCovered = coveredBy(nullptr, "Map staging (control draw)");
      Check(plainCovered >= 2016u && plainCovered <= 2080u, "control: the draw without a geometry program covers the triangle");

      uint32_t rastCovered = coveredBy(soRast.Get(), "Map staging (rasterized stream)");
      Check(rastCovered >= 2016u && rastCovered <= 2080u,
        "the rasterized stream of the pass-through covers the triangle's pixels");

      // ---- predication (D3D11 spec 20.2): occlusion and stream output overflow predicates ----
      // A predicated operation is skipped when the predicate's result equals the value given to
      // SetPredication. The first use of each predicate below finds its result not yet available,
      // so the engine has to submit and wait for it.
      const float red[4] = { 1.0f, 0.0f, 0.0f, 1.0f };

      // Pixels that differ from the clear colour after an unpredicated clear, then a predicated clear
      // to red and a predicated draw: 0 if both were skipped, the whole target if they ran
      auto changedBy = [&] (ID3D11Predicate* predicate, BOOL value, const char* what) {
        ctx->ClearRenderTargetView(rtv.Get(), clear);
        ctx->SetPredication(predicate, value);
        ctx->ClearRenderTargetView(rtv.Get(), red);
        ctx->Draw(3u, 0u);
        ctx->SetPredication(nullptr, FALSE);
        ctx->CopyResource(staging.Get(), rt.Get());

        uint32_t count = ~0u;

        if (CheckHr(ctx->Map(staging.Get(), 0u, D3D11_MAP_READ, 0u, &mapped), what)) {
          count = 0u;

          for (UINT y = 0u; y < H; y++) {
            for (UINT x = 0u; x < W; x++) {
              if (!similar(pixel(x, y), cr, cg, cb, 1))
                count++;
            }
          }

          ctx->Unmap(staging.Get(), 0u);
        }

        std::printf("      %s: %u pixels changed\n", what, count);
        return count;
      };

      // Waits for a predicate's result the way an application does, for the checks of the result itself
      auto resultOf = [&] (ID3D11Predicate* predicate) {
        BOOL result = -1;

        for (UINT tries = 0u; tries < 5000u; tries++) {
          HRESULT hr = ctx->GetData(predicate, &result, sizeof(result), 0u);

          if (hr != S_FALSE)
            return hr == S_OK ? result : BOOL(-2);

          Sleep(1u);
        }

        return BOOL(-3);
      };

      const D3D11_QUERY_DESC occlusionDesc = { D3D11_QUERY_OCCLUSION_PREDICATE, 0u };
      Microsoft::WRL::ComPtr<ID3D11Predicate> zero, hit;

      if (CheckHr(d3d->CreatePredicate(&occlusionDesc, &zero), "CreatePredicate (occlusion, no samples)")
       && CheckHr(d3d->CreatePredicate(&occlusionDesc, &hit), "CreatePredicate (occlusion, triangle)")) {
        // No samples: the triangle drawn through a viewport far outside the target
        const D3D11_VIEWPORT outside = { -1000.0f, -1000.0f, float(W), float(H), 0.0f, 1.0f };
        ctx->RSSetViewports(1u, &outside);
        ctx->Begin(zero.Get());
        ctx->Draw(3u, 0u);
        ctx->End(zero.Get());
        ctx->RSSetViewports(1u, &viewport);

        ctx->Begin(hit.Get());
        ctx->Draw(3u, 0u);
        ctx->End(hit.Get());

        Check(changedBy(zero.Get(), FALSE, "predicate FALSE, value FALSE") == 0u,
          "an occlusion predicate without samples skips the clear and the draw predicated on FALSE");
        Check(changedBy(zero.Get(), TRUE, "predicate FALSE, value TRUE") == W * H,
          "the same predicate lets them run when predicated on TRUE");
        Check(changedBy(hit.Get(), TRUE, "predicate TRUE, value TRUE") == 0u,
          "an occlusion predicate with samples skips the clear and the draw predicated on TRUE");
        Check(changedBy(hit.Get(), FALSE, "predicate TRUE, value FALSE") == W * H,
          "the same predicate lets them run when predicated on FALSE");
        Check(resultOf(zero.Get()) == FALSE && resultOf(hit.Get()) == TRUE,
          "GetData reports the two occlusion predicates as FALSE and TRUE");

        Microsoft::WRL::ComPtr<ID3D11Predicate> current;
        BOOL currentValue = FALSE;
        ctx->SetPredication(hit.Get(), TRUE);
        ctx->GetPredication(&current, &currentValue);
        ctx->SetPredication(nullptr, FALSE);
        Check(current.Get() == hit.Get() && currentValue == TRUE, "GetPredication returns the predicate and value set");

        // Copies and updates honour predication too: with the operations skipped, the read-back
        // buffer keeps the first pattern
        std::array<float, 3u * SoFloats> first, second, seen;
        first.fill(1.0f);
        second.fill(2.0f);
        seen.fill(0.0f);

        ctx->UpdateSubresource(soBuf.Get(), 0u, nullptr, first.data(), 0u, 0u);
        ctx->CopyResource(soRead.Get(), soBuf.Get());

        ctx->SetPredication(hit.Get(), TRUE);
        ctx->UpdateSubresource(soBuf.Get(), 0u, nullptr, second.data(), 0u, 0u);
        ctx->CopyResource(soRead.Get(), soBuf.Get());
        ctx->SetPredication(nullptr, FALSE);

        D3D11_MAPPED_SUBRESOURCE m = { };

        if (CheckHr(ctx->Map(soRead.Get(), 0u, D3D11_MAP_READ, 0u, &m), "Map (predicated copy)")) {
          std::memcpy(seen.data(), m.pData, sizeof(seen));
          ctx->Unmap(soRead.Get(), 0u);
        }

        Check(seen == first, "a predicated-off CopyResource writes nothing");

        ctx->CopyResource(soRead.Get(), soBuf.Get());
        seen.fill(0.0f);

        if (CheckHr(ctx->Map(soRead.Get(), 0u, D3D11_MAP_READ, 0u, &m), "Map (after predicated update)")) {
          std::memcpy(seen.data(), m.pData, sizeof(seen));
          ctx->Unmap(soRead.Get(), 0u);
        }

        Check(seen == first, "a predicated-off UpdateSubresource writes nothing");
      }

      // Stream output overflow: the three-record target takes one line of a two-line strip, but the
      // whole triangle of a list
      const D3D11_QUERY_DESC anyDesc = { D3D11_QUERY_SO_OVERFLOW_PREDICATE, 0u };
      const D3D11_QUERY_DESC stream0Desc = { D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM0, 0u };
      Microsoft::WRL::ComPtr<ID3D11Predicate> overflowed, fitted;

      if (CheckHr(d3d->CreatePredicate(&anyDesc, &overflowed), "CreatePredicate (SO overflow, any stream)")
       && CheckHr(d3d->CreatePredicate(&stream0Desc, &fitted), "CreatePredicate (SO overflow, stream 0)")) {
        ctx->Begin(overflowed.Get());
        capture(soNoCode.Get(), D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP, "overflowing line strip");
        ctx->End(overflowed.Get());

        ctx->Begin(fitted.Get());
        capture(soNoCode.Get(), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST, "fitting triangle list");
        ctx->End(fitted.Get());

        Check(changedBy(overflowed.Get(), TRUE, "overflow predicate, value TRUE") == 0u,
          "an overflowed stream output skips the operations predicated on TRUE");
        Check(changedBy(fitted.Get(), TRUE, "no-overflow predicate, value TRUE") == W * H,
          "stream output that fits lets them run");
        Check(resultOf(overflowed.Get()) == TRUE && resultOf(fitted.Get()) == FALSE,
          "GetData reports overflow for the strip and none for the list");
      }
    }
  }

  // ---- stream output on two streams of a gs_5_0 program ----
  // The signature entries carry Stream 0, as the shell receives them, so the engine has to take the streams
  // from the program's dcl_stream blocks. Stream 1 reuses a register of stream 0.
  {
    DdiShader gsDdi;
    bool ready = CompileDdi(g_streamsHlsl, "gs", "gs_5_0", &gsDdi);
    UINT pos0 = ~0u, col0 = ~0u, value1 = ~0u;

    for (size_t i = 0u; ready && i < gsDdi.output.size(); i++) {
      const auto& e = gsDdi.output[i];
      const UINT stream = gsDdi.outputStreams[i];
      std::printf("      gs output %zu: register %u mask 0x%x system value %u, stream %u (DDI entry: %u)\n",
        i, e.Register, unsigned(e.Mask), e.SystemValue, stream, unsigned(e.Stream));

      if (stream == 0u)
        (e.SystemValue == 1u ? pos0 : col0) = e.Register;
      else if (stream == 1u)
        value1 = e.Register;
    }

    const bool reused = pos0 != ~0u && col0 != ~0u && (value1 == pos0 || value1 == col0);
    Check(reused, "precondition: stream 1 of the gs_5_0 program reuses an output register of stream 0");
    ready = ready && reused;

    const BC250_DXVK_SO_ENTRY entries[] = {
      { 0u, 0u, pos0,   0xfu },
      { 0u, 0u, col0,   0x7u },
      { 1u, 1u, value1, 0xfu },
    };

    const UINT strides[] = { 7u * sizeof(float), 4u * sizeof(float) };
    const BC250_DXVK_STREAM_OUTPUT decl = { entries, 3u, strides, 2u, D3D11_SO_NO_RASTERIZED_STREAM };

    Microsoft::WRL::ComPtr<ID3D11GeometryShader> gs;

    if (ready) {
      BC250_DXVK_SHADER_DESC desc = MakeDesc(gsDdi);
      desc.StreamOutput = &decl;
      ready = CheckHr(engine->CreateShader(&desc, IID_PPV_ARGS(&gs)),
        "CreateShader (gs_5_0 stream output on streams 0 and 1, signature streams 0)");
    }

    // The runtime leaves the outputs of the streams that do not go to the rasterizer out of the signature. With
    // D3D11_SO_NO_RASTERIZED_STREAM the signature is empty (BD-593: read at the DDI entry in HLK WGF11Interfaces),
    // and the program still declares each output that the stream output declaration names.
    Microsoft::WRL::ComPtr<ID3D11GeometryShader> gsNoOutputs, gsOneStream[2];

    if (ready) {
      BC250_DXVK_SHADER_DESC desc = MakeDesc(gsDdi);
      desc.StreamOutput = &decl;
      desc.Output = { };
      ready = CheckHr(engine->CreateShader(&desc, IID_PPV_ARGS(&gsNoOutputs)),
        "CreateShader (gs_5_0 stream output, empty output signature)");
    }

    // The outputs of the rasterized stream only. The entries of stream 1 name their stream, as a runtime that fills
    // D3D11_1DDIARG_SIGNATURE_ENTRY2 gives them.
    for (UINT s = 0u; ready && s < 2u; s++) {
      std::vector<BC250_DXVK_SIGNATURE_ENTRY> outputs;

      for (size_t i = 0u; i < gsDdi.output.size(); i++) {
        if (gsDdi.outputStreams[i] == s) {
          outputs.push_back(gsDdi.output[i]);
          outputs.back().Stream = BYTE(s);
        }
      }

      BC250_DXVK_STREAM_OUTPUT rasterized = decl;
      rasterized.RasterizedStream = s;

      BC250_DXVK_SHADER_DESC desc = MakeDesc(gsDdi);
      desc.StreamOutput = &rasterized;
      desc.Output = { outputs.data(), UINT(outputs.size()) };
      ready = CheckHr(engine->CreateShader(&desc, IID_PPV_ARGS(&gsOneStream[s])), s
        ? "CreateShader (gs_5_0 stream output, output signature of stream 1 only)"
        : "CreateShader (gs_5_0 stream output, output signature of stream 0 only)");
    }

    Microsoft::WRL::ComPtr<ID3D11Buffer> targets[2], reads[2];

    for (UINT s = 0u; ready && s < 2u; s++) {
      D3D11_BUFFER_DESC bd = { 3u * strides[s], D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT };
      D3D11_BUFFER_DESC rd = { 3u * strides[s], D3D11_USAGE_STAGING, 0u, D3D11_CPU_ACCESS_READ };
      std::vector<float> holes(3u * strides[s] / sizeof(float), -7.0f);
      D3D11_SUBRESOURCE_DATA init = { holes.data() };
      ready = CheckHr(d3d->CreateBuffer(&bd, &init, &targets[s]), "CreateBuffer (stream target)")
           && CheckHr(d3d->CreateBuffer(&rd, nullptr, &reads[s]), "CreateBuffer (stream readback)");
    }

    // Draws the three points through the given geometry shader into both targets and compares the records
    auto captureStreams = [&] (ID3D11GeometryShader* program, const char* what) {
      ID3D11Buffer* soTargets[] = { targets[0].Get(), targets[1].Get() };
      const UINT soOffsets[] = { 0u, 0u };

      for (UINT s = 0u; s < 2u; s++) {
        std::vector<float> holes(3u * strides[s] / sizeof(float), -7.0f);
        ctx->UpdateSubresource(targets[s].Get(), 0u, nullptr, holes.data(), 0u, 0u);
      }

      ctx->IASetInputLayout(layout.Get());
      ctx->IASetVertexBuffers(0u, 1u, vbs, &stride, &offset);
      ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
      ctx->VSSetShader(vs.Get(), nullptr, 0u);
      ctx->GSSetShader(program, nullptr, 0u);
      ctx->SOSetTargets(2u, soTargets, soOffsets);
      ctx->Draw(3u, 0u);
      ctx->SOSetTargets(0u, nullptr, nullptr);
      ctx->GSSetShader(nullptr, nullptr, 0u);
      ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

      std::array<bool, 2u> match = { true, true };

      for (UINT s = 0u; s < 2u; s++) {
        D3D11_MAPPED_SUBRESOURCE m = { };
        ctx->CopyResource(reads[s].Get(), targets[s].Get());

        if (!CheckHr(ctx->Map(reads[s].Get(), 0u, D3D11_MAP_READ, 0u, &m), "Map (stream readback)")) {
          match[s] = false;
          continue;
        }

        const float* r = static_cast<const float*>(m.pData);
        const UINT floats = UINT(strides[s] / sizeof(float));

        for (UINT v = 0u; v < 3u; v++) {
          const float* in = &vertices[5u * v];
          const float first[] = { in[0], in[1], 0.0f, 1.0f, in[2], in[3], in[4] };
          const float second[] = { 2.0f * in[2] + 1.0f, 2.0f * in[3] + 1.0f, 2.0f * in[4] + 1.0f, in[0] + 5.0f };
          const float* expect = s ? second : first;
          std::string line;

          for (UINT i = 0u; i < floats; i++) {
            char value[16];
            std::snprintf(value, sizeof(value), " %.1f", r[v * floats + i]);
            line += value;
            match[s] = match[s] && r[v * floats + i] == expect[i];
          }

          std::printf("      %s: stream %u record %u:%s\n", what, s, v, line.c_str());
        }

        ctx->Unmap(reads[s].Get(), 0u);
      }

      return match;
    };

    // Control: the same program as fxc built it, with its own OSG5, through DXVK's D3D11 entry point
    const D3D11_SO_DECLARATION_ENTRY apiEntries[] = {
      { 0u, "SV_Position", 0u, 0u, 4u, 0u },
      { 0u, "QUUX",        7u, 0u, 3u, 0u },
      { 1u, "BLARG",       2u, 0u, 4u, 1u },
    };

    Microsoft::WRL::ComPtr<ID3D11GeometryShader> control;

    if (ready && CheckHr(d3d->CreateGeometryShaderWithStreamOutput(gsDdi.blob->GetBufferPointer(),
        gsDdi.blob->GetBufferSize(), apiEntries, 3u, strides, 2u, D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &control),
        "CreateGeometryShaderWithStreamOutput (control, fxc container)")) {
      auto match = captureStreams(control.Get(), "control");
      Check(match[0] && match[1], "control: both streams of the fxc container capture their records");
    }

    for (UINT s = 0u; ready && s < 2u; s++) {
      Microsoft::WRL::ComPtr<ID3D11GeometryShader> rasterized;
      std::string what = "control, stream " + std::to_string(s) + " rasterized";

      if (CheckHr(d3d->CreateGeometryShaderWithStreamOutput(gsDdi.blob->GetBufferPointer(), gsDdi.blob->GetBufferSize(),
          apiEntries, 3u, strides, 2u, s, nullptr, &rasterized), what.c_str())) {
        auto match = captureStreams(rasterized.Get(), what.c_str());
        Check(match[0] && match[1], (what + ": both streams capture their records").c_str());
      }
    }

    // The same records from a program that has the position on stream 1. The slots keep their contents.
    const D3D11_SO_DECLARATION_ENTRY positionEntries[] = {
      { 0u, "BLARG",       2u, 0u, 4u, 1u },
      { 1u, "SV_Position", 0u, 0u, 4u, 0u },
      { 1u, "QUUX",        7u, 0u, 3u, 0u },
    };

    DdiShader positionDdi;
    Microsoft::WRL::ComPtr<ID3D11GeometryShader> positionOnStream1;

    if (ready && CompileDdi(g_streamsHlsl, "gsPositionOnStream1", "gs_5_0", &positionDdi)
     && CheckHr(d3d->CreateGeometryShaderWithStreamOutput(positionDdi.blob->GetBufferPointer(),
        positionDdi.blob->GetBufferSize(), positionEntries, 3u, strides, 2u, D3D11_SO_NO_RASTERIZED_STREAM, nullptr,
        &positionOnStream1), "CreateGeometryShaderWithStreamOutput (control, position on stream 1)")) {
      auto match = captureStreams(positionOnStream1.Get(), "control, position on stream 1");
      Check(match[0] && match[1], "control, position on stream 1: both streams capture their records");
    }

    if (ready) {
      auto match = captureStreams(gs.Get(), "DDI");
      Check(match[0], "stream 0 of the gs_5_0 program captures the position and colour of each point");
      Check(match[1], "stream 1 captures its own value from the reused register");

      match = captureStreams(gsNoOutputs.Get(), "DDI, empty output signature");
      Check(match[0] && match[1], "both streams capture their records when the runtime gives no output signature");

      match = captureStreams(gsOneStream[0].Get(), "DDI, outputs of stream 0 only");
      Check(match[0] && match[1], "both streams capture their records when the signature has only stream 0");

      match = captureStreams(gsOneStream[1].Get(), "DDI, outputs of stream 1 only");
      Check(match[0] && match[1], "both streams capture their records when the signature has only stream 1");
    }
  }

  // ---- BD-451: PS-Specified Stencil Reference & e0Component scalar built-in outputs ----
  {
    D3D11_FEATURE_DATA_D3D11_OPTIONS2 opt2 = { };
    bool gotOpt2 = CheckHr(d3d->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS2, &opt2, sizeof(opt2)),
      "BD-451: CheckFeatureSupport(D3D11_OPTIONS2)");

    static const char* const kStencilRefHlsl = R"(
      uint ps_stencil_ref() : SV_StencilRef {
        return 1u;
      }
    )";

    Microsoft::WRL::ComPtr<ID3DBlob> srBlob, srErr;
    HRESULT cHr = D3DCompile(kStencilRefHlsl, std::strlen(kStencilRefHlsl), "ps_stencil_ref",
      nullptr, nullptr, "ps_stencil_ref", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &srBlob, &srErr);

    if (CheckHr(cHr, "BD-451: D3DCompile ps_5_0 SV_StencilRef") && gotOpt2) {
      Microsoft::WRL::ComPtr<ID3D11PixelShader> srPs;
      HRESULT psHr = d3d->CreatePixelShader(srBlob->GetBufferPointer(), srBlob->GetBufferSize(), nullptr, &srPs);
      std::printf("      BD-451: PSSpecifiedStencilRefSupported=%d ConservativeRasterTier=%u CreatePixelShader hr=0x%08lX\n",
        int(opt2.PSSpecifiedStencilRefSupported), unsigned(opt2.ConservativeRasterizationTier),
        static_cast<unsigned long>(psHr));

      if (opt2.PSSpecifiedStencilRefSupported) {
        Check(SUCCEEDED(psHr) && srPs != nullptr,
          "BD-451: CreatePixelShader accepts SV_StencilRef when PSSpecifiedStencilRefSupported is TRUE");
      } else {
        Check(psHr == E_INVALIDARG && srPs == nullptr,
          "BD-451: CreatePixelShader rejects SV_StencilRef with E_INVALIDARG when PSSpecifiedStencilRefSupported is FALSE");
      }
    }

    // DDI-path regression test for HLK SM5 shaders that encode dedicated scalar built-in
    // operands (oDepth = 0x0000c000, oStencilRef = 0x00029000) with ComponentCount::e0Component.
    static const char* const kBd451VsHlsl = R"(
      float4 vs_bd451(uint id : SV_VertexID) : SV_Position {
        float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? 3.0 : -1.0);
        return float4(p, 0.1, 1.0);
      }
    )";

    Microsoft::WRL::ComPtr<ID3DBlob> bd451VsBlob, bd451VsErr;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> bd451Vs;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> bd451Rs;

    D3D11_RASTERIZER_DESC bd451RsDesc = { };
    bd451RsDesc.FillMode        = D3D11_FILL_SOLID;
    bd451RsDesc.CullMode        = D3D11_CULL_NONE;
    bd451RsDesc.DepthClipEnable = FALSE;

    if (CheckHr(D3DCompile(kBd451VsHlsl, std::strlen(kBd451VsHlsl), "vs_bd451",
          nullptr, nullptr, "vs_bd451", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &bd451VsBlob, &bd451VsErr),
          "BD-451: D3DCompile fullscreen VS")
     && CheckHr(d3d->CreateVertexShader(bd451VsBlob->GetBufferPointer(), bd451VsBlob->GetBufferSize(), nullptr, &bd451Vs),
          "BD-451: CreateVertexShader")
     && CheckHr(d3d->CreateRasterizerState(&bd451RsDesc, &bd451Rs),
          "BD-451: CreateRasterizerState")) {
      const D3D11_VIEWPORT vp1 = { 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f };

      // 1) oDepth with e0Component (0x0000c000) - runs end-to-end on every GPU:
      //    ps_5_0: dcl_globalFlags refactoringAllowed; dcl_output oDepth; mov oDepth(0x0c000), l(0.5f); ret
      const UINT psDepthZeroComp[] = {
        0x00000050u, 10u,
        0x0100086au,
        0x02000065u, 0x0000c001u,
        0x04000036u, 0x0000c000u, 0x00004001u, 0x3f000000u,
        0x0100003eu,
      };
      const BC250_DXVK_SIGNATURE_ENTRY depthOutEntry = { 0u, ~0u, 0x1u, 0u, 3u, 0u };
      BC250_DXVK_SHADER_DESC depthDesc = { sizeof(depthDesc) };
      depthDesc.Code   = psDepthZeroComp;
      depthDesc.Output = { &depthOutEntry, 1u };

      Microsoft::WRL::ComPtr<ID3D11PixelShader> depthPs;
      Microsoft::WRL::ComPtr<ID3D11Texture2D> d32Tex, d32Stage;
      Microsoft::WRL::ComPtr<ID3D11DepthStencilView> d32Dsv;
      Microsoft::WRL::ComPtr<ID3D11DepthStencilState> d32Dss;

      D3D11_TEXTURE2D_DESC d32Desc = { };
      d32Desc.Width            = 1u;
      d32Desc.Height           = 1u;
      d32Desc.MipLevels        = 1u;
      d32Desc.ArraySize        = 1u;
      d32Desc.Format           = DXGI_FORMAT_D32_FLOAT;
      d32Desc.SampleDesc.Count = 1u;
      d32Desc.Usage            = D3D11_USAGE_DEFAULT;
      d32Desc.BindFlags        = D3D11_BIND_DEPTH_STENCIL;

      D3D11_TEXTURE2D_DESC d32StageDesc = d32Desc;
      d32StageDesc.Usage          = D3D11_USAGE_STAGING;
      d32StageDesc.BindFlags      = 0u;
      d32StageDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

      D3D11_DEPTH_STENCIL_DESC d32DssDesc = { };
      d32DssDesc.DepthEnable    = TRUE;
      d32DssDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
      d32DssDesc.DepthFunc      = D3D11_COMPARISON_ALWAYS;

      if (CheckHr(engine->CreateShader(&depthDesc, IID_PPV_ARGS(&depthPs)),
            "BD-451: CreateShader (DDI ps_5_0 e0Component oDepth)")
       && CheckHr(d3d->CreateTexture2D(&d32Desc, nullptr, &d32Tex), "BD-451: CreateTexture2D (D32_FLOAT)")
       && CheckHr(d3d->CreateTexture2D(&d32StageDesc, nullptr, &d32Stage), "BD-451: CreateTexture2D (D32_FLOAT staging)")
       && CheckHr(d3d->CreateDepthStencilView(d32Tex.Get(), nullptr, &d32Dsv), "BD-451: CreateDepthStencilView (D32_FLOAT)")
       && CheckHr(d3d->CreateDepthStencilState(&d32DssDesc, &d32Dss), "BD-451: CreateDepthStencilState (D32_FLOAT)")) {
        ctx->ClearDepthStencilView(d32Dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0u);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ctx->VSSetShader(bd451Vs.Get(), nullptr, 0u);
        ctx->PSSetShader(depthPs.Get(), nullptr, 0u);
        ctx->RSSetState(bd451Rs.Get());
        ctx->RSSetViewports(1u, &vp1);
        ctx->OMSetDepthStencilState(d32Dss.Get(), 0u);
        ctx->OMSetRenderTargets(0u, nullptr, d32Dsv.Get());
        ctx->Draw(3u, 0u);

        ctx->CopyResource(d32Stage.Get(), d32Tex.Get());
        D3D11_MAPPED_SUBRESOURCE dm = { };
        if (CheckHr(ctx->Map(d32Stage.Get(), 0u, D3D11_MAP_READ, 0u, &dm), "BD-451: Map (D32_FLOAT staging)")) {
          float depthVal = *static_cast<const float*>(dm.pData);
          ctx->Unmap(d32Stage.Get(), 0u);
          std::printf("      BD-451: DDI e0Component oDepth (0x0c000) -> depth=%.3f (expect 0.500)\n", depthVal);
          Check(depthVal == 0.5f,
            "BD-451: DDI ps_5_0 e0Component mov oDepth, l(0.5) writes 0.5 (not dropped to VS z=0.1)");
        }
      }

      // 2) oStencilRef with e0Component (0x00029000) - exact HLK D3DConf_11_3_oStencilRef shader:
      //    ps_5_0: dcl_globalFlags refactoringAllowed; dcl_output oStencilRef; mov oStencilRef(0x29000), l(0xff); ret
      const UINT psStencilZeroComp[] = {
        0x00000050u, 10u,
        0x0100086au,
        0x02000065u, 0x00029001u,
        0x04000036u, 0x00029000u, 0x00004001u, 0x000000ffu,
        0x0100003eu,
      };
      const BC250_DXVK_SIGNATURE_ENTRY stencilOutEntry = { 0u, ~0u, 0x1u, 0u, 1u, 0u };
      BC250_DXVK_SHADER_DESC stencilDesc = { sizeof(stencilDesc) };
      stencilDesc.Code   = psStencilZeroComp;
      stencilDesc.Output = { &stencilOutEntry, 1u };

      Microsoft::WRL::ComPtr<ID3D11PixelShader> stencilPs;
      HRESULT srZeroHr = engine->CreateShader(&stencilDesc, IID_PPV_ARGS(&stencilPs));

      if (gotOpt2 && opt2.PSSpecifiedStencilRefSupported) {
        if (CheckHr(srZeroHr, "BD-451: CreateShader (DDI ps_5_0 e0Component oStencilRef)")) {
          Microsoft::WRL::ComPtr<ID3D11Texture2D> dsTex, dsStage;
          Microsoft::WRL::ComPtr<ID3D11DepthStencilView> dsDsv;
          Microsoft::WRL::ComPtr<ID3D11DepthStencilState> dsDss;

          D3D11_TEXTURE2D_DESC dsDesc = { };
          dsDesc.Width            = 1u;
          dsDesc.Height           = 1u;
          dsDesc.MipLevels        = 1u;
          dsDesc.ArraySize        = 1u;
          dsDesc.Format           = DXGI_FORMAT_D24_UNORM_S8_UINT;
          dsDesc.SampleDesc.Count = 1u;
          dsDesc.Usage            = D3D11_USAGE_DEFAULT;
          dsDesc.BindFlags        = D3D11_BIND_DEPTH_STENCIL;

          D3D11_TEXTURE2D_DESC dsStageDesc = dsDesc;
          dsStageDesc.Usage          = D3D11_USAGE_STAGING;
          dsStageDesc.BindFlags      = 0u;
          dsStageDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;

          D3D11_DEPTH_STENCIL_DESC dsDssDesc = { };
          dsDssDesc.DepthEnable                  = FALSE;
          dsDssDesc.DepthWriteMask               = D3D11_DEPTH_WRITE_MASK_ALL;
          dsDssDesc.DepthFunc                    = D3D11_COMPARISON_LESS;
          dsDssDesc.StencilEnable                = TRUE;
          dsDssDesc.StencilReadMask              = 0xFFu;
          dsDssDesc.StencilWriteMask             = 0x01u;
          dsDssDesc.FrontFace.StencilFailOp      = D3D11_STENCIL_OP_KEEP;
          dsDssDesc.FrontFace.StencilDepthFailOp = D3D11_STENCIL_OP_REPLACE;
          dsDssDesc.FrontFace.StencilPassOp      = D3D11_STENCIL_OP_REPLACE;
          dsDssDesc.FrontFace.StencilFunc        = D3D11_COMPARISON_GREATER;
          dsDssDesc.BackFace                     = dsDssDesc.FrontFace;

          if (CheckHr(d3d->CreateTexture2D(&dsDesc, nullptr, &dsTex), "BD-451: CreateTexture2D (D24S8)")
           && CheckHr(d3d->CreateTexture2D(&dsStageDesc, nullptr, &dsStage), "BD-451: CreateTexture2D (D24S8 staging)")
           && CheckHr(d3d->CreateDepthStencilView(dsTex.Get(), nullptr, &dsDsv), "BD-451: CreateDepthStencilView (D24S8)")
           && CheckHr(d3d->CreateDepthStencilState(&dsDssDesc, &dsDss), "BD-451: CreateDepthStencilState (D24S8)")) {
            ctx->ClearDepthStencilView(dsDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0u);
            ctx->PSSetShader(stencilPs.Get(), nullptr, 0u);
            ctx->OMSetDepthStencilState(dsDss.Get(), 0u);
            ctx->OMSetRenderTargets(0u, nullptr, dsDsv.Get());
            ctx->Draw(3u, 0u);

            ctx->CopyResource(dsStage.Get(), dsTex.Get());
            D3D11_MAPPED_SUBRESOURCE sm = { };
            if (CheckHr(ctx->Map(dsStage.Get(), 0u, D3D11_MAP_READ, 0u, &sm), "BD-451: Map (D24S8 staging)")) {
              uint8_t stencilVal = static_cast<const uint8_t*>(sm.pData)[3];
              ctx->Unmap(dsStage.Get(), 0u);
              std::printf("      BD-451: DDI e0Component oStencilRef (0x29000) -> stencil=%u (expect 1)\n", unsigned(stencilVal));
              Check(stencilVal == 1u,
                "BD-451: DDI ps_5_0 e0Component mov oStencilRef, l(0xff) with mask 0x01 writes stencil=1");
            }
          }
        }
      } else if (gotOpt2) {
        Check(srZeroHr == E_INVALIDARG && stencilPs == nullptr,
          "BD-451: DDI CreateShader rejects e0Component oStencilRef with E_INVALIDARG when unsupported");
      }

      // Restore clean pipeline state before subsequent checks
      ctx->OMSetRenderTargets(0u, nullptr, nullptr);
      ctx->OMSetDepthStencilState(nullptr, 0u);
      ctx->RSSetState(nullptr);
      ctx->VSSetShader(nullptr, nullptr, 0u);
      ctx->PSSetShader(nullptr, nullptr, 0u);
      ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    }
  }

  // ---- BD-452: ForcedSampleCount (RS1 PromoteDesc) + UAV-only & 1x-RTV TIR sample count ----
  {
    Microsoft::WRL::ComPtr<ID3D11Device1> d3d1;
    Microsoft::WRL::ComPtr<ID3D11Device3> d3d3;

    if (CheckHr(d3d->QueryInterface(IID_PPV_ARGS(&d3d1)), "BD-452: QueryInterface ID3D11Device1")
     && CheckHr(d3d->QueryInterface(IID_PPV_ARGS(&d3d3)), "BD-452: QueryInterface ID3D11Device3")) {
      const UINT testCounts[] = { 1u, 4u, 8u, 16u };
      bool allPreserved = true;

      for (UINT fc : testCounts) {
        D3D11_RASTERIZER_DESC1 rd1 = { };
        rd1.FillMode          = D3D11_FILL_SOLID;
        rd1.CullMode          = D3D11_CULL_NONE;
        rd1.DepthClipEnable   = TRUE;
        rd1.ForcedSampleCount = fc;

        Microsoft::WRL::ComPtr<ID3D11RasterizerState1> rs1;
        Microsoft::WRL::ComPtr<ID3D11RasterizerState2> rs2;
        if (FAILED(d3d1->CreateRasterizerState1(&rd1, &rs1)) || FAILED(rs1.As(&rs2))) {
          allPreserved = false;
          continue;
        }

        D3D11_RASTERIZER_DESC1 got1 = { };
        D3D11_RASTERIZER_DESC2 got2 = { };
        rs1->GetDesc1(&got1);
        rs2->GetDesc2(&got2);

        if (got1.ForcedSampleCount != fc || got2.ForcedSampleCount != fc) {
          std::printf("      BD-452: RS1 ForcedSampleCount=%u -> GetDesc1=%u GetDesc2=%u\n",
            fc, got1.ForcedSampleCount, got2.ForcedSampleCount);
          allPreserved = false;
        }
      }

      Check(allPreserved, "BD-452: CreateRasterizerState1 preserves ForcedSampleCount in GetDesc1 and GetDesc2");

      static const char* const kCovHlsl = R"(
        float4 vs_full(uint id : SV_VertexID) : SV_Position {
          float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? 3.0 : -1.0);
          return float4(p, 0.0, 1.0);
        }
        RWStructuredBuffer<uint> outBuf : register(u0);
        void ps_uav(uint cov : SV_Coverage) {
          InterlockedMax(outBuf[0], cov);
          outBuf[1] = GetRenderTargetSampleCount();
        }
        RWStructuredBuffer<uint> outBuf1 : register(u1);
        float4 ps_rtv(uint cov : SV_Coverage) : SV_Target0 {
          InterlockedMax(outBuf1[0], cov);
          outBuf1[1] = GetRenderTargetSampleCount();
          return float4(1.0, 0.0, 0.0, 1.0);
        }
      )";

      Microsoft::WRL::ComPtr<ID3DBlob> vsBlob, psUavBlob, psRtvBlob, errBlob;
      bool compiled = SUCCEEDED(D3DCompile(kCovHlsl, std::strlen(kCovHlsl), "vs_full", nullptr, nullptr, "vs_full", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob, &errBlob))
                   && SUCCEEDED(D3DCompile(kCovHlsl, std::strlen(kCovHlsl), "ps_uav", nullptr, nullptr, "ps_uav", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psUavBlob, &errBlob))
                   && SUCCEEDED(D3DCompile(kCovHlsl, std::strlen(kCovHlsl), "ps_rtv", nullptr, nullptr, "ps_rtv", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psRtvBlob, &errBlob));

      Microsoft::WRL::ComPtr<ID3D11VertexShader> covVs;
      Microsoft::WRL::ComPtr<ID3D11PixelShader> covPsUav, covPsRtv;
      Microsoft::WRL::ComPtr<ID3D11Buffer> uavBuf, readBuf;
      Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
      Microsoft::WRL::ComPtr<ID3D11Texture2D> rtvTex;
      Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv1x;

      D3D11_BUFFER_DESC uavBufDesc = { };
      uavBufDesc.ByteWidth           = 16u;
      uavBufDesc.Usage               = D3D11_USAGE_DEFAULT;
      uavBufDesc.BindFlags           = D3D11_BIND_UNORDERED_ACCESS;
      uavBufDesc.MiscFlags           = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
      uavBufDesc.StructureByteStride = sizeof(uint32_t);

      D3D11_BUFFER_DESC readBufDesc = { };
      readBufDesc.ByteWidth      = 16u;
      readBufDesc.Usage          = D3D11_USAGE_STAGING;
      readBufDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

      D3D11_TEXTURE2D_DESC rtv1xDesc = { };
      rtv1xDesc.Width            = 16u;
      rtv1xDesc.Height           = 16u;
      rtv1xDesc.MipLevels        = 1u;
      rtv1xDesc.ArraySize        = 1u;
      rtv1xDesc.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
      rtv1xDesc.SampleDesc.Count = 1u;
      rtv1xDesc.Usage            = D3D11_USAGE_DEFAULT;
      rtv1xDesc.BindFlags        = D3D11_BIND_RENDER_TARGET;

      bool ready = compiled
                && SUCCEEDED(d3d->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &covVs))
                && SUCCEEDED(d3d->CreatePixelShader(psUavBlob->GetBufferPointer(), psUavBlob->GetBufferSize(), nullptr, &covPsUav))
                && SUCCEEDED(d3d->CreatePixelShader(psRtvBlob->GetBufferPointer(), psRtvBlob->GetBufferSize(), nullptr, &covPsRtv))
                && SUCCEEDED(d3d->CreateBuffer(&uavBufDesc, nullptr, &uavBuf))
                && SUCCEEDED(d3d->CreateBuffer(&readBufDesc, nullptr, &readBuf))
                && SUCCEEDED(d3d->CreateUnorderedAccessView(uavBuf.Get(), nullptr, &uav))
                && SUCCEEDED(d3d->CreateTexture2D(&rtv1xDesc, nullptr, &rtvTex))
                && SUCCEEDED(d3d->CreateRenderTargetView(rtvTex.Get(), nullptr, &rtv1x));

      Check(ready, "BD-452: create SV_Coverage / ForcedSampleCount GPU test resources");

      if (ready) {
        auto readTwoUints = [&] (uint32_t& a, uint32_t& b) -> bool {
          ctx->CopyResource(readBuf.Get(), uavBuf.Get());
          D3D11_MAPPED_SUBRESOURCE m = { };
          if (FAILED(ctx->Map(readBuf.Get(), 0u, D3D11_MAP_READ, 0u, &m)))
            return false;
          const uint32_t* p = static_cast<const uint32_t*>(m.pData);
          a = p[0];
          b = p[1];
          ctx->Unmap(readBuf.Get(), 0u);
          return true;
        };

        const UINT zeroClear[4] = { 0u, 0u, 0u, 0u };
        const D3D11_VIEWPORT vp16 = { 0.0f, 0.0f, 16.0f, 16.0f, 0.0f, 1.0f };

        // Case 1: RS2 UAV-only ForcedSampleCount=8 + ConservativeRaster=ON
        D3D11_RASTERIZER_DESC2 rd2 = { };
        rd2.FillMode           = D3D11_FILL_SOLID;
        rd2.CullMode           = D3D11_CULL_NONE;
        rd2.DepthClipEnable    = TRUE;
        rd2.ForcedSampleCount  = 8u;
        rd2.ConservativeRaster = D3D11_CONSERVATIVE_RASTERIZATION_MODE_ON;
        Microsoft::WRL::ComPtr<ID3D11RasterizerState2> rs2Cr8;

        D3D11_RASTERIZER_DESC1 rd1 = { };
        rd1.FillMode          = D3D11_FILL_SOLID;
        rd1.CullMode          = D3D11_CULL_NONE;
        rd1.DepthClipEnable   = TRUE;
        rd1.ForcedSampleCount = 8u;
        Microsoft::WRL::ComPtr<ID3D11RasterizerState1> rs1F8;

        if (CheckHr(d3d3->CreateRasterizerState2(&rd2, &rs2Cr8), "BD-452: CreateRasterizerState2(Forced=8, CR=ON)")
         && CheckHr(d3d1->CreateRasterizerState1(&rd1, &rs1F8), "BD-452: CreateRasterizerState1(Forced=8)")) {
          ID3D11UnorderedAccessView* uavs[] = { uav.Get() };
          ctx->IASetInputLayout(nullptr);
          ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
          ctx->VSSetShader(covVs.Get(), nullptr, 0u);
          ctx->PSSetShader(covPsUav.Get(), nullptr, 0u);
          ctx->RSSetViewports(1u, &vp16);

          ctx->ClearUnorderedAccessViewUint(uav.Get(), zeroClear);
          ctx->OMSetRenderTargetsAndUnorderedAccessViews(0u, nullptr, nullptr, 0u, 1u, uavs, nullptr);
          ctx->RSSetState(rs2Cr8.Get());
          ctx->Draw(3u, 0u);

          uint32_t cov = 0u, sc = 0u;
          Check(readTwoUints(cov, sc) && cov == 0xFFu && sc == 8u,
            "BD-452: UAV-only RS2(Forced=8, CR=ON) produces SV_Coverage=255 and GetRenderTargetSampleCount()=8");
          std::printf("      BD-452: UAV-only RS2(Forced=8, CR=ON) -> SV_Coverage=0x%X (%u) sampleCount=%u\n", cov, cov, sc);

          // Case 2: RS1 UAV-only ForcedSampleCount=8 (tests PromoteDesc fix on real GPU!)
          ctx->ClearUnorderedAccessViewUint(uav.Get(), zeroClear);
          ctx->RSSetState(rs1F8.Get());
          ctx->Draw(3u, 0u);

          cov = 0u; sc = 0u;
          Check(readTwoUints(cov, sc) && cov == 0xFFu && sc == 8u,
            "BD-452: UAV-only RS1(Forced=8) produces SV_Coverage=255 and GetRenderTargetSampleCount()=8");
          std::printf("      BD-452: UAV-only RS1(Forced=8) -> SV_Coverage=0x%X (%u) sampleCount=%u\n", cov, cov, sc);

          // Case 3: 1x RTV + ForcedSampleCount=8 + CR=ON on standard driver (no TIR contract advertised)
          ID3D11RenderTargetView* rtvs[] = { rtv1x.Get() };
          ctx->ClearUnorderedAccessViewUint(uav.Get(), zeroClear);
          ctx->PSSetShader(covPsRtv.Get(), nullptr, 0u);
          ctx->OMSetRenderTargetsAndUnorderedAccessViews(1u, rtvs, nullptr, 1u, 1u, uavs, nullptr);
          ctx->RSSetState(rs2Cr8.Get());
          ctx->Draw(3u, 0u);

          cov = 0u; sc = 0u;
          Check(readTwoUints(cov, sc) && sc == 8u,
            "BD-452: 1x RTV + ForcedSampleCount=8 reports GetRenderTargetSampleCount()=8");
          std::printf("      BD-452: 1x RTV + Forced=8 (default device) -> SV_Coverage=0x%X sampleCount=%u tirStructs=%u\n",
            cov, sc, g_tirStructsSeen.load());
          Check(g_tirStructsSeen.load() == 0u,
            "BD-452: default device without BC-250 TIR contract never chains 0x7fbc2503 (VVL / portable)");

          // Restore clean OM/RS state before subsequent checks
          ctx->OMSetRenderTargetsAndUnorderedAccessViews(0u, nullptr, nullptr, 0u, 0u, nullptr, nullptr);
          ctx->RSSetState(nullptr);
        }
      }
    }
  }

  // ---- Wave 4B-1: multi-draw batching (count == 1 vs count > 1) and chunk-pinned Map(DISCARD) lifetime ----
  {
    D3D11_BUFFER_DESC cbDesc = { };
    cbDesc.ByteWidth      = 64u;
    cbDesc.Usage          = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    // Create 6 dynamic CBs (> InlinePinnedBufferCount = 4) to exercise both
    // the chunk-pinned fast path and its overflow fallback in one CS chunk,
    // plus Release()-before-Flush() lifetime safety on pinned CBs.
    Microsoft::WRL::ComPtr<ID3D11Buffer> cbs[6];
    bool allCreated = true;
    for (UINT i = 0u; i < 6u; i++) {
      if (FAILED(d3d->CreateBuffer(&cbDesc, nullptr, &cbs[i])))
        allCreated = false;
    }

    Check(allCreated, "Wave 4B-1: create 6 dynamic constant buffers");
    if (allCreated) {
      ID3D11RenderTargetView* rtvs[] = { rtv.Get() };
      UINT offset0 = 0u;
      D3D11_VIEWPORT vpW = { 0.0f, 0.0f, float(W), float(H), 0.0f, 1.0f };
      ctx->OMSetRenderTargets(1u, rtvs, nullptr);
      ctx->RSSetViewports(1u, &vpW);
      ctx->IASetInputLayout(layout.Get());
      ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      ID3D11Buffer* vbRaw = vb.Get();
      ctx->IASetVertexBuffers(0u, 1u, &vbRaw, &stride, &offset0);
      ctx->VSSetShader(vs.Get(), nullptr, 0u);
      ctx->PSSetShader(ps.Get(), nullptr, 0u);

      // Single draw (count == 1) leaves m_csChunk non-empty, followed by 6 consecutive
      // identical-state draws batched into DxvkContext::drawMultiGeneric (count > 1).
      ctx->Draw(3u, 0u);
      for (UINT d = 0u; d < 6u; d++)
        ctx->Draw(3u, 0u);

      // Interleave Map(WRITE_DISCARD) across all 6 CBs (repeat CB 0 twice for pin hit,
      // overflow pin table at CB 4 & 5) while m_csChunk is non-empty.
      bool allMapped = true;
      for (UINT i = 0u; i < 6u; i++) {
        D3D11_MAPPED_SUBRESOURCE m = { };
        if (FAILED(ctx->Map(cbs[i].Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &m)))
          allMapped = false;
        else {
          std::memset(m.pData, int(i + 1u), 64u);
          ctx->Unmap(cbs[i].Get(), 0u);
        }
        ID3D11Buffer* cbRaw = cbs[i].Get();
        ctx->VSSetConstantBuffers(0u, 1u, &cbRaw);
        ctx->Draw(3u, 0u);
      }

      // Repeat Map(WRITE_DISCARD) on pinned CB 0..2 and immediately Release() them
      // BEFORE Flush() to prove chunk-pinned DxvkBuffer lifetimes survive Release().
      ID3D11Buffer* nullCb = nullptr;
      ctx->VSSetConstantBuffers(0u, 1u, &nullCb);
      for (UINT i = 0u; i < 3u; i++) {
        D3D11_MAPPED_SUBRESOURCE m = { };
        if (FAILED(ctx->Map(cbs[i].Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &m)))
          allMapped = false;
        else {
          std::memset(m.pData, 0x5A, 64u);
          ctx->Unmap(cbs[i].Get(), 0u);
        }
        cbs[i].Reset();
      }

      ctx->Flush();
      Check(allMapped && d3d->GetDeviceRemovedReason() == S_OK,
        "Wave 4B-1: drawMultiGeneric + chunk-pinned Map(DISCARD) overflow + Release-before-Flush");
    }
  }

  // ---- Wave 4B-2B: Small Dynamic CB Linear Bump Ring (>2048 draws, multi-threaded deferred, NO_OVERWRITE, Copy/Update, MemoryReporter toggle) ----
  {
    const char* bumpHlsl = R"(
      cbuffer BumpCb : register(b0) {
        float4 c0;
        float4 c1;
        float4 pad[14];
      };
      float4 vs(uint vid : SV_VertexID) : SV_Position {
        float2 p = float2((vid == 2u) ? 3.0f : -1.0f, (vid == 1u) ? 3.0f : -1.0f);
        return float4(p, 0.0f, 1.0f);
      }
      float4 ps() : SV_Target {
        return float4(c0.x, c0.y, c1.x, c1.y);
      }
    )";

    DdiShader bumpVsDdi, bumpPsDdi;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> bumpVs;
    Microsoft::WRL::ComPtr<ID3D11PixelShader>  bumpPs;
    BC250_DXVK_SHADER_DESC bVsDesc = { }, bPsDesc = { };
    bool bumpReady = CompileDdi(bumpHlsl, "vs", "vs_5_0", &bumpVsDdi)
                  && CompileDdi(bumpHlsl, "ps", "ps_5_0", &bumpPsDdi);
    if (bumpReady) {
      bVsDesc = MakeDesc(bumpVsDdi);
      bPsDesc = MakeDesc(bumpPsDdi);
      bumpReady = SUCCEEDED(engine->CreateShader(&bVsDesc, IID_PPV_ARGS(&bumpVs)))
               && SUCCEEDED(engine->CreateShader(&bPsDesc, IID_PPV_ARGS(&bumpPs)));
    }

    D3D11_TEXTURE2D_DESC rtBDesc = { };
    rtBDesc.Width          = 32u;
    rtBDesc.Height         = 1u;
    rtBDesc.MipLevels      = 1u;
    rtBDesc.ArraySize      = 1u;
    rtBDesc.Format         = DXGI_FORMAT_R8G8B8A8_UNORM;
    rtBDesc.SampleDesc     = { 1u, 0u };
    rtBDesc.Usage          = D3D11_USAGE_DEFAULT;
    rtBDesc.BindFlags      = D3D11_BIND_RENDER_TARGET;

    D3D11_TEXTURE2D_DESC stgBDesc = rtBDesc;
    stgBDesc.Usage          = D3D11_USAGE_STAGING;
    stgBDesc.BindFlags      = 0u;
    stgBDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    D3D11_BUFFER_DESC ibDesc = { };
    ibDesc.ByteWidth = sizeof(uint16_t) * 3u;
    ibDesc.Usage     = D3D11_USAGE_IMMUTABLE;
    ibDesc.BindFlags = D3D11_BIND_INDEX_BUFFER;
    uint16_t ibInitData[3] = { 0u, 1u, 2u };
    D3D11_SUBRESOURCE_DATA ibInit = { ibInitData, 0u, 0u };

    D3D11_BUFFER_DESC cbBDesc = { };
    cbBDesc.ByteWidth      = 256u;
    cbBDesc.Usage          = D3D11_USAGE_DYNAMIC;
    cbBDesc.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
    cbBDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    Microsoft::WRL::ComPtr<ID3D11Texture2D>        rtB, stgB;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtvB;
    Microsoft::WRL::ComPtr<ID3D11Buffer>           ibB, cbB;
    if (bumpReady) {
      bumpReady = SUCCEEDED(d3d->CreateTexture2D(&rtBDesc, nullptr, &rtB))
               && SUCCEEDED(d3d->CreateRenderTargetView(rtB.Get(), nullptr, &rtvB))
               && SUCCEEDED(d3d->CreateTexture2D(&stgBDesc, nullptr, &stgB))
               && SUCCEEDED(d3d->CreateBuffer(&ibDesc, &ibInit, &ibB))
               && SUCCEEDED(d3d->CreateBuffer(&cbBDesc, nullptr, &cbB));
    }

    auto readBumpPixels = [&] (uint32_t outPx[32]) -> bool {
      ctx->CopyResource(stgB.Get(), rtB.Get());
      D3D11_MAPPED_SUBRESOURCE mapped = { };
      if (FAILED(ctx->Map(stgB.Get(), 0u, D3D11_MAP_READ, 0u, &mapped)))
        return false;
      std::memcpy(outPx, mapped.pData, sizeof(uint32_t) * 32u);
      ctx->Unmap(stgB.Get(), 0u);
      return true;
    };

    auto nearByte = [] (uint32_t px, uint32_t shift, uint32_t expect) -> bool {
      int got = int((px >> shift) & 0xFFu);
      return std::abs(got - int(expect)) <= 2;
    };

    Check(bumpReady, "Wave 4B-2B: create bump-ring test shaders and targets");
    if (bumpReady) {
      // (a) >2048 Map(WRITE_DISCARD) + DrawIndexed crossing multiple 512 KiB slab boundaries.
      const float clear0[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
      ID3D11RenderTargetView* rtvsB[] = { rtvB.Get() };
      ID3D11Buffer* cbRawB = cbB.Get();
      ctx->ClearRenderTargetView(rtvB.Get(), clear0);
      ctx->OMSetRenderTargets(1u, rtvsB, nullptr);
      ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
      ctx->OMSetDepthStencilState(nullptr, 0u);
      ctx->RSSetState(nullptr);
      ctx->IASetInputLayout(nullptr);
      ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      ctx->IASetIndexBuffer(ibB.Get(), DXGI_FORMAT_R16_UINT, 0u);
      ctx->VSSetShader(bumpVs.Get(), nullptr, 0u);
      ctx->PSSetShader(bumpPs.Get(), nullptr, 0u);
      ctx->PSSetConstantBuffers(0u, 1u, &cbRawB);

      bool multiSlabMapOk = true;
      constexpr UINT TotalDraws = 2500u;
      for (UINT i = 0u; i < TotalDraws; i++) {
        D3D11_MAPPED_SUBRESOURCE m = { };
        if (FAILED(ctx->Map(cbB.Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &m))) {
          multiSlabMapOk = false;
          break;
        }
        float* f = static_cast<float*>(m.pData);
        std::memset(f, 0, 256u);
        UINT pxSlot = 0u;
        if (i == 0u)         { pxSlot = 0u; f[0] = 0.2f; f[1] = 0.4f; f[4] = 0.6f; f[5] = 0.8f; }
        else if (i == 1024u) { pxSlot = 1u; f[0] = 0.8f; f[1] = 0.2f; f[4] = 0.4f; f[5] = 0.6f; }
        else if (i == 2048u) { pxSlot = 2u; f[0] = 0.6f; f[1] = 0.8f; f[4] = 0.2f; f[5] = 0.4f; }
        else if (i == 2499u) { pxSlot = 3u; f[0] = 0.4f; f[1] = 0.6f; f[4] = 0.8f; f[5] = 0.2f; }
        else                 { pxSlot = 31u; f[0] = 1.0f; f[1] = 1.0f; f[4] = 1.0f; f[5] = 1.0f; }
        ctx->Unmap(cbB.Get(), 0u);

        D3D11_VIEWPORT vp = { float(pxSlot), 0.0f, 1.0f, 1.0f, 0.0f, 1.0f };
        ctx->RSSetViewports(1u, &vp);
        ctx->DrawIndexed(3u, 0u, 0);
      }

      uint32_t px[32] = { };
      bool multiSlabPxOk = multiSlabMapOk && readBumpPixels(px)
        && nearByte(px[0], 0u, 51u)  && nearByte(px[0], 8u, 102u) && nearByte(px[0], 16u, 153u) && nearByte(px[0], 24u, 204u)
        && nearByte(px[1], 0u, 204u) && nearByte(px[1], 8u, 51u)  && nearByte(px[1], 16u, 102u) && nearByte(px[1], 24u, 153u)
        && nearByte(px[2], 0u, 153u) && nearByte(px[2], 8u, 204u) && nearByte(px[2], 16u, 51u)  && nearByte(px[2], 24u, 102u)
        && nearByte(px[3], 0u, 102u) && nearByte(px[3], 8u, 153u) && nearByte(px[3], 16u, 204u) && nearByte(px[3], 24u, 51u);
      Check(multiSlabPxOk, "Wave 4B-2B: 2500 Map(DISCARD)+DrawIndexed across multiple 512 KiB slabs match GPU pixels");

      // (b) Map(WRITE_NO_OVERWRITE) after Map(WRITE_DISCARD) on bump-ring CB.
      bool noOverwriteOk = false;
      {
        D3D11_MAPPED_SUBRESOURCE m1 = { }, m2 = { };
        if (SUCCEEDED(ctx->Map(cbB.Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &m1))) {
          float* f1 = static_cast<float*>(m1.pData);
          std::memset(f1, 0, 256u);
          f1[0] = 0.25f; f1[1] = 0.75f;
          ctx->Unmap(cbB.Get(), 0u);
          if (SUCCEEDED(ctx->Map(cbB.Get(), 0u, D3D11_MAP_WRITE_NO_OVERWRITE, 0u, &m2))) {
            float* f2 = static_cast<float*>(m2.pData);
            f2[4] = 0.50f; f2[5] = 1.00f;
            ctx->Unmap(cbB.Get(), 0u);

            D3D11_VIEWPORT vp = { 4.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f };
            ctx->RSSetViewports(1u, &vp);
            ctx->DrawIndexed(3u, 0u, 0);

            if (readBumpPixels(px)) {
              noOverwriteOk = (m1.pData == m2.pData)
                && nearByte(px[4], 0u, 64u) && nearByte(px[4], 8u, 191u)
                && nearByte(px[4], 16u, 128u) && nearByte(px[4], 24u, 255u);
            }
          }
        }
      }
      Check(noOverwriteOk, "Wave 4B-2B: Map(WRITE_NO_OVERWRITE) after Map(DISCARD) on bump-ring CB");

      // (c) CopyResource from bump-ring CB to staging buffer + UpdateSubresource onto default CB.
      bool copyUpdateOk = false;
      {
        D3D11_BUFFER_DESC stgCbDesc = { 256u, D3D11_USAGE_STAGING, 0u, D3D11_CPU_ACCESS_READ, 0u, 0u };
        D3D11_BUFFER_DESC defCbDesc = { 256u, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0u, 0u, 0u };
        Microsoft::WRL::ComPtr<ID3D11Buffer> stgCb, defCb;
        if (SUCCEEDED(d3d->CreateBuffer(&stgCbDesc, nullptr, &stgCb))
         && SUCCEEDED(d3d->CreateBuffer(&defCbDesc, nullptr, &defCb))) {
          D3D11_MAPPED_SUBRESOURCE m = { };
          if (SUCCEEDED(ctx->Map(cbB.Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &m))) {
            uint32_t expected[64];
            for (uint32_t k = 0u; k < 64u; k++) expected[k] = 0x4B2B0000u | k;
            std::memcpy(m.pData, expected, sizeof(expected));
            ctx->Unmap(cbB.Get(), 0u);

            ctx->CopyResource(stgCb.Get(), cbB.Get());
            D3D11_MAPPED_SUBRESOURCE rm = { };
            bool copyMatches = false;
            if (SUCCEEDED(ctx->Map(stgCb.Get(), 0u, D3D11_MAP_READ, 0u, &rm))) {
              copyMatches = std::memcmp(rm.pData, expected, sizeof(expected)) == 0;
              ctx->Unmap(stgCb.Get(), 0u);
            }

            // UpdateSubresource on default CB + CopyResource back to staging
            uint32_t upd[64];
            for (uint32_t k = 0u; k < 64u; k++) upd[k] = 0x55AA0000u | (63u - k);
            ctx->UpdateSubresource(defCb.Get(), 0u, nullptr, upd, 0u, 0u);
            ctx->CopyResource(stgCb.Get(), defCb.Get());
            bool updMatches = false;
            if (SUCCEEDED(ctx->Map(stgCb.Get(), 0u, D3D11_MAP_READ, 0u, &rm))) {
              updMatches = std::memcmp(rm.pData, upd, sizeof(upd)) == 0;
              ctx->Unmap(stgCb.Get(), 0u);
            }
            copyUpdateOk = copyMatches && updMatches;
          }
        }
      }
      Check(copyUpdateOk, "Wave 4B-2B: CopyResource from bump-ring CB + UpdateSubresource parity");

      // (d) Multi-threaded D3D11DeferredContext Map(WRITE_DISCARD) + FinishCommandList + ExecuteCommandList.
      bool deferredOk = false;
      {
        constexpr UINT NumThreads = 4u;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> defCtx[NumThreads];
        Microsoft::WRL::ComPtr<ID3D11Buffer>        defCb[NumThreads];
        Microsoft::WRL::ComPtr<ID3D11CommandList>   cmdLists[NumThreads];
        bool created = true;
        for (UINT t = 0u; t < NumThreads; t++) {
          if (FAILED(d3d->CreateDeferredContext(0u, &defCtx[t]))
           || FAILED(d3d->CreateBuffer(&cbBDesc, nullptr, &defCb[t])))
            created = false;
        }

        if (created) {
          std::atomic<bool> threadFail{ false };
          std::vector<std::thread> workers;
          for (UINT t = 0u; t < NumThreads; t++) {
            workers.emplace_back([&, t] {
              t_secondCaller = true;
              ID3D11DeviceContext* dc = defCtx[t].Get();
              ID3D11RenderTargetView* drtv[] = { rtvB.Get() };
              ID3D11Buffer* dcb = defCb[t].Get();
              dc->OMSetRenderTargets(1u, drtv, nullptr);
              dc->IASetInputLayout(nullptr);
              dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
              dc->IASetIndexBuffer(ibB.Get(), DXGI_FORMAT_R16_UINT, 0u);
              dc->VSSetShader(bumpVs.Get(), nullptr, 0u);
              dc->PSSetShader(bumpPs.Get(), nullptr, 0u);
              dc->PSSetConstantBuffers(0u, 1u, &dcb);
              D3D11_VIEWPORT vp = { float(10u + t), 0.0f, 1.0f, 1.0f, 0.0f, 1.0f };
              dc->RSSetViewports(1u, &vp);

              for (UINT i = 0u; i < 600u; i++) {
                D3D11_MAPPED_SUBRESOURCE dm = { };
                if (FAILED(dc->Map(dcb, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &dm))) {
                  threadFail.store(true);
                  return;
                }
                float* f = static_cast<float*>(dm.pData);
                std::memset(f, 0, 256u);
                if (i == 599u) {
                  f[0] = float(t + 1u) * 0.2f;
                  f[1] = 1.0f - float(t + 1u) * 0.2f;
                  f[4] = 0.5f;
                  f[5] = 0.75f;
                }
                dc->Unmap(dcb, 0u);
                dc->DrawIndexed(3u, 0u, 0);
              }

              if (FAILED(dc->FinishCommandList(FALSE, &cmdLists[t])))
                threadFail.store(true);
            });
          }
          for (auto& w : workers) w.join();

          if (!threadFail.load()) {
            for (UINT t = 0u; t < NumThreads; t++)
              ctx->ExecuteCommandList(cmdLists[t].Get(), FALSE);

            if (readBumpPixels(px)) {
              deferredOk = true;
              for (UINT t = 0u; t < NumThreads; t++) {
                uint32_t expR = uint32_t(float(t + 1u) * 0.2f * 255.0f + 0.5f);
                uint32_t expG = uint32_t((1.0f - float(t + 1u) * 0.2f) * 255.0f + 0.5f);
                if (!nearByte(px[10u + t], 0u, expR) || !nearByte(px[10u + t], 8u, expG)
                 || !nearByte(px[10u + t], 16u, 128u) || !nearByte(px[10u + t], 24u, 191u))
                  deferredOk = false;
              }
            }
          }
        }
      }
      Check(deferredOk, "Wave 4B-2B: 4-thread D3D11DeferredContext Map(DISCARD)+Finish+Execute matches GPU pixels");

      // (e) PrepareOffer must refuse a shared bump-ring slab CB (S_FALSE) and keep its mapping live.
      {
        Microsoft::WRL::ComPtr<IBc250DxvkDevice5> engine5Offer;
        if (SUCCEEDED(engine->QueryInterface(IID_PPV_ARGS(&engine5Offer)))) {
          D3D11_MAPPED_SUBRESOURCE mBefore = { }, mAfter = { };
          bool mappedBefore = SUCCEEDED(ctx->Map(cbB.Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mBefore));
          if (mappedBefore) ctx->Unmap(cbB.Get(), 0u);
          ctx->Flush();

          BC250_DXVK_OFFER_MEMORY offerMem[4] = { };
          UINT offerCount = 99u;
          HRESULT offerHr = engine5Offer->PrepareOffer(cbB.Get(), 4u, offerMem, &offerCount);

          bool mappedAfter = SUCCEEDED(ctx->Map(cbB.Get(), 0u, D3D11_MAP_WRITE_NO_OVERWRITE, 0u, &mAfter));
          if (mappedAfter) ctx->Unmap(cbB.Get(), 0u);

          Check(mappedBefore && offerHr == S_FALSE && offerCount == 0u
             && mappedAfter && mAfter.pData != nullptr && mAfter.pData == mBefore.pData
             && d3d->GetDeviceRemovedReason() == S_OK,
            "Wave 4B-2B: PrepareOffer refuses shared bump-ring CB (S_FALSE) and preserves mapping");
        }
      }

      // (f) Mid-frame dynamic MemoryReporter::SetReporting(TRUE) toggle while tracked CB is on bump ring.
      {
        Microsoft::WRL::ComPtr<IBc250DxvkDevice6> engine6Toggle;
        if (SUCCEEDED(engine->QueryInterface(IID_PPV_ARGS(&engine6Toggle)))) {
          constexpr UINT64 ToggleCookie = 0x4B2B9999ull;
          shell.TakeMemoryEvents();
          engine6Toggle->SetMemoryReporting(FALSE);
          HRESULT trHr = engine6Toggle->TrackResourceMemory(cbB.Get(), ToggleCookie);

          D3D11_MAPPED_SUBRESOURCE m = { };
          bool mappedBefore = SUCCEEDED(ctx->Map(cbB.Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &m));
          if (mappedBefore) ctx->Unmap(cbB.Get(), 0u);
          bool mappedBefore2 = SUCCEEDED(ctx->Map(cbB.Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &m));
          if (mappedBefore2) ctx->Unmap(cbB.Get(), 0u);

          bool noEventsOff = shell.TakeMemoryEvents().empty();
          engine6Toggle->SetMemoryReporting(TRUE);
          engine6Toggle->ReportMemory();
          auto rundownEvs = shell.TakeMemoryEvents();

          bool sawRundown = false;
          BC250_DXVK_MEMORY_EVENT rundownMatch = { };
          for (const auto& ev : rundownEvs) {
            if (ev.Resource == ToggleCookie && ev.Kind == BC250_DXVK_MEMORY_EVENT_RUNDOWN) {
              sawRundown = (ev.Size == 256u && ev.Allocation != 0u);
              rundownMatch = ev;
            }
          }

          // Next Map(DISCARD) must bypass bump ring and emit MAP then UNMAP matching rundownMatch.
          bool mappedAfter = SUCCEEDED(ctx->Map(cbB.Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &m));
          if (mappedAfter) ctx->Unmap(cbB.Get(), 0u);
          ctx->Flush();
          auto liveEvs = shell.TakeMemoryEvents();
          bool sawMap = false, sawUnmapMatching = false;
          for (const auto& ev : liveEvs) {
            if (ev.Resource != ToggleCookie) continue;
            if (ev.Kind == BC250_DXVK_MEMORY_EVENT_MAP && ev.Size == 256u && !sawUnmapMatching)
              sawMap = true;
            if (ev.Kind == BC250_DXVK_MEMORY_EVENT_UNMAP
             && ev.Allocation == rundownMatch.Allocation
             && ev.Offset == rundownMatch.Offset
             && ev.Size == 256u)
              sawUnmapMatching = true;
          }

          engine6Toggle->SetMemoryReporting(FALSE);
          engine6Toggle->TrackResourceMemory(cbB.Get(), 0u);
          shell.TakeMemoryEvents();

          Check(trHr == S_OK && mappedBefore && mappedBefore2 && mappedAfter
             && noEventsOff && sawRundown && sawMap && sawUnmapMatching
             && d3d->GetDeviceRemovedReason() == S_OK,
            "Wave 4B-2B: dynamic MemoryReporter toggle mid-frame produces exact RUNDOWN + MAP/UNMAP pair");
        }
      }

      ctx->OMSetRenderTargets(0u, nullptr, nullptr);
      ctx->PSSetConstantBuffers(0u, 0u, nullptr);
      ctx->Flush();
    }
  }

  if (bench)
    RunBench(engine, d3d.Get(), ctx.Get(), rt.Get(), rtv.Get(), layout.Get(), vb.Get(), stride, W);

  if (benchTiling) {
    Microsoft::WRL::ComPtr<IBc250DxvkDevice2> engine2;

    if (CheckHr(engine->QueryInterface(IID_PPV_ARGS(&engine2)), "tiling bench: QueryInterface IBc250DxvkDevice2"))
      RunTilingBench(vk, physDev, device, memProps, engine2.Get(), d3d.Get(), ctx.Get());
  }

  if (benchShaders)
    RunShaderBench(engine, d3d.Get(), ctx.Get(), benchShaders, benchPattern);

  // ---- threads and submissions ----
  // A start module only ever proves a thread is the engine's: a std::thread starts in ucrtbase.dll, and
  // loaders and layers start their own. The Vulkan call census after teardown is the E2 criterion. Since r9 the
  // engine runs threads that make no Vulkan call: DXVK's pipeline workers, which translate shaders (dxvk-shader-*),
  // and the shader cache's writer (dxvk-cache). None of them may outlive the final Release (below).
  std::set<DWORD> threadsAfter = ProcessThreads();
  uint32_t engineThreads = 0u, otherEngineThreads = 0u;
  std::map<std::string, uint32_t> engineThreadNames;
  const ULONGLONG nameDeadline = GetTickCount64() + ThreadNameWaitMs;

  for (DWORD tid : threadsAfter) {
    if (threadsBefore.count(tid))
      continue;

    std::string module = ModuleOf(ThreadStartAddress(tid));

    if (_stricmp(module.c_str(), "amdgpu_wddm_dxvk.dll") != 0) {
      std::printf("      new thread %lu starts in %s\n", static_cast<unsigned long>(tid), module.c_str());
      continue;
    }

    std::string name = EngineThreadName(tid, nameDeadline);
    engineThreads++;
    engineThreadNames[name]++;

    if (name.rfind("dxvk-shader-", 0u) != 0u)
      otherEngineThreads++;
  }

  for (const auto& entry : engineThreadNames)
    std::printf("      new threads in amdgpu_wddm_dxvk.dll named \"%s\": %u\n", entry.first.c_str(), entry.second);

  std::printf("      queue lock calls %u, from other threads %u\n", shell.lockCalls.load(), shell.foreignCalls.load());
  Check(shell.lockCalls.load() > 0u, "the engine brackets queue submissions with QueueLock");
  Check(shell.foreignCalls.load() == 0u, "every QueueLock call came from the calling thread (E2)");

  // An engine without translation on workers starts no thread at all; one with them starts only those (and, r9,
  // the cache writer). The Vulkan call census is the E2 criterion either way.
  std::printf("      %u new threads in amdgpu_wddm_dxvk.dll\n", engineThreads);
  Check(otherEngineThreads == 0u, "the engine's own threads are shader translation workers; no cache writer thread");

  // ---- BD-327 diagnostics: the stats line of a device goes to that device's own Log ----
  // A second device made and released while the first one lives. The process's first sink is the first device's,
  // and the stats line of the second device must still reach the second device's Shell, not the first one's.
  {
    auto countStats = [] (const Shell& s) {
      size_t n = 0u;
      for (const auto& line : s.lines)
        n += line.find("amdgpu_wddm_dxvk: Shader stats:") != std::string::npos ? 1u : 0u;
      return n;
    };

    Shell side;
    InitializeCriticalSection(&side.queueLock);
    side.mainThread = GetCurrentThreadId();

    BC250_DXVK_SHELL_SERVICES sideServices = services;
    sideServices.Shell = &side;

    BC250_DXVK_DEVICE_CREATE_INFO sideInfo = createInfo;
    sideInfo.Services = &sideServices;

    const size_t firstBefore = countStats(shell);
    IBc250DxvkDevice* engineSide = nullptr;

    // The engine writes info lines only at DXVK_LOG_LEVEL info or below (the default)
    char levelEnv[16] = { };
    const DWORD levelLen = GetEnvironmentVariableA("DXVK_LOG_LEVEL", levelEnv, sizeof(levelEnv));
    const bool infoLines = !levelLen || levelLen >= sizeof(levelEnv) || !_stricmp(levelEnv, "info") || !_stricmp(levelEnv, "debug") || !_stricmp(levelEnv, "trace");

    if (CheckHr(funcs.CreateDevice(&sideInfo, &engineSide), "stats sink: a second live device")) {
      Check(engineSide->Release() == 0u, "stats sink: the second device's final Release reports no leaked references");

      if (!infoLines) {
        std::printf("      stats sink: DXVK_LOG_LEVEL=%s, no info lines: the sink checks are skipped\n", levelEnv);
      } else {
        Check(countStats(side) == 1u, "stats sink: the second device's stats line reaches its own Shell");
        Check(countStats(shell) == firstBefore, "stats sink: the first device's Shell gets no stats line of the second device");
        Check(StatValue(side.lines, "amdgpu_wddm_dxvk: Shader stats:", "translated") >= 0
           && HasLine(side.lines, "amdgpu_wddm_dxvk: Shader stats: process translated=")
           && HasLine(side.lines, "; device queued="),
          "stats sink: the line labels the translation counts as the process's and the rest as the device's");
      }
    }

    DeleteCriticalSection(&side.queueLock);
  }

  // ---- teardown (E4, E5) ----
  rtv.Reset();
  layout.Reset();
  vs.Reset();
  ps.Reset();
  vb.Reset();
  staging.Reset();
  CheckHr(engine->WaitForResourceIdle(rt.Get()), "WaitForResourceIdle before releasing the imported image");
  rt.Reset();

  // Storage moved within the rotation set, so its images go only after all of its textures
  for (UINT i = 0u; i < RotCount; i++) {
    rotRtv[i].Reset();

    if (rotTex[i])
      engine->WaitForResourceIdle(rotTex[i].Get());

    rotTex[i].Reset();
  }

  ctx.Reset();
  d3d.Reset();

  ULONG remaining = engine->Release();
  Check(remaining == 0u, "final engine Release reports no leaked D3D11 references (E4)");
  const uint32_t linesAtRelease = shell.logLines.load();

  // ---- 1.7 (BD-327): the worker scope ----
  std::printf("      worker scope: %u enters, %u leaves, %u on the calling threads, %u unpaired, %u pipeline "
    "worker threads seen\n", shell.scopeEnters.load(), shell.scopeLeaves.load(), shell.scopeOnCaller.load(),
    shell.scopeUnpaired.load(), engineThreads);
  Check(shell.scopeOnCaller.load() == 0u, "no WorkerScope call on a thread that called the engine (E2, 1.7)");
  Check(shell.scopeEnters.load() >= engineThreads, "each pipeline worker thread entered the worker scope (1.7)");
  {
    std::lock_guard<std::mutex> lock(shell.scopeMutex);
    Check(shell.scopeUnpaired.load() == 0u && shell.scopeThreads.empty()
       && shell.scopeEnters.load() == shell.scopeLeaves.load(),
      "each worker left the scope on its own thread before the final Release returned (1.7)");
  }

  // ---- r9: translation on workers, the shader cache, and the engine's threads ----
  auto printShaderLines = [] (const Shell& s) {
    for (const auto& line : s.lines) {
      if (line.find("amdgpu_wddm_dxvk: Shader stats:") != std::string::npos
       || line.find("Shader cache closed:") != std::string::npos)
        std::printf("      %s\n", line.c_str());
    }
  };

  printShaderLines(shell);

  // BD-373: the final release logs the counts of the offer rule. The test made resources at the threshold
  // (d3d11.offerDedicatedSize, 1 MiB by default) and large staging buffers. Objects that the context state or
  // the memory reporter still holds at the line can stay live, so the check does not require live 0.
  {
    const std::string* memoryLine = nullptr;

    for (const auto& line : shell.lines) {
      if (line.find("amdgpu_wddm_dxvk: Memory stats:") != std::string::npos)
        memoryLine = &line;
    }

    if (!memoryLine) {
      const char* levelEnv = std::getenv("DXVK_LOG_LEVEL");
      Check(levelEnv && *levelEnv && std::string(levelEnv) != "info" && std::string(levelEnv) != "debug"
         && std::string(levelEnv) != "trace", "the final release logs the memory stats line at log level info");
    } else {
      std::printf("      %s\n", memoryLine->c_str());
      auto field = [&] (const char* name) {
        size_t at = memoryLine->find(name);
        return at == std::string::npos ? -1ll : std::atoll(memoryLine->c_str() + at + std::strlen(name));
      };

      Check(field(" offer_dedicated_total=") > 0 && field(" offer_dedicated_peak=") > 0
         && field(" offer_dedicated_peak=") <= field(" offer_dedicated_total=")
         && field(" offer_dedicated_live=") >= 0 && field(" offer_dedicated_live=") <= field(" offer_dedicated_peak=")
         && field(" offer_dedicated_live_mib=") >= 0,
        "memory stats line: the allocations of the offer rule are counted (total, peak, live)");
    }
  }

  // Translation on workers logs its stats line at the final release, with or without the r9 shader cache
  const bool workers = HasLine(shell.lines, "amdgpu_wddm_dxvk: Shader stats:");

  if (workers) {
    const long long translated = StatValue(shell.lines, "amdgpu_wddm_dxvk: Shader stats:", "translated");
    const long long queued     = StatValue(shell.lines, "amdgpu_wddm_dxvk: Shader stats:", "queued");
    const long long onWorkers  = StatValue(shell.lines, "amdgpu_wddm_dxvk: Shader stats:", "on_workers");
    const long long errors     = StatValue(shell.lines, "amdgpu_wddm_dxvk: Shader stats:", "errors");
    const long long cacheHits = StatValue(shell.lines, "Shader cache closed:", "hits");

    if (TranslationOnWorkersOff()) {
      Check(queued == 0, "dxvk.translateShadersOnWorkers = False: no translation goes to a worker");
    } else if (translated == 0 && cacheHits > 0) {
      std::printf("      every shader came from the shader cache (a warm start): nothing to translate\n");
    } else {
      // on_workers counts only the translations that a worker did itself. A draw that needs a shader before a
      // worker has run translates it on the calling thread, so on_workers can be 0 under full CPU load.
      Check(queued > 0, "CreateShader leaves the translation to a pipeline worker");
      std::printf("      translations on workers: %lld of %lld queued\n", onWorkers, queued);

      if (onWorkers == 0)
        std::printf("      the workers did not run before the draws needed the shaders\n");
    }

    Check(errors == 0, "no translation or deferred library compile failed");

    // BD-216: a worker compile that fails goes back to the calling thread and is counted, not logged as an error
    const long long workerFailures = StatValue(shell.lines, "amdgpu_wddm_dxvk: Shader stats:", "worker_failures");
    const long long optimizedOnWorkers = StatValue(shell.lines, "amdgpu_wddm_dxvk: Shader stats:", "optimized_on_workers");

    if (compileMode == CompileMode::RefusedWorkers) {
      Check(workerFailures > 0 && optimizedOnWorkers == 0,
        "the stats line counts the refused worker compiles (worker_failures) and no worker pipeline");
    } else if (compileMode == CompileMode::Workers) {
      Check(workerFailures == 0 && (optimizedOnWorkers > 0 || !drawLinks),
        "the stats line counts optimized pipelines on workers (optimized_on_workers) and no worker failure");
    } else {
      Check(workerFailures == 0 && optimizedOnWorkers == 0, "the stats line counts no compile on workers");
    }


  }

  Check(EngineThreadsSince(threadsBefore).empty(), "no thread of amdgpu_wddm_dxvk.dll outlives the final Release");

  // A second device of the process finds the first device's shaders in the cache: no translation, same pixels
  Check(!cacheProbe.files(".lut").empty() && !cacheProbe.files(".bin").empty(),
    "cache created: both flavours produce the persistent LUT and binary");
  Check(CacheProbe::writeBytes.load()>0 || CacheProbe::binReadBytes.load()>0,
    "cache active: cold writes or warm binary reads observed without log detection");
#ifndef AMDGPU_WDDM_LAB_FLAVOUR
  Check(!std::filesystem::exists(cacheRoot/"forbidden-override"),
    "release ignores the environment cache directory and disable switch");
#endif
  for (unsigned cachePass=0;cachePass<2;++cachePass) {
    if (cachePass) Check(cacheProbe.damageBins(),"cache rejection: corrupt the serialized binary entries");
    CacheProbe::resetCounts();

    Shell warm;
    InitializeCriticalSection(&warm.queueLock);
    warm.mainThread = GetCurrentThreadId();

    BC250_DXVK_SHELL_SERVICES warmServices = services;
    warmServices.Shell = &warm;

    // 1.7: the first pass is a shell before 1.7, whose structure ends before WorkerScope. The engine must accept
    // it and must not read the member behind its end (a wrong pointer there would be called).
    if (!cachePass) {
      warmServices.Size = BC250_DXVK_SHELL_SERVICES_SIZE_1_0;
      warmServices.WorkerScope = reinterpret_cast<void (APIENTRY*)(void*, BOOL)>(uintptr_t(0xdeadbeef));
      warmServices.ResolveMemory = reinterpret_cast<UINT64 (APIENTRY*)(void*, VkDeviceMemory, UINT64*)>(uintptr_t(0xdeadbeef));
      warmServices.MemoryEvents = reinterpret_cast<void (APIENTRY*)(void*, const BC250_DXVK_MEMORY_EVENT*, UINT32)>(uintptr_t(0xdeadbeef));
    }

    BC250_DXVK_DEVICE_CREATE_INFO warmInfo = createInfo;
    warmInfo.Services = &warmServices;

    IBc250DxvkDevice* engineWarm = nullptr;

    if (CheckHr(funcs.CreateDevice(&warmInfo, &engineWarm), "second device: CreateDevice")) {
      Microsoft::WRL::ComPtr<ID3D11Device> d3dWarm;
      Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctxWarm;
      Microsoft::WRL::ComPtr<ID3D11VertexShader> vsWarm;
      Microsoft::WRL::ComPtr<ID3D11PixelShader> psWarm;
      Microsoft::WRL::ComPtr<ID3D11InputLayout> layoutWarm;
      Microsoft::WRL::ComPtr<ID3D11Buffer> vbWarm;
      Microsoft::WRL::ComPtr<ID3D11Texture2D> rtWarm, stagingWarm;
      Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtvWarm;

      D3D11_TEXTURE2D_DESC rtWarmDesc = stDesc;
      rtWarmDesc.Usage          = D3D11_USAGE_DEFAULT;
      rtWarmDesc.BindFlags      = D3D11_BIND_RENDER_TARGET;
      rtWarmDesc.CPUAccessFlags = 0u;

      bool ready = SUCCEEDED(engineWarm->GetD3D11Device(IID_PPV_ARGS(&d3dWarm)))
                && SUCCEEDED(engineWarm->GetImmediateContext(IID_PPV_ARGS(&ctxWarm)))
                && SUCCEEDED(engineWarm->CreateShader(&vsDesc, IID_PPV_ARGS(&vsWarm)))
                && SUCCEEDED(engineWarm->CreateShader(&psDesc, IID_PPV_ARGS(&psWarm)))
                && SUCCEEDED(engineWarm->CreateInputLayout(&layoutDesc, &layoutWarm))
                && SUCCEEDED(d3dWarm->CreateBuffer(&vbDesc, &vbData, &vbWarm))
                && SUCCEEDED(d3dWarm->CreateTexture2D(&rtWarmDesc, nullptr, &rtWarm))
                && SUCCEEDED(d3dWarm->CreateRenderTargetView(rtWarm.Get(), nullptr, &rtvWarm))
                && SUCCEEDED(d3dWarm->CreateTexture2D(&stDesc, nullptr, &stagingWarm));
      Check(ready, "second device: shaders, input layout, vertices and target");

      // 1.8: a shell before 1.8 has neither ResolveMemory nor MemoryEvents, so the engine tracks nothing for it
      if (ready && !cachePass) {
        Microsoft::WRL::ComPtr<IBc250DxvkDevice6> warm6;

        if (CheckHr(engineWarm->QueryInterface(IID_PPV_ARGS(&warm6)), "second device: QueryInterface IBc250DxvkDevice6")) {
          warm6->SetMemoryReporting(TRUE);
          Check(warm6->TrackResourceMemory(vbWarm.Get(), 1u) == S_FALSE,
            "second device, shell before 1.8: TrackResourceMemory is S_FALSE");
          warm6->ReportMemory();
          warm6->SetMemoryReporting(FALSE);
        }
      }

      if (ready) {
        ID3D11Buffer* vbsWarm[] = { vbWarm.Get() };
        ctxWarm->ClearRenderTargetView(rtvWarm.Get(), clear);
        ctxWarm->IASetInputLayout(layoutWarm.Get());
        ctxWarm->IASetVertexBuffers(0u, 1u, vbsWarm, &stride, &offset);
        ctxWarm->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctxWarm->VSSetShader(vsWarm.Get(), nullptr, 0u);
        ctxWarm->PSSetShader(psWarm.Get(), nullptr, 0u);
        ctxWarm->RSSetViewports(1u, &viewport);
        ctxWarm->OMSetRenderTargets(1u, rtvWarm.GetAddressOf(), nullptr);
        ctxWarm->Draw(3u, 0u);
        CheckHr(engineWarm->SubmitForPresent(rtWarm.Get(), 0u), "second device: draw and SubmitForPresent");
        ctxWarm->CopyResource(stagingWarm.Get(), rtWarm.Get());

        if (CheckHr(ctxWarm->Map(stagingWarm.Get(), 0u, D3D11_MAP_READ, 0u, &mapped), "second device: Map staging")) {
          Check(similar(pixel(W - 1u, H - 1u), cr, cg, cb, 1) && pixel(0u, 0u)[0] > 230 && pixel(0u, 0u)[1] < 25,
            "second device: the same clear and triangle from the cached shaders");
          ctxWarm->Unmap(stagingWarm.Get(), 0u);
        }
      }

      vsWarm.Reset();
      psWarm.Reset();
      layoutWarm.Reset();
      vbWarm.Reset();
      rtvWarm.Reset();
      rtWarm.Reset();
      stagingWarm.Reset();
      ctxWarm.Reset();
      d3dWarm.Reset();
      Check(engineWarm->Release() == 0u, "second device: final Release reports no leaked D3D11 references");
    }

    printShaderLines(warm);

    Check(CacheProbe::binReadBytes.load()>0,"cache readback: the engine read serialized binary entries");
    if (!cachePass)
      Check(CacheProbe::writeBytes.load()==0,"warm cache: no cache entry was converted and appended again");
    else
      Check(CacheProbe::writeBytes.load()>0,"rejected cache: damaged entries were replaced after correct rendering");
    Check(warm.foreignLogs.load() == 0u && warm.foreignCalls.load() == 0u,
      "second device: every Log and QueueLock call came from the calling thread (E2)");
    if (!cachePass) {
      Check(warm.scopeEnters.load() == 0u && warm.scopeLeaves.load() == 0u,
        "second device, shell before 1.7: accepted, and no WorkerScope call behind the end of its structure");
    } else {
      std::lock_guard<std::mutex> lock(warm.scopeMutex);
      Check(warm.scopeOnCaller.load() == 0u && warm.scopeUnpaired.load() == 0u && warm.scopeThreads.empty()
         && warm.scopeEnters.load() == warm.scopeLeaves.load(),
        "second device: each worker left the scope on its own thread before the final Release returned (1.7)");
    }
    Check(EngineThreadsSince(threadsBefore).empty(), "no thread of amdgpu_wddm_dxvk.dll outlives the second device");
    DeleteCriticalSection(&warm.queueLock);
  }

  // ---- ABI 1.10: BC250_DXVK_DEVICE_CREATE_INFO StructSize validation and per-device ConfigOverrides ----
  {
    Check(funcs.AbiVersion == BC250_DXVK_ENGINE_ABI_VERSION,
      "ABI 1.10: Bc250DxvkEngineGetFuncs reports ABI 1.10");

    // (d) Invalid StructSize (smaller than v1.9, between v1.9 and v1.10) and unknown Flags are refused cleanly.
    const UINT32 badSizes[] = {
      0u,
      UINT32(BC250_DXVK_DEVICE_CREATE_INFO_SIZE_1_9 - 1u),
      UINT32(BC250_DXVK_DEVICE_CREATE_INFO_SIZE_1_9 + 1u),
      UINT32(sizeof(BC250_DXVK_DEVICE_CREATE_INFO) - 1u),
    };
    bool badSizesRefused = true;
    for (UINT32 badSize : badSizes) {
      BC250_DXVK_DEVICE_CREATE_INFO badInfo = createInfo;
      badInfo.Size = badSize;
      IBc250DxvkDevice* badDev = reinterpret_cast<IBc250DxvkDevice*>(uintptr_t(0x1u));
      if (funcs.CreateDevice(&badInfo, &badDev) != E_INVALIDARG || badDev != nullptr)
        badSizesRefused = false;
    }
    Check(badSizesRefused,
      "ABI 1.10: CreateDevice refuses StructSize smaller than v1.9 or between v1.9 and v1.10");

    {
      BC250_DXVK_DEVICE_CREATE_INFO badFlagsInfo = createInfo;
      badFlagsInfo.Flags = 1u;
      IBc250DxvkDevice* badDev = reinterpret_cast<IBc250DxvkDevice*>(uintptr_t(0x1u));
      Check(funcs.CreateDevice(&badFlagsInfo, &badDev) == E_INVALIDARG && badDev == nullptr,
        "ABI 1.10: CreateDevice refuses unknown Flags");
    }

    // (a) ABI 1.9 StructSize caller succeeds cleanly without reading ConfigOverrides past v1.9 end.
    {
      Shell v19Shell;
      InitializeCriticalSection(&v19Shell.queueLock);
      v19Shell.mainThread = GetCurrentThreadId();
      BC250_DXVK_SHELL_SERVICES v19Services = services;
      v19Services.Shell = &v19Shell;

      BC250_DXVK_DEVICE_CREATE_INFO v19Info = createInfo;
      v19Info.Size = UINT32(BC250_DXVK_DEVICE_CREATE_INFO_SIZE_1_9);
      v19Info.Services = &v19Services;
      v19Info.ConfigOverrides = reinterpret_cast<const char*>(uintptr_t(0xdeadbeef));

      IBc250DxvkDevice* dev19 = nullptr;
      if (CheckHr(funcs.CreateDevice(&v19Info, &dev19), "ABI 1.10: ABI 1.9 StructSize caller CreateDevice")) {
        Check(dev19->Release() == 0u, "ABI 1.10: ABI 1.9 StructSize caller final Release");
      }
      Check(EngineThreadsSince(threadsBefore).empty(),
        "ABI 1.10: no thread outlives ABI 1.9 StructSize device");
      DeleteCriticalSection(&v19Shell.queueLock);
    }

    // (c) ABI 1.10 caller with ConfigOverrides = NULL succeeds cleanly.
    {
      Shell nullOvShell;
      InitializeCriticalSection(&nullOvShell.queueLock);
      nullOvShell.mainThread = GetCurrentThreadId();
      BC250_DXVK_SHELL_SERVICES nullOvServices = services;
      nullOvServices.Shell = &nullOvShell;

      BC250_DXVK_DEVICE_CREATE_INFO nullOvInfo = createInfo;
      nullOvInfo.Size = UINT32(sizeof(nullOvInfo));
      nullOvInfo.Services = &nullOvServices;
      nullOvInfo.ConfigOverrides = nullptr;

      IBc250DxvkDevice* devNullOv = nullptr;
      if (CheckHr(funcs.CreateDevice(&nullOvInfo, &devNullOv), "ABI 1.10: ConfigOverrides = NULL CreateDevice")) {
        Check(devNullOv->Release() == 0u, "ABI 1.10: ConfigOverrides = NULL final Release");
      }
      Check(EngineThreadsSince(threadsBefore).empty(),
        "ABI 1.10: no thread outlives ConfigOverrides = NULL device");
      DeleteCriticalSection(&nullOvShell.queueLock);
    }

    // (b) ABI 1.10 caller with ConfigOverrides = "dxvk.numCompilerThreads = 1" applies numCompilerThreads = 1
    // in DxvkDevice / DxvkPipelineWorkers without mutating getenv("DXVK_CONFIG").
    {
      const char* envBeforeRaw = std::getenv("DXVK_CONFIG");
      const bool hadEnvBefore = envBeforeRaw != nullptr;
      const std::string envBeforeVal = hadEnvBefore ? std::string(envBeforeRaw) : std::string();

      Shell ovShell;
      InitializeCriticalSection(&ovShell.queueLock);
      ovShell.mainThread = GetCurrentThreadId();
      BC250_DXVK_SHELL_SERVICES ovServices = services;
      ovServices.Shell = &ovShell;

      BC250_DXVK_DEVICE_CREATE_INFO ovInfo = createInfo;
      ovInfo.Size = UINT32(sizeof(ovInfo));
      ovInfo.Services = &ovServices;
      ovInfo.ConfigOverrides = "dxvk.numCompilerThreads = 1";

      IBc250DxvkDevice* devOv = nullptr;
      if (CheckHr(funcs.CreateDevice(&ovInfo, &devOv),
          "ABI 1.10: ConfigOverrides = \"dxvk.numCompilerThreads = 1\" CreateDevice")) {
        Microsoft::WRL::ComPtr<ID3D11Device> d3dOv;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctxOv;
        Microsoft::WRL::ComPtr<ID3D11VertexShader> ovVs;
        Microsoft::WRL::ComPtr<ID3D11PixelShader> ovPs;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> ovRt;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> ovRtv;
        Microsoft::WRL::ComPtr<ID3DBlob> ovVsB, ovPsB, ovErrB;

        static const char* const kAbi110Hlsl = R"(
          float4 vs_abi110(uint id : SV_VertexID) : SV_Position {
            float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? 3.0 : -1.0);
            return float4(p, 0.25, 1.0);
          }
          float4 ps_abi110() : SV_Target0 {
            return float4(0.110, 0.220, 0.330, 1.0);
          }
        )";

        D3D11_TEXTURE2D_DESC ovRtDesc = { };
        ovRtDesc.Width = 16u; ovRtDesc.Height = 16u; ovRtDesc.MipLevels = 1u; ovRtDesc.ArraySize = 1u;
        ovRtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; ovRtDesc.SampleDesc.Count = 1u;
        ovRtDesc.Usage = D3D11_USAGE_DEFAULT; ovRtDesc.BindFlags = D3D11_BIND_RENDER_TARGET;

        bool ready = SUCCEEDED(devOv->GetD3D11Device(IID_PPV_ARGS(&d3dOv)))
                  && SUCCEEDED(devOv->GetImmediateContext(IID_PPV_ARGS(&ctxOv)))
                  && SUCCEEDED(D3DCompile(kAbi110Hlsl, std::strlen(kAbi110Hlsl), "vs_abi110", nullptr, nullptr,
                       "vs_abi110", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &ovVsB, &ovErrB))
                  && SUCCEEDED(D3DCompile(kAbi110Hlsl, std::strlen(kAbi110Hlsl), "ps_abi110", nullptr, nullptr,
                       "ps_abi110", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &ovPsB, &ovErrB))
                  && SUCCEEDED(d3dOv->CreateVertexShader(ovVsB->GetBufferPointer(), ovVsB->GetBufferSize(), nullptr, &ovVs))
                  && SUCCEEDED(d3dOv->CreatePixelShader(ovPsB->GetBufferPointer(), ovPsB->GetBufferSize(), nullptr, &ovPs))
                  && SUCCEEDED(d3dOv->CreateTexture2D(&ovRtDesc, nullptr, &ovRt))
                  && SUCCEEDED(d3dOv->CreateRenderTargetView(ovRt.Get(), nullptr, &ovRtv));
        Check(ready, "ABI 1.10: ConfigOverrides device creates shaders and render target");

        if (ready) {
          const D3D11_VIEWPORT vp16 = { 0.0f, 0.0f, 16.0f, 16.0f, 0.0f, 1.0f };
          ctxOv->IASetInputLayout(nullptr);
          ctxOv->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
          ctxOv->VSSetShader(ovVs.Get(), nullptr, 0u);
          ctxOv->PSSetShader(ovPs.Get(), nullptr, 0u);
          ctxOv->RSSetViewports(1u, &vp16);
          ctxOv->OMSetRenderTargets(1u, ovRtv.GetAddressOf(), nullptr);
          ctxOv->Draw(3u, 0u);
          ctxOv->Flush();
          ctxOv->OMSetRenderTargets(0u, nullptr, nullptr);
        }

        ovRtv.Reset();
        ovRt.Reset();
        ovPs.Reset();
        ovVs.Reset();
        ctxOv.Reset();
        d3dOv.Reset();
        Check(devOv->Release() == 0u, "ABI 1.10: ConfigOverrides device final Release");
      }

      const char* envAfterRaw = std::getenv("DXVK_CONFIG");
      const bool envUnchanged = ((envAfterRaw != nullptr) == hadEnvBefore)
        && (!hadEnvBefore || envBeforeVal == envAfterRaw);
      Check(envUnchanged, "ABI 1.10: ConfigOverrides does not mutate getenv(\"DXVK_CONFIG\")");

      const char* levelEnv = std::getenv("DXVK_LOG_LEVEL");
      const bool infoLogsOn = !levelEnv || !*levelEnv || std::string(levelEnv) == "info"
        || std::string(levelEnv) == "debug" || std::string(levelEnv) == "trace";
      if (infoLogsOn) {
        Check(HasLine(ovShell.lines, "dxvk.numCompilerThreads = 1"),
          "ABI 1.10: effective config logs dxvk.numCompilerThreads = 1");
      }
      if (!TranslationOnWorkersOff()) {
        if (infoLogsOn) {
          Check(HasLine(ovShell.lines, "DXVK: Using 1 compiler threads"),
            "ABI 1.10: DxvkPipelineWorkers starts exactly 1 compiler thread");
        }
        Check(ovShell.scopeEnters.load() == 1u && ovShell.scopeLeaves.load() == 1u && ovShell.scopeUnpaired.load() == 0u,
          "ABI 1.10: WorkerScope observes exactly 1 compiler worker thread enter and leave");
      }
      Check(EngineThreadsSince(threadsBefore).empty(),
        "ABI 1.10: no thread outlives ConfigOverrides device");
      DeleteCriticalSection(&ovShell.queueLock);
    }
  }

  // ---- BD-452: BC-250 TIR contract device (verifies 0x7fbc2503 chaining & guards, stripped before NVIDIA/VVL) ----
  {
    g_tirQueryCalls = 0u;
    g_tirStructsSeen = 0u;
    {
      std::lock_guard lock(g_tirMutex);
      g_tirCaptures.clear();
    }
    g_advertiseTirContract = true;

    Shell tirShell;
    InitializeCriticalSection(&tirShell.queueLock);
    tirShell.mainThread = GetCurrentThreadId();

    BC250_DXVK_SHELL_SERVICES tirServices = services;
    tirServices.Shell = &tirShell;

    BC250_DXVK_DEVICE_CREATE_INFO tirInfo = createInfo;
    tirInfo.Services = &tirServices;

    IBc250DxvkDevice* engineTir = nullptr;
    if (CheckHr(funcs.CreateDevice(&tirInfo, &engineTir), "BD-452 TIR device: CreateDevice")) {
      Check(g_tirQueryCalls.load() > 0u,
        "BD-452 TIR device: adapter queried bc250GetTargetIndependentRasterizationContract(VK_NULL_HANDLE)");

      Microsoft::WRL::ComPtr<ID3D11Device> d3dTir;
      Microsoft::WRL::ComPtr<ID3D11Device1> d3dTir1;
      Microsoft::WRL::ComPtr<ID3D11Device3> d3dTir3;
      Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctxTir;

      static const char* const kTirHlsl = R"(
        float4 vs_tir(uint id : SV_VertexID) : SV_Position {
          float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? 3.0 : -1.0);
          return float4(p, 0.0, 1.0);
        }
        float4 ps_color(uint cov : SV_Coverage) : SV_Target0 {
          return float4(float(cov) / 255.0, 0.0, 0.0, 1.0);
        }
        struct PsDepthOut {
          float4 color : SV_Target0;
          float  depth : SV_Depth;
        };
        PsDepthOut ps_depth(uint cov : SV_Coverage) {
          PsDepthOut o;
          o.color = float4(float(cov) / 255.0, 0.0, 0.0, 1.0);
          o.depth = 0.5;
          return o;
        }
        RWStructuredBuffer<uint> outUav : register(u0);
        void ps_uav_only(uint cov : SV_Coverage) {
          outUav[0] = cov;
        }
      )";

      Microsoft::WRL::ComPtr<ID3DBlob> vsB, psColB, psDepB, psUavB, errB;
      bool ready = SUCCEEDED(engineTir->GetD3D11Device(IID_PPV_ARGS(&d3dTir)))
                && SUCCEEDED(d3dTir.As(&d3dTir1))
                && SUCCEEDED(d3dTir.As(&d3dTir3))
                && SUCCEEDED(engineTir->GetImmediateContext(IID_PPV_ARGS(&ctxTir)))
                && SUCCEEDED(D3DCompile(kTirHlsl, std::strlen(kTirHlsl), "vs_tir", nullptr, nullptr, "vs_tir", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsB, &errB))
                && SUCCEEDED(D3DCompile(kTirHlsl, std::strlen(kTirHlsl), "ps_color", nullptr, nullptr, "ps_color", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psColB, &errB))
                && SUCCEEDED(D3DCompile(kTirHlsl, std::strlen(kTirHlsl), "ps_depth", nullptr, nullptr, "ps_depth", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psDepB, &errB))
                && SUCCEEDED(D3DCompile(kTirHlsl, std::strlen(kTirHlsl), "ps_uav_only", nullptr, nullptr, "ps_uav_only", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psUavB, &errB));

      Microsoft::WRL::ComPtr<ID3D11VertexShader> tirVs;
      Microsoft::WRL::ComPtr<ID3D11PixelShader> tirPsCol, tirPsDep, tirPsUav;
      Microsoft::WRL::ComPtr<ID3D11Texture2D> rtv1Tex, dsv1Tex;
      Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv1View;
      Microsoft::WRL::ComPtr<ID3D11DepthStencilView> dsv1View;
      Microsoft::WRL::ComPtr<ID3D11Buffer> uavTirBuf;
      Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uavTirView;
      Microsoft::WRL::ComPtr<ID3D11RasterizerState2> rsCr8;
      Microsoft::WRL::ComPtr<ID3D11RasterizerState1> rsF4;

      D3D11_TEXTURE2D_DESC t1Desc = { };
      t1Desc.Width = 16u; t1Desc.Height = 16u; t1Desc.MipLevels = 1u; t1Desc.ArraySize = 1u;
      t1Desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; t1Desc.SampleDesc.Count = 1u;
      t1Desc.Usage = D3D11_USAGE_DEFAULT; t1Desc.BindFlags = D3D11_BIND_RENDER_TARGET;

      D3D11_TEXTURE2D_DESC d1Desc = t1Desc;
      d1Desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
      d1Desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;

      D3D11_BUFFER_DESC uavBDesc = { };
      uavBDesc.ByteWidth = 16u; uavBDesc.Usage = D3D11_USAGE_DEFAULT;
      uavBDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
      uavBDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
      uavBDesc.StructureByteStride = sizeof(uint32_t);

      D3D11_RASTERIZER_DESC2 cr8Desc = { };
      cr8Desc.FillMode = D3D11_FILL_SOLID; cr8Desc.CullMode = D3D11_CULL_NONE;
      cr8Desc.DepthClipEnable = TRUE; cr8Desc.ForcedSampleCount = 8u;
      cr8Desc.ConservativeRaster = D3D11_CONSERVATIVE_RASTERIZATION_MODE_ON;

      D3D11_RASTERIZER_DESC1 f4Desc = { };
      f4Desc.FillMode = D3D11_FILL_SOLID; f4Desc.CullMode = D3D11_CULL_NONE;
      f4Desc.DepthClipEnable = TRUE; f4Desc.ForcedSampleCount = 4u;

      ready = ready
           && SUCCEEDED(d3dTir->CreateVertexShader(vsB->GetBufferPointer(), vsB->GetBufferSize(), nullptr, &tirVs))
           && SUCCEEDED(d3dTir->CreatePixelShader(psColB->GetBufferPointer(), psColB->GetBufferSize(), nullptr, &tirPsCol))
           && SUCCEEDED(d3dTir->CreatePixelShader(psDepB->GetBufferPointer(), psDepB->GetBufferSize(), nullptr, &tirPsDep))
           && SUCCEEDED(d3dTir->CreatePixelShader(psUavB->GetBufferPointer(), psUavB->GetBufferSize(), nullptr, &tirPsUav))
           && SUCCEEDED(d3dTir->CreateTexture2D(&t1Desc, nullptr, &rtv1Tex))
           && SUCCEEDED(d3dTir->CreateRenderTargetView(rtv1Tex.Get(), nullptr, &rtv1View))
           && SUCCEEDED(d3dTir->CreateTexture2D(&d1Desc, nullptr, &dsv1Tex))
           && SUCCEEDED(d3dTir->CreateDepthStencilView(dsv1Tex.Get(), nullptr, &dsv1View))
           && SUCCEEDED(d3dTir->CreateBuffer(&uavBDesc, nullptr, &uavTirBuf))
           && SUCCEEDED(d3dTir->CreateUnorderedAccessView(uavTirBuf.Get(), nullptr, &uavTirView))
           && SUCCEEDED(d3dTir3->CreateRasterizerState2(&cr8Desc, &rsCr8))
           && SUCCEEDED(d3dTir1->CreateRasterizerState1(&f4Desc, &rsF4));

      Check(ready, "BD-452 TIR device: create TIR test shaders and states");

      if (ready) {
        auto takeCaptures = [&] () {
          std::lock_guard lock(g_tirMutex);
          std::vector<TirCapture> out;
          out.swap(g_tirCaptures);
          return out;
        };

        const D3D11_VIEWPORT vp16 = { 0.0f, 0.0f, 16.0f, 16.0f, 0.0f, 1.0f };
        ctxTir->IASetInputLayout(nullptr);
        ctxTir->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctxTir->VSSetShader(tirVs.Get(), nullptr, 0u);
        ctxTir->RSSetViewports(1u, &vp16);

        // 1) 1x RTV + Forced=8 + ConservativeRaster=ON -> MUST chain TIR rev 1 monolithic pipeline
        takeCaptures();
        ctxTir->PSSetShader(tirPsCol.Get(), nullptr, 0u);
        ctxTir->OMSetRenderTargets(1u, rtv1View.GetAddressOf(), nullptr);
        ctxTir->RSSetState(rsCr8.Get());
        ctxTir->Draw(3u, 0u);
        ctxTir->Flush();
        auto c1 = takeCaptures();
        bool ok1 = !c1.empty()
                && c1[0].revision == 1u
                && c1[0].forcedSamples == 8u
                && c1[0].outputSamples == 1u
                && c1[0].outputMask == 1u
                && !c1[0].isLibrary && !c1[0].isLinked
                && c1[0].rasterizationSamples == VK_SAMPLE_COUNT_1_BIT
                && c1[0].conservativeMode == VK_CONSERVATIVE_RASTERIZATION_MODE_OVERESTIMATE_EXT
                && c1[0].colorAttachmentCount == 1u
                && !c1[0].hasDepthOrStencil;
        Check(ok1, "BD-452 TIR device: 1x RTV + Forced=8 + CR=ON chains monolithic Bc250TirPipelineInfo(rev=1, forced=8, out=1, mask=1)");

        // 2) 1x RTV + Forced=4 (via RS1) + CR=OFF -> MUST chain TIR rev 1 monolithic pipeline
        takeCaptures();
        ctxTir->RSSetState(rsF4.Get());
        ctxTir->Draw(3u, 0u);
        ctxTir->Flush();
        auto c2 = takeCaptures();
        bool ok2 = !c2.empty()
                && c2[0].revision == 1u
                && c2[0].forcedSamples == 4u
                && c2[0].outputSamples == 1u
                && c2[0].outputMask == 1u
                && !c2[0].isLibrary && !c2[0].isLinked
                && c2[0].conservativeMode == VK_CONSERVATIVE_RASTERIZATION_MODE_DISABLED_EXT;
        Check(ok2, "BD-452 TIR device: 1x RTV + RS1 Forced=4 chains monolithic Bc250TirPipelineInfo(rev=1, forced=4, out=1, mask=1)");

        // 3) Negative control: 1x RTV + Forced=8 + DSV bound -> MUST NOT chain TIR rev 1
        takeCaptures();
        ctxTir->OMSetRenderTargets(1u, rtv1View.GetAddressOf(), dsv1View.Get());
        ctxTir->RSSetState(rsCr8.Get());
        ctxTir->Draw(3u, 0u);
        ctxTir->Flush();
        Check(takeCaptures().empty(), "BD-452 TIR device: DSV bound suppresses TIR chaining (RADV rev 1 guard)");

        // 4) Negative control: 1x RTV + Forced=8 + PS exporting SV_Depth -> MUST NOT chain TIR rev 1
        takeCaptures();
        ctxTir->OMSetRenderTargets(1u, rtv1View.GetAddressOf(), nullptr);
        ctxTir->PSSetShader(tirPsDep.Get(), nullptr, 0u);
        ctxTir->RSSetState(rsCr8.Get());
        ctxTir->Draw(3u, 0u);
        ctxTir->Flush();
        Check(takeCaptures().empty(), "BD-452 TIR device: PS SV_Depth export suppresses TIR chaining (RADV rev 1 guard)");

        // 5) Negative control: UAV-only (no RTV) + Forced=8 -> MUST NOT chain TIR (uses native Vulkan MSAA)
        takeCaptures();
        ID3D11UnorderedAccessView* uavs[] = { uavTirView.Get() };
        ctxTir->PSSetShader(tirPsUav.Get(), nullptr, 0u);
        ctxTir->OMSetRenderTargetsAndUnorderedAccessViews(0u, nullptr, nullptr, 0u, 1u, uavs, nullptr);
        ctxTir->RSSetState(rsCr8.Get());
        ctxTir->Draw(3u, 0u);
        ctxTir->Flush();
        Check(takeCaptures().empty(), "BD-452 TIR device: UAV-only Forced=8 uses native MSAA without TIR chaining");

        ctxTir->OMSetRenderTargetsAndUnorderedAccessViews(0u, nullptr, nullptr, 0u, 0u, nullptr, nullptr);
        ctxTir->RSSetState(nullptr);
      }

      rsCr8.Reset();
      rsF4.Reset();
      uavTirView.Reset();
      uavTirBuf.Reset();
      dsv1View.Reset();
      dsv1Tex.Reset();
      rtv1View.Reset();
      rtv1Tex.Reset();
      tirPsUav.Reset();
      tirPsDep.Reset();
      tirPsCol.Reset();
      tirVs.Reset();
      ctxTir.Reset();
      d3dTir3.Reset();
      d3dTir1.Reset();
      d3dTir.Reset();
      Check(engineTir->Release() == 0u, "BD-452 TIR device: final Release reports no leaked references");
    }

    g_advertiseTirContract = false;
    Check(EngineThreadsSince(threadsBefore).empty(), "no thread of amdgpu_wddm_dxvk.dll outlives the BD-452 TIR device");
    DeleteCriticalSection(&tirShell.queueLock);
  }

  // ---- Vulkan call census, including teardown (E2) ----
  // E2's one exception (BD-216): the pipeline workers of dxvk.compilePipelinesOnWorkers create pipelines, and in a
  // 32-bit process destroy the libraries they created.
  auto workerMayCall = [] (const char* name) {
    return !std::strcmp(name, "vkCreateGraphicsPipelines") || !std::strcmp(name, "vkCreateComputePipelines")
        || !std::strcmp(name, "vkGetShaderModuleCreateInfoIdentifierEXT")
        || (sizeof(void*) == 4u && !std::strcmp(name, "vkDestroyPipeline"));
  };

  uint32_t hookedCalls = 0u, foreignCalls = 0u, workerCalls = 0u, workerOtherCalls = 0u;

  for (const auto& e : g_vkHooks) {
    uint32_t calls = e.stats->calls.load(), foreign = e.stats->foreign.load(), worker = e.stats->worker.load();

    if (calls)
      std::printf("      %-40s %6u calls, %u from pipeline workers, %u from other threads\n", e.name, calls, worker, foreign);

    hookedCalls  += calls;
    foreignCalls += foreign;
    workerCalls  += worker;

    if (!workerMayCall(e.name))
      workerOtherCalls += worker;
  }

  const PipelineKinds workerKinds = WorkerKinds();
  std::printf("      %u hooked Vulkan calls, %u from pipeline workers, %u from other threads; "
    "pipeline workers created %u libraries and %u optimized pipelines, %u creates refused by the test\n",
    hookedCalls, workerCalls, foreignCalls, workerKinds.libraries, workerKinds.optimized, workerKinds.refused);

  Check(workerOtherCalls == 0u, "pipeline workers make no Vulkan call but pipeline creation (E2, BD-216)");

  if (compileMode == CompileMode::CallingThread) {
    Check(workerCalls == 0u && workerKinds.refused == 0u,
      "dxvk.compilePipelinesOnWorkers = False: no Vulkan call on a pipeline worker");
  } else if (!drawLinks) {
    std::printf("      no fast-linked pipeline on this device: no optimized pipeline for the workers\n");
  } else if (compileMode == CompileMode::Workers) {
    // A library can go either way: a draw right after CreateShader compiles it before a worker gets to it
    Check(workerKinds.optimized > 0u,
      "pipeline workers create the optimized pipelines (dxvk.compilePipelinesOnWorkers, control)");
  } else {
    Check(workerKinds.refused > 0u && workerKinds.libraries == 0u && workerKinds.optimized == 0u,
      "refused worker creates: the test refused them and no worker pipeline reached the driver (control)");
  }

  uint32_t submits = HookStats("vkQueueSubmit").calls + HookStats("vkQueueSubmit2").calls
                   + HookStats("vkQueueSubmit2KHR").calls;

  Check(submits > 0u && HookStats("vkAllocateMemory").calls > 0u && HookStats("vkCreateGraphicsPipelines").calls > 0u,
    "the census sees the engine's submissions, allocations and pipelines (control for the hooks)");
  Check(foreignCalls == 0u, "every other hooked Vulkan call of the engine ran on the calling thread (E2)");

  // ---- Log service ----
  std::printf("      %u log lines, %zu at level 1\n", linesAtRelease, shell.errors.size());
  Check(shell.foreignLogs.load() == 0u, "every Log call came from the calling thread (E2)");
  Check(shell.malformedLogs.load() == 0u, "every Log line has level 1-4 and no newline");
  Check(shell.HasError("90 or 270"), "the Blt ROTATE90 rejection arrives through Log, level 1");

  // A device-less call logs its instance lines again; the released device's sink must not see them
  BC250_DXVK_ADAPTER_INFO adapterInfoAfter = { sizeof(adapterInfoAfter) };
  CheckHr(funcs.GetAdapterInfo(&vkInstance, &adapterInfoAfter), "GetAdapterInfo after the final Release");
  Check(shell.logLines.load() == linesAtRelease, "no Log call after the final Release");

  // With a sink, nothing from the device's lifetime goes to the file; device-less lines do
  std::string logFile = EngineLogFile();

  if (!logFile.empty()) {
    if (EngineReadsLogPath(argv[1])) {
      std::string text = ReadFileText(logFile);
      Check(text.find("info:") != std::string::npos
         && text.find("Importing device") == std::string::npos
         && text.find("90 or 270") == std::string::npos,
        "the log file holds the device-less lines only");
    } else {
      Check(GetFileAttributesA(logFile.c_str()) == INVALID_FILE_ATTRIBUTES,
        "a release flavour engine writes no log file, DXVK_LOG_PATH set or not");
    }

    std::ofstream sinkFile(logFile.substr(0u, logFile.find_last_of('/')) + "/engine_sink.log");

    for (const auto& line : shell.lines)
      sinkFile << line << '\n';
  } else {
    std::printf("      DXVK_LOG_PATH not set: log file check skipped, engine_sink.log not written\n");
  }

  vk.destroyImage(device, image, nullptr);
  vk.freeMemory(device, memory, nullptr);

  if (linImage)
    vk.destroyImage(device, linImage, nullptr);

  if (linMemory)
    vk.freeMemory(device, linMemory, nullptr);

  if (sharedBuffer)
    vk.destroyBuffer(device, sharedBuffer, nullptr);

  if (openedBuffer)
    vk.destroyBuffer(device, openedBuffer, nullptr);

  if (sharedMemory)
    vk.freeMemory(device, sharedMemory, nullptr);

  for (VkImage chainImage : chainImages) {
    if (chainImage)
      vk.destroyImage(device, chainImage, nullptr);
  }

  if (chainMemory)
    vk.freeMemory(device, chainMemory, nullptr);

  for (UINT i = 0u; i < RotCount; i++) {
    if (rotImages[i])
      vk.destroyImage(device, rotImages[i], nullptr);

    if (rotMemory[i])
      vk.freeMemory(device, rotMemory[i], nullptr);
  }

  vk.destroyDevice(device, nullptr);
  funcs.FreeDeviceRequirements(&req);
  vk.destroyInstance(instance, nullptr);

  Check(cacheProbe.restore(),"cache test restored the three imports before unloading the engine");
  FreeLibrary(engineDll);
  std::printf("%s: %d failure(s)\n", g_failures ? "FAILED" : "PASSED", g_failures);
  return g_failures ? 1 : 0;
}
