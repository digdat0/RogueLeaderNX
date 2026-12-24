# Import Dawn and SDL, then build Aurora and the Switch platform adapters.
include_guard(GLOBAL)

get_filename_component(_repo "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
# Foxhollow: switch/build-dawn.sh, switch/build-sdl.sh and integrate-deko.py (run by switch/build.sh) fill
# these default paths. Dawn's Null backend keeps the WebGPU objects; switch/deko draws them natively.
set(_dawn_build_default "${_repo}/build-switch-dawn")
set(_aurora_default "${_repo}/build-switch/aurora-deko")
set(MELEE_DAWN_SOURCE "${_repo}/ref/dawn"            CACHE PATH "Patched Dawn source")
set(MELEE_DAWN_BUILD  "${_dawn_build_default}"       CACHE PATH "Switch Dawn build")
set(MELEE_SDL_SOURCE  "${_repo}/ref/SDL-dusklight"   CACHE PATH "Patched SDL3 source")
set(MELEE_SDL_BUILD   "${_repo}/build-switch-sdl"    CACHE PATH "Switch SDL3 build")
set(MELEE_AURORA_SOURCE "${_aurora_default}" CACHE PATH "Aurora source (from melee-pc)")
if(NOT EXISTS "${MELEE_AURORA_SOURCE}/CMakeLists.txt")
  message(FATAL_ERROR "Stage Aurora for deko3d first (builder/integrate-deko.py): ${MELEE_AURORA_SOURCE}")
endif()

foreach(_archive IN ITEMS
    "${MELEE_DAWN_BUILD}/src/dawn/native/libwebgpu_dawn.a"
    "${MELEE_SDL_BUILD}/libSDL3.a")
  if(NOT EXISTS "${_archive}")
    # (The message names Melee-NX's script; in SFA-NX run switch/build-dawn.sh and switch/build-sdl.sh.)
    message(FATAL_ERROR "Build the Switch graphics dependency first (builder/build-graphics.sh): ${_archive}")
  endif()
endforeach()

add_library(dawn::webgpu_dawn STATIC IMPORTED GLOBAL)
set_target_properties(dawn::webgpu_dawn PROPERTIES
  IMPORTED_LOCATION "${MELEE_DAWN_BUILD}/src/dawn/native/libwebgpu_dawn.a"
  INTERFACE_INCLUDE_DIRECTORIES "${MELEE_DAWN_BUILD}/gen/include;${MELEE_DAWN_SOURCE}/include")

add_library(dawn::dawncpp_headers INTERFACE IMPORTED GLOBAL)
set_target_properties(dawn::dawncpp_headers PROPERTIES
  INTERFACE_LINK_LIBRARIES dawn::webgpu_dawn)

foreach(_name flat_hash_map btree)
  add_library(absl::${_name} INTERFACE IMPORTED GLOBAL)
  set_target_properties(absl::${_name} PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${MELEE_DAWN_SOURCE}/third_party/abseil-cpp"
    INTERFACE_LINK_LIBRARIES dawn::webgpu_dawn)
endforeach()

add_library(SDL3::SDL3-static STATIC IMPORTED GLOBAL)
set_target_properties(SDL3::SDL3-static PROPERTIES
  IMPORTED_LOCATION "${MELEE_SDL_BUILD}/libSDL3.a"
  INTERFACE_INCLUDE_DIRECTORIES "${MELEE_SDL_SOURCE}/include")

# RL-NX: no nod adapter. Red Two reads the disc itself (src/common/disc_image.cpp: ISO/GCM/RVZ/WIA),
# so Aurora's DVD and nod providers stay unused (AURORA_ENABLE_DVD OFF below), exactly as on the PC
# build. The Foxhollow nod_shim (gc_disc.c/rvz.c/nod_shim.c) is not part of this port.
set(nod_FOUND FALSE)

set(Dawn_FOUND TRUE)
set(SDL3_FOUND TRUE)
set(AURORA_DAWN_PROVIDER system CACHE STRING "" FORCE)
set(AURORA_SDL3_PROVIDER system CACHE STRING "" FORCE)
set(AURORA_SDL3_LINKAGE  static CACHE STRING "" FORCE)
set(AURORA_NOD_PROVIDER  off CACHE STRING "" FORCE)

# RL-NX: as on Red Two's desktop build, only the renderer and the platform layer are Aurora's. DVD
# (we read the disc), CARD (the runtime owns EXI and the card image) and THP (the game's own movie
# code) are all off; RmlUi stays off as on the desktop build.
set(AURORA_ENABLE_DVD   OFF CACHE BOOL "" FORCE)
set(AURORA_ENABLE_CARD  OFF CACHE BOOL "" FORCE)
set(AURORA_ENABLE_THP   OFF CACHE BOOL "" FORCE)
set(AURORA_ENABLE_RMLUI OFF CACHE BOOL "" FORCE)
set(AURORA_ENABLE_GX    ON  CACHE BOOL "" FORCE)
set(AURORA_PLATFORM_SWITCH ON CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF)
set(TRACY_ENABLE OFF CACHE BOOL "" FORCE)

add_subdirectory("${MELEE_AURORA_SOURCE}" aurora)

# Expose the shared Switch integration headers to Aurora.
target_include_directories(aurora_gx PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../src")
target_include_directories(aurora_core PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../src")
# RL-NX (Stage158): Build Aurora GX and Core at -O3 (was GCC RelWithDebInfo -O2) for Core 0 Hoth 10k+ headroom.
# RL-NX (Stage168): -fno-semantic-interposition lets GCC inline and directly call a file's own non-static functions under
# -fPIC. Safe only while no Aurora function has a second definition in the link (switch/tools/check_duplicates168.py).
target_compile_options(aurora_gx PRIVATE -O3 -fno-semantic-interposition)
target_compile_options(aurora_core PRIVATE -O3 -fno-semantic-interposition)
# RL-NX (Stage173): GCC, or Clang with the exact profile when RL_NX_INSTR_PGO is set
set_target_properties(aurora_gx aurora_core PROPERTIES CXX_COMPILER_LAUNCHER "${CMAKE_CURRENT_LIST_DIR}/clang-aurora-cxx.sh")

# Native renderer: its library, the Aurora definition and the link list (MELEE_GFX_LINK_LIBS).
# RL-NX: optional for the bring-up order. OFF is the "boot headless" milestone: Aurora runs its Dawn
# Null backend with no deko3d present (no picture, everything else alive), which is what the guest
# CPU, memory, audio and disc work is verified against on hardware first. ON is the real renderer.
option(RL_NX_DEKO "Build the native deko3d renderer (switch/deko)" OFF)
if(RL_NX_DEKO)
  include("${CMAKE_CURRENT_LIST_DIR}/Deko3D.cmake")
else()
  message(STATUS "RL-NX: deko3d renderer OFF (headless bring-up build)")
  set(MELEE_GFX_LINK_LIBS "")
endif()

# Strip libdl from Tracy — it doesn't exist on libnx.
if(TARGET TracyClient)
  foreach(_link_property LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
    get_target_property(_tracy_links TracyClient ${_link_property})
    if(_tracy_links)
      list(REMOVE_ITEM _tracy_links dl)
      set_property(TARGET TracyClient PROPERTY ${_link_property} "${_tracy_links}")
    endif()
  endforeach()

  # FetchContent supplies Tracy in the build tree; apply its platform guards there.
  find_program(_melee_patch_exe patch REQUIRED)
  # The nested FetchContent source directory is not exported into this scope.
  set(_melee_tracy_src "${CMAKE_BINARY_DIR}/_deps/tracy-src")
  if(EXISTS "${_melee_tracy_src}/public/common/TracySystem.cpp")
    execute_process(
      COMMAND "${_melee_patch_exe}" -p1 -N --forward -r -
              -i "${CMAKE_CURRENT_LIST_DIR}/../patches/tracy-switch-platform.patch"
      WORKING_DIRECTORY "${_melee_tracy_src}"
      RESULT_VARIABLE _melee_tracy_patch_result
      OUTPUT_VARIABLE _melee_tracy_patch_output
      ERROR_VARIABLE _melee_tracy_patch_output)
    if(NOT _melee_tracy_patch_result EQUAL 0)
      message(WARNING "melee-nx: tracy-switch-platform.patch did not apply cleanly:\n${_melee_tracy_patch_output}")
    endif()
  else()
    message(WARNING "melee-nx: Tracy source not found at ${_melee_tracy_src}; tracy-switch-platform.patch was not applied")
  endif()
endif()

if(TARGET sqlite3)
  # The amalgamation's unix VFS backend includes <sys/mman.h> whenever WAL or
  # mmap I/O is enabled; devkitA64/newlib has no mmap at all.
  # OS_OTHER otherwise selects noop mutexes even when pthreads were explicitly
  # requested. Keep SQLite's real pthread mutex implementation on libnx.
  get_target_property(_sqlite_sources sqlite3 SOURCES)
  list(GET _sqlite_sources 0 _sqlite_source)
  if(EXISTS "${_sqlite_source}")
    file(READ "${_sqlite_source}" _sqlite_content)
    string(FIND "${_sqlite_content}" "#if SQLITE_THREADSAFE && !defined(SQLITE_MUTEX_NOOP) && !defined(SQLITE_MUTEX_PTHREADS)" _sqlite_already)
    if(_sqlite_already EQUAL -1)
      string(REPLACE
        "#if SQLITE_THREADSAFE && !defined(SQLITE_MUTEX_NOOP)"
        "#if SQLITE_THREADSAFE && !defined(SQLITE_MUTEX_NOOP) && !defined(SQLITE_MUTEX_PTHREADS)"
        _sqlite_content "${_sqlite_content}")
      file(WRITE "${_sqlite_source}" "${_sqlite_content}")
    endif()
  endif()
  target_compile_definitions(sqlite3 PRIVATE
    SQLITE_OS_OTHER=1 SQLITE_MUTEX_PTHREADS
    SQLITE_OMIT_WAL SQLITE_MAX_MMAP_SIZE=0
    SQLITE_OMIT_LOAD_EXTENSION SQLITE_TEMP_STORE=3)
  target_sources(sqlite3 PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../src/sqlite_vfs.cpp")
  target_compile_features(sqlite3 PRIVATE cxx_std_17)
endif()
