// Copyright (c) 2026 D-Ogi
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <windows.h>

extern BOOL WINAPI _DllMainCRTStartup(HINSTANCE inst, DWORD reason, LPVOID reserved);

/* Process exit (reason == DLL_PROCESS_DETACH && reserved != NULL) arrives after
 * ExitProcess has terminated all other threads. Calling _DllMainCRTStartup would
 * invoke static C++ destructors and atexit handlers under the loader lock, where
 * any synchronization with a terminated thread deadlocks. The OS reclaims all
 * process memory and handles immediately after ExitProcess returns.
 *
 * Dynamic FreeLibrary (reserved == NULL) still delegates to _DllMainCRTStartup
 * so normal unload cleanup runs unchanged.
 */
__declspec(safebuffers)
BOOL WINAPI dxvk_wddm2_dll_entry(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_DETACH && reserved != NULL)
        return TRUE;

    return _DllMainCRTStartup(inst, reason, reserved);
}
