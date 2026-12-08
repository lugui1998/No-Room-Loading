cmake_minimum_required(VERSION 3.25)
project(NoRoomLoading VERSION 0.3.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(ENABLE_SKYRIM_SE ON CACHE BOOL "" FORCE)
set(ENABLE_SKYRIM_AE ON CACHE BOOL "" FORCE)
set(ENABLE_SKYRIM_VR OFF CACHE BOOL "" FORCE)
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SKSE_SUPPORT_XBYAK ON CACHE BOOL "" FORCE)

add_subdirectory(extern/CommonLibSSE-NG EXCLUDE_FROM_ALL)
set(GAMEPLAY_SOURCES
    src/main.cpp
    src/Preload.cpp
    src/Probe.cpp
    src/Cell/LightScene.cpp
    src/Cell/Pristine.cpp
    src/Cell/RemoteCell.cpp)
file(GLOB BRIDGE_SOURCES CONFIGURE_DEPENDS src/Bridge/*.cpp)

function(configure_plugin target)
    target_link_libraries(${target} PRIVATE CommonLibSSE::CommonLibSSE)
    target_compile_definitions(${target} PRIVATE
        PLUGIN_NAME="${PROJECT_NAME}"
        PLUGIN_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
        PLUGIN_VERSION_MINOR=${PROJECT_VERSION_MINOR}
        PLUGIN_VERSION_PATCH=${PROJECT_VERSION_PATCH}
        WIN32_LEAN_AND_MEAN NOMINMAX)
    target_include_directories(${target} PRIVATE src)
    target_precompile_headers(${target} PRIVATE src/PCH.h)
    if(MSVC)
        file(TO_NATIVE_PATH "${CMAKE_SOURCE_DIR}/" SOURCE_ROOT_NATIVE)
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8 /Zi "/d1trimfile:${SOURCE_ROOT_NATIVE}")
        target_link_options(${target} PRIVATE /DEBUG:FULL /OPT:REF /OPT:ICF /PDBALTPATH:${PROJECT_NAME}.pdb)
    endif()
endfunction()

add_library(${PROJECT_NAME} SHARED ${GAMEPLAY_SOURCES})
configure_plugin(${PROJECT_NAME})

add_library(NoRoomLoadingDev SHARED EXCLUDE_FROM_ALL ${GAMEPLAY_SOURCES} ${BRIDGE_SOURCES})
configure_plugin(NoRoomLoadingDev)
target_compile_definitions(NoRoomLoadingDev PRIVATE NO_ROOM_LOADING_DEV)
find_package(nlohmann_json CONFIG REQUIRED)
target_link_libraries(NoRoomLoadingDev PRIVATE nlohmann_json::nlohmann_json ws2_32 windowscodecs)
set_target_properties(NoRoomLoadingDev PROPERTIES
    OUTPUT_NAME "${PROJECT_NAME}"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/dev"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/dev"
    PDB_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/dev")

install(TARGETS ${PROJECT_NAME} RUNTIME DESTINATION SKSE/Plugins)
install(FILES "$<TARGET_PDB_FILE:${PROJECT_NAME}>" DESTINATION SKSE/Plugins OPTIONAL)
install(DIRECTORY package/SKSE/Plugins/ DESTINATION SKSE/Plugins OPTIONAL)
install(TARGETS NoRoomLoadingDev RUNTIME DESTINATION SKSE/Plugins
    COMPONENT development EXCLUDE_FROM_ALL)
install(FILES "$<TARGET_PDB_FILE:NoRoomLoadingDev>" DESTINATION SKSE/Plugins
    COMPONENT development EXCLUDE_FROM_ALL OPTIONAL)
install(DIRECTORY package/SKSE/Plugins/ DESTINATION SKSE/Plugins
    COMPONENT development EXCLUDE_FROM_ALL OPTIONAL)
