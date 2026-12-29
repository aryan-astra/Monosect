cmake_minimum_required(VERSION 3.24)

set(MONOSECT_VERSION_FILE "${CMAKE_SOURCE_DIR}/version.txt")
if (NOT EXISTS "${MONOSECT_VERSION_FILE}")
    message(FATAL_ERROR "version.txt not found at repository root: ${MONOSECT_VERSION_FILE}")
endif ()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${MONOSECT_VERSION_FILE}")
file(READ "${MONOSECT_VERSION_FILE}" MONOSECT_VERSION_RAW)
string(STRIP "${MONOSECT_VERSION_RAW}" MONOSECT_VERSION)
if (NOT MONOSECT_VERSION MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)$")
    message(FATAL_ERROR "version.txt must contain MAJOR.MINOR.PATCH (for example: 1.1.0)")
endif ()

project(Monosect VERSION "${MONOSECT_VERSION}" LANGUAGES CXX)

# ---------------------------------------------------------------------------
# Build layout
#
#   monosect_core   platform-neutral core + engine (no GUI, no Windows headers)
#   monosect-cli    command line front end, used for verification and CI
#   monosect-tests  unit tests for the rules that must never regress
#   MonoSect        the Windows GUI application (Windows builds only)
#
# The core is deliberately buildable on Linux and macOS: that is what makes the
# verification harness in tests/harness possible.  The product itself is the
# Windows GUI, and every Windows-only file is marked as such in its header.
# ---------------------------------------------------------------------------

option(MONOSECT_BUILD_GUI "Build the Windows GUI application" ON)
option(MONOSECT_BUILD_INSTALLER "Also build the Windows x64 app with Velopack updates" OFF)
option(MONOSECT_BUILD_TESTS "Build the unit tests and the command line harness" ON)
option(MONOSECT_STRICT_WARNINGS "Treat warnings as errors in the core library" OFF)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if (NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif ()

if (MSVC)
    add_compile_options(/W4 /permissive-)
else ()
    add_compile_options(-Wall -Wextra -Wpedantic)
    if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 13)
        # GCC 12 reports a false positive -Wrestrict from libstdc++'s
        # operator+(const char*, string&&) when it inlines basic_string::_M_replace
        # ("accessing 9223372036854775810 or more bytes ... may overlap").  The
        # diagnostic is emitted in whichever translation unit inlines the helper
        # first, so it moves between files as the code changes and cannot be fixed
        # at one call site.  It is scoped to the compiler versions that produce it;
        # GCC 13 and later, Clang and MSVC do not need it.
        add_compile_options(-Wno-restrict)
    endif ()
endif ()

# Keep debugging information in Debug and RelWithDebInfo. In the portable
# configurations, give the linker individual functions and data to discard.
if (MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    add_compile_options(
        "$<$<AND:$<CONFIG:Release,MinSizeRel>,$<COMPILE_LANGUAGE:C,CXX>>:-Os;-ffunction-sections;-fdata-sections>")
    add_link_options("$<$<CONFIG:Release,MinSizeRel>:-Wl,--gc-sections,-s>")
    # Hashing the pinned media tools is CPU-bound on first launch.
    set_property(SOURCE src/core/Sha256.cpp APPEND PROPERTY COMPILE_OPTIONS "$<$<CONFIG:Release>:-O3>")
endif ()

set(MONOSECT_CORE_SOURCES
    src/core/Result.cpp
    src/core/Bytes.cpp
    src/core/Rational.cpp
    src/core/Json.cpp
    src/core/Utf8Path.cpp
    src/core/Sha256.cpp
    src/core/MediaModel.cpp
    src/core/ProbeParsing.cpp
    src/core/PacketIndex.cpp
    src/core/Constraints.cpp
    src/core/DependencyPin.cpp
    src/core/CapabilityMatrix.cpp
    src/core/ResourcePolicy.cpp
    src/core/SplitPlan.cpp
    src/core/SizeModel.cpp
    src/core/OutputNaming.cpp
    src/core/SplitPlanner.cpp
    src/core/MergePlanner.cpp
    src/core/Verification.cpp
    src/core/JobState.cpp
    src/core/WatchReadiness.cpp
    src/engine/ProcessSupport.cpp
    src/engine/FFprobeService.cpp
    src/engine/FfmpegArgs.cpp
    src/engine/OutputCommitter.cpp
    src/engine/VerificationEngine.cpp
    src/engine/JobRunner.cpp
    src/engine/MergeRunner.cpp
    src/engine/JobStore.cpp
)

# The presentation model and the help text are platform-neutral: they are built
# on Linux too, so the wording rules can be unit-tested (tests/core/UiModelTests.cpp).
add_library(monosect_uimodel STATIC
    src/monitor/SystemMonitor.cpp
    src/monitor/HardwareCapabilities.cpp
    src/ui/UiController.cpp
    src/ui/UiModel.cpp
    src/ui/HelpContent.cpp
)
target_include_directories(monosect_uimodel PUBLIC src)
target_link_libraries(monosect_uimodel PUBLIC monosect_core)

add_library(monosect_core STATIC ${MONOSECT_CORE_SOURCES})
target_include_directories(monosect_core PUBLIC src)
if (MONOSECT_STRICT_WARNINGS)
    target_compile_options(monosect_core PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/WX,-Werror>)
endif ()
target_compile_definitions(monosect_core PUBLIC MONOSECT_VERSION_STR="${PROJECT_VERSION}")

# One pin shared by the application, CI and release packaging.
set(MONOSECT_PIN_FILE "${CMAKE_SOURCE_DIR}/resources/ffmpeg-pin.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${MONOSECT_PIN_FILE}")
file(READ "${MONOSECT_PIN_FILE}" MONOSECT_PIN_JSON)
foreach (variable MONOSECT_FFMPEG_URL MONOSECT_FFMPEG_VERSION MONOSECT_FFMPEG_SHA256
                 MONOSECT_FFMPEG_EXE_SHA256 MONOSECT_FFPROBE_EXE_SHA256)
    string(JSON MONOSECT_PIN_DEFAULT GET "${MONOSECT_PIN_JSON}" "${variable}")
    set(${variable} "${MONOSECT_PIN_DEFAULT}" CACHE STRING "FFmpeg pin: ${variable}")
endforeach ()
# A pinned hash that is not 64 hex characters is a build error, not something the
# runtime discovers later: shipping a "pinned" build with a broken pin would mean
# every user hits the same failure at first run.  The length is checked with
# string(LENGTH) rather than a {64} regex, because CMake's regex flavour does not
# support counted repetition - a check that silently never fires is worse than no
# check at all.
foreach (variable MONOSECT_FFMPEG_SHA256 MONOSECT_FFMPEG_EXE_SHA256 MONOSECT_FFPROBE_EXE_SHA256)
    string(LENGTH "${${variable}}" MONOSECT_PIN_LENGTH)
    if (NOT MONOSECT_PIN_LENGTH EQUAL 0 AND NOT MONOSECT_PIN_LENGTH EQUAL 64)
        message(FATAL_ERROR
            "${variable} is ${MONOSECT_PIN_LENGTH} characters long. It must be 64 hexadecimal "
            "characters, or empty for a developer build.")
    endif ()
    string(REGEX MATCH "^[0-9a-fA-F]+$" MONOSECT_PIN_MATCH "${${variable}}")
    if (NOT MONOSECT_PIN_MATCH STREQUAL "${${variable}}")
        message(FATAL_ERROR "${variable} must contain only hexadecimal characters, or be empty.")
    endif ()
endforeach ()
target_compile_definitions(monosect_core PUBLIC
    MONOSECT_FFMPEG_URL="${MONOSECT_FFMPEG_URL}"
    MONOSECT_FFMPEG_VERSION="${MONOSECT_FFMPEG_VERSION}"
    MONOSECT_FFMPEG_SHA256="${MONOSECT_FFMPEG_SHA256}"
    MONOSECT_FFMPEG_EXE_SHA256="${MONOSECT_FFMPEG_EXE_SHA256}"
    MONOSECT_FFPROBE_EXE_SHA256="${MONOSECT_FFPROBE_EXE_SHA256}"
)

if (WIN32)
    target_sources(monosect_core PRIVATE
        src/engine/win/WindowsProcessRunner.cpp
        src/engine/WatchFolder.cpp
    )
    # bcrypt/shell32/ole32 for the Win32 pieces of the engine.  The presentation
    # model needs pdh for the disk counters (monitor/SystemMonitor.cpp), and
    # because it is a static library that requirement has to be declared *here* -
    # declaring it on the executable is too late, which is what the first Windows
    # build of this tree produced as a pile of undefined Pdh* references.
    target_link_libraries(monosect_core PUBLIC bcrypt shell32 ole32)
    # pdh for the disk and GPU performance counters, dxgi/dxguid for adapter
    # enumeration - which is what makes the GPU name vendor-neutral instead of
    # "nothing, unless the machine happens to be NVIDIA".
    target_link_libraries(monosect_uimodel PUBLIC pdh dxgi dxguid)
else ()
    target_sources(monosect_core PRIVATE src/engine/posix/PosixProcessRunner.cpp)
    find_package(Threads REQUIRED)
    target_link_libraries(monosect_core PUBLIC Threads::Threads)
endif ()

# ---------------------------------------------------------------------------
# Command line harness and tests
# ---------------------------------------------------------------------------
if (MONOSECT_BUILD_TESTS)
    include(CTest)
    add_executable(monosect-cli tests/harness/monosect_cli.cpp)
    target_link_libraries(monosect-cli PRIVATE monosect_core)

    add_executable(monosect-tests
        tests/core/TestMain.cpp
        tests/core/BytesTests.cpp
        tests/core/RationalTests.cpp
        tests/core/JsonTests.cpp
        tests/core/Utf8Tests.cpp
        tests/core/ProbeParsingTests.cpp
        tests/core/PacketIndexTests.cpp
        tests/core/ConstraintsTests.cpp
        tests/core/PlannerTests.cpp
        tests/core/VerificationTests.cpp
        tests/core/VerificationEngineTests.cpp
        tests/core/FfmpegArgsTests.cpp
        tests/core/OutputCommitterTests.cpp
        tests/core/NamingTests.cpp
        tests/core/MergePlannerTests.cpp
        tests/core/JobStoreTests.cpp
        tests/core/JobRunnerTests.cpp
        tests/core/MonitorTests.cpp
        tests/core/UiModelTests.cpp
        tests/core/MotionTests.cpp
        tests/core/UiControllerTests.cpp
        tests/core/DependencyPinTests.cpp
        tests/core/WatchFolderTests.cpp
    )
    target_include_directories(monosect-tests PRIVATE src tests)
    target_link_libraries(monosect-tests PRIVATE monosect_core monosect_uimodel)
    if (WIN32)
        target_sources(monosect-tests PRIVATE tests/core/BootstrapTests.cpp src/engine/FFmpegBootstrap.cpp)
        target_link_libraries(monosect-tests PRIVATE winhttp)
    endif ()

    add_test(NAME monosect-unit-tests COMMAND monosect-tests)
    set_tests_properties(monosect-unit-tests PROPERTIES TIMEOUT 90)

    # The end-to-end suite drives the real FFmpeg tools through monosect-cli and
    # then re-checks every written file with an *independent* checker, so a bug in
    # MonoSect's own verification cannot make the suite pass.  It is written in
    # Python because Python is the only interpreter MonoSect can rely on for this
    # (it is already needed for check_parts.py, and it is the interpreter the
    # FFmpeg fixtures are generated through).  It used to be a bash script, which
    # meant the suite simply could not run on a stock Windows machine - bash is not
    # part of Windows, and the developer's own machine has none.
    find_program(MONOSECT_PYTHON_EXECUTABLE NAMES python3 python)
    if (MONOSECT_PYTHON_EXECUTABLE)
        add_test(NAME monosect-harness-safety
                 COMMAND ${MONOSECT_PYTHON_EXECUTABLE} -B ${CMAKE_SOURCE_DIR}/tests/harness/test_work_directory.py)
    endif ()
    find_program(MONOSECT_FFMPEG_EXECUTABLE ffmpeg)
    find_program(MONOSECT_FFPROBE_EXECUTABLE ffprobe)
    if (MONOSECT_FFMPEG_EXECUTABLE AND MONOSECT_FFPROBE_EXECUTABLE AND MONOSECT_PYTHON_EXECUTABLE)
        add_test(
            NAME monosect-end-to-end
            COMMAND ${CMAKE_COMMAND} -E env
                    "MONOSECT_FFMPEG=${MONOSECT_FFMPEG_EXECUTABLE}"
                    "MONOSECT_FFPROBE=${MONOSECT_FFPROBE_EXECUTABLE}"
                    ${MONOSECT_PYTHON_EXECUTABLE}
                    ${CMAKE_SOURCE_DIR}/tests/harness/end_to_end.py
                    $<TARGET_FILE:monosect-cli>
                    ${CMAKE_CURRENT_BINARY_DIR}/e2e
        )
        set_tests_properties(monosect-end-to-end PROPERTIES TIMEOUT 3600)
    else ()
        message(STATUS "monosect: ffmpeg, ffprobe or python not found - the end-to-end test is not registered")
    endif ()
endif ()

# ---------------------------------------------------------------------------
# The Windows GUI application
# ---------------------------------------------------------------------------
if (NOT WIN32)
    message(STATUS "monosect: not a Windows build - the GUI is skipped (core, CLI and tests are built).")
    return ()
endif ()

if (NOT MONOSECT_BUILD_GUI)
    message(STATUS "monosect: MONOSECT_BUILD_GUI=OFF - the GUI is skipped.")
    return ()
endif ()

if (MSVC)
    message(FATAL_ERROR "The GUI is built with MinGW-w64 g++ (see README.md).")
endif ()

include(FetchContent)

FetchContent_Declare(
    glfw
    GIT_REPOSITORY https://github.com/glfw/glfw.git
    GIT_TAG 7b6aead9fb88b3623e3b3725ebb42670cbe4c579 # GLFW 3.4
)
set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(glfw)

set(IMGUI_DIR "${CMAKE_SOURCE_DIR}/third_party/imgui")
if (NOT EXISTS "${IMGUI_DIR}/imgui.cpp")
    FetchContent_Declare(
        imgui_src
        GIT_REPOSITORY https://github.com/ocornut/imgui.git
        GIT_TAG f401021d5a5d56fe2304056c391e78f81c8d4b8f # ImGui 1.91.5
    )
    FetchContent_MakeAvailable(imgui_src)
    set(IMGUI_DIR "${imgui_src_SOURCE_DIR}")
endif ()

add_library(imgui STATIC
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/backends/imgui_impl_glfw.cpp
    ${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp
)
target_include_directories(imgui PUBLIC ${IMGUI_DIR} ${IMGUI_DIR}/backends)
target_link_libraries(imgui PUBLIC glfw opengl32)
target_compile_definitions(imgui PUBLIC "$<$<CONFIG:Release,MinSizeRel>:IMGUI_DISABLE_DEBUG_TOOLS>")

# The Windows GUI.  Everything here is Windows-only: it is never compiled on the
# development machine.  The decisions it shows live in monosect_uimodel, which is
# compiled and tested everywhere.
set(APP_SOURCES
    src/main.cpp
    src/ui/MainWindow.cpp
    src/ui/Branding.cpp
    src/engine/FFmpegBootstrap.cpp
    resources/Monosect.rc
)

# The resource compiler cannot see CMake's variables, and hardcoding the version in
# two places guarantees they drift.  So the numbers are written out as macros and
# included by resources/Monosect.rc: version.txt stays the single source of truth for
# both the window title and the executable's file properties.
set(MONOSECT_GENERATED_DIR "${CMAKE_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${MONOSECT_GENERATED_DIR}")
file(WRITE "${MONOSECT_GENERATED_DIR}/monosect_version.rc"
"/* Generated by CMake from version.txt.  Do not edit. */\n\
#define MONOSECT_VER_MAJOR ${PROJECT_VERSION_MAJOR}\n\
#define MONOSECT_VER_MINOR ${PROJECT_VERSION_MINOR}\n\
#define MONOSECT_VER_PATCH ${PROJECT_VERSION_PATCH}\n\
#define MONOSECT_VER_STRING \"${MONOSECT_VERSION}\"\n")

function(add_monosect_app target)
    add_executable(${target} ${APP_SOURCES})
    target_include_directories(${target} PRIVATE src "${MONOSECT_GENERATED_DIR}")
    target_link_libraries(${target} PRIVATE monosect_core monosect_uimodel imgui glfw opengl32 gdiplus
        shell32 comdlg32 ole32 pdh)   # folder/file dialogs, ShellExecute, performance counters
    target_compile_options(${target} PRIVATE -march=x86-64-v2 -mtune=generic)
    if (MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        # Include only the runtime code the GUI uses instead of shipping three
        # complete compiler DLLs. Windows APIs and the OpenGL driver stay dynamic.
        target_link_options(${target} PRIVATE "$<$<CONFIG:Release,MinSizeRel>:-static>")
    endif ()
    set_target_properties(${target} PROPERTIES OUTPUT_NAME Monosect WIN32_EXECUTABLE ON VERSION "${PROJECT_VERSION}")

    if (target STREQUAL "MonosectOffline")
        target_compile_definitions(${target} PRIVATE MONOSECT_OFFLINE=1)
        target_link_libraries(${target} PRIVATE shlwapi)
        return()
    endif ()
    target_link_libraries(${target} PRIVATE winhttp)
    foreach (asset IN ITEMS Monosect-icon-square.png Monosect-full-logo.png)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_SOURCE_DIR}/${asset}" "$<TARGET_FILE_DIR:${target}>/${asset}")
    endforeach ()
endfunction()

add_monosect_app(Monosect)
if (MONOSECT_BUILD_INSTALLER)
    add_monosect_app(MonosectInstalled)
    set_target_properties(MonosectInstalled PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/installed")
    include(cmake/Velopack.cmake)
endif ()

# Opt-in local build only. Public package stages always use the regular targets.
set(MONOSECT_OFFLINE_TOOLS "" CACHE PATH "Directory with pinned ffmpeg.exe and ffprobe.exe for a standalone EXE")
if (MONOSECT_OFFLINE_TOOLS)
    set(offline_files "${CMAKE_SOURCE_DIR}/Monosect-icon-square.png" "${CMAKE_SOURCE_DIR}/Monosect-full-logo.png")
    foreach (tool IN ITEMS ffmpeg ffprobe)
        set(binary "${MONOSECT_OFFLINE_TOOLS}/${tool}.exe")
        string(TOUPPER "${tool}" key)
        file(SHA256 "${binary}" digest)
        if (NOT digest STREQUAL MONOSECT_${key}_EXE_SHA256)
            message(FATAL_ERROR "Cannot embed ${tool}.exe: SHA-256 does not match the configured pin")
        endif ()
        list(APPEND offline_files "${binary}")
    endforeach ()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${offline_files})
    set(offline_rc "${MONOSECT_GENERATED_DIR}/Offline.rc")
    configure_file(resources/Offline.rc.in "${offline_rc}" @ONLY)
    set_property(SOURCE "${offline_rc}" PROPERTY OBJECT_DEPENDS "${offline_files}")
    add_monosect_app(MonosectOffline)
    target_sources(MonosectOffline PRIVATE "${offline_rc}")
    set_target_properties(MonosectOffline PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/offline")
    if (MONOSECT_BUILD_TESTS)
        add_test(NAME monosect-offline-startup
            COMMAND ${CMAKE_COMMAND} "-DAPP=$<TARGET_FILE:MonosectOffline>"
                "-DPINS=${MONOSECT_PIN_FILE}" -P "${CMAKE_SOURCE_DIR}/tests/OfflineStartup.cmake")
    endif ()
endif ()
