cmake_minimum_required(VERSION 3.28)
project(Kairn VERSION 0.1.0 LANGUAGES C CXX)
# macOS: Metal backend (Objective-C++). Windows: Direct3D 12 backend (M8), built with clang-cl or MSVC.
if(APPLE)
  enable_language(OBJCXX)
  set(CMAKE_OBJCXX_STANDARD 20)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# MSVC-style command line (cl or clang-cl) versus GCC-style (clang on macOS).
if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
  set(MSVC_LIKE ON)
  set(NO_WARNINGS /w)
else()
  set(NO_WARNINGS -w)
endif()
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

# Windows: every library links the DLL C runtime (/MD); Jolt and Luau would otherwise pick the static one (/MT)
# and the link fails with a RuntimeLibrary mismatch.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
set(USE_STATIC_MSVC_RUNTIME_LIBRARY OFF CACHE BOOL "" FORCE)
set(LUAU_STATIC_CRT OFF CACHE BOOL "" FORCE)

set(TP ${CMAKE_SOURCE_DIR}/third_party)
if(NOT EXISTS ${TP}/SDL)
  message(FATAL_ERROR "third_party is missing. Run tools/bootstrap.sh first.")
endif()

# --- SDL3 (static) ---
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
add_subdirectory(${TP}/SDL EXCLUDE_FROM_ALL)

# --- flecs (static) ---
set(FLECS_SHARED OFF CACHE BOOL "" FORCE)
set(FLECS_STATIC ON CACHE BOOL "" FORCE)
set(FLECS_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(${TP}/flecs EXCLUDE_FROM_ALL)

# --- Luau ---
set(LUAU_BUILD_CLI OFF CACHE BOOL "" FORCE)
set(LUAU_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(${TP}/luau EXCLUDE_FROM_ALL)

# --- meshoptimizer ---
add_subdirectory(${TP}/meshoptimizer EXCLUDE_FROM_ALL)

# --- fastgltf (fetches pinned, hash-checked simdjson/simdutf at configure time) ---
set(FASTGLTF_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory(${TP}/fastgltf EXCLUDE_FROM_ALL)

# --- Jolt Physics (static; its own warnings/IPO/compute backends off) ---
foreach(opt TARGET_UNIT_TESTS TARGET_HELLO_WORLD TARGET_PERFORMANCE_TEST TARGET_SAMPLES TARGET_VIEWER
        ENABLE_ALL_WARNINGS INTERPROCEDURAL_OPTIMIZATION FLOATING_POINT_EXCEPTIONS_ENABLED ENABLE_INSTALL
        DEBUG_RENDERER_IN_DEBUG_AND_RELEASE PROFILER_IN_DEBUG_AND_RELEASE ENABLE_OBJECT_STREAM
        JPH_USE_DX12 JPH_USE_VK JPH_USE_MTL JPH_USE_CPU_COMPUTE OVERRIDE_CXX_FLAGS)
  set(${opt} OFF CACHE BOOL "" FORCE)
endforeach()
set(JPH_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
add_subdirectory(${TP}/JoltPhysics/Build EXCLUDE_FROM_ALL)

# --- Recast/Detour (navmesh build, queries, crowd steering; only engine/ai includes them) ---
file(GLOB RECAST_SOURCES ${TP}/recastnavigation/Recast/Source/*.cpp ${TP}/recastnavigation/Detour/Source/*.cpp
     ${TP}/recastnavigation/DetourCrowd/Source/*.cpp)
add_library(recast STATIC ${RECAST_SOURCES})
target_include_directories(recast PUBLIC ${TP}/recastnavigation/Recast/Include ${TP}/recastnavigation/Detour/Include
                           ${TP}/recastnavigation/DetourCrowd/Include)

# --- ENet (reliable/unreliable UDP; only engine/net includes it) ---
set(ENET_SOURCES callbacks.c compress.c host.c list.c packet.c peer.c protocol.c)
list(TRANSFORM ENET_SOURCES PREPEND ${TP}/enet/)
if(WIN32)
  list(APPEND ENET_SOURCES ${TP}/enet/win32.c)
else()
  list(APPEND ENET_SOURCES ${TP}/enet/unix.c)
endif()
add_library(enet STATIC ${ENET_SOURCES})
target_include_directories(enet PUBLIC ${TP}/enet/include)
if(WIN32)
  target_link_libraries(enet PUBLIC ws2_32 winmm)
else()
  target_compile_definitions(enet PRIVATE HAS_SOCKLEN_T=1 HAS_FCNTL=1 HAS_POLL=1 HAS_MSGHDR_FLAGS=1
                             HAS_GETADDRINFO=1 HAS_GETNAMEINFO=1 HAS_INET_PTON=1 HAS_INET_NTOP=1)
endif()
target_compile_options(enet PRIVATE ${NO_WARNINGS})

# --- ufbx (single C file) ---
add_library(ufbx STATIC ${TP}/ufbx/ufbx.c)
target_include_directories(ufbx PUBLIC ${TP}/ufbx)

# --- Dear ImGui (core + SDL3 platform backend; rendered through our RHI in engine/render/ui_draw.cpp) ---
add_library(imgui STATIC
  ${TP}/imgui/imgui.cpp ${TP}/imgui/imgui_draw.cpp ${TP}/imgui/imgui_tables.cpp
  ${TP}/imgui/imgui_widgets.cpp ${TP}/imgui/backends/imgui_impl_sdl3.cpp)
target_include_directories(imgui PUBLIC ${TP}/imgui ${TP}/imgui/backends)
target_compile_definitions(imgui PUBLIC IMGUI_DISABLE_OBSOLETE_FUNCTIONS "ImDrawIdx=unsigned int")
target_link_libraries(imgui PRIVATE SDL3::SDL3-static)

# FreeType (fonts) and RmlUi (game UI: RML/RCSS documents). Only engine/ui includes RmlUi.
foreach(opt FT_DISABLE_ZLIB FT_DISABLE_BZIP2 FT_DISABLE_PNG FT_DISABLE_HARFBUZZ FT_DISABLE_BROTLI)
  set(${opt} ON CACHE BOOL "" FORCE)
endforeach()
add_subdirectory(${TP}/freetype EXCLUDE_FROM_ALL)
add_library(Freetype::Freetype ALIAS freetype)
set(BUILD_SHARED_LIBS OFF)
set(RMLUI_SAMPLES OFF CACHE BOOL "" FORCE)
set(RMLUI_PRECOMPILED_HEADERS OFF CACHE BOOL "" FORCE)
set(RMLUI_INSTALL_RUNTIME_DEPENDENCIES OFF CACHE BOOL "" FORCE)
add_subdirectory(${TP}/RmlUi EXCLUDE_FROM_ALL)

# --- Engine ---
file(GLOB_RECURSE KAIRN_SOURCES CONFIGURE_DEPENDS engine/*.cpp engine/*.h)
if(APPLE)
  file(GLOB_RECURSE KAIRN_MM CONFIGURE_DEPENDS engine/*.mm)
  list(APPEND KAIRN_SOURCES ${KAIRN_MM})
  list(FILTER KAIRN_SOURCES EXCLUDE REGEX "/engine/rhi/d3d12/")
endif()
add_executable(kairn ${KAIRN_SOURCES})

set_source_files_properties(${KAIRN_SOURCES} PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
foreach(src ${KAIRN_SOURCES})
  if(src MATCHES "\\.mm$")
    set_source_files_properties(${src} PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
  endif()
endforeach()

target_include_directories(kairn PRIVATE
  engine
  ${TP}/cpp-httplib
  ${TP}/json/single_include
  ${TP}/stb)

target_compile_definitions(kairn PRIVATE
  KAIRN_VERSION="${PROJECT_VERSION}"
  KAIRN_ROOT="${CMAKE_SOURCE_DIR}"
  KAIRN_SLANGC="${TP}/slang/bin/slangc${CMAKE_EXECUTABLE_SUFFIX}")

if(MSVC_LIKE)
  # /utf-8: sources are UTF-8. Windows headers: no min/max macros, the lean set.
  target_compile_options(kairn PRIVATE /W3 /utf-8 /bigobj /Zc:__cplusplus)
  target_compile_definitions(kairn PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS _USE_MATH_DEFINES)
else()
  target_compile_options(kairn PRIVATE -Wall -Wno-unused-parameter -Wno-missing-field-initializers)
endif()

# miniaudio (header + one implementation file, engine/audio/miniaudio_impl.cpp) and Steam Audio (prebuilt). Only
# engine/audio uses them.
set_source_files_properties(${CMAKE_SOURCE_DIR}/engine/audio/miniaudio_impl.cpp PROPERTIES COMPILE_OPTIONS "${NO_WARNINGS}")
target_include_directories(kairn PRIVATE ${TP}/miniaudio ${TP}/steamaudio/include)

target_link_libraries(kairn PRIVATE
  SDL3::SDL3-static
  flecs::flecs_static
  Luau.Compiler Luau.VM
  meshoptimizer fastgltf::fastgltf ufbx Jolt imgui recast RmlUi::Core enet)

if(APPLE)
  set_target_properties(kairn PROPERTIES BUILD_RPATH "${TP}/steamaudio/lib/osx")
  target_link_libraries(kairn PRIVATE ${TP}/steamaudio/lib/osx/libphonon.dylib
    "-framework CoreAudio" "-framework AudioToolbox" "-framework CoreFoundation"
    "-framework Metal" "-framework MetalFX" "-framework QuartzCore" "-framework Foundation")
elseif(WIN32)
  # Steam Audio's import library; phonon.dll is copied next to kairn.exe.
  target_link_libraries(kairn PRIVATE ${TP}/steamaudio/lib/windows-x64/phonon.lib)
  add_custom_command(TARGET kairn POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
    ${TP}/steamaudio/lib/windows-x64/phonon.dll $<TARGET_FILE_DIR:kairn>)
  # Direct3D 12. Shaders are compiled to DXIL at run time by DXC: dxcompiler.dll and dxil.dll (which signs the DXIL)
  # come from the Windows SDK and are copied next to kairn.exe.
  target_link_libraries(kairn PRIVATE d3d12 dxgi dxguid)
  set(_kairn_sdk_bin "$ENV{WindowsSdkVerBinPath}")
  if(_kairn_sdk_bin AND EXISTS "${_kairn_sdk_bin}/x64/dxcompiler.dll")
    set(KAIRN_DXC_DIR "${_kairn_sdk_bin}/x64")
  else()
    file(GLOB _kairn_dxc "$ENV{ProgramFiles\(x86\)}/Windows Kits/10/bin/10.*/x64/dxcompiler.dll")
    list(SORT _kairn_dxc COMPARE NATURAL)
    list(POP_BACK _kairn_dxc _kairn_dxc_newest)
    if(NOT _kairn_dxc_newest)
      message(FATAL_ERROR "dxcompiler.dll not found in the Windows SDK (hint: install the Windows 10/11 SDK with "
                          "Visual Studio, or configure from a Developer Command Prompt)")
    endif()
    get_filename_component(KAIRN_DXC_DIR "${_kairn_dxc_newest}" DIRECTORY)
  endif()
  message(STATUS "DXC from ${KAIRN_DXC_DIR}")
  add_custom_command(TARGET kairn POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${KAIRN_DXC_DIR}/dxcompiler.dll" "${KAIRN_DXC_DIR}/dxil.dll" $<TARGET_FILE_DIR:kairn>)
endif()
