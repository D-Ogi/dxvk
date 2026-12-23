/* Copyright (c) 2026 D-Ogi */
/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * bc250_dxvk_engine.h - boundary between the BC-250 system D3D10/11 user-mode driver ("shell", the
 * UserModeDriverName DLL) and its DXVK engine ("engine", amdgpu_wddm_dxvk.dll, DXVK fork branch
 * amdgpu-wddm/ddi-engine).
 *
 * Revision r16, ABI 1.11. This file in the DXVK fork is the only copy; the shell includes it from the DXVK
 * source checkout it builds against, like its other DXVK-facing headers.
 *
 * Versions. A minor version adds and never changes: an engine of minor n serves a shell built for any minor
 * up to n. What a minor version adds sits behind a new interface (QueryInterface on the engine device) or a
 * new function, so a shell that needs it gets E_NOINTERFACE from an older engine rather than a wrong result.
 *   1.0  r1: IBc250DxvkDevice.
 *   1.1  r2: IBc250DxvkDevice1 (Blt1, DXGI Blt with a source rectangle).
 *   1.2  r3: IBc250DxvkDevice2 (CreateTexture2DFromImage2, a runtime image with the shell's own tiling).
 *        Erratum: r2 said the shell may choose the tiling of a runtime allocation, but no engine honoured that
 *        through CreateTexture2DFromImage; an r2 shell that did so got OPTIMAL handling of its image.
 *   1.2  r4: no interface change. The engine takes the streams of a gs_5_0 output signature from the program's
 *        dcl_stream blocks, so stream output on streams 1-3 works with the Stream = 0 the shell passes.
 *   1.3  r5: IBc250DxvkDevice3 (CheckFeatureSupportAtLevel, the engine's feature answers at any level it
 *        accepts, for the shell's check of its adapter-level GetCaps answers).
 *   1.4  r6: IBc250DxvkDevice4 (TrimMemory; TakeDeferredError for the errors of calls that return nothing).
 *        Running out of memory is no longer fatal: creation methods and Map return E_OUTOFMEMORY (E6). Before
 *        1.4 an allocation that found no memory ended the process.
 *   1.4  r7: no interface change. The engine DLL is amdgpu_wddm_dxvk.dll (was bc250dxvk.dll); AbiVersion and
 *        the Map error mapping are stated precisely (E6, BC250_DXVK_DEVICE_CREATE_INFO).
 *   1.4  r8: no interface change. GetAdapterInfo reports up to 12_1 (DXVK's own 12_0/12_1 checks: tiled
 *        resources tier 2, typed UAV loads, conservative rasterization, ROVs). A shell that requests at most
 *        11_1 is unaffected; a level above 11_1 needs the WDDM 2.0 D3D11 DDI in the shell.
 *   1.4  r9: no interface change. E2 states the BD-165 CPU-only translation workers and the persistent
 *        shader cache, which writes inline on the converting thread without a separate cache writer.
 *   1.5  r10: Bc250DxvkEngineGetAppOptions, a second export: the dxgi.* options of DXVK's own configuration for
 *        the process (app profiles, dxvk.conf, DXVK_CONFIG), which the engine has no swap chain to apply. A shell
 *        that finds no such export (an engine before 1.5) has no options from it.
 *   1.6  r11: IBc250DxvkDevice5 (PrepareOffer, EndOffer): the memory of an engine resource as allocations of its
 *        own, for DXGI OfferResources and ReclaimResources of resources that have no runtime allocation (BD-309).
 *   1.7  r12: BC250_DXVK_SHELL_SERVICES::WorkerScope (BD-327): each pipeline worker thread tells the shell when it
 *        starts and ends, so that the shell can admit the driver-internal memory calls of hosted RADV on it. The
 *        member is at the end of the structure: the engine reads it only when Services->Size includes it, and it
 *        accepts the shorter structure of a shell before 1.7. An engine before 1.7 ignores the member.
 *   1.8  r13: IBc250DxvkDevice6 (TrackResourceMemory, SetMemoryReporting, ReportMemory) and the Services members
 *        ResolveMemory and MemoryEvents (BD-373): the kernel allocation of each engine resource for the UMD
 *        logging provider of WDDM 1.2. The members are at the end of the structure; the engine tracks no resource
 *        when Services->Size does not include both, so a shell before 1.8 sees no change.
 *   1.9  r14: IBc250DxvkDevice7 (GetBufferCreateInfo, CreateBufferFromVkBuffer): E5 for buffers, a buffer on a
 *        shell-owned VkBuffer, for shared buffers on runtime allocations (BD-373).
 *   1.10 r15: BC250_DXVK_DEVICE_CREATE_INFO::ConfigOverrides: optional per-device DXVK configuration overrides
 *        ("key = value" lines or semicolon-separated entries; NULL = none), parsed directly into the device's
 *        dxvk::Config without reading or mutating the process-wide DXVK_CONFIG environment variable. The member
 *        is at the end of BC250_DXVK_DEVICE_CREATE_INFO: the engine reads it only when info->Size includes it,
 *        accepts the v1.0..1.9 size BC250_DXVK_DEVICE_CREATE_INFO_SIZE_1_9, and refuses any smaller or
 *        intermediate size with E_INVALIDARG.
 *   1.11 r16: IBc250DxvkDevice8 (SetShaderWithIfaces, GetMaxIfaceSlots): the shader of one stage together with the
 *        data of its interface slots, for PFND3D11DDI_SETSHADER_WITH_IFACES. The slot data lives in a constant
 *        buffer above the API slot count, which no XSSetConstantBuffers of the shell can reach (BD-593).
 *
 * WDK-free by construction. DXVK's util_gdi.h declares private extern-C D3DKMT prototypes that collide with
 * the WDK's in one translation unit, so nothing here needs d3d10umddi.h or a DXVK header: windows.h, the SDK's
 * d3d11_4.h and vulkan_core.h only. A shell translation unit that includes d3d10umddi.h can include this header;
 * an engine translation unit never includes d3d10umddi.h. C++ only (COM interfaces).
 *
 * Division of work
 *
 *   shell   OpenAdapter10_2, GetCaps, every DDI table and handle (D3D11 device/context and DXGI), translation of
 *           DDI arguments to D3D11 descriptions, RuntimeDomain, hosted RADV bootstrap (hosted contract v5),
 *           VkInstance/VkDevice lifetime, runtime allocations (primaries, back buffers, shared resources),
 *           pfnPresentCb and every other runtime callback, error reporting (pfnSetErrorCb).
 *   engine  DXVK's D3D11 device and immediate context on the imported Vulkan device, exposed through the SDK's
 *           D3D11 COM interfaces, plus IBc250DxvkDevice for what those interfaces cannot express: shaders from
 *           DDI token streams, input layouts from register numbers, textures on runtime allocations, present
 *           submission, resource identity rotation, DXGI Blt. The engine never calls a runtime callback; it
 *           reaches the runtime only inside hosted RADV calls.
 *
 * Ownership and threading rules
 *
 *   E1  Vulkan objects. The shell creates VkInstance and VkDevice (hosted RADV, with its bc250_host chain) and
 *       destroys them only after the engine device's final Release returned 0. The engine imports both and never
 *       destroys them. Before vkCreateDevice the shell calls QueryDeviceRequirements and enables at least the
 *       returned extensions and features on one queue of the returned family.
 *   E2  Threads (ABI 1.0 = inline mode). Every Vulkan call the engine makes happens on the thread that is
 *       inside an engine call (a COM method of an engine object or an IBc250DxvkDevice method). The engine starts
 *       no thread that calls Vulkan: DXVK's CS, submit, finish, descriptor, presenter and adapter threads are not
 *       started in this mode. BD-165 pipeline workers may translate shader IR on the CPU and queue the result.
 *       The one exception is pipeline creation (BD-216): with dxvk.compilePipelinesOnWorkers (default true) the
 *       workers also create pipeline libraries and optimized graphics pipelines, outside any engine call and
 *       outside RuntimeDomain. Their only Vulkan calls are vkCreateGraphicsPipelines, vkCreateComputePipelines,
 *       vkGetShaderModuleCreateInfoIdentifierEXT and, in a 32-bit process, vkDestroyPipeline of a library they
 *       created. Each worker calls Services.WorkerScope(shell, TRUE) when it starts and (shell, FALSE) before it
 *       ends, on its own thread (1.7). Inside that scope the shell admits only the driver-internal memory calls of
 *       hosted RADV, such as a new shader arena (BD-327); it refuses every other runtime callback there, and it
 *       refuses all of them after the device's DestroyDevice returned (a shell keeps them admitted until the
 *       engine device's final Release joined the workers, or refuses them before DestroyDevice returns when that
 *       Release did not happen). A create that a refused call fails is
 *       repeated by the engine on the calling thread in RuntimeDomain (CreateShader, SubmitForPresent, or the
 *       draw that needs it). With the
 *       option false, creation of Vulkan pipelines stays on the calling thread in RuntimeDomain. A persistent cache writes
 *       the converted IR on the converting thread, including these CPU workers, with no separate cache writer.
 *       Cache access requires an ordinary process profile and no thread impersonation; a failed policy or cache
 *       operation falls back to conversion. Workers are joined before device teardown. DXVK's fence thread starts
 *       only for ID3D11Fence::SetEventOnCompletion, which the shell does not call (DDI fences are the shell's). The shell
 *       calls the engine only from inside a DDI entry that holds the device's RuntimeDomain scope, so hosted RADV
 *       may use runtime callbacks throughout. The shell does not report D3D11DDICAPS_FREETHREADED; the runtime
 *       then enters one device from one thread at a time.
 *       A later minor version may add a broker mode; the engine will only use it when the shell asks for it.
 *   E3  Submission. ID3D11DeviceContext::Flush and IBc250DxvkDevice::SubmitForPresent return only after every
 *       command recorded before them was submitted to hosted RADV (vkQueueSubmit returned). Other entries may
 *       submit too (DXVK flushes by size and on synchronizing calls). Services.QueueLock brackets every engine
 *       vkQueueSubmit and vkQueueWaitIdle.
 *   E4  D3D11 objects. The shell creates one engine object per DDI object through the D3D11 interfaces or
 *       IBc250DxvkDevice, keeps one reference in the DDI handle memory, and releases it in the matching DDI
 *       Destroy. The runtime destroys children before the device, so the engine device's final Release (in the
 *       shell's DestroyDevice) returns 0; a nonzero return is a shell leak: the shell must not destroy the
 *       VkDevice then (leak rather than use-after-free) and should log it. Final Release drains the GPU.
 *   E5  Runtime allocations. For resources whose memory the runtime must own (primary, anything passed to
 *       pfnPresentCb, shared) the shell allocates through the runtime, imports the allocation into Vulkan
 *       (hosted import), creates and binds the VkImage and wraps it with CreateTexture2DFromImage(2). The shell
 *       keeps the VkImage, VkDeviceMemory and runtime allocation. On DDI DestroyResource it calls
 *       WaitForResourceIdle, releases the texture (views are released first by the runtime), then destroys
 *       the image, frees the memory and deallocates (primaries immediately, others possibly deferred to Flush).
 *       After WaitForResourceIdle and the last release the engine never references that VkImage again.
 *   E6  Errors. Methods that return HRESULT return it. E_OUTOFMEMORY is returned, never thrown: an engine
 *       allocation that finds no memory fails the creation method or Map that needed it with E_OUTOFMEMORY and
 *       leaves no object and no mapping behind. Calls that return nothing (void D3D11 methods, and recorded work
 *       the engine executes inside a later call) record their first error for IBc250DxvkDevice4::
 *       TakeDeferredError; before 1.4 they reported nothing. Engine results are D3D11/DXGI API codes, not DDI codes:
 *       the shell maps them to the set the DDI entry allows before pfnSetErrorCb (any other code is critical, and
 *       the runtime then removes the device): DXGI_ERROR_WAS_STILL_DRAWING becomes DXGI_DDI_ERR_WASSTILLDRAWING (Map
 *       with DONOTWAIT, query data), and device loss becomes D3DDDIERR_DEVICEREMOVED where the entry allows it. Map
 *       is an AllowMapErrors entry (only DXGI_DDI_ERR_WASSTILLDRAWING with DONOTWAIT, and D3DDDIERR_DEVICEREMOVED):
 *       it has no code for E_OUTOFMEMORY, so the shell reports an E_OUTOFMEMORY from Map as D3DDDIERR_DEVICEREMOVED
 *       and answers as a removed device from then on. Creation entries are AllowOutOfMemory and pass E_OUTOFMEMORY
 *       through. After Flush, SubmitForPresent and any failed call, ID3D11Device::GetDeviceRemovedReason tells
 *       device loss apart (any failure code; DXVK reports DXGI_ERROR_DEVICE_RESET for every lost-device status).
 *       Engine waits are bounded by hosted RADV's own fence wait rules; the engine adds no infinite spin.
 *
 * Layout mirrors. The structures marked "layout = X" have the size and member order of the WDK structure X so
 * that the shell may copy arrays with memcpy; the shell's translation unit checks this with static_assert. The
 * engine never includes the WDK to check it.
 */
#pragma once

#ifndef __cplusplus
#error "bc250_dxvk_engine.h is a C++ header (COM interfaces)"
#endif

#include <cstddef>
#include <windows.h>
#include <d3d11_4.h>
#include <vulkan/vulkan.h>

#define BC250_DXVK_ENGINE_ABI_MAJOR 1u
#define BC250_DXVK_ENGINE_ABI_MINOR 11u
#define BC250_DXVK_ENGINE_ABI_VERSION ((BC250_DXVK_ENGINE_ABI_MAJOR << 16) | BC250_DXVK_ENGINE_ABI_MINOR)

/* The Vulkan objects the shell owns (E1). */
struct BC250_DXVK_VULKAN_INSTANCE {
    UINT32 Size;
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr; /* hosted RADV's entry; the engine loads no Vulkan DLL */
    VkInstance Instance;
    UINT32 ApiVersion;                             /* VkApplicationInfo::apiVersion used at vkCreateInstance */
    UINT32 ExtensionCount;
    const char *const *ExtensionNames;             /* enabled instance extensions */
    VkPhysicalDevice PhysicalDevice;               /* the physical device of this runtime adapter */
};

/* E1: what the engine needs from vkCreateDevice. Engine-owned memory until FreeDeviceRequirements. */
struct BC250_DXVK_DEVICE_REQUIREMENTS {
    UINT32 Size;
    UINT32 ExtensionCount;
    const char *const *ExtensionNames;
    const VkPhysicalDeviceFeatures2 *Features;     /* full pNext chain; the shell may copy and extend it */
    UINT32 QueueFamily;                            /* one queue of this family is imported */
    void *Owner;                                   /* engine bookkeeping, do not touch */
};

struct BC250_DXVK_VULKAN_DEVICE {
    UINT32 Size;
    VkDevice Device;
    VkQueue Queue;
    UINT32 QueueFamily;
    UINT32 ExtensionCount;                         /* exactly as enabled at vkCreateDevice */
    const char *const *ExtensionNames;
    const VkPhysicalDeviceFeatures2 *Features;     /* exactly as enabled at vkCreateDevice */
};

struct BC250_DXVK_MEMORY_EVENT;

/* Services the shell provides to one engine device. Any member may be NULL. */
struct BC250_DXVK_SHELL_SERVICES {
    UINT32 Size;
    void *Shell;
    /* E3: Lock(TRUE) before and Lock(FALSE) after each engine vkQueueSubmit/vkQueueWaitIdle, same thread. */
    void (APIENTRY *QueueLock)(void *shell, BOOL lock);
    /* Engine log lines (DXVK logger), one line per call without prefix or newline; level 1 error, 2 warning,
     * 3 info, 4 debug, filtered by DXVK_LOG_LEVEL (default info). Called from the start of CreateDevice (so a
     * failed CreateDevice reports its reason here) until the final Release returns, on the thread of the engine
     * call that logs, with the engine's log lock held: it must not call the engine. The DXVK logger is per
     * process: while devices with a Log exist, every line goes to the Log of the oldest of them and no log
     * file is written. Lines logged with no such device (QueryDeviceRequirements, GetAdapterInfo) go to the
     * file in DXVK_LOG_PATH, if set, or nowhere. */
    void (APIENTRY *Log)(void *shell, UINT32 level, const char *message);
    /* 1.7 (E2, BD-327): WorkerScope(shell, TRUE) on a pipeline worker thread of this device when it starts, and
     * WorkerScope(shell, FALSE) on the same thread before it ends. Not called on any other thread. Every call of
     * a worker that started returns before the engine device's final Release returns. The shell must not call
     * the engine from it. */
    void (APIENTRY *WorkerScope)(void *shell, BOOL enter);
    /* 1.8 (BD-373): the kernel allocation (D3DKMT_HANDLE) of a VkDeviceMemory of this device, and its size in
     * *bytes; 0 when the memory is not one kernel allocation (imported, sparse) or the shell cannot tell. Called
     * inside an engine call, on its thread, for memory that is alive; it must not lock, call the kernel or call
     * the engine. */
    UINT64 (APIENTRY *ResolveMemory)(void *shell, VkDeviceMemory memory, UINT64 *bytes);
    /* 1.8 (BD-373): allocation events of tracked resources (IBc250DxvkDevice6), count >= 1. Called inside an
     * engine call while reporting is on, or inside ReportMemory, with an engine lock held: the shell writes the
     * events and must not call the engine. */
    void (APIENTRY *MemoryEvents)(void *shell, const BC250_DXVK_MEMORY_EVENT *events, UINT32 count);
};

/* The size of BC250_DXVK_SHELL_SERVICES before 1.7: the smallest Services->Size an engine accepts. */
#define BC250_DXVK_SHELL_SERVICES_SIZE_1_0 (offsetof(BC250_DXVK_SHELL_SERVICES, WorkerScope))
/* The size of BC250_DXVK_SHELL_SERVICES in 1.7. */
#define BC250_DXVK_SHELL_SERVICES_SIZE_1_7 (offsetof(BC250_DXVK_SHELL_SERVICES, ResolveMemory))

/* ABI 1.8 (BD-373): one allocation event of a tracked resource, in the terms of the UMD logging provider. */
#define BC250_DXVK_MEMORY_EVENT_MAP     1u         /* the resource got this memory */
#define BC250_DXVK_MEMORY_EVENT_UNMAP   2u         /* the resource lost this memory; the values of its map */
#define BC250_DXVK_MEMORY_EVENT_RUNDOWN 3u         /* the resource has this memory (ReportMemory) */
#define BC250_DXVK_MEMORY_RENAMED       0x1u       /* storage of a Map with DISCARD, or of a dynamic texture's Map */
struct BC250_DXVK_MEMORY_EVENT {
    UINT32 Kind;
    UINT32 Flags;
    UINT64 Resource;                               /* the cookie of TrackResourceMemory */
    UINT64 Allocation;                             /* ResolveMemory of the memory */
    UINT64 Offset;                                 /* byte range in the kernel allocation */
    UINT64 Size;
    UINT64 AllocationSize;                         /* *bytes of ResolveMemory */
};

#define BC250_DXVK_THREADING_INLINE 0u

struct BC250_DXVK_DEVICE_CREATE_INFO {
    UINT32 Size;
    /* The version the shell requires, encoded as BC250_DXVK_ENGINE_ABI_VERSION: the engine's major with the
     * lowest minor whose additions the shell calls. It is not the version of the header the shell compiled
     * against. The engine checks only the major; the additions of a minor are reached through QueryInterface,
     * which returns E_NOINTERFACE on an older engine. */
    UINT32 AbiVersion;
    const BC250_DXVK_VULKAN_INSTANCE *Instance;
    const BC250_DXVK_VULKAN_DEVICE *Device;
    const BC250_DXVK_SHELL_SERVICES *Services;
    D3D_FEATURE_LEVEL FeatureLevel;                /* the level the runtime creates the device at */
    UINT32 Threading;                              /* BC250_DXVK_THREADING_INLINE */
    UINT32 Flags;                                  /* 0 */
    /* 1.10: optional per-device DXVK configuration overrides (UTF-8 / ASCII "key = value" lines, or
     * semicolon-separated entries; NULL = none). Applied directly into the device's dxvk::Config above the
     * process configuration without reading or mutating DXVK_CONFIG. Read only when
     * Size >= sizeof(BC250_DXVK_DEVICE_CREATE_INFO). */
    const char *ConfigOverrides;
};

/* The size of BC250_DXVK_DEVICE_CREATE_INFO before 1.10 (ABI 1.0..1.9): the smallest info->Size an engine accepts. */
#define BC250_DXVK_DEVICE_CREATE_INFO_SIZE_1_0 (offsetof(BC250_DXVK_DEVICE_CREATE_INFO, ConfigOverrides))
#define BC250_DXVK_DEVICE_CREATE_INFO_SIZE_1_9 BC250_DXVK_DEVICE_CREATE_INFO_SIZE_1_0

#if defined(_WIN64)
static_assert(BC250_DXVK_DEVICE_CREATE_INFO_SIZE_1_9 == 48u, "ABI 1.9 BC250_DXVK_DEVICE_CREATE_INFO size on x64");
static_assert(sizeof(BC250_DXVK_DEVICE_CREATE_INFO) == 56u, "ABI 1.10 BC250_DXVK_DEVICE_CREATE_INFO size on x64");
#elif defined(_WIN32)
static_assert(BC250_DXVK_DEVICE_CREATE_INFO_SIZE_1_9 == 32u, "ABI 1.9 BC250_DXVK_DEVICE_CREATE_INFO size on x86");
static_assert(sizeof(BC250_DXVK_DEVICE_CREATE_INFO) == 36u, "ABI 1.10 BC250_DXVK_DEVICE_CREATE_INFO size on x86");
#endif

struct BC250_DXVK_ADAPTER_INFO {
    UINT32 Size;
    D3D_FEATURE_LEVEL MaxFeatureLevel;             /* for D3D11DDICAPS_3DPIPELINESUPPORT; capped at 11_1 before r8 */
};

/* layout = D3D11_1DDIARG_SIGNATURE_ENTRY2 (D3D11_1DDIARG_SIGNATURE_ENTRY: pass Stream = 0). When every entry of a
 * gs_5_0 output signature has Stream 0, the engine derives the streams from the program's dcl_stream blocks. */
struct BC250_DXVK_SIGNATURE_ENTRY {
    UINT SystemValue;                              /* D3D10_SB_NAME */
    UINT Register;                                 /* D3D10_SB_... register index; ~0u for none */
    BYTE Mask;                                     /* xyzw in bits 0-3 */
    BYTE Stream;                                   /* GS output stream */
    UINT ComponentType;                            /* D3D10_SB_REGISTER_COMPONENT_TYPE */
    UINT MinPrecision;                             /* D3D11_SB_OPERAND_MIN_PRECISION */
};

struct BC250_DXVK_SIGNATURE {
    const BC250_DXVK_SIGNATURE_ENTRY *Entries;
    UINT NumEntries;
};

/* layout = D3D11DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY */
struct BC250_DXVK_SO_ENTRY {
    UINT Stream;
    UINT OutputSlot;
    UINT RegisterIndex;                            /* ~0u: gap ("skip") entry */
    BYTE RegisterMask;
};

struct BC250_DXVK_STREAM_OUTPUT {
    const BC250_DXVK_SO_ENTRY *Entries;
    UINT NumEntries;
    const UINT *BufferStrides;
    UINT NumStrides;
    UINT RasterizedStream;
};

/* One DDI shader: the runtime's pShaderCode (version token, length token in DWORDs, instructions) and the
 * signatures the runtime passes with it (D3D11_1DDIARG_STAGE_IO_SIGNATURES or ..._TESSELLATION_IO_SIGNATURES).
 * The stage comes from the version token. */
struct BC250_DXVK_SHADER_DESC {
    UINT Size;
    const UINT *Code;
    BC250_DXVK_SIGNATURE Input;
    BC250_DXVK_SIGNATURE Output;
    BC250_DXVK_SIGNATURE PatchConstant;            /* hull output / domain input; empty otherwise */
    const BC250_DXVK_STREAM_OUTPUT *StreamOutput;  /* CreateGeometryShaderWithStreamOutput only, else NULL */
};
/* With StreamOutput, Code may be NULL or a vertex or domain program: the stream output then captures that
 * stage's output through a pass-through geometry shader built from Output (or Input when Output is empty).
 * The shader is always an ID3D11GeometryShader. The pass-through emits each point, line or triangle it
 * receives, so strips stream out as lists and a rasterized stream draws the primitives unchanged. Not
 * supported without a geometry program: adjacency and patch topologies. */

/* The output of the shell's DDI element-layout translation (driver/umd/dxvk/input-layout-data.h): vertex
 * attributes addressed by input register, bindings compacted without renumbering slots. */
struct BC250_DXVK_VERTEX_ATTRIBUTE {
    UINT Location;
    UINT Binding;
    VkFormat Format;
    UINT Offset;
};

struct BC250_DXVK_VERTEX_BINDING {
    UINT Binding;
    UINT Extent;
    VkVertexInputRate InputRate;
    UINT Divisor;
};

struct BC250_DXVK_INPUT_LAYOUT {
    UINT NumAttributes;
    const BC250_DXVK_VERTEX_ATTRIBUTE *Attributes;
    UINT NumBindings;
    const BC250_DXVK_VERTEX_BINDING *Bindings;
};

/* DXGI_DDI_ARG_BLT without the WDK handles. */
#define BC250_DXVK_BLT_RESOLVE 0x1u
#define BC250_DXVK_BLT_CONVERT 0x2u
#define BC250_DXVK_BLT_STRETCH 0x4u
#define BC250_DXVK_BLT_PRESENT 0x8u

struct BC250_DXVK_BLT {
    ID3D11Resource *Destination;
    UINT DestinationSubresource;
    RECT DestinationRect;                          /* DstLeft, DstTop, DstRight, DstBottom */
    ID3D11Resource *Source;
    UINT SourceSubresource;
    UINT Flags;                                    /* BC250_DXVK_BLT_* */
    UINT Rotation;                                 /* DXGI_DDI_MODE_ROTATION */
};

/* DXGI_DDI_ARG_BLT1 without the WDK handles (ABI 1.1). */
struct BC250_DXVK_BLT1 {
    ID3D11Resource *Destination;
    UINT DestinationSubresource;
    RECT DestinationRect;                          /* DstLeft, DstTop, DstRight, DstBottom */
    ID3D11Resource *Source;
    UINT SourceSubresource;
    RECT SourceRect;                               /* SrcLeft, SrcTop, SrcRight, SrcBottom */
    UINT Flags;                                    /* BC250_DXVK_BLT_* */
    UINT Rotation;                                 /* DXGI_DDI_MODE_ROTATION */
};

/* The engine device. Obtained from CreateDevice; its final Release destroys the D3D11 device (E4). */
MIDL_INTERFACE("cd06519b-e51d-4551-9aff-285ec5c7b7b8")
IBc250DxvkDevice : public IUnknown {
    /* The D3D11 device (ID3D11Device .. ID3D11Device5, same object) and its immediate context. The returned
     * references are separate COM objects; release them before the final Release of this interface. */
    virtual HRESULT STDMETHODCALLTYPE GetD3D11Device(REFIID riid, void **device) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetImmediateContext(REFIID riid, void **context) = 0;

    /* A shader from a DDI token stream. riid names the stage interface (ID3D11VertexShader, ...,
     * ID3D11GeometryShader for stream output); it must match the version token. The engine builds a DXBC
     * container with register-derived semantic names; names are consistent across stages and stream output. */
    virtual HRESULT STDMETHODCALLTYPE CreateShader(const BC250_DXVK_SHADER_DESC *desc, REFIID riid,
                                                   void **shader) = 0;

    /* An input layout from register-addressed attributes (DDI CreateElementLayout has no VS bytecode). */
    virtual HRESULT STDMETHODCALLTYPE CreateInputLayout(const BC250_DXVK_INPUT_LAYOUT *layout,
                                                        ID3D11InputLayout **inputLayout) = 0;

    /* Vertex format lookup for the shell's element-layout translation: the Vulkan format the engine uses for a
     * vertex attribute of this DXGI format and its size in bytes. E_INVALIDARG if not a vertex format. */
    virtual HRESULT STDMETHODCALLTYPE GetVertexFormat(DXGI_FORMAT format, VkFormat *vkFormat,
                                                      UINT *elementSize) = 0;

    /* E5: a texture on a shell-owned VkImage. GetImageCreateInfo returns what the engine's D3D11 texture expects
     * for desc: type, format, extent, levels, layers, samples, usage, flags, and LINEAR tiling where DXVK itself
     * would fall back to it. info->pNext may point to a VkImageFormatListCreateInfo that the engine device owns
     * until its final Release: keep it in the chain (drivers keep compression on mutable-format images only with
     * a list) and link the shell's own structures in front of it. The shell may add usage bits; it must not
     * remove usage or flags. Only GPU-only textures qualify: Usage DEFAULT or IMMUTABLE, CPUAccessFlags 0, not
     * TILED (E_INVALIDARG otherwise); the SHARED, SHARED_NTHANDLE and SHARED_KEYEDMUTEX MiscFlags are ignored,
     * sharing is the shell's. CPU-accessible textures come from ID3D11Device::CreateTexture2D, with engine-owned
     * memory. CreateTexture2DFromImage takes the image to have the returned tiling; an image with another tiling
     * goes through IBc250DxvkDevice2::CreateTexture2DFromImage2. */
    virtual HRESULT STDMETHODCALLTYPE GetImageCreateInfo(const D3D11_TEXTURE2D_DESC1 *desc,
                                                         VkImageCreateInfo *info) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateTexture2DFromImage(const D3D11_TEXTURE2D_DESC1 *desc, VkImage image,
                                                               ID3D11Texture2D **texture) = 0;

    /* E5: submits pending work that references the resource and waits until the GPU finished all of it. */
    virtual HRESULT STDMETHODCALLTYPE WaitForResourceIdle(ID3D11Resource *resource) = 0;

    /* DDI ResourceIsStagingBusy: S_OK idle, S_FALSE busy. Never waits. */
    virtual HRESULT STDMETHODCALLTYPE IsResourceBusy(ID3D11Resource *resource, UINT subresource) = 0;

    /* DXGI PresentDXGI/Present1, before the shell's present ordering and pfnPresentCb: ends the engine frame
     * and submits everything recorded so far (E3). Does not wait for the GPU. After the submission it compiles
     * optimized pipelines that draws deferred (E2 keeps them off the drawing thread; fast-linked pipelines serve
     * until then; with dxvk.compilePipelinesOnWorkers only those whose compile failed on a worker), starting compiles for up to dxvk.inlinePipelineBudget microseconds (default 2000, 0 never
     * compiles them). After a call that compiled them for T, later calls compile none for T * (100 - share) /
     * share, share being dxvk.inlineOptimizedShare (percent, default 10, 100 compiles at every call). When DXVK_HUD or dxvk.hud enables HUD items, it first draws the HUD over subresource of
     * source, a 2D color attachment texture; any other source presents without it. The source and subresource
     * are otherwise not used. */
    virtual HRESULT STDMETHODCALLTYPE SubmitForPresent(ID3D11Resource *source, UINT subresource) = 0;

    /* DXGI RotateResourceIdentities: resource i takes the storage of resource i + 1, the last one that of the
     * first, in command order: work recorded before the call keeps the old storage, views created before it
     * see the new one. The shell rotates its own allocation handles the same way; E5 then applies to the
     * VkImage a resource holds after the rotation. Resources must be distinct GPU-only textures with
     * identical properties, otherwise E_INVALIDARG and nothing moves. */
    virtual HRESULT STDMETHODCALLTYPE RotateResourceIdentities(ID3D11Resource *const *resources, UINT count) = 0;

    /* DXGI Blt: the whole source subresource onto DestinationRect, stretching, converting and resolving as the
     * two resources require; the flags are not needed for that. Between an sRGB and a UNORM format the encoded
     * values move unchanged. ROTATE180 mirrors both axes; ROTATE90/270 and multisampled destinations return
     * E_NOTIMPL. Both resources must be GPU-only 2D textures, otherwise E_INVALIDARG. With
     * BC250_DXVK_BLT_PRESENT the engine submits before returning and compiles deferred pipelines, as
     * SubmitForPresent does (E3). */
    virtual HRESULT STDMETHODCALLTYPE Blt(const BC250_DXVK_BLT *blt) = 0;
};

/* ABI 1.1. The same object as IBc250DxvkDevice; QueryInterface on it, E_NOINTERFACE from a 1.0 engine. */
MIDL_INTERFACE("dc4086a8-6806-4577-89c7-c764c75e0635")
IBc250DxvkDevice1 : public IBc250DxvkDevice {
    /* DXGI Blt1: SourceRect of the source subresource onto DestinationRect, otherwise as Blt. Both rectangles
     * are in the coordinates of their own subresource, must be non-empty and lie inside it (E_INVALIDARG
     * otherwise); sizes that differ stretch. ROTATE180 turns the content within DestinationRect; the shell
     * passes DestinationRect as the runtime gives it. */
    virtual HRESULT STDMETHODCALLTYPE Blt1(const BC250_DXVK_BLT1 *blt) = 0;
};

/* ABI 1.2. The same object as IBc250DxvkDevice; QueryInterface on it, E_NOINTERFACE from an older engine. */
MIDL_INTERFACE("264889a8-61e8-4fee-ba1f-575062a45244")
IBc250DxvkDevice2 : public IBc250DxvkDevice1 {
    /* E5 for an image whose tiling the shell chose, such as a LINEAR runtime allocation. info is the
     * VkImageCreateInfo the shell created image with. Compared with what GetImageCreateInfo returns for desc,
     * it must have the same type, format, extent, levels, layers and samples, every returned usage bit and
     * flag, and the same view formats in a VkImageFormatListCreateInfo in its chain when one was returned.
     * Tiling must be OPTIMAL or LINEAR, and LINEAR where GetImageCreateInfo returned LINEAR. E_INVALIDARG
     * otherwise, and when the engine cannot use such an image for desc with that tiling. The engine then uses
     * the image with that tiling (format features, layouts); otherwise as CreateTexture2DFromImage. */
    virtual HRESULT STDMETHODCALLTYPE CreateTexture2DFromImage2(const D3D11_TEXTURE2D_DESC1 *desc,
                                                                const VkImageCreateInfo *info, VkImage image,
                                                                ID3D11Texture2D **texture) = 0;
};

/* ABI 1.3. The same object as IBc250DxvkDevice; QueryInterface on it, E_NOINTERFACE from an older engine. */
MIDL_INTERFACE("24e7ec8c-d553-4501-aa0f-801dcf615940")
IBc250DxvkDevice3 : public IBc250DxvkDevice2 {
    /* What ID3D11Device::CheckFeatureSupport would answer on an engine device created at featureLevel on this
     * Vulkan device. The shell answers GetCaps before any device exists, and its answers must hold at every
     * level it offers; the D3D11 device of this object answers only at its own level, and several answers
     * depend on the level (doubles and typed UAV loads from 11_0, ROVs and stencil reference from 11_1).
     * featureLevel must be 9_1 or higher and no higher than CreateDevice accepts on this Vulkan device, which
     * includes MaxFeatureLevel of GetAdapterInfo; E_INVALIDARG otherwise, and for a NULL data. Features, data
     * sizes and results are those of CheckFeatureSupport (E_INVALIDARG for a size mismatch or an unknown
     * feature), except that FORMAT_SUPPORT and FORMAT_SUPPORT2 return E_INVALIDARG: the engine's format answers
     * do not depend on the level, ask the D3D11 device. The answers describe the engine, not the driver:
     * THREADING, SHADER_CACHE, MARKER_SUPPORT and GPU_VIRTUAL_ADDRESS_SUPPORT are DXVK's own values, not what
     * the shell reports to the runtime. */
    virtual HRESULT STDMETHODCALLTYPE CheckFeatureSupportAtLevel(D3D_FEATURE_LEVEL featureLevel,
                                                                 D3D11_FEATURE feature, void *data,
                                                                 UINT dataSize) = 0;
};

/* ABI 1.4. The same object as IBc250DxvkDevice; QueryInterface on it, E_NOINTERFACE from an older engine. */
MIDL_INTERFACE("2a66afa1-95be-4a4d-8f37-ef4754cf5e6d")
IBc250DxvkDevice4 : public IBc250DxvkDevice3 {
    /* Gives back memory the engine holds without need: submits pending work as Flush does (E3), waits until
     * the GPU finished all of it, then frees the storage that discarded and released resources kept, the
     * engine's cached allocations and every Vulkan memory block left empty (vkFreeMemory through hosted RADV).
     * Live resources keep their memory; the immediate context keeps a local cache of small discard
     * allocations (a few MiB at most). For IDXGIDevice3::Trim and memory pressure; it stalls like a GPU idle
     * wait, so not per frame. S_OK, or a device-loss code as in E6. */
    virtual HRESULT STDMETHODCALLTYPE TrimMemory() = 0;

    /* Returns and clears the first error recorded since the previous call by engine work that could not
     * return it (E6). S_OK when there is none. E_OUTOFMEMORY: an allocation found no memory and the call's
     * work was dropped whole before it changed anything (an UpdateSubresource that did not happen). E_FAIL:
     * any other failure, including recorded commands that stopped part way when the engine executed them
     * (out of memory or not; the engine log says which); results from then on are undefined and the shell
     * should treat it as device loss. Device loss itself is reported by GetDeviceRemovedReason (E6), not here.
     * An atomic exchange: the shell may call it after every DDI entry that returns nothing. */
    virtual HRESULT STDMETHODCALLTYPE TakeDeferredError() = 0;
};

/* ABI 1.6: one memory object of an offerable resource (PrepareOffer). */
struct BC250_DXVK_OFFER_MEMORY {
    VkDeviceMemory Memory;                         /* a VkDeviceMemory of this resource alone */
    VkDeviceSize Size;
};

#define BC250_DXVK_END_OFFER_DISCARDED 0x1u        /* EndOffer: the reclaim reported the content discarded */

/* ABI 1.6. The same object as IBc250DxvkDevice; QueryInterface on it, E_NOINTERFACE from an older engine. */
MIDL_INTERFACE("41dc4ca2-d34d-4b23-8ebe-c764be11ea8a")
IBc250DxvkDevice5 : public IBc250DxvkDevice4 {
    /* DXGI OfferResources for an engine resource (not one of E5). The shell offers kernel allocations, so only
     * storage that owns its memory can be offered. The call never moves storage (BD-373): the UMD logging of the
     * creation of the resource names the allocation that the offer gives. Storage owns its memory when the engine
     * created it so: GPU-only storage (DEFAULT or IMMUTABLE, not shared) of at least d3d11.offerDedicatedSize bytes
     * (default 1 MiB), staging storage of at least d3d11.offerDedicatedStagingSize bytes (default 1 MiB; for a
     * staging texture of at most 32 subresources, their sum, and one memory object per subresource), or storage
     * that the allocator made dedicated. Smaller storage is suballocated (packed): it has no allocation of its
     * own, and its offer is a hint. The call submits pending work as Flush does (E3), then releases the
     * persistent CPU map of every memory it gives (vkUnmapMemory) so that no allocation is CPU-locked at the
     * offer; a Map of the resource is undefined until EndOffer.
     * S_OK: every memory object of the resource is in pMemory (*pCount entries, at most Capacity); the shell
     * gets their kernel allocations from the ICD, offers them, and calls EndOffer after the reclaim, or at once
     * when its offer fails. S_FALSE: the resource cannot be offered (shared, tiled, imported, mapped by the
     * application, suballocated, or more than Capacity memory objects); nothing is unmapped, *pCount is 0, and
     * the offer is a hint. E_INVALIDARG for NULL arguments; a device-loss code as in E6. */
    virtual HRESULT STDMETHODCALLTYPE PrepareOffer(ID3D11Resource *resource, UINT capacity,
                                                   BC250_DXVK_OFFER_MEMORY *memory, UINT *count) = 0;

    /* Ends what PrepareOffer started, after the reclaim or a failed offer: maps the memory again (the map
     * pointer may change). With BC250_DXVK_END_OFFER_DISCARDED the content of the resource is undefined from
     * now on: images start again from the undefined layout in command order (their metadata is valid again,
     * the content reads zero), buffers keep what the memory holds. A resource without a PrepareOffer is left
     * as it is. S_OK; E_OUTOFMEMORY when vkMapMemory failed (the resource then stays unmapped, and the shell
     * reports the device lost); a device-loss code as in E6. */
    virtual HRESULT STDMETHODCALLTYPE EndOffer(ID3D11Resource *resource, UINT flags) = 0;
};

/* ABI 1.8 (BD-373). The same object as IBc250DxvkDevice; QueryInterface on it, E_NOINTERFACE from an older engine.
 * The shell holds a reference for the calls from other threads and makes none of them after it starts the final
 * Release of the device. The engine keeps the current memory of each tracked resource and tells the shell through Services.MemoryEvents
 * only while reporting is on (lazy). When it is off, a storage change of a tracked resource costs no lock, no kernel
 * call and no MemoryEvents call. It calls Services.ResolveMemory only when the new storage is in another VkDeviceMemory
 * than the storage it replaces (the ICD reads the state of its BO). The engine cannot keep that call for a later
 * ReportMemory: ReportMemory runs on any thread, where the memory object of the storage can already be freed, and
 * ResolveMemory is called only inside an engine call (E2), where the storage is alive.
 * Events of one resource come in the order of its changes. A change that happens during a ReportMemory can be in its
 * RUNDOWN events and also in an UNMAP and MAP after them; it is never missing. */
MIDL_INTERFACE("bb949564-bf28-4b99-ae85-2eb63275d8e0")
IBc250DxvkDevice6 : public IBc250DxvkDevice5 {
    /* Inside an engine call. cookie != 0 starts tracking of a resource of this device that the engine created
     * (not one of E5) and, while reporting is on, writes a MAP event of each memory it has; the events carry
     * cookie. A dynamic texture's buffer of a mapped subresource is tracked from its Map to its Unmap. cookie 0
     * ends tracking and, while reporting is on, writes an UNMAP event of each memory; the shell calls it before
     * its last Release of the resource. S_OK; S_FALSE when the engine does not track the resource (Services
     * without ResolveMemory and MemoryEvents, a device that runs DXVK's own threads, a resource the engine did
     * not create, or one that is tracked already); E_OUTOFMEMORY; E_INVALIDARG for NULL. */
    virtual HRESULT STDMETHODCALLTYPE TrackResourceMemory(ID3D11Resource *resource, UINT64 cookie) = 0;

    /* Any thread, also outside an engine call. Turns event reporting of storage changes on or off. Makes no
     * Vulkan call and waits for no engine call. Off at device creation. */
    virtual void STDMETHODCALLTYPE SetMemoryReporting(BOOL enabled) = 0;

    /* Any thread, also outside an engine call. A RUNDOWN event of each memory of each tracked resource, through
     * Services.MemoryEvents on this thread, before it returns. Makes no Vulkan call. */
    virtual void STDMETHODCALLTYPE ReportMemory() = 0;
};

/* ABI 1.9 (BD-373). The same object as IBc250DxvkDevice; QueryInterface on it, E_NOINTERFACE from an older engine.
 * E5 for a buffer whose memory the runtime owns (a shared buffer). */
MIDL_INTERFACE("2362774e-159a-4ddc-9faf-2a08916bffe0")
IBc250DxvkDevice7 : public IBc250DxvkDevice6 {
    /* What the engine's D3D11 buffer expects for desc: size (ByteWidth), flags, usage and EXCLUSIVE sharing; pNext is
     * NULL. Only GPU-only buffers qualify: Usage DEFAULT or IMMUTABLE, CPUAccessFlags 0, not TILED or TILE_POOL,
     * ByteWidth not 0, and a description that ID3D11Device::CreateBuffer accepts (E_INVALIDARG otherwise). The
     * SHARED, SHARED_NTHANDLE and SHARED_KEYEDMUTEX MiscFlags are ignored, sharing is the shell's. The shell may add
     * usage bits; it must not remove usage or flags. The usage includes SHADER_DEVICE_ADDRESS: the memory the shell
     * binds must be allocated with VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT. */
    virtual HRESULT STDMETHODCALLTYPE GetBufferCreateInfo(const D3D11_BUFFER_DESC *desc, VkBufferCreateInfo *info) = 0;

    /* A buffer on a shell-owned VkBuffer that the shell created with info and bound to memory at offset 0. Compared
     * with what GetBufferCreateInfo returns for desc, info must have the same size, flags and sharing mode, every
     * returned usage bit, and no structure in pNext other than VkExternalMemoryBufferCreateInfo (the shell's import
     * of runtime memory needs it); E_INVALIDARG otherwise. The engine does not write the buffer at creation:
     * the content is what the memory holds. It never renames or moves the buffer (Map of it is not possible: it is
     * GPU-only). Otherwise as E5: WaitForResourceIdle and the last Release end every engine use of the VkBuffer,
     * then the shell destroys it and frees its memory. */
    virtual HRESULT STDMETHODCALLTYPE CreateBufferFromVkBuffer(const D3D11_BUFFER_DESC *desc,
                                                               const VkBufferCreateInfo *info, VkBuffer buffer,
                                                               ID3D11Buffer **object) = 0;
};

/* ABI 1.11 (BD-593): the data of one class instance of an interface implementation, as the runtime resolved it.
 * These are the fields of D3D11DDIARG_POINTERDATA, one field per member and not its bit field, because the engine
 * packs them in another order: the shell reads the runtime's structure and fills this one field by field.
 * The values are the runtime's and the engine passes them through unchanged, so the unit of CbOffset is whatever
 * the shader's own code expects (d3d10umddi.h calls it an offset in bytes and gives it 12 bits). */
typedef struct BC250_DXVK_POINTER_DATA {
    UINT32 CbOffset;    /* D3D11DDIARG_POINTERDATA::uCBOffset */
    UINT32 CbId;        /* D3D11DDIARG_POINTERDATA::uCBID */
    UINT32 BaseSampler; /* D3D11DDIARG_POINTERDATA::uBaseSamp */
    UINT32 BaseTexture; /* D3D11DDIARG_POINTERDATA::uBaseTex */
} BC250_DXVK_POINTER_DATA;

/* ABI 1.11 (BD-593). The same object as IBc250DxvkDevice; QueryInterface on it, E_NOINTERFACE from an older engine.
 *
 * A shader of shader model 5.0 can declare interfaces (dcl_interface) and call through them (fcall). The code reads
 * the data of each interface slot from a constant buffer that the engine owns, one the shell cannot reach: it sits
 * above D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT, so XSSetConstantBuffers cannot bind it. The shell has no
 * ID3D11ClassInstance either: the runtime gives the DDI the resolved function table identifiers and pointer data,
 * and never the IFCE chunk that ID3D11ClassLinkage would need. This method is therefore the only way for the shell
 * to serve PFND3D11DDI_SETSHADER_WITH_IFACES, and it does the whole entry: it sets the shader of the stage and the
 * data of its interface slots together, as one DDI call. */
MIDL_INTERFACE("5c0a4e7a-bd59-4f31-9c0d-7a3f1e6b2d84")
IBc250DxvkDevice8 : public IBc250DxvkDevice7 {
    /* Sets the shader of one stage together with the data of its interface slots. riid names the stage interface
     * (ID3D11VertexShader, ID3D11HullShader, ID3D11DomainShader, ID3D11GeometryShader, ID3D11PixelShader or
     * ID3D11ComputeShader), as in CreateShader; shader is the object CreateShader returned for that stage, or NULL
     * to unbind the stage. count is the number of interface slots the runtime assigns, functionTables holds one
     * function table identifier for each (the pIfaces array of the DDI entry) and pointerData the data of each
     * slot. count 0 binds the shader alone and clears every slot, which is what XSSetShader does.
     *
     * E_INVALIDARG when riid names no stage, when count is not 0 and either array is NULL, or when count is above
     * the number of slots the engine keeps. The call changes nothing when it fails. It reports no device loss:
     * a shader that this engine cannot serve is not a lost device. */
    virtual HRESULT STDMETHODCALLTYPE SetShaderWithIfaces(REFIID riid, IUnknown *shader, UINT32 count,
                                                          const UINT32 *functionTables,
                                                          const BC250_DXVK_POINTER_DATA *pointerData) = 0;

    /* The number of interface slots the engine keeps for one stage, which is the largest count above. */
    virtual UINT32 STDMETHODCALLTYPE GetMaxIfaceSlots() = 0;
};

struct BC250_DXVK_ENGINE_FUNCS {
    UINT32 Size;
    UINT32 AbiVersion;                             /* filled by the engine */

    HRESULT (APIENTRY *QueryDeviceRequirements)(const BC250_DXVK_VULKAN_INSTANCE *instance,
                                                 BC250_DXVK_DEVICE_REQUIREMENTS *requirements);
    void (APIENTRY *FreeDeviceRequirements)(BC250_DXVK_DEVICE_REQUIREMENTS *requirements);
    HRESULT (APIENTRY *GetAdapterInfo)(const BC250_DXVK_VULKAN_INSTANCE *instance, BC250_DXVK_ADAPTER_INFO *info);

    /* Inside the shell's DDI CreateDevice, after vkCreateDevice. */
    HRESULT (APIENTRY *CreateDevice)(const BC250_DXVK_DEVICE_CREATE_INFO *info, IBc250DxvkDevice **device);
};

/* The first export of amdgpu_wddm_dxvk.dll (the second, from 1.5, is below). abiVersion as BC250_DXVK_DEVICE_CREATE_INFO::AbiVersion; E_NOINTERFACE
 * on an ABI major mismatch. */
typedef HRESULT (APIENTRY *PFN_BC250_DXVK_ENGINE_GET_FUNCS)(UINT32 abiVersion, BC250_DXVK_ENGINE_FUNCS *funcs);
#define BC250_DXVK_ENGINE_GET_FUNCS_NAME "Bc250DxvkEngineGetFuncs"

/* ABI 1.5, the second export: DXVK's configuration options for this process whose names start with "dxgi.", and
 * dxvk.maxFrameRate (which DXVK's DXGI options read over dxgi.maxFrameRate). The configuration is the one DXVK's
 * instance takes: the user configuration (dxvk.conf, DXVK_CONFIG) merged with the app profile of the executable
 * path, the user's value winning. The engine applies none of them, because it has no DXGI front and no swap chain;
 * the shells of this driver apply what they can (a frame rate limit, a sync interval, a frame latency).
 *
 * text receives one "name=value\n" line per option, sorted by name, zero-terminated; *length receives the number of
 * bytes of all lines, without the zero. S_OK when all lines fit in size bytes with the zero. When they do not,
 * HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER), text holds the lines that fit whole, and *length tells the size to
 * ask for. E_INVALIDARG when length is NULL or text is NULL with a size; E_NOINTERFACE on an ABI major mismatch.
 * It creates no Vulkan object and may be called before, without or after any other engine function, from any
 * thread, also from a process that loads the engine for this call only (the D3D12 shell). */
typedef HRESULT (APIENTRY *PFN_BC250_DXVK_ENGINE_GET_APP_OPTIONS)(UINT32 abiVersion, char *text, UINT32 size,
                                                                  UINT32 *length);
#define BC250_DXVK_ENGINE_GET_APP_OPTIONS_NAME "Bc250DxvkEngineGetAppOptions"
