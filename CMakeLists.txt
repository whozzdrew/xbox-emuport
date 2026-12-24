cmake_minimum_required(VERSION 3.24)

# These must precede project(). Apple Silicon and macOS 14+ only.
set(CMAKE_OSX_DEPLOYMENT_TARGET "14.0" CACHE STRING "Minimum macOS version")
set(CMAKE_OSX_ARCHITECTURES "arm64" CACHE STRING "Target architecture")

project(MacX VERSION 0.1.0 DESCRIPTION "Clean-room Xbox Series S research emulator" LANGUAGES CXX)
if(APPLE)
  enable_language(OBJCXX)
endif()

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

add_compile_options(-Wall -Wextra -Wpedantic -Wconversion)
if(MACX_WERROR)
  add_compile_options(-Werror)
endif()
if(MACX_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined)
  add_link_options(-fsanitize=address,undefined)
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

macx_add_library(macx_os_hle
  core/os_hle/guest_heap.cpp
  core/os_hle/guest_process.cpp
  core/os_hle/hle_dispatch.cpp
  core/os_hle/pe_loader.cpp
  core/os_hle/win32_api.cpp)
target_link_libraries(macx_os_hle PUBLIC macx_cpu_x86 macx_common)

add_executable(macx-run tools/macx_run.cpp)
target_link_libraries(macx-run PRIVATE macx_os_hle)

# --- macOS host libraries -----------------------------------------------------------------------

if(APPLE)
  find_library(FOUNDATION_FRAMEWORK Foundation REQUIRED)
  find_library(GAMECONTROLLER_FRAMEWORK GameController REQUIRED)

  macx_add_library(macx_io_audio_input
    core/io_audio_input/xinput_bridge.mm)
  target_compile_options(macx_io_audio_input PRIVATE -fobjc-arc)
  target_link_libraries(macx_io_audio_input
    PUBLIC macx_common
    PRIVATE ${FOUNDATION_FRAMEWORK} ${GAMECONTROLLER_FRAMEWORK})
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
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$" AND NOT APPLE)
    # Checks the interpreter against the host CPU, so it needs an x86-64 machine.
    macx_add_test(test_cpu_native tests/test_cpu_native.cpp macx_cpu_x86)
  endif()
  if(APPLE)
    macx_add_test(test_xinput_bridge tests/test_xinput_bridge.cpp macx_io_audio_input)
  endif()
endif()
