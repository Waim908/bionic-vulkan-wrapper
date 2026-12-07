# Copyright © 2017 Intel Corporation
# SPDX-License-Identifier: MIT

files_vulkan_wsi = files('wsi_common.c')
links_vulkan_wsi = []
platform_deps = []
# 需要跟着 idep_vulkan_wsi 一起传给消费者（wrapper 的 .so）的依赖：
# 静态库的 dependencies 不会向下传递，wl_* / AHardwareBuffer_* 的符号
# 最终要在 wrapper 链接时解析。
wsi_extra_deps = []

if dep_libdrm.found()
  files_vulkan_wsi += files('wsi_common_drm.c')
endif

if with_wrapper_vk
  files_vulkan_wsi += files('wsi_common_ahardware_buffer.c')
  # wrapper 自己实现的 wayland surface：不用 mesa 的 wsi_common_wayland.c
  # （那套 wl_drm / zwp_linux_dmabuf 在 bionic 容器里跑不通，leegao 的 wrapper
  # 本来就是给 winlator 的 x11 环境写的），改为只拿 wl_display/wl_surface 代理
  # 去绑 winfusion 的私有协议 zwp_winfusion_buffer_v1，从 weston 拿 AHB 当
  # swapchain image。协议 client 代码是 wayland-scanner 生成好的，直接编。
  files_vulkan_wsi += files(
    'wsi_winfusion.c',
    'winfusion-protocol/winfusion-buffer-v1-protocol.c',
    # zwp_linux_explicit_synchronization_unstable_v1：present 时把本帧的 GPU
    # 完成信号当 acquire fence 交给合成器，由它在 GPU 侧等待（见 wsi_winfusion.c
    # 里 queue_present 的说明）。同样是 wayland-scanner 生成好的，直接编。
    'winfusion-protocol/linux-explicit-synchronization-unstable-v1-protocol.c',
  )
  platform_deps += dependency('wayland-client', version : '>=1.18')
  # AHardwareBuffer_* 不需要额外链 libandroid：设备上的 /system/lib64/libnativewindow.so
  # 就导出这些符号（readelf 可见 AHardwareBuffer_getNativeHandle@@LIBNATIVEWINDOW 等），
  # 而 libnativewindow 本来就在 wrapper 的 NEEDED 里（android-stub 那份 stub 库同名）。
  # 再链 -landroid 只会多一条没用的 NEEDED（--as-needed 下一般还会被丢掉）。
  wsi_extra_deps += [
    dependency('wayland-client', version : '>=1.18'),
  ]
endif

if with_platform_x11
  files_vulkan_wsi += files('wsi_common_x11.c')
endif

if with_platform_wayland
  files_vulkan_wsi += files('wsi_common_wayland.c')
  files_vulkan_wsi += wp_files['linux-dmabuf-unstable-v1']
  files_vulkan_wsi += wp_files['presentation-time']
  files_vulkan_wsi += wp_files['tearing-control-v1']
  links_vulkan_wsi += libloader_wayland_helper
  files_vulkan_wsi += wp_files['linux-drm-syncobj-v1']
endif

if with_platform_windows
  files_vulkan_wsi += files('wsi_common_win32.cpp')
  platform_deps += dep_dxheaders
else
  files_vulkan_wsi += files('wsi_common_headless.c')
endif

if system_has_kms_drm and not with_platform_android
  files_vulkan_wsi += files('wsi_common_display.c')
endif

wsi_entrypoints = custom_target(
  'wsi_entrypoints',
  input : [vk_entrypoints_gen, vk_api_xml],
  output : ['wsi_common_entrypoints.h', 'wsi_common_entrypoints.c'],
  command : [
    prog_python, '@INPUT0@', '--xml', '@INPUT1@', '--proto', '--weak',
    '--out-h', '@OUTPUT0@', '--out-c', '@OUTPUT1@', '--prefix', 'wsi',
    '--beta', with_vulkan_beta.to_string()
  ],
  depend_files : vk_entrypoints_gen_depend_files,
)

libvulkan_wsi = static_library(
  'vulkan_wsi',
  [files_vulkan_wsi, wsi_entrypoints],
  include_directories : [inc_include, inc_src],
  # 只为拿到 VkWaylandSurfaceCreateInfoKHR / VkIcdSurfaceWayland 这些类型，
  # 以及让 wsi_common.c 里 #ifdef VK_USE_PLATFORM_WAYLAND_KHR 的注册生效；
  # 不打开 meson 的 wayland 平台（那会拉 mesa 的 wsi_common_wayland.c）。
  c_args : with_wrapper_vk ? ['-DVK_USE_PLATFORM_WAYLAND_KHR'] : [],
  dependencies : [
    vulkan_wsi_deps, dep_libdrm, dep_libudev, idep_vulkan_util_headers,
    idep_vulkan_runtime_headers, idep_xmlconfig, idep_mesautil, platform_deps,
    idep_blake3
  ],
  link_with: links_vulkan_wsi,
  gnu_symbol_visibility : 'hidden',
  build_by_default : false,
)

idep_vulkan_wsi_headers = declare_dependency(
  sources : wsi_entrypoints[0],
  dependencies : idep_vulkan_wsi_defines,
  include_directories : include_directories('.')
)

# This is likely a bug in the Meson VS backend, as MSVC with ninja works fine.
# See this discussion here:
# https://gitlab.freedesktop.org/mesa/mesa/-/merge_requests/10506
if get_option('backend').startswith('vs')
  idep_vulkan_wsi = declare_dependency(
    link_with : libvulkan_wsi,
    dependencies : idep_vulkan_wsi_headers
  )
else
  idep_vulkan_wsi = declare_dependency(
    # Instruct users of this library to link with --whole-archive.  Otherwise,
    # our weak function overloads may not resolve properly.
    link_whole : libvulkan_wsi,
    dependencies : [
      idep_vulkan_wsi_headers, dep_libudev, wsi_extra_deps
    ]
  )
endif
