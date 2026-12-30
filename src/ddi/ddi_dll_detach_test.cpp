// Copyright (c) 2026 D-Ogi
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Headless host regression test for the process-exit DLL_PROCESS_DETACH PE
// entry wrapper and two-process DxvkShaderCache durability across ExitProcess.
// Runs without a GPU or window (all child processes use CREATE_NO_WINDOW).
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "shader_cache_policy.h"

#include "../dxvk/dxvk_shader_cache.h"
#include "../dxvk/dxvk_shader_ir.h"

using namespace dxvk;

namespace dxvk {
  Logger Logger::s_instance("ddi_dll_detach_test.log", true);
}

namespace {

  using ArmDeadlockFn = int (__cdecl*)(void);
  using SetSentinelFn = void (__cdecl*)(volatile LONG*);
  using PingFn        = int (__cdecl*)(void);

  template<typename Fn>
  Fn loadProc(HMODULE mod, const char* name) {
    FARPROC proc = GetProcAddress(mod, name);
    Fn fn = nullptr;
    static_assert(sizeof(fn) == sizeof(proc));
    std::memcpy(&fn, &proc, sizeof(fn));
    return fn;
  }

  std::string quoteArg(const std::string& arg) {
    std::string out = "\"";
    for (char c : arg) {
      if (c == '"')
        out += "\\\"";
      else
        out += c;
    }
    out += "\"";
    return out;
  }

  struct ChildResult {
    bool     completed  = false;
    DWORD    exitCode   = 0;
    uint64_t elapsedMs  = 0;
  };

  ChildResult runSelfChild(const std::vector<std::string>& args, DWORD timeoutMs) {
    ChildResult res = { };
    char selfPath[MAX_PATH] = { };
    DWORD pathLen = GetModuleFileNameA(nullptr, selfPath, MAX_PATH);
    if (pathLen == 0 || pathLen >= MAX_PATH) {
      std::fprintf(stderr, "FAIL: GetModuleFileNameA failed\n");
      return res;
    }

    std::string cmd = quoteArg(selfPath);
    for (const auto& a : args) {
      cmd += " ";
      cmd += quoteArg(a);
    }

    std::vector<char> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back('\0');

    STARTUPINFOA si = { };
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = { };

    auto t0 = std::chrono::steady_clock::now();
    BOOL ok = CreateProcessA(
      nullptr,
      cmdBuf.data(),
      nullptr,
      nullptr,
      FALSE,
      CREATE_NO_WINDOW,
      nullptr,
      nullptr,
      &si,
      &pi);

    if (!ok) {
      std::fprintf(stderr, "FAIL: CreateProcessA failed (err=%lu)\n", GetLastError());
      return res;
    }

    DWORD wait = WaitForSingleObject(pi.hProcess, timeoutMs);
    auto t1 = std::chrono::steady_clock::now();
    res.elapsedMs = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count());

    if (wait == WAIT_OBJECT_0) {
      res.completed = true;
      GetExitCodeProcess(pi.hProcess, &res.exitCode);
    } else {
      TerminateProcess(pi.hProcess, 1);
      WaitForSingleObject(pi.hProcess, 2000);
    }

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return res;
  }

  DxvkIrShaderCreateInfo makeTestCreateInfo() {
    DxvkIrShaderCreateInfo info = { };
    info.options.flags.set(DxvkShaderCompileFlag::Supports16BitArithmetic);
    info.options.maxUniformBufferSize = 65536u;
    info.options.maxUniformBufferCount = 15u;
    info.options.minStorageBufferAlignment = 16u;
    return info;
  }

  std::vector<uint8_t> makeTestIrBytes(uint32_t seed, size_t size) {
    std::vector<uint8_t> data(size);
    for (size_t i = 0; i < size; i++)
      data[i] = static_cast<uint8_t>((seed * 131u + i * 17u + (i >> 5) + 0x5Au) & 0xFFu);
    return data;
  }

  Rc<DxvkIrShader> makeTestShader(const std::string& name, uint32_t seed, size_t size) {
    DxvkShaderMetadata meta = { };
    meta.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    DxvkPipelineLayoutBuilder layout(VK_SHADER_STAGE_FRAGMENT_BIT);
    return new DxvkIrShader(name, makeTestCreateInfo(), std::move(meta),
      std::move(layout), makeTestIrBytes(seed, size));
  }

  bool verifyShaderMatch(const Rc<DxvkShaderCache>& cache, const std::string& name,
      uint32_t seed, size_t size) {
    auto got = cache->lookupShader(name, makeTestCreateInfo());
    if (got == nullptr) {
      std::fprintf(stderr, "FAIL: cache miss for %s\n", name.c_str());
      return false;
    }

    auto [ptr, len] = got->getSerializedIr();
    auto expected = makeTestIrBytes(seed, size);
    if (len != expected.size() || std::memcmp(ptr, expected.data(), len) != 0) {
      std::fprintf(stderr, "FAIL: byte mismatch for %s (got %zu, expected %zu)\n",
        name.c_str(), len, expected.size());
      return false;
    }
    return true;
  }

  bool verifyEngineExports(HMODULE mod) {
    if (mod == nullptr)
      return false;
    if (GetProcAddress(mod, "Bc250DxvkEngineGetFuncs") == nullptr)
      return false;
    if (GetProcAddress(mod, "Bc250DxvkEngineGetAppOptions") == nullptr)
      return false;
    return true;
  }

  int childHelperExit(const char* dllPath) {
    HMODULE mod = LoadLibraryA(dllPath);
    if (mod == nullptr)
      return 10;

    auto ping = loadProc<PingFn>(mod, "dxvk_detach_helper_ping");
    auto arm  = loadProc<ArmDeadlockFn>(mod, "dxvk_detach_helper_arm_deadlock");
    if (ping == nullptr || arm == nullptr || ping() != 0x4458564B)
      return 11;

    if (!arm())
      return 12;

    ExitProcess(0);
    return 13;
  }

  int childEngineExit(const char* engineDllPath) {
    HMODULE mod = LoadLibraryA(engineDllPath);
    if (!verifyEngineExports(mod))
      return 20;

    ExitProcess(0);
    return 21;
  }

  int childCacheTornWrite(const char* engineDllPath, const char* cacheDir) {
    HMODULE mod = LoadLibraryA(engineDllPath);
    if (!verifyEngineExports(mod))
      return 30;

    auto cache = DxvkShaderCache::getInstance(cacheDir, dxvk::ddi::ShaderCacheAccessAllowed);
    if (cache == nullptr)
      return 31;

    for (uint32_t i = 0; i < 8u; i++) {
      std::string name = "torn_" + std::to_string(i);
      auto shader = makeTestShader(name, 100u + i, 1024u + i * 64u);
      cache->writeShader(*shader);
    }

    auto stats = cache->getStats();
    if (stats.written != 8u || stats.failed != 0u)
      return 32;

    auto paths = DxvkShaderCache::getDefaultFilePaths(cacheDir);
    if (paths.directory.empty() || paths.lutFile.empty() || paths.binFile.empty())
      return 33;

    auto lutPath = std::filesystem::u8path(paths.directory) / std::filesystem::u8path(paths.lutFile);
    auto binPath = std::filesystem::u8path(paths.directory) / std::filesystem::u8path(paths.binFile);
    std::error_code ec;
    if (std::filesystem::file_size(lutPath, ec) == 0 || ec)
      return 34;
    if (std::filesystem::file_size(binPath, ec) == 0 || ec)
      return 35;

    // Simulate a torn record append (12-byte framing header, zero payload bytes).
    HANDLE hLut = CreateFileW(lutPath.c_str(), FILE_APPEND_DATA,
      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hLut == INVALID_HANDLE_VALUE)
      return 36;

    uint8_t torn[12] = { };
    uint32_t fakeLen = 256u;
    uint64_t fakeHash = 0xDEADBEEFCAFEBABEull;
    std::memcpy(torn, &fakeLen, sizeof(fakeLen));
    std::memcpy(torn + sizeof(fakeLen), &fakeHash, sizeof(fakeHash));

    DWORD written = 0;
    BOOL wrote = WriteFile(hLut, torn, sizeof(torn), &written, nullptr);
    FlushFileBuffers(hLut);
    CloseHandle(hLut);
    if (!wrote || written != sizeof(torn))
      return 37;

    // Exit abruptly while the engine DLL is loaded and the cache handles are open.
    ExitProcess(0);
    return 38;
  }

  int childCacheTornRead(const char* cacheDir) {
    auto cache = DxvkShaderCache::getInstance(cacheDir, dxvk::ddi::ShaderCacheAccessAllowed);
    if (cache == nullptr)
      return 40;

    for (uint32_t i = 0; i < 8u; i++) {
      std::string name = "torn_" + std::to_string(i);
      if (!verifyShaderMatch(cache, name, 100u + i, 1024u + i * 64u))
        return 41;
    }

    // Confirm the torn 12-byte tail was detected during LUT parsing.
    auto statsAfterRead = cache->getStats();
    if (statsAfterRead.rejected < 1u) {
      std::fprintf(stderr, "FAIL: torn LUT tail was not flagged as rejected\n");
      return 42;
    }

    // Appending a 9th shader must truncate the torn tail and commit cleanly.
    auto shader9 = makeTestShader("torn_8", 108u, 1024u + 8u * 64u);
    cache->writeShader(*shader9);

    auto statsAfterWrite = cache->getStats();
    if (statsAfterWrite.written != 1u || statsAfterWrite.failed != 0u)
      return 43;

    return 0;
  }

  int childCacheTornVerify9(const char* cacheDir) {
    auto cache = DxvkShaderCache::getInstance(cacheDir, dxvk::ddi::ShaderCacheAccessAllowed);
    if (cache == nullptr)
      return 50;

    for (uint32_t i = 0; i < 9u; i++) {
      std::string name = "torn_" + std::to_string(i);
      if (!verifyShaderMatch(cache, name, 100u + i, 1024u + i * 64u))
        return 51;
    }

    // The torn tail was truncated by the previous writer, so reopen is clean.
    if (cache->getStats().rejected != 0u) {
      std::fprintf(stderr, "FAIL: unexpected rejected count after LUT heal (%u)\n",
        cache->getStats().rejected);
      return 52;
    }
    return 0;
  }

  struct BusyWriterCtx {
    DxvkShaderCache*              cache = nullptr;
    std::vector<Rc<DxvkIrShader>> extras;
    std::atomic<uint32_t>         started{ 0u };
    std::atomic<uint32_t>         written{ 0u };
  };

  DWORD WINAPI busyWriterThreadProc(LPVOID param) {
    auto* ctx = reinterpret_cast<BusyWriterCtx*>(param);
    ctx->started.store(1u, std::memory_order_release);
    for (auto& shader : ctx->extras) {
      ctx->cache->writeShader(*shader);
      ctx->written.fetch_add(1u, std::memory_order_acq_rel);
    }
    return 0;
  }

  int childCacheBusyWrite(const char* engineDllPath, const char* cacheDir) {
    HMODULE mod = LoadLibraryA(engineDllPath);
    if (!verifyEngineExports(mod))
      return 60;

    auto cache = DxvkShaderCache::getInstance(cacheDir, dxvk::ddi::ShaderCacheAccessAllowed);
    if (cache == nullptr)
      return 61;

    for (uint32_t i = 0; i < 8u; i++) {
      std::string name = "base_" + std::to_string(i);
      auto shader = makeTestShader(name, 200u + i, 1024u + i * 64u);
      cache->writeShader(*shader);
    }

    if (cache->getStats().written != 8u || cache->getStats().failed != 0u)
      return 62;

    auto* ctx = new BusyWriterCtx();
    ctx->cache = cache.ptr();
    ctx->extras.reserve(256u);
    for (uint32_t i = 0; i < 256u; i++) {
      std::string name = "extra_" + std::to_string(100u + i);
      ctx->extras.push_back(makeTestShader(name, 1000u + i, 16384u));
    }

    HANDLE thread = CreateThread(nullptr, 0, busyWriterThreadProc, ctx, 0, nullptr);
    if (thread == nullptr)
      return 63;

    // Wait until the background thread is actively committing extra entries,
    // then call ExitProcess while writeShader() is in progress.
    auto t0 = std::chrono::steady_clock::now();
    while (ctx->started.load(std::memory_order_acquire) == 0u)
      Sleep(1);
    while (ctx->written.load(std::memory_order_acquire) < 2u) {
      auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
      if (elapsed >= 100)
        break;
      Sleep(1);
    }
    Sleep(2);

    ExitProcess(0);
    return 64;
  }

  int childCacheBusyRead(const char* cacheDir) {
    auto cache = DxvkShaderCache::getInstance(cacheDir, dxvk::ddi::ShaderCacheAccessAllowed);
    if (cache == nullptr)
      return 70;

    for (uint32_t i = 0; i < 8u; i++) {
      std::string name = "base_" + std::to_string(i);
      if (!verifyShaderMatch(cache, name, 200u + i, 1024u + i * 64u))
        return 71;
    }

    // Verify every surviving concurrent extra entry is byte-identical.
    uint32_t intactExtras = 0u;
    for (uint32_t i = 0; i < 256u; i++) {
      std::string name = "extra_" + std::to_string(100u + i);
      auto got = cache->lookupShader(name, makeTestCreateInfo());
      if (got == nullptr)
        continue;
      auto [ptr, len] = got->getSerializedIr();
      auto expected = makeTestIrBytes(1000u + i, 16384u);
      if (len != expected.size() || std::memcmp(ptr, expected.data(), len) != 0) {
        std::fprintf(stderr, "FAIL: corrupted extra entry %s\n", name.c_str());
        return 72;
      }
      intactExtras++;
    }

    // Confirm a fresh write after recovery commits and survives a full reopen.
    auto fresh = makeTestShader("post_exit", 9999u, 1536u);
    cache->writeShader(*fresh);
    if (cache->getStats().written != 1u || cache->getStats().failed != 0u)
      return 73;

    cache = nullptr;
    cache = DxvkShaderCache::getInstance(cacheDir, dxvk::ddi::ShaderCacheAccessAllowed);
    if (cache == nullptr)
      return 74;

    for (uint32_t i = 0; i < 8u; i++) {
      std::string name = "base_" + std::to_string(i);
      if (!verifyShaderMatch(cache, name, 200u + i, 1024u + i * 64u))
        return 75;
    }
    if (!verifyShaderMatch(cache, "post_exit", 9999u, 1536u))
      return 76;
    if (cache->getStats().rejected != 0u)
      return 77;

    std::printf("  [Test 3B child] 8/8 baseline + %u intact extra + post_exit verified\n",
      intactExtras);
    return 0;
  }

  std::filesystem::path makeTempCacheDir(const char* tag) {
    char tmpRoot[MAX_PATH] = { };
    DWORD n = GetTempPathA(MAX_PATH, tmpRoot);
    std::filesystem::path root = (n > 0 && n < MAX_PATH)
      ? std::filesystem::path(tmpRoot)
      : std::filesystem::temp_directory_path();
    std::string dirName = std::string("dxvk_dll_detach_")
      + std::to_string(GetCurrentProcessId()) + "_" + tag;
    auto dir = root / dirName;
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    return dir;
  }

  bool runRedCheck(const char* unpatchedHelperDll) {
    auto res = runSelfChild({ "--child-helper-exit", unpatchedHelperDll }, 2000);
    if (res.completed) {
      std::fprintf(stderr,
        "FAIL [Test 1a RED]: unpatched helper exited (%lu in %llu ms) instead of deadlocking\n",
        res.exitCode, static_cast<unsigned long long>(res.elapsedMs));
      return false;
    }
    std::printf("PASS [Test 1a RED]: unpatched helper deadlocked on ExitProcess as expected (WAIT_TIMEOUT after %llu ms)\n",
      static_cast<unsigned long long>(res.elapsedMs));
    return true;
  }

}

int main(int argc, char** argv) {
  if (argc == 3 && std::strcmp(argv[1], "--child-helper-exit") == 0)
    return childHelperExit(argv[2]);
  if (argc == 3 && std::strcmp(argv[1], "--child-engine-exit") == 0)
    return childEngineExit(argv[2]);
  if (argc == 4 && std::strcmp(argv[1], "--child-cache-torn-write") == 0)
    return childCacheTornWrite(argv[2], argv[3]);
  if (argc == 3 && std::strcmp(argv[1], "--child-cache-torn-read") == 0)
    return childCacheTornRead(argv[2]);
  if (argc == 3 && std::strcmp(argv[1], "--child-cache-torn-verify9") == 0)
    return childCacheTornVerify9(argv[2]);
  if (argc == 4 && std::strcmp(argv[1], "--child-cache-busy-write") == 0)
    return childCacheBusyWrite(argv[2], argv[3]);
  if (argc == 3 && std::strcmp(argv[1], "--child-cache-busy-read") == 0)
    return childCacheBusyRead(argv[2]);

  if (argc == 3 && std::strcmp(argv[1], "--red-only") == 0)
    return runRedCheck(argv[2]) ? 0 : 1;

  if (argc != 4) {
    std::fprintf(stderr, "Usage: %s <engine_dll> <patched_helper_dll> <unpatched_helper_dll>\n",
      argv[0]);
    return 2;
  }

  const char* engineDll          = argv[1];
  const char* patchedHelperDll   = argv[2];
  const char* unpatchedHelperDll = argv[3];

  // Test 1c: positive control on dynamic FreeLibrary (also warms the patched helper DLL).
  for (int i = 0; i < 3; i++) {
    HMODULE mod = LoadLibraryA(patchedHelperDll);
    if (mod == nullptr) {
      std::fprintf(stderr, "FAIL [Test 1c]: LoadLibraryA(patched helper) iter %d failed\n", i);
      return 1;
    }
    auto setSentinel = loadProc<SetSentinelFn>(mod, "dxvk_detach_helper_set_sentinel");
    if (setSentinel == nullptr) {
      std::fprintf(stderr, "FAIL [Test 1c]: missing dxvk_detach_helper_set_sentinel\n");
      FreeLibrary(mod);
      return 1;
    }
    volatile LONG sentinel = 0;
    setSentinel(&sentinel);
    if (!FreeLibrary(mod)) {
      std::fprintf(stderr, "FAIL [Test 1c]: FreeLibrary iter %d failed\n", i);
      return 1;
    }
    if (sentinel != 1) {
      std::fprintf(stderr, "FAIL [Test 1c]: static destructor did not run on FreeLibrary iter %d\n", i);
      return 1;
    }
  }
  std::printf("PASS [Test 1c]: 3x LoadLibrary/FreeLibrary ran static C++ destructor on patched helper\n");

  // Test 1a: RED reproduction on unpatched helper DLL.
  if (!runRedCheck(unpatchedHelperDll))
    return 1;

  // Test 1b: GREEN verification on patched helper DLL.
  {
    auto res = runSelfChild({ "--child-helper-exit", patchedHelperDll }, 5000);
    if (!res.completed || res.exitCode != 0 || res.elapsedMs >= 1000) {
      std::fprintf(stderr,
        "FAIL [Test 1b GREEN]: completed=%d exit=%lu elapsed=%llu ms\n",
        res.completed ? 1 : 0, res.exitCode,
        static_cast<unsigned long long>(res.elapsedMs));
      return 1;
    }
    std::printf("PASS [Test 1b GREEN]: patched helper ExitProcess exited 0 in %llu ms\n",
      static_cast<unsigned long long>(res.elapsedMs));
  }

  // Test 2: real shipped amdgpu_wddm_dxvk.dll 3x LoadLibrary/export/FreeLibrary + ExitProcess.
  for (int i = 0; i < 3; i++) {
    HMODULE mod = LoadLibraryA(engineDll);
    if (!verifyEngineExports(mod)) {
      std::fprintf(stderr, "FAIL [Test 2]: LoadLibraryA/exports failed on iter %d\n", i);
      if (mod != nullptr)
        FreeLibrary(mod);
      return 1;
    }
    if (!FreeLibrary(mod)) {
      std::fprintf(stderr, "FAIL [Test 2]: FreeLibrary failed on iter %d\n", i);
      return 1;
    }
  }
  {
    auto res = runSelfChild({ "--child-engine-exit", engineDll }, 5000);
    if (!res.completed || res.exitCode != 0 || res.elapsedMs >= 1000) {
      std::fprintf(stderr,
        "FAIL [Test 2]: engine DLL ExitProcess completed=%d exit=%lu elapsed=%llu ms\n",
        res.completed ? 1 : 0, res.exitCode,
        static_cast<unsigned long long>(res.elapsedMs));
      return 1;
    }
    std::printf("PASS [Test 2]: amdgpu_wddm_dxvk.dll 3x FreeLibrary + ExitProcess exited 0 in %llu ms\n",
      static_cast<unsigned long long>(res.elapsedMs));
  }

  // Test 3A: 2-process DxvkShaderCache durability with torn 12-byte LUT tail across ExitProcess.
  {
    auto dir = makeTempCacheDir("torn");
    std::string dirStr = dir.u8string();
    auto cleanup = [&]() {
      std::error_code ec;
      std::filesystem::remove_all(dir, ec);
    };

    auto r1 = runSelfChild({ "--child-cache-torn-write", engineDll, dirStr }, 5000);
    if (!r1.completed || r1.exitCode != 0) {
      std::fprintf(stderr, "FAIL [Test 3A p1]: completed=%d exit=%lu elapsed=%llu ms\n",
        r1.completed ? 1 : 0, r1.exitCode, static_cast<unsigned long long>(r1.elapsedMs));
      cleanup();
      return 1;
    }

    auto r2 = runSelfChild({ "--child-cache-torn-read", dirStr }, 5000);
    if (!r2.completed || r2.exitCode != 0) {
      std::fprintf(stderr, "FAIL [Test 3A p2]: completed=%d exit=%lu elapsed=%llu ms\n",
        r2.completed ? 1 : 0, r2.exitCode, static_cast<unsigned long long>(r2.elapsedMs));
      cleanup();
      return 1;
    }

    auto r3 = runSelfChild({ "--child-cache-torn-verify9", dirStr }, 5000);
    if (!r3.completed || r3.exitCode != 0) {
      std::fprintf(stderr, "FAIL [Test 3A p3]: completed=%d exit=%lu elapsed=%llu ms\n",
        r3.completed ? 1 : 0, r3.exitCode, static_cast<unsigned long long>(r3.elapsedMs));
      cleanup();
      return 1;
    }

    cleanup();
    std::printf("PASS [Test 3A]: torn LUT tail recovered (8/8 -> write #9 -> 9/9 byte-identical, p1=%llu ms)\n",
      static_cast<unsigned long long>(r1.elapsedMs));
  }

  // Test 3B: 2-process DxvkShaderCache durability with active background writeShader() across ExitProcess.
  {
    auto dir = makeTempCacheDir("busy");
    std::string dirStr = dir.u8string();
    auto cleanup = [&]() {
      std::error_code ec;
      std::filesystem::remove_all(dir, ec);
    };

    auto r1 = runSelfChild({ "--child-cache-busy-write", engineDll, dirStr }, 5000);
    if (!r1.completed || r1.exitCode != 0) {
      std::fprintf(stderr, "FAIL [Test 3B p1]: completed=%d exit=%lu elapsed=%llu ms\n",
        r1.completed ? 1 : 0, r1.exitCode, static_cast<unsigned long long>(r1.elapsedMs));
      cleanup();
      return 1;
    }

    auto r2 = runSelfChild({ "--child-cache-busy-read", dirStr }, 5000);
    if (!r2.completed || r2.exitCode != 0) {
      std::fprintf(stderr, "FAIL [Test 3B p2]: completed=%d exit=%lu elapsed=%llu ms\n",
        r2.completed ? 1 : 0, r2.exitCode, static_cast<unsigned long long>(r2.elapsedMs));
      cleanup();
      return 1;
    }

    cleanup();
    std::printf("PASS [Test 3B]: active background writer ExitProcess recovered (8/8 baseline + fresh write, p1=%llu ms)\n",
      static_cast<unsigned long long>(r1.elapsedMs));
  }

  return 0;
}
