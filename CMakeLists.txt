cmake_minimum_required(VERSION 3.24)

# These must precede project(). Apple Silicon and macOS 14+ only.
set(CMAKE_OSX_DEPLOYMENT_TARGET "14.0" CACHE STRING "Minimum macOS version")
set(CMAKE_OSX_ARCHITECTURES "arm64" CACHE STRING "Target architecture")

project(MacX VERSION 0.1.0 DESCRIPTION "Clean-room Xbox Series S research emulator" LANGUAGES CXX)
if(APPLE)
  enable_language(OBJCXX)
  # CMake builds Swift only with these generators. The app is skipped with any other.
  if(CMAKE_GENERATOR MATCHES "Ninja|Xcode")
    set(MACX_APP_DEFAULT ON)
  else()
    set(MACX_APP_DEFAULT OFF)
    message(STATUS "MacX.app needs the Ninja or Xcode generator; building the core only")
  endif()
endif()
option(MACX_BUILD_APP "Build the macOS application" ${MACX_APP_DEFAULT})

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_OBJCXX_STANDARD 20)
set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
set(CMAKE_OBJCXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(MACX_WERROR "Treat warnings as errors" OFF)
option(MACX_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(MACX_TSAN "Build with ThreadSanitizer" OFF)

# Not for Swift, whose compiler rejects these flags.
set(MACX_WARNINGS -Wall -Wextra -Wpedantic -Wconversion)
if(MACX_WERROR)
  list(APPEND MACX_WARNINGS -Werror)
endif()
if((MACX_SANITIZE OR MACX_TSAN) AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  # GCC reports std::variant and std::optional members falsely in instrumented code.
  list(APPEND MACX_WARNINGS -Wno-maybe-uninitialized)
endif()
add_compile_options("$<$<COMPILE_LANGUAGE:CXX,OBJCXX>:${MACX_WARNINGS}>")
if(MACX_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined)
  add_link_options(-fsanitize=address,undefined)
endif()
if(MACX_TSAN)
  add_compile_options(-fsanitize=thread)
  add_link_options(-fsanitize=thread)
endif()

# Every library is included as "<library>/<header>.hpp" from core/.
function(macx_add_library name)
  add_library(${name} STATIC ${ARGN})
  add_library(MacX::${name} ALIAS ${name})
  target_include_directories(${name} PUBLIC ${PROJECT_SOURCE_DIR}/core)
endfunction()

# --- Portable core: no Apple frameworks, so it also builds and is tested on Linux ---------------

macx_add_library(macx_common
  core/common/guest_memory.cpp
  core/common/log.cpp)

macx_add_library(macx_cpu_x86
  core/cpu_x86/cpu_interpreter.cpp
  core/cpu_x86/decoder.cpp
  core/cpu_x86/disassembler.cpp)
target_link_libraries(macx_cpu_x86 PUBLIC macx_common)

find_package(Threads REQUIRED)

# Ring buffer and mixer. The output device is in macx_io_audio_input.
macx_add_library(macx_audio
  core/io_audio_input/audio_mixer.cpp)
target_link_libraries(macx_audio PUBLIC Threads::Threads)

macx_add_library(macx_os_hle
  core/os_hle/com.cpp
  core/os_hle/guest_heap.cpp
  core/os_hle/guest_process.cpp
  core/os_hle/hle_dispatch.cpp
  core/os_hle/pe_loader.cpp
  core/os_hle/sync_api.cpp
  core/os_hle/user32_api.cpp
  core/os_hle/win32_api.cpp
  core/os_hle/xaudio2_api.cpp
  core/os_hle/xinput_api.cpp)
target_link_libraries(macx_os_hle PUBLIC macx_cpu_x86 macx_common macx_audio)

# Direct3D 12 front end: validation and pass planning, independent of Metal.
macx_add_library(macx_gpu_frontend
  core/gpu_dx12_metal/command_list.cpp
  core/gpu_dx12_metal/device.cpp
  core/gpu_dx12_metal/shader_container.cpp
  core/gpu_dx12_metal/shader_translator.cpp
  core/gpu_dx12_metal/test_scene.cpp)
target_link_libraries(macx_gpu_frontend PUBLIC macx_common)

# The guest-facing COM interfaces on top of it.
macx_add_library(macx_d3d12_com
  core/gpu_dx12_metal/d3d12_com.cpp
  core/gpu_dx12_metal/dxgi_com.cpp)
target_link_libraries(macx_d3d12_com PUBLIC macx_gpu_frontend macx_os_hle)

macx_add_library(macx_session
  app/session/emulator_session.cpp)
target_include_directories(macx_session PUBLIC ${PROJECT_SOURCE_DIR})
target_link_libraries(macx_session PUBLIC macx_os_hle Threads::Threads)

add_executable(macx-run tools/macx_run.cpp)
target_link_libraries(macx-run PRIVATE macx_os_hle)

# --- macOS host libraries -----------------------------------------------------------------------

if(APPLE)
  find_library(APPKIT_FRAMEWORK AppKit REQUIRED)
  find_library(AVFAUDIO_FRAMEWORK AVFAudio REQUIRED)
  find_library(FOUNDATION_FRAMEWORK Foundation REQUIRED)
  find_library(GAMECONTROLLER_FRAMEWORK GameController REQUIRED)
  find_library(METAL_FRAMEWORK Metal REQUIRED)
  find_library(METALKIT_FRAMEWORK MetalKit REQUIRED)
  find_library(QUARTZCORE_FRAMEWORK QuartzCore REQUIRED)

  macx_add_library(macx_io_audio_input
    core/io_audio_input/audio_sink.mm
    core/io_audio_input/xinput_bridge.mm)
  target_compile_options(macx_io_audio_input PRIVATE -fobjc-arc)
  target_link_libraries(macx_io_audio_input
    PUBLIC macx_common macx_audio
    PRIVATE ${AVFAUDIO_FRAMEWORK} ${FOUNDATION_FRAMEWORK} ${GAMECONTROLLER_FRAMEWORK})

  macx_add_library(macx_gpu_dx12_metal
    core/gpu_dx12_metal/metal_device.mm)
  target_compile_options(macx_gpu_dx12_metal PRIVATE -fobjc-arc)
  target_link_libraries(macx_gpu_dx12_metal
    PUBLIC macx_gpu_frontend
    PRIVATE ${FOUNDATION_FRAMEWORK} ${METAL_FRAMEWORK} ${QUARTZCORE_FRAMEWORK})

  macx_add_library(macx_host_devices
    app/session/host_devices.cpp)
  target_include_directories(macx_host_devices PUBLIC ${PROJECT_SOURCE_DIR})
  target_link_libraries(macx_host_devices
    PUBLIC macx_os_hle macx_d3d12_com
    PRIVATE macx_gpu_dx12_metal macx_io_audio_input)

  # On macOS the headless runner gives guests the GPU and the audio output.
  target_compile_definitions(macx-run PRIVATE MACX_HOST_DEVICES)
  target_link_libraries(macx-run PRIVATE macx_host_devices macx_gpu_dx12_metal)

  macx_add_library(macx_app_bridge
    app/bridge/MXEmulator.mm
    app/bridge/MXViewportView.mm)
  target_include_directories(macx_app_bridge PUBLIC ${PROJECT_SOURCE_DIR}/app/bridge)
  target_compile_options(macx_app_bridge PRIVATE -fobjc-arc)
  target_link_libraries(macx_app_bridge
    PRIVATE macx_session macx_host_devices macx_gpu_dx12_metal macx_io_audio_input
      ${APPKIT_FRAMEWORK} ${METALKIT_FRAMEWORK})
endif()

# --- MacX.app -----------------------------------------------------------------------------------

if(MACX_BUILD_APP)
  # Without an explicit target, swiftc builds for the host's macOS version.
  set(CMAKE_Swift_COMPILER_TARGET "arm64-apple-macosx${CMAKE_OSX_DEPLOYMENT_TARGET}")
  enable_language(Swift)
  set(CMAKE_Swift_LANGUAGE_VERSION 5)

  add_executable(MacX MACOSX_BUNDLE
    app/macos_ui/ConsoleView.swift
    app/macos_ui/ContentView.swift
    app/macos_ui/EmulatorModel.swift
    app/macos_ui/MacXApp.swift
    app/macos_ui/RegistersView.swift
    app/macos_ui/ViewportView.swift)
  target_link_libraries(MacX PRIVATE macx_app_bridge c++)
  set_target_properties(MacX PROPERTIES
    LINKER_LANGUAGE Swift
    MACOSX_BUNDLE_INFO_PLIST ${PROJECT_SOURCE_DIR}/app/macos_ui/Info.plist.in
    MACOSX_BUNDLE_BUNDLE_NAME MacX
    MACOSX_BUNDLE_GUI_IDENTIFIER org.macx.MacX
    MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION}
    MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION})
endif()

# --- Tests --------------------------------------------------------------------------------------

include(CTest)
if(BUILD_TESTING)
  function(macx_add_test name source)
    add_executable(${name} ${source})
    target_include_directories(${name} PRIVATE ${PROJECT_SOURCE_DIR})
    target_link_libraries(${name} PRIVATE ${ARGN})
    add_test(NAME ${name} COMMAND ${name})
  endfunction()

  macx_add_test(test_guest_memory tests/test_guest_memory.cpp macx_common)
  macx_add_test(test_cpu tests/test_cpu.cpp macx_cpu_x86)
  macx_add_test(test_os_hle tests/test_os_hle.cpp macx_os_hle)
  macx_add_test(test_gamepad_mapping tests/test_gamepad_mapping.cpp macx_common)
  macx_add_test(test_command_list tests/test_command_list.cpp macx_gpu_frontend)
  macx_add_test(test_audio_ring_buffer tests/test_audio_ring_buffer.cpp macx_common Threads::Threads)
  macx_add_test(test_audio_mixer tests/test_audio_mixer.cpp macx_audio)
  macx_add_test(test_com tests/test_com.cpp macx_os_hle)
  macx_add_test(test_sync tests/test_sync.cpp macx_os_hle Threads::Threads)
  macx_add_test(test_user32 tests/test_user32.cpp macx_os_hle Threads::Threads)
  macx_add_test(test_mac_keys tests/test_mac_keys.cpp macx_common)
  macx_add_test(test_xaudio2 tests/test_xaudio2.cpp macx_os_hle)
  macx_add_test(test_shader_container tests/test_shader_container.cpp macx_gpu_frontend)
  macx_add_test(test_d3d12_com tests/test_d3d12_com.cpp macx_d3d12_com)
  macx_add_test(test_viewport tests/test_viewport.cpp macx_common Threads::Threads)
  macx_add_test(test_dxgi tests/test_dxgi.cpp macx_d3d12_com)
  macx_add_test(test_session tests/test_session.cpp macx_session)

  add_executable(test_samples tests/test_samples.cpp)
  target_include_directories(test_samples PRIVATE ${PROJECT_SOURCE_DIR})
  target_link_libraries(test_samples PRIVATE macx_d3d12_com)
  find_program(MACX_MINGW_CXX x86_64-w64-mingw32-g++)
  if(MACX_MINGW_CXX)
    set(samples ${CMAKE_BINARY_DIR}/d3d12_clear.exe ${CMAKE_BINARY_DIR}/xaudio2_tone.exe
      ${CMAKE_BINARY_DIR}/dxgi_window.exe ${CMAKE_BINARY_DIR}/window_input.exe)
    file(GLOB sample_sources CONFIGURE_DEPENDS samples/gdk/*)
    add_custom_command(OUTPUT ${samples}
      COMMAND ${PROJECT_SOURCE_DIR}/samples/gdk/build.sh ${CMAKE_BINARY_DIR}
      DEPENDS ${sample_sources})
    add_custom_target(macx_samples ALL DEPENDS ${samples})
    add_test(NAME test_samples COMMAND test_samples ${samples})
  else()
    message(STATUS "No mingw-w64 compiler: test_samples will not run")
  endif()

  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$" AND NOT APPLE)
    # Checks the interpreter against the host CPU, so it needs an x86-64 machine.
    macx_add_test(test_cpu_native tests/test_cpu_native.cpp macx_cpu_x86)
  endif()
  if(APPLE)
    macx_add_test(test_xinput_bridge tests/test_xinput_bridge.cpp macx_io_audio_input)
    macx_add_test(test_audio_sink tests/test_audio_sink.cpp macx_io_audio_input macx_os_hle)
    macx_add_test(test_metal_device tests/test_metal_device.mm macx_gpu_dx12_metal macx_d3d12_com
      ${METAL_FRAMEWORK} ${QUARTZCORE_FRAMEWORK})
    target_compile_options(test_metal_device PRIVATE -fobjc-arc)
    # Takes samples as its arguments, so without the mingw-w64 compiler it has to be run by hand.
    add_executable(test_app_bridge tests/test_app_bridge.mm)
    target_include_directories(test_app_bridge PRIVATE ${PROJECT_SOURCE_DIR})
    target_compile_options(test_app_bridge PRIVATE -fobjc-arc)
    target_link_libraries(test_app_bridge PRIVATE macx_app_bridge
      ${APPKIT_FRAMEWORK} ${FOUNDATION_FRAMEWORK} ${METAL_FRAMEWORK} ${QUARTZCORE_FRAMEWORK})
    if(MACX_MINGW_CXX)
      add_test(NAME test_app_bridge COMMAND test_app_bridge ${CMAKE_BINARY_DIR}/dxgi_window.exe
        ${CMAKE_BINARY_DIR}/window_input.exe)
    endif()
    set_tests_properties(test_metal_device PROPERTIES
      SKIP_RETURN_CODE 77 # No usable GPU, as on some virtual machines.
      ENVIRONMENT "MTL_DEBUG_LAYER=1")
  endif()
endif()
