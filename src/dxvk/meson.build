# Changes for Nagi (amdgpu-wddm): Copyright (c) 2026 D-Ogi. PolyForm Noncommercial License 1.0.0, see NOTICE.

dxvk_shaders = files([
  'shaders/dxvk_cursor_vert.vert',
  'shaders/dxvk_cursor_frag.frag',

  'shaders/dxvk_dummy_frag.frag',

  'shaders/dxvk_mipgen.comp',

  'shaders/dxvk_present_frag.frag',
  'shaders/dxvk_present_frag_blit.frag',
  'shaders/dxvk_present_frag_ms.frag',
  'shaders/dxvk_present_frag_ms_blit.frag',
  'shaders/dxvk_present_vert.vert',

  'hud/shaders/hud_chunk_frag_background.frag',
  'hud/shaders/hud_chunk_frag_visualize.frag',
  'hud/shaders/hud_chunk_vert_background.vert',
  'hud/shaders/hud_chunk_vert_visualize.vert',

  'hud/shaders/hud_frame_time_eval.comp',

  'hud/shaders/hud_graph_frag.frag',
  'hud/shaders/hud_graph_vert.vert',

  'hud/shaders/hud_text_frag.frag',
  'hud/shaders/hud_text_vert.vert',
])

dxvk_src = [
  'dxvk_access.cpp',
  'dxvk_adapter.cpp',
  'dxvk_allocator.cpp',
  'dxvk_barrier.cpp',
  'dxvk_buffer.cpp',
  'dxvk_cmdlist.cpp',
  'dxvk_compute.cpp',
  'dxvk_constant_state.cpp',
  'dxvk_context.cpp',
  'dxvk_cs.cpp',
  'dxvk_descriptor_heap.cpp',
  'dxvk_descriptor_info.cpp',
  'dxvk_descriptor_pool.cpp',
  'dxvk_descriptor_worker.cpp',
  'dxvk_device.cpp',
  'dxvk_device_filter.cpp',
  'dxvk_device_info.cpp',
  'dxvk_fence.cpp',
  'dxvk_format.cpp',
  'dxvk_framebuffer.cpp',
  'dxvk_gpu_event.cpp',
  'dxvk_gpu_query.cpp',
  'dxvk_graphics.cpp',
  'dxvk_hang.cpp',
  'dxvk_image.cpp',
  'dxvk_implicit_resolve.cpp',
  'dxvk_instance.cpp',
  'dxvk_memory.cpp',
  'dxvk_meta_blit.cpp',
  'dxvk_meta_clear.cpp',
  'dxvk_meta_copy.cpp',
  'dxvk_meta_mipgen.cpp',
  'dxvk_meta_resolve.cpp',
  'dxvk_options.cpp',
  'dxvk_pipelayout.cpp',
  'dxvk_pipemanager.cpp',
  'dxvk_platform_exts.cpp',
  'dxvk_presenter.cpp',
  'dxvk_queue.cpp',
  'dxvk_sampler.cpp',
  'dxvk_shader.cpp',
  'dxvk_shader_builtin.cpp',
  'dxvk_shader_cache.cpp',
  'dxvk_shader_io.cpp',
  'dxvk_shader_ir.cpp',
  'dxvk_shader_key.cpp',
  'dxvk_shader_spirv.cpp',
  'dxvk_signal.cpp',
  'dxvk_sparse.cpp',
  'dxvk_staging.cpp',
  'dxvk_stats.cpp',
  'dxvk_swapchain_blitter.cpp',
  'dxvk_unbound.cpp',
  'dxvk_util.cpp',

  'hud/dxvk_hud.cpp',
  'hud/dxvk_hud_font.cpp',
  'hud/dxvk_hud_item.cpp',
  'hud/dxvk_hud_renderer.cpp',
]

if platform == 'windows'
  dxvk_src += [
    'dxvk_openvr.cpp',
    'dxvk_openxr.cpp',
  ]
endif

dxvk_extra_deps = [ dependency('threads') ]
if platform == 'linux'
  dxvk_extra_deps += [ cpp.find_library('dl', required: false) ]
endif

dxvk_lib = static_library('dxvk', dxvk_src, glsl_generator.process(dxvk_shaders), dxvk_version,
  link_with           : [ util_lib, spirv_lib, wsi_lib ],
  dependencies        : [ dxbc_spirv_dep, vkcommon_dep ] + dxvk_extra_deps,
  include_directories : [ dxvk_include_path ],
)

dxvk_dep = declare_dependency(
  link_with           : [ dxvk_lib ],
  include_directories : [ dxvk_include_path ],
)

# Host test of the exception safety of the CS chunk: a command whose exec throws must be
# destroyed exactly once, and the chunk must stay consistent for the reset that follows.
# It drives the chunk of the engine itself; it creates no device, and its commands never
# touch the context pointer, so it needs no Vulkan implementation and no GPU.
dxvk_cs_test = executable('dxvk_cs_test', 'dxvk_cs_test.cpp',
  dependencies        : [ dxvk_dep, dxbc_spirv_dep, vkcommon_dep, lib_gdi32, lib_dxgi,
                          lib_advapi32, lib_shell32, lib_ole32, lib_uuid,
                          cpp.find_library('psapi') ] + dxvk_extra_deps,
  include_directories : [ dxvk_include_path ],
  install : false,
)
test('dxvk-cs-chunk-exception', dxvk_cs_test)

# Host test of direct inline execution in DxvkCsThread: FIFO ordering with chunks/injects,
# re-entrant deferral, InlineLock batching, virtual chunk flush cadence, exception safety,
# and mutual exclusion with concurrent injectChunk calls. Needs no Vulkan device or GPU.
dxvk_cs_inline_test = executable('dxvk_cs_inline_test', 'dxvk_cs_inline_test.cpp',
  dependencies        : [ dxvk_dep, dxbc_spirv_dep, vkcommon_dep, lib_gdi32, lib_dxgi,
                          lib_advapi32, lib_shell32, lib_ole32, lib_uuid,
                          cpp.find_library('psapi') ] + dxvk_extra_deps,
  include_directories : [ dxvk_include_path ],
  install : false,
)
test('dxvk-cs-inline-fastpath', dxvk_cs_inline_test)

# Host test of descriptor worker scalar block reset, freeAllocationChain batching,
# local allocation cache fast-pop/OOM bypass, and coalesced SRV bind ordering.
dxvk_inline_perf2_test = executable('dxvk_inline_perf2_test', 'dxvk_inline_perf2_test.cpp',
  dependencies        : [ dxvk_dep, dxbc_spirv_dep, vkcommon_dep, lib_gdi32, lib_dxgi,
                          lib_advapi32, lib_shell32, lib_ole32, lib_uuid,
                          cpp.find_library('psapi') ] + dxvk_extra_deps,
  include_directories : [ dxvk_include_path ],
  install : false,
)
test('dxvk-inline-perf2', dxvk_inline_perf2_test)

# Host test of DxvkBarrierBatch shared-image shader-write barrier preservation.
# Drives DxvkBarrierBatch directly without a Vulkan device or GPU.
dxvk_barrier_test = executable('dxvk_barrier_test', 'dxvk_barrier_test.cpp',
  dependencies        : [ dxvk_dep, dxbc_spirv_dep, vkcommon_dep, lib_gdi32, lib_dxgi,
                          lib_advapi32, lib_shell32, lib_ole32, lib_uuid,
                          cpp.find_library('psapi') ] + dxvk_extra_deps,
  include_directories : [ dxvk_include_path ],
  install : false,
)
test('dxvk-barrier-shared-uav', dxvk_barrier_test)

# Host test of deferred Rc<DxvkPagedResource> destruction outside m_resourceMutex / m_mutex
# during eviction and defragmentation, plus OOM DiscardSlice / Map(WRITE_DISCARD) guards.
dxvk_oom_eviction_test = executable('dxvk_oom_eviction_test', 'dxvk_oom_eviction_test.cpp',
  dependencies        : [ dxvk_dep, dxbc_spirv_dep, vkcommon_dep, lib_gdi32, lib_dxgi,
                          lib_advapi32, lib_shell32, lib_ole32, lib_uuid,
                          cpp.find_library('psapi') ] + dxvk_extra_deps,
  include_directories : [ dxvk_include_path ],
  install : false,
)
test('dxvk-oom-eviction', dxvk_oom_eviction_test)

dxvk_image_min_lod_test = executable('dxvk_image_min_lod_test', 'dxvk_image_min_lod_test.cpp',
  install : false,
)
test('dxvk-image-min-lod', dxvk_image_min_lod_test)

dxvk_image_usage_policy_test = executable('dxvk_image_usage_policy_test', 'dxvk_image_usage_policy_test.cpp',
  install : false,
)
test('dxvk-image-usage-policy', dxvk_image_usage_policy_test)
