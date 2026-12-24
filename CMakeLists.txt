cmake_minimum_required(VERSION 3.24)
project(network_fixes LANGUAGES C CXX)

# Needs the SWML repo: cmake -B build -A x64 -DSWML_SDK_DIR=path/to/swml/sdk -DSWML_GAME_DATA_DIR=path/to/generated/headers
set(SWML_SDK_DIR "" CACHE PATH "SWML SDK folder (the one with SwmlMod.cmake)")
if(NOT EXISTS "${SWML_SDK_DIR}/SwmlMod.cmake")
  message(FATAL_ERROR "Set SWML_SDK_DIR to the SWML SDK folder")
endif()
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_subdirectory("${SWML_SDK_DIR}" swml_sdk)

include(FetchContent)
set(LIBDEFLATE_BUILD_SHARED_LIB OFF CACHE BOOL "" FORCE)
set(LIBDEFLATE_BUILD_GZIP OFF CACHE BOOL "" FORCE)
set(LIBDEFLATE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(libdeflate GIT_REPOSITORY https://github.com/ebiggers/libdeflate.git GIT_TAG v1.24)
FetchContent_MakeAvailable(libdeflate)

swml_add_mod(network_fixes SOURCES
  src/setup.cpp
  src/steamnet.cpp
  src/fast_world.cpp
  src/netpath.cpp
  src/playout.cpp
  src/loop_spin.cpp
  src/vehicle_arrival.cpp
  src/ride_through.cpp
  src/redundancy.cpp
  src/forecast_measure.cpp
  src/pacing.cpp
  src/audit.cpp
  src/remote_push.cpp
  src/host_watch.cpp
  src/version_check.cpp
  src/map_catchup.cpp
  src/mp_watch.cpp
  src/catchup_banner.cpp
  src/join_status.cpp
  src/join_cancel.cpp
  src/list_refresh.cpp
  src/fast_ticket.cpp
  src/no_window_menu.cpp
  src/correction_rate.cpp
  src/own_echo.cpp
  src/local_first.cpp
  src/tick_bytes.cpp
  src/object_push.cpp
  src/conn_rows.cpp
  src/sim_priority.cpp
  src/lightweight_client.cpp
  src/env_sync.cpp
  src/editor_background.cpp
  src/touch_census.cpp
  src/aim_trace.cpp
  src/logic_trace.cpp
  src/ghost_chunks.cpp
  src/addon_api.cpp
  src/server_timer.cpp
  src/host_guard.cpp
  src/read_limits.cpp
  src/stream_delay.cpp
  src/pose_first.cpp
  src/mod_cache.cpp
  src/join_snapshot.cpp
  src/vehicle_state.cpp
)
target_include_directories(network_fixes PRIVATE src)
target_compile_definitions(network_fixes PRIVATE SWML_NET_FIXES=1 SWML_NET_DIAG=0)
target_link_libraries(network_fixes PRIVATE libdeflate_static)
