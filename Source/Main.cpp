#include <juce_gui_extra/juce_gui_extra.h>
#include "AudioEngine.h"
#include "MainComponent.h"
#include "AudioSettingsComponent.h"
#include "PatchBay.h"
#include "PluginManager.h"
#include "MidiPage.h"
#include "TapeMachineWindow.h"
#include "PluginWindows.h"
#include "InsertsUI.h"
#include "SessionController.h"
#include "Cassette.h"
#include "ChannelStripWindow.h"

class Oxide3216Application : public juce::JUCEApplication
{
public:
    const juce::String getApplicationName() override    { return JUCE_APPLICATION_NAME_STRING; }
    const juce::String getApplicationVersion() override { return JUCE_APPLICATION_VERSION_STRING; }
    bool moreThanOneInstanceAllowed() override          { return isSnapshot() || isScanner() || isFolderScan(); }

    /** Developer option: Oxide-3216.exe --scan-folder <folder> <report.txt> scans like the Plugins window does
        (one child process per plugin) into a throw-away list, and writes what was found and what failed. */
    static bool isFolderScan() { return getCommandLineParameterArray().contains ("--scan-folder"); }

    /** Developer option: Oxide-3216.exe --snapshot out.png [zoom] renders the desk to an image and exits,
        without opening the audio device. Used to check the look without touching a running copy. */
    static bool isSnapshot() { return getCommandLineParameterArray().contains ("--snapshot"); }

    /** Plugin scanner child process (see PluginManager). */
    static bool isScanner() { return getCommandLineParameterArray().contains ("--scan-plugin"); }

    /** The app was called ConsoleTape: the first time Oxide-3216 starts, it copies that settings folder
        (audio device, routing, plugin list, auto-save) to its own. The old folder is left as it was. */
    static void bringOverOldSettings (const juce::File& settingsFile)
    {
        const auto newFolder = settingsFile.getParentDirectory();
        const auto oldFolder = newFolder.getSiblingFile ("ConsoleTape");
        if (settingsFile.existsAsFile() || ! oldFolder.getChildFile ("ConsoleTape.settings").existsAsFile())
            return;
        if (oldFolder.copyDirectoryTo (newFolder))
            newFolder.getChildFile ("ConsoleTape.settings").moveFileTo (settingsFile);
    }

    void initialise (const juce::String&) override
    {
       #if JUCE_MAC
        if (isSnapshot() || isFolderScan() || isScanner())
            juce::Process::setDockIconVisible (false);   // helper copies: no extra icon in the Dock per plugin
       #endif
        if (isSnapshot())
        {
            writeSnapshot();
            return;
        }
        if (isFolderScan())
        {
            scanFolderReport();
            quit();
            return;
        }
        if (isScanner())
        {
            setApplicationReturnValue (PluginManager::runScanner (getCommandLineParameterArray()));
            quit();
            return;
        }

        juce::PropertiesFile::Options options;
        options.applicationName = "Oxide-3216";
        options.folderName = "Oxide-3216";
        options.filenameSuffix = ".settings";
        options.osxLibrarySubFolder = "Application Support";
        bringOverOldSettings (options.getDefaultFile());
        properties.setStorageParameters (options);
        plugins = std::make_unique<PluginManager> (*properties.getUserSettings());

        juce::LookAndFeel::setDefaultLookAndFeel (&lookAndFeel);

        auto saved = properties.getUserSettings()->getXmlValue ("audio");
        engine = std::make_unique<AudioEngine>();
        engine->initialise (saved.get());
        sessions = std::make_unique<SessionController> (*engine, *plugins, *properties.getUserSettings());

        mainWindow = std::make_unique<MainWindow> (getApplicationName(), *engine, *plugins, *sessions, *properties.getUserSettings(), [this] { saveSettings(); });
        sessions->startUp();   // recover after a crash, or reopen the last session
    }

    void shutdown() override
    {
        saveSettings();
        if (sessions != nullptr)
            sessions->shutDown();
        mainWindow = nullptr;   // closes plugin windows first
        sessions = nullptr;
        engine = nullptr;       // then the plugins themselves
        plugins = nullptr;
        juce::LookAndFeel::setDefaultLookAndFeel (nullptr);
    }

    void systemRequestedQuit() override
    {
        // Nothing to ask: the session saves itself, and shutdown() writes whatever is still pending.
        quit();
    }
    void anotherInstanceStarted (const juce::String&) override {}

    void scanFolderReport()
    {
        const auto args = getCommandLineParameterArray();
        const int i = args.indexOf ("--scan-folder");
        const juce::File folder (args[i + 1]), report (args[i + 2]);

        juce::TemporaryFile tempSettings ("settings");
        juce::PropertiesFile::Options o;
        juce::PropertiesFile props (tempSettings.getFile(), o);
        PluginManager pm (props);
        juce::PluginDirectoryScanner scanner (pm.known, *pm.formats.getFormat (0), juce::FileSearchPath (folder.getFullPathName()),
                                             true, tempSettings.getFile().getSiblingFile ("scan-crash.txt"));
        const auto start = juce::Time::getMillisecondCounter();
        juce::String name;
        while (scanner.scanNextFile (true, name)) {}

        juce::String text;
        text << "Scanned in " << juce::String ((juce::Time::getMillisecondCounter() - start) / 1000.0, 1) << " s\n";
        text << "Found " << pm.known.getNumTypes() << " plugins, " << pm.effects().size() << " effects\n";
        text << "Failed " << pm.known.getBlacklistedFiles().size() << ":\n" << pm.known.getBlacklistedFiles().joinIntoString ("\n") << "\n";
        report.replaceWithText (text);
    }

    void writeSnapshot()
    {
        juce::LookAndFeel::setDefaultLookAndFeel (&lookAndFeel);
        const auto args = getCommandLineParameterArray();
        const int i = args.indexOf ("--snapshot");
        const juce::File out (args[i + 1]);
        const float zoom = args.size() > i + 2 ? args[i + 2].getFloatValue() : 1.0f;

        if (args.contains ("icon"))
        {
            // The app icon: the cassette, centred on a transparent square.
            Cassette cassette;
            cassette.projectName() = "Console Tape";
            cassette.update (0.0, 0.0f, 0.3f, "15 ips");
            const int size = 512;
            const float scale = (float) size / (float) Cassette::width;
            const auto shot = cassette.createComponentSnapshot (cassette.getLocalBounds(), true, scale);
            juce::Image icon (juce::Image::ARGB, size, size, true);
            {
                juce::Graphics g (icon);
                g.drawImageAt (shot, 0, (size - shot.getHeight()) / 2);
            }
            out.deleteFile();
            juce::FileOutputStream stream (out);
            juce::PNGImageFormat().writeImageToStream (icon, stream);
            juce::LookAndFeel::setDefaultLookAndFeel (nullptr);
            quit();
            return;
        }

        AudioEngine e;
        {
            // "--snapshot out.png 1.0 settings" renders the audio device window instead of the desk;
            // "... channel" input 1's channel window (its preamp on the 73 voice).
            std::unique_ptr<Desk> deskForChannel;
            std::unique_ptr<juce::Component> view;
            std::unique_ptr<juce::TemporaryFile> tempSettings;
            std::unique_ptr<juce::PropertiesFile> tempProps;
            std::unique_ptr<PluginManager> pm;
            std::unique_ptr<PluginWindows> windows;
            std::unique_ptr<PluginContext> context;

            if (args.contains ("inserts"))
            {
                // Aux 1 return chain with two real plugins (if installed), as the FX pop-up shows it.
                tempSettings = std::make_unique<juce::TemporaryFile> ("settings");
                tempProps = std::make_unique<juce::PropertiesFile> (tempSettings->getFile(), juce::PropertiesFile::Options());
                pm = std::make_unique<PluginManager> (*tempProps);
                windows = std::make_unique<PluginWindows>();
                context.reset (new PluginContext { *pm, *windows, [] { return 48000.0; }, nullptr });
                int slot = 0;
                for (auto* name : { "CSR Plate v6.vst3", "Black 76 v6.vst3" })
                {
                    juce::OwnedArray<juce::PluginDescription> found;
                    auto& vst3 = *pm->formats.getFormat (0);
                    vst3.findAllTypesForFile (found, vst3.getDefaultLocationsToSearch()[0].getChildFile (name).getFullPathName());
                    juce::String error;
                    if (! found.isEmpty())
                        e.auxInserts[0]->setSlot (slot, pm->create (*found[0], 48000.0, Config::maxBlock, error), *found[0]);
                    slot += 2;
                }
                e.auxInserts[0]->setBypassed (2, true);
                view = std::make_unique<InsertChainEditor> (*e.auxInserts[0], *context, e.auxReturnPan[0]);
            }
            else if (args.contains ("tapewindow") || args.contains ("midipage"))
            {
                // The Tape Machine window with Pitcher on track 3, or the MIDI/WAV page with automation lanes open.
                tempSettings = std::make_unique<juce::TemporaryFile> ("settings");
                tempProps = std::make_unique<juce::PropertiesFile> (tempSettings->getFile(), juce::PropertiesFile::Options());
                pm = std::make_unique<PluginManager> (*tempProps);
                windows = std::make_unique<PluginWindows>();
                context.reset (new PluginContext { *pm, *windows, [] { return 48000.0; }, nullptr });
                if (args.contains ("tapewindow"))
                {
                    juce::OwnedArray<juce::PluginDescription> found;
                    auto& vst3 = *pm->formats.getFormat (0);
                    vst3.findAllTypesForFile (found, vst3.getDefaultLocationsToSearch()[0].getChildFile ("Pitcher.vst3").getFullPathName());
                    if (! found.isEmpty())
                        e.ara.load (2, [&] (const juce::PluginDescription& d, juce::String& error) { return pm->create (d, 48000.0, Config::maxBlock, error); },
                                    *found[0], {}, {}, nullptr);
                    view = std::make_unique<TapeMachinePanel> (e, *context);
                }
                else
                {
                    std::vector<float> wave (480000);
                    for (size_t i = 0; i < wave.size(); ++i)
                        wave[i] = 0.5f * (float) std::sin ((double) i * 0.0004) * (float) std::sin ((double) i * 0.03);
                    e.tape.writeTrack (0, 0, wave.data(), (int) wave.size());
                    e.tape.setLength ((juce::int64) wave.size());
                    const int strip = Automation::stripIndex (true, 0);
                    e.automation.setCurve (strip, Automation::fader, { { 0, 0.8f }, { 96000, 0.8f }, { 192000, 0.4f }, { 288000, 0.7f } });
                    e.automation.setCurve (strip, Automation::pan, { { 48000, 0.5f }, { 240000, 0.9f }, { 400000, 0.2f } });
                    e.automation.setMuteRange (strip, 120000, 170000, true);
                    e.automation.setMode (strip, Automation::Mode::touch);
                    auto page = std::make_unique<MidiPage> (e, *context);
                    page->setSize (1600, 800);
                    page->setTapeAutomationOpen (0, true);
                    page->peaks->update (100000);
                    view = std::move (page);
                }
            }
            else if (args.contains ("patchbay"))
            {
                using P = AudioEngine::Patch;
                e.setPatch (P::returnIn + 5, std::uint64_t (1) << (P::auxOut + 0));   // reverb return
                e.setPatch (P::tapeIn + 2, std::uint64_t (1) << (P::channelOut + 7));
                e.setPatch (P::channelIn + 15, (std::uint64_t (1) << (P::subOut + 1)) | (std::uint64_t (1) << P::mainL));
                e.setPatch (P::returnIn + 12, std::uint64_t (1) << (P::tapeOut + 3));
                if (const int k = args.indexOf ("patchbay") + 1; k < args.size())   // a built-in preset: 1 to 4
                    if (const int n = args[k].getIntValue(); n >= 1 && n <= (int) PatchPreset::builtIn().size())
                        PatchPreset::builtIn()[(size_t) n - 1].recall (e);
                auto panel = std::make_unique<PatchBayPanel> (e, nullptr);
                panel->setSize (1500, 620);
                view = std::move (panel);
            }
            else if (args.contains ("channel"))
            {
                deskForChannel = std::make_unique<Desk> (e);
                e.inputStrips[0]->controls.preampType->set (1.0f);
                view = std::make_unique<ChannelStripPanel> (*e.inputStrips[0], deskForChannel->getBank (Desk::inputSection), 0);
            }
            else if (args.contains ("settings"))
            {
                view = std::make_unique<AudioSettingsComponent> (e, nullptr);
            }
            else
                view = std::make_unique<Desk> (e);
            const auto image = view->createComponentSnapshot (view->getLocalBounds(), true, zoom > 0.0f ? zoom : 1.0f);
            out.deleteFile();
            juce::FileOutputStream stream (out);
            juce::PNGImageFormat().writeImageToStream (image, stream);
        }
        juce::LookAndFeel::setDefaultLookAndFeel (nullptr);
        quit();
    }

private:
    class MainWindow : public juce::DocumentWindow
    {
    public:
        MainWindow (const juce::String& name, AudioEngine& engine, PluginManager& pm, SessionController& sc,
                    juce::PropertiesFile& settings, std::function<void()> save)
            : DocumentWindow (name, ConsoleColours::room, DocumentWindow::allButtons),
              settings (settings), saveSettings (save)
        {
            setUsingNativeTitleBar (true);
            auto* content = new MainComponent (engine, pm, sc, settings, std::move (save));
            content->onToggleFullScreen = [this] { setFullScreenMode (! fullScreenMode); };
            content->isFullScreenMode = [this] { return fullScreenMode; };
            setContentOwned (content, true);
            setResizable (true, true);
            setResizeLimits (800, 480, 10000, 10000);
            centreWithSize (getWidth(), getHeight());
            setVisible (true);
            if (settings.getBoolValue ("fullScreen", true))   // full screen unless the user left it windowed
                setFullScreenMode (true);
        }

        void closeButtonPressed() override { JUCEApplication::getInstance()->systemRequestedQuit(); }

        /** Full screen: the whole display (over the taskbar), no title bar or border. Off: the normal window. */
        void setFullScreenMode (bool on)
        {
            if (on == fullScreenMode)
                return;
            if (on)
                windowedBounds = getBounds();
            fullScreenMode = on;
            setUsingNativeTitleBar (! on);   // full screen uses JUCE's own title bar at height 0, i.e. none
            setTitleBarHeight (on ? 0 : 26);
            setResizable (! on, ! on);
           #if JUCE_MAC
            // The menu bar and Dock would sit over the top and bottom of the desk: hide them. They
            // still slide in when the mouse reaches the screen edge.
            juce::Desktop::getInstance().setKioskModeComponent (on ? this : nullptr, true);
           #endif
            if (on)
            {
                if (auto* display = juce::Desktop::getInstance().getDisplays().getDisplayForRect (windowedBounds))
                    setBounds (display->totalArea);
            }
            else
            {
                setBounds (windowedBounds);
            }
            settings.setValue ("fullScreen", on);
            if (saveSettings) saveSettings();
        }

        juce::BorderSize<int> getBorderThickness() const override
        {
            return fullScreenMode ? juce::BorderSize<int>() : DocumentWindow::getBorderThickness();
        }

    private:
        juce::PropertiesFile& settings;
        std::function<void()> saveSettings;
        bool fullScreenMode = false;
        juce::Rectangle<int> windowedBounds;

        JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MainWindow)
    };

    void forEachChain (const std::function<void (InsertChain&)>& fn)
    {
        for (auto* c : engine->subInserts) fn (*c);
        for (auto* c : engine->auxInserts) fn (*c);
        fn (engine->masterInserts);
    }

    void saveSettings()
    {
        if (engine == nullptr)
            return;
        if (auto xml = engine->createStateXml())
            properties.getUserSettings()->setValue ("audio", xml.get());
        properties.saveIfNeeded();
    }

    ConsoleLookAndFeel lookAndFeel;
    juce::ApplicationProperties properties;
    std::unique_ptr<PluginManager> plugins;
    std::unique_ptr<SessionController> sessions;
    std::unique_ptr<AudioEngine> engine;
    std::unique_ptr<MainWindow> mainWindow;
};

START_JUCE_APPLICATION (Oxide3216Application)
