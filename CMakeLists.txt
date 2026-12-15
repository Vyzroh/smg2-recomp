cmake_minimum_required(VERSION 3.20)
# Single source of truth for the release version: the top-level VERSION file.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" SMG2_VERSION LIMIT_COUNT 1)
string(STRIP "${SMG2_VERSION}" SMG2_VERSION)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION")
project(SMG2Recomp VERSION ${SMG2_VERSION} LANGUAGES C CXX)

# Keep all binaries (SMG2Recomp, SMG2RecompRunner, SMG2RecompPrepare,
# moderngekko-port, dolrecomp) and Sys/ together in the top of the build dir.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
# DolRecomp unconditionally registers tests with $<SHELL_PATH:${CMAKE_CURRENT_SOURCE_DIR}/...>,
# which fails in CMake if the checkout directory path contains commas (e.g. "(En,Fr,Es)").
# Since BUILD_TESTING is OFF, suppress subproject add_test() calls cleanly without touching submodules.
if(NOT BUILD_TESTING)
  function(add_test)
  endfunction()
endif()
set(ENABLE_AUTOUPDATE OFF CACHE BOOL "" FORCE)
set(MODERNGEKKO_ENABLE_DOLPHIN_RUNTIME ON CACHE BOOL "" FORCE)
set(MODERNGEKKO_FRONTEND_NAME "Super Mario Galaxy 2 Recompiled" CACHE STRING "")
set(MODERNGEKKO_LAUNCHER_OUTPUT_NAME "SMG2Recomp" CACHE STRING "")
set(MODERNGEKKO_RUNNER_OUTPUT_NAME "SMG2RecompRunner" CACHE STRING "")
set(MODERNGEKKO_USER_DIRECTORY_NAME "SMG2Recomp" CACHE STRING "")
set(MODERNGEKKO_DEFAULT_WINDOW_TITLE "Super Mario Galaxy 2" CACHE STRING "")
set(MODERNGEKKO_REQUIRED_DISC_ID "" CACHE STRING "" FORCE)
set(MODERNGEKKO_PORTABLE_DEFAULT_GAME ON CACHE BOOL "")
set(MODERNGEKKO_GAMECUBE_CONTROLLERS OFF CACHE BOOL "" FORCE)
if(NOT MODERNGEKKO_GAME_SETTINGS_OVERRIDE)
  set(MODERNGEKKO_GAME_SETTINGS_OVERRIDE
      "${CMAKE_CURRENT_SOURCE_DIR}/config/GameSettings/SB4E01.ini"
      CACHE FILEPATH "")
endif()

# Release builds carry no PowerPC JIT or interpreter: every game instruction runs
# as recompiled native code, and code the module lacks stops the game with a
# report instead of being emulated. Configure with -DRECOMPCORE_NATIVE_ONLY=OFF
# to get the emulating core back for measuring a new disc or module.
set(RECOMPCORE_NATIVE_ONLY ON CACHE BOOL "Build the CPU core without the PowerPC JIT or interpreter")

add_subdirectory(lib/ModernGekko)

# Recomp Achievements SDK (no-op outside RecompLauncher; zero external accounts).
set(RL_ACH_TESTS OFF CACHE BOOL "" FORCE)
set(RL_ACH_SAMPLES OFF CACHE BOOL "" FORCE)
set(RL_ACH_RETROACHIEVEMENTS OFF CACHE BOOL "" FORCE)
add_subdirectory(lib/RecompAchievements/sdk)

# Move upstream moderngekko-run out of the root build dir so our SMG2-specific
# runner (with Wii Remote + Nunchuk presets, Co-Star Luma, Online Netplay, and
# Wii Recomp Achievements) owns SMG2RecompRunner.
set_target_properties(moderngekko-run PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/upstream")

if(TARGET SDL3::SDL3)
  set(_smg2_sdl_target SDL3::SDL3)
elseif(TARGET SDL3::SDL3-static)
  set(_smg2_sdl_target SDL3::SDL3-static)
elseif(TARGET SDL3-static)
  set(_smg2_sdl_target SDL3-static)
else()
  set(_smg2_sdl_target "")
endif()

# Super Mario Galaxy 2 native runner.
add_executable(smg2-runner
  tools/smg2_run.cpp
  tools/smg2_netplay.cpp
  lib/ModernGekko/tools/netplay_compatibility.cpp
  lib/ModernGekko/tools/frontend_config.cpp
  lib/ModernGekko/tools/dol_patch.cpp
  lib/ModernGekko/vendor/dolphin/Externals/imgui/imgui/backends/imgui_impl_sdl3.cpp
  lib/ModernGekko/vendor/dolphin/Externals/imgui/imgui/backends/imgui_impl_sdlrenderer3.cpp)
set_target_properties(smg2-runner PROPERTIES
  OUTPUT_NAME "${MODERNGEKKO_RUNNER_OUTPUT_NAME}"
  CXX_STANDARD 23
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF)
target_include_directories(smg2-runner PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/tools"
  "${CMAKE_CURRENT_SOURCE_DIR}/lib/ModernGekko/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/lib/ModernGekko/tools"
  "${CMAKE_CURRENT_SOURCE_DIR}/lib/ModernGekko/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/lib/ModernGekko/vendor/dolphin/Source/Core"
  "${CMAKE_CURRENT_SOURCE_DIR}/lib/ModernGekko/vendor/dolphin/GXRuntime/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/lib/ModernGekko/vendor/dolphin/Externals/imgui/imgui/backends")
target_compile_definitions(smg2-runner PRIVATE
  MODERNGEKKO_RUNNER_NAME="${MODERNGEKKO_RUNNER_OUTPUT_NAME}"
  MODERNGEKKO_USER_DIRECTORY_NAME="${MODERNGEKKO_USER_DIRECTORY_NAME}"
  MODERNGEKKO_DEFAULT_WINDOW_TITLE="${MODERNGEKKO_DEFAULT_WINDOW_TITLE}"
  MODERNGEKKO_PORTABLE_DEFAULT_GAME=1
  SMG2_VERSION="${SMG2_VERSION}")
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
  target_compile_definitions(smg2-runner PRIVATE _ARCH_64=1)
else()
  target_compile_definitions(smg2-runner PRIVATE _ARCH_32=1)
endif()
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x64|x86_64|amd64|AMD64")
  target_compile_definitions(smg2-runner PRIVATE _M_X86_64=1)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64|ARM64")
  target_compile_definitions(smg2-runner PRIVATE _M_ARM_64=1)
else()
  target_compile_definitions(smg2-runner PRIVATE _M_GENERIC=1)
endif()
target_link_libraries(smg2-runner PRIVATE
  ModernGekko::Runtime core uicommon imgui rl_achievements ${_smg2_sdl_target})
if(WIN32)
  target_compile_definitions(smg2-runner PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
  if(MSVC)
    target_compile_options(smg2-runner PRIVATE /Zc:preprocessor)
  endif()
endif()
if(UNIX AND NOT APPLE)
  set_target_properties(smg2-runner PROPERTIES INSTALL_RPATH "$ORIGIN/lib")
endif()
add_custom_command(TARGET smg2-runner POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_directory
          "${CMAKE_CURRENT_SOURCE_DIR}/lib/ModernGekko/vendor/dolphin/Data/Sys"
          "$<TARGET_FILE_DIR:smg2-runner>/Sys"
  COMMAND ${CMAKE_COMMAND} -E copy_directory
          "${CMAKE_CURRENT_SOURCE_DIR}/config/GameSettings"
          "$<TARGET_FILE_DIR:smg2-runner>/Sys/GameSettings")

# Headless setup/extraction helper for RecompLauncher (supports Wii ISO/RVZ/WBFS/GCZ/WIA
# and extracted folders, writes strictly under {data}, emits progress lines).
add_executable(smg2-prepare tools/smg2_prepare.cpp)
set_target_properties(smg2-prepare PROPERTIES
  OUTPUT_NAME "SMG2RecompPrepare"
  CXX_STANDARD 23
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF)
target_include_directories(smg2-prepare PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/tools"
  "${CMAKE_CURRENT_SOURCE_DIR}/lib/ModernGekko/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/lib/ModernGekko/vendor/dolphin/Source/Core")
if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.24)
  target_link_libraries(smg2-prepare PRIVATE
    "$<LINK_LIBRARY:WHOLE_ARCHIVE,moderngekko>"
    discio core uicommon ${_smg2_sdl_target})
elseif((UNIX AND NOT APPLE) OR MINGW)
  target_link_libraries(smg2-prepare PRIVATE
    "-Wl,--whole-archive" moderngekko "-Wl,--no-whole-archive"
    discio core uicommon ${_smg2_sdl_target})
else()
  target_link_libraries(smg2-prepare PRIVATE
    ModernGekko::Runtime discio core uicommon ${_smg2_sdl_target})
endif()
if(WIN32)
  target_compile_definitions(smg2-prepare PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
  if(MSVC)
    target_compile_options(smg2-prepare PRIVATE /Zc:preprocessor)
  endif()
endif()
if(UNIX AND NOT APPLE)
  set_target_properties(smg2-prepare PROPERTIES INSTALL_RPATH "$ORIGIN/lib")
endif()
