#include "PatchPresets.h"

namespace
{
    using Patch = AudioEngine::Patch;

    const PatchMask instrumentCables = ~PatchMask::firstBits (Patch::instrumentOut) & PatchMask::firstBits (Patch::clickOut);

    bool isTalkback (int d) { return d == Patch::talkbackIn || d == Patch::tbLimiterIn || d == Patch::tbSend; }
    juce::uint32 directBit (int k) { return juce::uint32 (1) << k; }
}

PatchPreset PatchPreset::capture (const AudioEngine& e)
{
    PatchPreset p;
    for (int d = 0; d < Patch::numDestinations; ++d)
    {
        const auto now = e.getPatch (d);
        p.cables[(size_t) d] = now & ~instrumentCables;
        p.wires[(size_t) d] = e.getInterfaceInput (d);
        if (const int slot = e.instrumentRoutedInto (d); slot >= 0 && (now & instrumentCables).any())
            for (auto& r : e.midi.restoreList (slot))
                if (r.destination == d)
                {
                    p.cables[(size_t) d] |= r.mask & ~instrumentCables;
                    if (p.wires[(size_t) d] < 0)
                        p.wires[(size_t) d] = r.interfaceInput;
                }
    }
    for (int k = 0; k < Patch::numInterfaceOuts; ++k)
        if (e.isDirectOut (k))
            p.directOuts |= directBit (k);
    for (int side = 0; side < 2; ++side)
        p.mains[(size_t) side] = e.isMainPulled (side) ? -1 : e.getMainOutput (side);
    return p;
}

PatchMask PatchPreset::cablesFor (const AudioEngine& e, int d) const
{
    if (const int k = d - Patch::interfaceOut; avoidsMappedOuts && k >= 0)
    {
        bool taken = false;
        for (int side = 0; side < 2; ++side)
        {
            taken = taken || e.getMainCable (side) == k || e.getMonitorOutput (side) == k;
            for (int s = 0; s < Config::numSubs; ++s)
                taken = taken || e.getSubOutput (s, side) == k;
        }
        for (int a = 0; a < Config::numAux; ++a)
            taken = taken || e.getAuxOutput (a) == k;
        if (taken)
            return {};
    }
    return cables[(size_t) d];
}

void PatchPreset::recall (AudioEngine& e) const
{
    // The main outputs first: which cables fit depends on them.
    for (int side = 0; side < 2; ++side)
    {
        const int to = mains[(size_t) side];
        if (to >= 0)
            e.setMainOutput (side, to);
        else if (to == -1 || to == mainsHeldOff)
            e.setMainPulled (side, to == -1);
    }
    if (mains[0] == mainsConnected)
        e.connectMains();
    for (int d = 0; d < Patch::numDestinations; ++d)
    {
        if (keepsTalkback && isTalkback (d))
            continue;
        const auto fromInstruments = e.getPatch (d) & instrumentCables;
        const auto mine = cablesFor (e, d);
        bool routed = false;
        for (int slot = 0; slot < MidiEngine::maxTracks; ++slot)
            for (auto& r : e.midi.restoreList (slot))
                if (r.destination == d)
                {
                    // What comes back when the instrument is routed elsewhere is this patch, not the one before it.
                    r.mask = mine;
                    r.interfaceInput = wires[(size_t) d];
                    routed = fromInstruments.any();
                }
        e.setPatch (d, routed ? fromInstruments : mine | fromInstruments);
        e.setInterfaceInput (d, routed ? -1 : wires[(size_t) d]);
    }
    for (int k = 0; k < Patch::numInterfaceOuts; ++k)   // after the cables: an empty jack can't be direct
        e.setDirectOut (k, (directOuts & directBit (k)) != 0);
}

bool PatchPreset::matches (const AudioEngine& e) const
{
    const auto now = capture (e);
    for (int d = 0; d < Patch::numDestinations; ++d)
        if (! (keepsTalkback && isTalkback (d))
            && (now.cables[(size_t) d] != cablesFor (e, d) || now.wires[(size_t) d] != wires[(size_t) d]))
            return false;
    for (size_t side = 0; side < 2; ++side)
        if (mains[side] == mainsConnected ? now.mains[side] < 0 : mains[side] >= -1 && now.mains[side] != mains[side])
            return false;
    return now.directOuts == directOuts;
}

//==============================================================================
const std::vector<PatchPreset>& PatchPreset::builtIn()
{
    static const auto presets = []
    {
        const auto make = [] (const char* name, bool inputsToTape, bool tapeToOutputs)
        {
            PatchPreset p;
            p.name = name;
            p.keepsTalkback = true;
            // Straight to tape, a real console does the mixing: the mains go nowhere.
            const int m = tapeToOutputs ? mainsHeldOff : inputsToTape ? -1 : mainsConnected;
            p.mains = { m, m };
            for (int i = 0; i < 16; ++i)
            {
                p.wires[(size_t) ((inputsToTape ? Patch::tapeIn : Patch::channelIn) + i)] = i;
                if (tapeToOutputs)
                {
                    p.cables[(size_t) (Patch::interfaceOut + i)] = PatchMask::bit (Patch::tapeOut + i);
                    p.directOuts |= directBit (i);
                }
            }
            return p;
        };
        auto oneToOne = make ("1 to 1", false, false);
        oneToOne.avoidsMappedOuts = true;
        for (int a = 0; a < Config::numAux; ++a)   // the mains have 1 and 2, the auxes the outputs after them
            oneToOne.cables[(size_t) (Patch::interfaceOut + 2 + a)] = PatchMask::bit (Patch::auxOut + a);
        return std::vector<PatchPreset> { oneToOne, make ("Straight To Tape", true, false),
                                          make ("External Mix", false, true), make ("Just Tape", true, true) };
    }();
    return presets;
}

//==============================================================================
juce::var PatchPreset::toVar() const
{
    juce::Array<juce::var> cableList, wireList, directList;
    for (int d = 0; d < Patch::numDestinations; ++d)
    {
        for (int s = 0; s < Patch::numSources; ++s)
            if (cables[(size_t) d].test (s))
                cableList.add (juce::Array<juce::var> { s, d });
        if (wires[(size_t) d] >= 0)
            wireList.add (juce::Array<juce::var> { wires[(size_t) d], d });
    }
    for (int k = 0; k < Patch::numInterfaceOuts; ++k)
        if ((directOuts & directBit (k)) != 0)
            directList.add (k);

    auto* o = new juce::DynamicObject();
    const juce::var result (o);
    o->setProperty ("name", name);
    o->setProperty ("cables", cableList);
    o->setProperty ("wires", wireList);
    o->setProperty ("directOuts", directList);
    if (mains[0] >= -1 && mains[1] >= -1)
        o->setProperty ("mains", juce::Array<juce::var> { mains[0], mains[1] });
    return result;
}

std::optional<PatchPreset> PatchPreset::fromVar (const juce::var& v)
{
    PatchPreset p;
    p.name = v["name"].toString();
    if (p.name.isEmpty())
        return {};
    if (auto* list = v["cables"].getArray())
        for (auto& c : *list)
            if (c.size() == 2 && juce::isPositiveAndBelow ((int) c[0], Patch::numSources) && ! instrumentCables.test ((int) c[0])
                && juce::isPositiveAndBelow ((int) c[1], Patch::numDestinations))
                p.cables[(size_t) (int) c[1]] |= PatchMask::bit ((int) c[0]);
    if (auto* list = v["wires"].getArray())
        for (auto& w : *list)
            if (w.size() == 2 && juce::isPositiveAndBelow ((int) w[0], AudioEngine::maxDeviceChannels) && juce::isPositiveAndBelow ((int) w[1], Patch::numDestinations))
                p.wires[(size_t) (int) w[1]] = (int) w[0];
    if (auto* list = v["directOuts"].getArray())
        for (auto& k : *list)
            if (juce::isPositiveAndBelow ((int) k, Patch::numInterfaceOuts))
                p.directOuts |= directBit ((int) k);
    if (auto* list = v["mains"].getArray(); list != nullptr && list->size() == 2)
        for (int side = 0; side < 2; ++side)
            p.mains[(size_t) side] = juce::jlimit (-1, AudioEngine::maxDeviceChannels - 1, (int) list->getReference (side));
    return p;
}

juce::var PatchPreset::listToVar (const std::vector<PatchPreset>& list)
{
    juce::Array<juce::var> a;
    for (auto& p : list)
        a.add (p.toVar());
    return a;
}

std::vector<PatchPreset> PatchPreset::listFromVar (const juce::var& v)
{
    std::vector<PatchPreset> list;
    if (auto* a = v.getArray())
        for (auto& item : *a)
            if (auto p = fromVar (item))
                list.push_back (*p);
    return list;
}

juce::String PatchPreset::uniqueName (const std::vector<PatchPreset>& list, const juce::String& wanted, int except)
{
    const auto taken = [&] (const juce::String& n)
    {
        for (auto& p : builtIn())
            if (p.name.equalsIgnoreCase (n))
                return true;
        for (int i = 0; i < (int) list.size(); ++i)
            if (i != except && list[(size_t) i].name.equalsIgnoreCase (n))
                return true;
        return false;
    };
    const auto base = wanted.trim().isEmpty() ? juce::String ("Patch") : wanted.trim();
    auto name = base;
    for (int n = 2; taken (name); ++n)
        name = base + " " + juce::String (n);
    return name;
}
