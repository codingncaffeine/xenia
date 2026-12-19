# Xenia for Emutastic: the libretro core and its test host.

add_library(xenia-libretro SHARED
  audio.cc
  audio.h
  content.cc
  content.h
  input.cc
  input.h
  graphics_system.cc
  graphics_system.h
  libretro_core.cc
  session.cc
  session.h
  video.cc
  video.h
)
# Xenia's modules, as the standalone app links them, without its window,
# its own audio and input back ends, the debugger and Discord.
target_link_libraries(xenia-libretro PRIVATE
  xenia-apu
  xenia-base
  xenia-core
  xenia-cpu
  xenia-gpu
  xenia-gpu-null
  xenia-gpu-vulkan
  xenia-hid
  xenia-kernel
  xenia-patcher
  xenia-ui
  xenia-ui-vulkan
  xenia-vfs
  aes_128
  capstone
  fmt
  dxbc
  imgui
  libavcodec
  libavutil
  mspack
  snappy
  xxhash
)
if(XE_TARGET_X86_64)
  target_link_libraries(xenia-libretro PRIVATE xenia-cpu-backend-x64)
elseif(XE_TARGET_AARCH64)
  target_link_libraries(xenia-libretro PRIVATE xenia-cpu-backend-a64)
endif()
set_target_properties(xenia-libretro PROPERTIES
  OUTPUT_NAME xenia_emutastic_libretro
  PREFIX ""
  C_VISIBILITY_PRESET hidden
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)
if(UNIX AND NOT APPLE)
  target_link_options(xenia-libretro PRIVATE
    -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/exports.map
    -Wl,--exclude-libs,ALL
    -Wl,--no-undefined
    -Wl,--as-needed
    # Canary's CMAKE_CXX_STANDARD_LIBRARIES ends every link with --end-group
    # but opens the group for executables only.
    -Wl,--start-group
  )
  set_property(TARGET xenia-libretro APPEND PROPERTY
    LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/exports.map)
endif()
target_include_directories(xenia-libretro PRIVATE
  ${PROJECT_SOURCE_DIR}/third_party/Vulkan-Headers/include
)
xe_target_defaults(xenia-libretro)
# The core's own copy of version.h (the app's target owns the shared one),
# refreshed on every build so the reported commit is never stale.
set(_xfe_version_h "${CMAKE_CURRENT_BINARY_DIR}/generated/version.h")
add_custom_command(
  OUTPUT "${_xfe_version_h}" "${_xfe_version_h}.always-run"
  COMMAND "${CMAKE_COMMAND}"
    "-DXE_SOURCE_DIR=${PROJECT_SOURCE_DIR}"
    "-DXE_VERSION_H=${_xfe_version_h}"
    -P "${PROJECT_SOURCE_DIR}/cmake/XeniaVersion.cmake"
  COMMENT "Updating the core's version.h"
  VERBATIM)
set_source_files_properties("${_xfe_version_h}.always-run" PROPERTIES SYMBOLIC TRUE)
target_sources(xenia-libretro PRIVATE "${_xfe_version_h}")
target_include_directories(xenia-libretro BEFORE PRIVATE
  "${CMAKE_CURRENT_BINARY_DIR}/generated")

add_executable(xfe-retro-host
  host/hw_vulkan.cc
  host/hw_vulkan.h
  host/xfe_retro_host.cc
)
target_include_directories(xfe-retro-host PRIVATE
  ${PROJECT_SOURCE_DIR}/third_party/Vulkan-Headers/include
)
target_link_libraries(xfe-retro-host PRIVATE ${CMAKE_DL_LIBS})
xe_target_defaults(xfe-retro-host)
