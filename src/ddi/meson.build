# Copyright (c) 2026 D-Ogi
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# amdgpu_wddm_dxvk.dll: DXVK as the engine behind the BC-250 system D3D10/11 user-mode driver.
# The DLL contains the same D3D10/11 implementation as d3d11.dll plus the engine object in this directory,
# and exports two functions (amdgpu_wddm_dxvk.def): the engine functions and, from ABI 1.5, the dxgi.* options of DXVK's
# configuration for the process. It never creates a swap chain or loads a Vulkan loader: the UMD
# shell hands it the hosted VkInstance and VkDevice (bc250_dxvk_engine.h).

ddi_src = [
  'ddi_engine.cpp',
  'shader_cache_policy.cpp',
  'ddi_device.cpp',
  'ddi_memory_report.cpp',
  'ddi_shader.cpp',
]

# The cache build identity requires an RSDS GUID even in the optimized NDEBUG flavour.
# Keep the PDB private; REF/ICF preserve the release linker's dead-code and folding policy.
ddi_cache_identity_link_args = dxvk_is_msvc ? ['/DEBUG:FULL', '/OPT:REF', '/OPT:ICF'] : []

ddi_dll_entry_link_with = []
ddi_dll_entry_link_args = []
if platform == 'windows' and dxvk_is_msvc
  dxvk_wddm2_dll_entry_lib = static_library('dxvk_wddm2_dll_entry',
    files('ddi_dll_entry.c'),
    install : false,
  )
  ddi_dll_entry_link_with = [ dxvk_wddm2_dll_entry_lib ]
  ddi_dll_entry_link_args = [
    cpu_family == 'x86' ? '/ENTRY:dxvk_wddm2_dll_entry@12' : '/ENTRY:dxvk_wddm2_dll_entry',
  ]
endif

amdgpu_wddm_dxvk_dll = shared_library('amdgpu_wddm_dxvk', d3d11_engine_src + ddi_src,
    glsl_generator.process(d3d11_engine_shaders),
  dependencies        : [ lib_gdi32, lib_dxgi, lib_advapi32, lib_shell32, lib_ole32, lib_uuid, dxvk_dep, dxbc_spirv_dep ],
  include_directories : dxvk_include_path,
  link_with           : ddi_dll_entry_link_with,
  link_args           : ddi_cache_identity_link_args + ddi_dll_entry_link_args,
  install             : true,
  vs_module_defs      : 'amdgpu_wddm_dxvk.def',
  name_prefix         : '',
)

# Offline cache correctness and token-policy gate, using the engine's own conversion code.
executable('amdgpu_wddm_dxvk_shader_cache_test',
    d3d11_engine_src + ['shader_cache_test.cpp', 'shader_cache_policy.cpp'],
    glsl_generator.process(d3d11_engine_shaders),
  dependencies        : [ lib_gdi32, lib_dxgi, lib_advapi32, lib_shell32, lib_ole32, lib_uuid,
                          cpp.find_library('psapi'), dxvk_dep, dxbc_spirv_dep ],
  include_directories : dxvk_include_path,
  link_args           : ddi_cache_identity_link_args,
  install             : false,
)

# Host test of the ABI 1.5 export Bc250DxvkEngineGetAppOptions: DXVK's dxgi.* options of a process, no GPU.
executable('amdgpu_wddm_dxvk_app_options_test', 'app_options_test.cpp',
  include_directories : include_directories('../../include/vulkan/include'),
  install             : false,
)

# Host test of the cache directory limit (a pure function; no file system, no GPU).
executable('amdgpu_wddm_dxvk_cache_quota_test', 'cache_quota_test.cpp',
  install             : false,
)

# Host test of the colour transform of the video processor blit (a pure function; no GPU).
executable('amdgpu_wddm_dxvk_video_csc_test', 'video_csc_test.cpp',
  install             : false,
)

# Host test of directional video format admission and actual plane-view queries.
video_format_test = executable('amdgpu_wddm_dxvk_video_format_test', 'video_format_test.cpp',
  include_directories : include_directories('../../include/vulkan/include'),
  install             : false,
)
test('ddi-video-format-support', video_format_test)

# Host test of the shader model 5.0 class linkage data: the packed interface slot data, the binding
# mask of a shader that indexes its bindings through an interface, and the interface slot state.
class_linkage_test = executable('amdgpu_wddm_dxvk_class_linkage_test',
    d3d11_engine_src + ['class_linkage_test.cpp', 'shader_cache_policy.cpp'],
    glsl_generator.process(d3d11_engine_shaders),
  dependencies        : [ lib_gdi32, lib_dxgi, lib_advapi32, lib_shell32, lib_ole32, lib_uuid,
                          cpp.find_library('psapi'), dxvk_dep, util_dep, dxbc_spirv_dep ],
  include_directories : dxvk_include_path,
  link_args           : ddi_cache_identity_link_args,
  install             : false,
)
test('ddi-class-linkage', class_linkage_test)

# Host test of MemoryReporter::Slot offset-only fast path, epoch-guarded multi-slab
# VkDeviceMemory cache invalidation, SetReporting/Report Dekker parity, and kept storages.
memory_report_test = executable('amdgpu_wddm_dxvk_memory_report_test',
    ['ddi_memory_report_test.cpp', 'ddi_memory_report.cpp'],
  dependencies        : [ lib_gdi32, lib_dxgi, lib_advapi32, lib_shell32, lib_ole32, lib_uuid,
                          cpp.find_library('psapi'), dxvk_dep, util_dep, dxbc_spirv_dep ],
  include_directories : dxvk_include_path,
  install             : false,
)
test('ddi-memory-report', memory_report_test)

# Offline positive control: plays the UMD shell against the DLL on any Vulkan 1.3 GPU (engine_test.cpp).
# It uses only the ABI header, never DXVK internals, so it also checks that the header stands alone.
executable('amdgpu_wddm_dxvk_engine_test', 'engine_test.cpp',
  dependencies        : [ cpp.find_library('d3dcompiler'), cpp.find_library('psapi'), cpp.find_library('bcrypt'),
                          lib_advapi32, lib_shell32, lib_ole32, lib_uuid ],
  include_directories : include_directories('../../include/vulkan/include'),
  install             : false,
)

if platform == 'windows' and dxvk_is_msvc
  # Host regression test of the process-exit DLL_PROCESS_DETACH PE entry wrapper and
  # two-process shader cache durability across ExitProcess (no GPU, CREATE_NO_WINDOW).
  ddi_dll_detach_helper_patched = shared_library('amdgpu_wddm_dxvk_dll_detach_helper_patched',
    files('ddi_dll_detach_helper.cpp'),
    link_with   : ddi_dll_entry_link_with,
    link_args   : ddi_dll_entry_link_args,
    install     : false,
    name_prefix : '',
  )

  ddi_dll_detach_helper_unpatched = shared_library('amdgpu_wddm_dxvk_dll_detach_helper_unpatched',
    files('ddi_dll_detach_helper.cpp'),
    install     : false,
    name_prefix : '',
  )

  ddi_dll_detach_test = executable('amdgpu_wddm_dxvk_dll_detach_test',
    ['ddi_dll_detach_test.cpp', 'shader_cache_policy.cpp'],
    dependencies        : [ lib_gdi32, lib_dxgi, lib_advapi32, lib_shell32, lib_ole32, lib_uuid,
                            cpp.find_library('psapi'), dxvk_dep, util_dep, dxbc_spirv_dep ],
    include_directories : dxvk_include_path,
    link_args           : ddi_cache_identity_link_args,
    install             : false,
  )

  test('ddi-dll-detach', ddi_dll_detach_test,
    args : [
      amdgpu_wddm_dxvk_dll,
      ddi_dll_detach_helper_patched,
      ddi_dll_detach_helper_unpatched,
    ],
    timeout : 60,
  )
endif
