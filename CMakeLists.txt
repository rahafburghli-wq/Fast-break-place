cmake_minimum_required(VERSION 3.22)
project(fast_break_place LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(MOD_ID "fast_break_place" CACHE STRING "LeviLauncher package directory")
set(MOD_NAME "Fast Break + Fast Place" CACHE STRING "Mod display name")
set(MOD_AUTHOR "rahafburghli-wq" CACHE STRING "Mod author")
set(MOD_VERSION "1.0.0" CACHE STRING "Mod version")
set(MOD_LIBRARY_NAME "fast_break_place" CACHE STRING "Native library name")
# LeviLauncher supports wildcard version prefixes; this matches 1.26.70.03 and 1.26.70.3.
set(MOD_MINECRAFT_VERSIONS "[\"1.26.70.*\"]" CACHE STRING "Supported Minecraft versions")
set(MOD_ICON "" CACHE STRING "Optional package icon")

include(FetchContent)
FetchContent_Declare(
    preloader_android
    GIT_REPOSITORY https://github.com/LiteLDev/preloader-android.git
    GIT_TAG 0.2.2
    SOURCE_SUBDIR cmake/preloader-sdk
)
FetchContent_MakeAvailable(preloader_android)

FetchContent_GetProperties(preloader_android)
set(LEVI_PRELOADER_INCLUDE_DIR "${preloader_android_SOURCE_DIR}/include")

if(NOT ANDROID)
    message(STATUS "Configure with the Android NDK toolchain to build the .levipack.")
    return()
endif()

if(NOT CMAKE_ANDROID_ARCH_ABI STREQUAL "arm64-v8a")
    message(FATAL_ERROR "This project is locked to Android ARM64 (arm64-v8a).")
endif()

if(NOT TARGET preloader)
    add_subdirectory("${preloader_android_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/_preloader_android")
endif()

add_library(${MOD_LIBRARY_NAME} SHARED
    src/main.cpp
    src/FastActions.cpp
)
target_include_directories(${MOD_LIBRARY_NAME} PRIVATE
    src
    "${LEVI_PRELOADER_INCLUDE_DIR}"
)
target_compile_options(${MOD_LIBRARY_NAME} PRIVATE
    -fvisibility=hidden
    -fvisibility-inlines-hidden
    -Wall
    -Wextra
    -Wpedantic
)
target_link_options(${MOD_LIBRARY_NAME} PRIVATE
    "-Wl,-z,max-page-size=16384"
)
find_library(log-lib log REQUIRED)
find_library(dl-lib dl REQUIRED)
target_link_libraries(${MOD_LIBRARY_NAME} PRIVATE preloader ${log-lib} ${dl-lib})

configure_file("${CMAKE_CURRENT_SOURCE_DIR}/manifest.json.in"
               "${CMAKE_CURRENT_BINARY_DIR}/manifest.json" @ONLY)

set(LEVI_PACKAGE_ROOT "${CMAKE_CURRENT_BINARY_DIR}/package")
set(LEVI_PACKAGE_MOD_DIR "${LEVI_PACKAGE_ROOT}/${MOD_ID}")
set(LEVI_PACKAGE_FILE "${CMAKE_CURRENT_BINARY_DIR}/${MOD_ID}-${MOD_VERSION}-${CMAKE_ANDROID_ARCH_ABI}.levipack")

add_custom_command(TARGET ${MOD_LIBRARY_NAME} POST_BUILD
    COMMAND "${CMAKE_STRIP}" --strip-unneeded "$<TARGET_FILE:${MOD_LIBRARY_NAME}>"
    COMMENT "Stripping native library"
    VERBATIM
)

add_custom_target(levi_package
    COMMAND "${CMAKE_COMMAND}" -E rm -rf "${LEVI_PACKAGE_ROOT}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${LEVI_PACKAGE_MOD_DIR}"
    COMMAND "${CMAKE_COMMAND}" -E copy "$<TARGET_FILE:${MOD_LIBRARY_NAME}>" "${LEVI_PACKAGE_MOD_DIR}/lib${MOD_LIBRARY_NAME}.so"
    COMMAND "${CMAKE_COMMAND}" -E copy "${CMAKE_CURRENT_BINARY_DIR}/manifest.json" "${LEVI_PACKAGE_MOD_DIR}/manifest.json"
    # The launcher lists config/*.json files as editable configs. Keep the schema
    # beside a root-level config.json so only the actual hotkey setting is listed.
    COMMAND "${CMAKE_COMMAND}" -E copy "${CMAKE_CURRENT_SOURCE_DIR}/config/config.json" "${LEVI_PACKAGE_MOD_DIR}/config.json"
    COMMAND "${CMAKE_COMMAND}" -E copy "${CMAKE_CURRENT_SOURCE_DIR}/config/config.schema.json" "${LEVI_PACKAGE_MOD_DIR}/config.schema.json"
    COMMAND "${CMAKE_COMMAND}" -E chdir "${LEVI_PACKAGE_ROOT}" "${CMAKE_COMMAND}" -E tar "cf" "${LEVI_PACKAGE_FILE}" --format=zip "${MOD_ID}"
    WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
    DEPENDS ${MOD_LIBRARY_NAME}
    COMMENT "Packaging ${MOD_ID} for LeviLauncher"
    VERBATIM
)
