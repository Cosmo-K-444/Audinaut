cmake_minimum_required (VERSION 3.22)
project (Audinaut VERSION 2.2.5)

set (CMAKE_CXX_STANDARD 17)
set (CMAKE_CXX_STANDARD_REQUIRED ON)

# On MSVC, compile translation units in parallel within each target
# (/MP) — the JUCE modules are hundreds of files, and this is what
# makes a clean build use all CPU cores. Has no effect elsewhere.
add_compile_options ($<$<CXX_COMPILER_ID:MSVC>:/MP>)

# JUCE is fetched on first configure — needs internet.
# Same pin as Choodle (JUCE 8.0.8). To reuse an already-fetched copy
# (e.g. Choodle's build/_deps/juce-src) instead of downloading again:
#   cmake -B build -DFETCHCONTENT_SOURCE_DIR_JUCE=<path-to-juce-src>
include (FetchContent)
FetchContent_Declare (JUCE
    GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
    GIT_TAG 8.0.8)
FetchContent_MakeAvailable (JUCE)

# Standalone desktop app (Windows .exe / macOS .app / Linux binary).
# NOT a plugin, NOT a web app: no browser, no server, no runtime.
# Icon: the Audinaut wave (icon concept 2) — ICON_BIG/ICON_SMALL
# feed juceaide, which generates Icon.icns (macOS) and icon.ico
# (Windows) at build time. The same PNG is also embedded via
# AudinautBinaryData below so the app can use it at runtime (window
# icon on Linux, system-tray icon on all platforms).
juce_add_gui_app (Audinaut
    PRODUCT_NAME "Audinaut"
    COMPANY_NAME "CosmoK"
    BUNDLE_ID com.cosmok.audinaut
    ICON_BIG assets/audinaut-icon.png
    ICON_SMALL assets/audinaut-icon-256.png
    VERSION 2.2.5
    # macOS microphone permission (5 Dec 2026): without this, macOS
    # silently blocks audio input and the input meter stays flat even
    # though the system receives the device audio (the MPC meter moves
    # in Sound settings). JUCE writes NSMicrophoneUsageDescription
    # into the Info.plist from these two, and macOS prompts on first
    # launch. Inert on Windows/Linux.
    MICROPHONE_PERMISSION_ENABLED TRUE
    MICROPHONE_PERMISSION_TEXT "Audinaut captures audio from your input device (for example MPC One) to route it to your output device.")

juce_add_binary_data (AudinautBinaryData
    SOURCES assets/audinaut-icon.png)
# NOTE: JUCE sanitises the resource name by dropping the hyphen, so
# the icon is BinaryData::audinauticon_png (not audinaut_icon_png).

target_sources (Audinaut PRIVATE
    Source/Main.cpp
    Source/MainComponent.cpp
    Source/Asio4AllPrivate.cpp
    Source/DualAsio.cpp
    Source/WasapiPeriods.cpp)
# NOTE (macOS): there is no ASIO on macOS (CoreAudio instead), so
# the Mac build has no ASIO code in it. The ASIO SDK is never
# fetched there and JUCE_ASIO stays off, so the ASIO driver code
# in DualAsio.cpp (inside `#if JUCE_WINDOWS && JUCE_ASIO`) and the
# COM query in WasapiPeriods.cpp (inside `#if JUCE_WINDOWS`) are
# stripped by the preprocessor, and the Dual ASIO UI section is
# hidden (MainComponent.cpp, `#if JUCE_WINDOWS`). The two .cpp
# files still compile on macOS as inert stubs because
# MainComponent uses the engine's platform-independent core
# (ring buffer, resampler, drift controller, settings); removing
# the files entirely would mean restructuring MainComponent and
# risks the Windows build, so the stubs stay.

# NOTE: WasapiPeriods.cpp uses Microsoft::WRL::ComPtr, NOT
# juce::ComSmartPtr. Defining JUCE_CORE_INCLUDE_COM_SMART_PTR=1 for
# the app target backfired (Dec 2026, 294 MSVC errors): it made
# every app TU include juce_ComSmartPtr_windows.h, which needs COM
# base types declared first — JUCE's own module .cpp files include
# the Windows/COM headers first, app TUs don't, so the header
# failed at line 71 and poisoned every TU. Do not re-add the define.
target_compile_definitions (Audinaut PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_VST3_CAN_REPLACE_VST2=0)

# NOMINMAX: windows.h's min/max macros poison JUCE headers that
# declare min/max members (juce_FloatVectorOperations.h) - MSVC
# errors C2059/C2334. JUCE's own native headers define NOMINMAX,
# but only if they are reached before windows.h; defining it for
# the target makes every TU immune regardless of include order.
if (WIN32)
    target_compile_definitions (Audinaut PRIVATE NOMINMAX)
endif ()

# Lightweight: only the modules a router needs. No juce_dsp, no
# juce_audio_processors (no plugin hosting), no juce_audio_formats,
# no web browser, no curl. juce_gui_extra is for the system tray icon
# (v2); JUCE_WEB_BROWSER=0 keeps its web-browser component out.
target_link_libraries (Audinaut PRIVATE
    AudinautBinaryData
    juce::juce_audio_devices
    juce::juce_audio_utils
    juce::juce_gui_basics
    juce::juce_gui_extra)

# ASIO (Windows only) — v2.1.0, dual-ASIO bridge in v2.2.0.
# Why the driver list had no ASIO: JUCE_ASIO defaults to 0 in JUCE
# 8.0.8 (modules/juce_audio_devices/juce_audio_devices.h:98-99), so
# AudioIODeviceType::createAudioIODeviceType_ASIO() returns nullptr
# (audio_io/juce_AudioIODeviceType.cpp) and the type is never
# registered — the installed drivers on the machine are irrelevant
# until this is on. Enabling it also needs the Steinberg ASIO SDK
# headers (iasiodrv.h); JUCE does NOT bundle them (licence — see
# juce_audio_devices.cpp:138-160). Pass the SDK folder with
# -DAUDINAUT_ASIO_SDK_PATH=<folder containing common/iasiodrv.h>
# (windows-build.ps1 fetches the GPLv3 SDK automatically).
# The define is applied whenever the SDK is found, on any platform:
# it is inert off Windows, and that lets the Linux verification
# build prove the flag reaches the JUCE module compile.
set (AUDINAUT_ASIO_SDK_PATH "" CACHE PATH
     "Folder containing the Steinberg ASIO SDK (common/iasiodrv.h)")
if (AUDINAUT_ASIO_SDK_PATH
    AND EXISTS "${AUDINAUT_ASIO_SDK_PATH}/common/iasiodrv.h")
    target_compile_definitions (Audinaut PRIVATE JUCE_ASIO=1)
    target_include_directories (Audinaut PRIVATE
                                "${AUDINAUT_ASIO_SDK_PATH}/common")
    message (STATUS "ASIO enabled (SDK: ${AUDINAUT_ASIO_SDK_PATH})")
elseif (WIN32)
    message (WARNING "ASIO disabled: no ASIO SDK found — set "
             "-DAUDINAUT_ASIO_SDK_PATH=<dir with common/iasiodrv.h>. "
             "The driver list will not include ASIO.")
endif ()

# Windows debugging: emit a PDB for the app so a crash dump can be
# mapped to a source line (same reason as Choodle's T-84/T-148).
# /utf-8: the sources are UTF-8. v2.2.0 removed the non-ASCII
# characters from UI strings (the em dash U+2014 is now a plain
# hyphen, fixing the mojibake in the MIDI monitor label), but /utf-8
# stays: it makes MSVC treat both the source charset and the
# execution charset as UTF-8, so any future non-ASCII literal is
# read correctly instead of compiling to mojibake on Windows.
if (MSVC)
    target_compile_options (Audinaut PRIVATE /Zi /utf-8)
    target_link_options (Audinaut PRIVATE /DEBUG)
    # avrt.lib: MMCSS (AvSetMmThreadCharacteristics) for the
    # dual-ASIO callback threads (v2.2.0, "Pro Audio").
    target_link_libraries (Audinaut PRIVATE avrt)
endif ()

# Headless smoke test: starts the app under Xvfb, checks it stays up
# and exits cleanly on --smoke-test, without needing real hardware.
# Run it after building:
#   xvfb-run -a "build/Audinaut_artefacts/Release/Audinaut" --smoke-test
# (The app itself implements --smoke-test: it opens the window,
#  enumerates devices, then quits with exit code 0.)
