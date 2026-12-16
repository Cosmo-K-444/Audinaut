# Audinaut

Audinaut is a lightweight standalone desktop app for routing audio and MIDI between devices you pick.

- No DAW required
- No plugins
- No recording
- No effects

It runs on Windows and macOS, and also builds on Linux.

```text
Audio in  (USB interface / USB mic / built-in)  ->  Audio out (any output device)
MIDI in   (keyboard, groovebox, controller)     ->  MIDI out  (MIDI thru)
```

Audinaut was built to carry USB audio from one device to another digitally, for example an Akai MPC into a Focusrite Scarlett, without using analogue inputs. It works with other CoreAudio, WASAPI, ASIO and ALSA devices too.

## Features

- Independent audio input and output device selection
- Explicit driver-type selection
  - Windows: Windows Audio, Windows Audio (Exclusive Mode), Windows Audio (Low Latency Mode), DirectSound and ASIO
  - macOS: CoreAudio
  - Linux: ALSA and JACK where available
- Stereo channel-pair selection for multi-channel devices
- Input gain, input mute, output volume and live level meters
- Buffer-size and sample-rate selection
- Reported input latency, output latency and estimated round-trip latency
- MIDI input and output selection with MIDI thru
- MIDI channel selection and a MIDI monitor
- Save, load, rename and delete presets for the routing setup
- ASIO4ALL panel settings captured and restored with presets on Windows
- System-tray operation and optional autostart
- Routing always starts off when the app launches

## How to run

1. Pick a driver type.
   - On Windows, start with **Windows Audio (Low Latency Mode)** for shared-mode routing.
2. Pick an audio input device and an audio output device.
3. Pick MIDI input and output devices if you want MIDI thru, or leave them set to **None**.
4. Pick a buffer size and sample rate.
   - Smaller buffers reduce latency.
   - Smaller buffers also increase CPU load and the risk of glitches.
5. Check the output volume before starting.
6. Press **Start routing**.
7. Press **Stop routing** to stop.

Closing the window hides Audinaut in the system tray. Use **Quit** in the tray menu to exit completely.

## Latency notes

- WASAPI shared mode goes through the Windows mixer and has a latency floor even with a small app buffer.
- WASAPI Low Latency Mode is the lowest-latency shared-mode option. Other apps can keep using the devices.
- WASAPI Exclusive Mode bypasses the Windows mixer, but it grabs the selected endpoints exclusively while routing is on.
- ASIO normally uses one device type at a time. Audinaut includes an experimental dual-ASIO bridge for using separate native ASIO input and output drivers, with drift compensation between the two device clocks.
- Two separate USB devices still have separate clocks. If occasional crackle appears, raise the buffer size.
- Buffer sizes and sample rates are requests. The driver may settle on different values, and Audinaut shows what the device actually accepted.

## Build on Windows

Prerequisites:

- Visual Studio 2022 or newer with Desktop development with C++
- CMake
- Git

Run:

```powershell
powershell -ExecutionPolicy Bypass -File .\windows-build.ps1
```

The built app is:

```text
build\Audinaut_artefacts\Release\Audinaut.exe
```

The first configure downloads JUCE 8.0.8. The Windows build script also looks for the Steinberg ASIO SDK and can fetch the GPLv3 ASIO SDK automatically. Without the SDK, Audinaut still builds, but the ASIO driver type is unavailable.

To install the built app into `C:\Program Files\Audinaut`, run `install-to-programfiles.ps1` from an elevated PowerShell window.

## Build on macOS

Prerequisites:

- Xcode Command Line Tools
- CMake
- Git

Run:

```bash
bash mac-build.sh
```

The built app is:

```text
build/Audinaut_artefacts/Release/Audinaut.app
```

The first configure downloads JUCE 8.0.8. macOS uses CoreAudio, so the ASIO SDK is not fetched for the Mac build.

## Build on Linux

Install the JUCE Linux dependencies for your distribution, then run:

```bash
bash build-linux.sh
```

Linux support is mainly for verification. The tray icon needs a system-tray host, and autostart is Windows and macOS only.

## Limits

- Audinaut is a passthrough router, not a mixer or DAW.
- It routes one stereo input stream to one stereo output stream.
- It does not record, host plugins or apply effects.
- Device names and available driver types depend on the operating system and installed drivers.
- On macOS, combining devices from different drivers may require an aggregate device in Audio MIDI Setup.
- Settings are stored under `CosmoK/Audinaut` in the operating system's application-data folder.

## Licence

Audinaut is licensed under the GNU General Public License v3.0. See [LICENSE](LICENSE).

JUCE and the Steinberg ASIO SDK are downloaded during the build and are not included in this repository. Their own licences apply to those components.
