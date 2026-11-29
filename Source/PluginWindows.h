#pragma once

#include <juce_audio_processors/juce_audio_processors.h>

/** The plugins' own editor windows: one per plugin, closed before the plugin is deleted.
    Each is a normal top-level window, so Windows' display scaling applies to the plugin as usual
    (JUCE passes the monitor's scale factor to VST3 editors and updates it when the window moves).
    While Oxide-3216 is the active app the windows stay on top of the desk, so clicking the console
    doesn't bury them; when another app comes to the front they drop behind it instead of floating
    over everything. */
class PluginWindows : private juce::Timer
{
public:
    ~PluginWindows() override { closeAll(); }

    void open (juce::AudioProcessor&, const juce::String& title);
    void close (juce::AudioProcessor*);
    void closeAll() { windows.clear(); stopTimer(); }

    /** A key the plugin in a window did not use (it hands those back): true if the app took it. So Oxide's shortcuts
        work over a plugin, and the plugin's own commands still come first. */
    std::function<bool (const juce::KeyPress&)> onUnusedKey;

private:
    class Window : public juce::DocumentWindow
    {
    public:
        Window (PluginWindows&, juce::AudioProcessor&, const juce::String& title);
        ~Window() override;
        void closeButtonPressed() override { owner.close (&processor); }
        bool keyPressed (const juce::KeyPress& k) override { return owner.onUnusedKey != nullptr && owner.onUnusedKey (k); }

        PluginWindows& owner;
        juce::AudioProcessor& processor;
    };

    void timerCallback() override;
    void setOnTop (bool onTop);

    juce::OwnedArray<Window> windows;
    bool onTop = true;
};
