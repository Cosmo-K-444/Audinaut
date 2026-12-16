#include "MainComponent.h"
#include <BinaryData.h> // AudinautBinaryData: the app icon (audinaut-icon.png)

//==============================================================================
namespace
{
// v2.2.0: down to 32 samples (16 if the driver accepts it). The
// list is validated against the open device's available sizes in
// refreshBufferList() - a size the device cannot do is not offered.
constexpr int kBufferSizes[] = { 16, 32, 64, 128, 256, 512, 1024, 2048 };
constexpr double kSampleRates[] = { 44100.0, 48000.0, 88200.0, 96000.0 };
constexpr const char* kMidiInNone = "None";
constexpr const char* kMidiInAll  = "All MIDI inputs";
constexpr const char* kMidiOutNone = "None";
}

// WASAPI driver-type names exactly as JUCE 8.0.8 reports them
// (WASAPIAudioIODeviceType::getDeviceTypename,
// modules/juce_audio_devices/native/juce_WASAPI_windows.cpp:1957).
const char* const MainComponent::kWasapiShared     = "Windows Audio";
const char* const MainComponent::kWasapiExclusive  = "Windows Audio (Exclusive Mode)";
const char* const MainComponent::kWasapiLowLatency = "Windows Audio (Low Latency Mode)";
// ASIO type name as JUCE reports it (ASIOAudioIODeviceType,
// modules/juce_audio_devices/native/juce_ASIO_windows.cpp:1448).
const char* const MainComponent::kAsio = "ASIO";

// v2.2.3: test-only preset-folder override (see MainComponent.h).
juce::File MainComponent::presetFolderOverride;

//==============================================================================
MainComponent::MainComponent()
{
    // Properties file: Windows %APPDATA%\CosmoK\Audinaut\...,
    // macOS ~/Library/Application Support/CosmoK/Audinaut/...,
    // Linux ~/CosmoK/Audinaut/... (JUCE default on Linux).
    // NOTE (rename): v1 stored its settings under
    // CosmoK/DawRoutingApp, so the first launch of Audinaut starts
    // from defaults (no devices picked) - that is expected, not a
    // bug. v1's file is left alone, not migrated. v2.1.0 first
    // launch is unmuted (see kDefaultOutputMuted).
    juce::PropertiesFile::Options options;
    options.applicationName = "Audinaut";
    options.filenameSuffix = "settings";
    options.folderName = "CosmoK/Audinaut";
    options.osxLibrarySubFolder = "Application Support";
    appProperties.setStorageParameters (options);

    // v2.2.3 presets folder: next to the settings file (Windows
    // %APPDATA%\CosmoK\Audinaut, macOS ~/Library/Application
    // Support/CosmoK/Audinaut, Linux ~/CosmoK/Audinaut). That
    // folder survives reinstalls (it is not in the install
    // folder), so presets do too.
    if (auto* props = appProperties.getUserSettings())
        if (props->getFile().getParentDirectory() != juce::File())
            presetsFolder = props->getFile().getParentDirectory().getChildFile ("Presets");
    if (presetsFolder == juce::File())
        presetsFolder = juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
            .getChildFile ("CosmoK").getChildFile ("Audinaut").getChildFile ("Presets");

    loadSettings();

    // Open the default audio devices so enumeration works; the real
    // setup is applied when the user presses Start.
    deviceManager.initialiseWithDefaultDevices (2, 2);

    buildUi();
    refreshDeviceLists();
    updateLatencyLabel();
    updateStartStopButton();

    // v2.2.3 presets: seed two example setups if
    // the user has no presets yet, then list them. Seeding happens
    // once (only when the folder is empty) - a user preset is never
    // overwritten by a seed.
    seedDefaultPresets();
    refreshPresetList();

    // System tray: lives for the life of the app. Closing the main
    // window hides it to the tray (MainWindow asks us); Quit is via
    // the tray menu. Routing is never auto-started - routingOn is
    // false here regardless of the saved setting (see loadSettings).
    trayIcon = std::make_unique<TrayIcon> (*this);
    updateTrayIcon();

    startTimerHz (15); // meters + MIDI log drain
}

MainComponent::~MainComponent()
{
    stopTimer();
    routingOn = false;
    stopAudioPath();
    for (auto& in : midiIns) in->stop();
    midiIns.clear();
    midiOut.reset();
    deviceManager.removeAudioCallback (this);
    deviceManager.closeAudioDevice();
    saveSettings();
}

//==============================================================================
void MainComponent::paint (juce::Graphics& g)
{
    g.fillAll (juce::Colour (0xff141414));
}

void MainComponent::resized()
{
    // v2.2.5 compact layout: the v2.2.4 window was 780x1430,
    // taller than a typical 2K screen. Explanation text moved to
    // tooltips (direction hint, engine periods, generic warning),
    // Dual ASIO is contracted by default behind Show/Hide, and
    // paired controls share rows. Contracted, everything above
    // the MIDI log ends around y=810, so the default 780x920
    // window fits a 2K screen with room to spare; expanding Dual
    // ASIO (about +150) still fits, the log gives up the room.
    const int labelW = 118;
    const int margin = 10;
    const int rowH = 24;
    const int gap = 4;
    int y = margin;
    const int fullW = getWidth() - 2 * margin;
    const int ctrlX = margin + labelW + 8;
    const int ctrlW = getWidth() - margin - ctrlX;

    auto heading = [&] (juce::Component& c)
    {
        c.setBounds (margin, y, fullW, 18);
        y += 18 + 2;
    };
    auto row = [&] (juce::Label& label, juce::Component& control)
    {
        label.setBounds (margin, y, labelW, rowH);
        control.setBounds (ctrlX, y, ctrlW, rowH);
        y += rowH + gap;
    };
    auto sliderRow = [&] (juce::Label& label, juce::Slider& slider, juce::Label& value)
    {
        label.setBounds (margin, y, labelW, rowH);
        value.setBounds (getWidth() - margin - 72, y, 72, rowH);
        slider.setBounds (ctrlX, y, getWidth() - margin - 72 - 8 - ctrlX, rowH);
        y += rowH + gap;
    };
    auto fullRow = [&] (juce::Component& c, int h)
    {
        c.setBounds (margin, y, fullW, h);
        y += h + gap;
    };

    heading (headingAudioIn);
    row (labelAudioIn, audioInBox);
    sliderRow (labelInputGain, inputGainSlider, inputGainValueLabel);
    inputMuteButton.setBounds (ctrlX, y, 140, rowH);
    useSystemInputButton.setBounds (ctrlX + 148, y, 170, rowH);
    y += rowH + gap;

    heading (headingAudioOut);
    row (labelAudioOut, audioOutBox);
    sliderRow (labelOutputVolume, outputVolumeSlider, outputVolumeValueLabel);
    outputMuteButton.setBounds (ctrlX, y, 140, rowH);
    useSystemOutputButton.setBounds (ctrlX + 148, y, 170, rowH);
    y += rowH + gap;

    heading (headingDriver);
    row (labelDriverType, driverTypeBox);
#if JUCE_WINDOWS
    // WASAPI exclusive + autostart share one row (v2.2.5).
    exclusiveModeButton.setBounds (ctrlX, y, 240, rowH);
    autostartButton.setBounds (ctrlX + 248, y, 220, rowH);
    y += rowH + gap;
#else
    autostartButton.setBounds (ctrlX, y, 260, rowH);
    y += rowH + gap;
#endif

    // One MIDI heading for in + out (v2.2.5; headingMidiOut is
    // kept as a hidden label so nothing else has to change).
    heading (headingMidiIn);
    row (labelMidiIn, midiInBox);
    row (labelMidiOut, midiOutBox);
    midiThruButton.setBounds (margin, y, 150, rowH);
    labelMidiChannel.setBounds (margin + 160, y, 100, rowH);
    midiChannelBox.setBounds (margin + 268, y, 120, rowH);
    y += rowH + gap;

    heading (headingBuffer);
    // Buffer + sample rate share one row (v2.2.5). Engine periods
    // are a tooltip on the buffer controls now, not a label row.
    labelBuffer.setBounds (margin, y, 90, rowH);
    bufferBox.setBounds (margin + 94, y, 170, rowH);
    labelSampleRate.setBounds (margin + 278, y, 92, rowH);
    sampleRateBox.setBounds (margin + 374, y, 150, rowH);
    y += rowH + gap;
    fullRow (latencyLabel, 18);
    fullRow (actualLabel, 32); // two lines (buffer + in/out latency)

    // Direction (reverse) + channel pairs. The hint text is a
    // tooltip on the toggle/heading now (v2.2.5), not a label row.
    heading (headingDirection);
    reverseDirectionButton.setBounds (ctrlX, y, 260, rowH);
    y += rowH + gap;
    labelInputChannels.setBounds (margin, y, labelW, rowH);
    inputChannelBox.setBounds (ctrlX, y, 190, rowH);
    labelOutputChannels.setBounds (ctrlX + 202, y, 122, rowH);
    outputChannelBox.setBounds (ctrlX + 328, y, 190, rowH);
    y += rowH + gap;

#if JUCE_WINDOWS
    // Dual ASIO - heading row with the Show/Hide control; the
    // settings themselves only take room when expanded (v2.2.5,
    // contracted by default; UI only, engine untouched).
    headingDualAsio.setBounds (margin, y, fullW - 90, rowH);
    dualAsioExpandButton.setBounds (getWidth() - margin - 82, y, 82, rowH);
    y += rowH + gap;
    if (dualAsioExpanded)
    {
        fullRow (dualAsioLabel, 36); // mode / drift / timing readout
        virtualClockButton.setBounds (ctrlX, y, 420, rowH);
        y += rowH + gap;
        masterClockButton.setBounds (ctrlX, y, 420, rowH);
        y += rowH + gap;
        minimalFifoButton.setBounds (ctrlX, y, 420, rowH);
        y += rowH + gap;
        mmcssButton.setBounds (ctrlX, y, 420, rowH);
        y += rowH + gap;
    }
#endif // JUCE_WINDOWS

    heading (headingStatus);
    startStopButton.setBounds (margin, y, 170, 32);
    refreshButton.setBounds (margin + 182, y, 160, 32);
    y += 32 + gap;
    fullRow (statusLabel, 20);
    // Generic feedback warning is a tooltip on Start now; this
    // label only takes room when the loopback guard is blocking
    // (v2.2.5), so a blocked start is still impossible to miss.
    if (warningLabel.isVisible())
    {
        warningLabel.setBounds (margin, y, fullW, 32);
        y += 32 + gap;
    }

    // In + out meters share one row (v2.2.5).
    labelInMeter.setBounds (margin, y, 62, rowH);
    inMeter.setBounds (margin + 66, y + 3, 240, rowH - 6);
    labelOutMeter.setBounds (margin + 318, y, 68, rowH);
    outMeter.setBounds (margin + 390, y + 3, 240, rowH - 6);
    y += rowH + gap;

    heading (headingPresets);
    row (labelPreset, presetBox);
    presetNameEditor.setBounds (ctrlX, y, 300, rowH);
    savePresetButton.setBounds (ctrlX + 308, y, 110, rowH);
    deletePresetButton.setBounds (ctrlX + 426, y, 80, rowH);
    renamePresetButton.setBounds (ctrlX + 514, y, 80, rowH);
    y += rowH + gap;

    heading (headingMidiLog);
    midiLog.setBounds (margin, y, fullW, juce::jmax (48, getHeight() - y - margin));
}

//==============================================================================
// Settings
//==============================================================================
void MainComponent::loadSettings()
{
    auto* props = appProperties.getUserSettings();
    if (props == nullptr)
        return;

    isFirstLaunch = ! props->containsKey ("audioIn");
    selectedAudioInName  = props->getValue ("audioIn", "");
    selectedAudioOutName = props->getValue ("audioOut", "");
    selectedMidiInName   = props->getValue ("midiIn", kMidiInAll);
    selectedMidiOutName  = props->getValue ("midiOut", kMidiOutNone);
    selectedDriverType   = props->getValue ("driverType", "");
    selectedBufferSize   = props->getIntValue ("bufferSize", 512);
    selectedSampleRate   = props->getDoubleValue ("sampleRate", 44100.0);
    inputGainDb          = (float) props->getDoubleValue ("inputGainDb", 0.0);
    inputMutedSetting    = props->getBoolValue ("inputMuted", false);
    // v2.2.0: first launch starts UNMUTED at 100% (0 dB) - the mute
    // button and persistence are unchanged, only the default when
    // the settings file has no saved value. A saved mute/volume from
    // an earlier version is still respected.
    outputVolumePercent  = (float) props->getDoubleValue ("outputVolumePercent",
                                                         (double) kDefaultOutputVolumePercent);
    outputMutedSetting   = props->getBoolValue ("outputMuted", kDefaultOutputMuted);
    midiThruSetting      = props->getBoolValue ("midiThru", true);
    midiChannelSetting   = props->getIntValue ("midiChannel", 0);
    wasapiExclusiveSetting = props->getBoolValue ("wasapiExclusive", false);

    // v2.2.0: "Use system level" toggles. They default ON on a
    // fresh install (the default IS the system level, 0 dB) and OFF
    // on an upgrade with saved levels, so a saved gain/volume from
    // an earlier version still applies and is not reset.
    useSystemInputLevel  = props->getBoolValue ("useSystemInputLevel", isFirstLaunch);
    useSystemOutputLevel = props->getBoolValue ("useSystemOutputLevel", isFirstLaunch);
    // v2.2.0 dual-ASIO toggles (defaults: virtual clock on, output
    // is master, minimal FIFO on, MMCSS on).
    virtualClockSetting = props->getBoolValue ("virtualClock", true);
    masterInputSetting  = props->getBoolValue ("masterIsInput", false);
    minimalFifoSetting  = props->getBoolValue ("minimalFifo", true);
    mmcssSetting        = props->getBoolValue ("mmcss", true);
    // v2.2.2: reverse direction + channel pairs (defaults: normal
    // direction, channels 1-2 both ways - exactly the v2.2.1 setup).
    reverseDirectionSetting = props->getBoolValue ("reverseDirection", false);
    inputChannelBase  = clampChannelBase (props->getIntValue ("inputChannelBase", 0));
    outputChannelBase = clampChannelBase (props->getIntValue ("outputChannelBase", 0));

    // Routing is NEVER auto-started: every launch starts with routing
    // disabled, including autostart launches, even if routing was
    // enabled when the app last quit. The saved value is read and then
    // forced off - the user must enable routing manually each time.
    // (This mirrors the Windows-MCP tray app rule: default OFF on
    // startup, always.)
    routingEnabledSetting = false;
    props->setValue ("routingEnabled", false);

    // Autostart: the OS is the source of truth (registry / plist);
    // the saved value is only a mirror. Defaults OFF - nothing is
    // created at startup.
    autostartSetting = getAutostartFromOS();

    inputMuted  = inputMutedSetting;
    outputMuted = outputMutedSetting;
    applyInputGain();
    applyOutputVolume();
    midiThru = midiThruSetting;
    midiChannelFilter = midiChannelSetting;
}

void MainComponent::saveSettings()
{
    auto* props = appProperties.getUserSettings();
    if (props == nullptr)
        return;

    props->setValue ("audioIn", selectedAudioInName);
    props->setValue ("audioOut", selectedAudioOutName);
    props->setValue ("midiIn", selectedMidiInName);
    props->setValue ("midiOut", selectedMidiOutName);
    props->setValue ("driverType", selectedDriverType);
    props->setValue ("bufferSize", selectedBufferSize);
    props->setValue ("sampleRate", selectedSampleRate);
    props->setValue ("inputGainDb", (double) inputGainDb);
    props->setValue ("inputMuted", inputMutedSetting);
    props->setValue ("outputVolumePercent", (double) outputVolumePercent);
    props->setValue ("outputMuted", outputMutedSetting);
    props->setValue ("midiThru", midiThruSetting);
    props->setValue ("midiChannel", midiChannelSetting);
    props->setValue ("wasapiExclusive", wasapiExclusiveSetting);
    props->setValue ("autostart", autostartSetting);
    props->setValue ("routingEnabled", routingEnabledSetting);
    // v2.2.0 settings.
    props->setValue ("useSystemInputLevel", useSystemInputLevel);
    props->setValue ("useSystemOutputLevel", useSystemOutputLevel);
    props->setValue ("virtualClock", virtualClockSetting);
    props->setValue ("masterIsInput", masterInputSetting);
    props->setValue ("minimalFifo", minimalFifoSetting);
    props->setValue ("mmcss", mmcssSetting);
    // v2.2.2 settings.
    props->setValue ("reverseDirection", reverseDirectionSetting);
    props->setValue ("inputChannelBase", inputChannelBase);
    props->setValue ("outputChannelBase", outputChannelBase);
    props->saveIfNeeded();
}

//==============================================================================
// Presets (v2.2.3)
//==============================================================================
juce::File MainComponent::getPresetsFolder() const
{
    // Test override first (smoke test only - see the header).
    if (presetFolderOverride != juce::File())
        return presetFolderOverride;
    return presetsFolder;
}

juce::String MainComponent::sanitisePresetName (const juce::String& name)
{
    // Display name trimmed; filename-safe: letters, digits, space,
    // '-' and '_' kept, '>' / '<' dropped (so "MPC -> Scarlett"
    // becomes "MPC - Scarlett", not "MPC -_ Scarlett"), everything
    // else becomes '_', runs collapsed, max 64 chars. "" means "no
    // usable name" (caller reports it).
    juce::String clean;
    for (const auto ch : name.trim())
    {
        if (ch == '>' || ch == '<')
            continue;
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
            || (ch >= '0' && ch <= '9') || ch == ' ' || ch == '-' || ch == '_')
            clean += ch;
        else
            clean += "_";
    }
    while (clean.contains ("  "))
        clean = clean.replace ("  ", " ");
    clean = clean.trim();
    if (clean.length() > 64)
        clean = clean.substring (0, 64).trim();
    return clean;
}

juce::File MainComponent::presetFileFor (const juce::String& name) const
{
    return getPresetsFolder().getChildFile (sanitisePresetName (name) + ".xml");
}

juce::StringArray MainComponent::listPresetNames() const
{
    juce::StringArray names;
    const auto folder = getPresetsFolder();
    if (! folder.isDirectory())
        return names;
    for (const auto& f : folder.findChildFiles (juce::File::findFiles, false, "*.xml"))
    {
        // Display name is the name stored inside the file (the
        // filename is only the sanitised form of it).
        if (auto xml = juce::XmlDocument::parse (f))
            if (xml->hasTagName ("AudinautPreset"))
                names.add (xml->getStringAttribute ("name", f.getFileNameWithoutExtension()));
    }
    names.sort (true);
    return names;
}

void MainComponent::refreshPresetList()
{
    const juce::String selected = (presetBox.getSelectedId() > 0)
        ? presetBox.getItemText (presetBox.getSelectedId() - 1) : juce::String();
    presetBox.clear (juce::dontSendNotification);
    const auto names = listPresetNames();
    for (int i = 0; i < names.size(); ++i)
        presetBox.addItem (names[i], i + 1);
    int idx = names.indexOf (selected);
    if (idx >= 0)
        presetBox.setSelectedId (idx + 1, juce::dontSendNotification);
    else if (names.size() > 0)
        presetBox.setSelectedId (1, juce::dontSendNotification);
}

std::unique_ptr<juce::XmlElement> MainComponent::capturePresetXml (const juce::String& name) const
{
    // Same keys as saveSettings(), so a preset is exactly "the
    // current settings, named". Autostart and routing state are
    // deliberately NOT in a preset (see the header).
    auto xml = std::make_unique<juce::XmlElement> ("AudinautPreset");
    xml->setAttribute ("version", "2.2.5");
    xml->setAttribute ("name", name.trim());
    xml->setAttribute ("audioIn", selectedAudioInName);
    xml->setAttribute ("audioOut", selectedAudioOutName);
    xml->setAttribute ("midiIn", selectedMidiInName);
    xml->setAttribute ("midiOut", selectedMidiOutName);
    xml->setAttribute ("driverType", selectedDriverType);
    xml->setAttribute ("bufferSize", selectedBufferSize);
    xml->setAttribute ("sampleRate", selectedSampleRate);
    xml->setAttribute ("inputGainDb", inputGainDb);
    xml->setAttribute ("inputMuted", inputMutedSetting ? 1 : 0);
    xml->setAttribute ("outputVolumePercent", outputVolumePercent);
    xml->setAttribute ("outputMuted", outputMutedSetting ? 1 : 0);
    xml->setAttribute ("midiThru", midiThruSetting ? 1 : 0);
    xml->setAttribute ("midiChannel", midiChannelSetting);
    xml->setAttribute ("wasapiExclusive", wasapiExclusiveSetting ? 1 : 0);
    xml->setAttribute ("useSystemInputLevel", useSystemInputLevel ? 1 : 0);
    xml->setAttribute ("useSystemOutputLevel", useSystemOutputLevel ? 1 : 0);
    xml->setAttribute ("virtualClock", virtualClockSetting ? 1 : 0);
    xml->setAttribute ("masterIsInput", masterInputSetting ? 1 : 0);
    xml->setAttribute ("minimalFifo", minimalFifoSetting ? 1 : 0);
    xml->setAttribute ("mmcss", mmcssSetting ? 1 : 0);
    xml->setAttribute ("reverseDirection", reverseDirectionSetting ? 1 : 0);
    xml->setAttribute ("inputChannelBase", inputChannelBase);
    xml->setAttribute ("outputChannelBase", outputChannelBase);
    return xml;
}

void MainComponent::syncUiFromSettings()
{
    // Every control from the member settings, after a preset load.
    // Device lists are refilled first (driver type first, so the
    // in/out boxes are for that type); a preset device that is not
    // in this type falls back to the default, as before, and
    // refillAudioDeviceBoxes says so in the status line.
    refreshDeviceLists();
    inputGainSlider.setValue (inputGainDb, juce::dontSendNotification);
    inputGainValueLabel.setText (dbText (inputGainDb), juce::dontSendNotification);
    outputVolumeSlider.setValue (outputVolumePercent, juce::dontSendNotification);
    outputVolumeValueLabel.setText (outputVolumeDbText (outputVolumePercent),
                                    juce::dontSendNotification);
    inputMuteButton.setToggleState (inputMutedSetting, juce::dontSendNotification);
    outputMuteButton.setToggleState (outputMutedSetting, juce::dontSendNotification);
    useSystemInputButton.setToggleState (useSystemInputLevel, juce::dontSendNotification);
    useSystemOutputButton.setToggleState (useSystemOutputLevel, juce::dontSendNotification);
    midiThruButton.setToggleState (midiThruSetting, juce::dontSendNotification);
    midiChannelBox.setSelectedId (midiChannelSetting + 1, juce::dontSendNotification);
    bufferBox.setSelectedId (selectedBufferSize, juce::dontSendNotification);
    sampleRateBox.setSelectedId ((int) selectedSampleRate, juce::dontSendNotification);
    virtualClockButton.setToggleState (virtualClockSetting, juce::dontSendNotification);
    masterClockButton.setToggleState (masterInputSetting, juce::dontSendNotification);
    minimalFifoButton.setToggleState (minimalFifoSetting, juce::dontSendNotification);
    mmcssButton.setToggleState (mmcssSetting, juce::dontSendNotification);
    syncSystemLevelToggles();
    syncDualAsioToggles();
    syncReverseToggle(); // toggle + hint + channel boxes from the settings
    syncExclusiveToggle();
    applyInputGain();
    applyOutputVolume();
    midiThru = midiThruSetting;
    midiChannelFilter = midiChannelSetting;
    inputMuted = inputMutedSetting;
    outputMuted = outputMutedSetting;
    updateLatencyLabel();
    updateFeedbackGuard();
}

bool MainComponent::applyPresetXml (const juce::XmlElement& xml)
{
    if (! xml.hasTagName ("AudinautPreset"))
        return false;

    // Routing must be stopped before the devices / channels /
    // direction change - the audio path is re-opened on the next
    // Start, exactly like a manual direction / channel change.
    if (routingOn)
    {
        setRoutingEnabled (false);
        setStatus ("Routing stopped to load preset - press Start routing again.");
    }

    // Each key falls back to the current value when missing, so a
    // partial / older preset cannot zero a setting it never had.
    auto getStr = [&] (const char* key, const juce::String& current)
        { return xml.getStringAttribute (key, current); };
    auto getBool = [&] (const char* key, bool current)
        { return xml.hasAttribute (key) ? xml.getBoolAttribute (key, current) : current; };
    auto getInt = [&] (const char* key, int current)
        { return xml.hasAttribute (key) ? xml.getIntAttribute (key, current) : current; };
    auto getDouble = [&] (const char* key, double current)
        { return xml.hasAttribute (key) ? xml.getDoubleAttribute (key, current) : current; };

    selectedAudioInName  = getStr ("audioIn", selectedAudioInName);
    selectedAudioOutName = getStr ("audioOut", selectedAudioOutName);
    selectedMidiInName   = getStr ("midiIn", selectedMidiInName);
    selectedMidiOutName  = getStr ("midiOut", selectedMidiOutName);
    selectedDriverType   = getStr ("driverType", selectedDriverType);
    selectedBufferSize   = getInt ("bufferSize", selectedBufferSize);
    if (selectedBufferSize < 16) selectedBufferSize = 16;
    if (selectedBufferSize > 2048) selectedBufferSize = 2048;
    selectedSampleRate   = getDouble ("sampleRate", selectedSampleRate);
    inputGainDb          = (float) getDouble ("inputGainDb", inputGainDb);
    inputMutedSetting    = getBool ("inputMuted", inputMutedSetting);
    outputVolumePercent  = (float) getDouble ("outputVolumePercent", outputVolumePercent);
    outputMutedSetting   = getBool ("outputMuted", outputMutedSetting);
    midiThruSetting      = getBool ("midiThru", midiThruSetting);
    midiChannelSetting   = juce::jlimit (0, 16, getInt ("midiChannel", midiChannelSetting));
    wasapiExclusiveSetting = getBool ("wasapiExclusive", wasapiExclusiveSetting);
    useSystemInputLevel  = getBool ("useSystemInputLevel", useSystemInputLevel);
    useSystemOutputLevel = getBool ("useSystemOutputLevel", useSystemOutputLevel);
    virtualClockSetting  = getBool ("virtualClock", virtualClockSetting);
    masterInputSetting   = getBool ("masterIsInput", masterInputSetting);
    minimalFifoSetting   = getBool ("minimalFifo", minimalFifoSetting);
    mmcssSetting         = getBool ("mmcss", mmcssSetting);
    reverseDirectionSetting = getBool ("reverseDirection", reverseDirectionSetting);
    inputChannelBase     = clampChannelBase (getInt ("inputChannelBase", inputChannelBase));
    outputChannelBase    = clampChannelBase (getInt ("outputChannelBase", outputChannelBase));

    syncUiFromSettings();
    saveSettings();

    // ASIO4ALL panel restore (v2.2.4) + buffer (v2.2.5): a preset
    // saved with an <Asio4All> section has its panel settings
    // applied via the Private API while the driver is idle
    // (routing was stopped above), with the enabled devices'
    // buffer forced to this preset's buffer size - the panel
    // buffer must match the preset even if it was captured at a
    // different size, and even when ASIO4ALL shows the hourglass
    // (device enabled but inactive). A preset with no captured
    // section (e.g. the seeded "PC -> Sample") still gets its
    // buffer applied buffer-only; only the device on/off state
    // then needs the panel by hand. Either way the buffer is
    // re-applied once just before the next Start (driver idle),
    // in case the panel reverted it in between. Any failure
    // leaves Audinaut's own settings applied and says so.
    juce::String a4aMsg;
    pendingAsio4AllBuffer = false;
#if JUCE_WINDOWS
    if (selectedDriverType == "ASIO"
        && (a4aIsAsio4AllDriverName (selectedAudioInName)
            || a4aIsAsio4AllDriverName (selectedAudioOutName)))
    {
        pendingAsio4AllBuffer = true;
        if (auto snapshot = a4aSnapshotFromXml (xml))
        {
            juce::String note;
            const int rc = a4aApplySnapshot (
                a4aSnapshotWithBufferSize (*snapshot, selectedBufferSize), note);
            a4aMsg = " " + note;
            if (rc == 0)
                a4aMsg += " ASIO4ALL buffer set to "
                        + juce::String (selectedBufferSize) + " samples.";
        }
        else
        {
            juce::String note;
            a4aApplyBufferSize (selectedBufferSize, note);
            a4aMsg = " " + note + " This preset has no captured ASIO4ALL "
                     "device settings - check the panel device on/off by hand.";
        }
    }
#endif

    juce::String msg = "Preset '" + xml.getStringAttribute ("name", "Preset")
                       + "' loaded - press Start routing.";
    // A seed / saved note (e.g. the ASIO4ALL panel setup for
    // "PC -> Sample") is shown with the load message, so the
    // part Audinaut cannot do itself is not silently skipped.
    const auto note = xml.getStringAttribute ("note", "");
    if (note.isNotEmpty())
        msg += " Note: " + note;
    msg += a4aMsg;
    setStatus (msg);
    return true;
}

bool MainComponent::savePreset (const juce::String& name)
{
    const auto clean = sanitisePresetName (name);
    if (clean.isEmpty())
    {
        setStatus ("Save preset: type a name first.");
        return false;
    }
    const auto folder = getPresetsFolder();
    if (! folder.createDirectory())
    {
        setStatus ("Save preset: could not create the presets folder.");
        return false;
    }
    const auto file = presetFileFor (clean);
    const bool overwriting = file.existsAsFile();
    juce::String saveExtra;
    if (auto xml = capturePresetXml (clean))
    {
        // ASIO4ALL panel capture (v2.2.4, Windows only): when the
        // driver is ASIO and an ASIO4ALL device is selected, the
        // panel is captured into the preset - but only while
        // routing is stopped, because the Private API only
        // enumerates while the driver is idle. The note records
        // the outcome, so loading the preset says what happened.
        bool noteSet = false;
#if JUCE_WINDOWS
        if (selectedDriverType == "ASIO"
            && (a4aIsAsio4AllDriverName (selectedAudioInName)
                || a4aIsAsio4AllDriverName (selectedAudioOutName)))
        {
            if (routingOn)
            {
                saveExtra = " ASIO4ALL settings NOT captured - routing was on; "
                            "stop routing and save again to capture them.";
            }
            else
            {
                A4ASnapshot snapshot;
                juce::String captureError;
                if (a4aCaptureSnapshot (snapshot, captureError) == 0)
                {
                    xml->addChildElement (a4aSnapshotToXml (snapshot));
                    xml->setAttribute ("note", "ASIO4ALL settings captured ("
                        + juce::String ((int) snapshot.devices.size())
                        + " devices) - loading this preset restores the panel.");
                    noteSet = true;
                }
                else
                {
                    xml->setAttribute ("note", "ASIO4ALL settings could not be captured ("
                        + captureError + ") - set the panel by hand when loading this preset.");
                    noteSet = true;
                }
            }
        }
#endif
        // Keep a saved note if overwriting a preset that had one
        // and this save did not set a fresh one (e.g. the
        // "PC -> Sample" ASIO4ALL note on a non-ASIO save).
        if (! noteSet && overwriting)
            if (auto old = juce::XmlDocument::parse (file))
                if (old->hasTagName ("AudinautPreset"))
                    xml->setAttribute ("note", old->getStringAttribute ("note", ""));
        if (! xml->writeTo (file))
        {
            setStatus ("Save preset: could not write '" + clean + "'.");
            return false;
        }
    }
    refreshPresetList();
    presetBox.setSelectedId (listPresetNames().indexOf (clean) + 1, juce::dontSendNotification);
    setStatus (juce::String ("Preset '") + clean + (overwriting ? "' overwritten." : "' saved.") + saveExtra);
    return true;
}

bool MainComponent::loadPreset (const juce::String& name)
{
    const auto file = presetFileFor (name);
    if (! file.existsAsFile())
    {
        setStatus ("Preset '" + name + "' not found.");
        return false;
    }
    auto xml = juce::XmlDocument::parse (file);
    if (xml == nullptr || ! xml->hasTagName ("AudinautPreset"))
    {
        setStatus ("Preset '" + name + "' is not a valid Audinaut preset file.");
        return false;
    }
    return applyPresetXml (*xml);
}

bool MainComponent::deletePreset (const juce::String& name)
{
    const auto file = presetFileFor (name);
    if (! file.existsAsFile())
    {
        setStatus ("Preset '" + name + "' not found.");
        return false;
    }
    if (! file.deleteFile())
    {
        setStatus ("Delete preset: could not delete '" + name + "'.");
        return false;
    }
    refreshPresetList();
    setStatus ("Preset '" + name + "' deleted.");
    return true;
}

bool MainComponent::renamePreset (const juce::String& oldName, const juce::String& newName)
{
    const auto cleanNew = sanitisePresetName (newName);
    if (cleanNew.isEmpty())
    {
        setStatus ("Rename preset: type a new name first.");
        return false;
    }
    if (cleanNew == sanitisePresetName (oldName))
    {
        setStatus ("Rename preset: the new name is the same as the old one.");
        return false;
    }
    const auto oldFile = presetFileFor (oldName);
    if (! oldFile.existsAsFile())
    {
        setStatus ("Preset '" + oldName + "' not found.");
        return false;
    }
    const auto newFile = presetFileFor (cleanNew);
    if (newFile.existsAsFile())
    {
        setStatus ("Rename preset: a preset called '" + cleanNew + "' already exists.");
        return false;
    }
    auto xml = juce::XmlDocument::parse (oldFile);
    if (xml == nullptr || ! xml->hasTagName ("AudinautPreset"))
    {
        setStatus ("Preset '" + oldName + "' is not a valid Audinaut preset file.");
        return false;
    }
    xml->setAttribute ("name", cleanNew);
    if (! xml->writeTo (newFile) || ! oldFile.deleteFile())
    {
        newFile.deleteFile();
        setStatus ("Rename preset: could not rename '" + oldName + "'.");
        return false;
    }
    refreshPresetList();
    presetBox.setSelectedId (listPresetNames().indexOf (cleanNew) + 1, juce::dontSendNotification);
    setStatus ("Preset '" + oldName + "' renamed to '" + cleanNew + "'.");
    return true;
}

void MainComponent::seedDefaultPresets()
{
    // Only when the user has no presets at all - never overwrites
    // a user preset, and never re-seeds after one was deleted.
    const auto folder = getPresetsFolder();
    if (folder.isDirectory()
        && folder.findChildFiles (juce::File::findFiles, false, "*.xml").size() > 0)
        return;
    if (! folder.createDirectory())
        return;

    // Shared defaults for both seeded presets.
    auto baseXml = [] (const juce::String& name)
    {
        auto xml = std::make_unique<juce::XmlElement> ("AudinautPreset");
        xml->setAttribute ("version", "2.2.5");
        xml->setAttribute ("name", name);
        xml->setAttribute ("midiIn", "All MIDI inputs");
        xml->setAttribute ("midiOut", "None");
        xml->setAttribute ("sampleRate", 44100.0);
        xml->setAttribute ("inputGainDb", 0.0);
        xml->setAttribute ("inputMuted", 0);
        xml->setAttribute ("outputVolumePercent", 100.0);
        xml->setAttribute ("outputMuted", 0);
        xml->setAttribute ("midiThru", 1);
        xml->setAttribute ("midiChannel", 0);
        xml->setAttribute ("wasapiExclusive", 0);
        xml->setAttribute ("useSystemInputLevel", 1);
        xml->setAttribute ("useSystemOutputLevel", 1);
        xml->setAttribute ("virtualClock", 1);
        xml->setAttribute ("masterIsInput", 0);
        xml->setAttribute ("minimalFifo", 1);
        xml->setAttribute ("mmcss", 1);
        return xml;
    };

    // 1. "MPC -> Scarlett" - normal direction, MPC One G2 USB in
    // -> Scarlett 4i4 out, Windows Audio (Low Latency Mode),
    // buffer 128 - the working 2.2.1 setup.
    if (auto xml = baseXml ("MPC -> Scarlett"))
    {
        xml->setAttribute ("audioIn", "Microphone (MPC One Audio)");
        xml->setAttribute ("audioOut", "Speakers (Focusrite USB Audio)");
        xml->setAttribute ("driverType", "Windows Audio (Low Latency Mode)");
        xml->setAttribute ("bufferSize", 128);
        xml->setAttribute ("reverseDirection", 0);
        xml->setAttribute ("inputChannelBase", 0);
        xml->setAttribute ("outputChannelBase", 0);
        xml->writeTo (presetFileFor ("MPC -> Scarlett"));
    }

    // 2. "PC -> Sample" - reversed, Scarlett Loopback 5-6 in ->
    // MPC Sample Audio out, buffer 1024 (64 crackled, 1024 was
    // clean on 11 Dec 2026). Driver ASIO / ASIO4ALL v2, as
    // tested on the development setup. NOTE (v2.2.4): a preset can now capture the
    // ASIO4ALL panel itself, but a seed has no panel to capture
    // from - it was never saved on this machine. The note below
    // is shown when this preset loads, until the user sets the
    // panel once, stops routing, and Saves the preset again -
    // that save captures the panel into the preset, and from then
    // on loading it flips the panel too (see README, v2.2.4).
    if (auto xml = baseXml ("PC -> Sample"))
    {
        xml->setAttribute ("audioIn", "ASIO4ALL v2");
        xml->setAttribute ("audioOut", "ASIO4ALL v2");
        xml->setAttribute ("driverType", "ASIO");
        xml->setAttribute ("bufferSize", 1024);
        xml->setAttribute ("reverseDirection", 1);
        xml->setAttribute ("inputChannelBase", 4);
        xml->setAttribute ("outputChannelBase", 0);
        xml->setAttribute ("note", "ASIO4ALL panel not captured in this preset yet: "
                                   "set it by hand once (Focusrite USB Audio in and "
                                   "MPC Sample Audio out on, everything else off), "
                                   "stop routing, then Save preset 'PC -> Sample' "
                                   "again to capture it - after that, loading it "
                                   "flips the panel too.");
        xml->writeTo (presetFileFor ("PC -> Sample"));
    }
}

//==============================================================================
// UI construction. Input gain and output volume are separate rows with
// different labels, so they cannot be confused.
//==============================================================================
void MainComponent::buildUi()
{
    auto setupLabel = [] (juce::Label& l, const juce::String& text)
    {
        l.setText (text, juce::dontSendNotification);
        l.setColour (juce::Label::textColourId, juce::Colour (0xffdddddd));
        l.setFont (juce::Font (juce::FontOptions (14.0f)));
    };
    auto setupHeading = [] (juce::Label& l, const juce::String& text)
    {
        l.setText (text, juce::dontSendNotification);
        l.setColour (juce::Label::textColourId, juce::Colour (0xffe8b64c));
        l.setFont (juce::Font (juce::FontOptions (15.0f, juce::Font::bold)));
    };

    setupHeading (headingAudioIn, "Audio In");
    setupHeading (headingAudioOut, "Audio Out");
    setupHeading (headingDriver, "Driver");
    setupHeading (headingMidiIn, "MIDI");
    setupHeading (headingMidiOut, "MIDI Out"); // hidden in v2.2.5 (one MIDI heading)
    setupHeading (headingBuffer, "Buffer / Latency");
    setupHeading (headingDirection, "Direction");
    setupHeading (headingPresets, "Presets");
    setupHeading (headingStatus, "Routing status");
    setupHeading (headingMidiLog, "MIDI monitor");
    for (auto* h : { &headingAudioIn, &headingAudioOut, &headingDriver, &headingMidiIn,
                     &headingBuffer, &headingDirection, &headingPresets, &headingStatus, &headingMidiLog })
        addAndMakeVisible (h);
    // headingMidiOut / directionHintLabel / enginePeriodsLabel are
    // deliberately NOT made visible in v2.2.5: their text lives in
    // tooltips now (see below), which is part of how the window
    // contracted from 1430 to 920 high. The labels still hold the
    // text so the smoke test and readouts keep working.

    setupLabel (labelAudioIn, "Input device");
    setupLabel (labelInputGain, "Input gain");
    setupLabel (labelAudioOut, "Output device");
    setupLabel (labelOutputVolume, "Output volume");
    setupLabel (labelMidiIn, "MIDI input");
    setupLabel (labelMidiOut, "MIDI output");
    setupLabel (labelMidiChannel, "MIDI channel");
    setupLabel (labelDriverType, "Driver type");
    setupLabel (labelBuffer, "Buffer size");
    setupLabel (labelSampleRate, "Sample rate");
    setupLabel (labelInMeter, "In level");
    setupLabel (labelOutMeter, "Out level");
    setupLabel (labelInputChannels, "Input channels");
    setupLabel (labelOutputChannels, "Output channels");
    setupLabel (labelPreset, "Preset");
    for (auto* l : { &labelAudioIn, &labelInputGain, &labelAudioOut, &labelOutputVolume,
                     &labelMidiIn, &labelMidiOut, &labelMidiChannel, &labelDriverType,
                     &labelBuffer, &labelSampleRate, &labelInMeter, &labelOutMeter,
                     &labelInputChannels, &labelOutputChannels, &labelPreset })
        addAndMakeVisible (l);

    // --- Tooltips (v2.2.5) ---
    // Small explanation text that used to take label rows now
    // lives here; hover the control to read it. Dynamic ones
    // (direction hint, engine periods, Dual ASIO state) are
    // updated where their text is computed.
    audioInBox.setTooltip ("Audio input device. In reversed direction this is the Loopback / system-audio source.");
    audioOutBox.setTooltip ("Audio output device. In reversed direction this is the MPC Sample / G2 USB output.");
    inputGainSlider.setTooltip ("Input gain, -60 to +12 dB. 'Use system level' disables this and uses 0 dB.");
    outputVolumeSlider.setTooltip ("Output volume. 100% = 0 dB (system level), up to +12 dB boost. 'Use system level' disables this.");
    driverTypeBox.setTooltip ("Driver type for both devices. ASIO with different in/out devices uses Dual ASIO; ASIO4ALL v2 in and out is single-device ASIO.");
    exclusiveModeButton.setTooltip ("WASAPI exclusive mode: bypasses the Windows mixer. Another app using the device will block it.");
    autostartButton.setTooltip ("Start Audinaut when you log in. Routing itself never auto-starts.");
    midiInBox.setTooltip ("MIDI input. 'All MIDI inputs' opens every input.");
    midiOutBox.setTooltip ("MIDI output for thru. 'None' disables MIDI out.");
    midiThruButton.setTooltip ("Pass MIDI in through to MIDI out.");
    midiChannelBox.setTooltip ("Only pass this MIDI channel (All = every channel).");
    labelBuffer.setTooltip ("Buffer size in samples. Smaller = lower latency, more crackle risk. Reversed PC -> Sample recording needed 1024.");
    bufferBox.setTooltip (labelBuffer.getTooltip());
    labelSampleRate.setTooltip ("Sample rate. The Scarlett / MPC setup runs at 44100 Hz - keep every device on the same rate.");
    sampleRateBox.setTooltip (labelSampleRate.getTooltip());
    headingDirection.setTooltip ("Reverse direction swaps in and out: Scarlett Loopback in -> MPC out, to record PC / Mac audio into the MPC.");
    inputChannelBox.setTooltip ("Stereo input pair. Scarlett Loopback is channels 5-6; BlackHole on macOS is 1-2.");
    outputChannelBox.setTooltip ("Stereo output pair, usually channels 1-2.");
    headingPresets.setTooltip ("Presets save ALL settings. Picking one loads it (routing stops first). ASIO/ASIO4ALL presets also restore the ASIO4ALL panel and buffer.");
    presetBox.setTooltip ("Pick a preset to load it immediately. Loading stops routing - press Start routing again.");
    presetNameEditor.setTooltip ("Name for Save preset / Rename.");
    savePresetButton.setTooltip ("Save all current settings under the typed name. Stop routing first to also capture the ASIO4ALL panel.");
    deletePresetButton.setTooltip ("Delete the preset picked in the dropdown.");
    renamePresetButton.setTooltip ("Rename the picked preset to the typed name.");
    startStopButton.setTooltip ("Start / stop routing. Warning: routing a mic / interface input straight to speakers can feed back - keep the output muted or low until you are sure of the levels.");
    refreshButton.setTooltip ("Re-scan audio and MIDI devices.");
    virtualClockButton.setTooltip ("Dual ASIO only: resample the input stream to the master clock and correct drift. Shelved engine - settings only.");
    masterClockButton.setTooltip ("Dual ASIO only: which device is the clock master. Changing it restarts routing.");
    minimalFifoButton.setTooltip ("Dual ASIO only: one buffer of drift slack (lower latency) vs a larger safety FIFO.");
    mmcssButton.setTooltip ("Dual ASIO only: MMCSS 'Pro Audio' priority on the driver threads. Takes effect on next Start.");
    dualAsioExpandButton.setTooltip ("Show / hide the Dual ASIO settings. Contracted by default to keep the window short.");

    // --- Audio In ---
    addAndMakeVisible (audioInBox);
    audioInBox.onChange = [this]
    {
        if (audioInBox.getSelectedId() > 0)
            selectedAudioInName = audioInBox.getItemText (audioInBox.getSelectedId() - 1);
        saveSettings();
        updateFeedbackGuard();
        if (routingOn) applyAudioSetup();
    };

    inputGainSlider.setSliderStyle (juce::Slider::LinearHorizontal);
    inputGainSlider.setRange (-60.0, 12.0, 0.5);
    inputGainSlider.setValue (inputGainDb, juce::dontSendNotification);
    inputGainSlider.setTextBoxStyle (juce::Slider::TextBoxRight, false, 70, 22);
    inputGainSlider.textFromValueFunction = [] (double v)
        { return juce::String (v, 1) + " dB"; };
    inputGainSlider.onValueChange = [this]
    {
        inputGainDb = (float) inputGainSlider.getValue();
        applyInputGain();
        inputGainValueLabel.setText (dbText (inputGainDb), juce::dontSendNotification);
        saveSettings();
    };
    addAndMakeVisible (inputGainSlider);
    inputGainValueLabel.setText (dbText (inputGainDb), juce::dontSendNotification);
    inputGainValueLabel.setColour (juce::Label::textColourId, juce::Colour (0xffbbbbbb));
    addAndMakeVisible (inputGainValueLabel);

    // v2.2.0: "Use system level" - when on, the gain slider is
    // disabled and the input uses the system level (0 dB).
    useSystemInputButton.setToggleState (useSystemInputLevel, juce::dontSendNotification);
    useSystemInputButton.onClick = [this]
    {
        useSystemInputLevel = useSystemInputButton.getToggleState();
        syncSystemLevelToggles();
        applyInputGain();
        saveSettings();
    };
    addAndMakeVisible (useSystemInputButton);

    inputMuteButton.setToggleState (inputMutedSetting, juce::dontSendNotification);
    inputMuteButton.onClick = [this]
    {
        inputMutedSetting = inputMuteButton.getToggleState();
        inputMuted = inputMutedSetting;
        applyInputGain();
        saveSettings();
    };
    addAndMakeVisible (inputMuteButton);

    // --- Audio Out ---
    addAndMakeVisible (audioOutBox);
    audioOutBox.onChange = [this]
    {
        if (audioOutBox.getSelectedId() > 0)
            selectedAudioOutName = audioOutBox.getItemText (audioOutBox.getSelectedId() - 1);
        saveSettings();
        updateFeedbackGuard();
        if (routingOn) applyAudioSetup();
    };

    // Output / master volume - SEPARATE from input gain. This controls
    // the level actually sent to the output device (see the audio
    // callback), not just a label.
    //
    // v2.2.0: the slider runs 0..112, where 0..100 is the old percent
    // range (0% = -60 dB, 100% = 0 dB) and 100..112 is boost above
    // 0 dB, up to +12 dB (matching the input gain range). The stored
    // setting is still outputVolumePercent (the slider position), so
    // a saved 80% from an earlier version loads exactly as before.
    outputVolumeSlider.setSliderStyle (juce::Slider::LinearHorizontal);
    outputVolumeSlider.setRange (0.0, 112.0, 1.0);
    outputVolumeSlider.setValue (outputVolumePercent, juce::dontSendNotification);
    outputVolumeSlider.setTextBoxStyle (juce::Slider::TextBoxRight, false, 70, 22);
    outputVolumeSlider.textFromValueFunction = [] (double v)
    {
        if (v > 100.0)
            return "+" + juce::String (v - 100.0, 1) + " dB";
        return juce::String ((int) v) + " %";
    };
    outputVolumeSlider.onValueChange = [this]
    {
        outputVolumePercent = (float) outputVolumeSlider.getValue();
        applyOutputVolume();
        outputVolumeValueLabel.setText (outputVolumeDbText (outputVolumePercent),
                                        juce::dontSendNotification);
        saveSettings();
    };
    addAndMakeVisible (outputVolumeSlider);
    outputVolumeValueLabel.setText (outputVolumeDbText (outputVolumePercent),
                                    juce::dontSendNotification);
    outputVolumeValueLabel.setColour (juce::Label::textColourId, juce::Colour (0xffbbbbbb));
    addAndMakeVisible (outputVolumeValueLabel);

    // v2.2.0: "Use system level" - when on, the volume slider is
    // disabled and the output uses the system level (0 dB).
    useSystemOutputButton.setToggleState (useSystemOutputLevel, juce::dontSendNotification);
    useSystemOutputButton.onClick = [this]
    {
        useSystemOutputLevel = useSystemOutputButton.getToggleState();
        syncSystemLevelToggles();
        applyOutputVolume();
        saveSettings();
    };
    addAndMakeVisible (useSystemOutputButton);

    outputMuteButton.setToggleState (outputMutedSetting, juce::dontSendNotification);
    outputMuteButton.onClick = [this]
    {
        outputMutedSetting = outputMuteButton.getToggleState();
        outputMuted = outputMutedSetting;
        applyOutputVolume();
        saveSettings();
    };
    addAndMakeVisible (outputMuteButton);

    // --- Driver type / WASAPI exclusive / autostart ---
    // The driver type is explicit and user-controlled (v2). It is
    // applied in applyAudioSetup() via setCurrentAudioDeviceType().
    addAndMakeVisible (driverTypeBox);
    driverTypeBox.onChange = [this] { applyDriverTypeSelection(); };

#if JUCE_WINDOWS
    // WASAPI exclusive mode only exists on Windows; the toggle is
    // hidden on other platforms (see resized()).
    exclusiveModeButton.setToggleState (wasapiExclusiveSetting, juce::dontSendNotification);
    exclusiveModeButton.onClick = [this]
    {
        wasapiExclusiveSetting = exclusiveModeButton.getToggleState();
        // Exclusive is a driver type in JUCE: switch between the
        // shared and exclusive WASAPI types and keep the type box
        // in sync.
        selectedDriverType = wasapiExclusiveSetting ? juce::String (kWasapiExclusive)
                                                    : juce::String (kWasapiShared);
        refreshDriverTypeList();
        refillAudioDeviceBoxes();
        saveSettings();
        if (routingOn) applyAudioSetup();
        updateTrayIcon();
    };
    addAndMakeVisible (exclusiveModeButton);
#endif

#if JUCE_MAC
    autostartButton.setButtonText ("Start at login");
#endif
    autostartButton.setToggleState (autostartSetting, juce::dontSendNotification);
    autostartButton.setEnabled (isAutostartSupported());
    autostartButton.onClick = [this] { setAutostart (autostartButton.getToggleState()); };
    addAndMakeVisible (autostartButton);

    // --- MIDI ---
    addAndMakeVisible (midiInBox);
    midiInBox.onChange = [this]
    {
        if (midiInBox.getSelectedId() > 0)
            selectedMidiInName = midiInBox.getItemText (midiInBox.getSelectedId() - 1);
        saveSettings();
        if (routingOn) applyMidiDevices();
    };

    addAndMakeVisible (midiOutBox);
    midiOutBox.onChange = [this]
    {
        if (midiOutBox.getSelectedId() > 0)
            selectedMidiOutName = midiOutBox.getItemText (midiOutBox.getSelectedId() - 1);
        saveSettings();
        if (routingOn) applyMidiDevices();
    };

    midiThruButton.setToggleState (midiThruSetting, juce::dontSendNotification);
    midiThruButton.onClick = [this]
    {
        midiThruSetting = midiThruButton.getToggleState();
        midiThru = midiThruSetting;
        saveSettings();
    };
    addAndMakeVisible (midiThruButton);

    midiChannelBox.addItem ("All", 1);
    for (int ch = 1; ch <= 16; ++ch)
        midiChannelBox.addItem (juce::String (ch), ch + 1);
    midiChannelBox.setSelectedId (midiChannelSetting + 1, juce::dontSendNotification);
    midiChannelBox.onChange = [this]
    {
        midiChannelSetting = midiChannelBox.getSelectedId() - 1;
        midiChannelFilter = midiChannelSetting;
        saveSettings();
    };
    addAndMakeVisible (midiChannelBox);

    // --- Buffer / latency ---
    for (int s : kBufferSizes)
        bufferBox.addItem (juce::String (s) + " samples", s);
    bufferBox.setSelectedId (selectedBufferSize, juce::dontSendNotification);
    bufferBox.onChange = [this]
    {
        selectedBufferSize = bufferBox.getSelectedId();
        saveSettings();
        updateLatencyLabel();
        if (routingOn) applyAudioSetup();
    };
    addAndMakeVisible (bufferBox);

    for (double r : kSampleRates)
        sampleRateBox.addItem (juce::String ((int) r) + " Hz", (int) r);
    sampleRateBox.setSelectedId ((int) selectedSampleRate, juce::dontSendNotification);
    sampleRateBox.onChange = [this]
    {
        selectedSampleRate = (double) sampleRateBox.getSelectedId();
        saveSettings();
        updateLatencyLabel();
        if (routingOn) applyAudioSetup();
    };
    addAndMakeVisible (sampleRateBox);

    latencyLabel.setColour (juce::Label::textColourId, juce::Colour (0xffbbbbbb));
    addAndMakeVisible (latencyLabel);
    actualLabel.setColour (juce::Label::textColourId, juce::Colour (0xffbbbbbb));
    addAndMakeVisible (actualLabel);

    // v2.2.0: WASAPI engine periods (Low Latency Mode) - min /
    // default / fundamental / max per device, from the COM query.
    // v2.2.5: shown as a tooltip on the buffer controls, not a
    // label row (see refreshWasapiPeriods).
    enginePeriodsLabel.setColour (juce::Label::textColourId, juce::Colour (0xffbbbbbb));

    // --- Direction (v2.2.2) ---
    // Reverse swaps the audio in/out devices (and their channel
    // pairs) so audio flows the other way: Scarlett Loopback in ->
    // MPC Sample / G2 out, to record whatever is playing on the
    // PC/Mac into the MPC. Routing is stopped first (the toggle
    // stops it - see setReverseDirection) and the user presses
    // Start again. The dual-ASIO engine is untouched by this.
    directionHintLabel.setColour (juce::Label::textColourId, juce::Colour (0xffbbbbbb));
    directionHintLabel.setJustificationType (juce::Justification::topLeft);
    // v2.2.5: not made visible - syncReverseToggle puts this text
    // in the Reverse toggle / Direction heading tooltips.

    reverseDirectionButton.setToggleState (reverseDirectionSetting, juce::dontSendNotification);
    reverseDirectionButton.onClick = [this]
    {
        setReverseDirection (reverseDirectionButton.getToggleState());
    };
    addAndMakeVisible (reverseDirectionButton);

    // Channel-pair selectors: stereo pairs 1-2 .. 23-24. The
    // Scarlett Loopback is channels 5-6; BlackHole on macOS is
    // channels 1-2. Changing a pair stops routing first.
    auto fillChannelBox = [] (juce::ComboBox& box)
    {
        for (int base = 0; base <= 22; base += 2)
            box.addItem ("Channels " + channelPairText (base), base + 1);
    };
    fillChannelBox (inputChannelBox);
    fillChannelBox (outputChannelBox);
    inputChannelBox.setSelectedId (inputChannelBase + 1, juce::dontSendNotification);
    outputChannelBox.setSelectedId (outputChannelBase + 1, juce::dontSendNotification);
    inputChannelBox.onChange = [this]
    {
        if (routingOn)
        {
            setRoutingEnabled (false);
            setStatus ("Routing stopped to change input channels - press Start routing again.");
        }
        inputChannelBase = clampChannelBase (inputChannelBox.getSelectedId() - 1);
        saveSettings();
        updateFeedbackGuard();
    };
    outputChannelBox.onChange = [this]
    {
        if (routingOn)
        {
            setRoutingEnabled (false);
            setStatus ("Routing stopped to change output channels - press Start routing again.");
        }
        outputChannelBase = clampChannelBase (outputChannelBox.getSelectedId() - 1);
        saveSettings();
        updateFeedbackGuard();
    };
    addAndMakeVisible (inputChannelBox);
    addAndMakeVisible (outputChannelBox);

    // --- Dual ASIO (v2.2.0) ---
    // Windows only: ASIO does not exist on macOS (CoreAudio) or
    // Linux, so the whole section is hidden there. The ASIO driver
    // code itself is already stripped from non-Windows builds by
    // the preprocessor (DualAsio.cpp, JUCE_WINDOWS && JUCE_ASIO).
    // Toggle logic (see syncDualAsioToggles()): all four toggles
    // are only active when the driver type is ASIO and the in/out
    // devices differ (the dual-ASIO bridge). Virtual clock OFF
    // disables the master-clock toggle (no resampling, so master is
    // meaningless); the same device for in and out disables both.
#if JUCE_WINDOWS
    setupHeading (headingDualAsio, "Dual ASIO");
    addAndMakeVisible (headingDualAsio);
    // v2.2.5 expand/contract control (UI only - the dual-ASIO
    // engine is shelved and untouched). Contracted by default.
    dualAsioExpandButton.onClick = [this] { setDualAsioExpanded (! dualAsioExpanded); };
    addAndMakeVisible (dualAsioExpandButton);
    dualAsioLabel.setColour (juce::Label::textColourId, juce::Colour (0xffbbbbbb));
    dualAsioLabel.setJustificationType (juce::Justification::topLeft);
    addAndMakeVisible (dualAsioLabel);

    virtualClockButton.setToggleState (virtualClockSetting, juce::dontSendNotification);
    virtualClockButton.onClick = [this]
    {
        virtualClockSetting = virtualClockButton.getToggleState();
        syncDualAsioToggles();
        applyDualAsioSettings (false); // applies live; no restart needed
        saveSettings();
    };
    addAndMakeVisible (virtualClockButton);

    masterClockButton.setToggleState (masterInputSetting, juce::dontSendNotification);
    masterClockButton.onClick = [this]
    {
        masterInputSetting = masterClockButton.getToggleState();
        syncDualAsioToggles();
        // Moving the resampler to the other callback needs a restart.
        applyDualAsioSettings (true);
        saveSettings();
    };
    addAndMakeVisible (masterClockButton);

    minimalFifoButton.setToggleState (minimalFifoSetting, juce::dontSendNotification);
    minimalFifoButton.onClick = [this]
    {
        minimalFifoSetting = minimalFifoButton.getToggleState();
        applyDualAsioSettings (false); // applies live; no restart needed
        saveSettings();
    };
    addAndMakeVisible (minimalFifoButton);

    mmcssButton.setToggleState (mmcssSetting, juce::dontSendNotification);
    mmcssButton.onClick = [this]
    {
        mmcssSetting = mmcssButton.getToggleState();
        // Registration happens at thread start, so this takes effect
        // on the next Start (the button text says so).
        saveSettings();
        if (routingOn)
            setStatus ("MMCSS setting saved - it takes effect when routing is restarted.");
    };
    addAndMakeVisible (mmcssButton);
#endif // JUCE_WINDOWS - end of the Dual ASIO section

    // --- Presets (v2.2.3) ---
    // Picking a preset in the dropdown loads it immediately
    // (stops routing first - see applyPresetXml). The name
    // editor is the name for Save (new preset, or overwrite the
    // one with that name) and for Rename (old name = the
    // dropdown selection, new name = the editor). Delete removes
    // the dropdown selection. Feedback is via the status line,
    // like the rest of the app - no pop-up dialogs.
    addAndMakeVisible (presetBox);
    presetBox.onChange = [this]
    {
        if (presetBox.getSelectedId() > 0)
        {
            const auto name = presetBox.getItemText (presetBox.getSelectedId() - 1);
            loadPreset (name);
        }
    };

    presetNameEditor.setMultiLine (false);
    presetNameEditor.setTextToShowWhenEmpty ("Preset name...", juce::Colour (0xff888888));
    addAndMakeVisible (presetNameEditor);

    savePresetButton.onClick = [this]
    {
        const auto name = presetNameEditor.getText().trim();
        if (savePreset (name))
            presetNameEditor.clear();
    };
    addAndMakeVisible (savePresetButton);

    deletePresetButton.onClick = [this]
    {
        if (presetBox.getSelectedId() > 0)
            deletePreset (presetBox.getItemText (presetBox.getSelectedId() - 1));
        else
            setStatus ("Delete: pick a preset in the dropdown first.");
    };
    addAndMakeVisible (deletePresetButton);

    renamePresetButton.onClick = [this]
    {
        if (presetBox.getSelectedId() <= 0)
        {
            setStatus ("Rename: pick a preset in the dropdown first, then type the new name.");
            return;
        }
        renamePreset (presetBox.getItemText (presetBox.getSelectedId() - 1),
                      presetNameEditor.getText().trim());
    };
    addAndMakeVisible (renamePresetButton);

    // --- Routing status ---
    // The Start/Stop button IS the routing enable switch. The tray
    // menu item calls the same setRoutingEnabled() - one switch,
    // not two controls.
    startStopButton.onClick = [this] { setRoutingEnabled (! routingOn.load()); };
    addAndMakeVisible (startStopButton);

    refreshButton.onClick = [this] { refreshDeviceLists(); };
    addAndMakeVisible (refreshButton);

    statusLabel.setColour (juce::Label::textColourId, juce::Colour (0xffbbbbbb));
    addAndMakeVisible (statusLabel);
    setStatus (isFirstLaunch ? "First launch: output starts unmuted at 100% (system level) - "
                               "keep it low until you are sure of the levels. "
                               "Choose your devices, then Start routing."
                             : "Ready. Choose your devices, then Start routing.");

    warningLabel.setText ("Warning: routing a mic / interface input straight to "
                          "speakers can feed back. Keep the output muted or low "
                          "until you are sure of the levels.", juce::dontSendNotification);
    warningLabel.setColour (juce::Label::textColourId, juce::Colour (0xffe8b64c));
    warningLabel.setFont (juce::Font (juce::FontOptions (13.0f)));
    // v2.2.5: hidden unless the loopback guard is blocking - the
    // generic warning above is the Start button tooltip now.
    // updateFeedbackGuard() shows/hides it and re-lays out.
    addChildComponent (warningLabel);

    addAndMakeVisible (inMeter);
    addAndMakeVisible (outMeter);

    midiLog.setMultiLine (true);
    midiLog.setReadOnly (true);
    midiLog.setText ("MIDI monitor - note on/off, CC, program change. "
                     "Clock / active-sensing messages are passed through but not logged.");
    addAndMakeVisible (midiLog);

    // v2.2.0: apply the toggle states to the sliders and the
    // dual-ASIO section now that every control exists.
    syncSystemLevelToggles();
    syncDualAsioToggles();
    syncReverseToggle(); // v2.2.2: toggle state + hint text (tooltip since v2.2.5)
    setDualAsioExpanded (false); // v2.2.5: contracted by default
    updateFeedbackGuard(); // v2.2.2: warning label + Start button state
}

//==============================================================================
// Device enumeration
//==============================================================================
void MainComponent::refreshDeviceLists()
{
    // Audio: iterate every device type (WASAPI shared / exclusive /
    // low-latency, DirectSound, ASIO on Windows; CoreAudio on macOS;
    // ALSA/JACK on Linux) and collect input and output names PER TYPE.
    // JUCE's AudioDeviceManager uses one device type at a time, so
    // in/out must come from the chosen type - the driver-type box
    // picks it (v2), and applyAudioSetup() applies it. The same
    // device name can appear under several types (e.g. every WASAPI
    // mode lists the same endpoints), so the per-type maps matter.
    devicesByType.clear();
    for (auto* type : deviceManager.getAvailableDeviceTypes())
    {
        auto& namesForType = devicesByType[type->getTypeName()];
        for (const auto& name : type->getDeviceNames (true))
            if (! namesForType.first.contains (name))
                namesForType.first.add (name);
        for (const auto& name : type->getDeviceNames (false))
            if (! namesForType.second.contains (name))
                namesForType.second.add (name);
    }

    refreshDriverTypeList();
    refillAudioDeviceBoxes();

    // MIDI.
    midiInBox.clear (juce::dontSendNotification);
    midiInBox.addItem (kMidiInNone, 1);
    midiInBox.addItem (kMidiInAll, 2);
    int id = 3;
    for (const auto& dev : juce::MidiInput::getAvailableDevices())
        midiInBox.addItem (dev.name, id++);
    midiOutBox.clear (juce::dontSendNotification);
    midiOutBox.addItem (kMidiOutNone, 1);
    id = 2;
    for (const auto& dev : juce::MidiOutput::getAvailableDevices())
        midiOutBox.addItem (dev.name, id++);

    auto selectMidi = [] (juce::ComboBox& box, const juce::String& selected)
    {
        for (int i = 0; i < box.getNumItems(); ++i)
            if (box.getItemText (i) == selected)
            {
                box.setSelectedId (box.getItemId (i), juce::dontSendNotification);
                return;
            }
        box.setSelectedId (1, juce::dontSendNotification); // None
    };
    selectMidi (midiInBox, selectedMidiInName);
    selectMidi (midiOutBox, selectedMidiOutName);
    if (midiInBox.getSelectedId() > 0)
        selectedMidiInName = midiInBox.getItemText (midiInBox.getSelectedId() - 1);
    if (midiOutBox.getSelectedId() > 0)
        selectedMidiOutName = midiOutBox.getItemText (midiOutBox.getSelectedId() - 1);

    setStatus ("Devices refreshed.");
}

void MainComponent::refreshDriverTypeList()
{
    // Fill the driver-type box in the order JUCE registers the types
    // (WASAPI shared, WASAPI exclusive, WASAPI low-latency,
    // DirectSound, ASIO, ...). Validate the saved type; fall back to
    // the first available type (on Windows that is WASAPI shared -
    // the v1 behaviour).
    driverTypeBox.clear (juce::dontSendNotification);
    for (auto* type : deviceManager.getAvailableDeviceTypes())
        driverTypeBox.addItem (type->getTypeName(),
                               driverTypeBox.getNumItems() + 1);

    // Find the saved type by text (ids are positional).
    int idx = -1;
    for (int i = 0; i < driverTypeBox.getNumItems(); ++i)
        if (driverTypeBox.getItemText (i) == selectedDriverType)
        {
            idx = i;
            break;
        }
    if (idx < 0)
    {
        idx = 0;
        if (driverTypeBox.getNumItems() > 0)
            selectedDriverType = driverTypeBox.getItemText (0);
    }
    if (driverTypeBox.getNumItems() > 0)
        driverTypeBox.setSelectedId (idx + 1, juce::dontSendNotification);

    syncExclusiveToggle();
}

void MainComponent::refillAudioDeviceBoxes()
{
    // Fill the in/out boxes from the CHOSEN driver type only.
    const auto found = devicesByType.find (selectedDriverType);
    const juce::StringArray inNames  = (found != devicesByType.end()) ? found->second.first
                                                                       : juce::StringArray();
    const juce::StringArray outNames = (found != devicesByType.end()) ? found->second.second
                                                                       : juce::StringArray();

    auto refill = [] (juce::ComboBox& box, const juce::StringArray& names,
                      const juce::String& selected)
    {
        box.clear (juce::dontSendNotification);
        for (int i = 0; i < names.size(); ++i)
            box.addItem (names[i], i + 1);
        const int idx = names.indexOf (selected);
        if (idx >= 0)
            box.setSelectedId (idx + 1, juce::dontSendNotification);
        else if (names.size() > 0)
            box.setSelectedId (1, juce::dontSendNotification);
    };

    // Remember whether a saved device is missing from this type, so
    // we can say so instead of silently switching.
    const bool inMissing  = selectedAudioInName.isNotEmpty()
                            && ! inNames.contains (selectedAudioInName);
    const bool outMissing = selectedAudioOutName.isNotEmpty()
                            && ! outNames.contains (selectedAudioOutName);

    refill (audioInBox, inNames, selectedAudioInName);
    refill (audioOutBox, outNames, selectedAudioOutName);
    if (audioInBox.getSelectedId() > 0)
        selectedAudioInName = audioInBox.getItemText (audioInBox.getSelectedId() - 1);
    if (audioOutBox.getSelectedId() > 0)
        selectedAudioOutName = audioOutBox.getItemText (audioOutBox.getSelectedId() - 1);

    if (inMissing || outMissing)
        setStatus ("Saved device not found in driver type '" + selectedDriverType + "'"
                   + juce::String (inMissing ? " (audio in: " + selectedAudioInName + ")" : "")
                   + juce::String (outMissing ? " (audio out: " + selectedAudioOutName + ")" : "")
                   + " - fell back to the default device. Pick the right one above.");

    // v2.2.0: the in/out choice decides whether dual ASIO is
    // available, so the toggles follow it.
    syncDualAsioToggles();
    // v2.2.2: the in/out choice also decides whether the loopback
    // feedback guard blocks Start.
    updateFeedbackGuard();
}

void MainComponent::applyDriverTypeSelection()
{
    // Driver-type box change: adopt the new type, refill the device
    // lists for it, keep the exclusive toggle in sync, and re-open
    // audio if routing is on.
    if (driverTypeBox.getSelectedId() > 0)
        selectedDriverType = driverTypeBox.getItemText (driverTypeBox.getSelectedId() - 1);
    syncExclusiveToggle();
    refillAudioDeviceBoxes();
    saveSettings();
    if (routingOn) applyAudioSetup();
    updateTrayIcon();
}

void MainComponent::syncExclusiveToggle()
{
#if JUCE_WINDOWS
    // The toggle is on exactly when the exclusive WASAPI type is
    // chosen. It applies to WASAPI types only; for ASIO/DirectSound
    // it is greyed out.
    const bool isWasapi = selectedDriverType == kWasapiShared
                       || selectedDriverType == kWasapiExclusive
                       || selectedDriverType == kWasapiLowLatency;
    wasapiExclusiveSetting = (selectedDriverType == kWasapiExclusive);
    exclusiveModeButton.setToggleState (wasapiExclusiveSetting, juce::dontSendNotification);
    exclusiveModeButton.setEnabled (isWasapi);
#else
    wasapiExclusiveSetting = false;
#endif
}

void MainComponent::syncAutostartToggle()
{
    autostartButton.setToggleState (autostartSetting, juce::dontSendNotification);
    autostartButton.setEnabled (isAutostartSupported());
}

//==============================================================================
// Audio setup
//==============================================================================
bool MainComponent::applyAudioSetup()
{
    // v2.2.2 feedback guard: never start routing on a loopback
    // input feeding the same device's output - that would squeal
    // louder each cycle. Block (do not silently mute) and explain.
    // This covers Start, and any live device/type/buffer change
    // while routing is on.
    if (isLoopbackFeedbackBlocked())
    {
        stopAudioPath();
        deviceManager.removeAudioCallback (this);
        deviceManager.closeAudioDevice();
        routingOn = false;
        setStatus (loopbackFeedbackMessage());
        updateFeedbackGuard();
        updateTrayIcon();
        return false;
    }

    // Stop any running dual-ASIO engine first: a device/type change
    // re-opens everything from scratch.
    stopAudioPath();

    // --- Dual ASIO (v2.2.0) ---
    // ASIO with different in/out devices no longer silently aligns
    // the input to the output (the 2.1.0 trap: JUCE's ASIO device
    // opens the OUTPUT driver for both directions and the input
    // device is simply not in the path). Both native drivers are
    // opened at once by DualAsioEngine instead. Same device for in
    // and out is plain single-device ASIO via JUCE (below).
    if (isDualAsioSelected())
    {
        if (startDualAsio())
            return true;
        // A native ASIO driver failed to open: fall back to Windows
        // Audio (Low Latency Mode) with a clear message.
        return fallbackToWasapiLowLatency (dualAsio.getLastError());
    }

    // Use the EXPLICITLY chosen driver type (v2). Previously the
    // type was inferred from the input device's name; now the user
    // picks it in the Driver section and it is persisted.
    //
    // WASAPI exclusive mode is one of those types in stock JUCE
    // 8.0.8 - "Windows Audio (Exclusive Mode)" - registered by
    // AudioDeviceManager::createAudioDeviceTypes() alongside the
    // shared and shared-low-latency WASAPI types. Selecting it makes
    // JUCE open the endpoints with AUDCLNT_SHAREMODE_EXCLUSIVE
    // (juce_WASAPI_windows.cpp: open() / IsFormatSupported), which
    // bypasses the Windows mixer and its ~10 ms shared-mode floor.
    // No custom AudioIODeviceType subclass is needed.
    if (selectedDriverType.isNotEmpty()
        && selectedDriverType != deviceManager.getCurrentAudioDeviceType())
        deviceManager.setCurrentAudioDeviceType (selectedDriverType, true);

    // v2.2.0: in Low Latency Mode, round the requested buffer size
    // to a valid engine period (a multiple of the fundamental period,
    // within [min, max]) and fall back to the default period instead
    // of failing the open - JUCE passes the size raw.
    if (selectedDriverType == kWasapiLowLatency)
    {
        refreshWasapiPeriods();
        const int rounded = roundedBufferForLowLatency (selectedBufferSize);
        if (rounded != selectedBufferSize)
        {
            setStatus ("Note: buffer " + juce::String (selectedBufferSize)
                       + " is not a valid engine period for this device - using "
                       + juce::String (rounded) + " instead.");
            selectedBufferSize = rounded;
        }
    }

    auto setup = deviceManager.getAudioDeviceSetup();
    setup.inputDeviceName = selectedAudioInName;
    setup.outputDeviceName = selectedAudioOutName;
    setup.sampleRate = selectedSampleRate;
    setup.bufferSize = selectedBufferSize;
    // v2.2.2: stereo input on the SELECTED pair, not always 1+2 -
    // e.g. Scarlett Loopback is channels 5-6. The callback is
    // unchanged: JUCE passes only the opened channels, indices 0/1
    // mapping to the selected pair. Default pair 1-2 keeps the
    // v2.2.1 path exactly (stereoInputChannels()).
    setup.useDefaultInputChannels = false;
    setup.inputChannels = channelPairMask (inputChannelBase);
    // v2.2.2: output pair likewise. Default 1-2 keeps the old
    // default-output path; any other pair is opened explicitly.
    if (outputChannelBase == 0)
    {
        setup.useDefaultOutputChannels = true;
    }
    else
    {
        setup.useDefaultOutputChannels = false;
        setup.outputChannels = channelPairMask (outputChannelBase);
    }

    juce::String error = deviceManager.setAudioDeviceSetup (setup, true);
    if (error.isNotEmpty())
    {
        // A device that cannot open the selected pair (e.g. a mono
        // mic, or a pair past the device's channel count) falls back
        // to its default channels rather than failing outright.
        setup.useDefaultInputChannels = true;
        setup.useDefaultOutputChannels = true;
        error = deviceManager.setAudioDeviceSetup (setup, true);
        if (error.isNotEmpty())
        {
            setStatus ("Audio error: " + error
                       + (wasapiExclusiveSetting
                              ? " (Exclusive mode: another app may be using the device, "
                                "or Windows 'Allow exclusive control' is off for it - "
                                "try turning exclusive mode off.)"
                              : ""));
            routingOn = false;
            updateStartStopButton();
            updateTrayIcon();
            return false;
        }
        setStatus ("Note: this input could not open channels " + channelPairText (inputChannelBase)
                   + " - using the device default channels instead.");
    }

    // If the output device is not in the chosen type, JUCE opens a
    // default output instead - say so plainly.
    if (auto* dev = deviceManager.getCurrentAudioDevice())
    {
        if (selectedAudioOutName.isNotEmpty()
            && dev->getName() != selectedAudioOutName)
            setStatus ("Note: output '" + selectedAudioOutName
                       + "' is not available in driver type '" + selectedDriverType
                       + "' - using '" + dev->getName() + "' instead.");
    }
    // v2.2.0: validate the buffer list against this device's
    // available sizes, and show the engine periods (WASAPI types).
    refreshBufferList();
    refreshWasapiPeriods();
    updateLatencyLabel();
    return deviceManager.getCurrentAudioDevice() != nullptr;
}

//==============================================================================
// Dual ASIO (v2.2.0)
//==============================================================================
bool MainComponent::isDualAsioSelected() const
{
    // Dual ASIO is the ASIO type with DIFFERENT devices for in and
    // out. Same device = plain single-device ASIO (no bridge); any
    // other type = the JUCE path.
    return selectedDriverType == kAsio
        && selectedAudioInName.isNotEmpty()
        && selectedAudioOutName.isNotEmpty()
        && selectedAudioInName != selectedAudioOutName;
}

void MainComponent::syncDualAsioToggles()
{
    // Toggle-logic table (checked 4 Dec 2026):
    //   dual-ASIO mode (ASIO + different in/out) -> all four active.
    //   virtual clock OFF -> master-clock toggle disabled (no
    //     resampling, so master is meaningless).
    //   same device for in and out -> both clock toggles disabled
    //     (no bridge, so no clock to choose).
    //   not dual-ASIO mode -> all four disabled (no bridge, no
    //     drift FIFO, and MMCSS applies to the dual-ASIO threads).
    //   MMCSS is Windows-only and is hidden on other platforms.
    const bool dual = isDualAsioSelected();
    virtualClockButton.setEnabled (dual);
    masterClockButton.setEnabled (dual && virtualClockSetting);
    minimalFifoButton.setEnabled (dual);
#if JUCE_WINDOWS
    mmcssButton.setEnabled (dual);
#endif
    updateDualAsioLabel();
}

void MainComponent::syncSystemLevelToggles()
{
    // "Use system level" on -> the matching slider is disabled and
    // that path uses the system level (0 dB).
    inputGainSlider.setEnabled (! useSystemInputLevel);
    outputVolumeSlider.setEnabled (! useSystemOutputLevel);
}

void MainComponent::applyInputGain()
{
    if (inputMutedSetting)
        inputGainLinear = 0.0f;
    else if (useSystemInputLevel)
        inputGainLinear = 1.0f; // system level = 0 dB
    else
        inputGainLinear = dbToLinear (inputGainDb);
}

void MainComponent::applyOutputVolume()
{
    if (outputMutedSetting)
        outputVolumeLinear = 0.0f;
    else if (useSystemOutputLevel)
        outputVolumeLinear = 1.0f; // system level = 0 dB
    else
        outputVolumeLinear = dbToLinear (outputSliderToDb (outputVolumePercent));
}

float MainComponent::outputSliderToDb (float sliderPos)
{
    // Slider 0..112: 0..100 is the old percent range (0% = -60 dB,
    // 100% = 0 dB); 100..112 is boost above 0 dB, up to +12 dB.
    if (sliderPos > 100.0f)
        return sliderPos - 100.0f;
    return percentToDb (sliderPos);
}

float MainComponent::outputDbToSlider (float db)
{
    if (db > 0.0f)
        return 100.0f + juce::jmin (12.0f, db);
    return (db + 60.0f) / 60.0f * 100.0f;
}

juce::String MainComponent::outputVolumeDbText (float sliderPos)
{
    const float db = outputSliderToDb (sliderPos);
    if (db > 0.0f)
        return "+" + juce::String (db, 1) + " dB";
    return dbText (db);
}

DualAsioSettings MainComponent::currentDualAsioSettings() const
{
    DualAsioSettings s;
    s.virtualClockOn = virtualClockSetting;
    s.masterIsInput = masterInputSetting;
    s.minimalFifo = minimalFifoSetting;
    s.mmcssOn = mmcssSetting;
    return s;
}

bool MainComponent::startDualAsio()
{
    // The JUCE device must be closed first: JUCE may still hold the
    // single-device ASIO driver open, and native ASIO drivers are
    // exclusive - the dual engine cannot open a driver JUCE holds.
    deviceManager.removeAudioCallback (this);
    deviceManager.closeAudioDevice();

    DualAsioAudioPath path;
    path.routingOn = &routingOn;
    path.inputGain = &inputGainLinear;
    path.outputVolume = &outputVolumeLinear;
    path.inputMuted = &inputMuted;
    path.outputMuted = &outputMuted;
    path.inPeak = &inPeak;
    path.outPeak = &outPeak;
    path.timingIn = &timingInStats;
    path.timingOut = &timingOutStats;

    // Some ASIO drivers want a window handle (control panel /
    // message routing). The top-level window's handle, if any.
    void* windowHandle = nullptr;
#if JUCE_WINDOWS
    if (auto* top = getTopLevelComponent())
        windowHandle = top->getWindowHandle();
#endif

    if (! dualAsio.start (selectedAudioInName, selectedAudioOutName,
                          selectedBufferSize, selectedSampleRate,
                          path, currentDualAsioSettings(), windowHandle))
    {
        setStatus ("Dual ASIO failed: " + dualAsio.getLastError());
        return false;
    }
    usingDualAsio = true;
    updateDualAsioLabel();
    updateLatencyLabel();
    // Sample formats (v2.2.1): shown at Start so a wrong format is
    // visible instead of silent. Empty on the stub (Linux) build.
    const juce::String inType = dualAsio.getInputSampleType();
    const juce::String outType = dualAsio.getOutputSampleType();
    juce::String status = "Dual ASIO: '" + selectedAudioInName + "' in";
    if (inType.isNotEmpty())
        status += " (" + inType + ")";
    status += ", '" + selectedAudioOutName + "' out";
    if (outType.isNotEmpty())
        status += " (" + outType + ")";
    status += " - virtual clock " + juce::String (virtualClockSetting ? "on" : "off")
            + ", master = " + juce::String (masterInputSetting ? "input" : "output") + ".";
    setStatus (status);
    return true;
}

bool MainComponent::fallbackToWasapiLowLatency (const juce::String& reason)
{
    // Fall back to Windows Audio (Low Latency Mode) on the system
    // default devices. The user's ASIO choice is NOT persisted away:
    // selectedDriverType stays ASIO, so the next Start retries dual
    // ASIO; only this session's open device changes.
    deviceManager.removeAudioCallback (this);
    deviceManager.closeAudioDevice();
    deviceManager.setCurrentAudioDeviceType (kWasapiLowLatency, true);
    if (deviceManager.getCurrentAudioDeviceType() != kWasapiLowLatency)
    {
        setStatus ("Dual ASIO failed: " + reason
                   + " - and the WASAPI fallback is not available.");
        routingOn = false;
        updateStartStopButton();
        updateTrayIcon();
        return false;
    }
    auto setup = deviceManager.getAudioDeviceSetup();
    setup.inputDeviceName = "";  // system defaults
    setup.outputDeviceName = "";
    setup.sampleRate = selectedSampleRate;
    setup.bufferSize = selectedBufferSize;
    setup.useDefaultInputChannels = false;
    setup.inputChannels = stereoInputChannels();
    setup.useDefaultOutputChannels = true;
    const juce::String error = deviceManager.setAudioDeviceSetup (setup, true);
    if (error.isNotEmpty())
    {
        setStatus ("Dual ASIO failed: " + reason
                   + " - WASAPI fallback also failed: " + error);
        routingOn = false;
        updateStartStopButton();
        updateTrayIcon();
        return false;
    }
    if (auto* dev = deviceManager.getCurrentAudioDevice())
        setStatus ("Dual ASIO failed: " + reason
                   + " - fell back to Windows Audio (Low Latency Mode) on '"
                   + dev->getName() + "'.");
    refreshBufferList();
    refreshWasapiPeriods();
    updateLatencyLabel();
    return deviceManager.getCurrentAudioDevice() != nullptr;
}

void MainComponent::stopAudioPath()
{
    if (usingDualAsio)
    {
        dualAsio.stop();
        usingDualAsio = false;
    }
    // Reset the silence watchdog (v2.2.1) so a stopped path cannot
    // leave a stale warning behind.
    silentInputTicks = 0;
    silentInputWarned = false;
}

void MainComponent::refreshBufferList()
{
    // Validate the buffer dropdown against the open device's
    // available sizes (JUCE). Only filter when the device reports a
    // list that overlaps the hardcoded sizes - a device that reports
    // nothing, a single size, or only sizes outside the list keeps
    // the full list (the driver clamps the requested size anyway).
    juce::Array<int> valid;
    if (auto* dev = deviceManager.getCurrentAudioDevice())
        valid = dev->getAvailableBufferSizes();
    if (valid.size() <= 1)
        return;
    bool anyMatch = false;
    for (int s : kBufferSizes)
        if (valid.contains (s))
        {
            anyMatch = true;
            break;
        }
    if (! anyMatch)
        return;
    juce::Array<int> candidates;
    for (int s : kBufferSizes)
        if (valid.contains (s))
            candidates.add (s);
    if (candidates.isEmpty())
        return;
    int keep = selectedBufferSize;
    if (! candidates.contains (keep))
    {
        // Nearest valid size to the requested one.
        keep = candidates[0];
        int best = std::abs (keep - selectedBufferSize);
        for (int c : candidates)
        {
            const int d = std::abs (c - selectedBufferSize);
            if (d < best)
            {
                best = d;
                keep = c;
            }
        }
        selectedBufferSize = keep;
    }
    bufferBox.clear (juce::dontSendNotification);
    for (int s : candidates)
        bufferBox.addItem (juce::String (s) + " samples", s);
    bufferBox.setSelectedId (keep, juce::dontSendNotification);
}

void MainComponent::refreshWasapiPeriods()
{
    // Only meaningful for WASAPI types. The names come from the
    // selected devices; if those are not WASAPI endpoints (the
    // dual-ASIO fallback opened the system defaults), retry with the
    // open device's name. On non-Windows this is a no-op (the query
    // returns unavailable and the label is cleared).
    const juce::String currentType = deviceManager.getCurrentAudioDeviceType();
    const bool isWasapi = selectedDriverType == kWasapiShared
                       || selectedDriverType == kWasapiExclusive
                       || selectedDriverType == kWasapiLowLatency
                       || currentType == kWasapiShared
                       || currentType == kWasapiExclusive
                       || currentType == kWasapiLowLatency;
    if (! isWasapi)
    {
        inPeriods = {};
        outPeriods = {};
        enginePeriodsLabel.setText ("", juce::dontSendNotification);
        bufferBox.setTooltip ("Buffer size in samples. Smaller = lower latency, "
                              "more crackle risk. Reversed PC -> Sample recording needed 1024.");
        labelBuffer.setTooltip (bufferBox.getTooltip());
        return;
    }
    inPeriods = WasapiPeriods::queryForDevice (selectedAudioInName, true);
    outPeriods = WasapiPeriods::queryForDevice (selectedAudioOutName, false);
    if (! inPeriods.available && ! outPeriods.available)
    {
        if (auto* dev = deviceManager.getCurrentAudioDevice())
        {
            inPeriods = WasapiPeriods::queryForDevice (dev->getName(), true);
            outPeriods = WasapiPeriods::queryForDevice (dev->getName(), false);
        }
    }
    juce::Logger::writeToLog ("WASAPI engine periods (in): " + inPeriods.toString());
    juce::Logger::writeToLog ("WASAPI engine periods (out): " + outPeriods.toString());
    juce::String text;
    if (inPeriods.available)
        text += "In: " + inPeriods.toString() + "\n";
    if (outPeriods.available)
        text += "Out: " + outPeriods.toString();
    if (text.isEmpty())
        text = "Engine periods: unavailable for these devices.";
    enginePeriodsLabel.setText (text, juce::dontSendNotification);
    // v2.2.5: periods are a tooltip on the buffer controls, not a
    // visible label row.
    bufferBox.setTooltip ("Buffer size in samples. WASAPI engine periods -\n" + text);
    labelBuffer.setTooltip (bufferBox.getTooltip());
}

int MainComponent::roundedBufferForLowLatency (int requested) const
{
    // Each device's valid size for this request; use the larger so
    // both devices get a size they accept. If that exceeds a
    // device's max, fall back to that device's default period.
    const int inValid = (int) WasapiEnginePeriods::validOrDefault ((juce::uint32) requested, inPeriods);
    const int outValid = (int) WasapiEnginePeriods::validOrDefault ((juce::uint32) requested, outPeriods);
    int effective = juce::jmax (inValid, outValid);
    if (inPeriods.available && effective > (int) inPeriods.maxFrames)
        effective = (int) inPeriods.defaultFrames;
    if (outPeriods.available && effective > (int) outPeriods.maxFrames)
        effective = (int) outPeriods.defaultFrames;
    return effective;
}

void MainComponent::updateDualAsioLabel()
{
    // The label text is also the heading/expand tooltip, so the
    // explanation is readable while the section is contracted
    // (v2.2.5). Set at the end of each branch via this lambda.
    struct TooltipSync
    {
        MainComponent& owner;
        ~TooltipSync() { owner.headingDualAsio.setTooltip (owner.dualAsioLabel.getText()); }
    } tooltipSync { *this };
    if (! isDualAsioSelected() && ! usingDualAsio)
    {
        // Not in dual-ASIO mode: say why the toggles are off.
        if (selectedDriverType == kAsio
            && selectedAudioInName.isNotEmpty()
            && selectedAudioInName == selectedAudioOutName)
            dualAsioLabel.setText ("ASIO, same device for in and out - single-device mode, "
                                   "no bridge needed.", juce::dontSendNotification);
        else if (selectedDriverType == kAsio)
            dualAsioLabel.setText ("ASIO: pick different in/out devices for Dual ASIO, "
                                   "or the same device for single-device ASIO.",
                                   juce::dontSendNotification);
        else
            dualAsioLabel.setText ("Dual ASIO is available when the driver type is ASIO "
                                   "and the in/out devices differ.",
                                   juce::dontSendNotification);
        return;
    }
    if (! usingDualAsio)
    {
        dualAsioLabel.setText ("Dual ASIO ready: '" + selectedAudioInName + "' in, '"
                               + selectedAudioOutName + "' out - virtual clock "
                               + juce::String (virtualClockSetting ? "on" : "off")
                               + ", master = "
                               + juce::String (masterInputSetting ? "input" : "output")
                               + ", FIFO " + juce::String (minimalFifoSetting ? "minimal" : "safety")
                               + ". Press Start routing.", juce::dontSendNotification);
        return;
    }
    // Running: live numbers (drift, ring fill, xruns, callback timing).
    const double driftPpm = dualAsio.getDriftPpm();
    const int fill = dualAsio.getFillFrames();
    const int target = dualAsio.getTargetFillFrames();
    const int xruns = dualAsio.getXruns();
    dualAsioLabel.setText ("Dual ASIO running: virtual clock "
                           + juce::String (virtualClockSetting ? "on (resampling)" : "off (raw bridge)")
                           + ", master = " + juce::String (masterInputSetting ? "input" : "output")
                           + ", FIFO " + juce::String (minimalFifoSetting ? "minimal" : "safety")
                           + "\nDrift " + juce::String (driftPpm, 1) + " ppm, ring fill "
                           + juce::String (fill) + "/" + juce::String (target)
                           + " frames, xruns " + juce::String (xruns)
                           + "\nCallback in p99 " + juce::String (timingInStats.getP99Ms(), 2)
                           + " ms / max " + juce::String (timingInStats.getMaxMs(), 2)
                           + " ms, out p99 " + juce::String (timingOutStats.getP99Ms(), 2)
                           + " ms / max " + juce::String (timingOutStats.getMaxMs(), 2) + " ms",
                           juce::dontSendNotification);
}

void MainComponent::applyDualAsioSettings (bool restartIfNeeded)
{
    if (! usingDualAsio || ! dualAsio.isRunning())
    {
        // Not running: the settings are picked up at the next Start.
        updateDualAsioLabel();
        return;
    }
    if (dualAsio.setSettings (currentDualAsioSettings()))
    {
        // The change needs an engine restart (the master selection
        // moves the resampler to the other callback).
        if (restartIfNeeded)
        {
            setStatus ("Master clock changed - restarting routing to apply.");
            const bool wasOn = routingOn.load();
            setRoutingEnabled (false);
            if (wasOn)
                setRoutingEnabled (true);
        }
        else
        {
            setStatus ("Master clock change needs a routing restart - press Stop then Start.");
        }
    }
    else
    {
        setStatus ("Dual ASIO setting applied live.");
    }
    updateDualAsioLabel();
}

void MainComponent::setRoutingEnabled (bool enable)
{
    // The ONE routing switch: the Start/Stop button and the tray menu
    // item both call this. It also keeps the saved setting and the
    // tray icon in step.
    if (enable == routingOn.load())
    {
        updateStartStopButton();
        updateTrayIcon();
        return;
    }

    if (enable)
    {
        // v2.2.5: preset ASIO4ALL buffer re-apply, driver still
        // idle - must happen before applyAudioSetup opens it.
        const juce::String bufferNote = applyPendingAsio4AllBuffer();
        if (applyAudioSetup())
        {
            // Dual ASIO drives its own driver callbacks; the JUCE
            // callback is only registered for the JUCE path.
            if (! usingDualAsio)
                deviceManager.addAudioCallback (this);
            routingOn = true;
            applyMidiDevices();
            setStatus ("Routing: audio passthrough + MIDI thru (if enabled)."
                       + (bufferNote.isNotEmpty() ? " " + bufferNote : juce::String()));
        }
        // On failure applyAudioSetup() already set a detailed status
        // (including the exclusive-mode hint) - do not overwrite it.
    }
    else
    {
        routingOn = false;
        stopAudioPath();
        for (auto& in : midiIns) in->stop();
        midiIns.clear();
        midiOut.reset();
        deviceManager.removeAudioCallback (this);
        deviceManager.closeAudioDevice();
        setStatus ("Stopped.");
    }

    routingEnabledSetting = routingOn.load();
    saveSettings();
    updateLatencyLabel();
    updateStartStopButton();
    updateTrayIcon();
}

juce::BigInteger MainComponent::stereoInputChannels()
{
    juce::BigInteger channels;
    channels.setBit (0); // channel 1
    channels.setBit (1); // channel 2
    return channels;
}

//==============================================================================
// Reverse direction (v2.2.2)
//==============================================================================
int MainComponent::clampChannelBase (int base)
{
    // Even base only (stereo pairs start on odd channels 1, 3, 5,
    // ...), in range 0..22 (pairs 1-2 .. 23-24).
    if (base < 0) return 0;
    if (base > 22) return 22;
    return base & ~1;
}

juce::BigInteger MainComponent::channelPairMask (int base)
{
    const int b = clampChannelBase (base);
    juce::BigInteger channels;
    channels.setBit (b);
    channels.setBit (b + 1);
    return channels;
}

juce::String MainComponent::channelPairText (int base)
{
    const int b = clampChannelBase (base);
    return juce::String (b + 1) + "-" + juce::String (b + 2);
}

void MainComponent::syncReverseToggle()
{
    reverseDirectionButton.setToggleState (reverseDirectionSetting, juce::dontSendNotification);
    if (reverseDirectionSetting)
    {
        directionHintLabel.setText (
            "Reversed: Loopback / system audio in -> MPC out. "
            "Set up Loopback in Focusrite Control 2 first (Mix C -> Loopback, "
            "Playback 1-2 up), then pick input channels 5-6. "
            "On macOS use BlackHole as the input (channels 1-2). "
            "Mute the Loopback track in your recording app to avoid feedback.",
            juce::dontSendNotification);
    }
    else
    {
        directionHintLabel.setText (
            "Normal: audio in -> audio out. Turn on to reverse: "
            "Scarlett Loopback in -> MPC out, to record PC / Mac audio "
            "into the MPC Sample / G2.",
            juce::dontSendNotification);
    }
    // v2.2.5: the hint is a tooltip now, not a visible label row.
    reverseDirectionButton.setTooltip (directionHintLabel.getText());
    headingDirection.setTooltip (directionHintLabel.getText());
    // Keep the channel boxes showing the saved pairs.
    inputChannelBox.setSelectedId (inputChannelBase + 1, juce::dontSendNotification);
    outputChannelBox.setSelectedId (outputChannelBase + 1, juce::dontSendNotification);
}

void MainComponent::setReverseDirection (bool reversed)
{
    if (reversed == reverseDirectionSetting)
    {
        syncReverseToggle();
        return;
    }
    // Routing must be stopped before the direction changes - the
    // devices are re-opened on the next Start.
    if (routingOn)
    {
        setRoutingEnabled (false);
        setStatus ("Routing stopped to reverse direction - press Start routing again.");
    }
    // Swap the devices and their channel pairs, so the meters and
    // labels follow the new direction.
    std::swap (selectedAudioInName, selectedAudioOutName);
    std::swap (inputChannelBase, outputChannelBase);
    reverseDirectionSetting = reversed;
    if (reversed)
    {
        // Reversed onto a Scarlett / Focusrite input: the Loopback
        // is channels 5-6, and the MPC output is channels 1-2.
        const juce::String inLower = selectedAudioInName.toLowerCase();
        if (inLower.contains ("focusrite") || inLower.contains ("scarlett"))
        {
            inputChannelBase = 4;  // channels 5-6 = Loopback
            outputChannelBase = 0; // channels 1-2
        }
    }
    // Re-select the (swapped) devices in the dropdowns; a device
    // missing from this driver type falls back to the default, as
    // before (refillAudioDeviceBoxes says so in the status line).
    refillAudioDeviceBoxes();
    syncReverseToggle();
    saveSettings();
    if (reversed)
        setStatus ("Reversed: '" + selectedAudioInName + "' (channels "
                   + channelPairText (inputChannelBase) + ") in -> '"
                   + selectedAudioOutName + "' (channels "
                   + channelPairText (outputChannelBase)
                   + ") out. Press Start routing to record PC / Mac audio into the MPC. "
                   "Mute the Loopback track in your recording app to avoid feedback.");
    else
        setStatus ("Normal direction: '" + selectedAudioInName + "' (channels "
                   + channelPairText (inputChannelBase) + ") in -> '"
                   + selectedAudioOutName + "' (channels "
                   + channelPairText (outputChannelBase) + ") out.");
    updateFeedbackGuard();
}

//==============================================================================
// Feedback guard (v2.2.2)
//==============================================================================
juce::String MainComponent::normalisedDeviceName (const juce::String& name)
{
    // WASAPI names the same physical device differently for in and
    // out - "Microphone (Focusrite USB Audio)" vs "Speakers
    // (Focusrite USB Audio)" - so compare the device name inside
    // the parentheses when there is one, otherwise the whole name.
    // Lower-cased and trimmed, so "Focusrite USB Audio" matches
    // both. An empty name normalises to empty (never a match).
    juce::String n = name.trim().toLowerCase();
    const int open = n.indexOfChar ('(');
    const int close = n.lastIndexOfChar (')');
    if (open >= 0 && close > open)
        n = n.substring (open + 1, close).trim();
    return n;
}

bool MainComponent::isLoopbackInput (const juce::String& inName, int inBase)
{
    const juce::String lower = inName.toLowerCase();
    // Named loopback / virtual-capture devices: anything sent to
    // their output appears on their input, same channels.
    if (lower.contains ("loopback") || lower.contains ("blackhole")
        || lower.contains ("stereo mix") || lower.contains ("what u hear")
        || lower.contains ("virtual cable") || lower.contains ("vb-audio"))
        return true;
    // Scarlett 4i4 4th Gen: Loopback is input channels 5-6
    // (Focusrite Control 2 routes Playback 1-2 to it). Any other
    // Scarlett input pair is a physical mic/line input, not a loop.
    if (inBase == 4 && (lower.contains ("focusrite") || lower.contains ("scarlett")))
        return true;
    return false;
}

bool MainComponent::loopbackFeedbackRisk (const juce::String& inName, int inBase,
                                          const juce::String& outName, int outBase)
{
    // Blocked only when the INPUT is a loopback source and the
    // output feeds the same physical device's playback that the
    // loopback carries. A physical input on the same device (mic /
    // line in 1-2, out 1-2) is NOT a loop - the input is not
    // playback, so it is allowed.
    if (! isLoopbackInput (inName, inBase))
        return false;
    const juce::String inDev = normalisedDeviceName (inName);
    const juce::String outDev = normalisedDeviceName (outName);
    if (inDev.isEmpty() || outDev.isEmpty() || inDev != outDev)
        return false;
    // Which playback pair does this loopback carry? Scarlett
    // Loopback 5-6 carries Playback 1-2 (base 0). Any other named
    // loopback device carries its own channels (BlackHole in 1-2
    // carries BlackHole out 1-2), so its source pair is its input
    // pair. The output feeds the loop exactly when its pair
    // overlaps that source pair.
    const juce::String lower = inName.toLowerCase();
    const int sourceBase = (inBase == 4 && (lower.contains ("focusrite")
                                            || lower.contains ("scarlett")))
                           ? 0 : clampChannelBase (inBase);
    const int outPairBase = clampChannelBase (outBase);
    const bool overlaps = (sourceBase <= outPairBase + 1)
                          && (outPairBase <= sourceBase + 1);
    return overlaps;
}

bool MainComponent::isLoopbackFeedbackBlocked() const
{
    return loopbackFeedbackRisk (selectedAudioInName, inputChannelBase,
                                 selectedAudioOutName, outputChannelBase);
}

juce::String MainComponent::loopbackFeedbackMessage() const
{
    return "Loopback feedback: output '" + selectedAudioOutName
           + "' (channels " + channelPairText (outputChannelBase)
           + ") is the same device as the loopback input '" + selectedAudioInName
           + "' (channels " + channelPairText (inputChannelBase)
           + ") - the output would feed straight back into the input. "
           "Choose a different output, e.g. MPC Sample Audio.";
}

void MainComponent::updateFeedbackGuard()
{
    // Blocked: show the warning label (it takes layout room only
    // then, v2.2.5) and disable Start (the button stays enabled
    // while routing is on, so the user can always Stop). Allowed:
    // hide the label - the generic feedback warning is the Start
    // button tooltip now - and re-enable Start.
    const bool blocked = isLoopbackFeedbackBlocked();
    if (blocked)
    {
        warningLabel.setText (loopbackFeedbackMessage(), juce::dontSendNotification);
        if (! routingOn.load())
            setStatus (loopbackFeedbackMessage());
    }
    else
    {
        warningLabel.setText ("Warning: routing a mic / interface input straight to "
                              "speakers can feed back. Keep the output muted or low "
                              "until you are sure of the levels.", juce::dontSendNotification);
    }
    if (warningLabel.isVisible() != blocked)
    {
        warningLabel.setVisible (blocked);
        resized(); // the label row appears / disappears
    }
    updateStartStopButton();
}

void MainComponent::setDualAsioExpanded (bool expanded)
{
    // UI only (v2.2.5): show/hide the Dual ASIO settings so the
    // window fits a 2K screen contracted. The dual-ASIO engine
    // and its settings are untouched - expanding changes nothing
    // about routing, and the choice is not persisted or preset.
    dualAsioExpanded = expanded;
    dualAsioExpandButton.setButtonText (expanded ? "Hide" : "Show");
#if JUCE_WINDOWS
    dualAsioLabel.setVisible (expanded);
    virtualClockButton.setVisible (expanded);
    masterClockButton.setVisible (expanded);
    minimalFifoButton.setVisible (expanded);
    mmcssButton.setVisible (expanded);
#endif
    resized();
}

juce::String MainComponent::applyPendingAsio4AllBuffer()
{
    // v2.2.5: re-apply the preset buffer to the ASIO4ALL panel
    // just before routing starts, while the driver is still idle
    // (the Private API only enumerates while idle - after Start
    // it would refuse with driver-not-idle). This is the second
    // half of the hourglass fix: preset load already applied it,
    // but if the panel reverted the buffer while the device was
    // inactive, Start puts it back before JUCE opens the device.
    if (! pendingAsio4AllBuffer)
        return {};
    pendingAsio4AllBuffer = false;
#if JUCE_WINDOWS
    if (selectedDriverType == "ASIO"
        && (a4aIsAsio4AllDriverName (selectedAudioInName)
            || a4aIsAsio4AllDriverName (selectedAudioOutName)))
    {
        juce::String note;
        a4aApplyBufferSize (selectedBufferSize, note);
        return note;
    }
#endif
    return {};
}

void MainComponent::applyMidiDevices()
{
    for (auto& in : midiIns) in->stop();
    midiIns.clear();
    midiOut.reset();

    if (selectedMidiInName != kMidiInNone)
    {
        auto devices = juce::MidiInput::getAvailableDevices();
        auto openOne = [this] (const juce::MidiDeviceInfo& dev)
        {
            if (auto in = juce::MidiInput::openDevice (dev.identifier, this))
            {
                in->start();
                midiIns.push_back (std::move (in));
            }
        };
        if (selectedMidiInName == kMidiInAll)
        {
            for (const auto& dev : devices)
                openOne (dev);
        }
        else
        {
            for (const auto& dev : devices)
                if (dev.name == selectedMidiInName)
                {
                    openOne (dev);
                    break;
                }
        }
        if (midiIns.empty())
            setStatus ("MIDI input '" + selectedMidiInName + "' could not be opened.");
    }

    if (selectedMidiOutName != kMidiOutNone)
    {
        for (const auto& dev : juce::MidiOutput::getAvailableDevices())
            if (dev.name == selectedMidiOutName)
            {
                midiOut = juce::MidiOutput::openDevice (dev.identifier);
                break;
            }
        if (midiOut == nullptr)
            setStatus ("MIDI output '" + selectedMidiOutName + "' could not be opened.");
    }
}

//==============================================================================
// Audio + MIDI callbacks (real-time threads - atomics / no locks)
//==============================================================================
void MainComponent::audioDeviceAboutToStart (juce::AudioIODevice* device)
{
    if (device != nullptr)
        updateLatencyLabel();
}

void MainComponent::audioDeviceStopped()
{
    inPeak = 0.0f;
    outPeak = 0.0f;
}

void MainComponent::audioDeviceIOCallbackWithContext (const float* const* inputChannelData,
                                                      int numInputChannels,
                                                      float* const* outputChannelData,
                                                      int numOutputChannels,
                                                      int numSamples,
                                                      const juce::AudioIODeviceCallbackContext&)
{
    float peakIn = 0.0f, peakOut = 0.0f;
    const bool active = routingOn.load();
    const float gain = inputMuted.load() ? 0.0f : inputGainLinear.load();
    // Output volume + output mute are applied here, on the samples
    // actually sent to the output device.
    const float vol = outputMuted.load() ? 0.0f : outputVolumeLinear.load();

    for (int ch = 0; ch < numOutputChannels; ++ch)
    {
        float* out = outputChannelData[ch];
        if (out == nullptr)
            continue;
        // Mono in -> stereo out: duplicate channel 0. Stereo in:
        // map channel by channel; extra outputs repeat channel 0.
        const float* in = nullptr;
        if (active && numInputChannels > 0 && inputChannelData != nullptr)
            in = inputChannelData[juce::jmin (ch, numInputChannels - 1)];

        for (int i = 0; i < numSamples; ++i)
        {
            const float s = (in != nullptr) ? in[i] * gain : 0.0f;
            if (ch == 0) peakIn = juce::jmax (peakIn, std::abs (s));
            const float o = s * vol;
            if (ch == 0) peakOut = juce::jmax (peakOut, std::abs (o));
            out[i] = o;
        }
    }
    // If there are no output channels there is nothing to meter.
    inPeak = peakIn;
    outPeak = peakOut;
}

void MainComponent::handleIncomingMidiMessage (juce::MidiInput*,
                                               const juce::MidiMessage& message)
{
    // Clock / active-sensing / start-stop: pass through, never log
    // (they would flood the monitor at 24 ppq).
    const bool isRealtime = message.isMidiClock() || message.isActiveSense()
                            || message.isMidiStart() || message.isMidiStop()
                            || message.isMidiContinue();
    // Channel filter applies to channel messages only (notes, CC,
    // program, pitch, aftertouch); system messages pass regardless.
    const bool isChannelMsg = message.isNoteOnOrOff() || message.isController()
                              || message.isProgramChange() || message.isPitchWheel()
                              || message.isAftertouch() || message.isChannelPressure();
    const int filter = midiChannelFilter.load();
    const bool channelOk = (filter == 0) || ! isChannelMsg
                           || (message.getChannel() == filter);

    if (midiThru.load() && midiOut != nullptr && channelOk)
        midiOut->sendMessageNow (message);

    if (! isRealtime && channelOk)
        logMidi (describeMidi (message));
}

//==============================================================================
// Timer: meters + MIDI log drain (message thread)
//==============================================================================
// Silence watchdog (v2.2.1): input peak exactly 0 for ~2 s (30 ticks
// at the 15 Hz timer) while routing is on -> warn once, in the status
// line, so a silent dual-ASIO input is diagnosable instead of
// invisible. A non-zero peak or routing off resets it. Returns true
// only on the tick the warning should be shown.
bool MainComponent::updateSilenceWatchdog (float peak, bool active)
{
    if (! active)
    {
        silentInputTicks = 0;
        silentInputWarned = false;
        return false;
    }
    if (peak > 0.0f)
    {
        silentInputTicks = 0;
        silentInputWarned = false;
        return false;
    }
    if (silentInputWarned)
        return false;
    if (++silentInputTicks >= 30) // ~2 s at the 15 Hz timer rate
    {
        silentInputWarned = true;
        return true;
    }
    return false;
}

void MainComponent::timerCallback()
{
    // Decay the meters so they fall smoothly instead of sticking.
    inMeter.setLevel (inPeak.load() * 0.9f + inMeter.level * 0.1f);
    outMeter.setLevel (outPeak.load() * 0.9f + outMeter.level * 0.1f);
    drainMidiLog();
    if (usingDualAsio)
    {
        // Silence watchdog (v2.2.1): warn once when the input is
        // silent for ~2 s while routing is on; restore the routing
        // status when signal comes back.
        const bool wasWarned = silentInputWarned;
        if (updateSilenceWatchdog (inPeak.load(), routingOn.load()))
            setStatus ("Warning: dual-ASIO input is silent - no signal on the input device. "
                       "Check the input device is sending audio and its sample format.");
        else if (wasWarned && ! silentInputWarned)
            setStatus ("Routing: audio passthrough + MIDI thru (if enabled).");
        // A driver asked for a reset (buffer-size change, resync,
        // sample-rate change): restart routing to re-open the
        // drivers at the new settings.
        if (dualAsio.resetWasRequested())
        {
            setStatus ("An ASIO driver asked for a reset - restarting routing.");
            const bool wasOn = routingOn.load();
            setRoutingEnabled (false);
            if (wasOn)
                setRoutingEnabled (true);
        }
        else
        {
            updateDualAsioLabel(); // live drift / fill / xruns / timing
        }
    }
}

void MainComponent::drainMidiLog()
{
    std::deque<juce::String> lines;
    {
        std::lock_guard<std::mutex> lock (midiLogMutex);
        lines.swap (midiLogQueue);
    }
    if (lines.empty())
        return;
    juce::String text = midiLog.getText();
    for (const auto& line : lines)
        text += "\n" + line;
    // Keep the log bounded.
    const int maxChars = 8000;
    if (text.length() > maxChars)
        text = text.substring (text.length() - maxChars);
    midiLog.setText (text);
    midiLog.moveCaretToEnd();
}

//==============================================================================
// Helpers
//==============================================================================
void MainComponent::updateLatencyLabel()
{
    const double ms = samplesToMs (selectedBufferSize, selectedSampleRate);
    latencyLabel.setText ("Requested latency: " + juce::String (selectedBufferSize)
                          + " samples @ " + juce::String ((int) selectedSampleRate)
                          + " Hz = " + juce::String (ms, 1) + " ms (one buffer; "
                          "round-trip is roughly double)",
                         juce::dontSendNotification);
    if (usingDualAsio)
    {
        // v2.2.0: the dual-ASIO engine reports its own block sizes
        // and driver latencies (the JUCE device is closed).
        const double rate = dualAsio.getActualSampleRate();
        const int inBlock = dualAsio.getInputBlockSize();
        const int outBlock = dualAsio.getOutputBlockSize();
        const double bufferMs = samplesToMs (outBlock, rate);
        const double inMs  = samplesToMs (dualAsio.getInputLatencySamples(), rate);
        const double outMs = samplesToMs (dualAsio.getOutputLatencySamples(), rate);
        const double roundTripMs = inMs + bufferMs + outMs;
        actualLabel.setText ("Actual (Dual ASIO): " + juce::String (outBlock)
                             + " samples @ " + juce::String (rate, 0)
                             + " Hz = " + juce::String (bufferMs, 1)
                             + " ms on '" + selectedAudioOutName + "'"
                             + " (in block " + juce::String (inBlock) + ")\n"
                             + "In latency " + juce::String (inMs, 1)
                             + " ms, out latency " + juce::String (outMs, 1)
                             + " ms, round-trip ~ " + juce::String (roundTripMs, 1)
                             + " ms",
                            juce::dontSendNotification);
        return;
    }
    if (auto* dev = deviceManager.getCurrentAudioDevice())
    {
        // v2.1.0 latency readout: the device's own reported input and
        // output latencies in ms, plus the effective buffer and rate,
        // so the lag can be compared per driver type instead of
        // guessed. Estimated round-trip for the passthrough is in +
        // buffer + out (one callback period between the two).
        const double rate = dev->getCurrentSampleRate();
        const int bufferSamples = dev->getCurrentBufferSizeSamples();
        const double bufferMs = samplesToMs (bufferSamples, rate);
        const double inMs  = samplesToMs (dev->getInputLatencyInSamples(), rate);
        const double outMs = samplesToMs (dev->getOutputLatencyInSamples(), rate);
        const double roundTripMs = inMs + bufferMs + outMs;
        actualLabel.setText ("Actual: " + juce::String (bufferSamples)
                             + " samples @ " + juce::String (rate, 0)
                             + " Hz = " + juce::String (bufferMs, 1)
                             + " ms on '" + dev->getName() + "'\n"
                             + "In latency " + juce::String (inMs, 1)
                             + " ms, out latency " + juce::String (outMs, 1)
                             + " ms, round-trip ~ " + juce::String (roundTripMs, 1)
                             + " ms",
                            juce::dontSendNotification);
    }
    else
    {
        actualLabel.setText ("Actual: (device not open yet - press Start routing)",
                             juce::dontSendNotification);
    }
}

double MainComponent::samplesToMs (int samples, double sampleRate)
{
    return (sampleRate > 0) ? (double) samples / sampleRate * 1000.0 : 0.0;
}

void MainComponent::updateStartStopButton()
{
    startStopButton.setButtonText (routingOn ? "Stop routing" : "Start routing");
    // v2.2.2 feedback guard: Start is disabled while the current
    // selection would loop back (loopback input + same-device
    // output). While routing is on the button stays enabled so the
    // user can always Stop.
    startStopButton.setEnabled (routingOn.load() || ! isLoopbackFeedbackBlocked());
}

//==============================================================================
// System tray / window / autostart (v2)
//==============================================================================
namespace
{
// The Audinaut wave icon, embedded in the binary (see CMakeLists).
// Returns an empty image if the resource is missing - callers must
// check isValid() and fall back to the drawn icon.
juce::Image loadIconFromBinaryData()
{
    return juce::ImageCache::getFromMemory (BinaryData::audinauticon_png,
                                            BinaryData::audinauticon_pngSize);
}
}

juce::Image MainComponent::loadAppIconImage()
{
    return loadIconFromBinaryData();
}

// macOS template icon: the wave alone, in white, on transparent.
// Derived from the colour icon at runtime: pixels brighter than the
// dark navy background (the teal-to-amber wave) become white, the
// navy background and the transparent corners become transparent.
// Falls back to the old drawn bars if the icon failed to load.
juce::Image MainComponent::makeTrayTemplateImage()
{
    const juce::Image icon = loadIconFromBinaryData();
    if (! icon.isValid())
    {
        juce::Image img (juce::Image::ARGB, 32, 32, true);
        juce::Graphics g (img);
        g.setColour (juce::Colours::white);
        g.fillRect (9, 12, 4, 10);
        g.fillRect (19, 8, 4, 14);
        g.fillEllipse (22, 22, 7, 7);
        return img;
    }
    juce::Image img (juce::Image::ARGB, 64, 64, true);
    juce::Graphics g (img);
    g.drawImageWithin (icon, 0, 0, 64, 64, juce::RectanglePlacement::centred);
    // Threshold on luminance: navy (15,31,59) is ~29, the wave is
    // ~120-190. Everything dimmer than 80 goes transparent.
    juce::Image::BitmapData data (img, juce::Image::BitmapData::readWrite);
    for (int y = 0; y < data.height; ++y)
    {
        auto* row = data.getLinePointer (y);
        for (int x = 0; x < data.width; ++x)
        {
            auto* px = row + x * data.pixelStride;
            const auto a = px[3];
            if (a < 128)
            {
                px[0] = px[1] = px[2] = px[3] = 0;
                continue;
            }
            // JUCE stores ARGB pixels as BGRA bytes on little-endian.
            const int lum = (px[2] * 299 + px[1] * 587 + px[0] * 114) / 1000;
            if (lum > 80)
            {
                px[0] = px[1] = px[2] = 255; // white glyph
                px[3] = 255;
            }
            else
            {
                px[0] = px[1] = px[2] = px[3] = 0;
            }
        }
    }
    return img;
}

juce::Image MainComponent::makeTrayIconImage (bool routingEnabled)
{
    // The Audinaut wave, rescaled to tray size, with the routing
    // state as a dot at the bottom right (green = routing on, grey
    // = off) - the same state indication the drawn icon had, kept
    // on top of the real icon. Falls back to the drawn icon if the
    // embedded image failed to load.
    const juce::Image icon = loadIconFromBinaryData();
    juce::Image img (juce::Image::ARGB, 32, 32, true);
    juce::Graphics g (img);
    if (icon.isValid())
    {
        g.drawImageWithin (icon, 0, 0, 32, 32, juce::RectanglePlacement::centred);
    }
    else
    {
        g.setColour (juce::Colour (0xff1c1c1c));
        g.fillRoundedRectangle (1.0f, 1.0f, 30.0f, 30.0f, 7.0f);
        g.setColour (juce::Colour (0xffe8b64c));
        g.fillRect (9, 12, 4, 10);
        g.fillRect (19, 8, 4, 14);
    }
    g.setColour (juce::Colour (0xff141414));
    g.fillEllipse (21.0f, 21.0f, 10.0f, 10.0f);
    g.setColour (routingEnabled ? juce::Colour (0xff3fae5a) : juce::Colour (0xff888888));
    g.fillEllipse (22.5f, 22.5f, 7.0f, 7.0f);
    return img;
}

bool MainComponent::isTraySupported() const
{
    // JUCE's SystemTrayIconComponent is implemented on Windows,
    // macOS and Linux (X11). On Linux it needs a system-tray host;
    // without one the icon simply does not appear.
    return true;
}

void MainComponent::updateTrayIcon()
{
    if (trayIcon == nullptr)
        return;
    const bool on = routingOn.load();
    trayIcon->setIconImage (makeTrayIconImage (on), makeTrayTemplateImage());
    trayIcon->setIconTooltip ("Audinaut - Routing "
                              + juce::String (on ? "enabled" : "disabled"));
}

void MainComponent::TrayIcon::mouseDown (const juce::MouseEvent& e)
{
    if (e.mods.isPopupMenu() || e.mods.isRightButtonDown())
    {
        owner.showTrayMenu();
        return;
    }
#if JUCE_MAC
    // macOS status items show a menu on click.
    owner.showTrayMenu();
#else
    // Windows/Linux: left-click toggles the window.
    owner.toggleWindowVisibility();
#endif
}

void MainComponent::TrayIcon::mouseDoubleClick (const juce::MouseEvent&)
{
    owner.showWindow();
}

void MainComponent::showTrayMenu()
{
    juce::PopupMenu menu;
    menu.addItem (1, isShowing() ? "Hide window" : "Show window");
    menu.addItem (2, routingOn.load() ? "Disable routing" : "Enable routing");
    menu.addSeparator();
#if JUCE_WINDOWS
    menu.addItem (3, "Start with Windows", true, autostartSetting);
#elif JUCE_MAC
    menu.addItem (3, "Start at login", true, autostartSetting);
#else
    menu.addItem (3, "Start at login (not available on Linux)", false, false);
#endif
    menu.addSeparator();
    menu.addItem (4, "Quit");
    menu.showMenuAsync (juce::PopupMenu::Options(),
                        [this] (int itemId) { handleTrayMenuResult (itemId); });
}

void MainComponent::handleTrayMenuResult (int itemId)
{
    switch (itemId)
    {
        case 1:  toggleWindowVisibility(); break;
        case 2:  setRoutingEnabled (! routingOn.load()); break;
        case 3:  setAutostart (! autostartSetting); break;
        case 4:  quitApp(); break;
        default: break;
    }
}

void MainComponent::showWindow()
{
    if (showWindowCallback) showWindowCallback();
}

void MainComponent::hideWindow()
{
    if (hideWindowCallback) hideWindowCallback();
}

void MainComponent::toggleWindowVisibility()
{
    if (isShowing()) hideWindow();
    else             showWindow();
}

void MainComponent::quitApp()
{
    if (auto* app = juce::JUCEApplication::getInstance())
        app->systemRequestedQuit();
}

void MainComponent::setAutostart (bool enable)
{
    if (! isAutostartSupported())
    {
        autostartSetting = false;
        syncAutostartToggle();
        return;
    }
    if (setAutostartInOS (enable))
    {
        autostartSetting = enable;
        setStatus (enable ? "Autostart on: the app will start at login "
                            "(routing stays off until you enable it)."
                          : "Autostart off.");
    }
    else
    {
        setStatus ("Could not change autostart - the app could not write "
                   "its startup entry. Check permissions and try again.");
    }
    syncAutostartToggle();
    saveSettings();
    updateTrayIcon();
}

#if JUCE_WINDOWS
bool MainComponent::isAutostartSupported() const { return true; }

bool MainComponent::getAutostartFromOS() const
{
    return juce::WindowsRegistry::valueExists (
        "HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run\\Audinaut");
}

bool MainComponent::setAutostartInOS (bool enable)
{
    const juce::String key (
        "HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run\\Audinaut");
    if (! enable)
        return juce::WindowsRegistry::deleteValue (key);
    // Run key: quoted path to this exe. The app itself is installed
    // under C:\Program Files\Audinaut\ - no installer needed.
    const auto exe = juce::File::getSpecialLocation (
                         juce::File::currentExecutableFile).getFullPathName();
    return juce::WindowsRegistry::setValue (key, "\"" + exe + "\"");
}
#elif JUCE_MAC
bool MainComponent::isAutostartSupported() const { return true; }

static juce::File getLaunchAgentPlistFile()
{
    return juce::File::getSpecialLocation (juce::File::userHomeDirectory)
        .getChildFile ("Library/LaunchAgents/com.cosmok.audinaut.plist");
}

bool MainComponent::getAutostartFromOS() const
{
    return getLaunchAgentPlistFile().existsAsFile();
}

bool MainComponent::setAutostartInOS (bool enable)
{
    auto plist = getLaunchAgentPlistFile();
    if (! enable)
        return plist.deleteFile();
    plist.getParentDirectory().createDirectory();
    // ProgramArguments points at this app bundle's executable.
    const auto exe = juce::File::getSpecialLocation (
                         juce::File::currentExecutableFile).getFullPathName();
    const auto esc = [] (juce::String s)
    {
        return s.replace ("&", "&amp;").replace ("<", "&lt;").replace (">", "&gt;");
    };
    const juce::String text =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n<dict>\n"
        "\t<key>Label</key><string>com.cosmok.audinaut</string>\n"
        "\t<key>ProgramArguments</key><array><string>" + esc (exe) + "</string></array>\n"
        "\t<key>RunAtLoad</key><true/>\n"
        "</dict>\n</plist>\n";
    return plist.replaceWithText (text);
}
#else
// Linux: autostart is not implemented (Windows + macOS only, per spec).
bool MainComponent::isAutostartSupported() const { return false; }
bool MainComponent::getAutostartFromOS() const { return false; }
bool MainComponent::setAutostartInOS (bool) { return false; }
#endif

void MainComponent::setStatus (const juce::String& message)
{
    statusLabel.setText (message, juce::dontSendNotification);
}

void MainComponent::logMidi (const juce::String& line)
{
    std::lock_guard<std::mutex> lock (midiLogMutex);
    midiLogQueue.push_back (line);
    if (midiLogQueue.size() > 200)
        midiLogQueue.pop_front();
}

float MainComponent::dbToLinear (float db)
{
    if (db <= -60.0f) return 0.0f;
    return std::pow (10.0f, db / 20.0f);
}

float MainComponent::percentToDb (float percent)
{
    if (percent <= 0.0f) return -60.0f;
    return -60.0f + (percent / 100.0f) * 60.0f; // 0% = -60 dB, 100% = 0 dB
}

juce::String MainComponent::dbText (float db)
{
    if (db <= -60.0f) return "-inf dB";
    return juce::String (db, 1) + " dB";
}

juce::String MainComponent::describeMidi (const juce::MidiMessage& m)
{
    const juce::String ch = "ch " + juce::String (m.getChannel());
    if (m.isNoteOn())
        return "Note On  " + juce::MidiMessage::getMidiNoteName (m.getNoteNumber(), true, true, 3)
               + " vel " + juce::String ((int) m.getVelocity()) + " (" + ch + ")";
    if (m.isNoteOff())
        return "Note Off " + juce::MidiMessage::getMidiNoteName (m.getNoteNumber(), true, true, 3)
               + " (" + ch + ")";
    if (m.isController())
        return "CC " + juce::String (m.getControllerNumber())
               + " = " + juce::String (m.getControllerValue()) + " (" + ch + ")";
    if (m.isProgramChange())
        return "Program " + juce::String (m.getProgramChangeNumber()) + " (" + ch + ")";
    if (m.isPitchWheel())
        return "Pitch bend " + juce::String (m.getPitchWheelValue()) + " (" + ch + ")";
    if (m.isAftertouch())
        return "Aftertouch note " + juce::String (m.getNoteNumber()) + " (" + ch + ")";
    if (m.isChannelPressure())
        return "Channel pressure " + juce::String (m.getChannelPressureValue()) + " (" + ch + ")";
    return "MIDI " + m.getDescription() + " (" + ch + ")";
}

//==============================================================================
// Smoke test: enumerate devices, apply a setup, verify the helpers.
// No hardware is needed; it must not open a window that waits for input.
//==============================================================================
void MainComponent::runSmokeTest()
{
    refreshDeviceLists();
    const bool audioListsOk = audioInBox.getNumItems() >= 0 && audioOutBox.getNumItems() >= 0;
    const bool helpersOk = dbToLinear (0.0f) == 1.0f
                           && dbToLinear (-60.0f) == 0.0f
                           && percentToDb (100.0f) == 0.0f
                           && percentToDb (0.0f) == -60.0f
                           && std::abs (percentToDb (50.0f) - (-30.0f)) < 0.01f;
    const bool volumeApplies = [&]
    {
        // Simulate the callback's volume path: 0% and muted give silence,
        // 100% unmuted gives unity.
        outputVolumeLinear = dbToLinear (percentToDb (0.0f));
        const float silent = outputVolumeLinear.load();
        outputVolumeLinear = dbToLinear (percentToDb (100.0f));
        const float unity = outputVolumeLinear.load();
        return silent == 0.0f && unity == 1.0f;
    }();
    // v2 checks: a driver type is listed and selected; the stereo
    // input mask is exactly channels 1+2; the tray icon exists; the
    // exclusive toggle agrees with the chosen type; routing is off
    // at startup (never auto-started) and autostart is off here.
    const bool driverTypeOk = driverTypeBox.getNumItems() > 0
                              && selectedDriverType.isNotEmpty();
    const bool stereoMaskOk = []
    {
        const auto mask = stereoInputChannels();
        return mask[0] && mask[1] && mask.countNumberOfSetBits() == 2;
    }();
    const bool trayOk = trayIcon != nullptr
                        && makeTrayIconImage (false).isValid()
                        && makeTrayIconImage (true).isValid();
    // Icon checks: the embedded Audinaut wave loads at 1024x1024
    // with transparent corners, and the macOS white-wave template
    // derived from it is valid (and actually has white pixels -
    // a threshold bug could make it blank).
    const bool iconOk = [&]
    {
        const auto icon = loadAppIconImage();
        if (! icon.isValid() || icon.getWidth() != 1024 || icon.getHeight() != 1024)
            return false;
        if (icon.getPixelAt (0, 0).getAlpha() != 0
            || icon.getPixelAt (1023, 1023).getAlpha() != 0)
            return false; // corners must be transparent
        const auto tpl = makeTrayTemplateImage();
        if (! tpl.isValid())
            return false;
        juce::Image::BitmapData data (tpl, juce::Image::BitmapData::readOnly);
        for (int y = 0; y < data.height; ++y)
            for (int x = 0; x < data.width; ++x)
                if (data.getPixelColour (x, y).getAlpha() > 0)
                    return true;
        return false;
    }();
    const bool exclusiveOk =
#if JUCE_WINDOWS
        wasapiExclusiveSetting == (selectedDriverType == kWasapiExclusive);
#else
        ! wasapiExclusiveSetting; // no exclusive mode outside Windows
#endif
    const bool startupOffOk = ! routingOn.load() && ! routingEnabledSetting
                              && ! autostartSetting;
    // v2.1.0 checks: first-launch output defaults are UNMUTED at
    // 100% (0 dB) in v2.2.0 (was 80% in v2.1.0) - the compiled-in
    // defaults; a saved value from an earlier version is still
    // respected, so this pins the default itself, not the persisted
    // state. The latency readout math is right and the
    // requested-latency label shows its values.
    const bool unmutedDefaultOk = ! kDefaultOutputMuted
                                  && kDefaultOutputVolumePercent == 100.0f
                                  && outputMuted.load() == outputMutedSetting;
    const bool latencyMathOk = std::abs (samplesToMs (441, 44100.0) - 10.0) < 0.001
                               && samplesToMs (0, 44100.0) == 0.0
                               && samplesToMs (512, 0.0) == 0.0;
    // v2.2.0 checks: buffer options go down to 32 (16 if the driver
    // accepts it); the output slider runs 0..112 (100 = 0 dB,
    // 112 = +12 dB); "Use system level" gives exactly 0 dB; the
    // engine-period rounding is a multiple of the fundamental
    // period within [min, max] with a default fallback; the
    // dual-ASIO toggles are disabled when dual ASIO is not selected
    // (on this Linux VM there is no ASIO type at all); the ring,
    // resampler (ratio 1.0 = bit-exact passthrough) and drift
    // controller behave.
    const bool bufferRangeOk = [&]
    {
        bool has16 = false, has32 = false;
        for (int i = 0; i < bufferBox.getNumItems(); ++i)
        {
            if (bufferBox.getItemId (i) == 16) has16 = true;
            if (bufferBox.getItemId (i) == 32) has32 = true;
        }
        return has16 && has32;
    }();
    const bool outputBoostOk = std::abs (outputSliderToDb (100.0f) - 0.0f) < 0.001f
                               && std::abs (outputSliderToDb (112.0f) - 12.0f) < 0.001f
                               && std::abs (outputSliderToDb (0.0f) - (-60.0f)) < 0.001f
                               && std::abs (outputDbToSlider (12.0f) - 112.0f) < 0.001f
                               && std::abs (outputDbToSlider (0.0f) - 100.0f) < 0.001f;
    const bool systemLevelOk = [&]
    {
        const bool savedInToggle = useSystemInputLevel;
        const bool savedOutToggle = useSystemOutputLevel;
        const float savedOutPercent = outputVolumePercent;
        const float savedInDb = inputGainDb;
        useSystemInputLevel = true;
        applyInputGain();
        const bool inOk = inputGainLinear.load() == 1.0f;
        useSystemOutputLevel = true;
        applyOutputVolume();
        const bool outOk = outputVolumeLinear.load() == 1.0f;
        useSystemOutputLevel = false;
        outputVolumePercent = 112.0f;
        applyOutputVolume();
        const bool boostOk = std::abs (outputVolumeLinear.load() - dbToLinear (12.0f)) < 0.0001f;
        useSystemInputLevel = savedInToggle;
        useSystemOutputLevel = savedOutToggle;
        outputVolumePercent = savedOutPercent;
        inputGainDb = savedInDb;
        applyInputGain();
        applyOutputVolume();
        return inOk && outOk && boostOk;
    }();
    const bool periodsOk = [&]
    {
        WasapiEnginePeriods p;
        p.available = true;
        p.minFrames = 64;
        p.defaultFrames = 480;
        p.fundamentalFrames = 64;
        p.maxFrames = 4096;
        const bool roundOk = WasapiEnginePeriods::roundToValid (100, p) == 128
                             && WasapiEnginePeriods::roundToValid (64, p) == 64
                             && WasapiEnginePeriods::roundToValid (4096, p) == 4096;
        const bool defaultOk = WasapiEnginePeriods::validOrDefault (8192, p) == 480
                               && WasapiEnginePeriods::validOrDefault (128, p) == 128;
        WasapiEnginePeriods unavailable;
        const bool unavailableOk = WasapiEnginePeriods::roundToValid (100, unavailable) == 100;
        return roundOk && defaultOk && unavailableOk;
    }();
    const bool dualToggleLogicOk =
        ! isDualAsioSelected()
        && ! virtualClockButton.isEnabled()
        && ! masterClockButton.isEnabled()
        && ! minimalFifoButton.isEnabled()
#if JUCE_WINDOWS
        && ! mmcssButton.isEnabled()
#endif
        ;
    const bool dualDspOk = [&]
    {
        // Ring: push then read back exactly.
        StereoRingBuffer ring;
        ring.initialise (4096);
        float frames[256];
        for (int i = 0; i < 128; ++i)
        {
            frames[i * 2] = (float) i * 0.01f;
            frames[i * 2 + 1] = (float) -i * 0.01f;
        }
        if (ring.pushUpTo (frames, 128) != 128 || ring.getNumReadable() != 128)
            return false;
        float back[256];
        if (ring.readUpTo (back, 128) != 128 || ring.getNumReadable() != 0)
            return false;
        for (int i = 0; i < 256; ++i)
            if (back[i] != frames[i])
                return false;
        // Resampler at ratio 1.0 is a bit-exact passthrough.
        // Pull: push 260 frames straight into the ring, pull 256 -
        // the pull needs 2 frames of lookahead, so it can only
        // produce frames whose lookahead is in the ring.
        StereoRingBuffer ring2;
        ring2.initialise (4096);
        float ramp[520];
        for (int i = 0; i < 260; ++i)
        {
            ramp[i * 2] = (float) i;
            ramp[i * 2 + 1] = (float) -i;
        }
        if (ring2.pushUpTo (ramp, 260) != 260)
            return false;
        VariableRatioResampler resampler;
        resampler.reset();
        resampler.setRatio (1.0);
        float pulled[512];
        bool underran = false;
        const int got = resampler.pull (ring2, pulled, 256, underran);
        if (got != 256 || underran)
            return false;
        for (int i = 0; i < got * 2; ++i)
            if (pulled[i] != ramp[i])
                return false;
        // Push: a resampler pushing a 256-frame block produces 254
        // frames (the last 2 need lookahead past the end of the
        // block) and the pushed frames match the input exactly.
        StereoRingBuffer ring3;
        ring3.initialise (4096);
        VariableRatioResampler resampler2;
        resampler2.reset();
        resampler2.setRatio (1.0);
        bool overran = false;
        if (resampler2.push (ramp, 256, 0, ring3, overran) != 254 || overran)
            return false;
        float back3[512];
        if (ring3.readUpTo (back3, 254) != 254)
            return false;
        for (int i = 0; i < 254 * 2; ++i)
            if (back3[i] != ramp[i])
                return false;
        // Drift controller: at target the step stays 1.0; above
        // target it grows (consume faster); below it shrinks.
        DriftController controller;
        controller.reset (192);
        for (int i = 0; i < 2000; ++i)
            controller.update (192);
        if (std::abs (controller.getStep() - 1.0) > 1e-9)
            return false;
        for (int i = 0; i < 2000; ++i)
            controller.update (400);
        const double fastStep = controller.getStep();
        if (fastStep <= 1.0 || fastStep > 1.002 + 1e-9)
            return false;
        for (int i = 0; i < 4000; ++i)
            controller.update (0);
        const double slowStep = controller.getStep();
        if (slowStep >= 1.0 || slowStep < 0.998 - 1e-9)
            return false;
        return true;
    }();
    // v2.2.1 checks (platform-independent parts of the dual-ASIO
    // hardening - the Windows-only driver calls cannot be exercised
    // here; they are checked by the PC build + test steps in the
    // README). Sample-format predicate: the six LSB formats the
    // converter handles are accepted, MSB formats (the 2.2.0
    // no-audio cause) and DSD are rejected. Callback health: both
    // drivers must have called back - a single shared counter would
    // pass when only the output driver calls back. Silence
    // watchdog: warns once after ~2 s of zero input peak while
    // routing is on, clears on a peak, resets when inactive.
    const bool sampleFormatOk =
        dualAsioSampleFormatSupported (16)   // Int16LSB
        && dualAsioSampleFormatSupported (17)  // Int24LSB
        && dualAsioSampleFormatSupported (18)  // Int32LSB
        && dualAsioSampleFormatSupported (19)  // Float32LSB
        && dualAsioSampleFormatSupported (20)  // Float64LSB
        && dualAsioSampleFormatSupported (27)  // Int32LSB24
        && ! dualAsioSampleFormatSupported (0)   // Int16MSB
        && ! dualAsioSampleFormatSupported (1)   // Int24MSB
        && ! dualAsioSampleFormatSupported (2)   // Int32MSB
        && ! dualAsioSampleFormatSupported (3)   // Float32MSB
        && ! dualAsioSampleFormatSupported (4)   // Float64MSB
        && ! dualAsioSampleFormatSupported (11)  // Int32MSB24
        && ! dualAsioSampleFormatSupported (24)  // Int32LSB16 (not convertible)
        && ! dualAsioSampleFormatSupported (32)  // DSD Int8 LSB1
        && ! dualAsioSampleFormatSupported (40)  // DSD NER8
        && ! dualAsioSampleFormatSupported (-1); // unknown
    const bool callbackHealthOk =
        dualAsioCallbacksHealthy (0, 5, 0, 5)        // both call back
        && ! dualAsioCallbacksHealthy (0, 0, 0, 5)   // input dead
        && ! dualAsioCallbacksHealthy (0, 5, 0, 0)   // output dead
        && ! dualAsioCallbacksHealthy (0, 0, 0, 0)   // neither
        && dualAsioCallbacksHealthy (10, 11, 10, 11); // non-zero baselines
    const bool silenceWatchdogOk = [&]
    {
        for (int i = 0; i < 29; ++i)
            if (updateSilenceWatchdog (0.0f, true))
                return false; // warned too early
        if (! updateSilenceWatchdog (0.0f, true))
            return false; // must warn on the 30th silent tick (~2 s)
        if (updateSilenceWatchdog (0.0f, true))
            return false; // must warn only once
        if (updateSilenceWatchdog (0.5f, true))
            return false; // a peak clears it without warning
        if (updateSilenceWatchdog (0.0f, false))
            return false; // inactive resets it
        return true;
    }();
    // v2.2.2 checks: channel-pair masks / text / clamping, and the
    // reverse toggle wiring. The pair mask for base 4 is bits 4,5
    // only (Scarlett Loopback 5-6); base 0 is the old stereo 1+2.
    // The toggle reflects the persisted setting and is enabled;
    // setReverseDirection(false) is a no-op when already normal.
    const bool channelPairOk = [&]
    {
        const auto m0 = channelPairMask (0);
        const auto m4 = channelPairMask (4);
        const auto m22 = channelPairMask (22);
        return m0[0] && m0[1] && m0.countNumberOfSetBits() == 2
               && m4[4] && m4[5] && ! m4[0] && m4.countNumberOfSetBits() == 2
               && m22[22] && m22[23] && m22.countNumberOfSetBits() == 2
               && channelPairText (0) == "1-2"
               && channelPairText (4) == "5-6"
               && channelPairText (22) == "23-24"
               && clampChannelBase (-3) == 0
               && clampChannelBase (5) == 4
               && clampChannelBase (99) == 22
               && clampChannelBase (0) == 0;
    }();
    const bool reverseToggleOk = [&]
    {
        const bool wasReversed = reverseDirectionSetting;
        if (! wasReversed)
        {
            // Already normal: toggling to normal must be a no-op
            // (no device swap, no routing change).
            const auto inBefore = selectedAudioInName;
            const auto outBefore = selectedAudioOutName;
            setReverseDirection (false);
            if (reverseDirectionSetting || selectedAudioInName != inBefore
                || selectedAudioOutName != outBefore)
                return false;
        }
        return reverseDirectionButton.isEnabled()
               && reverseDirectionButton.getToggleState() == reverseDirectionSetting
               && directionHintLabel.getText().isNotEmpty()
               && ! directionHintLabel.isVisible() // v2.2.5: tooltip, not a label row
               && reverseDirectionButton.getTooltip() == directionHintLabel.getText()
               && inputChannelBox.getNumItems() == 12
               && outputChannelBox.getNumItems() == 12
               && inputChannelBox.getSelectedId() == inputChannelBase + 1
               && outputChannelBox.getSelectedId() == outputChannelBase + 1;
    }();
    // v2.2.2 feedback guard checks (pure predicate - see
    // loopbackFeedbackRisk()): blocked vs allowed combinations.
    // Blocked only when the INPUT is a loopback source and the
    // output feeds the same device's playback that the loopback
    // carries - a physical input on the same device is not a loop.
    const bool feedbackGuardOk =
        // Scarlett Loopback 5-6 in, same Scarlett out 1-2 (Playback
        // 1-2, the loopback source): blocked.
        loopbackFeedbackRisk ("Focusrite USB Audio", 4, "Focusrite USB Audio", 0)
        // Same, with WASAPI-style in/out names ("Microphone (...)"
        // vs "Speakers (...)"): still the same device - blocked.
        && loopbackFeedbackRisk ("Microphone (Focusrite USB Audio)", 4,
                                 "Speakers (Focusrite USB Audio)", 0)
        // BlackHole in 1-2, BlackHole out 1-2: blocked (same pair).
        && loopbackFeedbackRisk ("BlackHole 2ch", 0, "BlackHole 2ch", 0)
        // Same device, physical input (not loopback), same pair:
        // allowed - a mic/line input is not playback.
        && ! loopbackFeedbackRisk ("Focusrite USB Audio", 0, "Focusrite USB Audio", 0)
        // Scarlett Loopback 5-6 in, same Scarlett out 3-4: allowed
        // (Playback 3-4 is not the loopback source by default;
        // see README - if Mix C also routes Playback 3-4, it can
        // still loop, Audinaut cannot see Mix C).
        && ! loopbackFeedbackRisk ("Focusrite USB Audio", 4, "Focusrite USB Audio", 2)
        // BlackHole in 1-2, BlackHole out 3-4: allowed.
        && ! loopbackFeedbackRisk ("BlackHole 2ch", 0, "BlackHole 2ch", 2)
        // Safe reversed case: Loopback 5-6 in, MPC Sample out: allowed.
        && ! loopbackFeedbackRisk ("Focusrite USB Audio", 4, "Speakers (MPC Sample Audio)", 0)
        // Safe reversed case: Loopback 5-6 in, MPC One G2 out: allowed.
        && ! loopbackFeedbackRisk ("Focusrite USB Audio", 4, "Speakers (MPC One G2 Audio)", 0)
        // Normal case: MPC in 1-2, Scarlett out 1-2: allowed.
        && ! loopbackFeedbackRisk ("Microphone (MPC One Audio)", 0, "Speakers (Focusrite USB Audio)", 0)
        // Empty names: not a loop.
        && ! loopbackFeedbackRisk ("", 4, "", 0);
    // v2.2.3 preset checks. Run against a temp presets folder so
    // the user's real presets are untouched, and restore the
    // settings the test mutates afterwards (later checks, e.g.
    // reverseToggleOk, read the live settings). Note: this block
    // runs after the reverse/feedback checks' inputs are read
    // below, but it restores every setting it mutates, and the
    // final smokeTestOk includes presetsOk.
    const bool presetsOk = [&]
    {
        presetFolderOverride = juce::File::getSpecialLocation (juce::File::tempDirectory)
            .getChildFile ("AudinautPresetSmokeTest");
        presetFolderOverride.deleteRecursively();
        // Seed into the temp folder and check both seeded presets.
        seedDefaultPresets();
        auto names = listPresetNames();
        if (names.size() != 2 || ! names.contains ("MPC -> Scarlett")
            || ! names.contains ("PC -> Sample"))
            return false;
        // The seeded "PC -> Sample" carries the ASIO4ALL note.
        if (auto xml = juce::XmlDocument::parse (presetFileFor ("PC -> Sample")))
        {
            if (! xml->hasTagName ("AudinautPreset")
                || xml->getIntAttribute ("bufferSize", 0) != 1024
                || xml->getIntAttribute ("inputChannelBase", 0) != 4
                || xml->getBoolAttribute ("reverseDirection", false) != true
                || xml->getStringAttribute ("note", "").isEmpty())
                return false;
        }
        else
            return false;
        if (auto xml = juce::XmlDocument::parse (presetFileFor ("MPC -> Scarlett")))
        {
            if (xml->getIntAttribute ("bufferSize", 0) != 128
                || xml->getBoolAttribute ("reverseDirection", true) != false)
                return false;
        }
        else
            return false;
        // Sanitise: no path separators or illegal chars survive.
        // "Bad/Name: *?" -> '/' and ':' become '_', the space is
        // kept, '*' and '?' become '_' ("Bad_Name_ __").
        if (sanitisePresetName ("Bad/Name: *?") != "Bad_Name_ __"
            || ! sanitisePresetName ("   ").isEmpty())
            return false;
        // Save the current settings under a test name, mutate
        // them, load the preset back and check they restore -
        // including a direction + buffer + channel change.
        const int savedBuffer = selectedBufferSize;
        const bool savedReverse = reverseDirectionSetting;
        const int savedInBase = inputChannelBase;
        const int savedOutBase = outputChannelBase;
        const juce::String savedIn = selectedAudioInName;
        const juce::String savedOut = selectedAudioOutName;
        if (! savePreset ("Smoke Test"))
            return false;
        if (! listPresetNames().contains ("Smoke Test"))
            return false;
        selectedBufferSize = 2048;
        reverseDirectionSetting = ! savedReverse;
        inputChannelBase = 4;
        outputChannelBase = 2;
        selectedAudioInName = "Changed In";
        selectedAudioOutName = "Changed Out";
        if (! loadPreset ("Smoke Test"))
            return false;
        if (selectedBufferSize != savedBuffer
            || reverseDirectionSetting != savedReverse
            || inputChannelBase != savedInBase
            || outputChannelBase != savedOutBase
            || selectedAudioInName != savedIn
            || selectedAudioOutName != savedOut)
            return false;
        // Loading a preset must not start routing (it is off in
        // the smoke test, and applyPresetXml must leave it off).
        if (routingOn.load())
            return false;
        // Rename + delete, and a missing preset fails cleanly.
        if (! renamePreset ("Smoke Test", "Smoke Renamed")
            || listPresetNames().contains ("Smoke Test")
            || ! listPresetNames().contains ("Smoke Renamed"))
            return false;
        if (! deletePreset ("Smoke Renamed")
            || listPresetNames().contains ("Smoke Renamed"))
            return false;
        if (loadPreset ("No Such Preset") || deletePreset ("No Such Preset"))
            return false;
        // A blank name cannot be saved.
        if (savePreset ("   "))
            return false;
        presetFolderOverride.deleteRecursively();
        presetFolderOverride = juce::File();
        return true;
    }();
    // v2.2.4 ASIO4ALL Private API checks (pure model code - the
    // Windows COM capture/apply cannot run on this VM; it is
    // checked by the PC build + test steps in the README).
    // Snapshot: Focusrite on (2 interfaces, pins on), Realtek
    // off, MPC Sample Audio on (out only). XML round-trip,
    // verification gate, merge plan, flag read-modify-write.
    const bool a4aOk = [&]
    {
        A4ASnapshot snap;
        snap.apiVersion = 0x00020002; // GetVersion in the 2.22 binary
        A4ADeviceState focusrite;
        focusrite.name = "Focusrite USB Audio";
        focusrite.deviceId = "USB\\VID_1235&PID_8210\\ABC123";
        focusrite.enabled = true;
        focusrite.forceResample = false;
        focusrite.bufferSize = 512;
        focusrite.ksBuffers = 2;
        focusrite.ioDelay = 0;
        focusrite.inputComp = 16;
        focusrite.outputComp = 16;
        A4AInterfaceState adc;
        adc.name = "Focusrite USB Audio"; adc.enabled = true; adc.properties = 1;
        adc.pins.push_back ({ true, 2, 2, 32, 44100, 192000 }); // dataFlow 2 = in
        A4AInterfaceState dac;
        dac.name = "Focusrite USB Audio"; dac.enabled = true; dac.properties = 2;
        dac.pins.push_back ({ true, 1, 2, 32, 44100, 192000 });
        focusrite.interfaces = { adc, dac };
        A4ADeviceState realtek;
        realtek.name = "Realtek(R) Audio";
        realtek.deviceId = "HDAUDIO\\FUNC_01&VEN_10EC&DEV_0897\\XYZ";
        realtek.enabled = false;
        A4AInterfaceState rAdc;
        rAdc.name = "Realtek(R) Audio"; rAdc.enabled = false;
        rAdc.pins.push_back ({ false, 2, 2, 16, 44100, 48000 });
        realtek.interfaces = { rAdc };
        A4ADeviceState mpc;
        mpc.name = "MPC Sample Audio";
        mpc.deviceId = "USB\\VID_09E8&PID_0021\\MPC1";
        mpc.enabled = true;
        mpc.bufferSize = 512;
        A4AInterfaceState mDac;
        mDac.name = "MPC Sample Audio"; mDac.enabled = true;
        mDac.pins.push_back ({ true, 1, 2, 32, 44100, 48000 });
        mpc.interfaces = { mDac };
        snap.devices = { focusrite, realtek, mpc };
        // XML round-trip is exact; a preset without the section
        // has no snapshot.
        juce::XmlElement preset ("AudinautPreset");
        preset.addChildElement (a4aSnapshotToXml (snap));
        auto back = a4aSnapshotFromXml (preset);
        if (! back.has_value() || ! a4aSnapshotsEqual (snap, *back))
            return false;
        juce::XmlElement emptyPreset ("AudinautPreset");
        if (a4aSnapshotFromXml (emptyPreset).has_value())
            return false;
        // Verification gate: passes here (Focusrite + MPC on,
        // Realtek off, device/interface ENABLED agree). Fails when
        // an interface disagrees, and when everything is on.
        if (! a4aVerifySnapshot (snap))
            return false;
        auto disagree = snap;
        disagree.devices[0].interfaces[0].enabled = false;
        if (a4aVerifySnapshot (disagree))
            return false;
        auto allOn = snap;
        allOn.devices[1].enabled = true;
        allOn.devices[1].interfaces[0].enabled = true;
        allOn.devices[1].interfaces[0].pins[0].enabled = true;
        if (a4aVerifySnapshot (allOn))
            return false;
        // Merge plan: desired (Focusrite on, Realtek off, no MPC)
        // against a current state where Focusrite is off and
        // Realtek is on, plus an extra device the preset never
        // mentions. Two changes, nothing skipped, extra device
        // untouched.
        A4ASnapshot current = snap;
        current.devices[0].enabled = false;
        current.devices[0].interfaces[0].enabled = false;
        current.devices[0].interfaces[1].enabled = false;
        current.devices[1].enabled = true;
        current.devices[1].interfaces[0].enabled = true;
        A4ADeviceState extra;
        extra.name = "AMD Bluetooth Audio"; extra.enabled = false;
        current.devices.push_back (extra);
        A4ASnapshot desired = snap;
        desired.devices.erase (desired.devices.begin() + 2);
        const auto plan = a4aPlanApply (desired, current);
        if (plan.changes.size() != 2 || ! plan.skipped.isEmpty())
            return false;
        // A desired device that is absent now is skipped, not an error.
        A4ASnapshot desired2 = snap;
        desired2.devices[0].deviceId = "USB\\VID_0000&PID_0000\\GONE";
        desired2.devices[0].name = "Gone Device";
        const auto plan2 = a4aPlanApply (desired2, current);
        if (plan2.skipped.size() != 1 || ! plan2.skipped.contains ("Gone Device"))
            return false;
        // REA-confirmed constants (v2.2.5): exact flag bits and
        // error codes from the ASIO4ALL 2.22 binary. The v2.2.4
        // reconstruction values must never come back.
        if (kA4A_DeviceEnabled != 0x80000000ul
            || kA4A_InterfaceEnabled != 0x80000000ul
            || kA4A_PinEnabled != 0x80000000ul
            || kA4A_DeviceForceSrc != 0x00020000ul
            || kA4A_DeviceHwBuffer != 0x00010000ul
            || kA4A_DeviceForce16 != 0x00040000ul
            || kA4A_DeviceRtAudio != 0x00080000ul
            || kA4A_DevicePullMode != 0x00200000ul
            || kA4A_DeviceRunning != 0x10000000ul
            || kA4A_DeviceError != 0x20000000ul
            || kA4A_DeviceAvailable != 0x40000000ul
            || kA4A_NoError != 0u
            || kA4A_ErrEnumReentry != 0xA4AE0001u
            || kA4A_ErrDriverNotIdle != 0xA4AE0002u
            || kA4A_ErrNoSuchObject != 0xA4AE1001u
            || kA4A_ErrIllegalArgument != 0xA4AE2001u)
            return false;
        // dwDataFlow labelling: 1 = out, 2 = in.
        if (a4aDataFlowText (1) != "Out" || a4aDataFlowText (2) != "In"
            || a4aDataFlowText (0) != "?")
            return false;
        // Flag read-modify-write: only ENABLED / FORCESRC move,
        // transient bits (RUNNING here) are preserved.
        if (a4aDeviceFlagsWithState (0x10000000ul, true, false) != 0x90000000ul
            || a4aDeviceFlagsWithState (0x90000000ul, false, true) != 0x10020000ul
            || a4aInterfaceFlagsWithState (0x10000000ul, true) != 0x90000000ul
            || a4aPinFlagsWithState (0x40000000ul, false) != 0x40000000ul
            || a4aPinFlagsWithState (0x40000000ul, true) != 0xC0000000ul)
            return false;
        // Buffer-only apply model (v2.2.5 hourglass fix): enabled
        // devices get the preset buffer, disabled keep theirs, and
        // the merge plan then contains only the buffer difference.
        {
            const auto buffered = a4aSnapshotWithBufferSize (snap, 1024);
            if (buffered.devices[0].bufferSize != 1024   // Focusrite, enabled
                || buffered.devices[2].bufferSize != 1024 // MPC, enabled
                || buffered.devices[1].bufferSize != snap.devices[1].bufferSize) // Realtek, off
                return false;
            const auto bufferPlan = a4aPlanApply (buffered, snap);
            if (bufferPlan.changes.size() != 2)
                return false;
            // No enabled device: every device is set.
            auto noneOn = snap;
            for (auto& d : noneOn.devices) d.enabled = false;
            const auto allBuffered = a4aSnapshotWithBufferSize (noneOn, 128);
            for (const auto& d : allBuffered.devices)
                if (d.bufferSize != 128)
                    return false;
        }
        // Driver-name check.
        if (! a4aIsAsio4AllDriverName ("ASIO4ALL v2")
            || a4aIsAsio4AllDriverName ("Focusrite USB Audio"))
            return false;
        return true;
    }();
    updateLatencyLabel();
    const juce::String requestedText = latencyLabel.getText();
    const juce::String actualText = actualLabel.getText();
    // Log the readout: on a machine with a device open this shows
    // the in/out latency numbers; on this VM there is no audio
    // hardware, so it shows the "not open yet" line instead.
    juce::Logger::writeToLog ("Latency readout: " + actualText);
    const bool latencyLabelOk = requestedText.contains ("Requested latency")
                                && requestedText.contains ("ms")
                                && actualText.isNotEmpty()
                                // When a device is open (real hardware),
                                // the readout must show in/out latency.
                                && (deviceManager.getCurrentAudioDevice() == nullptr
                                    || (actualText.contains ("In latency")
                                        && actualText.contains ("Out latency")
                                        && actualText.contains ("round-trip")));
    // v2.2.5 UI checks: default window fits a 2K screen, Dual
    // ASIO contracted by default and expand/contract works,
    // explanation text is in tooltips (not visible label rows),
    // and the contracted layout leaves the MIDI log real room.
    const bool uiHeightOk = [&]
    {
        if (kDefaultWindowWidth != 780 || kDefaultWindowHeight != 920
            || kDefaultWindowHeight >= 1200)
            return false;
        if (dualAsioExpanded || dualAsioExpandButton.getButtonText() != "Show")
            return false;
        if (directionHintLabel.isVisible() || enginePeriodsLabel.isVisible()
            || headingMidiOut.isVisible())
            return false;
        if (reverseDirectionButton.getTooltip().isEmpty()
            || bufferBox.getTooltip().isEmpty()
            || startStopButton.getTooltip().isEmpty()
            || presetBox.getTooltip().isEmpty()
            || dualAsioExpandButton.getTooltip().isEmpty())
            return false;
        // Generic warning hidden unless the guard is blocking.
        if (warningLabel.isVisible() != isLoopbackFeedbackBlocked())
            return false;
        // Layout at the default size: presets above the log, log
        // inside the window with usable height, contracted.
        setSize (kDefaultWindowWidth, kDefaultWindowHeight);
        resized();
        if (midiLog.getBottom() > kDefaultWindowHeight
            || midiLog.getHeight() < 48
            || presetBox.getBottom() > midiLog.getY())
            return false;
        // Expand: button flips, layout still fits the window
        // (log shrinks), then contract back to the default.
        setDualAsioExpanded (true);
        if (! dualAsioExpanded || dualAsioExpandButton.getButtonText() != "Hide"
            || midiLog.getBottom() > kDefaultWindowHeight
            || midiLog.getHeight() < 48)
            return false;
#if JUCE_WINDOWS
        if (! dualAsioLabel.isVisible() || ! virtualClockButton.isVisible())
            return false;
#endif
        setDualAsioExpanded (false);
        if (dualAsioExpanded || dualAsioExpandButton.getButtonText() != "Show")
            return false;
#if JUCE_WINDOWS
        if (dualAsioLabel.isVisible() || virtualClockButton.isVisible())
            return false;
#endif
        return true;
    }();
    smokeTestOk = audioListsOk && helpersOk && volumeApplies
                  && driverTypeOk && stereoMaskOk && trayOk && iconOk
                  && exclusiveOk && startupOffOk
                  && unmutedDefaultOk && latencyMathOk && latencyLabelOk
                  && bufferRangeOk && outputBoostOk && systemLevelOk
                  && periodsOk && dualToggleLogicOk && dualDspOk
                  && sampleFormatOk && callbackHealthOk && silenceWatchdogOk
                  && channelPairOk && reverseToggleOk && feedbackGuardOk
                  && presetsOk && a4aOk && uiHeightOk;
}
