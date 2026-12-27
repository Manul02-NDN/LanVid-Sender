find_package(Threads REQUIRED)

set(LVS_PLATFORM_LIBS "")

if(APPLE)
  find_library(LVS_AVFOUNDATION_FRAMEWORK AVFoundation REQUIRED)
  find_library(LVS_COREMEDIA_FRAMEWORK CoreMedia REQUIRED)
  find_library(LVS_COREVIDEO_FRAMEWORK CoreVideo REQUIRED)
  find_library(LVS_COREAUDIO_FRAMEWORK CoreAudio REQUIRED)
  find_library(LVS_AUDIOTOOLBOX_FRAMEWORK AudioToolbox REQUIRED)
  find_library(LVS_COREFOUNDATION_FRAMEWORK CoreFoundation REQUIRED)
  find_library(LVS_FOUNDATION_FRAMEWORK Foundation REQUIRED)
  list(APPEND LVS_PLATFORM_LIBS
    ${LVS_AVFOUNDATION_FRAMEWORK}
    ${LVS_COREMEDIA_FRAMEWORK}
    ${LVS_COREVIDEO_FRAMEWORK}
    ${LVS_COREAUDIO_FRAMEWORK}
    ${LVS_AUDIOTOOLBOX_FRAMEWORK}
    ${LVS_COREFOUNDATION_FRAMEWORK}
    ${LVS_FOUNDATION_FRAMEWORK}
  )
elseif(WIN32)
  list(APPEND LVS_PLATFORM_LIBS
    ws2_32
    iphlpapi
    ole32
    oleaut32
    uuid
    strmiids
    mf
    mfplat
    mfreadwrite
    mfuuid
    avrt
    winmm
    shell32
  )
else()
  list(APPEND LVS_PLATFORM_LIBS ${CMAKE_DL_LIBS})
  find_library(LVS_RT_LIB rt)
  if(LVS_RT_LIB)
    list(APPEND LVS_PLATFORM_LIBS ${LVS_RT_LIB})
  endif()
endif()

function(lvs_configure_target tgt)
  if(MSVC)
    target_compile_options(${tgt} PRIVATE /W4 /WX /permissive- /Zc:__cplusplus /utf-8)
    target_compile_definitions(${tgt} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
  else()
    target_compile_options(${tgt} PRIVATE -Wall -Wextra -Werror -Wpedantic -Wno-unused-parameter)
    if(LVS_ENABLE_ASAN AND LVS_ENABLE_TSAN)
      message(FATAL_ERROR "Cannot enable both LVS_ENABLE_ASAN and LVS_ENABLE_TSAN simultaneously")
    endif()
    if(LVS_ENABLE_ASAN)
      target_compile_options(${tgt} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
      target_link_options(${tgt} PRIVATE -fsanitize=address,undefined)
    elseif(LVS_ENABLE_TSAN)
      target_compile_options(${tgt} PRIVATE -fsanitize=thread -fno-omit-frame-pointer -g)
      target_link_options(${tgt} PRIVATE -fsanitize=thread)
    endif()
  endif()
endfunction()

function(lvs_apply_runtime_rpath tgt)
  set(_rpaths)
  if(APPLE)
    list(APPEND _rpaths "@loader_path" "@loader_path/../lib")
  elseif(UNIX)
    list(APPEND _rpaths "$ORIGIN" "$ORIGIN/../lib")
  endif()
  if(LVS_LANVID_RUNTIME_DIR)
    list(APPEND _rpaths "${LVS_LANVID_RUNTIME_DIR}")
  endif()
  if(_rpaths)
    set_target_properties(${tgt} PROPERTIES
      BUILD_RPATH "${_rpaths}"
      INSTALL_RPATH "${_rpaths}"
    )
  endif()
endfunction()

function(lvs_copy_windows_runtime_dlls tgt)
  if(WIN32 AND LVS_LANVID_RUNTIME_DIR)
    set(_lv_dll "${LVS_LANVID_RUNTIME_DIR}/lanvid_core.dll")
    if(NOT EXISTS "${_lv_dll}")
      set(_lv_dll "${LVS_LANVID_RUNTIME_DIR}/../bin/lanvid_core.dll")
    endif()
    if(EXISTS "${_lv_dll}")
      add_custom_command(TARGET ${tgt} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_lv_dll}" "$<TARGET_FILE_DIR:${tgt}>"
      )
    endif()
  endif()
endfunction()
