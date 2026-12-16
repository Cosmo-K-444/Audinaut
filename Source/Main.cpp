#include "MainComponent.h"

// Audinaut - standalone desktop app (Windows / macOS / Linux).
// Lightweight audio + MIDI router: selectable input/output devices,
// selectable driver type (v2), buffer size and sample rate, input
// gain, output/master volume, MIDI thru. System tray + autostart
// (v2). No plugins, no recording, no effects.
class AudinautApplication : public juce::JUCEApplication
{
public:
    const juce::String getApplicationName() override       { return "Audinaut"; }
    const juce::String getApplicationVersion() override    { return "2.2.5"; }
    bool moreThanOneInstanceAllowed() override             { return false; }

    void initialise (const juce::String& commandLine) override
    {
        smokeTest = commandLine.contains ("--smoke-test");
        mainWindow.reset (new MainWindow (getApplicationName()));
        if (smokeTest)
        {
            // Headless check: build the UI, enumerate devices, verify
            // the volume/gain helpers, then quit. The window is shown
            // under Xvfb on Linux; no hardware is needed.
            if (auto* content = dynamic_cast<MainComponent*> (mainWindow->getContentComponent()))
            {
                content->runSmokeTest();
                const bool ok = content->smokeTestPassed();
                juce::Logger::writeToLog (ok ? "SMOKE TEST PASSED"
                                             : "SMOKE TEST FAILED");
                // Quit on the message thread after the window exists.
                juce::MessageManager::callAsync ([this, ok]
                {
                    setApplicationReturnValue (ok ? 0 : 1);
                    quit();
                });
            }
        }
    }

    void shutdown() override
    {
        mainWindow = nullptr;
    }

    void systemRequestedQuit() override { quit(); }
    void anotherInstanceStarted (const juce::String&) override
    {
        // A second launch must not open the audio drivers again
        // (two instances holding the same exclusive ASIO drivers
        // crashed v2.2.0) - bring the already-running window to the
        // front instead.
        juce::Logger::writeToLog ("Another Audinaut instance started - bringing the running window to the front.");
        if (mainWindow != nullptr)
        {
            mainWindow->setVisible (true);
            mainWindow->toFront (true);
        }
    }

    class MainWindow : public juce::DocumentWindow
    {
    public:
        explicit MainWindow (juce::String name)
            : DocumentWindow (name,
                              juce::Desktop::getInstance().getDefaultLookAndFeel()
                                  .findColour (juce::ResizableWindow::backgroundColourId),
                              DocumentWindow::allButtons)
        {
            setUsingNativeTitleBar (true);
            setContentOwned (new MainComponent(), true);
            setResizable (true, true);
            // App icon (the Audinaut wave) - on Windows/macOS the
            // OS takes it from the .ico/.icns; on Linux the window
            // icon has to be set explicitly.
            setIcon (MainComponent::loadAppIconImage());
            // v2.2.5: 780x920 - fits a 2K screen with room to
            // spare (v2.2.4 was 780x1430, taller than the screen).
            // Explanation text is in tooltips and Dual ASIO is
            // contracted by default; still resizable.
            centreWithSize (MainComponent::kDefaultWindowWidth,
                            MainComponent::kDefaultWindowHeight);
            setVisible (true);

            // Tray show/hide: the tray menu lives in MainComponent,
            // the window lives here.
            if (auto* content = dynamic_cast<MainComponent*> (getContentComponent()))
            {
                content->showWindowCallback = [this]
                {
                    setVisible (true);
                    toFront (true);
                };
                content->hideWindowCallback = [this] { setVisible (false); };
            }
        }

        void closeButtonPressed() override
        {
            // v2: closing the window hides it to the system tray
            // instead of quitting (Quit is via the tray menu) - but
            // only where a tray exists. Routing keeps running while
            // hidden. On platforms without tray support, close quits.
            if (auto* content = dynamic_cast<MainComponent*> (getContentComponent()))
            {
                if (content->isTraySupported())
                {
                    content->hideWindow();
                    return;
                }
            }
            juce::JUCEApplication::getInstance()->systemRequestedQuit();
        }
    };

private:
    std::unique_ptr<MainWindow> mainWindow;
    bool smokeTest = false;
};

START_JUCE_APPLICATION (AudinautApplication)
