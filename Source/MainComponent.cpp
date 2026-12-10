#include "MainComponent.h"
#include "SceneWindow.h"
#include "AudioSettingsComponent.h"
#include "TalkbackSettings.h"
#include "BinaryData.h"

using namespace ConsoleColours;

namespace
{
    constexpr int topBarH = 48;
    constexpr int brandW = 96;   // "by LEFTNoiseAudio" to the right of the logo

    /** Touchscreens: a pinch that starts on the panels zooms the console. Controls opt out, so a
        touch that starts on a fader, knob, button or text field works that control and leaves the view
        alone. Touch never scrolls: the scroll bars do (TouchPanZoom). */
    void keepTouchDragsOnControls (juce::Component& c)
    {
        const auto* label = dynamic_cast<juce::Label*> (&c);
        if (dynamic_cast<juce::Slider*> (&c) != nullptr || dynamic_cast<juce::Button*> (&c) != nullptr
            || dynamic_cast<juce::TextEditor*> (&c) != nullptr || dynamic_cast<juce::ComboBox*> (&c) != nullptr
            || dynamic_cast<Knob*> (&c) != nullptr || dynamic_cast<Fader*> (&c) != nullptr || dynamic_cast<BusKnob*> (&c) != nullptr
            || (label != nullptr && label->isEditable()))
            c.setViewportIgnoreDragFlag (true);

        for (auto* child : c.getChildren())
            keepTouchDragsOnControls (*child);
    }
}

MainComponent::MainComponent (AudioEngine& e, PluginManager& pm, SessionController& sc, juce::PropertiesFile& s, std::function<void()> save)
    : engine (e), saveSettings (std::move (save)), settings (s), pluginManager (pm), sessions (sc),
      pluginContext { pm, pluginWindows,
                      [this] { auto* d = engine.getDeviceManager().getCurrentAudioDevice(); return d != nullptr ? d->getCurrentSampleRate() : 48000.0; },
                      [this] { if (saveSettings) saveSettings(); } },
      desk (e, &pluginContext),
      patchBay (e, [this] { if (saveSettings) saveSettings(); }, &s)
{
    logo = juce::Drawable::createFromImageData (BinaryData::oxide3216logo_svg, (size_t) BinaryData::oxide3216logo_svgSize);
    audioButton.onClick = [this] { openAudioSettings(); };
    patchButton.setTooltip ("Open the patch bay");
    patchButton.onClick = [this] { patchBay.setVisible (true); patchBay.toFront (true); };
    patchBay.onClose = [this] { patchBay.setVisible (false); patchButton.grabKeyboardFocus(); };
    addChildComponent (patchBay);
    addAndMakeVisible (windowButtons);   // top bar, right end: _ / square / X

    rackButton.setTooltip ("Every insert slot at once, as racks of outboard gear");
    rackButton.onClick = [this]
    {
        if (rackWindow == nullptr)
            rackWindow = std::make_unique<RackWindow> (engine, pluginContext, settings);
        rackWindow->show();
    };
    desk.setOnOpenBusComp ([this]
    {
        if (busCompWindow == nullptr)
            busCompWindow = std::make_unique<BusCompWindow> (engine, settings, [this] { if (saveSettings) saveSettings(); });
        busCompWindow->show();
    });
    sessionButton.setTooltip ("New, open, save, save as, export the mix");
    sessionButton.onClick = [this] { showSessionMenu(); };
    sectionsButton.setTooltip ("Sections of the console in windows of their own, plugin scanning, keyboard shortcuts");
    desk.setChainUnlocked (settings.getBoolValue ("chainUnlocked"));
    applyCassetteAnimation();
    sectionsButton.onClick = [this] { showSectionsMenu(); };
    // Minimised strip sections are remembered between launches.
    // Record (inputs), Mix (returns) or Full (both) next to the centre section; Record on first launch.
    const int view = juce::jlimit (0, 2, settings.getIntValue ("deskView", Desk::recordView));
    desk.setView ((Desk::View) view);
    viewSwitch.setView (view);
    for (auto& b : viewSwitch.buttons)
        addAndMakeVisible (b);   // in the top bar
    tapeMachineButton.setTooltip ("The tape machine in a window of its own: transport, moving cassette, and meters for all 16 tracks");
    tapeMachineButton.onClick = [this]
    {
        if (tapeWindow == nullptr)
        {
            tapeWindow = std::make_unique<TapeMachineWindow> (engine, pluginContext, settings, [this] { if (saveSettings) saveSettings(); });
            tapeWindow->onShownChanged = [this] (bool) { applyCassetteAnimation(); };
        }
        tapeWindow->show();
        applyCassetteAnimation();
    };
    addAndMakeVisible (tapeMachineButton);
    midiButton.setTooltip ("The MIDI/WAV page: the tape's 16 tracks as waveforms and MIDI tracks with VST3 instruments, on one timeline");
    midiButton.setColour (juce::TextButton::buttonOnColourId, ConsoleColours::amber);
    midiButton.setColour (juce::TextButton::textColourOnId, juce::Colour (0xff1b1b1b));
    midiButton.onClick = [this] { showMidiPage (midiPage == nullptr || ! midiPage->isVisible()); };
    addAndMakeVisible (midiButton);
    creditsButton.setTooltip ("Who made Oxide-3216, and where to send bugs and feature requests");
    creditsButton.onClick = [] { CreditsWindow::show(); };
    addAndMakeVisible (creditsButton);
    remote = std::make_unique<Remote> (engine, settings, [this]() -> Desk& { return desk; },
                                       [this] { if (saveSettings) saveSettings(); });
    remoteButton.setTooltip ("Wi-Fi remote: a QR code for a phone or iPad to run the tape machine (transport, record arm, jog / shuttle, locate memories)");
    remoteButton.setColour (juce::TextButton::buttonOnColourId, ConsoleColours::amber);
    remoteButton.setColour (juce::TextButton::textColourOnId, juce::Colour (0xff1b1b1b));
    remoteButton.onClick = [this] { RemotePanel::show (*remote); };
    addAndMakeVisible (remoteButton);
    remote->restore();
    viewSwitch.onChange = [this] (int v) { showView (v); };
    desk.setCollapsed (Desk::inputSection, settings.getIntValue ("collapsed.input"));
    desk.setCollapsed (Desk::returnSection, settings.getIntValue ("collapsed.return"));
    desk.onCollapseChanged = [this]
    {
        settings.setValue ("collapsed.input", desk.getCollapsed (Desk::inputSection));
        settings.setValue ("collapsed.return", desk.getCollapsed (Desk::returnSection));
        if (saveSettings) saveSettings();
    };
    // Docking or undocking a section refits the view; minimising a section keeps the zoom and the view.
    desk.onSizeChanged = [this] (bool sectionMoved) { if (sectionMoved) fitToWindow(); else applyZoom(); };
    desk.onOpenStrip = [this] (Desk::Section bank, int strip) { openStripWindow (bank, strip); };
    sessions.onTitleChanged = [this] { if (auto* w = getTopLevelComponent()) w->setName (sessions.windowTitle()); };
    setWantsKeyboardFocus (true);
    // A plugin window must close before its plugin is deleted.
    forEachChain ([this] (InsertChain& c) { c.beforeDelete = [this] (juce::AudioProcessor* p) { pluginWindows.close (p); }; });
    engine.midi.beforeDelete = [this] (juce::AudioProcessor* p) { pluginWindows.close (p); };
    engine.ara.beforeDelete = [this] (juce::AudioProcessor* p) { pluginWindows.close (p); };
    engine.ara.trackName = [this] (int track)
    {
        const auto feed = TapeLanes::feedOf (engine, track);
        return feed.strip != nullptr ? feed.strip->name : juce::String();
    };
    pluginWindows.onUnusedKey = [this] (const juce::KeyPress& k)
    {
        return juce::Component::getCurrentlyModalComponent() == nullptr && commands.getKeyMappings()->keyPressed (k, this);
    };
    engine.automation.isMouseHeld = [] { return juce::Desktop::getInstance().getMainMouseSource().isDragging(); };

    zoomLabel.setText ("Zoom", juce::dontSendNotification);
    zoomLabel.setFont (ConsoleLookAndFeel::uiFont (14.0f));
    zoomLabel.setColour (juce::Label::textColourId, bridgeText);
    zoomLabel.setJustificationType (juce::Justification::centredRight);

    zoomSlider.setSliderStyle (juce::Slider::LinearHorizontal);
    zoomSlider.setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
    zoomSlider.setRange (30.0, 200.0, 1.0);
    zoomSlider.setValue (100.0, juce::dontSendNotification);
    zoomSlider.setTitle ("Zoom");
    zoomSlider.textFromValueFunction = [] (double v) { return juce::String (juce::roundToInt (v)) + "%"; };
    zoomSlider.setColour (juce::Slider::thumbColourId, juce::Colour (0xff9aa0a3));
    zoomSlider.setColour (juce::Slider::trackColourId, juce::Colour (0xff5d6467));
    zoomSlider.setColour (juce::Slider::backgroundColourId, juce::Colour (0xff26292b));
    zoomSlider.onValueChange = [this]
    {
        scaleX = scaleY = zoomSlider.getValue() / 100.0;   // a manual zoom keeps the console's proportions
        applyZoom();
    };

    statusLabel.setFont (ConsoleLookAndFeel::uiFont (14.0f));
    statusLabel.setColour (juce::Label::textColourId, bridgeText);
    statusLabel.setJustificationType (juce::Justification::centredRight);

    for (juce::Component* c : { (juce::Component*) &zoomLabel, (juce::Component*) &zoomSlider, (juce::Component*) &statusLabel })
        addAndMakeVisible (c);

    // The app buttons sit on the console, in a column between the tape machine and the bus compressor.
    for (auto* b : { &sessionButton, &audioButton, &patchButton, &rackButton, &sectionsButton })
        desk.getAppButtons().addAndMakeVisible (b);
    keepTouchDragsOnControls (desk);   // every control is built by now (sections keep the flag in their own windows)

    deskHolder.addAndMakeVisible (desk);
    viewport.setViewedComponent (&deskHolder, false);
    viewport.setScrollBarsShown (true, true);
    viewport.setScrollBarThickness (16);   // the scroll bars are how you get round (touch never scrolls): easy to grab
    addAndMakeVisible (viewport);
    touch = std::make_unique<TouchPanZoom> (viewport, [this] { return (float) zoomSlider.getValue() / 100.0f; },
                                            [this] (float z) { zoomSlider.setValue (z * 100.0f, juce::sendNotificationSync); });
    applyZoom();

    // Keyboard shortcuts: the defaults, then whatever the user changed.
    commands.registerAllCommandsForTarget (this);
    commands.setFirstCommandTarget (this);
    if (auto xml = settings.getXmlValue ("keyMappings"))
        commands.getKeyMappings()->restoreFromXml (*xml);
    commands.getKeyMappings()->addChangeListener (this);
    setUpMidiControl();
    juce::Desktop::getInstance().addFocusChangeListener (this);

    engine.getDeviceManager().addChangeListener (this);
    refreshDeviceText();
    startTimerHz (2);

    setSize (1400, 820);

    // Once the main window is up, bring back the section windows that were out last time.
    juce::MessageManager::callAsync ([safe = juce::Component::SafePointer<MainComponent> (this)] { if (safe != nullptr) safe->restoreSections(); });
}

MainComponent::~MainComponent()
{
    juce::Desktop::getInstance().removeFocusChangeListener (this);
    if (assignedKeysHolder != nullptr)
        assignedKeysHolder->removeKeyListener (&assignedKeysFirst);
    commands.getKeyMappings()->removeChangeListener (this);
    if (keysWindow != nullptr)
        delete keysWindow.getComponent();
    saveSections();
    for (auto& w : sectionWindows)
        w = nullptr;
    SceneMemoryPanel::closeWindow();
    RemotePanel::closeWindow();
    remote = nullptr;
    engine.midi.onHardwareMidi = nullptr;
    shuttleWindow = nullptr;
    rackWindow = nullptr;
    busCompWindow = nullptr;
    if (tapeWindow != nullptr)
        tapeWindow->onShownChanged = nullptr;
    tapeWindow = nullptr;
    forEachChain ([] (InsertChain& c) { c.beforeDelete = nullptr; c.onChange = nullptr; });
    engine.midi.beforeDelete = nullptr;
    engine.ara.beforeDelete = nullptr;
    engine.ara.trackName = nullptr;
    pluginWindows.onUnusedKey = nullptr;
    engine.automation.isMouseHeld = nullptr;
    pluginWindows.closeAll();
    if (pluginListWindow != nullptr)
        delete pluginListWindow.getComponent();
    engine.getDeviceManager().removeChangeListener (this);
    if (settingsWindow != nullptr)
        delete settingsWindow.getComponent();
}

void MainComponent::applyZoom()
{
    const int w = juce::roundToInt (desk.getWidth() * scaleX), h = juce::roundToInt (desk.getHeight() * scaleY);
    // The centre section on its own sits in the middle of the window instead of in the top-left corner.
    const bool centred = centreSectionAlone();
    const int holderW = centred ? juce::jmax (w, viewport.getMaximumVisibleWidth()) : w;
    const int holderH = centred ? juce::jmax (h, viewport.getMaximumVisibleHeight()) : h;
    desk.setTransform (juce::AffineTransform::scale ((float) scaleX, (float) scaleY)
                           .translated ((float) ((holderW - w) / 2), (float) ((holderH - h) / 2)));
    deskHolder.setSize (holderW, holderH);
}

bool MainComponent::centreSectionAlone() const
{
    return ! desk.isOnDesk (Desk::inputSection) && ! desk.isOnDesk (Desk::returnSection);
}

void MainComponent::fitToWindow()
{
    if (viewport.getWidth() <= 0 || viewport.getHeight() <= 0 || desk.getWidth() <= 0 || desk.getHeight() <= 0)
        return;
    // The whole console stretched to fill the window, across and down separately (no dead space);
    // below 30 % a direction stops shrinking and scrolls instead. The centre section on its own keeps
    // its proportions (stretched without strips beside it, it looks wrong).
    scaleX = juce::jlimit (0.3, 2.0, viewport.getWidth() / (double) desk.getWidth());
    scaleY = juce::jlimit (0.3, 2.0, viewport.getHeight() / (double) desk.getHeight());
    if (centreSectionAlone())
        scaleX = scaleY = juce::jmin (scaleX, scaleY);

    // Both banks on the desk (Full view): squeezed across it looks wrong, so it keeps its proportions and
    // fills the height; the rest is reached with the scroll bar along the bottom (which takes its own room).
    if (desk.isOnDesk (Desk::inputSection) && desk.isOnDesk (Desk::returnSection))
    {
        const double h = viewport.getHeight();
        double s = h / desk.getHeight();
        if (desk.getWidth() * s > viewport.getWidth())
            s = (h - viewport.getScrollBarThickness()) / desk.getHeight();
        scaleX = scaleY = juce::jlimit (0.3, 2.0, s);
    }
    zoomSlider.setValue (juce::jlimit (30.0, 200.0, std::floor (juce::jmin (scaleX, scaleY) * 100.0)), juce::dontSendNotification);
    applyZoom();
}

void MainComponent::openAudioSettings()
{
    if (settingsWindow != nullptr)
    {
        settingsWindow->toFront (true);
        return;
    }

    juce::DialogWindow::LaunchOptions o;
    o.content.setOwned (new AudioSettingsComponent (engine, [this] { if (saveSettings) saveSettings(); }));
    o.dialogTitle = "Audio device";
    o.dialogBackgroundColour = room;
    o.escapeKeyTriggersCloseButton = true;
    o.useNativeTitleBar = true;
    o.resizable = false;
    settingsWindow = o.launchAsync();
}

void MainComponent::changeListenerCallback (juce::ChangeBroadcaster* source)
{
    if (source == commands.getKeyMappings())
    {
        // Only the keys that differ from the defaults are stored.
        if (auto xml = commands.getKeyMappings()->createXml (true))
            settings.setValue ("keyMappings", xml.get());
        if (saveSettings) saveSettings();
        return;
    }
    refreshDeviceText();
}

void MainComponent::refreshDeviceText()
{
    auto& dm = engine.getDeviceManager();
    if (auto* device = dm.getCurrentAudioDevice())
        deviceText = dm.getCurrentAudioDeviceType() + "  |  " + device->getName() + "  |  "
                   + juce::String ((int) device->getCurrentSampleRate()) + " Hz  |  "
                   + juce::String (device->getCurrentBufferSizeSamples()) + " samples";
    else
        deviceText = "Audio off. Press Power, or click Audio device to choose one.";

    statusLabel.setText (deviceText, juce::dontSendNotification);
}

void MainComponent::timerCallback()
{
    // Twice a second: is audio running, CPU load, dropouts. The Remote button is lit while the Wi-Fi remote is on.
    remoteButton.setToggleState (remote != nullptr && remote->isOn(), juce::dontSendNotification);
    auto& dm = engine.getDeviceManager();
    if (dm.getCurrentAudioDevice() == nullptr)
    {
        statusLabel.setText (deviceText, juce::dontSendNotification);
        statusLabel.setColour (juce::Label::textColourId, bridgeText);
        return;
    }

    const auto count = engine.getCallbackCount();
    const bool running = count != lastCallbackCount;
    lastCallbackCount = count;

    const int xruns = dm.getXRunCount();
    const auto dropped = engine.tape.getDroppedSamples();
    statusLabel.setText (deviceText + "  |  "
                             + (running ? "CPU " + juce::String (juce::roundToInt (dm.getCpuUsage() * 100.0)) + "%"
                                        : juce::String ("AUDIO STOPPED"))
                             + (engine.getPluginLatency() > 0 ? "  |  plugin delay " + juce::String (engine.getPluginLatency() * 1000.0 / juce::jmax (1.0, engine.tape.getSampleRate()), 1) + " ms" : juce::String())
                             + (! engine.pdcOn->on() ? "  |  PDC off" : juce::String())
                             + (xruns > 0 ? "  |  dropouts " + juce::String (xruns) : juce::String())
                             + (dropped > 0 ? "  |  tape overrun" : juce::String()),
                         juce::dontSendNotification);
    statusLabel.setColour (juce::Label::textColourId, running && dropped == 0 ? bridgeText : meterRed.brighter (0.4f));
    statusLabel.setTooltip (xruns > 0 ? "Dropouts: the audio interface asked for audio and did not get it in time. "
                                        "A larger buffer (Audio device: 128 or 256 samples) usually stops them; "
                                        "so can the High performance power plan and switching Wi-Fi off while recording."
                                      : juce::String());
}

void MainComponent::paint (juce::Graphics& g)
{
    g.fillAll (bridge);

    auto bar = getLocalBounds().removeFromTop (topBarH);
    g.setColour (juce::Colour (0xff3a3f42));
    g.fillRect (0, topBarH - 1, getWidth(), 1);

    // The logo's black inset (OXIDE | MODEL 3216), without its aluminium faceplate.
    if (logo != nullptr)
    {
        const juce::Rectangle<float> inset (68.0f, 68.0f, 1064.0f, 234.0f);   // in the SVG's coordinates
        const auto plateR = bar.reduced (14, 6).removeFromLeft (200).toFloat()
                                .withWidth ((float) (topBarH - 12) * inset.getWidth() / inset.getHeight());
        juce::Graphics::ScopedSaveState s (g);
        g.reduceClipRegion (plateR.toNearestInt());
        logo->draw (g, 1.0f, juce::RectanglePlacement (juce::RectanglePlacement::stretchToFit).getTransformToFit (inset, plateR));
    }

    // Two-line maker credit beside the logo.
    const juce::Rectangle<int> brand (188, topBarH / 2 - 14, brandW, 28);
    g.setColour (bridgeText.withAlpha (0.65f));
    g.setFont (ConsoleLookAndFeel::uiFont (11.0f));
    g.drawText ("by", brand.withHeight (13), juce::Justification::centredLeft);
    g.setColour (bridgeText);
    g.setFont (ConsoleLookAndFeel::uiFont (12.0f, true));
    g.drawText ("LEFTNoiseAudio", brand.withTrimmedTop (13), juce::Justification::centredLeft, false);
}

void MainComponent::resized()
{
    auto bar = getLocalBounds().removeFromTop (topBarH).reduced (14, 9);
    // _ / square / X at the right end.
    windowButtons.setBounds (getLocalBounds().removeFromTop (topBarH).removeFromRight (WindowButtons::width + 4).reduced (2, 6).withTrimmedRight (2));
    bar.removeFromRight (WindowButtons::width + 8);
    bar.removeFromLeft (214 + brandW);
    zoomLabel.setBounds (bar.removeFromLeft (48));
    zoomSlider.setBounds (bar.removeFromLeft (150));
    bar.removeFromLeft (24);
    for (auto& b : viewSwitch.buttons)
        b.setBounds (bar.removeFromLeft (76));
    bar.removeFromLeft (16);
    tapeMachineButton.setBounds (bar.removeFromLeft (120));
    bar.removeFromLeft (6);
    midiButton.setBounds (bar.removeFromLeft (96));
    bar.removeFromLeft (6);
    creditsButton.setBounds (bar.removeFromLeft (76));
    bar.removeFromLeft (6);
    remoteButton.setBounds (bar.removeFromLeft (76));
    bar.removeFromLeft (16);
    statusLabel.setBounds (bar);

    viewport.setBounds (getLocalBounds().withTrimmedTop (topBarH));
    if (midiPage != nullptr)
        midiPage->setBounds (getLocalBounds().withTrimmedTop (topBarH));
    patchBay.setBounds (getLocalBounds());

    fitToWindow();   // the console scales with the window
}

void MainComponent::showMidiPage (bool show)
{
    if (midiPage == nullptr)
    {
        midiPage = std::make_unique<MidiPage> (engine, pluginContext);
        midiPage->onShowConsole = [this] { showMidiPage (false); };
        midiPage->onOpenStrip = [this] (bool returnBank, int strip) { openStripWindow (returnBank ? Desk::returnSection : Desk::inputSection, strip); };
        addChildComponent (*midiPage);
        patchBay.toFront (false);     // the patch bay pops up over the page too
        midiPage->setBounds (getLocalBounds().withTrimmedTop (topBarH));
    }
    midiPage->setVisible (show);
    viewport.setVisible (! show);
    // Record / Mix / Full stay live: on the MIDI page none is lit, and clicking one goes back to the console in that view.
    if (show)
        for (auto& b : viewSwitch.buttons)
            b.setToggleState (false, juce::dontSendNotification);
    else
        viewSwitch.setView (desk.getView());
    zoomSlider.setEnabled (! show);
    midiButton.setToggleState (show, juce::dontSendNotification);
    if (show)
        midiPage->grabKeyboardFocus();
}

void MainComponent::forEachChain (const std::function<void (InsertChain&)>& fn)
{
    for (auto* c : engine.subInserts) fn (*c);
    for (auto* c : engine.auxInserts) fn (*c);
    fn (engine.masterInserts);
}

void MainComponent::openPluginList()
{
    if (pluginListWindow != nullptr)
    {
        pluginListWindow->toFront (true);
        return;
    }

    // JUCE's plugin list: scan (Options > Scan for new or updated VST3 plug-ins, where extra folders
    // can be added), see what was found, and see the plugins that failed (shown in red).
    auto list = std::make_unique<juce::PluginListComponent> (pluginManager.formats, pluginManager.known,
                                                             pluginManager.deadMansPedalFile(), &pluginManager.settings, true);
    list->setNumberOfThreadsForScanning (juce::jlimit (1, 4, juce::SystemStats::getNumCpus() / 2));
    list->setSize (900, 560);

    juce::DialogWindow::LaunchOptions o;
    o.content.setOwned (list.release());
    o.dialogTitle = "Plugins (" + juce::String (Config::pluginFormats) + ")  -  Options > Scan to find plugins; failed ones are shown in red";
    o.dialogBackgroundColour = room;
    o.escapeKeyTriggersCloseButton = true;
    o.useNativeTitleBar = true;
    o.resizable = true;
    pluginListWindow = o.launchAsync();
}

void MainComponent::parentHierarchyChanged()
{
    if (auto* w = getTopLevelComponent(); w != nullptr && w != this)
        w->setName (sessions.windowTitle());
}

void MainComponent::showSessionMenu()
{
    // Command items show whatever keys are currently assigned.
    juce::PopupMenu m;
    m.addCommandItem (&commands, newSession);
    m.addCommandItem (&commands, openSession, "Open session...");
    m.addSeparator();
    m.addCommandItem (&commands, saveSession);
    m.addCommandItem (&commands, saveSessionAs, "Save as...");
    m.addSeparator();
    m.addCommandItem (&commands, importAudio, "Import audio...");
    m.addCommandItem (&commands, importTempoMapCmd, "Import tempo map...");
    m.addCommandItem (&commands, clearTempoMapCmd, "Clear tempo map");
    juce::PopupMenu exports;
    exports.addCommandItem (&commands, exportMix, "Bounce Song...");
    exports.addCommandItem (&commands, exportTapeCmd, "Export From Tape...");
    m.addSubMenu ("Export tracks", exports);
    m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (sessionButton));
}

bool MainComponent::keyPressed (const juce::KeyPress& k)
{
    // Every shortcut is a command with keys the user can change (Options > Keyboard shortcuts).
    // Text fields that have the keyboard get their keys first.
    return commands.getKeyMappings()->keyPressed (k, this);
}

void MainComponent::globalFocusChanged (juce::Component* focused)
{
    if (assignedKeysHolder != nullptr)
        assignedKeysHolder->removeKeyListener (&assignedKeysFirst);
    assignedKeysHolder = nullptr;

    if (focused == nullptr || focused == this
        || dynamic_cast<juce::TextEditor*> (focused) != nullptr
        || dynamic_cast<juce::AudioProcessorEditor*> (focused) != nullptr
        || focused->findParentComponentOfClass<juce::AudioProcessorEditor>() != nullptr
        || (keysWindow != nullptr && keysWindow->isParentOf (focused)))
        return;

    assignedKeysHolder = focused;
    focused->addKeyListener (&assignedKeysFirst);
}

bool MainComponent::AssignedKeysFirst::keyPressed (const juce::KeyPress& k, juce::Component*)
{
    if (juce::Component::getCurrentlyModalComponent() != nullptr)
        return false;
    return owner.commands.getKeyMappings()->keyPressed (k, &owner);
}

void MainComponent::getAllCommands (juce::Array<juce::CommandID>& ids)
{
    ids.addArray ({ playStop, play, stop, record, rewind, fastForward, returnToZero,
                    newSession, openSession, saveSession, saveSessionAs, exportMix, exportTapeCmd, importAudio, importTempoMapCmd, clearTempoMapCmd,
                    recordViewCmd, mixViewCmd, fullViewCmd, nextViewCmd, fullScreenCmd,
                    tapeMachineCmd, midiPageCmd, rackCmd, patchBayCmd, talkbackCmd, shuttleWindowCmd });
    for (int t = 0; t < TapeMachine::numTracks; ++t)
        ids.add (armTrack1 + t);
    ids.add (disarmAllCmd);
    ids.addArray ({ jogScrubCmd, storeCmd, setInCmd, setOutCmd, loopCmd, goInCmd, goOutCmd, punchCmd,
                    jogBackCmd, jogForwardCmd, shuttleBackCmd, shuttleForwardCmd });
    for (int m = 0; m < TapeMachine::numMemories; ++m)
        ids.add (memory1 + m);
}

void MainComponent::getCommandInfo (juce::CommandID id, juce::ApplicationCommandInfo& info)
{
    const auto cmd = juce::ModifierKeys::commandModifier;
    // Record arms have no keys until the user gives them some.
    if (id >= armTrack1 && id < armTrack1 + TapeMachine::numTracks)
    {
        const juce::String n (id - armTrack1 + 1);
        info.setInfo ("Arm track " + n, "Record arm for tape track " + n + ": off, tape playback until Record, armed", "Record arm", 0);
        return;
    }
    // The Jog / shuttle box: the same as clicking its keys. Memories 1-6 on the number keys.
    if (id >= memory1 && id < memory1 + TapeMachine::numMemories)
    {
        const juce::String n (id - memory1 + 1);
        info.setInfo ("Memory " + n, "Winds the tape to locate memory " + n + " (after Store: keeps the tape position there)", "Jog / shuttle", 0);
        if (id - memory1 < 6)
            info.addDefaultKeypress ('1' + (id - memory1), 0);   // 1-6; memories 7-99 have no keys until given some
        return;
    }
    switch (id)
    {
        case playStop:      info.setInfo ("Play / stop", "Plays the tape, or stops it if it is playing", "Transport", 0);
                            info.addDefaultKeypress (juce::KeyPress::spaceKey, 0); break;
        case play:          info.setInfo ("Play", "Plays the tape", "Transport", 0); break;
        case stop:          info.setInfo ("Stop", "Stops the tape (a wind brakes to a stop)", "Transport", 0); break;
        case record:        info.setInfo ("Record", "Record enable on / off", "Transport", 0); break;
        case rewind:        info.setInfo ("Rewind", "Winds back to the start (hold the key down for 40x)", "Transport", 0);
                            info.addDefaultKeypress (juce::KeyPress::homeKey, 0); break;
        case fastForward:   info.setInfo ("Fast forward", "Winds on to the end of the recording (hold the key down for 40x)", "Transport", 0);
                            info.addDefaultKeypress (juce::KeyPress::endKey, 0); break;
        case returnToZero:  info.setInfo ("RTZ", "Return to zero: winds the tape back to the start (the RTZ key)", "Jog / shuttle", 0);
                            info.addDefaultKeypress ('0', 0); break;
        case jogScrubCmd:   info.setInfo ("Jog / Scrub", "Swaps the wheel between Jog (silent) and Scrub (you hear the tape)", "Jog / shuttle", 0);
                            info.addDefaultKeypress ('j', 0); break;
        case storeCmd:      info.setInfo ("Store", "Store, then a memory number, keeps the tape position there", "Jog / shuttle", 0);
                            info.addDefaultKeypress ('m', 0); break;
        case setInCmd:      info.setInfo ("Set In", "Sets the In point at the tape position", "Jog / shuttle", 0);
                            info.addDefaultKeypress ('i', 0); break;
        case setOutCmd:     info.setInfo ("Set Out", "Sets the Out point at the tape position", "Jog / shuttle", 0);
                            info.addDefaultKeypress ('o', 0); break;
        case loopCmd:       info.setInfo ("Loop", "Loop between In and Out on / off", "Jog / shuttle", 0);
                            info.addDefaultKeypress ('l', 0); break;
        case goInCmd:       info.setInfo ("Go In", "Winds the tape to the In point", "Jog / shuttle", 0);
                            info.addDefaultKeypress ('i', juce::ModifierKeys::shiftModifier); break;
        case goOutCmd:      info.setInfo ("Go Out", "Winds the tape to the Out point", "Jog / shuttle", 0);
                            info.addDefaultKeypress ('o', juce::ModifierKeys::shiftModifier); break;
        case punchCmd:      info.setInfo ("Punch", "Auto-punch between In and Out on / off", "Jog / shuttle", 0);
                            info.addDefaultKeypress ('p', 0); break;
        case jogBackCmd:    info.setInfo ("Jog back", "Turns the jog wheel back one notch (1/24 s of tape); hold to keep turning", "Jog / shuttle", 0);
                            info.addDefaultKeypress (',', 0); break;
        case jogForwardCmd: info.setInfo ("Jog forward", "Turns the jog wheel forward one notch (1/24 s of tape); hold to keep turning", "Jog / shuttle", 0);
                            info.addDefaultKeypress ('.', 0); break;
        case shuttleBackCmd: info.setInfo ("Shuttle back", "Turns the shuttle ring one step towards rewind (it stays there; Stop ends it)", "Jog / shuttle", 0);
                            info.addDefaultKeypress ('[', 0); break;
        case shuttleForwardCmd: info.setInfo ("Shuttle forward", "Turns the shuttle ring one step towards fast forward (it stays there; Stop ends it)", "Jog / shuttle", 0);
                            info.addDefaultKeypress (']', 0); break;
        case newSession:    info.setInfo ("New session", "Starts a new, empty session", "Session", 0);
                            info.addDefaultKeypress ('n', cmd); break;
        case openSession:   info.setInfo ("Open session", "Opens a saved session", "Session", 0);
                            info.addDefaultKeypress ('o', cmd); break;
        case saveSession:   info.setInfo ("Save now", "Writes everything to disk at once (the session also saves itself as you work)", "Session", 0);
                            info.addDefaultKeypress ('s', cmd); break;
        case saveSessionAs: info.setInfo ("Save as", "Copies the session to a new folder and carries on in the copy", "Session", 0);
                            info.addDefaultKeypress ('s', cmd | juce::ModifierKeys::shiftModifier); break;
        case exportMix:     info.setInfo ("Bounce Song", "Plays the song in real time and records the main mix to a WAV in Bounced Audio (mix as it plays)", "Session", 0);
                            info.addDefaultKeypress ('e', cmd); break;
        case exportTapeCmd: info.setInfo ("Export From Tape", "Writes the chosen tape tracks straight off the tape, one mono WAV each, into Bounced Audio", "Session", 0);
                            info.addDefaultKeypress ('e', cmd | juce::ModifierKeys::shiftModifier); break;
        case importAudio:   info.setInfo ("Import audio", "Imports an audio file onto one tape track (a stereo file onto two)", "Session", 0);
                            info.addDefaultKeypress ('i', cmd); break;
        case importTempoMapCmd: info.setInfo ("Import tempo map", "Reads the tempo and time signature changes from a MIDI file: the click, the grid and the MIDI follow them from bar 1", "Session", 0); break;
        case clearTempoMapCmd:  info.setInfo ("Clear tempo map", "Back to one tempo and time signature (the map's opening ones) for the whole song", "Session", 0);
                                info.setActive (engine.tempo.hasMap()); break;
        case recordViewCmd: info.setInfo ("Record view", "Shows input channels 1-16 and the centre section", "View", 0);
                            info.addDefaultKeypress ('1', cmd); break;
        case mixViewCmd:    info.setInfo ("Mix view", "Shows the centre section and the tape returns", "View", 0);
                            info.addDefaultKeypress ('2', cmd); break;
        case fullViewCmd:   info.setInfo ("Full view", "Shows both banks either side of the centre section", "View", 0);
                            info.addDefaultKeypress ('3', cmd); break;
        case nextViewCmd:   info.setInfo ("Next view", "Cycles Record, Mix, Full, then back to Record", "View", 0);
                            info.addDefaultKeypress (juce::KeyPress::tabKey, cmd); break;
        case fullScreenCmd: info.setInfo ("Full screen", "Full screen with no title bar, or back to a normal window", "View", 0);
                            info.addDefaultKeypress (juce::KeyPress::F11Key, 0); break;
        case shuttleWindowCmd: info.setInfo ("Jog / shuttle window", "Opens the Jog / shuttle window (99 locate memories, MIDI control)", "Windows", 0); break;
        case tapeMachineCmd: info.setInfo ("Tape Machine", "Opens the Tape Machine window (transport, cassette and meters)", "Windows", 0);
                            info.addDefaultKeypress ('t', cmd); break;
        case midiPageCmd:   info.setInfo ("MIDI/WAV page", "Shows the MIDI/WAV page in place of the console, or the console again", "Windows", 0);
                            info.addDefaultKeypress ('m', cmd); break;
        case rackCmd:       info.setInfo ("Rack", "Opens the effects rack", "Windows", 0);
                            info.addDefaultKeypress ('r', cmd); break;
        case patchBayCmd:   info.setInfo ("Patch bay", "Opens the patch bay", "Windows", 0);
                            info.addDefaultKeypress ('p', cmd); break;
        case talkbackCmd:   info.setInfo ("Talkback Settings", "Opens the Talkback Settings window", "Windows", 0);
                            info.addDefaultKeypress ('k', cmd); break;
        case disarmAllCmd:  info.setInfo ("Disarm all tracks", "Takes the record arm off every tape track", "Record arm", 0); break;
        default: break;
    }
}

bool MainComponent::perform (const InvocationInfo& info)
{
    auto& tape = engine.tape;
    if (info.commandID >= armTrack1 && info.commandID < armTrack1 + TapeMachine::numTracks)
    {
        tape.stepArmState (info.commandID - armTrack1);   // grey -> yellow -> red, as the buttons
        return true;
    }
    auto& shuttle = desk.getShuttle();
    if (info.commandID >= memory1 && info.commandID < memory1 + TapeMachine::numMemories)
    {
        shuttle.pressMemory (info.commandID - memory1);
        return true;
    }
    switch (info.commandID)
    {
        case playStop:      if (tape.isPlaying()) tape.stop(); else tape.play(); return true;
        case play:          tape.play(); return true;
        case stop:          tape.stop(); return true;
        case record:        tape.setRecordEnabled (! tape.isRecordEnabled()); return true;
        case rewind:        tape.rewind(); holdWindWhileKeyDown (rewind); return true;
        case fastForward:   tape.fastForward(); holdWindWhileKeyDown (fastForward); return true;
        case returnToZero:  shuttle.press (ShuttlePanel::Key::rtz); return true;
        case jogScrubCmd:   shuttle.press (ShuttlePanel::Key::jogScrub); return true;
        case storeCmd:      shuttle.press (ShuttlePanel::Key::store); return true;
        case setInCmd:      shuttle.press (ShuttlePanel::Key::setIn); return true;
        case setOutCmd:     shuttle.press (ShuttlePanel::Key::setOut); return true;
        case loopCmd:       shuttle.press (ShuttlePanel::Key::loop); return true;
        case goInCmd:       shuttle.press (ShuttlePanel::Key::goIn); return true;
        case goOutCmd:      shuttle.press (ShuttlePanel::Key::goOut); return true;
        case punchCmd:      shuttle.press (ShuttlePanel::Key::punch); return true;
        case jogBackCmd:        shuttle.press (ShuttlePanel::Key::jogBack); return true;
        case jogForwardCmd:     shuttle.press (ShuttlePanel::Key::jogForward); return true;
        case shuttleBackCmd:    shuttle.press (ShuttlePanel::Key::shuttleBack); return true;
        case shuttleForwardCmd: shuttle.press (ShuttlePanel::Key::shuttleForward); return true;
        case newSession:    sessions.newSession(); return true;
        case openSession:   sessions.openSession(); return true;
        case saveSession:   sessions.save(); return true;
        case saveSessionAs: sessions.saveAs(); return true;
        case exportMix:     sessions.bounceSong(); return true;
        case exportTapeCmd: sessions.exportFromTape(); return true;
        case importAudio:   ImportAudioDialog::show (engine, settings); return true;
        case importTempoMapCmd: MidiPage::importTempoMap (engine); return true;
        case clearTempoMapCmd:  MidiPage::clearTempoMap (engine); return true;
        case recordViewCmd: showView (Desk::recordView); return true;
        case mixViewCmd:    showView (Desk::mixView); return true;
        case fullViewCmd:   showView (Desk::fullView); return true;
        case nextViewCmd:   showView ((desk.getView() + 1) % 3); return true;
        case fullScreenCmd: if (onToggleFullScreen) onToggleFullScreen(); return true;
        case shuttleWindowCmd: openShuttleWindow(); return true;
        case tapeMachineCmd: tapeMachineButton.onClick(); return true;
        case midiPageCmd:   midiButton.onClick(); return true;
        case rackCmd:       rackButton.onClick(); return true;
        case patchBayCmd:   patchButton.onClick(); return true;
        case talkbackCmd:   TalkbackSettings::show (engine); return true;
        case disarmAllCmd:  for (int t = 0; t < TapeMachine::numTracks; ++t) tape.setArmState (t, TapeMachine::ArmState::off);
                            return true;
        default:            return false;
    }
}

void MainComponent::showView (int v)
{
    if (midiPage != nullptr && midiPage->isVisible())
        showMidiPage (false);   // a console view brings the console back
    desk.setView ((Desk::View) v);
    viewSwitch.setView (v);
    settings.setValue ("deskView", v);
    if (saveSettings) saveSettings();
}

void MainComponent::openKeyMappings()
{
    if (keysWindow != nullptr)
    {
        keysWindow->toFront (true);
        return;
    }

    // Keys on one tab, MIDI notes and controllers on the other, for the same commands.
    auto* editor = new juce::KeyMappingEditorComponent (*commands.getKeyMappings(), true);
    editor->setColours (juce::Colour (0xff2a2d30), bridgeText);
    auto tabs = std::make_unique<juce::TabbedComponent> (juce::TabbedButtonBar::TabsAtTop);
    tabs->addTab ("Keys", juce::Colour (0xff2a2d30), editor, true);
    tabs->addTab ("MIDI", juce::Colour (0xff2a2d30), new MidiShortcutsEditor (commands, midiShortcuts), true);
    tabs->setSize (620, 520);

    juce::DialogWindow::LaunchOptions o;
    o.content.setOwned (tabs.release());
    o.dialogTitle = "Shortcuts  -  Keys: click + to add a key, click a key to change it.  MIDI: Learn, then press or move it";
    o.dialogBackgroundColour = room;
    o.escapeKeyTriggersCloseButton = true;
    o.useNativeTitleBar = true;
    o.resizable = true;
    keysWindow = o.launchAsync();
}

void MainComponent::setUpMidiControl()
{
    // MIDI shortcuts: any command, from any MIDI input.
    midiShortcuts.fromString (settings.getValue ("midiShortcuts"));
    midiShortcuts.invoke = [this] (int command) { commands.invokeDirectly (command, true); };
    midiShortcuts.onChange = [this]
    {
        settings.setValue ("midiShortcuts", midiShortcuts.toString());
        if (saveSettings) saveSettings();
    };

    // The Jog / shuttle window's MIDI: it plays the console's box (so it works with the window closed too).
    shuttleMidi.fromString (settings.getValue ("shuttleMidi"));
    shuttleMidi.onChange = [this]
    {
        settings.setValue ("shuttleMidi", shuttleMidi.toString());
        if (saveSettings) saveSettings();
    };
    shuttleMidi.act = [this] (ShuttleMidi::Control c, int amount)
    {
        using K = ShuttlePanel::Key;
        auto& box = desk.getShuttle();
        switch (c)
        {
            case ShuttleMidi::jogWheel:    box.jogBy (amount); break;
            case ShuttleMidi::shuttleRing: box.setShuttleStep (amount); break;
            case ShuttleMidi::jog:         box.press (K::jog); break;
            case ShuttleMidi::scrub:       box.press (K::scrub); break;
            case ShuttleMidi::setIn:       box.press (K::setIn); break;
            case ShuttleMidi::setOut:      box.press (K::setOut); break;
            case ShuttleMidi::loop:        box.press (K::loop); break;
            case ShuttleMidi::goIn:        box.press (K::goIn); break;
            case ShuttleMidi::goOut:       box.press (K::goOut); break;
            case ShuttleMidi::punch:       box.press (K::punch); break;
            case ShuttleMidi::store:       box.press (K::store); break;
            case ShuttleMidi::rtz:         box.press (K::rtz); break;
            case ShuttleMidi::pageUp:      box.press (K::pageUp); break;
            case ShuttleMidi::pageDown:    box.press (K::pageDown); break;
            case ShuttleMidi::numControls: break;
            default:                       box.pressSlot ((int) c - (int) ShuttleMidi::slot1); break;
        }
    };

    // Every note, controller and program change from the MIDI inputs comes here first. A Learn takes it alone.
    engine.midi.onHardwareMidi = [this] (const juce::MidiMessage& m, const juce::String& device)
    {
        if (shuttleMidi.getLearning() >= 0)
            return shuttleMidi.handle (m, device);
        if (midiShortcuts.getLearning() >= 0)
            return midiShortcuts.handle (m);
        shuttleMidi.handle (m, device);
        midiShortcuts.handle (m);
        return false;
    };

    desk.getShuttle().onOpenWindow = [this] { openShuttleWindow(); };
}

void MainComponent::openShuttleWindow()
{
    if (shuttleWindow == nullptr)
        shuttleWindow = std::make_unique<ShuttleWindow> (engine.tape, shuttleMidi, settings, [this] { if (saveSettings) saveSettings(); });
    shuttleWindow->show();
}

//==============================================================================
namespace
{
    juce::String sectionKey (Desk::Section s)
    {
        static const char* const names[] = { "input", "centre", "return" };
        return juce::String ("sectionWindow.") + names[(int) s];
    }
}

void MainComponent::showSectionsMenu()
{
    juce::PopupMenu m;
    for (int i = 0; i < Desk::numSections; ++i)
    {
        const auto s = (Desk::Section) i;
        const bool out = sectionWindows[(size_t) i] != nullptr;
        m.addItem (Desk::sectionName (s) + " in its own window", true, out, [this, s, out]
        {
            if (out) putBack (s); else takeOut (s);
        });
    }
    m.addSeparator();
    const bool anyOut = std::any_of (sectionWindows.begin(), sectionWindows.end(), [] (auto& w) { return w != nullptr; });
    m.addItem ("Put everything back", anyOut, false, [this]
    {
        for (int i = 0; i < Desk::numSections; ++i)
            putBack ((Desk::Section) i);
    });
    m.addSeparator();
    const bool unlocked = settings.getBoolValue ("chainUnlocked");
    m.addItem ("Plugins (scan for " + juce::String (Config::pluginFormats) + " plugins)...", [this] { openPluginList(); });
    m.addItem ("Keyboard shortcuts...", [this] { openKeyMappings(); });
    m.addSeparator();
    m.addItem ("Unlock chain order (EQ, gate, compressor per channel)", true, unlocked, [this, unlocked]
    {
        settings.setValue ("chainUnlocked", ! unlocked);
        desk.setChainUnlocked (! unlocked);
        if (saveSettings) saveSettings();
    });
    const bool animated = settings.getBoolValue ("cassetteAnimation", true);
    m.addItem ("Animate the cassette (turn off to save CPU)", true, animated, [this, animated]
    {
        settings.setValue ("cassetteAnimation", ! animated);
        applyCassetteAnimation();
        if (saveSettings) saveSettings();
    });
    const bool fullScreen = isFullScreenMode != nullptr && isFullScreenMode();
    {
        const bool pdc = engine.pdcOn->on();
        const double ms = engine.getPluginLatency() * 1000.0 / juce::jmax (1.0, engine.tape.getSampleRate());
        m.addItem ("Plugin delay compensation" + (pdc && engine.getPluginLatency() > 0 ? " (" + juce::String (ms, 1) + " ms now)" : juce::String()),
                   true, pdc, [this, pdc] { engine.pdcOn->set (pdc ? 0.0f : 1.0f); });
    }
    m.addItem ("Full screen (F11)", true, fullScreen, [this] { if (onToggleFullScreen) onToggleFullScreen(); });
    m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (sectionsButton));
}

void MainComponent::applyCassetteAnimation()
{
    // While the Tape machine window is up, its cassette is the one that moves; the console's stands still.
    const bool animated = settings.getBoolValue ("cassetteAnimation", true);
    const bool windowShown = tapeWindow != nullptr && tapeWindow->isVisible();
    desk.setCassetteAnimated (animated);
    desk.setCassetteFrozen (windowShown);
    if (tapeWindow != nullptr)
        tapeWindow->setCassetteAnimated (animated);
}

void MainComponent::takeOut (Desk::Section s)
{
    auto& w = sectionWindows[(size_t) s];
    if (w != nullptr)
    {
        w->toFront (true);
        return;
    }

    // A strip bank's window gets a copy, so the console's Record / Mix / Full view stays as it is.
    // The centre section can't be copied (it holds the app buttons), so it moves.
    auto keys = [this] (const juce::KeyPress& k) { return keyPressed (k); };
    if (s == Desk::centreSection)
    {
        desk.setDocked (s, false);
        w = std::make_unique<SectionWindow> (s, desk.getSection (s), [this, s] { putBack (s); }, keys);
    }
    else
    {
        w = std::make_unique<SectionWindow> (s, desk.makeBankCopy (s), [this, s] { putBack (s); }, keys);
    }

    // Back where it was last time, if that is still on a screen.
    const auto state = settings.getValue (sectionKey (s) + ".bounds");
    if (state.isNotEmpty())
    {
        const auto before = w->getBounds();
        w->restoreWindowStateFromString (state);
        const auto titleBar = w->getBounds().withHeight (30);
        if (! juce::Desktop::getInstance().getDisplays().getTotalBounds (true).intersects (titleBar))
            w->setBounds (before);
    }
    saveSections();
}

void MainComponent::putBack (Desk::Section s)
{
    auto& w = sectionWindows[(size_t) s];
    if (w == nullptr)
        return;

    settings.setValue (sectionKey (s) + ".bounds", w->getWindowStateAsString());
    desk.setDocked (s, true);   // the centre section leaves the window and returns to the console (a bank never left)
    w->setVisible (false);

    // This may be running inside the window's own button or close-button callback, so delete it afterwards.
    juce::MessageManager::callAsync ([old = std::shared_ptr<SectionWindow> (w.release())] {});
    saveSections();
    grabKeyboardFocus();
}

void MainComponent::openStripWindow (Desk::Section bank, int strip)
{
    const int key = (int) bank * 100 + strip;
    if (auto it = stripWindows.find (key); it != stripWindows.end())
    {
        it->second->setMinimised (false);
        it->second->toFront (true);
        return;
    }

    auto& strips = bank == Desk::inputSection ? engine.inputStrips : engine.returnStrips;
    auto window = std::make_unique<ChannelStripWindow> (stripWindowTitle (bank, strip), *strips[strip], desk.getBank (bank), strip,
                                                        [this] (const juce::KeyPress& k) { return keyPressed (k); });
    auto* w = window.get();
    w->setCallbacks ([this, w] { closeStripWindow (stripWindowKey (w)); },
                     [this, w] (int delta) { stepStripWindow (w, delta); });
    stripWindows[key] = std::move (window);
}

juce::String MainComponent::stripWindowTitle (Desk::Section bank, int strip) const
{
    return juce::String ("Oxide-3216  -  ") + (bank == Desk::inputSection ? "Input " : "Return ") + juce::String (strip + 1);
}

int MainComponent::stripWindowKey (const ChannelStripWindow* w) const
{
    for (auto& [key, window] : stripWindows)
        if (window.get() == w)
            return key;
    return -1;
}

void MainComponent::closeStripWindow (int key)
{
    // May be called from the window's own close button, so delete it afterwards.
    if (auto it = stripWindows.find (key); it != stripWindows.end())
    {
        it->second->setVisible (false);
        juce::MessageManager::callAsync ([old = std::shared_ptr<ChannelStripWindow> (it->second.release())] {});
        stripWindows.erase (it);
    }
}

void MainComponent::stepStripWindow (ChannelStripWindow* w, int delta)
{
    // The previous / next channel in the same bank, wrapping round (16 -> 1, 1 -> 16).
    const int key = stripWindowKey (w);
    if (key < 0)
        return;
    const auto bank = (Desk::Section) (key / 100);
    auto& strips = bank == Desk::inputSection ? engine.inputStrips : engine.returnStrips;
    const int n = strips.size();
    const int strip = ((key % 100 + delta) % n + n) % n;
    const int newKey = (int) bank * 100 + strip;

    closeStripWindow (newKey);   // that channel was open in a window of its own: this one takes over
    auto it = stripWindows.find (key);
    auto window = std::move (it->second);
    stripWindows.erase (it);
    window->showStrip (stripWindowTitle (bank, strip), *strips[strip], desk.getBank (bank), strip);
    stripWindows[newKey] = std::move (window);
}

void MainComponent::restoreSections()
{
    for (int i = 0; i < Desk::numSections; ++i)
        if (settings.getBoolValue (sectionKey ((Desk::Section) i) + ".out"))
            takeOut ((Desk::Section) i);
}

void MainComponent::saveSections()
{
    for (int i = 0; i < Desk::numSections; ++i)
    {
        const auto key = sectionKey ((Desk::Section) i);
        if (auto& w = sectionWindows[(size_t) i])
            settings.setValue (key + ".bounds", w->getWindowStateAsString());
        settings.setValue (key + ".out", sectionWindows[(size_t) i] != nullptr);
    }
    if (saveSettings)
        saveSettings();
}

//==============================================================================
namespace
{
    bool anyKeyDownFor (juce::KeyPressMappingSet& keys, juce::CommandID command)
    {
        for (auto& k : keys.getKeyPressesAssignedToCommand (command))
            if (juce::KeyPress::isKeyCurrentlyDown (k.getKeyCode()))
                return true;
        return false;
    }
}

void MainComponent::holdWindWhileKeyDown (juce::CommandID command)
{
    if (! anyKeyDownFor (*commands.getKeyMappings(), command))
        return;   // from a menu or MIDI: an ordinary wind
    heldWindCommand = command;
    engine.tape.setWindHeld (true);
    windKeyWatch.startTimerHz (30);
}

void MainComponent::checkWindKey()
{
    if (anyKeyDownFor (*commands.getKeyMappings(), heldWindCommand))
        return;
    windKeyWatch.stopTimer();
    engine.tape.setWindHeld (false);   // let go: back to 20x, still winding
}
