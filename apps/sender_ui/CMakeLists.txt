include(FetchContent)

# ---- 1. SDL3 (Native Metal / D3D11 / Vulkan / OpenGL Windowing) ----
find_package(SDL3 3.2 QUIET CONFIG)
if(NOT SDL3_FOUND)
  set(SDL_SHARED OFF CACHE BOOL "" FORCE)
  set(SDL_STATIC ON CACHE BOOL "" FORCE)
  set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
  set(SDL_TESTS OFF CACHE BOOL "" FORCE)
  set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(
    SDL3
    GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
    GIT_TAG        release-3.2.8
    GIT_SHALLOW    TRUE
  )
  FetchContent_MakeAvailable(SDL3)
  if(TARGET SDL3-static AND NOT TARGET SDL3::SDL3)
    add_library(SDL3::SDL3 ALIAS SDL3-static)
  endif()
endif()

# ---- 2. Dear ImGui ----
FetchContent_Declare(
  imgui
  GIT_REPOSITORY https://github.com/ocornut/imgui.git
  GIT_TAG        v1.91.8
  GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(imgui)

set(LVS_IMGUI_SOURCES
  "${imgui_SOURCE_DIR}/imgui.cpp"
  "${imgui_SOURCE_DIR}/imgui_draw.cpp"
  "${imgui_SOURCE_DIR}/imgui_tables.cpp"
  "${imgui_SOURCE_DIR}/imgui_widgets.cpp"
  "${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp"
  "${imgui_SOURCE_DIR}/backends/imgui_impl_sdlrenderer3.cpp"
)
if(WIN32)
  list(APPEND LVS_IMGUI_SOURCES "${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp")
endif()

add_library(lvs_imgui STATIC ${LVS_IMGUI_SOURCES})
target_include_directories(lvs_imgui PUBLIC
  "${imgui_SOURCE_DIR}"
  "${imgui_SOURCE_DIR}/backends"
)
target_link_libraries(lvs_imgui PUBLIC SDL3::SDL3)
if(WIN32)
  target_link_libraries(lvs_imgui PUBLIC d3d11 dxgi)
endif()
if(MSVC)
  target_compile_options(lvs_imgui PRIVATE /W0)
else()
  target_compile_options(lvs_imgui PRIVATE -w)
endif()

# ---- 3. Native LanVid Sender Desktop Application ----
set(LVS_UI_SOURCES
  main.cpp
  app/preview_texture.cpp
  app/sender_app.cpp
  theme/studio_theme.cpp
)
if(LVS_BUILD_SHARED)
  list(APPEND LVS_UI_SOURCES "${CMAKE_SOURCE_DIR}/src/config/sender_config_store.cpp")
endif()

add_executable(lanvid_sender_app ${LVS_UI_SOURCES})
if(WIN32)
  target_sources(lanvid_sender_app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/resources/lanvid_sender.rc)
endif()
set_target_properties(lanvid_sender_app PROPERTIES
  OUTPUT_NAME "LanVidSender"
)
if(WIN32)
  set_target_properties(lanvid_sender_app PROPERTIES WIN32_EXECUTABLE ON)
  if(MSVC)
    target_link_options(lanvid_sender_app PRIVATE /ENTRY:mainCRTStartup)
  elseif(MINGW)
    target_link_options(lanvid_sender_app PRIVATE -mwindows)
  endif()
endif()

target_include_directories(lanvid_sender_app PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/src"
)

if(LVS_BUILD_SHARED)
  target_link_libraries(lanvid_sender_app PRIVATE lanvid_sender_core lvs_imgui SDL3::SDL3)
  target_compile_definitions(lanvid_sender_app PRIVATE LVS_USE_SHARED=1)
  if(WIN32)
    add_custom_command(TARGET lanvid_sender_app POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        $<TARGET_FILE:lanvid_sender_core>
        $<TARGET_FILE_DIR:lanvid_sender_app>
    )
  endif()
else()
  target_link_libraries(lanvid_sender_app PRIVATE lanvid_sender_core_static lvs_imgui SDL3::SDL3)
endif()

lvs_configure_target(lanvid_sender_app)
lvs_apply_runtime_rpath(lanvid_sender_app)
lvs_copy_windows_runtime_dlls(lanvid_sender_app)

if(LVS_BUILD_TESTS)
  add_executable(test_sender_ui_glyph_coverage
    ${CMAKE_SOURCE_DIR}/tests/test_sender_ui_glyph_coverage.cpp
    theme/studio_theme.cpp
  )
  target_include_directories(test_sender_ui_glyph_coverage PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_SOURCE_DIR}/include"
    "${CMAKE_SOURCE_DIR}/src"
  )
  target_link_libraries(test_sender_ui_glyph_coverage PRIVATE lvs_imgui)
  target_compile_definitions(test_sender_ui_glyph_coverage PRIVATE
    LVS_SENDER_UI_SRC_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
  )
  lvs_configure_target(test_sender_ui_glyph_coverage)
  add_test(NAME test_sender_ui_glyph_coverage COMMAND test_sender_ui_glyph_coverage)

  set(LVS_MULTIVIEW_TEST_SOURCES
    ${CMAKE_SOURCE_DIR}/tests/test_sender_multiview_add_camera.cpp
    app/preview_texture.cpp
    app/sender_app.cpp
    theme/studio_theme.cpp
  )
  if(LVS_BUILD_SHARED)
    list(APPEND LVS_MULTIVIEW_TEST_SOURCES "${CMAKE_SOURCE_DIR}/src/config/sender_config_store.cpp")
  endif()
  add_executable(test_sender_multiview_add_camera ${LVS_MULTIVIEW_TEST_SOURCES})
  target_include_directories(test_sender_multiview_add_camera PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_SOURCE_DIR}/include"
    "${CMAKE_SOURCE_DIR}/src"
  )
  if(LVS_BUILD_SHARED)
    target_link_libraries(test_sender_multiview_add_camera PRIVATE lanvid_sender_core lvs_imgui SDL3::SDL3)
    target_compile_definitions(test_sender_multiview_add_camera PRIVATE LVS_USE_SHARED=1)
  else()
    target_link_libraries(test_sender_multiview_add_camera PRIVATE lanvid_sender_core_static lvs_imgui SDL3::SDL3)
  endif()
  lvs_configure_target(test_sender_multiview_add_camera)
  lvs_apply_runtime_rpath(test_sender_multiview_add_camera)
  lvs_copy_windows_runtime_dlls(test_sender_multiview_add_camera)
  add_test(NAME test_sender_multiview_add_camera COMMAND test_sender_multiview_add_camera)
endif()
