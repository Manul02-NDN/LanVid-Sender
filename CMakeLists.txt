cmake_minimum_required(VERSION 3.20)

project(LanVidSender
  VERSION 3.1.0
  DESCRIPTION "LanVid Sender — 9-Camera Physical Capture & LanVid Transmitter (Windows, macOS, Linux)"
  LANGUAGES C CXX
)

if(APPLE)
  enable_language(OBJCXX)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(LVS_BUILD_SHARED "Build shared library lanvid_sender_core" ON)
option(LVS_BUILD_CLI    "Build headless lanvid_sender_cli tool" ON)
option(LVS_BUILD_UI     "Build native cross-platform LanVid Sender desktop UI (SDL3 + Studio UI)" ON)
option(LVS_ENABLE_ULLC  "Link ULLC-HE v12.2 Vulkan/CPU Live Transmitter when ullc-codec is present" ON)
option(LVS_BUILD_TESTS  "Build unit and 9-stream LanVid integration tests" ON)
option(LVS_ENABLE_ASAN  "Enable AddressSanitizer + UBSan (Clang/GCC)" OFF)
option(LVS_ENABLE_TSAN  "Enable ThreadSanitizer (Clang/GCC)" OFF)
set(ULLC_CODEC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../ullc-codec" CACHE PATH "Optional path to ullc-codec repository")

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(FindLanVidSDKFallback)
include(PlatformConfig)

# Optional ULLC-HE v12.2 Desktop Live Transmitter (`ullc_desktop_tx`)
set(_LVS_ULLC_LIB "")
if(LVS_ENABLE_ULLC AND NOT TARGET ullc_desktop_tx AND EXISTS "${ULLC_CODEC_DIR}/CMakeLists.txt")
  set(ULLC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(ULLC_BUILD_BENCH OFF CACHE BOOL "" FORCE)
  set(ULLC_BUILD_GPU_BENCH OFF CACHE BOOL "" FORCE)
  set(ULLC_BUILD_D3D11_RECEIVER OFF CACHE BOOL "" FORCE)
  add_subdirectory("${ULLC_CODEC_DIR}" "${CMAKE_BINARY_DIR}/_ullc_codec" EXCLUDE_FROM_ALL)
endif()
if(LVS_ENABLE_ULLC AND TARGET ullc_desktop_tx)
  set(_LVS_ULLC_LIB ullc_desktop_tx)
  message(STATUS "LanVidSender: enabled ULLC-HE v12.2 Desktop GPU Transmitter (ullc_desktop_tx)")
endif()

set(LVS_CORE_SOURCES
  src/capture/physical_camera_common.cpp
  src/config/sender_config_store.cpp
  src/core/sender_engine_impl.cpp
  src/core/sender_c_api.cpp
  src/audio/audio_input_win32.cpp
  src/audio/audio_input_posix.cpp
)
if(APPLE)
  list(APPEND LVS_CORE_SOURCES src/capture/physical_camera_macos.mm)
elseif(WIN32)
  list(APPEND LVS_CORE_SOURCES src/capture/physical_camera_win32.cpp)
else()
  list(APPEND LVS_CORE_SOURCES src/capture/physical_camera_linux.cpp)
endif()

# ---- 1. Static core library ----
add_library(lanvid_sender_core_static STATIC ${LVS_CORE_SOURCES})
set_target_properties(lanvid_sender_core_static PROPERTIES
  OUTPUT_NAME "lanvid_sender_core_static"
  POSITION_INDEPENDENT_CODE ON
)
target_include_directories(lanvid_sender_core_static
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../sdk-win64/include>
    $<INSTALL_INTERFACE:include>
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(lanvid_sender_core_static
  PUBLIC
    LanVidSender::LanVidSDK
    Threads::Threads
  PRIVATE
    ${LVS_PLATFORM_LIBS}
    ${_LVS_ULLC_LIB}
)
if(WIN32)
  target_link_libraries(lanvid_sender_core_static PUBLIC shell32 ole32 uuid)
endif()
if(_LVS_ULLC_LIB)
  target_compile_definitions(lanvid_sender_core_static PRIVATE LVS_HAS_ULLC_TX=1)
endif()
lvs_configure_target(lanvid_sender_core_static)

# ---- 2. Shared C ABI library ----
if(LVS_BUILD_SHARED)
  add_library(lanvid_sender_core SHARED ${LVS_CORE_SOURCES})
  set_target_properties(lanvid_sender_core PROPERTIES
    OUTPUT_NAME "lanvid_sender_core"
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
  )
  target_compile_definitions(lanvid_sender_core PRIVATE LVS_BUILD_SHARED=1)
  if(WIN32)
    set_target_properties(lanvid_sender_core PROPERTIES ARCHIVE_OUTPUT_NAME "lanvid_sender_core_dll")
  endif()
  target_include_directories(lanvid_sender_core
    PUBLIC
      $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
      $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../sdk-win64/include>
      $<INSTALL_INTERFACE:include>
    PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(lanvid_sender_core
    PUBLIC
      LanVidSender::LanVidSDK
      Threads::Threads
    PRIVATE
      ${LVS_PLATFORM_LIBS}
      ${_LVS_ULLC_LIB}
  )
  if(WIN32)
    target_link_libraries(lanvid_sender_core PUBLIC shell32 ole32 uuid)
  endif()
  if(_LVS_ULLC_LIB)
    target_compile_definitions(lanvid_sender_core PRIVATE LVS_HAS_ULLC_TX=1)
  endif()
  lvs_configure_target(lanvid_sender_core)
  lvs_apply_runtime_rpath(lanvid_sender_core)
  lvs_copy_windows_runtime_dlls(lanvid_sender_core)
endif()

# ---- 3. Headless CLI ----
if(LVS_BUILD_CLI)
  add_executable(lanvid_sender_cli apps/sender_cli/main.cpp)
  if(LVS_BUILD_SHARED)
    target_link_libraries(lanvid_sender_cli PRIVATE lanvid_sender_core)
    target_compile_definitions(lanvid_sender_cli PRIVATE LVS_USE_SHARED=1)
  else()
    target_link_libraries(lanvid_sender_cli PRIVATE lanvid_sender_core_static)
  endif()
  lvs_configure_target(lanvid_sender_cli)
  lvs_apply_runtime_rpath(lanvid_sender_cli)
  lvs_copy_windows_runtime_dlls(lanvid_sender_cli)
endif()

# ---- 4. Unit & 9-Camera End-to-End Integration Tests ----
if(LVS_BUILD_TESTS)
  enable_testing()
  add_executable(test_sender_9streams tests/test_sender_9streams.cpp)
  target_include_directories(test_sender_9streams PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(test_sender_9streams PRIVATE lanvid_sender_core_static)
  if(_LVS_ULLC_LIB)
    target_compile_definitions(test_sender_9streams PRIVATE LVS_HAS_ULLC_TX=1)
  endif()
  lvs_configure_target(test_sender_9streams)
  lvs_apply_runtime_rpath(test_sender_9streams)
  lvs_copy_windows_runtime_dlls(test_sender_9streams)
  add_test(NAME test_sender_9streams COMMAND test_sender_9streams WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  set_tests_properties(test_sender_9streams PROPERTIES TIMEOUT 90)

  add_executable(test_sender_cyrillic_paths_and_zero_cwd_writes tests/test_sender_cyrillic_paths_and_zero_cwd_writes.cpp)
  target_include_directories(test_sender_cyrillic_paths_and_zero_cwd_writes PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(test_sender_cyrillic_paths_and_zero_cwd_writes PRIVATE lanvid_sender_core_static)
  lvs_configure_target(test_sender_cyrillic_paths_and_zero_cwd_writes)
  lvs_apply_runtime_rpath(test_sender_cyrillic_paths_and_zero_cwd_writes)
  lvs_copy_windows_runtime_dlls(test_sender_cyrillic_paths_and_zero_cwd_writes)
  add_test(NAME test_sender_cyrillic_paths_and_zero_cwd_writes COMMAND test_sender_cyrillic_paths_and_zero_cwd_writes WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

  add_executable(test_sender_stress tests/test_sender_stress.cpp)
  target_include_directories(test_sender_stress PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(test_sender_stress PRIVATE lanvid_sender_core_static)
  if(WIN32)
    target_link_libraries(test_sender_stress PRIVATE ws2_32)
  endif()
  lvs_configure_target(test_sender_stress)
  lvs_apply_runtime_rpath(test_sender_stress)
  lvs_copy_windows_runtime_dlls(test_sender_stress)
  add_test(NAME test_sender_stress COMMAND test_sender_stress WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  set_tests_properties(test_sender_stress PROPERTIES TIMEOUT 180)

  add_executable(test_sender_arch02b tests/test_sender_arch02b.cpp)
  target_include_directories(test_sender_arch02b PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(test_sender_arch02b PRIVATE lanvid_sender_core_static)
  lvs_configure_target(test_sender_arch02b)
  lvs_apply_runtime_rpath(test_sender_arch02b)
  lvs_copy_windows_runtime_dlls(test_sender_arch02b)
  add_test(NAME test_sender_arch02b COMMAND test_sender_arch02b WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  set_tests_properties(test_sender_arch02b PROPERTIES TIMEOUT 90)
endif()

# ---- 5. Native Cross-Platform Desktop UI ----
if(LVS_BUILD_UI)
  add_subdirectory(apps/sender_ui)
endif()
