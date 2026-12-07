cmake_minimum_required(VERSION 3.25)

project(AzurPlugins LANGUAGES C CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Azur plugins target Windows x64")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# Cabbird rejects plugins linked against the static CRT (unsupported-static-crt).
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

# The Cabbird SDK is header-only; consume it straight from this repository (the parent directory).
set(CABBIRD_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." CACHE PATH "Cabbird source checkout")
if(NOT EXISTS "${CABBIRD_ROOT}/include/cabbird/sdk/cabbird_sdk.h")
    message(FATAL_ERROR "CABBIRD_ROOT does not contain the Cabbird SDK: ${CABBIRD_ROOT}")
endif()

add_library(cabbird_sdk INTERFACE)
add_library(Cabbird::sdk ALIAS cabbird_sdk)
target_include_directories(cabbird_sdk INTERFACE "${CABBIRD_ROOT}/include")
target_compile_definitions(cabbird_sdk INTERFACE
    UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
target_compile_options(cabbird_sdk INTERFACE /utf-8)
include("${CABBIRD_ROOT}/cmake/sdk/CabbirdPlugin.cmake")

include(FetchContent)
FetchContent_Declare(nlohmann_json
    URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
    URL_HASH SHA256=d6c65aca6b1ed68e7a182f4757257b107ae403032760ed6ef121c9d55e81757d)
FetchContent_MakeAvailable(nlohmann_json)

# Kibo-derived Lua modules, embedded byte-exact into the plugins that run them.
file(GLOB AZUR_LUA_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/common/lua/*.lua")
set(AZUR_LUA_HEADER "${CMAKE_BINARY_DIR}/generated/azur/embedded_lua.hpp")
add_custom_command(
    OUTPUT "${AZUR_LUA_HEADER}"
    COMMAND "${CMAKE_COMMAND}" "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/common/lua"
            "-DOUTPUT=${AZUR_LUA_HEADER}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedLua.cmake"
    DEPENDS ${AZUR_LUA_SOURCES} "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedLua.cmake"
    VERBATIM)

# Static game data generated from AzurPromiliaData by tools/gen_*.py and committed under common/data.
file(GLOB AZUR_DATA_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/common/data/*.tsv")
set(AZUR_DATA_HEADER "${CMAKE_BINARY_DIR}/generated/azur/embedded_data.hpp")
add_custom_command(
    OUTPUT "${AZUR_DATA_HEADER}"
    COMMAND "${CMAKE_COMMAND}" "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/common/data" "-DPATTERN=*.tsv"
            "-DNAMESPACE=data_sources" "-DOUTPUT=${AZUR_DATA_HEADER}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedLua.cmake"
    DEPENDS ${AZUR_DATA_SOURCES} "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedLua.cmake"
    VERBATIM)

# Code shared by every Azur plugin (Lua bridge and modules, IL2CPP access, teleport, game data).
add_library(azur_common STATIC
    common/src/kibo_points.cpp
    common/src/lua_bridge.cpp
    common/src/lua_modules.cpp
    common/src/managed.cpp
    common/src/teleport.cpp
    "${AZUR_LUA_HEADER}"
    "${AZUR_DATA_HEADER}")
target_include_directories(azur_common PUBLIC common/include "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(azur_common PUBLIC Cabbird::sdk nlohmann_json::nlohmann_json)
target_compile_options(azur_common PRIVATE /W4 /EHsc /permissive- /Zc:threadSafeInit-)

set(AZUR_PACKAGE_ROOT "${CMAKE_BINARY_DIR}/packages")

function(azur_add_plugin target package)
    cabbird_add_plugin(${target}
        SOURCES ${ARGN}
        MANIFEST "plugins/${package}/manifest.json"
        PACKAGE_NAME ${package}
        OUTPUT_DIRECTORY "${AZUR_PACKAGE_ROOT}/${package}")
    target_link_libraries(${target} PRIVATE azur_common)
    # As Cabbird's release packaging: record only the PDB file name, never the build machine path.
    target_link_options(${target} PRIVATE "/PDBALTPATH:$<TARGET_PDB_FILE_NAME:${target}>")
endfunction()

# SS_RouteCapture (SS_路线捕捉): plugins/RouteCapture builds the shared source plugins/Capture/plugin.cpp
# with AZUR_ROUTE_CAPTURE.
azur_add_plugin(azur_route_capture RouteCapture plugins/RouteCapture/plugin.cpp)
# SS_AutoCollect (SS_自动采集): plugins/AutoCollect builds the shared source plugins/Farm/farm.inc
# with AZUR_FARM_COLLECT.
azur_add_plugin(azur_auto_collect AutoCollect plugins/AutoCollect/plugin.cpp)
# SS_Teleport (SS_传送): coordinate / saved point / ground / big-map teleport and radar patrol.
azur_add_plugin(azur_teleport Teleport plugins/Teleport/plugin.cpp)
# SS_Combat (SS_战斗): god mode, stealth, multi-hit, no skill cooldown, kill aura.
azur_add_plugin(azur_combat Combat plugins/Combat/plugin.cpp)
# SS_AutoMill (SS_自动石磨): turns crops into stone mill flours by targets or a black/white list.
azur_add_plugin(azur_auto_mill AutoMill plugins/AutoMill/plugin.cpp)
