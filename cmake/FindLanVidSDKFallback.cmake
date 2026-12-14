# Finds installed LanVidSDK across macOS, Windows, and Linux and exposes LanVidSender::LanVidSDK

set(LANVID_SDK_DIR "" CACHE PATH "Optional root prefix of LanVidSDK installation")

set(_LVS_SDK_HINTS)
if(LANVID_SDK_DIR)
  list(APPEND _LVS_SDK_HINTS "${LANVID_SDK_DIR}")
endif()
if(DEFINED ENV{LANVID_SDK_DIR} AND NOT "$ENV{LANVID_SDK_DIR}" STREQUAL "")
  list(APPEND _LVS_SDK_HINTS "$ENV{LANVID_SDK_DIR}")
endif()
if(EXISTS "${CMAKE_SOURCE_DIR}/../sdk-win64")
  list(APPEND _LVS_SDK_HINTS "${CMAKE_SOURCE_DIR}/../sdk-win64")
endif()
if(EXISTS "${CMAKE_BINARY_DIR}/_sdk")
  list(APPEND _LVS_SDK_HINTS "${CMAKE_BINARY_DIR}/_sdk")
endif()

if(APPLE)
  list(APPEND _LVS_SDK_HINTS
    "$ENV{HOME}/LanVid/lanvid/dist/LanVidSDK-v3.1.0"
    "/usr/local/LanVidSDK"
    "/usr/local"
    "/opt/homebrew"
  )
elseif(WIN32)
  list(APPEND _LVS_SDK_HINTS
    "C:/dev/LanVid/sdk-win64"
    "$ENV{USERPROFILE}/LanVid/lanvid/dist/LanVidSDK-v3.1.0"
    "C:/Program Files/LanVid Suite/SDK/LanVidSDK"
    "C:/Program Files/LanVidSDK"
  )
else()
  list(APPEND _LVS_SDK_HINTS
    "$ENV{HOME}/LanVid/lanvid/dist/LanVidSDK-v3.1.0"
    "/usr/local/LanVidSDK"
    "/usr/local"
    "/opt/LanVidSDK"
  )
endif()

find_package(LanVidSDK QUIET CONFIG
  HINTS ${_LVS_SDK_HINTS}
  PATH_SUFFIXES "" lib/cmake/LanVidSDK lib64/cmake/LanVidSDK
)

set(LVS_LANVID_TARGET "")
set(LVS_LANVID_RUNTIME_DIR "")

if(TARGET LanVidSDK::Video)
  set(LVS_LANVID_TARGET LanVidSDK::Video)
elseif(TARGET LanVidSDK::Core)
  set(LVS_LANVID_TARGET LanVidSDK::Core)
elseif(TARGET LanVidSDK::VideoStatic)
  set(LVS_LANVID_TARGET LanVidSDK::VideoStatic)
elseif(TARGET LanVidSDK::CoreStatic)
  set(LVS_LANVID_TARGET LanVidSDK::CoreStatic)
endif()

if(NOT LVS_LANVID_TARGET AND NOT WIN32)
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(LANVID_PC QUIET IMPORTED_TARGET lanvid-sdk)
    if(LANVID_PC_FOUND)
      set(LVS_LANVID_TARGET PkgConfig::LANVID_PC)
      set(LVS_LANVID_RUNTIME_DIR "${LANVID_PC_LIBDIR}")
    endif()
  endif()
endif()

if(NOT LVS_LANVID_TARGET)
  find_path(_LVS_LV_INC NAMES lanvid/lanvid_sdk.h HINTS ${_LVS_SDK_HINTS} PATH_SUFFIXES include)
  find_library(_LVS_LV_LIB NAMES lanvid_core lanvid_core_dll HINTS ${_LVS_SDK_HINTS} PATH_SUFFIXES lib lib64 bin)
  if(_LVS_LV_INC AND _LVS_LV_LIB)
    add_library(_lvs_lanvid_manual UNKNOWN IMPORTED)
    set_target_properties(_lvs_lanvid_manual PROPERTIES
      IMPORTED_LOCATION "${_LVS_LV_LIB}"
      INTERFACE_INCLUDE_DIRECTORIES "${_LVS_LV_INC}"
    )
    get_filename_component(LVS_LANVID_RUNTIME_DIR "${_LVS_LV_LIB}" DIRECTORY)
    set(LVS_LANVID_TARGET _lvs_lanvid_manual)
  endif()
endif()

if(NOT LVS_LANVID_TARGET)
  message(FATAL_ERROR
    "LanVidSDK not found. Install LanVidSDK or pass -DLANVID_SDK_DIR=/path/to/LanVidSDK")
endif()

if(NOT LVS_LANVID_RUNTIME_DIR AND TARGET ${LVS_LANVID_TARGET})
  get_target_property(_lvs_imp_loc ${LVS_LANVID_TARGET} IMPORTED_LOCATION_RELEASE)
  if(NOT _lvs_imp_loc)
    get_target_property(_lvs_imp_loc ${LVS_LANVID_TARGET} IMPORTED_LOCATION)
  endif()
  if(NOT _lvs_imp_loc)
    get_target_property(_lvs_imp_loc ${LVS_LANVID_TARGET} IMPORTED_LOCATION_DEBUG)
  endif()
  if(_lvs_imp_loc)
    get_filename_component(LVS_LANVID_RUNTIME_DIR "${_lvs_imp_loc}" DIRECTORY)
  endif()
endif()

add_library(LanVidSender::LanVidSDK INTERFACE IMPORTED)
target_link_libraries(LanVidSender::LanVidSDK INTERFACE ${LVS_LANVID_TARGET})

message(STATUS "LanVidSender: using LanVidSDK target '${LVS_LANVID_TARGET}' (runtime dir: '${LVS_LANVID_RUNTIME_DIR}')")
