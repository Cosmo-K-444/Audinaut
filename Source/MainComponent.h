#pragma once

#include "AudioStats.h"     // lock-free callback timing (p99/max)
#include "Asio4AllPrivate.h" // ASIO4ALL Private API v2.0 - panel settings in presets (v2.2.4)
#include "DualAsio.h"       // dual-ASIO bridge with virtual clock
#include "WasapiPeriods.h"  // IAudioClient3 engine-period queries
#include <juce_audio_devices/juce_audio_devices.h>
#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_data_structures/juce_data_structures.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include <juce_gui_extra/juce_gui_extra.h>
#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <mutex>

// Audinaut v2 - MainComponent.
//
// A single window that routes:
//   audio in  (any input device)  -> audio out (any output device)
//   MIDI in   (any MIDI device)   -> MIDI out  (any MIDI device, thru)
// with selectable driver type, buffer size / sample rate, input gain,
// and a separate output/master volume. Lightweight: passthrough only,
// no effects, no recording, no plugin hosting.
//
// v2.2.2 changes over v2.2.1:
//   * "Reverse direction" toggle: swaps the audio in/out devices
//     (and their channel pairs) so audio flows the other way -
//     for recording whatever is playing on the PC/Mac into the
//     MPC Sample / G2. Reversed, the input is the Scarlett 4i4
//     Loopback (Focusrite Control 2: Mix C -> Loopback, Playback
//     1-2 up - Loopback appears as Scarlett input channels 5-6)
//     and the output is the MPC Sample / G2 USB audio. On macOS
//     the equivalent input is BlackHole (channels 1-2). Routing
//     is stopped before a direction / channel change (the toggle
//     and the channel boxes stop routing first) - the user presses
//     Start again. The dual-ASIO engine is untouched (shelved).
//   * Input / output channel selectors: a stereo pair can now be
//     picked per direction (1-2, 3-4, 5-6, ... 23-24) instead of
//     always opening channels 1+2. The JUCE callback is unchanged:
//     JUCE passes only the opened channels, indices 0/1 mapping
//     to the selected pair. Default is 1-2 both ways, so normal
//     direction behaves exactly as v2.2.1.
//   * The v2.2.1 notes below still apply.
//
// v2.2.5 changes over v2.2.4:
//   * ASIO4ALL Private API constants corrected from REA analysis of
//     the real ASIO4ALL 2.22 binary (11 Dec 2026): ENABLED =
//     0x80000000, FORCESRC = 0x00020000, error codes 0xA4AE....,
//     string properties return a const char* pointer, Enumerate
//     returns an error code, dwDataFlow 1 = out / 2 = in. The
//     v2.2.4 reconstruction could never flip the panel (fail-closed
//     gate refused); v2.2.5 should. See Asio4AllPrivate.h.
//   * Preset-load ASIO4ALL buffer: loading an ASIO/ASIO4ALL preset
//     sets the panel per-device buffer to the preset buffer on the
//     enabled devices, even with no captured <Asio4All> section and
//     even when ASIO4ALL shows the hourglass (inactive device).
//     Re-applied once just before routing starts, while idle.
//   * UI height: default window 780x920 (was 780x1430, taller than
//     a 2K screen). Small explanation text moved into tooltips
//     (direction hint, engine periods, generic feedback warning,
//     Dual ASIO explanations); Dual ASIO section has a Show/Hide
//     expand/contract control, contracted by default (UI only -
//     the dual-ASIO engine is still shelved, untouched).
//
// v2.2.4 changes over v2.2.3:
//   * Presets now also capture and restore ASIO4ALL's own panel
//     settings via its proprietary Private API v2.0 (IA4APRIVATE,
//     Asio4AllPrivate.h/.cpp) - which WDM devices are powered on,
//     per-device buffer size, latency compensation, resample flag.
//     Saving a preset while routing is stopped and the driver is
//     ASIO / ASIO4ALL captures the panel into the preset file
//     (<Asio4All>); loading the preset restores the panel first
//     (driver idle - loading stops routing first), then Audinaut's
//     own settings. Switching "MPC -> Scarlett" to "PC -> Sample"
//     flips the ASIO4ALL panel too. Windows-only; Mac presets are
//     unaffected. The official header iaa4aprv.h was not obtainable
//     on the build VM (see Asio4AllPrivate.h) - the flag bits follow
//     the order the official doc lists them, windows-build.ps1
//     checks them against an official header if one is found on
//     the PC, and a runtime verification gate refuses to write
//     unless the captured ENABLED bit discriminates and agrees
//     device/interface-wide. Any failure degrades gracefully:
//     the preset still loads its Audinaut settings and the status
//     line says the panel needs manual setup. The registry route
//     is NOT used (ASIO4ALL docs: not all settings round-trip
//     through the registry). The dual-ASIO engine is untouched
//     (shelved).
//
// v2.2.3 changes over v2.2.2:
//   * Presets: Save / Load / Delete / Rename for ALL settings
//     (see the Presets section - one XML file per preset in a
//     Presets folder next to the settings file, so they survive
//     restarts and reinstalls). Loading a preset stops routing
//     first - the user presses Start again. Two presets are
//     seeded on first launch: "MPC -> Scarlett" (normal, buffer
//     128) and "PC -> Sample" (reversed, Loopback 5-6 in,
//     buffer 1024). Autostart and routing state are NOT in a
//     preset - autostart stays as the OS has it, routing always
//     starts off. The dual-ASIO engine is untouched (shelved).
//
// v2.2.1 changes over v2.2.0 (dual-ASIO hardening - the 2.2.0
//   engine ran silent and crashed on the real MPC/Scarlett drivers):
//   * Every driver call in the dual-ASIO open/start path is now
//     SEH-guarded (init, getChannels, getSampleRate, setSampleRate,
//     getBufferSize, getLatencies, getChannelInfo, createBuffers,
//     start) - a fault inside a vendor driver fails the open with a
//     clear error naming the driver and the call instead of killing
//     the app (BEX64).
//   * Teardown race fixed: stop() drains the in-flight driver
//     callbacks (atomic counter) before destroying the driver
//     objects, instead of a fixed 20 ms sleep; the static dispatch
//     is cleared before teardown, not after.
//   * Unsupported (MSB) sample formats are rejected at open with
//     the format named - the old size-only check let MSB formats
//     through, and every sample then converted to 0.0f (flat
//     meters, no error). The input/output sample types are logged
//     and shown in the status line at Start. A silence watchdog
//     warns in the status line when the dual-ASIO input peak is
//     exactly 0 for ~2 s while routing is on.
//   * Start-up sanity check now tracks input and output callback
//     counts separately - a single shared counter passed when only
//     the output driver called back.
//   * disposeBuffers is only called when buffers were actually
//     created (and its return value is checked); the createBuffers
//     retry disposes any partially-created first attempt.
//   * Single-instance lock: a second launch does not open the audio
//     drivers - it brings the running window to the front
//     (JUCE moreThanOneInstanceAllowed() / anotherInstanceStarted).
//     Autostart and routing-default-OFF are unchanged.
//   * Driver-call failure codes now propagate as errors through
//     start(), and a driver that is already in use fails with a
//     clear "already in use by another application" message naming
//     the driver.
//   * The v2.2.0 notes below still apply.
//
// v2.2.0 changes over v2.1.0:
//   * Dual ASIO: when the ASIO in/out devices differ, both native
//     drivers are opened at once (DualAsioEngine, outside JUCE's
//     single-device manager) with a virtual clock - the output
//     device is master by default, the input stream is resampled to
//     match, drift is measured from the ring-buffer fill and a slow
//     controller nudges the resample ratio. Toggles: virtual clock
//     on/off (default on), master clock input/output (default
//     output), minimal drift FIFO (default on), MMCSS Pro Audio
//     (default on, Windows only). Same device for in and out is
//     still plain single-device ASIO; if a native ASIO driver fails
//     to open, the app falls back to Windows Audio (Low Latency
//     Mode) with a clear message.
//   * ASIO in/out differing no longer silently switches the input
//     (the 2.1.0 trap) - it is the dual-ASIO mode, and the status
//     readout says so.
//   * Mojibake fix: the em dash (U+2014) is gone from UI strings -
//     plain hyphens only. /utf-8 stays in the MSVC block.
//   * Buffer options down to 32 samples (16 if the driver accepts
//     it); the list is validated against the device's available
//     sizes, and in Low Latency Mode the requested size is rounded
//     to a valid engine period (multiple of the fundamental period,
//     within [min, max]) with a fallback to the default period
//     instead of failing the open. Per-device engine periods
//     (min/default/fundamental/max) are logged and shown.
//   * Levels: fresh-install defaults are input gain 0 dB and output
//     volume 100% (0 dB) - the app adds no gain of its own. Both
//     controls can go above 0 dB (output to +12 dB), and each has a
//     "Use system level" toggle that disables its slider and uses
//     the system level (0 dB). Saved settings still override.
//   * MMCSS "Pro Audio" + lock-free callback: the dual-ASIO driver
//     threads register with MMCSS at critical priority; meters are
//     atomics; callback timing (p99/max) is logged and shown.
//   * The v2.1.0 notes below still apply.
//   * Output is NOT muted by default on first launch (v2.0.0 muted
//     it); the mute button and persistence are unchanged - only the
//     first-launch default changed (see kDefaultOutputMuted).
//   * ASIO driver type is enabled when the Steinberg ASIO SDK is
//     present at build time (JUCE_ASIO=1, see CMakeLists.txt). ASIO
//     is single-device: in and out must be the same driver, so
//     applyAudioSetup() aligns them and says so (it cannot combine
//     e.g. MPC ASIO in with Scarlett ASIO out - use a WASAPI type
//     for that). WASAPI exclusive stays an option, never a default.
//   * Latency readout: the actual-latency label now shows the
//     device's reported input/output latency in ms plus the
//     effective buffer and sample rate, so the lag can be compared
//     per driver type instead of guessed.
//
// Threading: the audio callback runs on the audio thread and only
//   * Explicit driver-type selector (WASAPI / DirectSound / ASIO on
//     Windows, CoreAudio on macOS, ALSA/JACK on Linux), persisted.
//     WASAPI exclusive mode is a driver type in stock JUCE 8.0.8 -
//     "Windows Audio (Exclusive Mode)" - selected here, plus a
//     dedicated toggle that switches between the shared and
//     exclusive WASAPI types. See applyAudioSetup() and README.md.
//   * Audio input is limited to stereo channels 1+2 instead of
//     opening every channel a device offers (the MPC One G2 presents
//     24 channels to Windows). Falls back to the device defaults if
//     a device cannot open stereo in.
//   * System tray icon (Windows/macOS/Linux via JUCE's
//     SystemTrayIconComponent): closing the window hides it to the
//     tray instead of quitting; Quit is via the tray menu. The tray
//     menu shows/hides the window, enables/disables routing, and
//     toggles autostart. The tray icon/tooltip shows routing state.
//   * Autostart toggle (Windows Run registry key, macOS LaunchAgent
//     plist; not available on Linux), persisted, defaults OFF.
//   * Routing is NEVER auto-started: every launch starts with
//     routing disabled, including autostart launches. The user must
//     enable it manually each time. The Start/Stop button, the tray
//     menu item and the saved setting all reflect the same state -
//     there is one switch, not three.
//
// Threading: the audio callback runs on the audio thread and only
// touches atomics. The MIDI callback runs on JUCE's MIDI thread and
// only touches atomics plus a mutex-guarded log queue, which the UI
// timer drains. All device (re)opens happen on the message thread.
class MainComponent : public juce::Component,
                      public juce::AudioIODeviceCallback,
                      public juce::MidiInputCallback,
                      public juce::Timer
{
public:
    MainComponent();
    ~MainComponent() override;

    void paint (juce::Graphics&) override;
    void resized() override;

    // AudioIODeviceCallback
    void audioDeviceIOCallbackWithContext (const float* const* inputChannelData,
                                           int numInputChannels,
                                           float* const* outputChannelData,
                                           int numOutputChannels,
                                           int numSamples,
                                           const juce::AudioIODeviceCallbackContext& context) override;
    void audioDeviceAboutToStart (juce::AudioIODevice* device) override;
    void audioDeviceStopped() override;

    // MidiInputCallback
    void handleIncomingMidiMessage (juce::MidiInput* source,
                                    const juce::MidiMessage& message) override;

    void timerCallback() override;

    // Used by the --smoke-test path in Main.cpp.
    bool smokeTestPassed() const { return smokeTestOk; }
    void runSmokeTest();

    // v2.2.5 default window size: fits a 2K (2560x1440) screen
    // with room to spare, Dual ASIO contracted. Expanding Dual
    // ASIO grows the layout inside the same window (the MIDI log
    // gives up the room); the window stays resizable.
    static constexpr int kDefaultWindowWidth = 780;
    static constexpr int kDefaultWindowHeight = 920;

    // The Audinaut wave icon (assets/audinaut-icon.png, embedded via
    // AudinautBinaryData): 1024x1024 RGBA, transparent corners.
    // Used for the main window icon (Linux, by MainWindow in
    // Main.cpp) and the tray icon.
    static juce::Image loadAppIconImage();

    // --- tray / window (used by MainWindow in Main.cpp) --------------
    // Callbacks Main.cpp wires up so the tray can show/hide the window.
    std::function<void()> showWindowCallback, hideWindowCallback;
    bool isTraySupported() const;
    void showWindow();
    void hideWindow();
    void toggleWindowVisibility();

    // The one routing switch: Start/Stop button, tray menu and the
    // saved setting all go through here.
    void setRoutingEnabled (bool enable);
    bool isRoutingEnabled() const { return routingOn.load(); }

    // Autostart (Windows Run key / macOS LaunchAgent; Linux: unsupported).
    bool isAutostartSupported() const;
    bool getAutostartFromOS() const;
    void setAutostart (bool enable);

private:
    // ---- tray icon ----------------------------------------------------
    // Subclassed only to get mouse events: left-click toggles the
    // window, right-click (or any click on macOS) shows the menu,
    // double-click shows the window.
    struct TrayIcon : public juce::SystemTrayIconComponent
    {
        explicit TrayIcon (MainComponent& owner_) : owner (owner_) {}
        void mouseDown (const juce::MouseEvent& e) override;
        void mouseDoubleClick (const juce::MouseEvent& e) override;
        MainComponent& owner;
    };
    std::unique_ptr<TrayIcon> trayIcon;
    void updateTrayIcon();
    void showTrayMenu();
    void handleTrayMenuResult (int itemId);
    void quitApp();
    static juce::Image makeTrayIconImage (bool routingEnabled);
    // macOS tray items are template images (the OS tints them), so
    // the tray glyph there is the wave alone, in white, derived from
    // the icon - the dark navy background is dropped. On Windows and
    // Linux the colour icon is used instead.
    static juce::Image makeTrayTemplateImage();

    // ---- level meter -------------------------------------------------
    struct Meter : public juce::Component
    {
        void setLevel (float v) { level = v; repaint(); }
        void paint (juce::Graphics& g) override
        {
            g.fillAll (juce::Colour (0xff1a1a1a));
            const float w = (float) getWidth() * juce::jlimit (0.0f, 1.0f, level);
            g.setColour (level > 0.9f ? juce::Colour (0xffe04040)
                                      : juce::Colour (0xff3fae5a));
            g.fillRect (0.0f, 0.0f, w, (float) getHeight());
        }
        float level = 0.0f;
    };

    // ---- audio / MIDI state ------------------------------------------
    juce::AudioDeviceManager deviceManager;
    std::vector<std::unique_ptr<juce::MidiInput>> midiIns; // "All" opens every input
    std::unique_ptr<juce::MidiOutput> midiOut;
    juce::ApplicationProperties appProperties;

    // Audio-thread state (atomics only - never lock in the callback).
    std::atomic<float> inputGainLinear { 1.0f };    // from input gain dB
    std::atomic<float> outputVolumeLinear { 0.0f }; // from output volume
    std::atomic<bool>  inputMuted  { false };
    std::atomic<bool>  outputMuted { false };       // v2.1.0: NOT muted on first launch
    std::atomic<bool>  routingOn   { false };       // always false at startup
    std::atomic<float> inPeak  { 0.0f };
    std::atomic<float> outPeak { 0.0f };

    // Silence watchdog (v2.2.1, message thread only - updated from
    // timerCallback): counts consecutive timer ticks (~15 Hz) with
    // a zero dual-ASIO input peak while routing is on. Warns once
    // at ~2 s so a silent input is diagnosable instead of invisible.
    int  silentInputTicks = 0;
    bool silentInputWarned = false;

    // MIDI-thread state.
    std::atomic<bool> midiThru { true };
    std::atomic<int>  midiChannelFilter { 0 }; // 0 = All, else 1..16
    std::mutex midiLogMutex;
    std::deque<juce::String> midiLogQueue;      // drained by timer

    // ---- settings (message thread) -----------------------------------
    // WASAPI driver-type names as JUCE reports them (see
    // WASAPIAudioIODeviceType::getDeviceTypename in JUCE 8.0.8,
    // modules/juce_audio_devices/native/juce_WASAPI_windows.cpp).
    static const char* const kWasapiShared;
    static const char* const kWasapiExclusive;
    static const char* const kWasapiLowLatency;
    // ASIO driver-type name as JUCE reports it
    // (ASIOAudioIODeviceType, juce_ASIO_windows.cpp:1448).
    static const char* const kAsio;

    // v2.2.0 first-launch defaults for the output: NOT muted, 100%
    // (0 dB) - the app passes audio through at exactly the Windows
    // system level and adds no gain of its own. Only used when the
    // settings file has no saved value; a saved mute/volume from an
    // earlier version is still respected.
    static constexpr bool  kDefaultOutputMuted = false;
    static constexpr float kDefaultOutputVolumePercent = 100.0f;

    juce::String selectedAudioInName, selectedAudioOutName;
    juce::String selectedMidiInName,  selectedMidiOutName; // "" = None, "All" for MIDI in
    juce::String selectedDriverType; // "" = first available type (v1 behaviour)
    // Device names per driver type, built by refreshDeviceLists().
    std::map<juce::String, std::pair<juce::StringArray, juce::StringArray>> devicesByType;
    int selectedBufferSize = 512;
    double selectedSampleRate = 44100.0;
    float inputGainDb = 0.0f;
    float outputVolumePercent = kDefaultOutputVolumePercent; // 0..100
    bool outputMutedSetting = kDefaultOutputMuted;
    bool inputMutedSetting = false;
    bool midiThruSetting = true;
    int  midiChannelSetting = 0;                // 0 = All
    bool wasapiExclusiveSetting = false;        // == selectedDriverType is exclusive WASAPI
    bool autostartSetting = false;              // mirrored from the OS; defaults OFF
    bool routingEnabledSetting = false;         // saved, but ALWAYS reset to false at startup
    // v2.2.0: "Use system level" toggles - when on, the matching
    // slider is disabled and that path uses the system level (0 dB).
    // Fresh install: on (the default IS the system level). Upgrade
    // with saved levels: off, so the saved slider values still apply
    // (see loadSettings - the default is isFirstLaunch).
    bool useSystemInputLevel = true;
    bool useSystemOutputLevel = true;
    // v2.2.2 dual-ASIO settings (persisted; see DualAsio.h).
    bool virtualClockSetting = true;   // resample + drift correction
    bool masterInputSetting = false;   // false = output device is master
    bool minimalFifoSetting = true;    // minimal drift FIFO (one buffer of slack)
    bool mmcssSetting = true;          // MMCSS "Pro Audio" on the driver threads
    // v2.2.2 reverse-direction + channel-pair settings (persisted).
    // reverseDirectionSetting: false = normal (in -> out as picked),
    // true = reversed (the two devices are swapped). inputChannelBase
    // / outputChannelBase: 0-based first channel of the stereo pair
    // (0 = channels 1-2, 4 = channels 5-6 = Scarlett Loopback).
    bool reverseDirectionSetting = false;
    int  inputChannelBase = 0;
    int  outputChannelBase = 0;
    // v2.2.5: an ASIO/ASIO4ALL preset was loaded and its buffer
    // must be (re-)applied to the ASIO4ALL panel just before the
    // next Start, while the driver is still idle. The value used
    // is selectedBufferSize at Start time, so a manual buffer
    // change after loading the preset is honoured.
    bool pendingAsio4AllBuffer = false;
    // v2.2.5 UI: Dual ASIO section expanded? Contracted by
    // default; UI only, not persisted, not in presets.
    bool dualAsioExpanded = false;
    bool isFirstLaunch = false;
    bool smokeTestOk = false;

    // ---- dual-ASIO state (v2.2.0) ------------------------------------
    DualAsioEngine dualAsio;
    CallbackTimingStats timingInStats, timingOutStats; // p99/max per callback
    bool usingDualAsio = false; // the dual-ASIO engine (not JUCE) is driving audio
    WasapiEnginePeriods inPeriods, outPeriods; // Low Latency Mode periods
    juce::String dualAsioNote; // one-line note for the dual-ASIO readout

    // ---- UI -----------------------------------------------------------
    juce::Label headingAudioIn, headingAudioOut, headingDriver, headingMidiIn, headingMidiOut,
                headingBuffer, headingDualAsio, headingStatus, headingMidiLog, headingDirection,
                headingPresets;
    juce::Label labelAudioIn, labelInputGain, labelAudioOut, labelOutputVolume,
                labelMidiIn, labelMidiOut, labelMidiChannel,
                labelDriverType, labelBuffer, labelSampleRate, labelInMeter, labelOutMeter,
                labelInputChannels, labelOutputChannels, labelPreset;
    juce::ComboBox audioInBox, audioOutBox, midiInBox, midiOutBox;
    juce::ComboBox bufferBox, sampleRateBox, midiChannelBox, driverTypeBox;
    juce::ComboBox inputChannelBox, outputChannelBox; // v2.2.2 stereo-pair selectors
    juce::ComboBox presetBox; // v2.2.3: saved presets - picking one loads it
    juce::TextEditor presetNameEditor; // v2.2.3: name for Save / Rename
    juce::TextButton savePresetButton { "Save preset" };
    juce::TextButton deletePresetButton { "Delete" };
    juce::TextButton renamePresetButton { "Rename" };
    juce::Label directionHintLabel; // v2.2.2 hint text; v2.2.5: shown as a tooltip, label hidden
    juce::TooltipWindow tooltipWindow { this, 600 }; // v2.2.5: explanation text lives in tooltips
    juce::TextButton dualAsioExpandButton { "Show" }; // v2.2.5: expand/contract Dual ASIO (UI only)
    juce::Slider inputGainSlider, outputVolumeSlider;
    juce::Label inputGainValueLabel, outputVolumeValueLabel;
    juce::Label latencyLabel, statusLabel, actualLabel, warningLabel;
    juce::Label enginePeriodsLabel, dualAsioLabel;
    juce::TextButton startStopButton { "Start routing" };
    juce::TextButton refreshButton { "Refresh devices" };
    juce::ToggleButton inputMuteButton { "Mute input" };
    juce::ToggleButton outputMuteButton { "Mute output" };
    juce::ToggleButton midiThruButton { "MIDI thru on" };
    juce::ToggleButton exclusiveModeButton { "WASAPI exclusive mode" };
    juce::ToggleButton autostartButton { "Start with Windows" };
    // v2.2.0 toggles (see the toggle-logic table in
    // syncDualAsioToggles()).
    juce::ToggleButton useSystemInputButton { "Use system level" };
    juce::ToggleButton useSystemOutputButton { "Use system level" };
    juce::ToggleButton virtualClockButton { "Virtual clock (resample to master)" };
    juce::ToggleButton masterClockButton { "Input is master clock (off = output is master)" };
    juce::ToggleButton minimalFifoButton { "Minimal drift FIFO (one buffer of slack)" };
    juce::ToggleButton mmcssButton { "MMCSS Pro Audio (takes effect on next Start)" };
    // v2.2.2: reverse direction (see setReverseDirection()).
    juce::ToggleButton reverseDirectionButton { "Reverse direction" };
    juce::TextEditor midiLog;
    Meter inMeter, outMeter;

    void buildUi();
    void refreshDeviceLists();
    void refreshDriverTypeList();   // fills driverTypeBox from available types
    void refillAudioDeviceBoxes();  // fills in/out boxes from the chosen type
    void applyDriverTypeSelection(); // type box change -> lists + exclusive toggle
    void syncExclusiveToggle();     // toggle state/enabled from selectedDriverType
    void syncAutostartToggle();     // toggle state/enabled from autostartSetting
    // v2.2.0:
    bool isDualAsioSelected() const; // ASIO type + different in/out devices
    void syncDualAsioToggles();  // enable/disable the dual-ASIO + system-level toggles
    void syncSystemLevelToggles(); // slider enabled state from the system-level toggles
    void applyInputGain();       // recompute inputGainLinear from gain + system toggle
    void applyOutputVolume();    // recompute outputVolumeLinear from slider + system toggle
    static float outputSliderToDb (float sliderPos); // slider 0..112 -> dB (-60..+12)
    static float outputDbToSlider (float db);        // dB (-60..+12) -> slider 0..112
    static juce::String outputVolumeDbText (float sliderPos);
    bool startDualAsio();        // open both ASIO drivers via DualAsioEngine
    bool fallbackToWasapiLowLatency (const juce::String& reason); // dual-ASIO failed
    void stopAudioPath();        // stop whichever audio path is running
    void refreshBufferList();    // validate the buffer list against the open device
    void refreshWasapiPeriods(); // query + show engine periods (WASAPI types)
    int roundedBufferForLowLatency (int requested) const;
    void updateDualAsioLabel();  // live dual-ASIO readout (drift, fill, xruns, timing)
    // v2.2.1: silence watchdog - returns true on the tick the
    // warning should be shown (input peak exactly 0 for ~2 s while
    // routing is on). A non-zero peak or routing off resets it.
    bool updateSilenceWatchdog (float peak, bool active);
    DualAsioSettings currentDualAsioSettings() const;
    void applyDualAsioSettings (bool restartIfNeeded); // push toggles into the engine
    void loadSettings();
    void saveSettings();
    bool applyAudioSetup();          // (re)open audio with current choices
    void applyMidiDevices();         // (re)open MIDI with current choices
    void updateLatencyLabel();
    void updateStartStopButton();
    void setStatus (const juce::String& message);
    void logMidi (const juce::String& line);
    void drainMidiLog();
    static float dbToLinear (float db);
    static float percentToDb (float percent); // 0..100 -> -60..0 dB
    static juce::String dbText (float db);
    static double samplesToMs (int samples, double sampleRate);
    static juce::String describeMidi (const juce::MidiMessage& m);
    // Stereo input channels 1+2 as a JUCE channel bitmask (bits 0,1).
    static juce::BigInteger stereoInputChannels();
    // v2.2.2: stereo pair starting at a 0-based channel base as a
    // JUCE channel bitmask (base 0 = channels 1-2, base 4 = 5-6).
    static juce::BigInteger channelPairMask (int base);
    static int clampChannelBase (int base); // even, 0..22
    static juce::String channelPairText (int base); // "1-2", "5-6", ...
    // v2.2.2 reverse direction: stops routing if on, swaps the
    // in/out devices (and their channel pairs), and - when reversing
    // onto a Scarlett/Focusrite input - defaults the input pair to
    // 5-6 (Loopback). No-op when already in the requested direction.
    void setReverseDirection (bool reversed);
    void syncReverseToggle(); // toggle + hint text from the setting
    // v2.2.2 feedback guard: blocks routing when the input is a
    // loopback source (Scarlett Loopback 5-6, BlackHole, Stereo Mix,
    // ...) and the output feeds the same device's playback that the
    // loopback carries. Pure predicate (unit-tested in the smoke
    // test) + current-selection check + UI refresh.
    static bool loopbackFeedbackRisk (const juce::String& inName, int inBase,
                                      const juce::String& outName, int outBase);
    static juce::String normalisedDeviceName (const juce::String& name);
    static bool isLoopbackInput (const juce::String& inName, int inBase);
    bool isLoopbackFeedbackBlocked() const;
    juce::String loopbackFeedbackMessage() const;
    void updateFeedbackGuard(); // warning label + Start button state
    bool setAutostartInOS (bool enable); // platform write; false if unsupported/failed

    // ---- presets (v2.2.3) -------------------------------------------
    // One XML file per preset in a Presets folder next to the
    // settings file, so presets survive restarts and reinstalls
    // (they live in the user settings folder, not the install
    // folder). A preset holds ALL routing settings - devices,
    // channels, driver type, buffer, sample rate, gains/mutes,
    // MIDI, reverse direction and the dual-ASIO toggles. It does
    // NOT hold autostart (the OS is the source of truth there)
    // or routing state (routing always starts off).
    // presetFolderOverride is test-only: the smoke test points
    // the presets at a temp folder so it does not touch the
    // user's real presets.
    static juce::File presetFolderOverride;
    juce::File presetsFolder; // computed in the constructor from the settings file location
    juce::File getPresetsFolder() const;
    static juce::String sanitisePresetName (const juce::String& name); // filename-safe, "" if blank
    juce::File presetFileFor (const juce::String& name) const;
    juce::StringArray listPresetNames() const; // display names, sorted
    void refreshPresetList(); // refill presetBox; keeps the selection if still there
    std::unique_ptr<juce::XmlElement> capturePresetXml (const juce::String& name) const;
    bool applyPresetXml (const juce::XmlElement& xml); // stops routing first; false if not a preset
    bool savePreset (const juce::String& name); // false + status if the name is blank
    bool loadPreset (const juce::String& name); // false + status if not found / not a preset
    bool deletePreset (const juce::String& name);
    bool renamePreset (const juce::String& oldName, const juce::String& newName);
    void seedDefaultPresets(); // "MPC -> Scarlett" + "PC -> Sample", only if the folder is empty
    void syncUiFromSettings(); // every control from the member settings (after a preset load)
    // v2.2.5: show/hide the Dual ASIO controls (UI only).
    void setDualAsioExpanded (bool expanded);
    // v2.2.5: apply the preset buffer to the ASIO4ALL panel if a
    // preset load is pending and ASIO/ASIO4ALL is selected.
    // Returns a status note ("" when nothing was pending).
    // Windows-only in effect; a no-op elsewhere.
    juce::String applyPendingAsio4AllBuffer();

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MainComponent)
};
