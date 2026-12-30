cmake_minimum_required(VERSION 3.24)
project(mayag VERSION 0.1.0 LANGUAGES CXX
        DESCRIPTION "A GPU UI framework for C++26")

# ─────────────────────────────────────────────────────────────────────────
# Compiler cache (ccache / sccache)
#
# mayag is header-only in the parts that matter, so touching one header in
# include/mayag/app/ recompiles every example and test that includes it —
# and app.hpp is included by all of them. Most of those recompiles produce
# byte-identical preprocessed input, because the edit was in a different
# part of the header. ccache keys on CONTENT, so they become cache hits
# instead of 30-second rebuilds.
#
# Impossible to get wrong: with neither tool installed the launcher is not
# set and the build is exactly as before. Opt out with
# -DMAYAG_COMPILER_CACHE=OFF; a user-set *_COMPILER_LAUNCHER always wins.
# ─────────────────────────────────────────────────────────────────────────
option(MAYAG_COMPILER_CACHE "Use ccache/sccache as the compiler launcher when available" ON)
if(MAYAG_COMPILER_CACHE AND NOT CMAKE_CXX_COMPILER_LAUNCHER)
    find_program(MAYAG_CCACHE NAMES ccache sccache)
    if(MAYAG_CCACHE)
        get_filename_component(mayag_cache_name "${MAYAG_CCACHE}" NAME_WE)
        if(mayag_cache_name STREQUAL "ccache")
            # The shared PCH makes ccache refuse EVERY consumer ("could not
            # use precompiled header") unless time_macros/pch_defines
            # sloppiness is on, and then 85% of the build was uncacheable.
            # Set here, through the launcher, so the user's ccache.conf is
            # untouched. Safe: the PCH is built with -fno-pch-timestamp and
            # no mayag header expands __DATE__/__TIME__.
            set(mayag_launcher ${CMAKE_COMMAND} -E env
                "CCACHE_SLOPPINESS=pch_defines,time_macros,include_file_mtime,include_file_ctime"
                ${MAYAG_CCACHE})
        else()
            set(mayag_launcher ${MAYAG_CCACHE})
        endif()
        set(CMAKE_C_COMPILER_LAUNCHER   "${mayag_launcher}" CACHE STRING "" FORCE)
        set(CMAKE_CXX_COMPILER_LAUNCHER "${mayag_launcher}" CACHE STRING "" FORCE)
        message(STATUS "mayag: compiler cache enabled (${MAYAG_CCACHE})")
    else()
        message(STATUS "mayag: no ccache/sccache found — install ccache to make "
                       "header edits rebuild in seconds (pacman/apt/brew install ccache)")
    endif()
endif()

# ── the platform, decided once ───────────────────────────────────────────
# The build's OS: apple | windows | freedesktop (Linux, FreeBSD) | other --
# ASKED of jaal/meta/target.hpp (cmake/JaalTarget.cmake compiles a one-line
# check against it), so the build and the C++ cannot disagree about what
# the platform is. Everything below -- the backend table, the linker, the
# sanitizer and test choices -- reads MAYAG_SYSTEM; nothing re-derives it
# from APPLE / WIN32 / CMAKE_SYSTEM_NAME.
# The jaal tree mayag builds on: its own submodule, unless a project above
# shares one (an app on both mayag and another jaal library builds jaal once).
set(MAYAG_JAAL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/jaal" CACHE PATH "The jaal source tree mayag builds on")
include(${MAYAG_JAAL_DIR}/cmake/JaalTarget.cmake)
jaal_target_is(JAAL_OS_APPLE _mayag_apple)
jaal_target_is(JAAL_OS_WINDOWS _mayag_windows)
jaal_target_is(JAAL_OS_FREEDESKTOP _mayag_freedesktop)
jaal_target_is(JAAL_OS_ANDROID _mayag_android)
if(_mayag_apple)
    set(MAYAG_SYSTEM apple)
elseif(_mayag_windows)
    set(MAYAG_SYSTEM windows)
elseif(_mayag_android)   # (before the desktops: it is a Linux too)
    set(MAYAG_SYSTEM android)
elseif(_mayag_freedesktop)
    set(MAYAG_SYSTEM freedesktop)
else()
    set(MAYAG_SYSTEM other)
endif()
# published: an app that adds mayag reads the same answer for its own build
set(MAYAG_SYSTEM ${MAYAG_SYSTEM} CACHE INTERNAL "apple | windows | android | freedesktop | other")

# ───────────────────────────────────────────────────────────────────────
# Fast linker (mold, else lld) for mayag's own examples and tests
#
# ~65 executables, each linking the same large objects. mold links them in a
# fraction of GNU ld's time. Only set when the user picked no linker (CMake's
# CMAKE_LINKER_TYPE or -fuse-ld in their flags), and only for ELF.
# ───────────────────────────────────────────────────────────────────────
option(MAYAG_FAST_LINKER "Link mayag's examples/tests with mold or lld when available" ON)
set(MAYAG_LINK_FLAG "")
if(MAYAG_FAST_LINKER AND NOT MAYAG_SYSTEM MATCHES "apple|windows" AND NOT CMAKE_LINKER_TYPE
   AND NOT CMAKE_EXE_LINKER_FLAGS MATCHES "fuse-ld")
    find_program(MAYAG_MOLD mold)
    find_program(MAYAG_LLD ld.lld)
    if(MAYAG_MOLD)
        set(MAYAG_LINK_FLAG "-fuse-ld=mold")
    elseif(MAYAG_LLD AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        set(MAYAG_LINK_FLAG "-fuse-ld=lld")
    endif()
    if(MAYAG_LINK_FLAG)
        add_link_options(${MAYAG_LINK_FLAG})
        message(STATUS "mayag: linking with ${MAYAG_LINK_FLAG}")
    endif()
endif()

# ─────────────────────────────────────────────────────────────────────────
# Standard
#
# mayag uses C++26 for user-generated static_assert messages (P2741), which
# is what turns a DSL misuse into an English sentence instead of a template
# dump. MSVC's C++26 mode is not there yet, so it falls back to C++23 and the
# diagnostics degrade to a generic message — everything else works.
# ─────────────────────────────────────────────────────────────────────────
# A CMake older than the compiler (CMake 3.31 + AppleClang 21) doesn't list
# cxx_std_26 even though the compiler takes -std=c++2c; requiring the
# feature is then a hard configure error. Probe the flag and pass it
# directly instead (the same treatment jaal gives itself).
set(MAYAG_STD_FLAG "")
if(MSVC)
    set(CMAKE_CXX_STANDARD 23)
elseif("cxx_std_26" IN_LIST CMAKE_CXX_COMPILE_FEATURES)
    set(CMAKE_CXX_STANDARD 26)
else()
    set(CMAKE_CXX_STANDARD 23)
    include(CheckCXXCompilerFlag)
    check_cxx_compiler_flag("-std=c++2c" MAYAG_HAS_CXX2C)
    if(MAYAG_HAS_CXX2C)
        set(MAYAG_STD_FLAG "-std=c++2c")
    endif()
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS
                 Debug Release RelWithDebInfo MinSizeRel)
endif()

# ─────────────────────────────────────────────────────────────────────────
# Options
# ─────────────────────────────────────────────────────────────────────────
option(MAYAG_BUILD_EXAMPLES "Build the examples"           ON)
option(MAYAG_BUILD_TESTS    "Build the test suite"         ON)
# Memory safety: build everything with AddressSanitizer + UBSan, and run the
# test suite under them (use-after-free, overflow, leaks, undefined behaviour).
# Its own build tree:  cmake -B build-asan -DMAYAG_SANITIZE=ON && ctest.
# Leaks inside system libraries (dbus, the Vulkan driver) are suppressed by
# tests/lsan.supp, by library -- never a leak through mayag's own code.
option(MAYAG_SANITIZE "Build and test under AddressSanitizer + UBSan" OFF)
if(MAYAG_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()
# Vulkan is the default GPU backend everywhere except Apple (which uses Metal).
# Like the Wayland backend it links NOTHING: libvulkan is dlopen'd at runtime
# and the ABI is transcribed by hand, so there is no Vulkan SDK build
# dependency and a binary built with it still runs where Vulkan is absent (it
# falls back to the software rasteriser). ON by default so the GPU path is the
# default on every platform.
# Which platform backend belongs to which OS (MAYAG_SYSTEM, decided at the
# top). Every option default below and every "requires" check reads this.
#                       backend   builds on                       ON by default
set(_mayag_platform_backends
    "VULKAN|windows,android,freedesktop,other|ON"
    "METAL|apple|ON"
    "D3D12|windows|OFF"
    "COCOA|apple|ON"
    "UIKIT|apple|OFF"
    "WAYLAND|freedesktop|ON"
    "WIN32|windows|ON"
    "ANDROID|android|ON")
# option(MAYAG_WITH_<B>) defaults ON where the table says so (and only on a
# system it builds on); mayag_check_platform_backends() fails an explicit ON
# anywhere else, after the options are read.
function(mayag_platform_option backend doc)
    set(on OFF)
    foreach(row ${_mayag_platform_backends})
        string(REPLACE "|" ";" row "${row}")
        list(GET row 0 b)
        list(GET row 1 systems)
        list(GET row 2 dflt)
        string(REPLACE "," ";" systems "${systems}")
        if(b STREQUAL backend AND MAYAG_SYSTEM IN_LIST systems)
            set(on ${dflt})
        endif()
    endforeach()
    option(MAYAG_WITH_${backend} "${doc}" ${on})
endfunction()
function(mayag_check_platform_backends)
    foreach(row ${_mayag_platform_backends})
        string(REPLACE "|" ";" row "${row}")
        list(GET row 0 b)
        list(GET row 1 systems)
        string(REPLACE "," ";" systems "${systems}")
        if(MAYAG_WITH_${b} AND NOT MAYAG_SYSTEM IN_LIST systems)
            string(REPLACE ";" ", " systems "${systems}")
            message(FATAL_ERROR "mayag: MAYAG_WITH_${b} builds on ${systems}, not ${MAYAG_SYSTEM}.")
        endif()
    endforeach()
endfunction()

mayag_platform_option(VULKAN "Build the Vulkan backend")

# mayag is a GPU framework, so the GPU backend is ON wherever the platform
# has one. The software rasteriser does not go away — it is the reference
# every GPU result is diffed against, and the fallback when a machine has no
# device — but it stops being what apps get by DEFAULT.
#
# The measured difference is not marginal. Same 303-instance draw list, same
# process, M1: 4.96 ms of CPU at 2000x1440 and 14.07 ms at 4K on the CPU
# path, versus 0.04 ms on Metal at both. Shipping the 350x-slower default
# because it is the safer-sounding one would be the wrong trade for a
# framework whose whole design — one SDF kernel, one instance struct, one
# draw call per batch — exists to feed a GPU.
mayag_platform_option(METAL "Build the Metal backend")
mayag_platform_option(ANDROID "Build the Android window backend")
mayag_platform_option(D3D12 "Build the D3D12 backend")
option(MAYAG_WITH_WEBGPU    "Build the WebGPU backend"     OFF)
option(MAYAG_WITH_OPENGL    "Build the OpenGL backend"     OFF)

# Windowing. Without a window backend mayag still builds and RUNS — the
# headless platform is always available, which is what lets the full app
# runtime be tested on a build server with no display. Default ON where a
# native windowing system exists.
mayag_platform_option(COCOA "Build the macOS window backend")
mayag_platform_option(UIKIT "Build the iOS window backend (instead of COCOA)")

# Wayland is the native Linux/BSD backend. It is ON by default because it
# costs nothing to enable: the client library is resolved with dlopen() at
# RUNTIME, so there is no build-time dependency, nothing to find_package, and
# a binary built with it still runs on a machine with no Wayland at all (the
# loader fails, open() returns nullopt, and the app falls back to headless).
mayag_platform_option(WAYLAND "Build the Wayland window backend")

# Win32 is the native Windows backend, and like Wayland it costs nothing to
# enable: it talks to user32/gdi32, which are present on every Windows, and
# the APIs that are not (per-monitor DPI v2) are resolved with GetProcAddress
# so one binary still runs on older builds.
mayag_platform_option(WIN32 "Build the Windows window backend")
mayag_check_platform_backends()

# `-march=native` bakes the BUILD host's microarchitecture into the binary and
# SIGILLs on any older chip. Fine for local dev, never for a shipped artifact,
# so it is opt-in rather than a Release default.
option(MAYAG_NATIVE_TUNING  "Tune for the build host (NOT portable)" OFF)

# ─────────────────────────────────────────────────────────────────────────
# The library
#
# mayag is header-only. There is no .cpp to link, no ABI to match, and no
# build-order dependency — you can drop `include/` into a project and be done.
# ─────────────────────────────────────────────────────────────────────────
add_library(mayag INTERFACE)
add_library(mayag::mayag ALIAS mayag)

target_include_directories(mayag INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)

if(NOT MSVC AND "cxx_std_26" IN_LIST CMAKE_CXX_COMPILE_FEATURES)
    target_compile_features(mayag INTERFACE cxx_std_26)
else()
    target_compile_features(mayag INTERFACE cxx_std_23)
    if(MAYAG_STD_FLAG)
        target_compile_options(mayag INTERFACE ${MAYAG_STD_FLAG})
    endif()
endif()

# jaal (third_party/jaal) is the runtime: the loop, timers, tasks, streams
# and the OS waiting. mayag is a jaal host that draws.
if(NOT EXISTS "${MAYAG_JAAL_DIR}/CMakeLists.txt")
    message(FATAL_ERROR "mayag: ${MAYAG_JAAL_DIR} is missing. Run: git submodule update --init (or set MAYAG_JAAL_DIR)")
endif()
if(NOT TARGET jaal::jaal)   # a project above may have added the shared jaal already
    add_subdirectory(${MAYAG_JAAL_DIR} ${CMAKE_CURRENT_BINARY_DIR}/jaal EXCLUDE_FROM_ALL)
endif()
target_link_libraries(mayag INTERFACE jaal::jaal)

# ── backend feature macros ───────────────────────────────────────────────
if(MAYAG_WITH_ANDROID)
    target_link_libraries(mayag INTERFACE android log)
endif()
foreach(backend VULKAN METAL D3D12 WEBGPU OPENGL COCOA UIKIT WAYLAND WIN32 ANDROID)
    if(MAYAG_WITH_${backend})
        target_compile_definitions(mayag INTERFACE MAYAG_WITH_${backend})
    endif()
endforeach()

# ── windowing ────────────────────────────────────────────────────────────
#
# The Cocoa backend talks to AppKit through the Objective-C runtime C API
# rather than through an .mm file, which is what keeps mayag header-only.
# It links Cocoa + CoreGraphics; both ship with every macOS.
if(MAYAG_WITH_COCOA)
    find_library(COCOA_LIB Cocoa REQUIRED)
    find_library(COREGRAPHICS_LIB CoreGraphics REQUIRED)
    target_link_libraries(mayag INTERFACE ${COCOA_LIB} ${COREGRAPHICS_LIB} objc)
endif()

# The Wayland backend links libdl and libpthread only — NOT libwayland-client.
# Every Wayland symbol is resolved through dlopen/dlsym at startup, so mayag
# keeps its "depends on nothing" property: no wayland-scanner, no generated
# protocol sources, no version skew between the headers on the build machine
# and the .so on the user's.
if(MAYAG_WITH_WAYLAND)
    find_package(Threads REQUIRED)
    target_link_libraries(mayag INTERFACE ${CMAKE_DL_LIBS} Threads::Threads)
endif()

# The Win32 backend needs the window manager (user32), the blitter (gdi32)
# and the input method (imm32). All three ship with Windows itself, so there
# is nothing to find_package and no redistributable.
if(MAYAG_WITH_WIN32)
    target_link_libraries(mayag INTERFACE user32 gdi32 imm32 shell32 d2d1 dwrite)   # shell32: files dropped from Explorer (DragAcceptFiles)
    # Keep <windows.h> from defining `min`/`max` and the legacy `near`/`far`
    # memory-model keywords, which collide with ordinary C++ identifiers.
    target_compile_definitions(mayag INTERFACE WIN32_LEAN_AND_MEAN NOMINMAX
                                               _WIN32_WINNT=0x0A00 WINVER=0x0A00)
endif()

# MSVC reads a source in the system code page unless told otherwise, and
# mayag's literals (and its users') are UTF-8 -- glyphs, box drawing, arrows:
# cp1252 turned them into '?' (C4566). /bigobj: a widget test instantiates
# past the 65k sections of the default object format (C1128).
if(MSVC)
    target_compile_options(mayag INTERFACE /utf-8 /bigobj)
else()
    # The same pixels on every machine: a*b+c is a multiply and an add, each
    # rounded, unless the source says fma. GCC fuses them where the CPU has
    # the instruction (arm64 always: seven pixels of an Oklch gradient came out
    # a step off on macOS; x86-64 with -mfma the same seven).
    target_compile_options(mayag INTERFACE -ffp-contract=off)
endif()

# ── warnings ─────────────────────────────────────────────────────────────
if(MSVC)
    set(MAYAG_WARNINGS /W4 /permissive-)
else()
    set(MAYAG_WARNINGS
        -Wall -Wextra -Wpedantic
        -Wshadow                 # a shadowed `size` in layout code is a real bug
        -Wconversion             # float/int narrowing matters in a geometry lib
        -Wno-sign-conversion     # too noisy against std::size_t indexing
        -Wnon-virtual-dtor
        -Wdouble-promotion       # accidental float->double in a hot pixel loop
        # GCC (unlike clang) warns when a DESIGNATED initializer omits a
        # member that has a default -- `Spec{.key = k, .kind = Kind::choice}`.
        # Omitting defaulted members is the point of designated init, and
        # spelling every one out would make each call site restate the
        # struct. A member WITHOUT a default is still value-initialised.
        -Wno-missing-field-initializers)
endif()

if(MAYAG_NATIVE_TUNING AND NOT MSVC)
    include(CheckCXXCompilerFlag)
    check_cxx_compiler_flag("-march=native" MAYAG_HAS_MARCH_NATIVE)
    if(MAYAG_HAS_MARCH_NATIVE)
        target_compile_options(mayag INTERFACE $<$<CONFIG:Release>:-march=native>)
    endif()
endif()

# ─────────────────────────────────────────────────────────────────────────
# Platform backends
# ─────────────────────────────────────────────────────────────────────────
if(MAYAG_WITH_METAL)
    find_library(METAL_LIB Metal REQUIRED)
    find_library(QUARTZCORE_LIB QuartzCore REQUIRED)
    find_library(FOUNDATION_LIB Foundation REQUIRED)
    target_link_libraries(mayag INTERFACE ${METAL_LIB} ${QUARTZCORE_LIB} ${FOUNDATION_LIB})
endif()

# The Vulkan backend links libdl only — NOT libvulkan. Every Vulkan symbol is
# resolved through dlopen/dlsym at startup and the ABI is redeclared by hand,
# so there is no Vulkan SDK build dependency, no header/loader version skew,
# and a Vulkan-enabled binary still runs on a box with no Vulkan (it falls
# back to software). The one shader is compiled to SPIR-V at configure time
# when glslc is available; the result is checked in, so a build with no shader
# compiler still has a working GPU path.
if(MAYAG_WITH_VULKAN)
    find_package(Threads REQUIRED)
    target_link_libraries(mayag INTERFACE ${CMAKE_DL_LIBS} Threads::Threads)

    find_program(MAYAG_GLSLC NAMES glslc glslcValidator)
    if(MAYAG_GLSLC)
        find_package(Python3 COMPONENTS Interpreter QUIET)
        if(Python3_Interpreter_FOUND)
            # Transpile render/kernel.hpp -> every shader dialect + SPIR-V.
            #
            # This is a BUILD STEP with a real dependency on the kernel, not a
            # configure-time convenience: editing kernel.hpp regenerates every
            # backend's shader on the next build, automatically. The previous
            # arrangement ran once at configure time and only WARNED on
            # failure, which is how the checked-in SPIR-V silently drifted
            # behind its own source and shipped shaders nobody had reviewed.
            #
            # If codegen fails the BUILD fails. A shader that does not match
            # kernel.hpp must never reach a GPU.
            set(MAYAG_SHADER_HEADER
                ${CMAKE_CURRENT_SOURCE_DIR}/include/mayag/render/shader_generated.hpp)
            add_custom_command(
                OUTPUT ${MAYAG_SHADER_HEADER}
                COMMAND ${Python3_EXECUTABLE}
                        ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_shaders.py
                        ${MAYAG_GLSLC}
                        ${MAYAG_SHADER_HEADER}
                DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/include/mayag/render/kernel.hpp
                        ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_shaders.py
                COMMENT "mayag: transpiling render/kernel.hpp -> shaders + SPIR-V"
                VERBATIM)
            add_custom_target(mayag_shaders DEPENDS ${MAYAG_SHADER_HEADER})
            # INTERFACE libraries carry dependencies to their consumers, so
            # every example/test that links mayag regenerates the shaders first.
            add_dependencies(mayag mayag_shaders)
        else()
            message(WARNING "mayag: no Python3; shaders cannot be regenerated "
                            "from kernel.hpp (using the checked-in header)")
        endif()
    else()
        message(STATUS "mayag: no glslc; using the checked-in generated shaders")
    endif()
endif()

if(MAYAG_WITH_D3D12)
    target_link_libraries(mayag INTERFACE d3d12 dxgi d3dcompiler)
endif()

if(MAYAG_WITH_OPENGL)
    find_package(OpenGL REQUIRED)
    target_link_libraries(mayag INTERFACE OpenGL::GL)
endif()

# ─────────────────────────────────────────────────────────────────────────
# Examples
# ─────────────────────────────────────────────────────────────────────────
if(MAYAG_BUILD_EXAMPLES)
    file(GLOB MAYAG_EXAMPLES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/examples/*.cpp")
    # video.cpp needs ffmpeg and is built separately below, only if it is
    # present. mayag itself takes no dependencies; an example is allowed to,
    # as long as its absence costs nothing.
    list(REMOVE_ITEM MAYAG_EXAMPLES "${CMAKE_CURRENT_SOURCE_DIR}/examples/video.cpp")
    foreach(example_src ${MAYAG_EXAMPLES})
        get_filename_component(example_name ${example_src} NAME_WE)
        add_executable(mayag_${example_name} ${example_src})
        target_link_libraries(mayag_${example_name} PRIVATE mayag)
        # Examples share examples/harness.hpp, which gives each of them
        # --window / --png / --headless from one main().
        target_include_directories(mayag_${example_name}
                                   PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples)
        target_compile_options(mayag_${example_name} PRIVATE ${MAYAG_WARNINGS})
        set_target_properties(mayag_${example_name} PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/examples")
    endforeach()

    # ── the one example with a dependency ────────────────────────────
    #
    # video.cpp plays a real file through ffmpeg. It exists to show that
    # decoding is ORDINARY APPLICATION WORK -- a Sub::source producing frames,
    # Cmd::upload_image showing them -- and that mayag needs no special support
    # for it. Nothing in the library links against libav; if it is missing,
    # this example is skipped and everything else builds exactly as before.
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(FFMPEG QUIET IMPORTED_TARGET
                          libavcodec libavformat libavutil libswscale)
    endif()
    if(TARGET PkgConfig::FFMPEG)
        add_executable(mayag_video "${CMAKE_CURRENT_SOURCE_DIR}/examples/video.cpp")
        target_link_libraries(mayag_video PRIVATE mayag PkgConfig::FFMPEG)
        target_include_directories(mayag_video
                                   PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples)
        target_compile_options(mayag_video PRIVATE ${MAYAG_WARNINGS})
        set_target_properties(mayag_video PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/examples")
        message(STATUS "mayag: ffmpeg found, building the video example")
    else()
        message(STATUS "mayag: no ffmpeg, skipping the video example")
    endif()
endif()

# ─────────────────────────────────────────────────────────────────────────
# Tests
# ─────────────────────────────────────────────────────────────────────────
if(MAYAG_BUILD_TESTS)
    enable_testing()
    if(MAYAG_SANITIZE)
        # Every test in this tree runs with these (set per test below).
        set(MAYAG_SANITIZE_ENV "ASAN_OPTIONS=detect_leaks=1:abort_on_error=1"
            "LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tests/lsan.supp"
            "UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1")
    endif()

    # Rendering: numeric kernels, layout arithmetic, and real pixels.
    add_executable(mayag_tests tests/test_mayag.cpp)
    target_link_libraries(mayag_tests PRIVATE mayag)
    target_compile_options(mayag_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_tests COMMAND mayag_tests)
    set_tests_properties(mayag_tests PROPERTIES TIMEOUT 120)

    # Frame pacing: every rule window_host schedules frames with, driven
    # through jittered wake-ups -- a refresh without its frame fails the build.
    add_executable(mayag_pacing_tests tests/test_pacing.cpp)
    target_link_libraries(mayag_pacing_tests PRIVATE mayag)
    target_compile_options(mayag_pacing_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_pacing_tests COMMAND mayag_pacing_tests)

    # Fingers as events, and what the system draws over a phone's window.
    add_executable(mayag_touch_tests tests/test_touch.cpp)
    target_link_libraries(mayag_touch_tests PRIVATE mayag)
    target_compile_options(mayag_touch_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_touch_tests COMMAND mayag_touch_tests)
    add_executable(mayag_touch_widget_tests tests/test_touch_widgets.cpp)
    target_link_libraries(mayag_touch_widget_tests PRIVATE mayag)
    target_compile_options(mayag_touch_widget_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_touch_widget_tests COMMAND mayag_touch_widget_tests)

    # Our stand-in for the macOS window shadow, against the system's profile.
    add_executable(mayag_window_shadow_tests tests/test_window_shadow.cpp)
    target_link_libraries(mayag_window_shadow_tests PRIVATE mayag)
    target_compile_options(mayag_window_shadow_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_window_shadow_tests COMMAND mayag_window_shadow_tests)

    # The world can't stall the UI: world effects run on the host's lane.
    add_executable(mayag_world_lane_tests tests/test_world_lane.cpp)
    target_link_libraries(mayag_world_lane_tests PRIVATE mayag)
    target_compile_options(mayag_world_lane_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_world_lane_tests COMMAND mayag_world_lane_tests)

    # What every window backend shares (platform/keys.hpp, photon.hpp):
    # tested headless, on every platform, not only where the backend runs.
    add_executable(mayag_platform_shared_tests tests/test_platform_shared.cpp)
    target_link_libraries(mayag_platform_shared_tests PRIVATE mayag)
    target_compile_options(mayag_platform_shared_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_platform_shared_tests COMMAND mayag_platform_shared_tests)

    # The cascade: inheritance, state variants, tokens, transitions. Mostly
    # pure style resolution, plus one live headless app; never a display.
    add_executable(mayag_cascade_tests tests/test_cascade.cpp)
    target_link_libraries(mayag_cascade_tests PRIVATE mayag)
    target_compile_options(mayag_cascade_tests PRIVATE ${MAYAG_WARNINGS})
    target_compile_definitions(mayag_cascade_tests PRIVATE MAYAG_PLATFORM_HEADLESS)
    add_test(NAME mayag_cascade_tests COMMAND mayag_cascade_tests)

    # The type scale: its rules over every base size, and its tokens.
    add_executable(mayag_type_tests tests/test_type.cpp)
    target_link_libraries(mayag_type_tests PRIVATE mayag)
    target_compile_options(mayag_type_tests PRIVATE ${MAYAG_WARNINGS})
    target_compile_definitions(mayag_type_tests PRIVATE MAYAG_PLATFORM_HEADLESS)
    add_test(NAME mayag_type_tests COMMAND mayag_type_tests)

    # The text editor widget: round trips, indentation, keymap, find.
    add_executable(mayag_text_editor_tests tests/test_text_editor.cpp)
    target_link_libraries(mayag_text_editor_tests PRIVATE mayag)
    target_compile_options(mayag_text_editor_tests PRIVATE ${MAYAG_WARNINGS})
    target_compile_definitions(mayag_text_editor_tests PRIVATE MAYAG_PLATFORM_HEADLESS)
    add_test(NAME mayag_text_editor_tests COMMAND mayag_text_editor_tests)

    # The widget boundary (mayag.hpp includes no widget; nothing outside
    # widget/ includes one; widget/all.hpp is complete) and the DSL's
    # dynamic children.
    add_executable(mayag_widget_header_tests tests/test_widget_headers.cpp)
    target_link_libraries(mayag_widget_header_tests PRIVATE mayag)
    target_compile_options(mayag_widget_header_tests PRIVATE ${MAYAG_WARNINGS})
    target_compile_definitions(mayag_widget_header_tests PRIVATE MAYAG_PLATFORM_HEADLESS
        MAYAG_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME mayag_widget_header_tests COMMAND mayag_widget_header_tests)

    # Inline event handlers (on_click, on_slide, on_enter ...) through the
    # real host and kernel, headless.
    add_executable(mayag_handler_tests tests/test_handlers.cpp)
    target_link_libraries(mayag_handler_tests PRIVATE mayag)
    target_compile_options(mayag_handler_tests PRIVATE ${MAYAG_WARNINGS})
    target_compile_definitions(mayag_handler_tests PRIVATE MAYAG_PLATFORM_HEADLESS)
    add_test(NAME mayag_handler_tests COMMAND mayag_handler_tests)

    # Deterministic simulation: the real host + kernel on jaal's seeded
    # world (simulated time, seeded task latencies, fault injection).
    add_executable(mayag_simulate_tests tests/test_simulate.cpp)
    target_link_libraries(mayag_simulate_tests PRIVATE mayag)
    target_compile_options(mayag_simulate_tests PRIVATE ${MAYAG_WARNINGS})
    target_compile_definitions(mayag_simulate_tests PRIVATE MAYAG_PLATFORM_HEADLESS)
    add_test(NAME mayag_simulate_tests COMMAND mayag_simulate_tests)

    # The real host's frame schedule on a one-deep (Win32) queue, timers
    # waking late: an owed frame is drawn, owes_frame() agrees with
    # frame_due(), and the loop never spins.
    add_executable(mayag_frame_due_tests tests/test_frame_due.cpp)
    target_link_libraries(mayag_frame_due_tests PRIVATE mayag)
    target_compile_options(mayag_frame_due_tests PRIVATE ${MAYAG_WARNINGS})
    target_compile_definitions(mayag_frame_due_tests PRIVATE MAYAG_PLATFORM_HEADLESS)
    add_test(NAME mayag_frame_due_tests COMMAND mayag_frame_due_tests)

    # Themes: numeric tokens, derive/lerp/validate, widget sheets, subtree
    # themes, theme motion, and perf budgets on the hot paths.
    add_executable(mayag_theme_tests tests/test_theme.cpp)
    target_link_libraries(mayag_theme_tests PRIVATE mayag)
    target_compile_options(mayag_theme_tests PRIVATE ${MAYAG_WARNINGS})
    target_compile_definitions(mayag_theme_tests PRIVATE MAYAG_PLATFORM_HEADLESS)
    add_test(NAME mayag_theme_tests COMMAND mayag_theme_tests)
    # It asserts a wall-clock cascade budget (ns/node): run alone, as
    # reactive_headless does, or a parallel ctest load fails it (~100 ns/node
    # alone, 400+ beside -j8 builds).
    set_tests_properties(mayag_theme_tests PROPERTIES RUN_SERIAL TRUE)

    # The window host on jaal, driven through the headless platform. It is the
    # same host run<P>() uses on a real window.
    add_executable(mayag_app_tests tests/test_app.cpp)
    target_link_libraries(mayag_app_tests PRIVATE mayag)
    target_compile_options(mayag_app_tests PRIVATE ${MAYAG_WARNINGS})
    # Force headless even on a machine with a window server: a test must never
    # depend on a display being present.
    target_compile_definitions(mayag_app_tests PRIVATE MAYAG_PLATFORM_HEADLESS)
    add_test(NAME mayag_app_tests COMMAND mayag_app_tests)

    # Every scrolling widget is O(screen), not O(data): node counts at 100 vs
    # 10000 items, and DrawList stays linear under nested backdrops.
    add_executable(mayag_widget_scaling_tests tests/test_widget_scaling.cpp)
    target_link_libraries(mayag_widget_scaling_tests PRIVATE mayag)
    target_compile_options(mayag_widget_scaling_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_widget_scaling_tests COMMAND mayag_widget_scaling_tests)
    add_executable(mayag_widget_behaviour_tests tests/test_widget_behaviour.cpp)
    target_link_libraries(mayag_widget_behaviour_tests PRIVATE mayag)
    target_compile_options(mayag_widget_behaviour_tests PRIVATE ${MAYAG_WARNINGS})
    target_compile_definitions(mayag_widget_behaviour_tests PRIVATE MAYAG_PLATFORM_HEADLESS)
    add_test(NAME mayag_widget_behaviour_tests COMMAND mayag_widget_behaviour_tests)

    add_executable(mayag_memo_tests tests/test_memo.cpp)
    target_link_libraries(mayag_memo_tests PRIVATE mayag)
    target_compile_options(mayag_memo_tests PRIVATE ${MAYAG_WARNINGS})
    target_compile_definitions(mayag_memo_tests PRIVATE MAYAG_PLATFORM_HEADLESS)
    add_test(NAME mayag_memo_tests COMMAND mayag_memo_tests)

    # The font engine, exercised against the REAL fonts on the machine:
    # ~1300 system faces swept, plus 400 fuzzed/corrupted files that must be
    # rejected without crashing.
    add_executable(mayag_font_tests tests/test_font.cpp)
    target_link_libraries(mayag_font_tests PRIVATE mayag)
    target_compile_options(mayag_font_tests PRIVATE ${MAYAG_WARNINGS})
    target_compile_definitions(mayag_font_tests PRIVATE MAYAG_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME mayag_font_tests COMMAND mayag_font_tests)

    add_executable(mayag_unicode_tests tests/test_unicode.cpp)
    target_link_libraries(mayag_unicode_tests PRIVATE mayag)
    target_compile_options(mayag_unicode_tests PRIVATE ${MAYAG_WARNINGS})
    target_compile_definitions(mayag_unicode_tests PRIVATE MAYAG_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME mayag_unicode_tests COMMAND mayag_unicode_tests)

    # UAX #14 line breaking and UAX #29 graphemes: 100% of the official tests.
    add_executable(mayag_segment_tests tests/test_segment.cpp)
    target_link_libraries(mayag_segment_tests PRIVATE mayag)
    target_compile_options(mayag_segment_tests PRIVATE ${MAYAG_WARNINGS})
    target_compile_definitions(mayag_segment_tests PRIVATE MAYAG_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME mayag_segment_tests COMMAND mayag_segment_tests)

    # OpenType shaping must match HarfBuzz exactly: 500 captured hb-shape
    # outputs across ~200 system fonts and every complex script family.
    add_executable(mayag_shaping_tests tests/test_shaping.cpp)
    target_link_libraries(mayag_shaping_tests PRIVATE mayag)
    target_compile_options(mayag_shaping_tests PRIVATE ${MAYAG_WARNINGS})
    target_compile_definitions(mayag_shaping_tests PRIVATE MAYAG_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME mayag_shaping_tests COMMAND mayag_shaping_tests)

    # Font discovery + the synthesized last-resort face. The last-resort checks
    # need no files and run everywhere; the discovery checks assert invariants
    # ("if a face covers a script, covering() finds it") rather than the
    # presence of any particular font, so they hold on a minimal CI image too.
    add_executable(mayag_discovery_tests tests/test_discovery.cpp)
    target_link_libraries(mayag_discovery_tests PRIVATE mayag)
    target_compile_options(mayag_discovery_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_discovery_tests COMMAND mayag_discovery_tests)

    # Live / streaming on jaal: streams, timers, and a real Wayland window
    # that wakes when a background thread posts. The window half skips
    # without a compositor.
    if(MAYAG_WITH_WAYLAND)
        add_executable(mayag_live_tests tests/test_live.cpp)
        target_link_libraries(mayag_live_tests PRIVATE mayag)
        target_compile_options(mayag_live_tests PRIVATE ${MAYAG_WARNINGS})
        add_test(NAME mayag_live_tests COMMAND mayag_live_tests)
    endif()

    # The GPU backend, checked against the software rasteriser pixel by pixel.
    # A timing benchmark cannot distinguish a fast backend from one that draws
    # nothing; this can, so the performance claim stays falsifiable. Skips
    # itself cleanly when the machine has no Metal device.
    if(MAYAG_WITH_METAL)
        add_executable(mayag_metal_tests tests/test_metal.cpp)
        target_link_libraries(mayag_metal_tests PRIVATE mayag)
        target_compile_options(mayag_metal_tests PRIVATE ${MAYAG_WARNINGS})
        add_test(NAME mayag_metal_tests COMMAND mayag_metal_tests)
        # The coverage-reshaping blend non-Apple GPUs get, forced on Apple
        # hardware so it stays tested.
        add_test(NAME mayag_metal_tests_no_fb_fetch COMMAND mayag_metal_tests)
        set_tests_properties(mayag_metal_tests_no_fb_fetch PROPERTIES ENVIRONMENT MAYAG_METAL_NO_FB_FETCH=1)
    endif()

    # The Vulkan backend, checked against the software rasteriser exactly like
    # Metal. Skips itself when no Vulkan device (nor llvmpipe) is present, so a
    # GPU-less CI runner stays green while a machine with a GPU verifies the
    # cross-platform default renderer for real.
    if(MAYAG_WITH_VULKAN)
        add_executable(mayag_vulkan_tests tests/test_vulkan.cpp)
        target_link_libraries(mayag_vulkan_tests PRIVATE mayag)
        target_compile_options(mayag_vulkan_tests PRIVATE ${MAYAG_WARNINGS})
        add_test(NAME mayag_vulkan_tests COMMAND mayag_vulkan_tests)
    endif()

    # The backend boundary: builds a backend for a nonexistent API using only
    # the public interface, so it fails if adding a backend ever requires
    # touching the core again. Deliberately NOT inside any MAYAG_WITH_* guard —
    # the property it checks is that no such guard is needed.
    # The frame pipeline, with numbers that survive.
    add_executable(mayag_perf_tests tests/test_perf.cpp)
    target_link_libraries(mayag_perf_tests PRIVATE mayag)
    target_compile_options(mayag_perf_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_perf_tests COMMAND mayag_perf_tests)

    # Menus, modals and tooltips must land on screen.
    add_executable(mayag_overlay_tests tests/test_overlay.cpp)
    target_link_libraries(mayag_overlay_tests PRIVATE mayag)
    target_compile_options(mayag_overlay_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_overlay_tests COMMAND mayag_overlay_tests)

    # A box laid over a scrolled list covers it: pixels, the GPU plan, the GPU.
    add_executable(mayag_overlay_order_tests tests/test_overlay_order.cpp)
    target_link_libraries(mayag_overlay_order_tests PRIVATE mayag)
    target_compile_options(mayag_overlay_order_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_overlay_order_tests COMMAND mayag_overlay_order_tests)

    # Editing must operate on graphemes, not codepoints.
    add_executable(mayag_text_edit_tests tests/test_text_edit.cpp)
    target_link_libraries(mayag_text_edit_tests PRIVATE mayag)
    target_compile_options(mayag_text_edit_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_text_edit_tests COMMAND mayag_text_edit_tests)

    # The PNG decoder parses untrusted input: fuzz it like the font parser.
    add_executable(mayag_png_tests tests/test_png.cpp)
    target_link_libraries(mayag_png_tests PRIVATE mayag)
    target_compile_options(mayag_png_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_png_tests COMMAND mayag_png_tests)

    # The SVG renderer: known pixels, every SVG Emacs ships, corrupted input.
    add_executable(mayag_svg_tests tests/test_svg.cpp)
    target_link_libraries(mayag_svg_tests PRIVATE mayag)
    target_compile_options(mayag_svg_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_svg_tests COMMAND mayag_svg_tests)

    # The same sweep under ASan+UBSan, where an out-of-bounds read in the
    # inflater actually fails instead of quietly returning wrong pixels.
    if(NOT MSVC)
        add_executable(mayag_png_asan EXCLUDE_FROM_ALL tests/test_png.cpp)
        target_link_libraries(mayag_png_asan PRIVATE mayag)
        target_compile_options(mayag_png_asan PRIVATE
                               -fsanitize=address,undefined -O1 -g)
        target_link_options(mayag_png_asan PRIVATE -fsanitize=address,undefined)
    endif()

    # Cmd::task / Cmd::stream / Sub::source under real contention.
    add_executable(mayag_concurrency_tests tests/test_concurrency.cpp)
    target_link_libraries(mayag_concurrency_tests PRIVATE mayag)
    target_compile_options(mayag_concurrency_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_concurrency_tests COMMAND mayag_concurrency_tests)

    # Zero-copy buffer import: the substrate a compositor is built on.
    # dmabuf fds are a Linux/BSD concept; the test drives them with open()
    # and fcntl(), so it only exists where they do.
    if(NOT MAYAG_SYSTEM STREQUAL "windows")
    add_executable(mayag_buffer_import_tests tests/test_buffer_import.cpp)
    target_link_libraries(mayag_buffer_import_tests PRIVATE mayag)
    target_compile_options(mayag_buffer_import_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_buffer_import_tests COMMAND mayag_buffer_import_tests)
    endif()

    # Windows text against the OS's own: mayag's native look must render
    # what Direct2D renders, per pixel, for the same glyph positions.
    if(MAYAG_SYSTEM STREQUAL "windows")
    add_executable(mayag_win32_text_tests tests/test_win32_text.cpp)
    target_link_libraries(mayag_win32_text_tests PRIVATE mayag d2d1 windowscodecs ole32)
    target_compile_options(mayag_win32_text_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_win32_text_tests COMMAND mayag_win32_text_tests)
    endif()

    # Outputs and hardware plane assignment: the compositor-side display path.
    add_executable(mayag_output_tests tests/test_output.cpp)
    target_link_libraries(mayag_output_tests PRIVATE mayag)
    target_compile_options(mayag_output_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_output_tests COMMAND mayag_output_tests)

    # A program driven by a loop mayag doesn't own: the macOS path
    # (embedded_app), run against a fake run loop so it's tested everywhere.
    add_executable(mayag_embedded_tests tests/test_embedded.cpp)
    target_link_libraries(mayag_embedded_tests PRIVATE mayag)
    target_compile_options(mayag_embedded_tests PRIVATE ${MAYAG_WARNINGS})
    target_compile_definitions(mayag_embedded_tests PRIVATE MAYAG_PLATFORM_HEADLESS)
    add_test(NAME mayag_embedded_tests COMMAND mayag_embedded_tests)

    # Layering: apps talk to mayag only. jaal is mayag's runtime, never an
    # app's dependency, so no example (and no test, outside comments) may name
    # it. Every runtime concept an app needs has a mayag name (Cmd, Sub,
    # Sink, Shared, TaskKey, Signal, Unlocked, CoOwned, Guarded, Effect,
    # MAYAG_SENDABLE), so there is never a reason to.
    add_test(NAME mayag_examples_use_only_mayag
             COMMAND ${CMAKE_COMMAND} -E env sh -c
                     "! grep -rnE 'jaal' '${CMAKE_CURRENT_SOURCE_DIR}/examples'")
    # The one exception is test_frame_due: it is no app, it drives the window
    # host itself, on a simulated clock, the way jaal's run loop does.
    add_test(NAME mayag_tests_use_only_mayag
             COMMAND ${CMAKE_COMMAND} -E env sh -c
                     "cd '${CMAKE_CURRENT_SOURCE_DIR}/tests' && ! ls *.cpp | grep -vx test_frame_due.cpp | xargs sed 's|//.*||' | grep -nE 'jaal(::|/)'")

    # ... and mayag talks to jaal only through jaal's PUBLIC API: no
    # detail:: namespaces, no kernel keys (pool_access, cap_access), no
    # minted capabilities (thread_root). If mayag needs something jaal keeps
    # private, the fix is a public API in jaal, not a reach past it.
    add_test(NAME mayag_uses_jaal_public_api
             COMMAND ${CMAKE_COMMAND} -E env sh -c
                     "! find '${CMAKE_CURRENT_SOURCE_DIR}/include/mayag' -name '*.hpp' -exec sed 's|//.*||' {} + | grep -nE 'jaal::detail|pool_access|cap_access|thread_root|sink_access|loop_key'")

    # Runtime primitives: jaal's own concurrency banlist, pointed at mayag.
    # Raw threads, mutexes, atomics, thread_locals, futures and const_cast
    # are allowed only where tests/lint/allow_include.txt says, with a reason
    # a human signed; apps (examples/) get an EMPTY allowlist. The second
    # half fails when a grant is no longer used, so the list cannot rot.
    set(_MAYAG_BANLIST ${MAYAG_JAAL_DIR}/tests/lint/banlist.cmake)
    set(_MAYAG_PRUNE   ${MAYAG_JAAL_DIR}/tests/lint/prune_allowlist.cmake)
    if(EXISTS ${_MAYAG_BANLIST})
        # mayag's own layer order (core < style < scene < ... < app < widget).
        add_test(NAME mayag_layering
                 COMMAND ${CMAKE_COMMAND} -DROOT=${CMAKE_CURRENT_SOURCE_DIR}
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/lint/layering.cmake)
        # Graphics are one source on every platform (no platform #ifs in
        # fonts, layout, rendering, widgets but the granted opt-ins).
        add_test(NAME mayag_one_look
                 COMMAND ${CMAKE_COMMAND} -DROOT=${CMAKE_CURRENT_SOURCE_DIR}/include/mayag
                         -DALLOW=${CMAKE_CURRENT_SOURCE_DIR}/tests/lint/allow_one_look.txt
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/lint/one_look.cmake)
        # The OS is read in ONE file for the whole stack (jaal/meta/target.hpp).
        add_test(NAME mayag_one_os
                 COMMAND ${CMAKE_COMMAND}
                         "-DROOTS=${CMAKE_CURRENT_SOURCE_DIR}/include;${CMAKE_CURRENT_SOURCE_DIR}/tests;${CMAKE_CURRENT_SOURCE_DIR}/examples;${MAYAG_JAAL_DIR}/include;${MAYAG_JAAL_DIR}/src;${MAYAG_JAAL_DIR}/tests"
                         -DSOURCE=${MAYAG_JAAL_DIR}/include/jaal/meta/target.hpp
                         -DBUILD_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}/include/mayag/core/target.hpp
                         -P ${MAYAG_JAAL_DIR}/tests/lint/one_os.cmake)
        # The GPU knobs (MAYAG_BACKEND, ...) have one reader (backend/gpu_policy.hpp).
        add_test(NAME mayag_one_gpu_policy
                 COMMAND ${CMAKE_COMMAND} -DROOT=${CMAKE_CURRENT_SOURCE_DIR}/include/mayag
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/lint/one_gpu_policy.cmake)
        # Window capabilities: one vocabulary (platform/concepts.hpp).
        add_test(NAME mayag_one_capability
                 COMMAND ${CMAKE_COMMAND} -DROOT=${CMAKE_CURRENT_SOURCE_DIR}/include/mayag
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/lint/one_capability.cmake)
        # A widget that scrolls builds only what is visible (widget/virtual_list.hpp).
        add_test(NAME mayag_one_list
                 COMMAND ${CMAKE_COMMAND} -DROOT=${CMAKE_CURRENT_SOURCE_DIR}/include/mayag
                         -DALLOW=${CMAKE_CURRENT_SOURCE_DIR}/tests/lint/allow_one_list.txt
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/lint/one_list.cmake)
        # Windows bring their GPU up one way (platform/gpu_bringup.hpp).
        add_test(NAME mayag_one_gpu_bringup
                 COMMAND ${CMAKE_COMMAND} -DROOT=${CMAKE_CURRENT_SOURCE_DIR}/include/mayag
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/lint/one_gpu_bringup.cmake)
        # A window's images follow one policy (platform/images.hpp).
        add_test(NAME mayag_one_image_policy
                 COMMAND ${CMAKE_COMMAND} -DROOT=${CMAKE_CURRENT_SOURCE_DIR}/include/mayag
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/lint/one_image_policy.cmake)
        # ...and the build asks the headers, never if(WIN32 / APPLE / UNIX).
        add_test(NAME mayag_one_os_cmake
                 COMMAND ${CMAKE_COMMAND}
                         "-DFILES=${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt;${MAYAG_JAAL_DIR}/CMakeLists.txt;${MAYAG_JAAL_DIR}/tests/CMakeLists.txt"
                         -P ${MAYAG_JAAL_DIR}/tests/lint/one_os_cmake.cmake)
        # Every text size is a tier of the type scale (style/type.hpp).
        add_test(NAME mayag_type_scale
                 COMMAND ${CMAKE_COMMAND} -DROOT=${CMAKE_CURRENT_SOURCE_DIR}
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/lint/type_scale.cmake)
        # Cache keys are made of values, never of an object's (padded) bytes.
        # Widgets animate on the frame's own clock: none takes a `double time`.
        add_test(NAME mayag_one_clock
                 COMMAND ${CMAKE_COMMAND} -DROOT=${CMAKE_CURRENT_SOURCE_DIR}/include/mayag
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/lint/one_clock.cmake)
        add_test(NAME mayag_no_byte_hash
                 COMMAND ${CMAKE_COMMAND} -DROOT=${CMAKE_CURRENT_SOURCE_DIR}/include/mayag
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/lint/no_byte_hash.cmake)
        add_test(NAME mayag_runtime_banlist
                 COMMAND ${CMAKE_COMMAND} -DROOT=${CMAKE_CURRENT_SOURCE_DIR}/include/mayag
                         -DALLOW=${CMAKE_CURRENT_SOURCE_DIR}/tests/lint/allow_include.txt
                         -P ${_MAYAG_BANLIST})
        add_test(NAME mayag_runtime_allowlist_tight
                 COMMAND ${CMAKE_COMMAND} -DROOT=${CMAKE_CURRENT_SOURCE_DIR}/include/mayag
                         -DALLOW=${CMAKE_CURRENT_SOURCE_DIR}/tests/lint/allow_include.txt
                         -P ${_MAYAG_PRUNE})
        # Every trust claim (sendable_opt_in / frozen_opt_in) checked field by
        # field with C++26 reflection: a leaf nobody vouched for, or a stale
        # vouch, fails. Needs GCC 16+ (-freflection); the test COMPILES the
        # audit (static_asserts) with that compiler, whatever builds mayag. A
        # released one: a 16.0 snapshot (Ubuntu's PPA) binds std::vector's
        # private base as a field, and the audit does not compile.
        find_program(MAYAG_REFLECT_CXX NAMES g++-16 g++)
        if(MAYAG_REFLECT_CXX)
            execute_process(COMMAND ${MAYAG_REFLECT_CXX} -std=c++26 -freflection -x c++ -fsyntax-only -
                            INPUT_FILE /dev/null RESULT_VARIABLE _refl_rc OUTPUT_QUIET ERROR_QUIET)
            execute_process(COMMAND ${MAYAG_REFLECT_CXX} -dumpfullversion
                            OUTPUT_VARIABLE _refl_ver OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
            if(_refl_rc EQUAL 0 AND _refl_ver VERSION_GREATER_EQUAL 16.1)
                add_test(NAME mayag_claims_audited
                         COMMAND ${MAYAG_REFLECT_CXX} -std=c++26 -freflection -fsyntax-only -DMAYAG_PLATFORM_HEADLESS
                                 -I${CMAKE_CURRENT_SOURCE_DIR}/include -I${MAYAG_JAAL_DIR}/include
                                 ${CMAKE_CURRENT_SOURCE_DIR}/tests/claims_audited.cpp)
                set_tests_properties(mayag_claims_audited PROPERTIES LABELS "static")
            endif()
        endif()

        # No hidden shared state: a mutable `static` is shared by every
        # runtime and thread in the process. Const, a Cell, or a listed reason.
        add_test(NAME mayag_shared_statics
                 COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/lint/statics.sh
                         ${CMAKE_CURRENT_SOURCE_DIR}/include/mayag
                         ${CMAKE_CURRENT_SOURCE_DIR}/tests/lint/allow_statics.txt)
        add_test(NAME mayag_examples_banlist
                 COMMAND ${CMAKE_COMMAND} -DROOT=${CMAKE_CURRENT_SOURCE_DIR}/examples
                         -DALLOW=${CMAKE_CURRENT_SOURCE_DIR}/tests/lint/allow_examples.txt
                         -P ${_MAYAG_BANLIST})
    endif()

    # The threaded tests again under ThreadSanitizer: the only thing that finds
    # a race which does not happen to fire today. On by default on Linux
    # (MAYAG_TSAN_TESTS=OFF to skip); each is its own ctest entry, labelled
    # `tsan`, failing on any report.
    if(MAYAG_SANITIZE)
        set(_tsan_default OFF)   # TSan and ASan can't share a binary
    else()
        set(_tsan_default ${CMAKE_HOST_UNIX})
    endif()
    option(MAYAG_TSAN_TESTS "Build and run the threaded tests under ThreadSanitizer" ${_tsan_default})
    if(NOT MSVC AND NOT MAYAG_SYSTEM STREQUAL "apple")
        add_executable(mayag_concurrency_tsan EXCLUDE_FROM_ALL
                       tests/test_concurrency.cpp)
        target_link_libraries(mayag_concurrency_tsan PRIVATE mayag)
        target_compile_options(mayag_concurrency_tsan PRIVATE -fsanitize=thread -O1 -g)
        target_link_options(mayag_concurrency_tsan PRIVATE -fsanitize=thread)
        add_executable(mayag_font_threads_tsan EXCLUDE_FROM_ALL tests/test_font_threads.cpp)
        target_link_libraries(mayag_font_threads_tsan PRIVATE mayag)
        target_compile_options(mayag_font_threads_tsan PRIVATE -fsanitize=thread -O1 -g)
        target_link_options(mayag_font_threads_tsan PRIVATE -fsanitize=thread)
        if(MAYAG_TSAN_TESTS)
            foreach(t mayag_concurrency_tsan mayag_font_threads_tsan)
                set_target_properties(${t} PROPERTIES EXCLUDE_FROM_ALL OFF)
                add_test(NAME ${t} COMMAND ${t})
                set_tests_properties(${t} PROPERTIES LABELS "tsan"
                    ENVIRONMENT "TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1:exitcode=66")
            endforeach()
        endif()
    endif()
    # One FontStack shared by threads, variable fonts at different weights:
    # every caller gets exactly its own answer.
    add_executable(mayag_font_threads_tests tests/test_font_threads.cpp)
    target_link_libraries(mayag_font_threads_tests PRIVATE mayag)
    add_test(NAME mayag_font_threads_tests COMMAND mayag_font_threads_tests)

    # Virtualised cost must be flat in the row count, not just look right.
    add_executable(mayag_scaling_tests tests/test_scaling.cpp)
    target_link_libraries(mayag_scaling_tests PRIVATE mayag)
    target_compile_options(mayag_scaling_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_scaling_tests COMMAND mayag_scaling_tests)

    # The code editor's text model and syntax layer.
    add_executable(mayag_editor_tests tests/test_editor.cpp)
    target_link_libraries(mayag_editor_tests PRIVATE mayag)
    target_compile_options(mayag_editor_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_editor_tests COMMAND mayag_editor_tests)

    # image() must render on every backend, not just compile.
    add_executable(mayag_texture_tests tests/test_texture.cpp)
    target_link_libraries(mayag_texture_tests PRIVATE mayag)
    target_compile_options(mayag_texture_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_texture_tests COMMAND mayag_texture_tests)

    add_executable(mayag_backend_tests tests/test_backend_api.cpp)
    target_link_libraries(mayag_backend_tests PRIVATE mayag)
    target_compile_options(mayag_backend_tests PRIVATE ${MAYAG_WARNINGS})
    add_test(NAME mayag_backend_tests COMMAND mayag_backend_tests)

    # The Linux backend. The protocol tables, the evdev keymap and the damage
    # arithmetic are pure logic and run everywhere — they are where the real
    # bugs were, since a wrong signature or a shifted argument is invisible
    # until it corrupts the wire. The live-window half skips itself cleanly
    # when there is no compositor, so CI stays green on a headless runner.
    if(MAYAG_WITH_WAYLAND)
        add_executable(mayag_wayland_tests tests/test_wayland.cpp)
        target_link_libraries(mayag_wayland_tests PRIVATE mayag)
        target_compile_options(mayag_wayland_tests PRIVATE ${MAYAG_WARNINGS})
        add_test(NAME mayag_wayland_tests COMMAND mayag_wayland_tests)
    endif()

    # Every example doubles as an end-to-end test. `--headless` drives the
    # SAME Program the windowed build runs, so a green test here is evidence
    # about the shipped app rather than about a parallel harness.
    if(MAYAG_BUILD_EXAMPLES)
        foreach(demo counter gallery dashboard typography todo reactive aurora babel player terminal_settings editor terminal_widgets agent_terminal terminal styled stylebook studio)
            if(TARGET mayag_${demo})
                add_test(NAME mayag_${demo}_headless
                         COMMAND mayag_${demo} --headless)
            endif()
        endforeach()
        # reactive asserts a wall-clock frame budget (p99 < 16.6 ms, zero
        # missed frames). Sharing the cores with five other tests measures
        # the machine, not the app, so it runs alone.
        if(TARGET mayag_reactive)
            set_tests_properties(mayag_reactive_headless PROPERTIES RUN_SERIAL TRUE)
        endif()
    endif()

    # Negative compilation tests: each of these MUST fail to compile. A
    # type-state DSL whose invalid states are only *supposed* to be
    # unrepresentable is worth nothing — this proves they are.
    set(MAYAG_MUST_FAIL
        border_color_without_border
        bold_on_a_box
        gap_without_children
        grow_on_absolute
        srgb_interp_without_gradient
        duplicate_width
        size_then_height
        dangling_text
        text_prop_on_empty_box
        variant_border_color_without_border
        class_member_checked
        negate_compound_selector)

    foreach(case ${MAYAG_MUST_FAIL})
        add_executable(mayag_nc_${case} EXCLUDE_FROM_ALL tests/negative/${case}.cpp)
        target_link_libraries(mayag_nc_${case} PRIVATE mayag)
        add_test(NAME mayag_rejects_${case}
                 COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR}
                                          --target mayag_nc_${case} --config $<CONFIG>)
        # These drive a NESTED cmake build. Two of them running at once (or
        # one running while the outer build is still going) contend for the
        # same ninja lock and can stall for minutes. RUN_SERIAL keeps them
        # one-at-a-time; each takes ~2 s.
        set_tests_properties(mayag_rejects_${case} PROPERTIES
                             WILL_FAIL TRUE
                             RUN_SERIAL TRUE
                             TIMEOUT 120)
    endforeach()
endif()

# ─────────────────────────────────────────────────────────────────────────
# Shared precompiled header WITH generated code (clang -fpch-codegen)
#
# mayag is header-only, so every one of ~90 examples/tests used to parse
# 66k lines and then optimise the same inline functions again: ~5 s of
# parsing and most of the backend time per file, repeated 90 times. Here
# mayag.hpp is precompiled ONCE per flag set, its inline code is compiled
# ONCE into an object, and every consumer reads the PCH and links that object
# (measured: test_app.cpp 24.4 s -> 16.9 s, hello.cpp 15.5 s -> 7.9 s).
#
# Requires upstream clang >= 17. AppleClang is excluded: its PCH reader
# (clang-2100) rejects jaal's Program concept with "substitution into
# constraint expression resulted in a non-constant expression".
# Variants: GUI and headless (MAYAG_PLATFORM_HEADLESS changes the header, and
# clang does NOT reject a PCH built with different defines, so the variants
# must never be mixed). Targets that must parse headers themselves
# (widget_header_tests checks each header is self-contained) or that use
# sanitizers are left alone.
# ─────────────────────────────────────────────────────────────────────────
option(MAYAG_PCH "Share one precompiled mayag.hpp with generated code (upstream clang)" ON)
set(MAYAG_PCH_ACTIVE OFF)
if(MAYAG_PCH AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang"
   AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 17
   AND NOT CMAKE_CONFIGURATION_TYPES)
    set(MAYAG_PCH_ACTIVE ON)
endif()
# Upstream (Homebrew) clang on macOS ships newer libc++ HEADERS than the
# system libc++ it links against; code compiled from them references symbols
# the OS library does not have (std::__get_locale_encoding). Compile against
# the SDK's libc++ headers, which match the library actually linked.
if(MAYAG_SYSTEM STREQUAL "apple" AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_OSX_SYSROOT
   AND EXISTS "${CMAKE_OSX_SYSROOT}/usr/include/c++/v1")
    target_compile_options(mayag INTERFACE
        "SHELL:-stdlib++-isystem ${CMAKE_OSX_SYSROOT}/usr/include/c++/v1")
endif()

function(mayag_pch_variant name)
    set(hdr ${CMAKE_CURRENT_BINARY_DIR}/mayag_pch/${name}.hxx)
    file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/mayag_pch)
    file(CONFIGURE OUTPUT ${hdr} CONTENT "#include <mayag/mayag.hpp>\n")
    # 1. The PCH: the header compiled AS a header by an object library, so it
    #    inherits exactly the flags mayag gives its consumers.
    add_library(mayag_pch_${name} OBJECT ${hdr})
    set_source_files_properties(${hdr} PROPERTIES LANGUAGE CXX)
    target_link_libraries(mayag_pch_${name} PRIVATE mayag)
    target_compile_options(mayag_pch_${name} PRIVATE ${MAYAG_WARNINGS}
        -x c++-header -fpch-instantiate-templates -fpch-codegen
        # Reproducible PCH bytes, so ccache can hash consumers by content.
        "SHELL:-Xclang -fno-pch-timestamp")
    target_compile_definitions(mayag_pch_${name} PRIVATE ${ARGN})
    # 2. Its generated code, compiled once. clang picks the input kind from
    #    the extension, so copy the PCH to a .pch name first.
    string(TOUPPER "${CMAKE_BUILD_TYPE}" cfg)
    separate_arguments(opt UNIX_COMMAND "${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_${cfg}}")
    set(pch_copy ${CMAKE_CURRENT_BINARY_DIR}/mayag_pch/${name}.pch)
    set(code ${CMAKE_CURRENT_BINARY_DIR}/mayag_pch/${name}_code.o)
    add_custom_command(
        OUTPUT ${code}
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_OBJECTS:mayag_pch_${name}> ${pch_copy}
        # -mno-constructor-aliases: the PCH's code is weak_odr, and for that
        # clang makes each complete constructor an ALIAS of the base one,
        # which LLVM never inlines through (every Vec2{x, y} became a call)
        COMMAND ${CMAKE_CXX_COMPILER_LAUNCHER} ${CMAKE_CXX_COMPILER} ${opt} -Xclang -mno-constructor-aliases -c ${pch_copy} -o ${code}
        DEPENDS mayag_pch_${name} $<TARGET_OBJECTS:mayag_pch_${name}>
        COMMENT "mayag: compiling the shared PCH's code (${name})"
        VERBATIM)
    add_custom_target(mayag_pch_${name}_code DEPENDS ${code} ${code}.1)
    # ninja starts first what heads the longest chain of steps, a step's time
    # not counted. One empty step after it puts the longest job of all ahead
    # of the files that link to it, not last with the other cores waiting.
    add_custom_command(OUTPUT ${code}.1 COMMAND ${CMAKE_COMMAND} -E touch ${code}.1 DEPENDS ${code} COMMENT "" VERBATIM)
    # the PCH file itself: depending on an object library orders its
    # dependencies, not its object
    add_custom_target(mayag_pch_${name}_ready DEPENDS mayag_pch_${name} $<TARGET_OBJECTS:mayag_pch_${name}>)
endfunction()

function(mayag_use_pch target name)
    # A file compiles against the PCH alone; only the LINK needs its code. So
    # the code is a link input, not a dependency of the target: that made
    # every file wait for the one long optimise, the other cores idle.
    add_dependencies(${target} mayag_pch_${name}_ready)
    target_compile_options(${target} PRIVATE "SHELL:-include-pch $<TARGET_OBJECTS:mayag_pch_${name}>")
    set(code ${CMAKE_CURRENT_BINARY_DIR}/mayag_pch/${name}_code.o)
    target_link_libraries(${target} PRIVATE ${code})
    set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS ${code} ${code}.1)   # ninja finds their rules by the file
    if(NOT CMAKE_GENERATOR MATCHES "Ninja")
        add_dependencies(${target} mayag_pch_${name}_code)   # make orders by target alone
    endif()
    # No explicit dependency on the PCH's contents needed: clang's -MD depfile
    # lists the PCH, so ninja recompiles consumers whenever it is rebuilt.
endfunction()

if(MAYAG_PCH_ACTIVE)
    mayag_pch_variant(gui)
    mayag_pch_variant(headless MAYAG_PLATFORM_HEADLESS)
    get_property(mayag_all_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    set(mayag_pch_users 0)
    foreach(t IN LISTS mayag_all_targets)
        get_target_property(type ${t} TYPE)
        if(NOT type STREQUAL "EXECUTABLE" OR t MATCHES "^mayag_pch_"
           OR t STREQUAL "mayag_widget_header_tests")
            continue()
        endif()
        get_target_property(libs ${t} LINK_LIBRARIES)
        if(NOT "mayag" IN_LIST libs AND NOT "mayag::mayag" IN_LIST libs)
            continue()
        endif()
        get_target_property(opts ${t} COMPILE_OPTIONS)
        if(opts MATCHES "fsanitize")
            continue()
        endif()
        get_target_property(defs ${t} COMPILE_DEFINITIONS)
        if("MAYAG_PLATFORM_HEADLESS" IN_LIST defs)
            mayag_use_pch(${t} headless)
        else()
            mayag_use_pch(${t} gui)
        endif()
        math(EXPR mayag_pch_users "${mayag_pch_users} + 1")
    endforeach()
    message(STATUS "mayag: shared PCH with codegen for ${mayag_pch_users} targets")
elseif(MAYAG_PCH AND CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")
    message(STATUS "mayag: AppleClang cannot read mayag's PCH; for ~2x faster builds use "
                   "upstream clang: -DCMAKE_CXX_COMPILER=$(brew --prefix llvm)/bin/clang++")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND NOT MAYAG_SYSTEM STREQUAL "apple" AND (MAYAG_BUILD_EXAMPLES OR MAYAG_BUILD_TESTS))
    # GCC has no PCH codegen and spends ~3x clang's time per -O3 TU on
    # mayag's template stack (hello.cpp: 44 s vs 14 s); a .gch only saves the
    # ~2 s parse. Point at the presets rather than switching compilers
    # behind the user's back (CI pins GCC on purpose).
    find_program(MAYAG_CLANGXX clang++)
    if(MAYAG_CLANGXX)
        message(STATUS "mayag: building with GCC (~7 min cold). clang is installed: "
                       "`cmake --preset dev` (~1 min cold, ~4 s per edit) or "
                       "`cmake --preset release` (~3 min) build much faster.")
    endif()
endif()

# ─────────────────────────────────────────────────────────────────────────
# Install
# ─────────────────────────────────────────────────────────────────────────
option(MAYAG_INSTALL "Install mayag (off when a project above vendors it)" ${PROJECT_IS_TOP_LEVEL})
if(MAYAG_INSTALL)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

install(TARGETS mayag jaal jaal_target EXPORT mayagTargets FILE_SET HEADERS)   # jaal ships with the mayag built on it
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT mayagTargets
        FILE mayagTargets.cmake
        NAMESPACE mayag::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/mayag)

write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/mayagConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
    ARCH_INDEPENDENT)

# The package config file `find_package(mayag)` actually looks for. Without it
# a consuming project cannot locate mayag at all, even once installed.
configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/mayagConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/mayagConfig.cmake"
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/mayag)

install(FILES
        "${CMAKE_CURRENT_BINARY_DIR}/mayagConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/mayagConfigVersion.cmake"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/mayag)
endif()

# ─────────────────────────────────────────────────────────────────────────
set(MAYAG_ENABLED_BACKENDS "software")
foreach(backend vulkan metal d3d12 webgpu opengl)
    string(TOUPPER ${backend} BACKEND_UC)
    if(MAYAG_WITH_${BACKEND_UC})
        string(APPEND MAYAG_ENABLED_BACKENDS " ${backend}")
    endif()
endforeach()

set(MAYAG_WINDOWING "headless")
if(MAYAG_WITH_COCOA)
    set(MAYAG_WINDOWING "cocoa + headless")
endif()
if(MAYAG_WITH_WAYLAND)
    set(MAYAG_WINDOWING "wayland + headless")
endif()
if(MAYAG_WITH_WIN32)
    set(MAYAG_WINDOWING "win32 + headless")
endif()

message(STATUS "")
message(STATUS "mayag ${PROJECT_VERSION}")
message(STATUS "  standard    C++${CMAKE_CXX_STANDARD}")
message(STATUS "  compiler    ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")
message(STATUS "  build type  ${CMAKE_BUILD_TYPE}")
message(STATUS "  renderers   ${MAYAG_ENABLED_BACKENDS}")
message(STATUS "  windowing   ${MAYAG_WINDOWING}")
message(STATUS "")

# MAYAG_SANITIZE: every test gets the sanitizer environment.
if(MAYAG_SANITIZE AND MAYAG_BUILD_TESTS)
    get_property(_mayag_tests DIRECTORY PROPERTY TESTS)
    list(FILTER _mayag_tests EXCLUDE REGEX "_tsan$")
    foreach(t ${_mayag_tests})
        set_property(TEST ${t} APPEND PROPERTY ENVIRONMENT ${MAYAG_SANITIZE_ENV})
    endforeach()
endif()
