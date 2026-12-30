// Copyright (c) 2026 D-Ogi
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Test helper DLL for process-exit DLL_PROCESS_DETACH verification.
// Compiled twice in meson.build: once with dxvk_wddm2_dll_entry (patched) and
// once with the default _DllMainCRTStartup entry point (unpatched baseline).
#include <windows.h>

namespace {

  HANDLE         g_worker_ready     = nullptr;
  HANDLE         g_worker_stop      = nullptr;
  HANDLE         g_worker_done      = nullptr;
  HANDLE         g_worker_thread    = nullptr;
  volatile LONG  g_armed_deadlock   = 0;
  volatile LONG  g_armed_sentinel   = 0;
  volatile LONG* g_sentinel         = nullptr;

  DWORD WINAPI detachWorkerProc(LPVOID) {
    SetEvent(g_worker_ready);
    WaitForSingleObject(g_worker_stop, INFINITE);
    SetEvent(g_worker_done);
    return 0;
  }

  // Models a static C++ object (such as a logger or thread-pool owner) whose
  // destructor runs from _DllMainCRTStartup during DLL_PROCESS_DETACH.
  struct StaticTeardownGuard {
    ~StaticTeardownGuard() {
      if (g_armed_sentinel && g_sentinel != nullptr)
        InterlockedExchange(g_sentinel, 1);

      if (g_armed_deadlock && g_worker_stop != nullptr && g_worker_done != nullptr) {
        // Under ExitProcess, Windows terminates all other threads before
        // running DLL_PROCESS_DETACH, so the worker can never signal
        // g_worker_done. An unpatched DLL deadlocks here indefinitely; a
        // patched DLL skips _DllMainCRTStartup on process exit.
        SetEvent(g_worker_stop);
        WaitForSingleObject(g_worker_done, INFINITE);
      }
    }
  };

  StaticTeardownGuard g_teardown_guard;

}

extern "C" __declspec(dllexport) int __cdecl dxvk_detach_helper_arm_deadlock(void) {
  if (g_armed_deadlock)
    return 1;

  g_worker_ready = CreateEventA(nullptr, TRUE, FALSE, nullptr);
  g_worker_stop  = CreateEventA(nullptr, TRUE, FALSE, nullptr);
  g_worker_done  = CreateEventA(nullptr, TRUE, FALSE, nullptr);

  if (g_worker_ready == nullptr || g_worker_stop == nullptr || g_worker_done == nullptr)
    return 0;

  g_worker_thread = CreateThread(nullptr, 0, detachWorkerProc, nullptr, 0, nullptr);
  if (g_worker_thread == nullptr)
    return 0;

  if (WaitForSingleObject(g_worker_ready, 5000) != WAIT_OBJECT_0)
    return 0;

  InterlockedExchange(&g_armed_deadlock, 1);
  return 1;
}

extern "C" __declspec(dllexport) void __cdecl dxvk_detach_helper_set_sentinel(volatile LONG* ptr) {
  g_sentinel = ptr;
  InterlockedExchange(&g_armed_sentinel, ptr != nullptr ? 1 : 0);
}

extern "C" __declspec(dllexport) int __cdecl dxvk_detach_helper_ping(void) {
  return 0x4458564B;
}
