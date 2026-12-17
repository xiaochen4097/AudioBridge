cmake_minimum_required(VERSION 3.21)

project(AudioBridge
    VERSION 1.0.0
    DESCRIPTION "Native Adobe MediaCore (Premiere Pro / After Effects) Audio Importer"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "AudioBridge currently targets Windows x64.")
endif()

# ---------------------------------------------------------------------------
# Locate FFmpeg (include/, lib/, bin/)
# ---------------------------------------------------------------------------
set(FFMPEG_ROOT "" CACHE PATH "Path to FFmpeg LGPL shared dev directory (contains include/, lib/, bin/)")
if(NOT FFMPEG_ROOT AND DEFINED ENV{FFMPEG_ROOT})
    set(FFMPEG_ROOT "$ENV{FFMPEG_ROOT}")
endif()
if(NOT FFMPEG_ROOT AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffmpeg/include/libavformat/avformat.h")
    set(FFMPEG_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffmpeg")
endif()

find_path(FFMPEG_INCLUDE_DIR
    NAMES libavformat/avformat.h
    HINTS "${FFMPEG_ROOT}/include"
)
find_library(FFMPEG_AVFORMAT_LIB NAMES avformat HINTS "${FFMPEG_ROOT}/lib")
find_library(FFMPEG_AVCODEC_LIB  NAMES avcodec  HINTS "${FFMPEG_ROOT}/lib")
find_library(FFMPEG_SWRESAMPLE_LIB NAMES swresample HINTS "${FFMPEG_ROOT}/lib")
find_library(FFMPEG_AVUTIL_LIB   NAMES avutil   HINTS "${FFMPEG_ROOT}/lib")

if(NOT FFMPEG_INCLUDE_DIR OR NOT FFMPEG_AVFORMAT_LIB OR NOT FFMPEG_AVCODEC_LIB OR NOT FFMPEG_SWRESAMPLE_LIB OR NOT FFMPEG_AVUTIL_LIB)
    message(FATAL_ERROR
        "FFmpeg development libraries not found!\n"
        "Run: powershell -ExecutionPolicy Bypass -File scripts/setup_ffmpeg.ps1\n"
        "Or pass -DFFMPEG_ROOT=<path-to-ffmpeg-shared-dev>")
endif()

# Auto-detect exact FFmpeg runtime DLL filenames in FFMPEG_ROOT/bin
set(FFMPEG_BIN_DIR "${FFMPEG_ROOT}/bin")
function(find_ffmpeg_dll OUT_NAME OUT_PATH PATTERN)
    file(GLOB _matches "${FFMPEG_BIN_DIR}/${PATTERN}")
    list(LENGTH _matches _len)
    if(_len EQUAL 0)
        message(FATAL_ERROR "Expected FFmpeg DLL matching '${PATTERN}' in ${FFMPEG_BIN_DIR}")
    endif()
    list(GET _matches 0 _first)
    get_filename_component(_fname "${_first}" NAME)
    set(${OUT_NAME} "${_fname}" PARENT_SCOPE)
    set(${OUT_PATH} "${_first}" PARENT_SCOPE)
endfunction()

find_ffmpeg_dll(AVUTIL_DLL_NAME     AVUTIL_DLL_PATH     "avutil-*.dll")
find_ffmpeg_dll(SWRESAMPLE_DLL_NAME SWRESAMPLE_DLL_PATH "swresample-*.dll")
find_ffmpeg_dll(AVCODEC_DLL_NAME    AVCODEC_DLL_PATH    "avcodec-*.dll")
find_ffmpeg_dll(AVFORMAT_DLL_NAME   AVFORMAT_DLL_PATH   "avformat-*.dll")

message(STATUS "[AudioBridge] FFmpeg include : ${FFMPEG_INCLUDE_DIR}")
message(STATUS "[AudioBridge] FFmpeg DLLs    : ${AVUTIL_DLL_NAME}, ${SWRESAMPLE_DLL_NAME}, ${AVCODEC_DLL_NAME}, ${AVFORMAT_DLL_NAME}")

# BtbN FFmpeg builds ship MinGW dlltool-generated .lib files, for which MSVC link.exe
# silently ignores /DELAYLOAD. When the matching .def files are present alongside the libs,
# regenerate genuine MSVC short-format import libraries via lib.exe so /DELAYLOAD works 100%.
if(MSVC)
    find_program(MSVC_LIB_EXE NAMES lib.exe)
    set(FFMPEG_MSVC_LIB_DIR "${CMAKE_BINARY_DIR}/ffmpeg_msvc_libs")
    file(MAKE_DIRECTORY "${FFMPEG_MSVC_LIB_DIR}")

    function(ensure_msvc_import_lib VAR_NAME DLL_NAME LIB_BASENAME)
        string(REGEX REPLACE "\\.dll$" ".def" _def_name "${DLL_NAME}")
        set(_def_path "${FFMPEG_ROOT}/lib/${_def_name}")
        if(MSVC_LIB_EXE AND EXISTS "${_def_path}")
            set(_out_lib "${FFMPEG_MSVC_LIB_DIR}/${LIB_BASENAME}.lib")
            if(NOT EXISTS "${_out_lib}" OR "${_def_path}" IS_NEWER_THAN "${_out_lib}")
                execute_process(
                    COMMAND "${MSVC_LIB_EXE}" /nologo /machine:x64 "/name:${DLL_NAME}" "/def:${_def_path}" "/out:${_out_lib}"
                    RESULT_VARIABLE _lib_res
                    OUTPUT_QUIET
                )
                if(NOT _lib_res EQUAL 0)
                    message(FATAL_ERROR "lib.exe failed to generate MSVC import lib for ${DLL_NAME}")
                endif()
            endif()
            set(${VAR_NAME} "${_out_lib}" PARENT_SCOPE)
        endif()
    endfunction()

    ensure_msvc_import_lib(FFMPEG_AVUTIL_LIB     "${AVUTIL_DLL_NAME}"     "avutil")
    ensure_msvc_import_lib(FFMPEG_SWRESAMPLE_LIB "${SWRESAMPLE_DLL_NAME}" "swresample")
    ensure_msvc_import_lib(FFMPEG_AVCODEC_LIB    "${AVCODEC_DLL_NAME}"    "avcodec")
    ensure_msvc_import_lib(FFMPEG_AVFORMAT_LIB   "${AVFORMAT_DLL_NAME}"   "avformat")
endif()

# ---------------------------------------------------------------------------
# AudioCore static library (pure C++20 + FFmpeg, zero Adobe SDK dependency)
# ---------------------------------------------------------------------------
add_library(AudioCore STATIC
    src/core/FormatRegistry.h
    src/core/FormatRegistry.cpp
    src/core/WinHandleIO.h
    src/core/WinHandleIO.cpp
    src/core/MetadataExtractor.h
    src/core/MetadataExtractor.cpp
    src/core/AudioDecoder.h
    src/core/AudioDecoder.cpp
)

target_include_directories(AudioCore
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
    SYSTEM PRIVATE
        "${FFMPEG_INCLUDE_DIR}"
)

target_link_libraries(AudioCore
    PUBLIC
        "${FFMPEG_AVFORMAT_LIB}"
        "${FFMPEG_AVCODEC_LIB}"
        "${FFMPEG_SWRESAMPLE_LIB}"
        "${FFMPEG_AVUTIL_LIB}"
)

target_compile_definitions(AudioCore
    PRIVATE
        NOMINMAX
        UNICODE
        _UNICODE
        _CRT_SECURE_NO_WARNINGS
)

if(MSVC)
    target_compile_options(AudioCore PRIVATE /W4 /utf-8 /EHsc)
endif()

# ---------------------------------------------------------------------------
# Unit & Integration Tests (AudioCoreTests)
# ---------------------------------------------------------------------------
option(AUDIOBRIDGE_BUILD_TESTS "Build AudioCore unit/integration tests" ON)
if(AUDIOBRIDGE_BUILD_TESTS)
    enable_testing()
    add_executable(AudioCoreTests
        tests/AudioCoreTests.cpp
    )
    target_link_libraries(AudioCoreTests PRIVATE AudioCore)
    target_compile_definitions(AudioCoreTests PRIVATE NOMINMAX UNICODE _UNICODE)
    if(MSVC)
        target_compile_options(AudioCoreTests PRIVATE /W4 /utf-8 /EHsc)
    endif()

    # Copy FFmpeg runtime DLLs next to test executable
    foreach(_dll IN ITEMS "${AVUTIL_DLL_PATH}" "${SWRESAMPLE_DLL_PATH}" "${AVCODEC_DLL_PATH}" "${AVFORMAT_DLL_PATH}")
        add_custom_command(TARGET AudioCoreTests POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_dll}" "$<TARGET_FILE_DIR:AudioCoreTests>"
        )
    endforeach()

    add_test(NAME AudioCoreTests COMMAND AudioCoreTests)
endif()

# ---------------------------------------------------------------------------
# Locate Adobe Premiere Pro C++ SDK (optional until user downloads official SDK)
# ---------------------------------------------------------------------------
set(PREMIERE_SDK_ROOT "" CACHE PATH "Path to official Adobe Premiere Pro C++ SDK root (contains Examples/Headers/PrSDKImport.h)")
if(NOT PREMIERE_SDK_ROOT AND DEFINED ENV{PREMIERE_SDK_ROOT})
    set(PREMIERE_SDK_ROOT "$ENV{PREMIERE_SDK_ROOT}")
endif()
if(NOT PREMIERE_SDK_ROOT AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/PremiereSDK")
    set(PREMIERE_SDK_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/PremiereSDK")
endif()
if(NOT PREMIERE_SDK_ROOT)
    file(GLOB _auto_sdk_dirs LIST_DIRECTORIES true "${CMAKE_CURRENT_SOURCE_DIR}/third_party/*Premiere*SDK*")
    foreach(_cand IN LISTS _auto_sdk_dirs)
        if(IS_DIRECTORY "${_cand}")
            set(PREMIERE_SDK_ROOT "${_cand}")
            break()
        endif()
    endforeach()
endif()

set(PREMIERE_SDK_INCLUDE_DIR "")
if(PREMIERE_SDK_ROOT)
    # Check standard SDK layouts (including nested extracted folders)
    file(GLOB_RECURSE _sdk_candidates
        "${PREMIERE_SDK_ROOT}/PrSDKImport.h"
        "${PREMIERE_SDK_ROOT}/**/PrSDKImport.h"
    )
    list(LENGTH _sdk_candidates _sdk_count)
    if(_sdk_count GREATER 0)
        list(GET _sdk_candidates 0 _first_hdr)
        get_filename_component(PREMIERE_SDK_INCLUDE_DIR "${_first_hdr}" DIRECTORY)
    endif()
endif()

# ---------------------------------------------------------------------------
# Native Adobe MediaCore Plugin Target: AudioBridge.prm
# ---------------------------------------------------------------------------
if(PREMIERE_SDK_INCLUDE_DIR)
    message(STATUS "[AudioBridge] Premiere Pro SDK headers: ${PREMIERE_SDK_INCLUDE_DIR}")

    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/src/plugin/FfmpegDllNames.h.in"
        "${CMAKE_CURRENT_BINARY_DIR}/generated/FfmpegDllNames.h"
        @ONLY
    )

    add_library(AudioBridge SHARED
        src/plugin/DllLoader.h
        src/plugin/DllLoader.cpp
        src/plugin/PremiereImporter.h
        src/plugin/PremiereImporter.cpp
        src/plugin/PremiereImporter.rc
        src/plugin/PremiereImporter.def
    )

    set_target_properties(AudioBridge PROPERTIES
        OUTPUT_NAME "AudioBridge"
        SUFFIX ".prm"
        PREFIX ""
    )

    target_include_directories(AudioBridge
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${CMAKE_CURRENT_BINARY_DIR}/generated"
            "${PREMIERE_SDK_INCLUDE_DIR}"
    )

    target_link_libraries(AudioBridge
        PRIVATE
            AudioCore
            delayimp.lib
    )

    target_compile_definitions(AudioBridge
        PRIVATE
            PRWIN_ENV=1
            MSWindows=1
            UNICODE
            _UNICODE
            _CRT_SECURE_NO_WARNINGS
    )

    if(MSVC)
        target_compile_options(AudioBridge PRIVATE /W4 /utf-8 /EHsc)
        target_link_options(AudioBridge PRIVATE
            "/DELAYLOAD:${AVUTIL_DLL_NAME}"
            "/DELAYLOAD:${SWRESAMPLE_DLL_NAME}"
            "/DELAYLOAD:${AVCODEC_DLL_NAME}"
            "/DELAYLOAD:${AVFORMAT_DLL_NAME}"
        )
    endif()

    # Stage clean distributable bundle in <build>/dist/AudioBridge/
    set(AUDIOBRIDGE_DIST_DIR "${CMAKE_BINARY_DIR}/dist/AudioBridge")
    add_custom_command(TARGET AudioBridge POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${AUDIOBRIDGE_DIST_DIR}/ffmpeg"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:AudioBridge>" "${AUDIOBRIDGE_DIST_DIR}/"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${AVUTIL_DLL_PATH}"     "${AUDIOBRIDGE_DIST_DIR}/ffmpeg/"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${SWRESAMPLE_DLL_PATH}" "${AUDIOBRIDGE_DIST_DIR}/ffmpeg/"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${AVCODEC_DLL_PATH}"    "${AUDIOBRIDGE_DIST_DIR}/ffmpeg/"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${AVFORMAT_DLL_PATH}"   "${AUDIOBRIDGE_DIST_DIR}/ffmpeg/"
        COMMENT "Staging AudioBridge.prm + FFmpeg DLLs into ${AUDIOBRIDGE_DIST_DIR}"
    )

    # Host-simulator integration test that loads the staged AudioBridge.prm via LoadLibraryW
    if(AUDIOBRIDGE_BUILD_TESTS)
        add_executable(PrmHostTests
            tests/PrmHostTests.cpp
        )
        target_include_directories(PrmHostTests PRIVATE "${PREMIERE_SDK_INCLUDE_DIR}")
        target_compile_definitions(PrmHostTests PRIVATE PRWIN_ENV=1 MSWindows=1 UNICODE _UNICODE)
        if(MSVC)
            target_compile_options(PrmHostTests PRIVATE /W4 /utf-8 /EHsc)
        endif()
    endif()
else()
    message(WARNING
        "\n=======================================================================\n"
        "[AudioBridge] Adobe Premiere Pro C++ SDK not found.\n"
        "AudioCore and AudioCoreTests WILL be built, but AudioBridge.prm is skipped.\n"
        "To build AudioBridge.prm:\n"
        "  1. Download Premiere Pro C++ SDK from https://developer.adobe.com/console/downloads\n"
        "  2. Extract into: ${CMAKE_CURRENT_SOURCE_DIR}/third_party/PremiereSDK\n"
        "     (or pass -DPREMIERE_SDK_ROOT=<path>)\n"
        "  3. Re-run: powershell -ExecutionPolicy Bypass -File scripts/build.ps1\n"
        "=======================================================================\n"
    )
endif()
