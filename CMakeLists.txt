cmake_minimum_required(VERSION 3.28)
project(Kairn VERSION 0.1.0 LANGUAGES C CXX OBJCXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_OBJCXX_STANDARD 20)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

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
target_compile_definitions(enet PRIVATE HAS_SOCKLEN_T=1 HAS_FCNTL=1 HAS_POLL=1 HAS_MSGHDR_FLAGS=1
                           HAS_GETADDRINFO=1 HAS_GETNAMEINFO=1 HAS_INET_PTON=1 HAS_INET_NTOP=1)
target_compile_options(enet PRIVATE -w)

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
file(GLOB_RECURSE KAIRN_SOURCES CONFIGURE_DEPENDS
  engine/*.cpp engine/*.h engine/*.mm)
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
  KAIRN_SLANGC="${TP}/slang/bin/slangc")

target_compile_options(kairn PRIVATE -Wall -Wno-unused-parameter -Wno-missing-field-initializers)

# miniaudio (header + one implementation file, engine/audio/miniaudio_impl.cpp) and Steam Audio (prebuilt). Only
# engine/audio uses them.
set_source_files_properties(${CMAKE_SOURCE_DIR}/engine/audio/miniaudio_impl.cpp PROPERTIES COMPILE_OPTIONS "-w")
target_include_directories(kairn PRIVATE ${TP}/miniaudio ${TP}/steamaudio/include)
set(STEAMAUDIO_LIB ${TP}/steamaudio/lib/osx/libphonon.dylib)
set_target_properties(kairn PROPERTIES BUILD_RPATH "${TP}/steamaudio/lib/osx")

target_link_libraries(kairn PRIVATE
  SDL3::SDL3-static
  flecs::flecs_static
  Luau.Compiler Luau.VM
  meshoptimizer fastgltf::fastgltf ufbx Jolt imgui recast RmlUi::Core enet
  ${STEAMAUDIO_LIB} "-framework CoreAudio" "-framework AudioToolbox" "-framework CoreFoundation"
  "-framework Metal" "-framework MetalFX" "-framework QuartzCore" "-framework Foundation")
