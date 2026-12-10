#pragma once

#include <optional>
#include <vector>
#include "AudioEngine.h"

/** A whole patch, to recall later: every cable, every interface input wired into the bay, and which interface outs
    carry only their cables (AudioEngine::setDirectOut). Cables from MIDI instruments are not part of it: the MIDI
    page routes those, and they stay where they are on a recall. Message thread only. */
struct PatchPreset
{
    using Patch = AudioEngine::Patch;

    juce::String name;
    std::array<PatchMask, Patch::numDestinations> cables {};
    std::array<int, Patch::numDestinations> wires;      // interface input into each destination, -1 = none
    std::uint32_t directOuts = 0;                        // bit k = interface out k carries only what is patched into it
    /** The main outputs' cables: the interface out each side goes to (-1 = pulled). Or: not this preset's business
        (they stay), or connected, wherever that is (outs 1 and 2 if they weren't), or just not pulled (the tape has
        the outputs, and the mains come back on one whose cable is pulled). */
    static constexpr int mainsStay = -2, mainsConnected = -3, mainsHeldOff = -4;
    std::array<int, 2> mains { mainsStay, mainsStay };
    /** An interface out that already has a job in Audio device (monitor, aux or sub out, or the main outs moved there)
        keeps it: this preset's cable into it is left out. */
    bool avoidsMappedOuts = false;
    bool keepsTalkback = false;                          // the built-in ones leave the talkback jacks alone

    PatchPreset() { wires.fill (-1); }

    /** The patch as it is now. An input a MIDI instrument is routed into counts as what it held before. */
    static PatchPreset capture (const AudioEngine&);
    void recall (AudioEngine&) const;
    /** True while the console is patched like this. */
    bool matches (const AudioEngine&) const;

    /** The cables it plugs into a destination on this console. */
    PatchMask cablesFor (const AudioEngine&, int destination) const;

    juce::var toVar() const;
    static std::optional<PatchPreset> fromVar (const juce::var&);

    /** 1 to 1, Straight To Tape, External Mix, Just Tape. */
    static const std::vector<PatchPreset>& builtIn();

    static juce::var listToVar (const std::vector<PatchPreset>&);
    static std::vector<PatchPreset> listFromVar (const juce::var&);
    /** `wanted`, with a number after it if a built-in preset or one in the list (apart from `except`) has that name. */
    static juce::String uniqueName (const std::vector<PatchPreset>&, const juce::String& wanted, int except = -1);
};
