cmake_minimum_required(VERSION 3.24)
project(obs-ram-react VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(BUILD_PIPELINE_TESTS "Build standalone test-pipeline executable" ON)

set(PLUGIN_SOURCES
    src/plugin-main.cpp
    src/plugin-support.h
    src/ram-media-buffer.hpp
    src/ram-remuxer.hpp
    src/ram-remuxer.cpp
    src/ram-precomputer.hpp
    src/ram-precomputer.cpp
    src/ram-cookie-helper.hpp
    src/ram-cookie-helper.cpp
    src/ram-downloader.hpp
    src/ram-downloader.cpp
    src/ram-player.hpp
    src/ram-player.cpp
    src/ram-source.hpp
    src/ram-source.cpp
    src/react-manager.hpp
    src/react-manager.cpp
    src/react-dock.hpp
    src/react-dock.cpp
    src/context-bar-patcher.hpp
    src/context-bar-patcher.cpp
)

set(TEST_SOURCES
    tests/test-pipeline.cpp
    src/ram-media-buffer.hpp
    src/ram-remuxer.hpp
    src/ram-remuxer.cpp
    src/ram-precomputer.hpp
    src/ram-precomputer.cpp
    src/ram-cookie-helper.hpp
    src/ram-cookie-helper.cpp
    src/ram-downloader.hpp
    src/ram-downloader.cpp
    src/ram-player.hpp
    src/ram-player.cpp
)

# ==============================================================================
# Platform dependency resolution (Windows / macOS / Linux)
# ==============================================================================
if(WIN32)
    set(DEPS_DIR "${CMAKE_SOURCE_DIR}/.deps" CACHE PATH "Dependencies directory")
    set(OBS_SRC_DIR "${DEPS_DIR}/obs-studio" CACHE PATH "OBS Studio source headers")
    set(OBS_GEN_DIR "${DEPS_DIR}/obs-gen" CACHE PATH "Generated obsconfig.h directory")
    set(OBS_LIB_DIR "${DEPS_DIR}/obs-lib" CACHE PATH "OBS import libraries directory")
    set(OBS_DEPS_DIR "${DEPS_DIR}/obs-deps" CACHE PATH "Prebuilt obs-deps directory")
    set(QT6_DIR "${DEPS_DIR}/qt6" CACHE PATH "Prebuilt Qt6 directory")

    list(PREPEND CMAKE_PREFIX_PATH "${QT6_DIR}" "${OBS_DEPS_DIR}")
    find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets)

    set(PLUGIN_INCLUDE_DIRS
        "${CMAKE_SOURCE_DIR}/src"
        "${OBS_SRC_DIR}/libobs"
        "${OBS_SRC_DIR}/frontend/api"
        "${OBS_GEN_DIR}"
        "${OBS_DEPS_DIR}/include"
    )
    set(TEST_INCLUDE_DIRS
        "${CMAKE_SOURCE_DIR}/src"
        "${OBS_DEPS_DIR}/include"
    )
    set(FFMPEG_LIBS
        "${OBS_DEPS_DIR}/lib/avformat.lib"
        "${OBS_DEPS_DIR}/lib/avcodec.lib"
        "${OBS_DEPS_DIR}/lib/avutil.lib"
        "${OBS_DEPS_DIR}/lib/avfilter.lib"
        "${OBS_DEPS_DIR}/lib/swscale.lib"
        "${OBS_DEPS_DIR}/lib/swresample.lib"
    )
    set(JANSSON_LIB "${OBS_DEPS_DIR}/lib/jansson.lib")
    set(OBS_LIBS
        "${OBS_LIB_DIR}/obs.lib"
        "${OBS_LIB_DIR}/obs-frontend-api.lib"
    )
    set(PLATFORM_LIBS winhttp ws2_32 shell32 ole32)

elseif(APPLE)
    set(DEPS_DIR "${CMAKE_SOURCE_DIR}/.deps" CACHE PATH "Dependencies directory")
    set(OBS_SRC_DIR "${DEPS_DIR}/obs-studio" CACHE PATH "OBS Studio source headers")
    set(OBS_GEN_DIR "${DEPS_DIR}/obs-gen" CACHE PATH "Generated obsconfig.h directory")
    set(OBS_DEPS_DIR "${DEPS_DIR}/obs-deps" CACHE PATH "Prebuilt macOS obs-deps directory")
    set(QT6_DIR "${DEPS_DIR}/qt6" CACHE PATH "Prebuilt macOS Qt6 directory")
    set(OBS_FRAMEWORKS_DIR "${DEPS_DIR}/obs-frameworks" CACHE PATH "Extracted OBS.app Frameworks")

    list(PREPEND CMAKE_PREFIX_PATH "${QT6_DIR}" "${OBS_DEPS_DIR}")
    find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets)

    find_library(AVFORMAT_LIB NAMES avformat PATHS "${OBS_DEPS_DIR}/lib" "${OBS_FRAMEWORKS_DIR}" NO_DEFAULT_PATH)
    find_library(AVCODEC_LIB NAMES avcodec PATHS "${OBS_DEPS_DIR}/lib" "${OBS_FRAMEWORKS_DIR}" NO_DEFAULT_PATH)
    find_library(AVUTIL_LIB NAMES avutil PATHS "${OBS_DEPS_DIR}/lib" "${OBS_FRAMEWORKS_DIR}" NO_DEFAULT_PATH)
    find_library(AVFILTER_LIB NAMES avfilter PATHS "${OBS_DEPS_DIR}/lib" "${OBS_FRAMEWORKS_DIR}" NO_DEFAULT_PATH)
    find_library(SWSCALE_LIB NAMES swscale PATHS "${OBS_DEPS_DIR}/lib" "${OBS_FRAMEWORKS_DIR}" NO_DEFAULT_PATH)
    find_library(SWRESAMPLE_LIB NAMES swresample PATHS "${OBS_DEPS_DIR}/lib" "${OBS_FRAMEWORKS_DIR}" NO_DEFAULT_PATH)
    find_library(JANSSON_LIB NAMES jansson PATHS "${OBS_DEPS_DIR}/lib" "${OBS_FRAMEWORKS_DIR}" NO_DEFAULT_PATH)

    set(PLUGIN_INCLUDE_DIRS
        "${CMAKE_SOURCE_DIR}/src"
        "${OBS_SRC_DIR}/libobs"
        "${OBS_SRC_DIR}/frontend/api"
        "${OBS_GEN_DIR}"
        "${OBS_DEPS_DIR}/include"
    )
    set(TEST_INCLUDE_DIRS
        "${CMAKE_SOURCE_DIR}/src"
        "${OBS_DEPS_DIR}/include"
    )
    set(FFMPEG_LIBS
        "${AVFORMAT_LIB}"
        "${AVCODEC_LIB}"
        "${AVUTIL_LIB}"
        "${AVFILTER_LIB}"
        "${SWSCALE_LIB}"
        "${SWRESAMPLE_LIB}"
    )
    # Resolve OBS symbols cleanly at runtime from OBS.app/Contents/Frameworks/
    set(OBS_LIBS "")
    set(PLATFORM_LIBS "")

else()
    # Linux
    find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets)
    find_package(PkgConfig REQUIRED)
    find_package(Threads REQUIRED)

    pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET
        libavformat
        libavcodec
        libavutil
        libavfilter
        libswscale
        libswresample
    )
    pkg_check_modules(JANSSON REQUIRED IMPORTED_TARGET jansson)

    find_path(OBS_INCLUDE_DIR obs-module.h PATH_SUFFIXES obs)
    find_path(OBS_FRONTEND_INCLUDE_DIR obs-frontend-api.h PATH_SUFFIXES obs)
    find_library(OBS_LIB NAMES obs)
    find_library(OBS_FRONTEND_LIB NAMES obs-frontend-api)

    if(NOT OBS_INCLUDE_DIR OR NOT OBS_LIB)
        message(FATAL_ERROR "libobs development headers/libraries not found. Install libobs-dev.")
    endif()

    set(PLUGIN_INCLUDE_DIRS
        "${CMAKE_SOURCE_DIR}/src"
        "${OBS_INCLUDE_DIR}"
    )
    if(OBS_FRONTEND_INCLUDE_DIR)
        list(APPEND PLUGIN_INCLUDE_DIRS "${OBS_FRONTEND_INCLUDE_DIR}")
    endif()
    set(TEST_INCLUDE_DIRS "${CMAKE_SOURCE_DIR}/src")
    set(FFMPEG_LIBS PkgConfig::FFMPEG)
    set(JANSSON_LIB PkgConfig::JANSSON)
    set(OBS_LIBS "${OBS_LIB}")
    if(OBS_FRONTEND_LIB)
        list(APPEND OBS_LIBS "${OBS_FRONTEND_LIB}")
    endif()
    set(PLATFORM_LIBS Threads::Threads ${CMAKE_DL_LIBS})
endif()

# ==============================================================================
# OBS Plugin Module: obs-ram-react
# ==============================================================================
add_library(obs-ram-react MODULE ${PLUGIN_SOURCES})

set_target_properties(obs-ram-react PROPERTIES
    AUTOMOC ON
    PREFIX ""
    OUTPUT_NAME "obs-ram-react"
)

target_compile_definitions(obs-ram-react PRIVATE OBS_RAM_REACT_PLUGIN)
if(WIN32)
    target_compile_definitions(obs-ram-react PRIVATE NOMINMAX UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
endif()

target_include_directories(obs-ram-react PRIVATE ${PLUGIN_INCLUDE_DIRS})

target_link_libraries(obs-ram-react PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    ${OBS_LIBS}
    ${FFMPEG_LIBS}
    ${JANSSON_LIB}
    ${PLATFORM_LIBS}
)

if(MSVC)
    target_compile_options(obs-ram-react PRIVATE /W3 /MP /utf-8 /Zc:__cplusplus)
else()
    target_compile_options(obs-ram-react PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

if(APPLE)
    configure_file(
        "${CMAKE_SOURCE_DIR}/cmake/macos/Info.plist.in"
        "${CMAKE_BINARY_DIR}/Info.plist"
        @ONLY
    )
    set_target_properties(obs-ram-react PROPERTIES
        BUNDLE TRUE
        BUNDLE_EXTENSION "plugin"
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_BINARY_DIR}/Info.plist"
        BUILD_RPATH "@executable_path/../Frameworks"
        INSTALL_RPATH "@executable_path/../Frameworks"
    )
    # OBS loads libobs & obs-frontend-api inside OBS.app/Contents/Frameworks/
    target_link_options(obs-ram-react PRIVATE
        "-Wl,-undefined,dynamic_lookup"
    )
    add_custom_command(TARGET obs-ram-react POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_BUNDLE_CONTENT_DIR:obs-ram-react>/Resources/locale"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/data/locale/en-US.ini"
            "$<TARGET_BUNDLE_CONTENT_DIR:obs-ram-react>/Resources/locale/en-US.ini"
    )
endif()

# ==============================================================================
# Standalone Pipeline Test Executable
# ==============================================================================
if(BUILD_PIPELINE_TESTS)
    add_executable(test-pipeline ${TEST_SOURCES})

    if(WIN32)
        target_compile_definitions(test-pipeline PRIVATE NOMINMAX UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
    endif()

    target_include_directories(test-pipeline PRIVATE ${TEST_INCLUDE_DIRS})

    target_link_libraries(test-pipeline PRIVATE
        ${FFMPEG_LIBS}
        ${JANSSON_LIB}
        ${PLATFORM_LIBS}
    )

    if(MSVC)
        target_compile_options(test-pipeline PRIVATE /W3 /MP /utf-8)
    else()
        target_compile_options(test-pipeline PRIVATE -Wall -Wextra -Wno-unused-parameter)
    endif()
endif()
