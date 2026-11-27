cmake_minimum_required(VERSION 3.20)
project(transcriber VERSION 0.1.10 LANGUAGES CXX)

option(TRANSCRIBE_ENABLE_ASIO "Build real-time capture using RtAudio's ASIO backend" OFF)
set(TRANSCRIBE_RTAUDIO_LICENSE_FILE "" CACHE FILEPATH
    "Path to the RtAudio license for ASIO-enabled packages")
option(TRANSCRIBE_ENABLE_ONNX "Build ONNX Runtime model inference support" OFF)
option(TRANSCRIBE_ONNX_ENABLE_CUDA "Enable ONNX Runtime CUDA execution provider selection" OFF)
option(TRANSCRIBE_ONNX_ENABLE_DIRECTML "Enable ONNX Runtime DirectML execution provider selection" OFF)
option(TRANSCRIBE_ONNX_ENABLE_ROCM "Enable ONNX Runtime ROCm execution provider selection" OFF)
option(TRANSCRIBE_ONNX_ENABLE_TENSORRT "Enable ONNX Runtime TensorRT execution provider selection" OFF)
if(TRANSCRIBE_ONNX_ENABLE_TENSORRT AND NOT TRANSCRIBE_ENABLE_ONNX)
    message(FATAL_ERROR "TensorRT execution provider selection requires TRANSCRIBE_ENABLE_ONNX=ON.")
endif()
set(ONNXRUNTIME_ROOT "" CACHE PATH "ONNX Runtime installation root")
set(TRANSCRIBE_DIRECTML_SDK_ROOT "" CACHE PATH
    "Root of the DirectML SDK containing DirectML.h")
option(TRANSCRIBE_ENABLE_FFMPEG "Enable FFmpeg decoding for compressed audio formats" OFF)
option(TRANSCRIBE_ENABLE_VIDEO
    "Enable Windows Media Foundation video capture and recording" OFF)
option(TRANSCRIBE_ENABLE_WEBVIEW2 "Build the WebView2 workstation GUI" OFF)
option(TRANSCRIBE_ENABLE_VEROVIO "Enable offline Verovio engraving in the WebView2 GUI" OFF)
set(TRANSCRIBE_VEROVIO_DIST_DIR "" CACHE PATH
    "Path to the dist directory of the pinned Verovio npm package")
option(TRANSCRIBE_BUILD_TESTS "Build Catch2-based unit tests" OFF)
option(TRANSCRIBE_WARNINGS_AS_ERRORS
    "Treat warnings in production targets as errors" OFF)
option(TRANSCRIBE_ENABLE_SANITIZERS
    "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(TRANSCRIBE_ENABLE_CLANG_TIDY
    "Run clang-tidy static analysis while compiling production targets" OFF)

if(TRANSCRIBE_ENABLE_CLANG_TIDY)
    find_program(TRANSCRIBE_CLANG_TIDY_EXECUTABLE NAMES clang-tidy REQUIRED)
    set(CMAKE_CXX_CLANG_TIDY
        "${TRANSCRIBE_CLANG_TIDY_EXECUTABLE};--checks=clang-analyzer-core.*,clang-analyzer-cplusplus.*,clang-analyzer-deadcode.*;--warnings-as-errors=*")
endif()

if(TRANSCRIBE_ENABLE_SANITIZERS)
    if(MSVC OR NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
        message(FATAL_ERROR
            "TRANSCRIBE_ENABLE_SANITIZERS requires a GCC- or Clang-compatible compiler.")
    endif()
    include(CheckCXXSourceCompiles)
    include(CMakePushCheckState)
    cmake_push_check_state(RESET)
    set(CMAKE_REQUIRED_FLAGS "-fsanitize=address,undefined")
    check_cxx_source_compiles("int main() { return 0; }" TRANSCRIBE_SANITIZER_RUNTIME_AVAILABLE)
    cmake_pop_check_state()
    if(NOT TRANSCRIBE_SANITIZER_RUNTIME_AVAILABLE)
        message(FATAL_ERROR
            "AddressSanitizer/UndefinedBehaviorSanitizer cannot link with this toolchain. "
            "Install its sanitizer runtimes or use the supported linux-sanitizer preset.")
    endif()
endif()

if(WIN32 AND MSVC)
    include(InstallRequiredSystemLibraries)
endif()

function(transcriber_apply_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive-)
        if(TRANSCRIBE_WARNINGS_AS_ERRORS AND
           NOT "${target}" STREQUAL "transcriber-tests")
            target_compile_options(${target} PRIVATE /WX)
        endif()
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
        if(TRANSCRIBE_WARNINGS_AS_ERRORS AND
           NOT "${target}" STREQUAL "transcriber-tests")
            target_compile_options(${target} PRIVATE -Werror)
        endif()
    endif()
endfunction()

function(transcriber_apply_sanitizers target)
    if(TRANSCRIBE_ENABLE_SANITIZERS)
        target_compile_options(${target} PRIVATE
            -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(${target} PRIVATE -fsanitize=address,undefined)
    endif()
endfunction()

if(TRANSCRIBE_ENABLE_WEBVIEW2 AND NOT WIN32)
    message(FATAL_ERROR "The WebView2 GUI is supported only on Windows.")
endif()
if(TRANSCRIBE_ENABLE_VIDEO AND NOT WIN32)
    message(FATAL_ERROR "Media Foundation video capture is supported only on Windows.")
endif()
if(TRANSCRIBE_ENABLE_VEROVIO)
    if(NOT WIN32 OR NOT TRANSCRIBE_ENABLE_WEBVIEW2)
        message(FATAL_ERROR
            "Verovio rendering requires the optional Windows WebView2 GUI.")
    endif()
    get_filename_component(_verovio_package_dir
        "${TRANSCRIBE_VEROVIO_DIST_DIR}" DIRECTORY)
    if(NOT EXISTS "${_verovio_package_dir}/package.json")
        message(FATAL_ERROR
            "Verovio package metadata is missing beside "
            "TRANSCRIBE_VEROVIO_DIST_DIR='${TRANSCRIBE_VEROVIO_DIST_DIR}'. "
            "Install verovio@6.3.0 into a stable directory with "
            "'npm install --prefix <verovio-root> --no-save verovio@6.3.0', "
            "then configure with "
            "-DTRANSCRIBE_VEROVIO_DIST_DIR=<verovio-root>/node_modules/verovio/dist. "
            "For an existing build tree, rerun CMake with that -D option.")
    endif()
    file(READ "${_verovio_package_dir}/package.json" _verovio_package_json)
    string(JSON _verovio_version ERROR_VARIABLE _verovio_version_error
        GET "${_verovio_package_json}" version)
    string(JSON _verovio_license ERROR_VARIABLE _verovio_license_error
        GET "${_verovio_package_json}" license)
    if(_verovio_version_error OR NOT _verovio_version STREQUAL "6.3.0" OR
       _verovio_license_error OR
       NOT _verovio_license STREQUAL "LGPL-3.0-or-later")
        message(FATAL_ERROR
            "Expected the LGPL-3.0-or-later verovio@6.3.0 package, found "
            "version '${_verovio_version}' with license '${_verovio_license}'.")
    endif()
    foreach(_verovio_file verovio-module.mjs verovio.mjs)
        if(NOT EXISTS "${TRANSCRIBE_VEROVIO_DIST_DIR}/${_verovio_file}")
            message(FATAL_ERROR
                "Verovio asset is missing: "
                "${TRANSCRIBE_VEROVIO_DIST_DIR}/${_verovio_file}. "
                "Set TRANSCRIBE_VEROVIO_DIST_DIR to the dist directory from verovio@6.3.0.")
        endif()
    endforeach()
endif()
if((TRANSCRIBE_ONNX_ENABLE_CUDA OR TRANSCRIBE_ONNX_ENABLE_DIRECTML OR
    TRANSCRIBE_ONNX_ENABLE_ROCM) AND NOT TRANSCRIBE_ENABLE_ONNX)
    message(FATAL_ERROR "ONNX GPU providers require TRANSCRIBE_ENABLE_ONNX=ON.")
endif()
if(TRANSCRIBE_ONNX_ENABLE_DIRECTML AND NOT WIN32)
    message(FATAL_ERROR "The ONNX DirectML provider is supported only on Windows.")
endif()
if(TRANSCRIBE_ONNX_ENABLE_ROCM AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "The ONNX ROCm provider is supported only on Linux.")
endif()

add_library(transcriber_core STATIC
    src/audio_file.cpp
    src/audio_ring_buffer.cpp
    src/asio_capture.cpp
    src/transcriber.cpp
    src/decoding.cpp
    src/inference.cpp
    src/engine.cpp
    src/polyphonic_pipeline.cpp
    src/interpretation.cpp
    src/confidence.cpp
    src/musical_analysis.cpp
    src/score.cpp
    src/project.cpp
    src/review.cpp
    src/fingering.cpp
    src/live.cpp
    src/live_bridge.cpp
    src/live_capture_controller.cpp
    src/live_document.cpp
    src/live_fingering.cpp
    src/media_sync.cpp
    src/video_capture.cpp
    src/video_capture_fake.cpp
    src/visual_analysis.cpp
    src/video_recorder.cpp
    src/musicxml.cpp
    src/guitar_tab.cpp
    src/guitar_analysis.cpp
    src/preprocessing.cpp
)

target_include_directories(transcriber_core PUBLIC include)
target_sources(transcriber_core PRIVATE src/polyphonic.cpp)
target_sources(transcriber_core PRIVATE src/inference_stream.cpp)
target_compile_features(transcriber_core PUBLIC cxx_std_20)

add_executable(transcriber src/main.cpp)
target_link_libraries(transcriber PRIVATE transcriber_core)
if(WIN32)
    target_link_libraries(transcriber PRIVATE shell32)
endif()
target_compile_definitions(transcriber PRIVATE
    TRANSCRIBE_VERSION="${PROJECT_VERSION}")

if(TRANSCRIBE_BUILD_TESTS OR (WIN32 AND TRANSCRIBE_ENABLE_WEBVIEW2))
    add_library(transcriber_gui_backend STATIC src/gui_transcription.cpp)
    target_link_libraries(transcriber_gui_backend PUBLIC transcriber_core)
    target_compile_features(transcriber_gui_backend PUBLIC cxx_std_20)
    transcriber_apply_warnings(transcriber_gui_backend)
    transcriber_apply_sanitizers(transcriber_gui_backend)
endif()

if(WIN32 AND TRANSCRIBE_ENABLE_WEBVIEW2)
    set(TRANSCRIBE_WEBVIEW2_SDK_ROOT "" CACHE PATH
        "Root of an extracted Microsoft.Web.WebView2 NuGet package")
    set(TRANSCRIBE_WEBVIEW2_BOOTSTRAPPER_PATH "" CACHE FILEPATH
        "Path to a pre-downloaded Evergreen WebView2 bootstrapper")
    if(TRANSCRIBE_WEBVIEW2_BOOTSTRAPPER_PATH)
        set(_webview2_bootstrapper "${TRANSCRIBE_WEBVIEW2_BOOTSTRAPPER_PATH}")
    else()
        set(_webview2_bootstrapper
            "${CMAKE_CURRENT_BINARY_DIR}/webview2-runtime/MicrosoftEdgeWebView2Setup.exe")
        if(NOT EXISTS "${_webview2_bootstrapper}")
            get_filename_component(_webview2_runtime_dir
                "${_webview2_bootstrapper}" DIRECTORY)
            file(MAKE_DIRECTORY "${_webview2_runtime_dir}")
            file(DOWNLOAD
                "https://go.microsoft.com/fwlink/p/?LinkId=2124703"
                "${_webview2_bootstrapper}"
                STATUS _webview2_download_status
                TLS_VERIFY ON
                TIMEOUT 180)
            list(GET _webview2_download_status 0 _webview2_download_code)
            list(GET _webview2_download_status 1 _webview2_download_message)
            if(NOT _webview2_download_code EQUAL 0)
                file(REMOVE "${_webview2_bootstrapper}")
                message(FATAL_ERROR
                    "Could not download the Evergreen WebView2 bootstrapper: "
                    "${_webview2_download_message}. Set "
                    "TRANSCRIBE_WEBVIEW2_BOOTSTRAPPER_PATH to a local copy to build offline.")
            endif()
        endif()
    endif()
    if(NOT EXISTS "${_webview2_bootstrapper}")
        message(FATAL_ERROR
            "WebView2 bootstrapper not found: ${_webview2_bootstrapper}")
    endif()
    file(SIZE "${_webview2_bootstrapper}" _webview2_bootstrapper_size)
    if(_webview2_bootstrapper_size LESS 100000)
        message(FATAL_ERROR
            "WebView2 bootstrapper is unexpectedly small: ${_webview2_bootstrapper}")
    endif()
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        set(_webview2_arch x64)
    else()
        set(_webview2_arch x86)
    endif()
    find_path(WEBVIEW2_INCLUDE_DIR WebView2.h
        HINTS "${TRANSCRIBE_WEBVIEW2_SDK_ROOT}" ENV WEBVIEW2_SDK_ROOT
        PATH_SUFFIXES build/native/include include)
    find_file(WEBVIEW2_LOADER_DLL WebView2Loader.dll
        HINTS "${TRANSCRIBE_WEBVIEW2_SDK_ROOT}" ENV WEBVIEW2_SDK_ROOT
        PATH_SUFFIXES "runtimes/win-${_webview2_arch}/native"
                      "build/native/${_webview2_arch}")
    find_file(WEBVIEW2_LICENSE_FILE LICENSE.txt
        HINTS "${TRANSCRIBE_WEBVIEW2_SDK_ROOT}" ENV WEBVIEW2_SDK_ROOT)
    find_file(WEBVIEW2_NOTICE_FILE NOTICE.txt
        HINTS "${TRANSCRIBE_WEBVIEW2_SDK_ROOT}" ENV WEBVIEW2_SDK_ROOT)
    if(NOT WEBVIEW2_INCLUDE_DIR OR NOT WEBVIEW2_LOADER_DLL OR
       NOT WEBVIEW2_LICENSE_FILE OR NOT WEBVIEW2_NOTICE_FILE)
        message(FATAL_ERROR
            "WebView2 SDK not found. Set TRANSCRIBE_WEBVIEW2_SDK_ROOT to an extracted "
            "Microsoft.Web.WebView2 NuGet package.")
    endif()

    add_executable(transcriber-gui WIN32
        src/gui_webview.cpp
        src/project_video_resource.cpp
        src/project_video_stream.cpp)
    target_include_directories(transcriber-gui SYSTEM PRIVATE "${WEBVIEW2_INCLUDE_DIR}")
    target_compile_definitions(transcriber-gui PRIVATE TRANSCRIBE_ENABLE_WEBVIEW2=1)
    set_property(SOURCE src/gui_webview.cpp APPEND PROPERTY OBJECT_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/ui/index.html"
        "${CMAKE_CURRENT_SOURCE_DIR}/ui/styles.css"
        "${CMAKE_CURRENT_SOURCE_DIR}/ui/timeline.js"
        "${CMAKE_CURRENT_SOURCE_DIR}/ui/display-tabs.js"
        "${CMAKE_CURRENT_SOURCE_DIR}/ui/video-review.js"
        "${CMAKE_CURRENT_SOURCE_DIR}/ui/workspace.js"
        "${CMAKE_CURRENT_SOURCE_DIR}/ui/app.js"
        "${CMAKE_CURRENT_SOURCE_DIR}/ui/editor.js"
        "${CMAKE_CURRENT_SOURCE_DIR}/ui/video-review.js"
        "${CMAKE_CURRENT_SOURCE_DIR}/ui/notation.js"
        "${CMAKE_CURRENT_SOURCE_DIR}/ui/notation-worker.js"
        "${CMAKE_CURRENT_SOURCE_DIR}/ui/notation-fixtures.html")
    target_link_libraries(transcriber-gui PRIVATE transcriber_gui_backend
        comdlg32 user32 gdi32 shell32 shlwapi ole32 winmm windowscodecs)
    add_custom_command(TARGET transcriber-gui POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${WEBVIEW2_LOADER_DLL}" "$<TARGET_FILE_DIR:transcriber-gui>/WebView2Loader.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${WEBVIEW2_LICENSE_FILE}" "$<TARGET_FILE_DIR:transcriber-gui>/WebView2-LICENSE.txt"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${WEBVIEW2_NOTICE_FILE}" "$<TARGET_FILE_DIR:transcriber-gui>/WebView2-NOTICE.txt"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${_webview2_bootstrapper}" "$<TARGET_FILE_DIR:transcriber-gui>/MicrosoftEdgeWebView2Setup.exe"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/ui" "$<TARGET_FILE_DIR:transcriber-gui>/ui")
    if(TRANSCRIBE_ENABLE_VEROVIO)
        target_compile_definitions(transcriber_gui_backend PUBLIC
            TRANSCRIBE_ENABLE_VEROVIO=1)
        target_compile_definitions(transcriber-gui PRIVATE
            TRANSCRIBE_ENABLE_VEROVIO=1)
        set_property(SOURCE src/gui_webview.cpp APPEND PROPERTY OBJECT_DEPENDS
            "${TRANSCRIBE_VEROVIO_DIST_DIR}/verovio-module.mjs"
            "${TRANSCRIBE_VEROVIO_DIST_DIR}/verovio.mjs"
            "${CMAKE_CURRENT_SOURCE_DIR}/third_party/verovio/COPYING"
            "${CMAKE_CURRENT_SOURCE_DIR}/third_party/verovio/COPYING.LESSER"
            "${CMAKE_CURRENT_SOURCE_DIR}/third_party/verovio/NOTICE.txt"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/notation/common.musicxml"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/notation/complex.musicxml")
        add_custom_command(TARGET transcriber-gui POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory
                "$<TARGET_FILE_DIR:transcriber-gui>/ui/vendor/verovio"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${TRANSCRIBE_VEROVIO_DIST_DIR}/verovio-module.mjs"
                "$<TARGET_FILE_DIR:transcriber-gui>/ui/vendor/verovio/verovio-module.mjs"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${TRANSCRIBE_VEROVIO_DIST_DIR}/verovio.mjs"
                "$<TARGET_FILE_DIR:transcriber-gui>/ui/vendor/verovio/verovio.mjs"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/third_party/verovio/COPYING"
                "$<TARGET_FILE_DIR:transcriber-gui>/ui/vendor/verovio/COPYING"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/third_party/verovio/COPYING.LESSER"
                "$<TARGET_FILE_DIR:transcriber-gui>/ui/vendor/verovio/COPYING.LESSER"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/third_party/verovio/NOTICE.txt"
                "$<TARGET_FILE_DIR:transcriber-gui>/ui/vendor/verovio/NOTICE.txt"
            COMMAND ${CMAKE_COMMAND} -E make_directory
                "$<TARGET_FILE_DIR:transcriber-gui>/ui/fixtures/notation"
            COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/notation"
                "$<TARGET_FILE_DIR:transcriber-gui>/ui/fixtures/notation")
    endif()
    target_compile_definitions(transcriber-gui PRIVATE UNICODE _UNICODE)
endif()

transcriber_apply_warnings(transcriber_core)
transcriber_apply_warnings(transcriber)
transcriber_apply_sanitizers(transcriber_core)
transcriber_apply_sanitizers(transcriber)
if(WIN32 AND TRANSCRIBE_ENABLE_WEBVIEW2)
    transcriber_apply_warnings(transcriber-gui)
    transcriber_apply_sanitizers(transcriber-gui)
endif()

if(TRANSCRIBE_ENABLE_ASIO)
    if(NOT WIN32)
        message(FATAL_ERROR "The ASIO capture option is supported only on Windows.")
    endif()
    find_package(RtAudio CONFIG REQUIRED)
    if(TARGET RtAudio::rtaudio)
        target_link_libraries(transcriber_core PUBLIC RtAudio::rtaudio)
    elseif(TARGET rtaudio)
        target_link_libraries(transcriber_core PUBLIC rtaudio)
    else()
        message(FATAL_ERROR "RtAudio was found, but its CMake package exports no supported target.")
    endif()
    if(MINGW)
        target_link_libraries(transcriber_core PUBLIC winpthread)
    endif()
    target_compile_definitions(transcriber_core PUBLIC TRANSCRIBE_ENABLE_ASIO=1)
endif()

if(TRANSCRIBE_ENABLE_VIDEO)
    target_sources(transcriber_core PRIVATE
        src/video_capture_mf.cpp
        src/video_recorder_mf.cpp)
    target_link_libraries(transcriber_core PUBLIC
        mfplat mf mfreadwrite mfuuid ole32)
    target_compile_definitions(transcriber_core PUBLIC
        TRANSCRIBE_ENABLE_VIDEO=1)
endif()

if(TRANSCRIBE_ENABLE_ONNX)
    find_path(ONNXRUNTIME_INCLUDE_DIR onnxruntime_cxx_api.h
        HINTS "${ONNXRUNTIME_ROOT}" ENV ONNXRUNTIME_ROOT
        PATH_SUFFIXES include include/onnxruntime)
    find_library(ONNXRUNTIME_LIBRARY onnxruntime
        HINTS "${ONNXRUNTIME_ROOT}" ENV ONNXRUNTIME_ROOT
        PATH_SUFFIXES lib lib64)
    if(NOT ONNXRUNTIME_INCLUDE_DIR OR NOT ONNXRUNTIME_LIBRARY)
        message(FATAL_ERROR "ONNX Runtime was not found. Set ONNXRUNTIME_ROOT to its installation directory.")
    endif()
    target_include_directories(transcriber_core SYSTEM PRIVATE
        "${ONNXRUNTIME_INCLUDE_DIR}")
    target_link_libraries(transcriber_core PUBLIC "${ONNXRUNTIME_LIBRARY}")
    target_compile_definitions(transcriber_core PUBLIC TRANSCRIBE_ENABLE_ONNX=1)
    if(TRANSCRIBE_ONNX_ENABLE_CUDA)
        target_compile_definitions(transcriber_core PRIVATE
            TRANSCRIBE_ONNX_ENABLE_CUDA=1)
    endif()
    if(TRANSCRIBE_ONNX_ENABLE_ROCM)
        target_compile_definitions(transcriber_core PRIVATE
            TRANSCRIBE_ONNX_ENABLE_ROCM=1)
    endif()
    if(TRANSCRIBE_ONNX_ENABLE_TENSORRT)
        target_compile_definitions(transcriber_core PRIVATE
            TRANSCRIBE_ONNX_ENABLE_TENSORRT=1)
    endif()
    if(TRANSCRIBE_ONNX_ENABLE_DIRECTML)
        find_path(ONNXRUNTIME_DML_INCLUDE_DIR dml_provider_factory.h
            HINTS "${ONNXRUNTIME_ROOT}" ENV ONNXRUNTIME_ROOT
            PATH_SUFFIXES include/onnxruntime/core/providers/dml
                          include/core/providers/dml)
        find_path(TRANSCRIBE_DIRECTML_INCLUDE_DIR DirectML.h
            HINTS "${TRANSCRIBE_DIRECTML_SDK_ROOT}" ENV DIRECTML_ROOT
            PATH_SUFFIXES include)
        if(NOT ONNXRUNTIME_DML_INCLUDE_DIR OR
           NOT TRANSCRIBE_DIRECTML_INCLUDE_DIR)
            message(FATAL_ERROR
                "DirectML headers were not found. Use a DirectML-enabled ONNX "
                "Runtime SDK and DirectML SDK; set ONNXRUNTIME_DML_INCLUDE_DIR "
                "and TRANSCRIBE_DIRECTML_SDK_ROOT.")
        endif()
        target_include_directories(transcriber_core SYSTEM PRIVATE
            "${ONNXRUNTIME_DML_INCLUDE_DIR}"
            "${TRANSCRIBE_DIRECTML_INCLUDE_DIR}")
        target_compile_definitions(transcriber_core PRIVATE
            TRANSCRIBE_ONNX_ENABLE_DIRECTML=1)
    endif()
endif()

if(TRANSCRIBE_ENABLE_VIDEO AND TRANSCRIBE_ENABLE_ONNX)
    target_sources(transcriber_core PRIVATE src/visual_analysis_onnx.cpp)
    target_link_libraries(transcriber_core PUBLIC bcrypt)
endif()

if(TRANSCRIBE_ENABLE_FFMPEG)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET
        libavformat libavcodec libavutil libswresample)
    target_sources(transcriber_core PRIVATE src/ffmpeg_audio.cpp)
    target_link_libraries(transcriber_core PUBLIC PkgConfig::FFMPEG)
    target_compile_definitions(transcriber_core PUBLIC TRANSCRIBE_ENABLE_FFMPEG=1)
endif()

if(MSVC)
    set(EVAL_WARNINGS "/W4 /permissive-")
else()
    set(EVAL_WARNINGS "-Wall -Wextra -Wpedantic")
endif()
foreach(variable CMAKE_CXX_COMPILER_ID CMAKE_CXX_COMPILER_VERSION CMAKE_CXX_COMPILER
                 CMAKE_CXX_FLAGS CMAKE_CXX_FLAGS_DEBUG CMAKE_CXX_FLAGS_RELEASE
                 CMAKE_CXX_FLAGS_RELWITHDEBINFO CMAKE_CXX_FLAGS_MINSIZEREL
                 CMAKE_GENERATOR CMAKE_SYSTEM_NAME)
    string(REPLACE "\\" "\\\\" EVAL_${variable} "${${variable}}")
    string(REPLACE "\"" "\\\"" EVAL_${variable} "${EVAL_${variable}}")
    string(REPLACE "\n" "\\n" EVAL_${variable} "${EVAL_${variable}}")
    string(REPLACE "\r" "\\r" EVAL_${variable} "${EVAL_${variable}}")
    string(REPLACE "\t" "\\t" EVAL_${variable} "${EVAL_${variable}}")
endforeach()
if(TRANSCRIBE_BUILD_TESTS)
    set(EVAL_RUNNER "\"$<TARGET_FILE:transcriber-evaluate>\"")
else()
    set(EVAL_RUNNER "null")
endif()
configure_file(tests/evaluation_build.json.in evaluation-build.json.in @ONLY)
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/evaluation-build-$<CONFIG>.json"
    INPUT "${CMAKE_CURRENT_BINARY_DIR}/evaluation-build.json.in"
    TARGET transcriber)

if(TRANSCRIBE_BUILD_TESTS)
    include(FetchContent)
    FetchContent_Declare(Catch2
        GIT_REPOSITORY https://github.com/catchorg/Catch2.git
        GIT_TAG v3.7.1
        GIT_SHALLOW TRUE)
    # Catch2 must share the tests' language level; MSVC otherwise builds it as
    # C++14 and omits StringMaker<std::string_view>, which the C++20 tests use.
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    FetchContent_MakeAvailable(Catch2)
    enable_testing()
    add_executable(transcriber-tests
        tests/transcribe_tests.cpp
        tests/decoding_tests.cpp
        tests/inference_tests.cpp
        tests/engine_tests.cpp
        tests/polyphonic_tests.cpp
        tests/polyphonic_pipeline_tests.cpp
        tests/polyphonic_gui_tests.cpp
        tests/live_tests.cpp
        tests/live_bridge_tests.cpp
        tests/interpretation_tests.cpp)
    target_sources(transcriber-tests PRIVATE tests/musical_analysis_tests.cpp)
    target_sources(transcriber-tests PRIVATE tests/confidence_tests.cpp)
    target_sources(transcriber-tests PRIVATE
        tests/fingering_tests.cpp tests/score_tests.cpp tests/review_tests.cpp
        tests/project_tests.cpp tests/media_sync_tests.cpp
        tests/project_video_resource_tests.cpp src/project_video_resource.cpp
        tests/visual_analysis_tests.cpp
        tests/video_capture_tests.cpp tests/video_recorder_tests.cpp
        tests/live_capture_controller_tests.cpp)
    target_include_directories(transcriber-tests PRIVATE src)
    target_sources(transcriber-tests PRIVATE tests/preprocessing_tests.cpp)
    target_sources(transcriber-tests PRIVATE tests/asio_tests.cpp)
    if(WIN32)
        target_sources(transcriber-tests PRIVATE src/project_video_stream.cpp)
        target_link_libraries(transcriber-tests PRIVATE shlwapi ole32)
    endif()
    target_link_libraries(transcriber-tests PRIVATE transcriber_core transcriber_gui_backend Catch2::Catch2WithMain)
    target_compile_features(transcriber-tests PRIVATE cxx_std_20)
    if(TRANSCRIBE_ENABLE_ONNX)
        file(TO_CMAKE_PATH
            "${CMAKE_CURRENT_SOURCE_DIR}/python/models/basic_pitch.onnx"
            BASIC_PITCH_MODEL_PATH)
        target_compile_definitions(transcriber-tests PRIVATE
            TRANSCRIBE_BASIC_PITCH_MODEL_PATH="${BASIC_PITCH_MODEL_PATH}")
    endif()
    add_executable(transcriber-evaluate tests/evaluation_runner.cpp)
    add_executable(transcriber-engine-example examples/engine_plugin.cpp)
    target_link_libraries(transcriber-engine-example PRIVATE transcriber_core)
    add_test(NAME engine_plugin_example COMMAND transcriber-engine-example)
    target_link_libraries(transcriber-evaluate PRIVATE transcriber_core)
    add_executable(transcriber-performance tests/performance_runner.cpp)
    add_executable(transcriber-audio-ring-benchmark
        tests/audio_ring_buffer_benchmark.cpp)
    target_link_libraries(transcriber-audio-ring-benchmark PRIVATE transcriber_core)
    add_test(NAME audio_ring_buffer_benchmark_smoke
        COMMAND "$<TARGET_FILE:transcriber-audio-ring-benchmark>" --smoke)
    set_tests_properties(audio_ring_buffer_benchmark_smoke PROPERTIES
        LABELS "audio;benchmark" TIMEOUT 60)
    add_executable(transcriber-fingering-benchmark tests/fingering_benchmark.cpp)
    target_link_libraries(transcriber-fingering-benchmark PRIVATE transcriber_core)
    add_test(NAME fingering_engine_benchmark
        COMMAND "$<TARGET_FILE:transcriber-fingering-benchmark>" --smoke)
    set_tests_properties(fingering_engine_benchmark PROPERTIES
        LABELS "fingering;benchmark" TIMEOUT 60)
    add_executable(transcriber-live tests/live_runner.cpp)
    add_executable(transcriber-notation tests/notation_runner.cpp)
    add_executable(transcriber-musical-evaluate tests/musical_analysis_evaluation.cpp)
    target_link_libraries(transcriber-musical-evaluate PRIVATE transcriber_core)
    add_test(NAME musical_interpretation_evaluation COMMAND transcriber-musical-evaluate)
    set_tests_properties(musical_interpretation_evaluation PROPERTIES
        LABELS "interpretation;evaluation" TIMEOUT 60)
    target_link_libraries(transcriber-notation PRIVATE transcriber_core)
    target_link_libraries(transcriber-live PRIVATE transcriber_core)
    target_link_libraries(transcriber-performance PRIVATE transcriber_core)
    if(WIN32)
        target_link_libraries(transcriber-evaluate PRIVATE psapi)
        target_link_libraries(transcriber-performance PRIVATE psapi)
    endif()
    foreach(target transcriber-tests transcriber-evaluate
                   transcriber-performance transcriber-audio-ring-benchmark
                   transcriber-fingering-benchmark
                   transcriber-live transcriber-notation transcriber-engine-example
                   transcriber-musical-evaluate)
        transcriber_apply_warnings(${target})
        transcriber_apply_sanitizers(${target})
    endforeach()
    include(Catch)
    catch_discover_tests(transcriber-tests)
    find_program(TRANSCRIBE_NODE_EXECUTABLE node)
    if(TRANSCRIBE_NODE_EXECUTABLE)
        add_test(NAME polyphonic_cli_pipeline
            COMMAND "${TRANSCRIBE_NODE_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/polyphonic_cli_tests.js" "$<TARGET_FILE:transcriber>")
        set_tests_properties(polyphonic_cli_pipeline PROPERTIES TIMEOUT 60 LABELS "polyphonic")
        if(TRANSCRIBE_ENABLE_ONNX)
            add_test(NAME polyphonic_cli_pipeline_onnx
                COMMAND "${TRANSCRIBE_NODE_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/polyphonic_cli_tests.js" "$<TARGET_FILE:transcriber>"
                    "${CMAKE_CURRENT_SOURCE_DIR}/python/models/basic_pitch.onnx")
            set_tests_properties(polyphonic_cli_pipeline_onnx PROPERTIES TIMEOUT 60 LABELS "polyphonic;onnx")
        endif()
    endif()

    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        if(WIN32 AND TRANSCRIBE_ENABLE_VIDEO AND TRANSCRIBE_ENABLE_WEBVIEW2)
            add_executable(transcriber-calibration-fixture
                tests/video_calibration_fixture.cpp)
            target_link_libraries(transcriber-calibration-fixture PRIVATE transcriber_core)
            target_compile_features(transcriber-calibration-fixture PRIVATE cxx_std_20)
            transcriber_apply_warnings(transcriber-calibration-fixture)
            transcriber_apply_sanitizers(transcriber-calibration-fixture)
            add_test(NAME video_calibration_actual_host
                COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/video_calibration_host.py"
                    "$<TARGET_FILE:transcriber-gui>"
                    "$<TARGET_FILE:transcriber-calibration-fixture>")
            set_tests_properties(video_calibration_actual_host PROPERTIES
                LABELS "ui;video;optional" TIMEOUT 180 SKIP_RETURN_CODE 77)
        endif()
        add_test(NAME interpretation_semantics
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/interpretation_semantics.py"
                "$<TARGET_FILE:transcriber-notation>"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/interpretation/passages.json"
                --output-json "${CMAKE_CURRENT_BINARY_DIR}/evaluation/notation-semantics.json"
                --output-markdown "${CMAKE_CURRENT_BINARY_DIR}/evaluation/notation-semantics.md")
        set_tests_properties(interpretation_semantics PROPERTIES LABELS "notation" TIMEOUT 60)
        if(TRANSCRIBE_ENABLE_VEROVIO)
            add_test(NAME notation_interoperability_browser
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/notation_browser.py"
                    --verovio-dist "${TRANSCRIBE_VEROVIO_DIST_DIR}"
                    --runner "$<TARGET_FILE:transcriber-notation>")
            set_tests_properties(notation_interoperability_browser PROPERTIES
                LABELS "notation;ui;optional" TIMEOUT 120 SKIP_RETURN_CODE 77)
        endif()
        add_test(NAME fingering_export_semantics
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/fingering_exports.py"
                "$<TARGET_FILE:transcriber-notation>")
        set_tests_properties(fingering_export_semantics PROPERTIES LABELS "notation;fingering" TIMEOUT 60)
        add_test(NAME ui_workflow_browser
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/ui_workflow_browser.py")
        set_tests_properties(ui_workflow_browser PROPERTIES
            LABELS "ui" TIMEOUT 90 SKIP_RETURN_CODE 77)
        add_test(NAME ui_live_callback_replay
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/ui_workflow_browser.py"
                --live-replay --runner "$<TARGET_FILE:transcriber-live>")
        set_tests_properties(ui_live_callback_replay PROPERTIES
            LABELS "ui;live" TIMEOUT 180 SKIP_RETURN_CODE 77)
        add_test(NAME dependency_manifest_smoke
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/dependency_audit.py"
                "${CMAKE_CURRENT_SOURCE_DIR}")
        add_test(NAME evaluation_framework
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/evaluation_tests.py"
                "$<TARGET_FILE:transcriber-evaluate>"
                "${CMAKE_CURRENT_BINARY_DIR}/evaluation-build-$<CONFIG>.json"
                "$<TARGET_FILE:transcriber-performance>")
        add_test(NAME visual_fingering_evaluation
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/visual_fingering_evaluation_tests.py")
        set_tests_properties(visual_fingering_evaluation PROPERTIES
            LABELS "evaluation;visual" TIMEOUT 30)
        add_test(NAME polyphonic_evaluation_framework
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/polyphonic_evaluation_tests.py")
        set_tests_properties(polyphonic_evaluation_framework PROPERTIES LABELS "polyphonic;evaluation")
        add_test(NAME synthetic_evaluation
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/python/evaluate.py"
                --runner "$<TARGET_FILE:transcriber-evaluate>"
                --build-info "${CMAKE_CURRENT_BINARY_DIR}/evaluation-build-$<CONFIG>.json"
                --repetitions 1 --warmups 0
                --output-json "${CMAKE_CURRENT_BINARY_DIR}/evaluation/synthetic-yin.json"
                --output-text "${CMAKE_CURRENT_BINARY_DIR}/evaluation/synthetic-yin.txt")
        add_test(NAME synthetic_evaluation_spectral
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/python/evaluate.py"
                --runner "$<TARGET_FILE:transcriber-evaluate>"
                --build-info "${CMAKE_CURRENT_BINARY_DIR}/evaluation-build-$<CONFIG>.json"
                --backend spectral --mode full --repetitions 1 --warmups 0
                --output-json "${CMAKE_CURRENT_BINARY_DIR}/evaluation/synthetic-spectral.json"
                --output-text "${CMAKE_CURRENT_BINARY_DIR}/evaluation/synthetic-spectral.txt")
        add_test(NAME synthetic_evaluation_realtime
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/python/evaluate.py"
                --runner "$<TARGET_FILE:transcriber-evaluate>"
                --build-info "${CMAKE_CURRENT_BINARY_DIR}/evaluation-build-$<CONFIG>.json"
                --mode realtime --repetitions 1 --warmups 0
                --output-json "${CMAKE_CURRENT_BINARY_DIR}/evaluation/synthetic-realtime.json"
                --output-text "${CMAKE_CURRENT_BINARY_DIR}/evaluation/synthetic-realtime.txt")
        add_test(NAME synthetic_release_gate_yin
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/python/quality_release_gate.py"
                --candidate "${CMAKE_CURRENT_BINARY_DIR}/evaluation/synthetic-yin.json"
                --baseline "${CMAKE_CURRENT_SOURCE_DIR}/python/evaluation/synthetic-v1-windows-clang23-yin-streaming.json"
                --output-json "${CMAKE_CURRENT_BINARY_DIR}/evaluation/release-gates/yin.json"
                --output-markdown "${CMAKE_CURRENT_BINARY_DIR}/evaluation/release-gates/yin.md")
        add_test(NAME synthetic_release_gate_spectral
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/python/quality_release_gate.py"
                --candidate "${CMAKE_CURRENT_BINARY_DIR}/evaluation/synthetic-spectral.json"
                --baseline "${CMAKE_CURRENT_SOURCE_DIR}/python/evaluation/synthetic-v1-windows-clang23-spectral-full.json"
                --output-json "${CMAKE_CURRENT_BINARY_DIR}/evaluation/release-gates/spectral.json"
                --output-markdown "${CMAKE_CURRENT_BINARY_DIR}/evaluation/release-gates/spectral.md")
        add_test(NAME synthetic_release_gate_realtime
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/python/quality_release_gate.py"
                --candidate "${CMAKE_CURRENT_BINARY_DIR}/evaluation/synthetic-realtime.json"
                --baseline "${CMAKE_CURRENT_SOURCE_DIR}/python/evaluation/synthetic-v1-windows-clang23-yin-realtime.json"
                --output-json "${CMAKE_CURRENT_BINARY_DIR}/evaluation/release-gates/realtime.json"
                --output-markdown "${CMAKE_CURRENT_BINARY_DIR}/evaluation/release-gates/realtime.md")
        add_test(NAME synthetic_quality_suite
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/python/evaluate.py"
                --runner "$<TARGET_FILE:transcriber-evaluate>"
                --build-info "${CMAKE_CURRENT_BINARY_DIR}/evaluation-build-$<CONFIG>.json"
                --backend all --mode full --corpus-version 2
                --repetitions 1 --warmups 0
                --output-json "${CMAKE_CURRENT_BINARY_DIR}/evaluation/quality-suite.json"
                --output-markdown "${CMAKE_CURRENT_BINARY_DIR}/evaluation/quality-suite.md")
        add_test(NAME synthetic_polyphonic_suite
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/python/evaluate.py"
                --runner "$<TARGET_FILE:transcriber-evaluate>"
                --build-info "${CMAKE_CURRENT_BINARY_DIR}/evaluation-build-$<CONFIG>.json"
                --backend all --mode full --temporal --corpus-version 3
                --polyphonic-decoder competing --repetitions 1 --warmups 0
                --output-json "${CMAKE_CURRENT_BINARY_DIR}/evaluation/polyphonic-suite.json"
                --output-markdown "${CMAKE_CURRENT_BINARY_DIR}/evaluation/polyphonic-suite.md")
        set_tests_properties(evaluation_framework synthetic_evaluation
            synthetic_evaluation_spectral synthetic_evaluation_realtime
            synthetic_quality_suite synthetic_polyphonic_suite PROPERTIES
            LABELS "evaluation" TIMEOUT 180)
        set_tests_properties(synthetic_release_gate_yin PROPERTIES
            DEPENDS synthetic_evaluation LABELS "evaluation;release-gate" TIMEOUT 60)
        set_tests_properties(synthetic_release_gate_spectral PROPERTIES
            DEPENDS synthetic_evaluation_spectral LABELS "evaluation;release-gate" TIMEOUT 60)
        set_tests_properties(synthetic_release_gate_realtime PROPERTIES
            DEPENDS synthetic_evaluation_realtime LABELS "evaluation;release-gate" TIMEOUT 60)
        foreach(backend yin spectral)
            add_test(NAME model_interface_evaluation_${backend}
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/python/evaluate.py"
                    --runner "$<TARGET_FILE:transcriber-evaluate>"
                    --build-info "${CMAKE_CURRENT_BINARY_DIR}/evaluation-build-$<CONFIG>.json"
                    --backend "${backend}" --mode full --model-interface
                    --repetitions 1 --warmups 0
                    --output-json "${CMAKE_CURRENT_BINARY_DIR}/evaluation/interface-${backend}.json")
            set_tests_properties(model_interface_evaluation_${backend} PROPERTIES
                LABELS "evaluation" TIMEOUT 180)
        endforeach()
        foreach(backend yin spectral)
            add_test(NAME live_evaluation_${backend}
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/python/live_evaluation.py"
                    --runner "$<TARGET_FILE:transcriber-live>"
                    --build-info "${CMAKE_CURRENT_BINARY_DIR}/evaluation-build-$<CONFIG>.json"
                    --backend "${backend}" --refine-backend spectral
                    --max-refinement-f1-drop 0 --check
                    --output-json "${CMAKE_CURRENT_BINARY_DIR}/evaluation/live-${backend}.json"
                    --output-text "${CMAKE_CURRENT_BINARY_DIR}/evaluation/live-${backend}.txt")
            set_tests_properties(live_evaluation_${backend} PROPERTIES LABELS "evaluation;live" TIMEOUT 300)
        endforeach()
        if(TRANSCRIBE_ENABLE_ONNX AND BASIC_PITCH_MODEL_PATH)
            add_test(NAME synthetic_evaluation_onnx
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/python/evaluate.py"
                    --runner "$<TARGET_FILE:transcriber-evaluate>"
                    --build-info "${CMAKE_CURRENT_BINARY_DIR}/evaluation-build-$<CONFIG>.json"
                    --backend onnx --mode full --model "${BASIC_PITCH_MODEL_PATH}"
                    --repetitions 1 --warmups 0
                    --output-json "${CMAKE_CURRENT_BINARY_DIR}/evaluation/synthetic-onnx.json"
                    --output-text "${CMAKE_CURRENT_BINARY_DIR}/evaluation/synthetic-onnx.txt")
            set_tests_properties(synthetic_evaluation_onnx PROPERTIES LABELS "evaluation" TIMEOUT 180)
            add_test(NAME model_interface_evaluation_onnx
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/python/evaluate.py"
                    --runner "$<TARGET_FILE:transcriber-evaluate>"
                    --build-info "${CMAKE_CURRENT_BINARY_DIR}/evaluation-build-$<CONFIG>.json"
                    --backend onnx --mode full --model-interface
                    --model "${BASIC_PITCH_MODEL_PATH}" --model-contract basic-pitch-v1
                    --repetitions 1 --warmups 0
                    --output-json "${CMAKE_CURRENT_BINARY_DIR}/evaluation/interface-onnx.json")
            set_tests_properties(model_interface_evaluation_onnx PROPERTIES LABELS "evaluation" TIMEOUT 180)
            add_test(NAME live_evaluation_onnx
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/python/live_evaluation.py"
                    --runner "$<TARGET_FILE:transcriber-live>"
                    --build-info "${CMAKE_CURRENT_BINARY_DIR}/evaluation-build-$<CONFIG>.json"
                    --backend onnx --refine-backend onnx --model "${BASIC_PITCH_MODEL_PATH}"
                    --max-refinement-f1-drop 0 --check
                    --output-json "${CMAKE_CURRENT_BINARY_DIR}/evaluation/live-onnx.json"
                    --output-text "${CMAKE_CURRENT_BINARY_DIR}/evaluation/live-onnx.txt")
            set_tests_properties(live_evaluation_onnx PROPERTIES LABELS "evaluation;live" TIMEOUT 600)
        endif()

        add_test(NAME cli_export_validation
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/cli_export_smoke.py"
                "$<TARGET_FILE:transcriber>"
                "${CMAKE_CURRENT_SOURCE_DIR}/samples/single_a4.wav")
        add_test(NAME batch_cli_validation
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/batch_cli_tests.py"
                "$<TARGET_FILE:transcriber>")
        set_tests_properties(batch_cli_validation PROPERTIES LABELS "cli;batch" TIMEOUT 300)
        add_test(NAME separation_contracts
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/separation_tests.py")
        set_tests_properties(separation_contracts PROPERTIES LABELS "evaluation;preprocessing" TIMEOUT 120)
        add_test(NAME mixed_instrument_evaluation
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/python/evaluate.py"
                --runner "$<TARGET_FILE:transcriber-evaluate>"
                --build-info "${CMAKE_CURRENT_BINARY_DIR}/evaluation-build-$<CONFIG>.json"
                --corpus mixed --backend all --mode full --repetitions 1 --warmups 0
                --output-json "${CMAKE_CURRENT_BINARY_DIR}/evaluation/mixed-instruments.json"
                --output-markdown "${CMAKE_CURRENT_BINARY_DIR}/evaluation/mixed-instruments.md")
        set_tests_properties(mixed_instrument_evaluation PROPERTIES LABELS "evaluation;preprocessing" TIMEOUT 180)
        add_test(NAME ui_asset_smoke
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/ui_smoke.py"
                "${CMAKE_CURRENT_SOURCE_DIR}/ui")
        add_test(NAME notation_fixture_smoke
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/notation_fixtures_smoke.py"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/notation"
                "${CMAKE_CURRENT_SOURCE_DIR}/ui/notation-fixtures.html"
                "${CMAKE_CURRENT_SOURCE_DIR}/ui/notation-worker.js")
        add_test(NAME real_audio_smoke
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/real_audio_smoke.py"
                "$<TARGET_FILE:transcriber>")
        set_tests_properties(real_audio_smoke PROPERTIES SKIP_RETURN_CODE 77)
    else()
        message(STATUS "Python unavailable: Python integration and evaluation tests are not registered.")
    endif()
endif()

install(TARGETS transcriber RUNTIME DESTINATION bin)
install(FILES
    LICENSE
    README.md
    docs/dependency-licenses.md
    docs/release-checklist.md
    docs/reliability.md
    docs/engines.md
    docs/neural-strategy.md
    DESTINATION share/doc/transcriber)
install(DIRECTORY docs/ DESTINATION share/doc/transcriber/docs
    FILES_MATCHING PATTERN "*.md")
install(FILES python/README.md DESTINATION share/doc/transcriber/python)
install(FILES
    python/models/README.md
    python/models/LICENSE-basic-pitch.txt
    python/models/basic_pitch.provenance.json
    DESTINATION share/doc/transcriber/python/models)
install(DIRECTORY python/evaluation/
    DESTINATION share/doc/transcriber/python/evaluation
    FILES_MATCHING PATTERN "*.md")
install(FILES samples/README.md DESTINATION share/doc/transcriber/samples)
install(DIRECTORY samples/ DESTINATION share/transcriber/samples
    FILES_MATCHING PATTERN "*.wav" PATTERN "*.expected.txt" PATTERN "README.md")
if(TRANSCRIBE_ENABLE_ASIO)
    if(TRANSCRIBE_RTAUDIO_LICENSE_FILE)
        if(NOT EXISTS "${TRANSCRIBE_RTAUDIO_LICENSE_FILE}" OR
           IS_DIRECTORY "${TRANSCRIBE_RTAUDIO_LICENSE_FILE}")
            message(FATAL_ERROR
                "TRANSCRIBE_RTAUDIO_LICENSE_FILE must name an existing file.")
        endif()
        install(FILES "${TRANSCRIBE_RTAUDIO_LICENSE_FILE}"
            DESTINATION share/doc/transcriber/third-party/rtaudio
            RENAME LICENSE.txt)
    else()
        message(WARNING
            "The RtAudio license was not supplied. Set "
            "TRANSCRIBE_RTAUDIO_LICENSE_FILE before redistributing an ASIO-enabled build.")
    endif()
endif()
if(WIN32)
    if(TRANSCRIBE_ENABLE_WEBVIEW2)
        install(TARGETS transcriber-gui RUNTIME DESTINATION bin)
        install(FILES
            "${WEBVIEW2_LOADER_DLL}"
            "${WEBVIEW2_LICENSE_FILE}"
            "${WEBVIEW2_NOTICE_FILE}"
            "${_webview2_bootstrapper}"
            DESTINATION bin)
        install(DIRECTORY ui/ DESTINATION bin/ui)
        if(TRANSCRIBE_ENABLE_VEROVIO)
            install(FILES
                "${TRANSCRIBE_VEROVIO_DIST_DIR}/verovio-module.mjs"
                "${TRANSCRIBE_VEROVIO_DIST_DIR}/verovio.mjs"
                "${CMAKE_CURRENT_SOURCE_DIR}/third_party/verovio/COPYING"
                "${CMAKE_CURRENT_SOURCE_DIR}/third_party/verovio/COPYING.LESSER"
                "${CMAKE_CURRENT_SOURCE_DIR}/third_party/verovio/NOTICE.txt"
                DESTINATION bin/ui/vendor/verovio)
            install(DIRECTORY tests/fixtures/notation/
                DESTINATION bin/ui/fixtures/notation)
        endif()
    endif()
endif()
if(TRANSCRIBE_ENABLE_ONNX)
    install(FILES
        python/models/basic_pitch.onnx
        python/models/LICENSE-basic-pitch.txt
        python/models/basic_pitch.provenance.json
        DESTINATION share/transcriber/models)

    if(WIN32)
        find_file(ONNXRUNTIME_RUNTIME_DLL onnxruntime.dll
            HINTS "${ONNXRUNTIME_ROOT}" ENV ONNXRUNTIME_ROOT
            PATH_SUFFIXES lib bin)
        if(ONNXRUNTIME_RUNTIME_DLL)
            install(FILES "${ONNXRUNTIME_RUNTIME_DLL}" DESTINATION bin)
        else()
            message(WARNING
                "The ONNX Runtime DLL was not found for installation. "
                "An ONNX-enabled Windows package will need it supplied separately.")
        endif()
    elseif(UNIX AND NOT APPLE)
        file(REAL_PATH "${ONNXRUNTIME_LIBRARY}" _onnxruntime_real_library)
        get_filename_component(_onnxruntime_library_name
            "${_onnxruntime_real_library}" NAME)
        string(REGEX MATCH "^libonnxruntime\\.so\\.[0-9]+"
            _onnxruntime_soname "${_onnxruntime_library_name}")
        if(_onnxruntime_soname)
            install(FILES "${_onnxruntime_real_library}"
                DESTINATION lib RENAME "${_onnxruntime_soname}")
        else()
            install(FILES "${_onnxruntime_real_library}" DESTINATION lib)
        endif()
        set_property(TARGET transcriber APPEND PROPERTY INSTALL_RPATH "$ORIGIN/../lib")
    endif()

    find_file(ONNXRUNTIME_LICENSE_FILE
        NAMES LICENSE LICENSE.txt
        HINTS "${ONNXRUNTIME_ROOT}" ENV ONNXRUNTIME_ROOT
        NO_DEFAULT_PATH)
    find_file(ONNXRUNTIME_THIRD_PARTY_NOTICES
        NAMES ThirdPartyNotices.txt THIRD_PARTY_NOTICES.txt
        HINTS "${ONNXRUNTIME_ROOT}" ENV ONNXRUNTIME_ROOT
        NO_DEFAULT_PATH)
    if(ONNXRUNTIME_LICENSE_FILE)
        install(FILES "${ONNXRUNTIME_LICENSE_FILE}"
            DESTINATION share/doc/transcriber/third-party/onnxruntime
            RENAME LICENSE.txt)
    else()
        message(WARNING
            "ONNX Runtime license text was not found. "
            "Include it when redistributing an ONNX-enabled build.")
    endif()
    if(ONNXRUNTIME_THIRD_PARTY_NOTICES)
        install(FILES "${ONNXRUNTIME_THIRD_PARTY_NOTICES}"
            DESTINATION share/doc/transcriber/third-party/onnxruntime)
    else()
        message(WARNING
            "ONNX Runtime third-party notices were not found. "
            "Include them when redistributing an ONNX-enabled build.")
    endif()
endif()

set(CPACK_PACKAGE_VENDOR "Transcriber contributors")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY
    "Audio-to-score transcription CLI and optional Windows workstation UI")
include(CPack)
