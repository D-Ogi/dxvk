# Changes for Nagi (amdgpu-wddm): Copyright (c) 2026 D-Ogi. PolyForm Noncommercial License 1.0.0, see NOTICE.

subdir('wsi')
subdir('util')
subdir('spirv')
subdir('vulkan')
subdir('dxvk')

if get_option('enable_dxgi')
  subdir('dxgi')
endif

if get_option('enable_d3d11')
  if not get_option('enable_dxgi')
    error('DXGI is required for D3D11.')
  endif
  subdir('d3d11')
endif

if get_option('enable_d3d10')
  if not get_option('enable_d3d11')
    error('D3D11 is required for D3D10.')
  endif
  subdir('d3d10')
endif

if get_option('enable_ddi_engine')
  if not get_option('enable_d3d11') or platform != 'windows'
    error('The DDI engine needs D3D11 and a Windows target.')
  endif
  subdir('ddi')
endif

if get_option('enable_d3d9')
  subdir('d3d9')
endif

if get_option('enable_d3d8')
  if not get_option('enable_d3d9')
    error('D3D9 is required for D3D8.')
  endif
  subdir('d3d8')
endif

# Nothing selected
if not get_option('enable_d3d8') and not get_option('enable_d3d9') and not get_option('enable_dxgi')
  warning('Nothing selected to be built.?')
endif
