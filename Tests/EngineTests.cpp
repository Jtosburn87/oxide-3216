// Engine tests: run synthetic audio through AudioEngine without an audio device.
// Usage: EngineTests            run the tests
//        EngineTests --devices  also list the audio drivers and devices on this PC

#include <juce_audio_utils/juce_audio_utils.h>
#include "AudioEngine.h"
#include "PatchPresets.h"
#include "PluginManager.h"
#include "Session.h"
#include "TapeFiles.h"
#include "AudioImport.h"
#include "MidiControl.h"
#include "RemoteServer.h"
#include <cstdio>
#include <deque>
#include <vector>

// The benchmark can run at audio-thread priority. (Declared here: windows.h would break near().)
#if JUCE_WINDOWS
extern "C" __declspec (dllimport) void* __stdcall GetCurrentThread();
extern "C" __declspec (dllimport) int __stdcall SetThreadPriority (void*, int);
constexpr int THREAD_PRIORITY_TIME_CRITICAL = 15;
#endif

namespace
{
    int failures = 0;

    void check (bool ok, const char* what)
    {
        std::printf ("  [%s] %s\n", ok ? "ok" : "FAIL", what);
        if (! ok)
            ++failures;
    }

    bool near (float a, float b, float tol = 1.0e-4f) { return std::abs (a - b) <= tol; }

    juce::BigInteger channels (std::initializer_list<int> list)
    {
        juce::BigInteger b;
        for (int c : list)
            b.setBit (c);
        return b;
    }

    struct Buffers
    {
        Buffers (int numIn, int numOut, int numSamples)
            : in ((size_t) numIn, std::vector<float> ((size_t) numSamples, 0.0f)),
              out ((size_t) numOut, std::vector<float> ((size_t) numSamples, 1.0f)),   // garbage that must be overwritten
              n (numSamples)
        {
            for (auto& v : in)  inPtrs.push_back (v.data());
            for (auto& v : out) outPtrs.push_back (v.data());
        }

        void run (AudioEngine& e)
        {
            e.audioDeviceIOCallbackWithContext (inPtrs.data(), (int) inPtrs.size(), outPtrs.data(), (int) outPtrs.size(), n, {});
        }

        std::vector<std::vector<float>> in, out;
        std::vector<const float*> inPtrs;
        std::vector<float*> outPtrs;
        int n;
    };

    /** The engine with its input faders at unity: they default to fully down, and the tests were written
        around signals passing straight through. */
    struct TestEngine : AudioEngine
    {
        TestEngine()
        {
            for (auto* s : inputStrips)
                s->controls.fader->set (80.0f);
            for (auto* bank : { &inputStrips, &returnStrips })
                for (auto* s : *bank)
                    s->controls.gateIn->set (1.0f);   // gates default to out; the gate tests need them in
            preampColour->set (0.0f);   // clean preamps, so levels are exact (testPreampColour covers the colour)
        }
    };

    constexpr float pan = 0.70710678f;

    /** Run enough blocks for the 5 ms control smoothing to settle completely. */
    void settle (AudioEngine& e, struct Buffers& b) { for (int i = 0; i < 40; ++i) b.run (e); }

    /** Fader position for a gain in dB (inverse of the fader law). */
    float faderFor (float db) { return 80.0f + db / 0.75f; }

    void mapOnly (AudioEngine& e, int consoleChannel, int deviceInput)
    {
        for (int c = 0; c < AudioEngine::numConsoleInputs; ++c)
            e.setInputSource (c, -1);
        e.setInputSource (consoleChannel, deviceInput);
    }

    //==========================================================================
    void testPassThrough()
    {
        std::puts ("Pass-through: input 1 -> strip 1 -> main L/R");
        TestEngine e;
        e.prepare (48000.0, channels ({ 0, 1, 2, 3 }), channels ({ 0, 1 }));
        Buffers b (4, 2, 256);
        std::fill (b.in[0].begin(), b.in[0].end(), 0.5f);
        b.run (e);
        check (near (b.out[0][0], 0.5f * pan) && near (b.out[0][255], 0.5f * pan), "left = 0.5 at -3 dB pan");
        check (near (b.out[1][100], 0.5f * pan), "right = 0.5 at -3 dB pan");
        check (near (e.takeInputPeak (0), 0.5f), "strip 1 meter reads 0.5");
        check (near (e.takeInputPeak (1), 0.0f), "strip 2 meter reads 0");
        check (near (e.takeInputPeak (0), 0.0f), "meter resets after reading");
        check (near (e.takeMainPeak (0), 0.5f * pan), "main L meter");
    }

    void testInputMappingWithInactiveChannels()
    {
        std::puts ("Input mapping when only some interface inputs are active");
        TestEngine e;
        // Device inputs 0, 2 and 5 are active, so the callback receives them packed as slots 0, 1, 2.
        e.prepare (48000.0, channels ({ 0, 2, 5 }), channels ({ 0, 1 }));
        mapOnly (e, 3, 5);   // console channel 4 <- device input 6

        Buffers b (3, 2, 64);
        std::fill (b.in[2].begin(), b.in[2].end(), 0.25f);   // slot 2 = device input 5
        std::fill (b.in[0].begin(), b.in[0].end(), 0.9f);    // device input 0 is not routed anywhere
        b.run (e);
        check (near (b.out[0][10], 0.25f * pan), "only the routed input reaches main");
        check (near (e.takeInputPeak (3), 0.25f), "strip 4 meter");

        e.setInputSource (3, 1);   // device input 1 is inactive
        b.run (e);
        check (near (b.out[0][10], 0.0f), "inactive input gives silence");
    }

    void testOutputMapping()
    {
        std::puts ("Main outputs on interface outputs 3/4");
        TestEngine e;
        e.prepare (44100.0, channels ({ 0 }), channels ({ 0, 1, 2, 3 }));
        e.setMainOutput (0, 2);
        e.setMainOutput (1, 3);
        Buffers b (1, 4, 128);
        std::fill (b.in[0].begin(), b.in[0].end(), 1.0f);
        b.run (e);
        check (near (b.out[0][5], 0.0f) && near (b.out[1][5], 0.0f), "outputs 1/2 are cleared");
        check (near (b.out[2][5], pan) && near (b.out[3][5], pan), "outputs 3/4 carry main");

        e.setMainOutput (1, -1);
        b.run (e);
        check (near (b.out[3][5], 0.0f), "unassigned right output is silent");
        check (e.takeMainPeak (1) > 0.7f, "main R meter still works when unassigned");
    }

    void testMainFaderToneAndLargeBlocks()
    {
        std::puts ("Main fader, test tone, blocks larger than the internal chunk");
        TestEngine e;
        e.mainFader->set (faderFor (-6.0206f));
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        Buffers b (1, 2, 2048);
        std::fill (b.in[0].begin(), b.in[0].end(), 1.0f);
        b.run (e);
        check (near (b.out[0][0], 0.5f * pan) && near (b.out[0][2047], 0.5f * pan), "main fader -6 dB across a 2048-sample block");

        // The test oscillator, patched into return strip 1 (centre pan: -3 dB per side).
        std::fill (b.in[0].begin(), b.in[0].end(), 0.0f);
        e.mainFader->set (80.0f);
        e.oscFreq->set (440.0f);
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        e.setPatch (AudioEngine::Patch::returnIn, std::uint64_t (1) << AudioEngine::Patch::oscillator);
        for (int i = 0; i < 4; ++i)
            b.run (e);
        e.takeMainPeak (0);
        b.run (e);
        check (near (e.takeMainPeak (0), 0.125893f * pan, 2.0e-3f), "oscillator sine peaks at -18 dBFS (default level)");

        int crossings = 0;   // 440 Hz over 2048 samples at 48 kHz: about 18.8 cycles
        for (size_t i = 1; i < b.out[0].size(); ++i)
            if (b.out[0][i - 1] < 0.0f && b.out[0][i] >= 0.0f)
                ++crossings;
        check (crossings >= 18 && crossings <= 19, "oscillator at 440 Hz");
    }

    void testStripLink()
    {
        std::puts ("Linked channels: any two in a bank, everything follows, pan mirrors");
        AudioEngine e;
        auto& a = *e.inputStrips[2];   // channels 3 and 7
        auto& b = *e.inputStrips[6];

        a.controls.trim->set (6.0f);
        a.controls.pan->set (-0.6f);
        a.eq.gain[FourBandEq::HF]->set (3.0f);
        b.controls.trim->set (-4.0f);
        b.controls.fader->set (30.0f);
        check (b.controls.trim->get() == -4.0f, "unlinked strips are independent");

        e.inputLinks.link (6, 2);   // clicked 7 first: the lower channel's settings still win
        check (e.inputLinks.partner (2) == 6 && e.inputLinks.partner (6) == 2, "channels 3 and 7 are partners");
        check (b.controls.trim->get() == 6.0f && b.eq.gain[FourBandEq::HF]->get() == 3.0f && b.controls.fader->get() == a.controls.fader->get(),
               "linking copies channel 3's settings onto channel 7");
        check (near (b.controls.pan->get(), 0.6f), "linking mirrors the pan");

        b.controls.fader->set (65.0f);
        a.comp.fet.ratio->set (2.0f);
        a.controls.mute->set (1.0f);
        a.controls.sub[1]->set (1.0f);
        b.controls.auxLevel[4]->set (0.4f);
        check (a.controls.fader->get() == 65.0f && b.comp.fet.ratio->get() == 2.0f && b.controls.mute->on() && b.controls.sub[1]->on()
                   && a.controls.auxLevel[4]->get() == 0.4f, "either strip moves both (fader, compressor, mute, assigns, sends)");

        b.controls.pan->set (-0.25f);
        check (near (a.controls.pan->get(), 0.25f), "pan turns the other way");
        a.controls.pan->set (-1.0f);
        check (near (b.controls.pan->get(), 1.0f), "hard left on one is hard right on the other");

        check (e.inputStrips[3]->controls.fader->get() == 0.0f && e.inputStrips[4]->controls.fader->get() == 0.0f, "other strips untouched");

        // Linking one of them elsewhere breaks the old pair.
        e.inputLinks.link (6, 9);
        check (e.inputLinks.partner (2) < 0 && e.inputLinks.partner (6) == 9 && e.inputLinks.partner (9) == 6, "a channel has one partner: 7 leaves 3 for 10");
        a.controls.fader->set (20.0f);
        check (b.controls.fader->get() == 65.0f, "the old partner no longer follows");
        check (e.inputStrips[9]->controls.fader->get() == 65.0f, "linking 7 with 10 copies 7 onto 10 (the lower one)");

        e.inputLinks.unlink (9);
        b.controls.trim->set (0.0f);
        check (e.inputLinks.partner (6) < 0 && e.inputStrips[9]->controls.trim->get() == 6.0f, "unlinking makes them independent again");

        // Return strips link too, and a stereo import links its returns hard left / right.
        e.returnLinks.link (0, 1);
        e.returnStrips[0]->controls.fader->set (50.0f);
        check (e.returnStrips[1]->controls.fader->get() == 50.0f, "return strips 1 and 2 link");
        e.linkStereoReturns (11, 4);   // left on tape 12, right on tape 5
        check (e.returnLinks.partner (4) == 11 && e.returnStrips[11]->controls.pan->get() == -1.0f && e.returnStrips[4]->controls.pan->get() == 1.0f,
               "a stereo import onto tracks 12 (L) + 5 (R) links those returns, panned hard left and right");

        // Sessions: links saved and restored as pairs; older sessions' neighbour switches load as the same links.
        const auto folder = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("Oxide3216TestLinks");
        folder.deleteRecursively();
        check (Session::save (e, folder).ok, "session with links saved");
        AudioEngine back;
        check (Session::load (back, nullptr, folder).ok, "loaded");
        check (back.inputLinks.partner (2) < 0 && back.returnLinks.partner (0) == 1 && back.returnLinks.partner (11) == 4
                   && back.returnStrips[4]->controls.pan->get() == 1.0f && back.returnStrips[11]->controls.pan->get() == -1.0f,
               "links and their pans come back as saved");
        auto json = juce::JSON::parse (folder.getChildFile (Session::fileName));
        json.getDynamicObject()->removeProperty ("stripLinks");
        json["controls"].getDynamicObject()->setProperty ("link." + back.inputStrips[4]->idPrefix, 1.0);
        folder.getChildFile (Session::fileName).replaceWithText (juce::JSON::toString (json));
        AudioEngine old;
        check (Session::load (old, nullptr, folder).ok && old.inputLinks.partner (4) == 5 && old.returnLinks.partner (0) < 0,
               "an older session's link switch for 5+6 loads as that link");
        folder.deleteRecursively();
    }

    void testOscillator()
    {
        std::puts ("Test oscillator: sine sweep, white and pink noise, patching");
        const auto rmsOf = [] (int type, float freq)
        {
            Dsp::Oscillator o;
            o.prepare (48000.0, freq);
            std::vector<float> buf (96000);
            o.process (buf.data(), (int) buf.size(), type, freq, 1.0f);
            double sum = 0.0;
            for (size_t i = 24000; i < buf.size(); ++i)
                sum += (double) buf[i] * buf[i];
            return (float) std::sqrt (sum / (double) (buf.size() - 24000));
        };
        const float sine = rmsOf (Dsp::Oscillator::sine, 1000.0f), white = rmsOf (Dsp::Oscillator::white, 1000.0f), pink = rmsOf (Dsp::Oscillator::pink, 1000.0f);
        std::printf ("      RMS at 0 dBFS: sine %.3f, white %.3f, pink %.3f\n", sine, white, pink);
        check (near (sine, pan, 0.002f) && near (white, pan, 0.02f) && near (pink, pan, 0.07f), "sine, white and pink read the same RMS");

        // Sweeping the knob glides the frequency without a jump in phase.
        Dsp::Oscillator o;
        o.prepare (48000.0, 100.0f);
        std::vector<float> buf (48000);
        o.process (buf.data(), 24000, Dsp::Oscillator::sine, 100.0f, 1.0f);
        o.process (buf.data() + 24000, 24000, Dsp::Oscillator::sine, 5000.0f, 1.0f);
        float maxStep = 0.0f;
        for (size_t i = 1; i < buf.size(); ++i)
            maxStep = juce::jmax (maxStep, std::abs (buf[i] - buf[i - 1]));
        int crossings = 0;
        for (size_t i = 36001; i < buf.size(); ++i)
            crossings += buf[i - 1] < 0.0f && buf[i] >= 0.0f ? 1 : 0;
        check (crossings >= 1249 && crossings <= 1251, "sweeps to 5 kHz (1250 cycles in the last quarter second)");
        check (maxStep < 0.7f, "no clicks while sweeping (largest step is the 5 kHz slope)");

        // In the console: one oscillator feeding a tape in and a channel strip in at once; silent for export.
        TestEngine e;
        e.oscType->set ((float) Dsp::Oscillator::pink);
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        e.setPatch (AudioEngine::Patch::channelIn + 1, std::uint64_t (1) << AudioEngine::Patch::oscillator);
        e.setPatch (AudioEngine::Patch::tapeIn + 2, std::uint64_t (1) << AudioEngine::Patch::oscillator);
        e.tape.arm[2]->set (1.0f);
        Buffers b (1, 2, 512);
        for (int i = 0; i < 10; ++i)
            b.run (e);
        e.takeInputPeak (1);
        b.run (e);
        check (e.takeInputPeak (1) > 0.03f, "pink noise reaches channel strip 2");
        check (e.takeInputPeak (0) == 0.0f, "nothing on channel strip 1");
        e.oscillatorMuted = true;
        for (int i = 0; i < 10; ++i)
            b.run (e);
        e.takeInputPeak (1);
        b.run (e);
        check (e.takeInputPeak (1) < 1.0e-4f, "muted for export");
    }

    void testStripControls()
    {
        std::puts ("Strip controls: phase, gain, trim, pan, mute, solo to the monitor outs, main assign");
        {
            AudioEngine fresh;
            check (fresh.inputStrips[0]->controls.fader->get() == 0.0f && fresh.inputStrips[15]->controls.fader->get() == 0.0f
                       && fresh.returnStrips[0]->controls.fader->get() == 80.0f,
                   "input faders start fully down, return faders at unity");
            fresh.inputStrips[3]->controls.fader->set (60.0f);
            fresh.inputStrips[3]->controls.fader->reset();
            check (fresh.inputStrips[3]->controls.fader->get() == 0.0f, "an input fader resets to fully down");
        }
        TestEngine e;
        auto& s1 = e.inputStrips[0]->controls;
        auto& s2 = e.inputStrips[1]->controls;
        s1.gain->set (6.0206f);
        s1.pan->set (-1.0f);
        e.prepare (48000.0, channels ({ 0, 1 }), channels ({ 0, 1, 2, 3 }));
        mapOnly (e, 0, 0);
        Buffers b (2, 4, 512);
        std::fill (b.in[0].begin(), b.in[0].end(), 0.25f);
        b.run (e);
        check (near (b.out[0][300], 0.5f) && near (b.out[1][300], 0.0f), "gain +6 dB, pan hard left");

        s1.trim->set (-6.0206f);
        settle (e, b);
        check (near (b.out[0][300], 0.25f), "trim -6 dB after the preamp");
        s1.phase->set (1.0f);
        settle (e, b);
        check (near (b.out[0][300], -0.25f), "phase flips the polarity");
        s1.phase->set (0.0f);
        s1.trim->set (0.0f);
        settle (e, b);

        // The gain / trim link (on by default) turns the trim the opposite way, by hand only.
        auto& s6 = *e.inputStrips[5];
        check (s6.controls.gainLink->on(), "gain and trim start linked");
        s6.turnGain (12.0f);
        check (s6.controls.gain->get() == 12.0f && s6.controls.trim->get() == -12.0f, "linked: gain up 12 dB turns the trim down 12 dB");
        s6.controls.trim->set (-8.0f);
        s6.turnGain (2.0f);
        check (s6.controls.trim->get() == 2.0f, "linked: the trim keeps its own offset (-8 - (2 - 12) = +2)");
        s6.controls.gainLink->set (0.0f);
        s6.turnGain (20.0f);
        check (s6.controls.gain->get() == 20.0f && s6.controls.trim->get() == 2.0f, "unlinked: the gain moves alone");
        s6.controls.gain->set (5.0f);
        check (s6.controls.trim->get() == 2.0f, "setting the gain directly (scenes, sessions) never moves the trim");

        // Meters: input after the trim, output after the fader.
        s1.fader->set (0.0f);
        settle (e, b);
        e.inputStrips[0]->takePeak();        // forget the fade-down
        e.inputStrips[0]->takeInputPeak();
        b.run (e);
        const float inPk = e.inputStrips[0]->takeInputPeak(), outPk = e.inputStrips[0]->takePeak();
        check (near (inPk, 0.5f) && near (outPk, 0.0f, 1.0e-5f),
               "input meter reads after the trim, output meter after the fader");
        s1.fader->set (80.0f);
        settle (e, b);

        s1.mute->set (1.0f);
        settle (e, b);
        check (near (b.out[0][511], 0.0f, 1.0e-5f), "mute silences main");
        s1.mute->set (0.0f);

        // Monitor outs on interface outputs 3/4: a copy of main, or the solo bus while anything is soloed.
        e.setMonitorOutput (0, 2);
        e.setMonitorOutput (1, 3);
        settle (e, b);
        check (near (b.out[2][511], 0.5f) && near (b.out[3][511], 0.0f), "monitor outs copy main when nothing is soloed");
        s2.solo->set (1.0f);   // another (silent) strip soloed
        settle (e, b);
        e.takeMainPeak (0);
        b.run (e);
        check (near (e.takeMainPeak (0), 0.5f), "solo never changes the main mix (the main meter still reads it)");
        check (near (b.out[0][511], 0.0f, 1.0e-5f), "the main outs carry the solo bus too (no monitor out on the patch bay)");
        check (near (b.out[2][511], 0.0f, 1.0e-5f), "monitor outs play only the soloed strip");
        s1.solo->set (1.0f);
        settle (e, b);
        check (near (b.out[2][511], 0.5f) && near (b.out[3][511], 0.0f), "soloed strip 1 is on the monitor outs, after fader and pan");
        s1.solo->set (0.0f);
        s2.solo->set (0.0f);
        settle (e, b);
        check (near (b.out[2][511], 0.5f), "monitor outs back to main when solo is released");
        check (near (b.out[0][511], 0.5f), "main outs back to the main mix when solo is released");
        e.monitorLevel->set (-6.0206f);
        settle (e, b);
        check (near (b.out[2][511], 0.25f) && near (b.out[0][511], 0.5f), "monitor level -6 dB turns down the monitor outs only");
        e.monitorLevel->set (-60.0f);
        settle (e, b);
        check (near (b.out[2][511], 0.0f, 1.0e-5f), "monitor level fully down is off");
        e.monitorLevel->set (0.0f);
        e.setMonitorOutput (0, -1);
        e.setMonitorOutput (1, -1);

        s1.main->set (0.0f);
        settle (e, b);
        check (near (b.out[0][511], 0.0f, 1.0e-5f), "main assign off");
    }

    //==========================================================================
    /** Simulates an interface with a loopback cable from output 1 to input 2, and a round-trip
        latency of L samples: whatever the app writes to output 1 comes back on input 2 L samples later. */
    struct LoopbackRig
    {
        static constexpr int block = 256;
        TestEngine e;
        Buffers b { 2, 2, block };
        std::deque<float> wire;   // output 1 -> input 2
        juce::int64 now = 0;      // stream time in samples

        explicit LoopbackRig (int latency)
        {
            e.prepare (48000.0, channels ({ 0, 1 }), channels ({ 0, 1 }), latency);
            wire.assign ((size_t) latency, 0.0f);
            e.setInputSource (0, 0);
            e.setInputSource (1, 1);
        }

        /** clickAt: stream time of a click on input 1 (-1 for none). */
        void run (int numSamples, juce::int64 clickAt = -1)
        {
            for (int done = 0; done < numSamples; done += block)
            {
                for (int i = 0; i < block; ++i)
                {
                    b.in[0][(size_t) i] = (now + i == clickAt) ? 1.0f : 0.0f;
                    b.in[1][(size_t) i] = wire.front();
                    wire.pop_front();
                }
                e.tape.service();
                b.run (e);
                for (int i = 0; i < block; ++i)
                    wire.push_back (b.out[0][(size_t) i]);
                now += block;
            }
        }

        juce::int64 peakPosition (int track, juce::int64 searchLength)
        {
            std::vector<float> data ((size_t) searchLength);
            e.tape.readTrack (track, 0, data.data(), (int) searchLength);
            juce::int64 best = -1;
            float bestValue = 0.0f;
            for (size_t i = 0; i < data.size(); ++i)
                if (std::abs (data[i]) > bestValue)
                {
                    bestValue = std::abs (data[i]);
                    best = (juce::int64) i;
                }
            return best;
        }
    };

    void testRecordingIsLatencyCompensated()
    {
        std::puts ("Tape: recording is compensated for interface latency (loopback cable test)");
        constexpr int L = 300;
        LoopbackRig rig (L);
        auto& tape = rig.e.tape;
        tape.wowFlutter->set (0.0f);   // wow and flutter move playback by a few samples, like real tape

        // Take 1: a click arriving on input 1 at stream time 10000 is recorded to track 1.
        tape.arm[0]->set (1.0f);
        tape.setRecordEnabled (true);
        tape.service();
        tape.play();
        rig.run (20000, 10000);
        tape.stop();
        tape.setRecordEnabled (false);
        tape.arm[0]->set (0.0f);
        rig.run (LoopbackRig::block);

        check (rig.peakPosition (0, 40000) == 10000 - L, "take 1: click written at its arrival time minus the round trip");
        check (tape.getLength() >= 19000, "tape length covers the take");

        // Take 2 (overdub): track 1 plays out of output 1 through the cable into input 2,
        // which is recorded on track 2. Monitoring of input 2 is kept off main so the cable cannot feed back.
        rig.e.inputStrips[1]->controls.main->set (0.0f);
        rig.e.returnStrips[1]->controls.main->set (0.0f);
        tape.arm[1]->set (1.0f);
        tape.locate (0);
        tape.setRecordEnabled (true);
        tape.service();
        tape.play();
        rig.run (20000);
        tape.stop();

        const auto p1 = rig.peakPosition (0, 40000), p2 = rig.peakPosition (1, 40000);
        std::printf ("      track 1 click at %lld, track 2 click at %lld\n", (long long) p1, (long long) p2);
        check (std::abs (p1 - p2) <= 1, "overdub lines up with the track it was played against (within 1 sample, through the tape character filters)");
        check (tape.getDroppedSamples() == 0, "no samples dropped");
    }

    void testTapeStorageAndTransport()
    {
        std::puts ("Tape: storage across chunk boundaries, auto-stop, erase");
        TestEngine e;
        constexpr int L = 100;
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }), L);
        mapOnly (e, 0, 0);
        auto& tape = e.tape;
        tape.characterOn = false;   // check storage bit for bit

        // Record a known ramp across the first chunk boundary (65536).
        Buffers b (1, 2, 500);
        tape.arm[0]->set (1.0f);
        tape.setRecordEnabled (true);
        tape.service();
        tape.play();
        juce::int64 t = 0;
        while (t < 70000)
        {
            for (int i = 0; i < b.n; ++i)
                b.in[0][(size_t) i] = (float) ((t + i) % 1000) / 1000.0f;
            tape.service();
            b.run (e);
            t += b.n;
        }
        tape.stop();
        tape.setRecordEnabled (false);
        tape.arm[0]->set (0.0f);

        std::vector<float> got (2000);
        tape.readTrack (0, 65536 - 1000, got.data(), 2000);
        bool exact = true;
        for (int i = 0; i < 2000; ++i)
            exact = exact && got[(size_t) i] == (float) ((65536 - 1000 + i + L) % 1000) / 1000.0f;
        check (exact, "recorded audio reads back bit-exact across a chunk boundary");
        check (tape.getLength() == 70000 - L, "length = recorded samples minus latency");

        // Play from near the end with record off: transport stops by itself at the end.
        tape.locate (tape.getLength() - 1000);
        tape.play();
        std::fill (b.in[0].begin(), b.in[0].end(), 0.0f);
        for (int i = 0; i < 4; ++i)
            b.run (e);
        check (! tape.isPlaying(), "playback stops at the end of the recording");

        tape.eraseAll();
        settle (e, b);
        b.run (e);
        tape.service();
        tape.readTrack (0, 65536 - 1000, got.data(), 2000);
        check (std::all_of (got.begin(), got.end(), [] (float x) { return x == 0.0f; }), "erase clears the tape");
        check (tape.getLength() == 0 && tape.getPosition() == 0, "erase resets length and position");
    }

    void testUnarmedPlaybackAndArmedMonitoring()
    {
        std::puts ("Tape: unarmed tracks play back, armed tracks monitor input");
        TestEngine e;
        e.inputStrips[0]->controls.main->set (0.0f);   // hear only the return strip
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }), 0);
        e.tape.characterOn = false;   // check plain monitoring and record level
        mapOnly (e, 0, 0);
        Buffers b (1, 2, 256);
        std::fill (b.in[0].begin(), b.in[0].end(), 0.5f);

        b.run (e);
        check (near (b.out[0][100], 0.0f), "stopped and unarmed: return is silent");

        e.tape.arm[0]->set (1.0f);
        settle (e, b);
        check (near (b.out[0][100], 0.0f), "armed: the tape out normal to the return strip is open");

        // A cable from tape out 1 still reaches the return strip.
        using P = AudioEngine::Patch;
        e.setPatch (P::returnIn + 0, std::uint64_t (1) << (P::tapeOut + 0));
        settle (e, b);
        check (near (b.out[0][100], 0.5f * pan), "armed, tape out patched to return in: the input");

        e.tape.recordLevel->set (6.0206f);
        settle (e, b);
        check (near (b.out[0][255], 1.0f * pan, 1.0e-3f), "record level +6 dB");
    }

    //==========================================================================
    /** Feeds a sine into interface input 1 (-> strip 1) and returns the steady-state peak at main L,
        divided by the centre pan gain, i.e. the strip's own gain. */
    struct SineRig
    {
        TestEngine e;
        Buffers b { 1, 2, 256 };
        double phase = 0.0;

        SineRig() { e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 })); mapOnly (e, 0, 0); }

        void run (float freq, float amp, int blocks)
        {
            for (int k = 0; k < blocks; ++k)
            {
                for (int i = 0; i < b.n; ++i)
                {
                    b.in[0][(size_t) i] = amp * (float) std::sin (phase);
                    phase += juce::MathConstants<double>::twoPi * freq / 48000.0;
                }
                b.run (e);
            }
        }

        float measure (float freq, float amp, int settleBlocks = 100)
        {
            run (freq, amp, settleBlocks);   // settle (100 blocks = about half a second)
            float pk = 0.0f;
            for (int k = 0; k < 20; ++k)
            {
                run (freq, amp, 1);
                for (float x : b.out[0])
                    pk = juce::jmax (pk, std::abs (x));
            }
            return pk / pan;
        }
    };

    float toDb (float g) { return 20.0f * std::log10 (juce::jmax (g, 1.0e-9f)); }
    bool nearDb (float gain, float expectedDb, float tolDb) { return std::abs (toDb (gain) - expectedDb) <= tolDb; }

    void testEq()
    {
        std::puts ("Channel EQ and group EQ");
        {
            SineRig r;
            auto& eq = r.e.inputStrips[0]->eq;
            check (nearDb (r.measure (1000.0f, 0.01f) / 0.01f, 0.0f, 0.01f), "flat EQ is unity");
            eq.gain[FourBandEq::HMF]->set (15.0f);   // bell at 3 kHz
            const float g = r.measure (3000.0f, 0.01f) / 0.01f;
            std::printf ("      HMF +15 dB at 3 kHz measures %.2f dB\n", toDb (g));
            check (nearDb (g, 15.0f, 0.3f), "HMF bell gives +15 dB at its centre frequency");
            eq.gain[FourBandEq::HMF]->set (0.0f);

            eq.gain[FourBandEq::LF]->set (12.0f);    // shelf at 100 Hz
            check (nearDb (r.measure (25.0f, 0.01f) / 0.01f, 12.0f, 0.8f), "LF shelf +12 dB well below its corner");
            eq.gain[FourBandEq::LF]->set (0.0f);

            eq.gain[FourBandEq::HF]->set (-15.0f);   // shelf at 8 kHz
            check (nearDb (r.measure (20000.0f, 0.01f) / 0.01f, -15.0f, 1.5f), "HF shelf -15 dB well above its corner");
        }
        {
            SineRig r;
            auto& c = r.e.inputStrips[0]->controls;
            c.main->set (0.0f);
            c.sub[0]->set (1.0f);
            check (nearDb (r.measure (500.0f, 0.01f) / 0.01f, 0.0f, 0.05f), "strip reaches main through sub 1 at unity");
            r.e.groupEq[0]->gain[FourBandEq::LMF]->set (12.0f);   // bell at 500 Hz
            check (nearDb (r.measure (500.0f, 0.01f) / 0.01f, 12.0f, 0.3f), "sub 1 group EQ LMF +12 dB");
        }
    }

    void testEqExtras()
    {
        std::puts ("Channel window EQ extras: HF and LF bells, HMF Q");
        SineRig r;
        auto& eq = r.e.inputStrips[0]->eq;
        const float flat8k = r.measure (8000.0f, 0.01f) / 0.01f;   // the path itself is not quite flat up there
        eq.gain[FourBandEq::HF]->set (12.0f);   // 8 kHz
        const float shelf = r.measure (20000.0f, 0.01f) / 0.01f;
        eq.bell[FourBandEq::HF]->set (1.0f);
        const float bellTop = r.measure (20000.0f, 0.01f) / 0.01f, bellCentre = r.measure (8000.0f, 0.01f) / 0.01f / flat8k;
        std::printf ("      HF +12 dB at 20 kHz: shelf %.1f dB, bell %.1f dB; bell at 8 kHz %.1f dB\n", toDb (shelf), toDb (bellTop), toDb (bellCentre));
        check (nearDb (bellCentre, 12.0f, 0.3f), "HF bell gives +12 dB at its frequency");
        check (toDb (bellTop) < toDb (shelf) - 6.0f, "HF bell comes back down above its frequency (the shelf doesn't)");
        eq.gain[FourBandEq::HF]->set (0.0f);

        eq.gain[FourBandEq::LF]->set (12.0f);   // 100 Hz
        const float lfShelf = r.measure (25.0f, 0.01f) / 0.01f;
        eq.bell[FourBandEq::LF]->set (1.0f);
        const float lfBellLow = r.measure (25.0f, 0.01f) / 0.01f, lfBellCentre = r.measure (100.0f, 0.01f) / 0.01f;
        std::printf ("      LF +12 dB at 25 Hz: shelf %.1f dB, bell %.1f dB; bell at 100 Hz %.1f dB\n", toDb (lfShelf), toDb (lfBellLow), toDb (lfBellCentre));
        check (nearDb (lfBellCentre, 12.0f, 0.3f), "LF bell gives +12 dB at its frequency");
        check (toDb (lfBellLow) < toDb (lfShelf) - 6.0f, "LF bell comes back down below its frequency (the shelf doesn't)");
        eq.gain[FourBandEq::LF]->set (0.0f);

        eq.gain[FourBandEq::HMF]->set (15.0f);   // 3 kHz
        const float wide = r.measure (1500.0f, 0.01f) / 0.01f;
        eq.q[FourBandEq::HMF]->set (4.0f);
        const float narrow = r.measure (1500.0f, 0.01f) / 0.01f, centre = r.measure (3000.0f, 0.01f) / 0.01f;
        std::printf ("      HMF +15 dB an octave below: Q 1 %.1f dB, Q 4 %.1f dB\n", toDb (wide), toDb (narrow));
        check (nearDb (centre, 15.0f, 0.3f), "HMF at Q 4 still +15 dB at its centre");
        check (toDb (narrow) < toDb (wide) - 3.0f, "higher HMF Q is narrower");
        check (r.e.groupEq[0]->q[FourBandEq::HMF] == nullptr && r.e.groupEq[0]->bell[FourBandEq::HF] == nullptr, "group EQs have no extras");
    }

    void testEqGateInSwitches()
    {
        std::puts ("EQ and gate In switches");
        SineRig r;
        auto& s = *r.e.inputStrips[0];
        s.eq.gain[FourBandEq::HMF]->set (12.0f);   // 3 kHz
        check (nearDb (r.measure (3000.0f, 0.01f) / 0.01f, 12.0f, 0.3f), "EQ in: +12 dB");
        s.controls.eqIn->set (0.0f);
        check (nearDb (r.measure (3000.0f, 0.01f) / 0.01f, 0.0f, 0.05f), "EQ out: flat");
        s.controls.eqIn->set (1.0f);
        check (nearDb (r.measure (3000.0f, 0.01f) / 0.01f, 12.0f, 0.3f), "EQ back in: +12 dB again");
        s.eq.gain[FourBandEq::HMF]->set (0.0f);

        s.gate.threshold->set (-30.0f);
        s.gate.range->set (-40.0f);
        check (nearDb (r.measure (1000.0f, 0.001f, 400) / 0.001f, -40.0f, 1.0f), "gate in: quiet signal cut 40 dB");
        s.controls.gateIn->set (0.0f);
        check (nearDb (r.measure (1000.0f, 0.001f) / 0.001f, 0.0f, 0.1f), "gate out: quiet signal passes");
        s.controls.gateIn->set (1.0f);
        s.controls.gateIn->reset();
        check (! s.controls.gateIn->on(), "gates default to out");
    }

    void testGateRelease()
    {
        std::puts ("Gate release knob");
        SineRig r;
        auto& gate = r.e.inputStrips[0]->gate;
        gate.threshold->set (-30.0f);
        gate.range->set (-40.0f);
        gate.release->set (2.0f);
        r.run (1000.0f, 0.1f, 40);   // open
        const float slow = r.measure (1000.0f, 0.001f, 60) / 0.001f;   // 0.3 s later
        std::printf ("      0.3 s after closing with a 2 s release: %.1f dB\n", toDb (slow));
        check (toDb (slow) > -6.0f, "a 2 s release is still mostly open after 0.3 s");
    }

    void testGateSideChain()
    {
        std::puts ("Gate side chain filter");
        SineRig r;
        auto& gate = r.e.inputStrips[0]->gate;
        gate.threshold->set (-30.0f);
        gate.range->set (-40.0f);
        check (nearDb (r.measure (100.0f, 0.1f) / 0.1f, 0.0f, 0.1f), "100 Hz at -20 dBFS opens the gate");
        gate.scFreq->set (2000.0f);
        gate.scIn->set (1.0f);   // HPF at 2 kHz: the detector no longer hears 100 Hz
        const float cut = r.measure (100.0f, 0.1f, 400) / 0.1f;
        std::printf ("      100 Hz with the side-chain HPF at 2 kHz: %.1f dB\n", toDb (cut));
        check (nearDb (cut, -40.0f, 1.0f), "side-chain HPF closes the gate on low content");
        check (nearDb (r.measure (3000.0f, 0.1f, 40) / 0.1f, 0.0f, 0.1f), "content above the HPF still opens it, unfiltered");
        gate.scType->set (1.0f);   // LPF at 500 Hz: the detector no longer hears 5 kHz
        gate.scFreq->set (500.0f);
        const float lpCut = r.measure (5000.0f, 0.1f, 400) / 0.1f;
        check (nearDb (lpCut, -40.0f, 1.0f), "side-chain LPF at 500 Hz closes the gate on 5 kHz");
    }

    void testGate()
    {
        std::puts ("Gate: threshold, range, fast attack pop");
        {
            SineRig r;
            auto& gate = r.e.inputStrips[0]->gate;
            gate.threshold->set (-30.0f);
            gate.range->set (-40.0f);
            check (nearDb (r.measure (1000.0f, 0.1f) / 0.1f, 0.0f, 0.1f), "signal above threshold passes");
            const float cut = r.measure (1000.0f, 0.001f, 400) / 0.001f;   // 120 ms release: give it 2 s
            std::printf ("      gate closed: %.1f dB\n", toDb (cut));
            check (nearDb (cut, -40.0f, 1.0f), "signal below threshold is cut by the range (-40 dB)");
            const float shown = gate.takeReduction();
            std::printf ("      gate meter: %.1f dB\n", shown);
            check (std::abs (shown - 40.0f) < 1.0f, "gate meter shows the 40 dB it turns down");
            check (gate.popCount.load() == 0, "no pop without fast attack");
        }
        {
            SineRig r;
            auto& gate = r.e.inputStrips[0]->gate;
            gate.threshold->set (-30.0f);
            gate.fast->set (1.0f);
            r.run (1000.0f, 0.0f, 40);           // silence: gate closes
            r.run (1000.0f, 0.5f, 4);            // loud burst: gate opens with a pop
            check (gate.popCount.load() == 1, "loud transient into a closed gate fires one pop");
            r.run (1000.0f, 0.5f, 4);
            check (gate.popCount.load() == 1, "no further pops while the gate stays open");

            SineRig quiet;
            auto& g2 = quiet.e.inputStrips[0]->gate;
            g2.threshold->set (-40.0f);
            g2.fast->set (1.0f);
            quiet.run (1000.0f, 0.0f, 40);
            quiet.run (1000.0f, 0.05f, 4);       // -26 dBFS: opens, but below the -12 dBFS pop trigger
            check (g2.popCount.load() == 0, "quiet transient opens without a pop");
        }
        {
            // Chain order: an EQ boost ahead of the gate opens it; with the gate first, it stays shut.
            const auto level = [] (int order)
            {
                auto rig = std::make_unique<SineRig>();   // an engine is too big for another one on the stack
                auto& r = *rig;
                auto& s = *r.e.inputStrips[0];
                s.gate.threshold->set (-30.0f);
                s.gate.range->set (-40.0f);
                s.eq.freq[FourBandEq::HMF]->set (1000.0f);
                s.eq.gain[FourBandEq::HMF]->set (15.0f);
                s.controls.order->set ((float) order);
                return toDb (r.measure (1000.0f, 0.01f, 400) / 0.01f);
            };
            const float eqFirst = level (0), gateFirst = level (2);   // EQ-gate-comp, gate-EQ-comp
            std::printf ("      EQ first: %+.1f dB, gate first: %+.1f dB\n", eqFirst, gateFirst);
            check (eqFirst > 10.0f && gateFirst < eqFirst - 30.0f, "chain order: EQ before the gate opens it, gate first keeps it shut");
        }
    }

    void testDeEsser()
    {
        std::puts ("De-esser (return strips)");
        // Feeds a 1 s mix of sines through a de-esser; returns the level (dB) of what comes out after the
        // first half second, optionally through a low-pass that keeps only the part below 1 kHz.
        const auto run = [] (std::vector<std::pair<float, float>> sines, const std::function<void (DeEsser&)>& setup, bool lowOnly = false)
        {
            ParamSet params;
            DeEsser d (params, "t");
            setup (d);
            d.prepare (48000.0);
            Dsp::Biquad low;
            low.setLowPass (48000.0, 1000.0, 0.7071);
            double in = 0.0, out = 0.0;
            for (int i = 0; i < 48000; ++i)
            {
                if (i % 64 == 0)
                    d.beginBlock();
                float x = 0.0f, xl = 0.0f;
                for (auto [f, a] : sines)
                {
                    const float s = a * (float) std::sin (2.0 * 3.141592653589793 * f * i / 48000.0);
                    x += s;
                    if (f < 1000.0f) xl += s;
                }
                float y = d.process (x);
                if (lowOnly)
                    y = low.process (y);
                if (i >= 24000)
                {
                    in += (double) (lowOnly ? xl : x) * (lowOnly ? xl : x);
                    out += (double) y * y;
                }
            }
            return 10.0f * (float) std::log10 (out / in);
        };
        const auto defaults = [] (DeEsser& d) { d.on->set (1.0f); };

        const float ess = run ({ { 6000.0f, 0.1f } }, defaults);
        const float quietEss = run ({ { 6000.0f, 0.01f } }, defaults);
        const float vowel = run ({ { 300.0f, 0.1f } }, defaults);
        std::printf ("      6 kHz: %.1f dB (quiet: %.1f dB), 300 Hz: %.1f dB\n", ess, quietEss, vowel);
        check (std::abs (ess + 8.0f) < 0.6f, "sibilance is turned down by the reduction setting (8 dB)");
        check (std::abs (quietEss - ess) < 0.6f, "it acts the same on a quiet take");
        check (vowel > -0.3f, "low-frequency material passes untouched");

        const float less = run ({ { 6000.0f, 0.1f } }, [] (DeEsser& d) { d.on->set (1.0f); d.reduction->set (3.0f); });
        check (std::abs (less + 3.0f) < 0.6f, "less reduction turns it down less");

        const float above = run ({ { 9000.0f, 0.1f } }, defaults);
        const float aboveWide = run ({ { 9000.0f, 0.1f } }, [] (DeEsser& d) { d.on->set (1.0f); d.wide->set (1.0f); });
        std::printf ("      9 kHz with the band at 6 kHz: narrow %.1f dB, wide %.1f dB\n", above, aboveWide);
        check (aboveWide < above - 2.0f && aboveWide < -6.0f, "wide catches sibilance above the frequency, narrow less so");

        // A vowel and an "s" together: full turns the vowel down too, gentle leaves it alone.
        const std::vector<std::pair<float, float>> both { { 300.0f, 0.1f }, { 6000.0f, 0.1f } };
        const float full = run (both, defaults, true);
        const float gentle = run (both, [] (DeEsser& d) { d.on->set (1.0f); d.gentle->set (1.0f); }, true);
        std::printf ("      300 Hz under an s: full %.1f dB, gentle %.1f dB\n", full, gentle);
        check (full < -2.0f && gentle > -0.5f, "full turns the whole signal down, gentle only the sibilant band");

        ParamSet params;
        DeEsser d (params, "t");
        d.on->set (1.0f);
        d.bypass->set (1.0f);
        check (! d.isActive(), "bypass takes it out");
    }

    /** A -20 dBFS 1 kHz sine through strip 1: settles, then the steady gain reduction (dB) and output level. */
    static std::pair<float, float> steadyCompression (SineRig& r)
    {
        auto& comp = r.e.inputStrips[0]->comp;
        r.run (1000.0f, 0.1f, 100);
        comp.takeGainReduction();   // forget the way there
        const float out = r.measure (1000.0f, 0.1f, 20);
        return { comp.takeGainReduction(), out };
    }

    void testFetCompressor()
    {
        std::puts ("76: 1176-style compressor (Input / Output)");
        SineRig r;
        auto& comp = r.e.inputStrips[0]->comp;
        check (comp.getType() == ChannelCompressor::vca60, "a new strip's compressor is the 60");
        comp.type->set ((float) ChannelCompressor::fet76);
        comp.fet.input->set (8.0f);
        check (nearDb (r.measure (1000.0f, 0.1f) / 0.1f, 0.0f, 0.01f), "compressor out (default) is bypassed");

        comp.in->set (1.0f);
        // Input 8 = +24 dB: -20 dBFS becomes +4, 18 dB over the fixed -14 threshold; ratio 4 -> 13.5 dB reduction,
        // so the output is -20 + 24 - 13.5 = about -9.5 dBFS (a little less after the saturation).
        const auto [gr, out] = steadyCompression (r);
        std::printf ("      Input 8, ratio 4: output %.1f dBFS, gain reduction %.1f dB\n", toDb (out), gr);
        check (std::abs (gr - 13.5f) < 1.5f, "Input 8 at ratio 4: about 13.5 dB reduction");
        check (std::abs (toDb (out) - (-9.5f)) < 1.5f, "Input drives the level up as well as into compression");

        comp.fet.ratio->set (3.0f);   // 20:1
        const float gr20 = steadyCompression (r).first;
        comp.fet.all->set (1.0f);
        const float grAll = steadyCompression (r).first;
        std::printf ("      ratio 20: %.1f dB, all buttons: %.1f dB\n", gr20, grAll);
        check (gr20 > gr + 3.0f && grAll > gr20, "higher ratios compress harder; all buttons hardest");
        comp.fet.all->set (0.0f);

        const float base = r.measure (1000.0f, 0.1f);
        comp.fet.output->set (6.0f);
        const float louder = r.measure (1000.0f, 0.1f);
        check (nearDb (louder / base, 6.0f, 0.2f), "Output knob +6 dB");
    }

    void testOtherCompressors()
    {
        std::puts ("60, LA and G compressors");
        SineRig r;
        auto& comp = r.e.inputStrips[0]->comp;
        comp.in->set (1.0f);

        // 60: threshold -40, ratio 4: -20 dBFS is 20 dB over -> 15 dB reduction, about -35 dBFS out.
        comp.vca.threshold->set (-40.0f);
        auto [gr60, out60] = steadyCompression (r);
        std::printf ("      60 at 4:1: %.1f dB reduction, %.1f dBFS out\n", gr60, toDb (out60));
        check (std::abs (gr60 - 15.0f) < 1.5f && std::abs (toDb (out60) - (-35.0f)) < 1.5f, "60: 4:1 above the threshold");
        comp.vca.ratio->set (60.0f);
        const float grInf = steadyCompression (r).first;
        check (std::abs (grInf - 20.0f) < 1.5f, "60: ratio at the top is infinity:1 (nothing gets over the threshold)");
        comp.vca.ratio->set (4.0f);
        comp.vca.threshold->set (-20.0f);   // the sine sits right on the threshold
        const float hard = steadyCompression (r).first;
        comp.vca.overEasy->set (1.0f);
        const float soft = steadyCompression (r).first;
        std::printf ("      60 at the threshold: hard knee %.2f dB, OverEasy %.2f dB\n", hard, soft);
        check (hard < 0.3f && soft > 0.6f, "60: OverEasy starts compressing below the threshold");

        // LA: Peak Reduction 100 = -42 dBFS threshold; Comp about 3:1 -> about 14.7 dB at -20 dBFS, Limit harder.
        comp.type->set ((float) ChannelCompressor::optoLA);
        comp.opto.peakReduction->set (100.0f);
        const float grComp = steadyCompression (r).first;
        comp.opto.limit->set (1.0f);
        const float grLimit = steadyCompression (r).first;
        std::printf ("      LA: Comp %.1f dB, Limit %.1f dB\n", grComp, grLimit);
        check (std::abs (grComp - 14.7f) < 2.0f, "LA Comp: about 3:1");
        check (grLimit > grComp + 3.0f, "LA Limit compresses harder");
        comp.opto.peakReduction->set (0.0f);
        r.run (1000.0f, 0.1f, 1500);   // the opto's slow release takes seconds to let go completely
        check (steadyCompression (r).first < 0.1f, "LA: Peak Reduction at 0 does nothing (once it has let go)");

        // G: threshold -30, ratio 4: 10 dB over -> 7.5 dB reduction; auto make-up +11.25 dB -> about -16.3 dBFS.
        comp.type->set ((float) ChannelCompressor::sslG);
        comp.ssl.threshold->set (-30.0f);
        const auto [grG, outG] = steadyCompression (r);
        std::printf ("      G: %.1f dB reduction, %.1f dBFS out\n", grG, toDb (outG));
        check (std::abs (grG - 7.5f) < 1.5f, "G: 4:1 above the threshold");
        check (std::abs (toDb (outG) - (-16.25f)) < 1.5f, "G: automatic make-up gain");
    }

    void testSends()
    {
        std::puts ("Aux sends, pre/post");
        SineRig r;
        auto& c = r.e.inputStrips[0]->controls;
        c.auxLevel[0]->set (1.0f);
        r.measure (1000.0f, 0.1f);
        r.e.takeAuxPeak (0);
        r.run (1000.0f, 0.1f, 10);
        check (near (r.e.takeAuxPeak (0), 0.15f, 2.0e-3f), "aux 1 full send = level x 1.5");

        c.fader->set (0.0f);
        r.run (1000.0f, 0.1f, 40);
        r.e.takeAuxPeak (0);
        r.run (1000.0f, 0.1f, 10);
        check (r.e.takeAuxPeak (0) < 1.0e-4f, "post-fader send follows the fader down");

        c.auxPre[0]->set (1.0f);
        r.run (1000.0f, 0.1f, 40);
        r.e.takeAuxPeak (0);
        r.run (1000.0f, 0.1f, 10);
        check (near (r.e.takeAuxPeak (0), 0.15f, 2.0e-3f), "pre-fader send ignores the fader");
        check (r.e.takeAuxPeak (1) == 0.0f, "aux 2 untouched");
    }

    /** Gain of the tape path (armed track monitoring, patched into and heard through return strip 1 only). */
    float tapeGain (int speedIndex, float freq, float amp)
    {
        using P = AudioEngine::Patch;
        SineRig r;
        r.e.inputStrips[0]->controls.main->set (0.0f);
        r.e.tape.speed->set ((float) speedIndex);
        r.e.tape.arm[0]->set (1.0f);
        r.e.setPatch (P::returnIn + 0, std::uint64_t (1) << (P::tapeOut + 0));
        return r.measure (freq, amp) / amp;
    }

    void testTapeCharacter()
    {
        std::puts ("Tape character by speed");
        const float g30 = tapeGain (2, 1000.0f, 0.01f);
        std::printf ("      30 ips, 1 kHz small signal: %.2f dB\n", toDb (g30));
        check (nearDb (g30, 0.0f, 0.3f), "30 ips: small signals pass at about unity");

        const float b90 = tapeGain (0, 90.0f, 0.01f), b1k = tapeGain (0, 1000.0f, 0.01f), b10k = tapeGain (0, 10000.0f, 0.01f);
        std::printf ("      7.5 ips: 90 Hz %+.1f dB, 1 kHz %+.1f dB, 10 kHz %+.1f dB\n", toDb (b90), toDb (b1k), toDb (b10k));
        check (toDb (b90) - toDb (b1k) > 3.0f && toDb (b90) - toDb (b1k) < 5.0f, "7.5 ips: head bump about +4 dB at 90 Hz");
        check (toDb (b10k) - toDb (b1k) < -3.0f, "7.5 ips: highs rolled off (8 kHz shelf and 12 kHz low-pass)");

        const float hot75 = tapeGain (0, 1000.0f, 0.5f), hot30 = tapeGain (2, 1000.0f, 0.5f);
        std::printf ("      -6 dBFS into tape: 7.5 ips %.1f dB, 30 ips %.1f dB\n", toDb (hot75), toDb (hot30));
        check (toDb (hot75) - toDb (b1k) < -1.0f, "7.5 ips: hot signals saturate (asymmetric curve: the gentler half sets the peak)");
        check (hot30 > hot75, "30 ips saturates less than 7.5 ips");

        // Hiss: only while the tape rolls, only on tracks playing back.
        TestEngine e;
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        for (int r = 1; r < Config::numReturnStrips; ++r)
            e.returnStrips[r]->controls.main->set (0.0f);   // listen to track 1 only
        Buffers b (1, 2, 512);
        const auto rmsDb = [&]
        {
            double sum = 0.0;
            int count = 0;
            for (int k = 0; k < 40; ++k)
            {
                b.run (e);
                for (float x : b.out[0]) { sum += (double) (x / pan) * (x / pan); ++count; }
            }
            return 10.0f * (float) std::log10 (sum / count + 1.0e-30);
        };
        e.tape.setRecordEnabled (true);   // keeps the empty tape rolling
        e.tape.play();
        const float hissDb = rmsDb();
        std::printf ("      hiss at 15 ips: %.1f dBFS RMS\n", hissDb);
        check (hissDb > -86.0f && hissDb < -78.0f, "15 ips hiss level (-77 dBFS peak noise)");
        e.tape.stop();
        rmsDb();
        check (rmsDb() < -150.0f, "no hiss when the tape is stopped");
    }

    /** A tape machine on its own (tape character off), 16 tracks of input and output. */
    struct TapeRig
    {
        ParamSet params;
        TapeMachine tape { params };
        std::vector<std::vector<float>> in, out;
        std::vector<const float*> inPtrs;
        std::vector<float*> outPtrs;
        double phase = 0.0;
        static constexpr int block = 512;

        TapeRig()
            : in ((size_t) TapeMachine::numTracks, std::vector<float> ((size_t) block)),
              out ((size_t) TapeMachine::numTracks, std::vector<float> ((size_t) block))
        {
            for (auto& v : in)  inPtrs.push_back (v.data());
            for (auto& v : out) outPtrs.push_back (v.data());
            tape.prepare (48000.0, 0);
            tape.characterOn = false;
        }

        /** Runs blocks, feeding a sine into one track's input (or none); returns the frequency heard on
            another track, from its rising zero crossings. */
        double run (int blocks, int listenTrack, int inputTrack = -1, double inputHz = 0.0)
        {
            int crossings = 0;
            float last = 0.0f;
            for (int k = 0; k < blocks; ++k)
            {
                for (auto& v : in) std::fill (v.begin(), v.end(), 0.0f);
                if (inputTrack >= 0)
                    for (int i = 0; i < block; ++i, phase += juce::MathConstants<double>::twoPi * inputHz / 48000.0)
                        in[(size_t) inputTrack][(size_t) i] = 0.5f * (float) std::sin (phase);
                tape.service();
                tape.process (inPtrs.data(), outPtrs.data(), block);
                for (float x : out[(size_t) listenTrack])
                {
                    crossings += (last < 0.0f && x >= 0.0f) ? 1 : 0;
                    last = x;
                }
            }
            return crossings * 48000.0 / (blocks * block);
        }
    };

    void testSpeedAndPitch()
    {
        std::puts ("Tape speed and pitch: played back at the speed it was recorded at, or not");
        auto rig = std::make_unique<TapeRig>();
        auto& tape = rig->tape;

        // Track 1: 1 kHz, imported at 15 ips (a blank tape takes the speed of its first recording).
        tape.speed->set (1.0f);
        std::vector<float> sine (48000 * 8);
        for (size_t i = 0; i < sine.size(); ++i)
            sine[i] = 0.5f * (float) std::sin (juce::MathConstants<double>::twoPi * 1000.0 * (double) i / 48000.0);
        tape.writeTrack (0, 0, sine.data(), (int) sine.size());
        tape.setLength ((juce::int64) sine.size());
        check (tape.getRecordedIps() == 15.0f, "a blank tape takes the speed of its first recording (15 ips)");

        const auto heard = [&] (int speedIndex, float pitch)
        {
            tape.speed->set ((float) speedIndex);
            tape.pitch->set (pitch);
            tape.locate (0);
            tape.play();
            rig->run (100, 0);                             // the speed glides there (about a second)
            const auto before = tape.getPosition();
            const double hz = rig->run (40, 0);
            const double moved = (double) (tape.getPosition() - before) / (40.0 * TapeRig::block);
            float pk = 0.0f;
            for (float x : rig->out[0]) pk = juce::jmax (pk, std::abs (x));
            tape.stop();
            std::printf ("      %s ips, pitch %+.0f %%: %.1f Hz, peak %.3f, tape moves %.3f samples per sample\n",
                         TapeMachine::speeds[speedIndex].name, pitch, hz, pk, moved);
            check (std::abs (pk - 0.5f) < 0.03f, "  level kept through the resampler (0.5)");
            return std::pair { hz, moved };
        };

        auto [hz15, rate15] = heard (1, 0.0f);
        check (std::abs (hz15 - 1000.0) < 15.0 && rate15 == 1.0, "at the recorded speed: 1 kHz, one tape sample per sample");
        auto [hz30, rate30] = heard (2, 0.0f);
        check (std::abs (hz30 - 2000.0) < 25.0 && std::abs (rate30 - 2.0) < 0.01, "15 ips tape at 30 ips: an octave up, twice as fast");
        auto [hz75, rate75] = heard (0, 0.0f);
        check (std::abs (hz75 - 500.0) < 12.0 && std::abs (rate75 - 0.5) < 0.01, "15 ips tape at 7.5 ips: an octave down, half as fast");
        auto [hzUp, rateUp] = heard (1, 10.0f);
        check (std::abs (hzUp - 1100.0) < 15.0 && std::abs (rateUp - 1.1) < 0.01, "pitch +10 %: 1.1 kHz");

        // Overdub at 30 ips onto the 15 ips tape: in tune at 30, an octave down back at 15.
        tape.speed->set (2.0f);
        tape.pitch->set (0.0f);
        tape.arm[1]->set (1.0f);
        tape.locate (0);
        tape.setRecordEnabled (true);
        tape.play();
        rig->run (300, 1, 1, 1000.0);   // 3.2 s of 1 kHz into track 2
        tape.stop();
        tape.setRecordEnabled (false);
        tape.arm[1]->set (0.0f);
        check (tape.getRecordedIps() == 15.0f, "the tape keeps its recorded speed through an overdub at another speed");

        tape.locate (0);
        tape.play();
        rig->run (100, 1);
        const double at30 = rig->run (40, 1);
        tape.stop();
        tape.speed->set (1.0f);
        tape.locate (0);
        tape.play();
        rig->run (100, 1);
        const double at15 = rig->run (40, 1);
        tape.stop();
        std::printf ("      overdub made at 30 ips: %.1f Hz at 30, %.1f Hz at 15\n", at30, at15);
        check (std::abs (at30 - 1000.0) < 15.0 && std::abs (at15 - 500.0) < 10.0, "overdub at 30 ips: 1 kHz at 30, 500 Hz at 15");

        tape.eraseAll();
        check (tape.getRecordedIps() == 0.0f, "erasing the tape forgets its speed");
    }

    void testEraseSections()
    {
        std::puts ("Erase: a section of a track, whole tracks");
        auto rig = std::make_unique<TapeRig>();
        auto& tape = rig->tape;
        std::vector<float> ones (48000, 1.0f);
        for (int t = 0; t < 3; ++t)
            tape.writeTrack (t, 0, ones.data(), (int) ones.size());
        tape.setLength (48000);

        tape.eraseSection (0, 10000, 20000);
        std::vector<float> got (48000);
        tape.readTrack (0, 0, got.data(), 48000);
        const int fade = 240;   // 5 ms at 48 kHz
        check (got[9999] == 1.0f && got[20000] == 1.0f, "audio either side of the section is untouched");
        check (std::all_of (got.begin() + 10000 + fade, got.begin() + 20000 - fade, [] (float x) { return x == 0.0f; }), "the section is silent");
        check (got[10000] > 0.99f && got[10000 + fade / 2] > 0.4f && got[10000 + fade / 2] < 0.6f && got[20000 - 1] > 0.99f,
               "5 ms fades at the section's edges");
        tape.readTrack (1, 0, got.data(), 48000);
        check (std::all_of (got.begin(), got.end(), [] (float x) { return x == 1.0f; }), "other tracks untouched");

        tape.eraseTrack (1);
        tape.service();
        check (! tape.trackHasAudio (1) && tape.trackHasAudio (0) && tape.getLength() == 48000, "erasing one whole track leaves the rest and the length");
        tape.eraseTrack (0);
        tape.eraseTrack (2);
        check (tape.getLength() == 0 && tape.getRecordedIps() == 0.0f, "erasing the last track with audio leaves a blank tape");
    }

    void testTalkback()
    {
        std::puts ("Talkback: Talkback In -> TB limiter -> Aux 1-8 outputs");
        TestEngine e;
        using P = AudioEngine::Patch;
        e.prepare (48000.0, channels ({ 0, 1 }), channels ({ 0, 1, 2, 3 }));
        mapOnly (e, 0, 0);
        e.setInterfaceInput (P::talkbackIn, 1);   // the talkback mic on interface input 2
        e.setAuxOutput (4, 2);                    // Aux 5 -> output 3
        e.setAuxOutput (5, 3);                    // Aux 6 -> output 4
        Buffers b (2, 4, 512);
        double phase = 0.0;
        const auto run = [&] (float amp, int blocks)
        {
            float pk[4] {};
            for (int k = 0; k < blocks; ++k)
            {
                for (int i = 0; i < b.n; ++i, phase += juce::MathConstants<double>::twoPi * 1000.0 / 48000.0)
                    b.in[1][(size_t) i] = amp * (float) std::sin (phase);
                b.run (e);
                if (k >= blocks / 2)
                    for (int o = 0; o < 4; ++o)
                        for (float x : b.out[(size_t) o]) pk[o] = juce::jmax (pk[o], std::abs (x));
            }
            return std::array<float, 4> { pk[0], pk[1], pk[2], pk[3] };
        };

        auto pk = run (0.1f, 20);
        check (pk[2] == 0.0f && pk[3] == 0.0f, "talk off: nothing on the aux outputs");

        e.talkbackOn = true;
        e.tbThroughLimiter->set (0.0f);
        pk = run (0.1f, 40);
        check (near (pk[2], 0.1f, 2.0e-3f) && pk[3] == 0.0f, "talk on, dry: the mic on Aux 5 at 0 dB, not on Aux 6");
        check (pk[0] == 0.0f && pk[1] == 0.0f, "talkback never reaches the main mix");

        // Aux 1-4 can take the talkback too.
        e.setAuxOutput (5, -1);
        e.setAuxOutput (0, 3);                    // Aux 1 -> output 4
        e.tbToAux[0]->set (1.0f);
        pk = run (0.1f, 40);
        check (near (pk[3], 0.1f, 2.0e-3f) && near (pk[2], 0.1f, 2.0e-3f), "Aux 1 switched on as well: the mic on Aux 1 and Aux 5");
        e.tbToAux[0]->set (0.0f);
        e.setAuxOutput (0, -1);
        e.setAuxOutput (5, 3);

        e.tbThroughLimiter->set (1.0f);
        e.tbLimMakeup->set (0.0f);
        pk = run (0.5f, 40);
        const float gr = e.takeTalkbackReduction();
        std::printf ("      hot mic through the limiter: peak %.3f, %.1f dB of gain reduction\n", pk[2], gr);
        check (pk[2] < 0.15f && gr > 15.0f, "the TB limiter flattens a hot mic (about -24 dBFS, plus its soft clip)");

        // Bypass with a cable: the mic's interface input straight into TB Send as well.
        e.setInterfaceInput (P::tbSend, 1);
        pk = run (0.5f, 40);
        check (near (pk[2], 0.5f, 5.0e-3f), "mic patched straight into TB Send: the limiter is bypassed");
        e.setInterfaceInput (P::tbSend, -1);

        // Something else into TB Limiter In: the limiter works on that, the talkback goes dry.
        e.setPatch (P::tbLimiterIn, std::uint64_t (1) << P::oscillator);
        pk = run (0.5f, 40);
        check (near (pk[2], 0.5f, 5.0e-3f), "another source into TB Limiter In: the talkback goes dry");
        e.setPatch (P::tbLimiterIn, 0);

        e.tbLimBlend->set (0.0f);
        pk = run (0.1f, 40);
        check (near (pk[2], 0.1f * Dsp::dbToGain (10.0f), 5.0e-3f), "blend fully dry: the input gain only (+10 dB)");

        e.talkbackOn = false;
        run (0.1f, 10);
        pk = run (0.1f, 10);
        check (pk[2] == 0.0f, "talk off again: silent");

        e.setPatch (P::tbLimiterIn, std::uint64_t (1) << P::tbLimiterOut);
        check (e.getPatch (P::tbLimiterIn) == 0, "the TB limiter cannot be patched into itself");
        e.setPatch (P::channelIn, std::uint64_t (1) << P::tbLimiterOut);
        check (e.getPatch (P::channelIn) == (std::uint64_t (1) << P::tbLimiterOut), "TB Lim Out patches anywhere else (64th source)");
        e.setPatch (P::channelIn, 0);
    }

    void testInterfaceOuts()
    {
        std::puts ("Patch bay: interface outs take anything patched into them");
        TestEngine e;
        using P = AudioEngine::Patch;
        e.prepare (48000.0, channels ({ 0, 1 }), channels ({ 0, 1, 2, 3 }));
        mapOnly (e, 0, 0);
        Buffers b (2, 4, 256);
        std::fill (b.in[0].begin(), b.in[0].end(), 0.25f);
        std::fill (b.in[1].begin(), b.in[1].end(), 0.5f);

        settle (e, b);
        check (b.out[3][100] == 0.0f, "nothing patched: output 4 is silent");

        e.setPatch (P::interfaceOut + 3, std::uint64_t (1) << P::channelOut);   // channel 1 direct out -> interface out 4
        settle (e, b);
        check (near (b.out[3][100], 0.25f), "channel 1 direct out patched into interface out 4");

        e.setInterfaceInput (P::interfaceOut + 3, 1);   // and interface input 2 straight through
        b.run (e);
        check (near (b.out[3][100], 0.75f), "an interface input patched in adds to it");

        e.setPatch (P::interfaceOut + 3, 0);
        e.setInterfaceInput (P::interfaceOut + 3, -1);
        b.run (e);
        check (b.out[3][100] == 0.0f, "unpatched: silent again");
    }

    void testTapeOutMeters()
    {
        std::puts ("Meter bridge: each track's tape out peak, read and reset");
        SineRig r;
        r.e.tape.arm[0]->set (1.0f);
        r.measure (1000.0f, 0.25f);
        for (int t = 0; t < TapeMachine::numTracks; ++t)
            r.e.tape.takeOutputPeak (t);
        r.run (1000.0f, 0.25f, 10);
        const float out1 = r.e.tape.takeOutputPeak (0);
        std::printf ("      tape out meter, track 1 (armed, -12 dBFS in): %.3f\n", out1);
        check (out1 > 0.2f && out1 < 0.3f && r.e.tape.takeOutputPeak (1) == 0.0f, "tape out meters: armed track 1 reads, track 2 silent");
        check (r.e.tape.takeOutputPeak (0) == 0.0f, "tape out meter resets after reading");
    }

    /** Harmonic levels (relative to the fundamental) of a sine through a Preamp. amp is in clipLevel units
        (0.5 = +20 dBu). Measured over whole cycles after half a second of settling. */
    struct PreampHarmonics { float h2, h3; };
    PreampHarmonics preampHarmonics (float gainDb, double freq, float amp, bool seventyThree = false)
    {
        constexpr double sr = 48000.0, twoPi = juce::MathConstants<double>::twoPi;
        Preamp p;
        p.prepare (sr, gainDb, true, seventyThree);
        const int warm = 24000, len = 24000;   // 0.5 s each: whole cycles at 1 kHz and 40 Hz
        double re[4] {}, im[4] {};
        for (int i = 0; i < warm + len; ++i)
        {
            const float y = p.process (amp * Preamp::clipLevel * (float) std::sin (twoPi * freq * i / sr), true, seventyThree);
            if (i >= warm)
                for (int h = 1; h <= 3; ++h)
                {
                    re[h] += y * std::cos (twoPi * h * freq * i / sr);
                    im[h] += y * std::sin (twoPi * h * freq * i / sr);
                }
        }
        const auto mag = [&] (int h) { return std::sqrt (re[h] * re[h] + im[h] * im[h]); };
        return { (float) (mag (2) / mag (1)), (float) (mag (3) / mag (1)) };
    }

    void testPreampColour()
    {
        std::puts ("Console colour: 1073-style preamps");
        const auto nominal = preampHarmonics (0.0f, 1000.0, 0.5f);
        std::printf ("      +20 dBu, 1 kHz, gain 0: 2nd %.3f %%, 3rd %.3f %%\n", nominal.h2 * 100.0f, nominal.h3 * 100.0f);
        check (nominal.h2 > 0.0008f && nominal.h2 < 0.0012f, "2nd harmonic about 0.1 % at +20 dBu");
        check (nominal.h3 > 0.0004f && nominal.h3 < 0.0006f, "3rd harmonic about 0.05 % at +20 dBu (2nd dominant, class A)");

        const auto quiet = preampHarmonics (0.0f, 1000.0, 0.05f);
        check (quiet.h2 + quiet.h3 < 0.0002f, "nearly clean at normal levels (-18 dBFS)");

        const auto low = preampHarmonics (0.0f, 40.0, 0.5f);
        std::printf ("      +20 dBu, 40 Hz, gain 0: 2nd %.3f %%, 3rd %.3f %%\n", low.h2 * 100.0f, low.h3 * 100.0f);
        check (low.h3 > 0.002f && low.h3 < 0.0045f, "transformers: about 0.3 % 3rd at 40 Hz");

        const auto at20 = preampHarmonics (20.0f, 1000.0, 0.5f), at30 = preampHarmonics (30.0f, 1000.0, 0.5f);
        const float real30 = std::pow (10.0f, 0.15f);   // what the lost feedback alone adds from +20 to +30 dB
        std::printf ("      gain +30 vs +20 at the same level: 2nd x%.2f, 3rd x%.2f (feedback alone x%.2f)\n",
                     at30.h2 / at20.h2, at30.h3 / at20.h3, real30);
        check (near (Preamp::exaggeration (20.0f), 1.0f) && near (Preamp::exaggeration (30.0f), 1.4f), "exaggeration 1.4x only at the top");
        check (near (at30.h2 / at20.h2 / real30, 1.4f, 0.03f) && near (at30.h3 / at20.h3 / real30, 1.4f, 0.03f),
               "gain fully up: harmonics 1.4x a real 1073");

        // Through the engine: on by default, rails hold, and the switch gives back the clean preamp.
        check (AudioEngine().preampColour->on(), "console colour is on by default");
        SineRig r;
        r.e.preampColour->set (1.0f);
        auto& gain = *r.e.inputStrips[0]->controls.gain;
        gain.set (30.0f);   // 0.1 x 31.6 = +10 dBFS = +28 dBu: past the rails
        r.measure (1000.0f, 0.1f);
        r.e.inputStrips[0]->takeInputPeak();
        r.run (1000.0f, 0.1f, 10);
        const float driven = r.e.inputStrips[0]->takeInputPeak();
        std::printf ("      +28 dBu into the preamp: peak %.2f (rails at %.2f)\n", driven, Preamp::clipLevel);
        check (driven < Preamp::clipLevel && driven > 0.8f * Preamp::clipLevel, "driven past the rails: soft-clipped under the ceiling");

        r.e.preampColour->set (0.0f);
        r.run (1000.0f, 0.1f, 40);   // 20 ms crossfade
        r.e.inputStrips[0]->takeInputPeak();
        r.run (1000.0f, 0.1f, 10);
        check (near (r.e.inputStrips[0]->takeInputPeak(), 0.1f * std::pow (10.0f, 1.5f), 1.0e-3f), "colour off: clean gain");
    }

    void testPreamp73()
    {
        std::puts ("Preamp 73 voice: transformer low end, lopsided clip, blocking");
        constexpr double sr = 48000.0, twoPi = juce::MathConstants<double>::twoPi;

        const auto quiet = preampHarmonics (0.0f, 1000.0, 0.05f, true);
        check (quiet.h2 + quiet.h3 < 1.0e-4f, "73: clean at normal levels (-18 dBFS, 1 kHz)");
        const auto low = preampHarmonics (0.0f, 40.0, 0.5f, true), mid = preampHarmonics (0.0f, 1000.0, 0.5f, true);
        std::printf ("      +20 dBu, gain 0: 40 Hz 2nd %.4f %% 3rd %.4f %%, 1 kHz 3rd %.5f %%\n", low.h2 * 100.0f, low.h3 * 100.0f, mid.h3 * 100.0f);
        check (low.h3 > 0.0002f && low.h3 < 0.002f && low.h3 > 2.0f * low.h2, "73: 3rd dominant at 40 Hz, about 0.05 %");
        check (low.h3 > 10.0f * mid.h3, "73: the 3rd is a low-end thing (10x less at 1 kHz)");

        // Gain at -18 dBFS, 1 kHz: about unity (the original's +0.05 dB at this drive).
        {
            Preamp p;
            p.prepare (sr, 0.0f, true, true);
            double in2 = 0, out2 = 0;
            for (int i = 0; i < 48000; ++i)
            {
                const float x = 0.126f * (float) std::sin (twoPi * 1000.0 * i / sr);
                const float y = p.process (x, true, true);
                if (i >= 24000) { in2 += x * x; out2 += y * y; }
            }
            const float db = (float) (10.0 * std::log10 (out2 / in2));
            std::printf ("      gain at -18 dBFS, 1 kHz: %+.3f dB\n", db);
            check (std::abs (db - 0.05f) < 0.03f, "73: unity at normal levels");
        }

        // 6 dB past the rails: the positive half goes higher than the negative (a lopsided clip), within bounds.
        {
            Preamp p;
            p.prepare (sr, 0.0f, true, true);
            float hi = 0, lo = 0;
            bool finite = true;
            for (int i = 0; i < 48000; ++i)
            {
                const float y = p.process (2.0f * Preamp::clipLevel * (float) std::sin (twoPi * 1000.0 * i / sr), true, true);
                finite = finite && std::isfinite (y);
                if (i >= 24000) { hi = std::max (hi, y); lo = std::min (lo, y); }
            }
            std::printf ("      6 dB past the rails: +%.2f / %.2f (rails at %.2f)\n", hi, lo, Preamp::clipLevel);
            check (finite && hi > 1.2f * -lo && hi < 2.2f * Preamp::clipLevel && -lo > 0.5f * Preamp::clipLevel, "73: lopsided clip");
        }

        // Blocking: after 23 dB past the rails a quiet tone ducks out, then comes back.
        {
            Preamp p;
            p.prepare (sr, 0.0f, true, true);
            for (int i = 0; i < 24000; ++i)
                p.process (14.0f * Preamp::clipLevel * (float) std::sin (twoPi * 100.0 * i / sr), true, true);
            const auto probe = [&] (int samples)
            {
                double s = 0;
                for (int i = 0; i < samples; ++i)
                {
                    const float y = p.process (0.1f * (float) std::sin (twoPi * 2000.0 * i / sr), true, true);
                    s += y * std::sin (twoPi * 2000.0 * i / sr);
                }
                return (float) (2.0 * s / samples / 0.1);
            };
            probe (960);                        // the first 20 ms (the overload's own LF tail)
            const float early = probe (1920);   // 20 to 60 ms
            probe (16320);                      // to 400 ms
            const float late = std::abs (probe (4800));
            std::printf ("      quiet tone after a big overload: %.3f from 20 to 60 ms, %.3f after 400 ms\n", std::abs (early), late);
            check (std::abs (early) < 0.05f && late > 0.95f && late < 1.05f, "73: blocks after a big overload, then recovers");
        }

        // Through the engine: Oxide by default; switching to the 73 at normal level does not jump.
        SineRig r;
        r.e.preampColour->set (1.0f);
        auto& strip = *r.e.inputStrips[0];
        check (! strip.is73(), "preamp voice is Oxide by default");
        const auto copied = strip.copyableSettings();
        check (std::find (copied.begin(), copied.end(), strip.controls.preampType) != copied.end(), "preamp voice is copied with the strip");
        r.measure (1000.0f, 0.1f);
        strip.controls.preampType->set (1.0f);
        strip.takeInputPeak();
        r.run (1000.0f, 0.1f, 10);
        const float during = strip.takeInputPeak();
        r.run (1000.0f, 0.1f, 40);
        strip.takeInputPeak();
        r.run (1000.0f, 0.1f, 10);
        const float after = strip.takeInputPeak();
        std::printf ("      switching to the 73 at -20 dBFS: peak %.4f during, %.4f after\n", during, after);
        check (strip.is73() && std::abs (during - 0.1f) < 0.004f && std::abs (after - 0.1f) < 0.004f, "switching voices does not jump");
    }

    /** Steady-state output peak of a BusCompressor fed with the same sine on both sides. */
    struct BusCompRig
    {
        ParamSet params;
        BusCompressor bc { params };
        std::vector<float> l = std::vector<float> (512), r = std::vector<float> (512);
        double phase = 0.0;

        BusCompRig() { bc.prepare (48000.0); }

        float measure (float freq, float amp, int blocks = 400)
        {
            float pk = 0.0f;
            for (int k = 0; k < blocks; ++k)
            {
                for (size_t i = 0; i < l.size(); ++i)
                {
                    l[i] = r[i] = amp * (float) std::sin (phase);
                    phase += juce::MathConstants<double>::twoPi * freq / 48000.0;
                }
                bc.process (l.data(), r.data(), (int) l.size());
                if (k >= blocks - 20)
                    for (float x : l)
                        pk = juce::jmax (pk, std::abs (x));
            }
            return pk;
        }
    };

    void testBusCompressor()
    {
        std::puts ("Stereo bus compressor");
        {
            BusCompRig r;
            check (nearDb (r.measure (1000.0f, 0.5f) / 0.5f, 0.0f, 0.001f), "out (default): audio untouched");

            r.bc.in->set (1.0f);
            r.bc.ratio->set (3.0f);   // 4:1
            // -6 dBFS against the -18 dBFS threshold (knob at 0): 12 dB over at 4:1 -> 9 dB of reduction -> -15 dBFS.
            const float out = r.measure (1000.0f, 0.5f);
            const float gr = r.bc.takeGainReduction();
            std::printf ("      4:1, -6 dBFS in: %.1f dBFS out, %.1f dB reduction\n", toDb (out), gr);
            check (std::abs (toDb (out) + 15.0f) < 0.7f, "4:1 output level");
            check (std::abs (gr - 9.0f) < 0.7f, "gain reduction for the needle");

            r.bc.threshold->set (20.0f);   // knob +20 -> 0 dBFS threshold
            check (nearDb (r.measure (1000.0f, 0.25f) / 0.25f, 0.0f, 0.1f), "threshold knob at +20: -12 dBFS passes");

            r.bc.threshold->set (0.0f);
            r.bc.makeup->set (6.0f);
            const float withMakeup = r.measure (1000.0f, 0.5f);
            check (nearDb (withMakeup / out, 6.0f, 0.2f), "make up +6 dB");

            r.bc.release->set (5.0f);   // auto
            check (std::abs (toDb (r.measure (1000.0f, 0.5f) / withMakeup)) < 0.5f, "auto release settles to the same steady level");
        }
        {
            // Side-chain HPF: a 40 Hz bass line triggers far less reduction with the HPF at 185 Hz.
            BusCompRig a, b;
            for (auto* rig : { &a, &b })
            {
                rig->bc.in->set (1.0f);
                rig->bc.ratio->set (5.0f);   // 10:1
            }
            b.bc.hpf->set (5.0f);
            const float plain = a.measure (40.0f, 0.5f), filtered = b.measure (40.0f, 0.5f);
            std::printf ("      40 Hz at 10:1: %.1f dB reduction without HPF, %.1f dB with 185 Hz HPF\n",
                         toDb (0.5f / plain), toDb (0.5f / filtered));
            check (toDb (0.5f / filtered) < toDb (0.5f / plain) - 6.0f, "side-chain HPF lets the bass through");
        }
    }

    void testMasterSection()
    {
        std::puts ("Master: limiter, sub fader, aux and sub outputs");
        {
            SineRig r;
            r.e.inputStrips[0]->controls.trim->set (20.0f);   // drive main far over 0 dBFS
            r.run (1000.0f, 1.0f, 100);
            r.e.takeMainPeak (0);
            float pk = 0.0f;
            for (int k = 0; k < 50; ++k)
            {
                r.run (1000.0f, 1.0f, 1);
                for (float x : r.b.out[0])
                    pk = juce::jmax (pk, std::abs (x));
            }
            std::printf ("      +20 dB over: output peak %.2f dBFS\n", toDb (pk));
            check (pk <= AudioEngine::limiterCeiling + 1.0e-6f, "nothing gets past the -3 dBFS limiter");
            check (r.e.takeLimiting(), "limiter indicator");
        }
        {
            SineRig r;
            auto& c = r.e.inputStrips[0]->controls;
            c.main->set (0.0f);
            c.sub[0]->set (1.0f);
            r.e.subFader[0]->set (faderFor (-6.0f));
            check (nearDb (r.measure (1000.0f, 0.01f) / 0.01f, -6.0f, 0.05f), "sub 1 fader -6 dB");
        }
        {
            TestEngine e;
            e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1, 2, 3, 4, 5 }));
            mapOnly (e, 0, 0);
            auto& c = e.inputStrips[0]->controls;
            c.auxLevel[0]->set (1.0f);
            c.sub[1]->set (1.0f);
            e.setAuxOutput (0, 2);
            e.setSubOutput (1, 0, 4);
            e.setSubOutput (1, 1, 5);
            Buffers b (1, 6, 256);
            std::fill (b.in[0].begin(), b.in[0].end(), 0.1f);
            settle (e, b);
            check (near (b.out[2][200], 0.15f, 1.0e-3f), "aux 1 on interface output 3");
            check (near (b.out[3][200], 0.0f), "unassigned output 4 is silent");
            check (near (b.out[4][200], 0.1f * pan, 1.0e-3f) && near (b.out[5][200], 0.1f * pan, 1.0e-3f), "sub 2 on outputs 5/6");
        }
    }

    void testPatchBay()
    {
        using P = AudioEngine::Patch;
        std::puts ("Patch bay");
        const auto bit = [] (int source) { return std::uint64_t (1) << source; };

        TestEngine e;
        e.prepare (48000.0, channels ({ 0, 1 }), channels ({ 0, 1, 2 }));
        e.setInputSource (0, 0);
        e.setInputSource (1, 1);
        for (int c = 2; c < AudioEngine::numConsoleInputs; ++c)
            e.setInputSource (c, -1);
        for (auto* s : e.inputStrips)  s->controls.main->set (0.0f);   // listen to the return bank only
        for (auto* s : e.returnStrips) s->controls.main->set (0.0f);
        e.tape.characterOn = false;
        e.tape.arm[0]->set (1.0f);                                     // track 1 passes its input through
        e.tape.arm[1]->set (1.0f);
        Buffers b (2, 3, 256);
        std::fill (b.in[0].begin(), b.in[0].end(), 0.25f);
        std::fill (b.in[1].begin(), b.in[1].end(), 0.5f);

        const auto returnLevel = [&] (int r) { e.returnStrips[r]->takePeak(); settle (e, b); return e.returnStrips[r]->takePeak(); };

        const auto tapeLevel = [&] (int t) { e.tape.takeOutputPeak (t); settle (e, b); return e.tape.takeOutputPeak (t); };

        check (near (tapeLevel (0), 0.25f), "normalled: input 1 -> tape 1");
        check (returnLevel (0) == 0.0f, "armed track 1: the tape out normal to return 1 is open");

        // Channel 2's direct out into return strip in 1 breaks the tape 1 normal.
        e.setPatch (P::returnIn + 0, bit (P::channelOut + 1));
        check (near (returnLevel (0), 0.5f), "cable into return in 1 replaces tape out 1");

        // Two cables into one input are summed.
        e.setPatch (P::returnIn + 0, bit (P::channelOut + 0) | bit (P::channelOut + 1));
        check (near (returnLevel (0), 0.75f), "two cables into one input add up");

        // Channel 1 into tape in 2 breaks channel 2's normal to tape 2.
        e.setPatch (P::returnIn + 0, 0);
        e.setPatch (P::tapeIn + 1, bit (P::channelOut + 0));
        check (near (tapeLevel (1), 0.25f), "cable into tape in 2 replaces channel 2");
        e.setPatch (P::tapeIn + 1, 0);
        check (near (tapeLevel (1), 0.5f), "pulling the cable restores the normal");

        // Interface input 2 straight into tape in 1 breaks channel 1's normal; a cable adds to it.
        e.setInterfaceInput (P::tapeIn + 0, 1);
        check (near (tapeLevel (0), 0.5f), "interface input 2 -> tape in 1 replaces channel 1");
        e.setPatch (P::tapeIn + 0, bit (P::channelOut + 0));
        check (near (tapeLevel (0), 0.75f), "interface input and a cable into tape in 1 add up");
        e.setPatch (P::tapeIn + 0, 0);
        e.setInterfaceInput (P::tapeIn + 0, -1);
        check (near (tapeLevel (0), 0.25f), "unwiring the interface input restores the normal");

        // An interface input into a return strip in breaks the tape out normal.
        e.setInterfaceInput (P::returnIn + 1, 0);
        check (near (returnLevel (1), 0.25f), "interface input 1 -> return strip in 2 replaces tape out 2");
        e.setInterfaceInput (P::returnIn + 1, -1);

        // Channel strip ins are not normalled: a cable adds to the interface input.
        e.setPatch (P::channelIn + 1, bit (P::channelOut + 0));
        check (near (tapeLevel (1), 0.75f), "cable into channel strip in 2 adds to interface input 2");
        e.setPatch (P::channelIn + 1, 0);

        // Backwards patch: tape out 1 into channel strip in 3 (one block later), on to tape 3.
        e.tape.arm[2]->set (1.0f);
        e.setPatch (P::channelIn + 2, bit (P::tapeOut + 0));
        check (near (tapeLevel (2), 0.25f), "backwards patch (tape out 1 -> channel in 3) works");

        // Mono sub out = (L + R) / 2: channel 1 panned hard left into sub 1, patched into return in 4.
        e.setPatch (P::channelIn + 2, 0);
        auto& c1 = e.inputStrips[0]->controls;
        c1.sub[0]->set (1.0f);
        c1.pan->set (-1.0f);
        e.setPatch (P::returnIn + 3, bit (P::subOut + 0));
        check (near (returnLevel (3), 0.125f, 2.0e-3f), "sub 1 out is mono (L + R) / 2");

        // Main L patched back into a return (feedback-safe: main is off for every strip here).
        e.setPatch (P::returnIn + 4, bit (P::mainL));
        settle (e, b);
        check (std::isfinite (b.out[0][10]), "patching main back in stays stable");

        // Pull all cables: back to the default patch.
        e.setInterfaceInput (P::tapeIn + 0, 1);
        e.setInterfaceInput (P::interfaceOut + 2, 0);
        e.setInputSource (5, 0);
        e.resetPatchToDefault();
        bool noCables = true, noWires = true, oneToOne = true;
        for (int d = 0; d < P::numDestinations; ++d)
        {
            noCables = noCables && e.getPatch (d) == 0;
            if (d < P::channelIn || d >= P::channelIn + AudioEngine::numConsoleInputs)
                noWires = noWires && e.getInterfaceInput (d) < 0;
        }
        for (int c = 0; c < AudioEngine::numConsoleInputs; ++c)
            oneToOne = oneToOne && e.getInputSource (c) == c;
        check (noCables && noWires && oneToOne, "reset: no cables, no interface wires, channel strips 1 to 1");
        check (near (tapeLevel (0), 0.25f), "reset: the channel 1 -> tape 1 normal is back");
    }

    void testMainCables()
    {
        using P = AudioEngine::Patch;
        std::puts ("The main outs as cables on the patch bay");
        const auto& presets = PatchPreset::builtIn();
        TestEngine e;
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1, 2, 3 }));
        for (int c = 1; c < AudioEngine::numConsoleInputs; ++c)
            e.inputStrips[c]->controls.main->set (0.0f);
        Buffers b (1, 4, 256);
        std::fill (b.in[0].begin(), b.in[0].end(), 0.1f);
        const auto out = [&] (int o) { settle (e, b); return b.out[(size_t) o][200]; };
        const int out1 = P::interfaceOut, out2 = P::interfaceOut + 1, out3 = P::interfaceOut + 2;

        presets[0].recall (e);
        check (e.hasCable (P::mainL, out1) && e.hasCable (P::mainR, out2) && ! e.hasCable (P::mainL, out2), "1 to 1: Main L / R into interface outs 1 / 2");
        const float level = out (0);
        check (near (level, 0.1f * pan, 1.0e-3f) && near (out (1), level, 1.0e-3f), "the mix is there once, not doubled");

        e.toggleCable (P::mainL, out1);
        check (! e.hasCable (P::mainL, out1) && near (out (0), 0.0f) && near (out (1), level, 1.0e-3f), "pull Main L: output 1 is silent");
        check (! presets[0].matches (e), "no longer 1 to 1");
        e.toggleCable (P::mainL, out3);
        check (e.getMainOutput (0) == 2 && near (out (2), level, 1.0e-3f), "plug it into output 3: the main out moves there");
        check (! presets[0].matches (e), "Aux 1 is on output 3 too: not the 1 to 1 patch");
        presets[0].recall (e);
        check (presets[0].matches (e) && e.getMainOutput (0) == 2 && ! e.hasCable (P::auxOut, out3) && e.hasCable (P::auxOut + 1, P::interfaceOut + 3),
               "1 to 1 with the main out moved: it stays there, Aux 1 keeps off it");
        e.toggleCable (P::mainL, out1);
        check (near (out (0), level, 1.0e-3f) && near (out (2), level, 1.0e-3f), "a second cable feeds another output");
        e.pullCablesFrom (P::mainL);
        check (near (out (0), 0.0f) && near (out (2), 0.0f) && e.getMainCable (0) == -1, "pull all of Main L's");
        e.pullCablesInto (out2);
        check (near (out (1), 0.0f) && e.getMainCable (1) == -1, "pull the cable out of output 2");
        auto unplugged = PatchPreset::capture (e);
        presets[0].recall (e);
        check (near (out (2), level, 1.0e-3f) && near (out (1), level, 1.0e-3f) && presets[0].matches (e), "1 to 1 plugs the mains back in where they were");
        unplugged.name = "A";
        PatchPreset::fromVar (unplugged.toVar())->recall (e);
        check (near (out (2), 0.0f) && near (out (1), 0.0f) && unplugged.matches (e), "your own patch remembers the mains");
        e.setMainOutput (0, 0);
        check (near (out (0), level, 1.0e-3f), "choosing a main out in Audio device plugs it back in");

        // The auxes on the outputs after the mains.
        presets[0].recall (e);
        bool auxes = true;
        for (int a = 0; a < Config::numAux; ++a)
            auxes = auxes && e.getPatch (P::interfaceOut + 2 + a) == PatchMask::bit (P::auxOut + a);
        check (auxes && ! e.getPatch (P::interfaceOut + 10).any(), "1 to 1: Aux 1-8 on interface outs 3-10");
        e.inputStrips[0]->controls.auxLevel[1]->set (1.0f);
        const float aux2 = out (3);
        check (aux2 > 0.05f && near (b.out[2][200], 0.0f), "a send to Aux 2 comes out of output 4");
        e.setMonitorOutput (0, 2);
        e.setAuxOutput (1, 3);
        presets[0].recall (e);
        check (! e.getPatch (out3).any() && presets[0].matches (e), "an output the monitors are on is left to them");
        check (near (out (3), aux2, 1.0e-3f), "an aux already mapped to its output is there once");
        e.setMonitorOutput (0, -1);
        e.setAuxOutput (1, -1);
        e.inputStrips[0]->controls.auxLevel[1]->set (0.0f);

        presets[1].recall (e);
        presets[2].recall (e);
        e.setInputSource (0, 0);
        check (! e.hasCable (P::mainL, out1) && e.hasCable (P::tapeOut, out1), "External Mix: the tape has the output, not Main L");
        e.pullCablesInto (out1);
        check (! e.hasCable (P::mainL, out1) && near (out (0), 0.0f), "pull the tape's cable: the output is silent, the mains stay out");
        e.setMainOutput (0, 20);
        e.setMainOutput (1, 21);
        for (int k : { 2, 3 })
        {
            presets[(size_t) k].recall (e);
            check (e.getMainCable (0) < 0 && e.getMainCable (1) < 0 && presets[(size_t) k].matches (e), (presets[(size_t) k].name + ": no main cables, wherever the mains are").toRawUTF8());
        }
        e.setMainOutput (0, 0);
        e.setMainOutput (1, 1);
        presets[0].recall (e);
        check (e.getMainOutput (0) == 0 && e.getMainOutput (1) == 1, "and 1 to 1 after it as before");
    }

    void testPatchPresets()
    {
        using P = AudioEngine::Patch;
        std::puts ("Patch presets");
        const auto& presets = PatchPreset::builtIn();
        const auto& oneToOne = presets[0]; const auto& straightToTape = presets[1];
        const auto& externalMix = presets[2]; const auto& justTape = presets[3];

        TestEngine e;
        e.prepare (48000.0, channels ({ 0, 1 }), channels ({ 0, 1, 2 }));
        e.tape.characterOn = false;
        for (int t = 0; t < 3; ++t)
            e.tape.arm[t]->set (1.0f);
        Buffers b (2, 3, 256);
        std::fill (b.in[0].begin(), b.in[0].end(), 0.1f);
        std::fill (b.in[1].begin(), b.in[1].end(), 0.2f);
        const auto tapeLevel = [&] (int t) { e.tape.takeOutputPeak (t); settle (e, b); return e.tape.takeOutputPeak (t); };
        const auto inputLevel = [&] (int c) { e.inputStrips[c]->takePeak(); settle (e, b); return e.inputStrips[c]->takePeak(); };
        const auto out = [&] (int o) { return b.out[(size_t) o][200]; };

        oneToOne.recall (e);
        check (oneToOne.matches (e), "1 to 1 recalled");
        settle (e, b);
        const float mainLevel = out (0);
        check (mainLevel > 0.05f, "1 to 1: the mix is on output 1");

        // The talkback mic is not a preset's business.
        e.setInterfaceInput (P::talkbackIn, 1);
        straightToTape.recall (e);
        check (straightToTape.matches (e) && ! oneToOne.matches (e) && e.getInterfaceInput (P::talkbackIn) == 1, "Straight To Tape recalled, talkback mic kept");
        check (near (tapeLevel (0), 0.1f) && near (tapeLevel (1), 0.2f), "Straight To Tape: inputs on their tracks");
        check (inputLevel (0) == 0.0f, "Straight To Tape: the input strips are out of the way");
        e.oscLevel->set (0.0f);
        e.setPatch (P::channelIn, PatchMask::bit (P::oscillator));   // something in the mix
        check (inputLevel (0) > 0.1f && near (out (0), 0.0f) && near (out (1), 0.0f), "Straight To Tape: the mix goes nowhere");
        e.setPatch (P::channelIn, 0);
        check (! e.getPatch (P::returnIn).any() && e.getMainOutput (0) == 0, "Straight To Tape: no cables to the returns, the main output mapping is kept");
        {
            const auto folder = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("Oxide3216TestMains");
            folder.deleteRecursively();
            TestEngine other;
            other.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
            Session::save (other, folder);   // another song, with its mains
            Session::save (e, folder.getChildFile ("b"));
            check (Session::load (other, nullptr, folder.getChildFile ("b")).ok && straightToTape.matches (other), "the session keeps the mains pulled");
            check (Session::load (other, nullptr, folder).ok && other.hasCable (P::mainL, P::interfaceOut), "the next song has its mains");
            folder.deleteRecursively();
        }

        externalMix.recall (e);
        check (inputLevel (0) > 0.05f, "External Mix: inputs on the input strips");
        const float t1 = tapeLevel (0), t2 = tapeLevel (1);
        settle (e, b);
        check (t1 > 0.05f && near (out (0), t1, 1.0e-3f) && near (out (1), t2, 1.0e-3f) && near (out (2), 0.0f),
               "External Mix: tape 1 to 1 on the outputs, no mix on top");
        check (e.getMainOutput (0) == 0 && e.getMainOutput (1) == 1, "External Mix: the main output mapping is kept");

        justTape.recall (e);
        settle (e, b);
        check (near (out (0), 0.1f, 1.0e-3f) && near (out (1), 0.2f, 1.0e-3f) && inputLevel (0) == 0.0f, "Just Tape: in and out 1 to 1 through the tape");

        bool returnsFree = true;
        for (int r = 0; r < Config::numReturnStrips; ++r)
            returnsFree = returnsFree && ! e.getPatch (P::returnIn + r).any();
        check (returnsFree, "Just Tape: no cables to the returns");

        // Pulling the last cable gives the output back to the mix.
        e.setPatch (P::interfaceOut, 0);
        check (! e.isDirectOut (0) && e.isDirectOut (1), "an emptied interface out is the console's again");
        oneToOne.recall (e);
        settle (e, b);
        check (near (out (0), mainLevel, 1.0e-3f) && oneToOne.matches (e), "back to 1 to 1: the mix is back");

        // Your own: round trip through the settings text.
        e.setPatch (P::returnIn + 5, PatchMask::bit (P::auxOut + 2));
        e.setPatch (P::interfaceOut + 2, PatchMask::bit (P::tapeOut + 4));
        e.setDirectOut (2, true);
        e.setInputSource (3, 9);
        std::vector<PatchPreset> mine { PatchPreset::capture (e) };
        mine[0].name = PatchPreset::uniqueName ({}, "just tape");
        check (mine[0].name == "just tape 2", "a saved patch can't take a built-in name");
        const auto back = PatchPreset::listFromVar (juce::JSON::parse (juce::JSON::toString (PatchPreset::listToVar (mine))));
        oneToOne.recall (e);
        check (back.size() == 1 && back[0].name == "just tape 2" && ! back[0].matches (e), "saved patch read back");
        back[0].recall (e);
        check (back[0].matches (e) && e.getPatch (P::returnIn + 5).test (P::auxOut + 2) && e.isDirectOut (2)
               && e.getInputSource (3) == 9 && e.getInterfaceInput (P::talkbackIn) == 1, "saved patch recalled whole");
        oneToOne.recall (e);

        // Patch presets and console scenes are two separate things.
        auto* fader = e.inputStrips[0]->controls.fader;
        fader->set (40.0f);
        e.scenes.store (0, "A");
        check (! juce::JSON::toString (e.scenes.toVar()).containsIgnoreCase ("patch"), "a scene holds nothing of the patch");
        fader->set (70.0f);
        justTape.recall (e);
        check (fader->get() == 70.0f, "a patch preset leaves the faders alone");
        e.scenes.recall (0);
        for (int i = 0; i < 20; ++i)
            settle (e, b);
        check (justTape.matches (e), "recalling a scene leaves the patch alone");

        // A MIDI instrument keeps its input; moving it away brings back the new patch, not the old one.
        oneToOne.recall (e);
        const int slot = e.midi.addTrack();
        e.routeInstrument (slot, { Midi::Route::tape, 2 });
        check (oneToOne.matches (e), "an instrument's routing is not part of the patch");
        justTape.recall (e);
        check (justTape.matches (e) && e.getInstrumentRoute (slot).kind == Midi::Route::tape, "an instrument stays routed through a recall");
        e.routeInstrument (slot, {});
        check (justTape.matches (e) && e.getInterfaceInput (P::tapeIn + 2) == 2, "unrouting it gives the input to the recalled patch");

        // With the session.
        const auto folder = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("Oxide3216TestPatch");
        folder.deleteRecursively();
        check (Session::save (e, folder).ok, "session saved");
        TestEngine other;
        other.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        other.setInterfaceInput (P::talkbackIn, 6);
        check (Session::load (other, nullptr, folder).ok && justTape.matches (other) && other.getInterfaceInput (P::talkbackIn) == 6,
               "the session brings its whole patch back, not the talkback mic");
        // A session from before the wiring was saved.
        const auto json = folder.getChildFile ("session.json");
        auto old = juce::JSON::parse (json);
        old.getDynamicObject()->removeProperty ("patchWires");
        old.getDynamicObject()->removeProperty ("directOuts");
        old.getDynamicObject()->setProperty ("patch", juce::Array<juce::var>());
        json.replaceWithText (juce::JSON::toString (old));
        check (Session::load (other, nullptr, folder).ok && other.getInputSource (0) == 0 && other.getInputSource (15) == 15 && other.getInterfaceInput (P::tapeIn) < 0,
               "an older session after a straight to tape one has its inputs 1 to 1");
        other.setInputSource (0, 5);
        check (Session::load (other, nullptr, folder).ok && other.getInputSource (0) == 5, "an older session keeps the input wiring in use");
        folder.deleteRecursively();
    }

    /** Stand-in for a VST3: gain plus a fixed latency (a pure delay), optionally with a mono input. */
    struct TestPlugin : juce::AudioProcessor
    {
        TestPlugin (float g, int latencySamples, bool monoIn = false)
            : AudioProcessor (BusesProperties().withInput ("In", monoIn ? juce::AudioChannelSet::mono() : juce::AudioChannelSet::stereo(), true)
                                               .withOutput ("Out", juce::AudioChannelSet::stereo(), true)),
              gain (g), delay (latencySamples), mono (monoIn)
        {
            setLatencySamples (delay);
        }

        bool isBusesLayoutSupported (const BusesLayout& l) const override
        {
            return l.getMainInputChannelSet() == (mono ? juce::AudioChannelSet::mono() : juce::AudioChannelSet::stereo())
                && l.getMainOutputChannelSet() == juce::AudioChannelSet::stereo();
        }

        void prepareToPlay (double, int) override { lines.assign (2, std::vector<float> ((size_t) delay + 1, 0.0f)); pos = 0; }
        void releaseResources() override {}

        void processBlock (juce::AudioBuffer<float>& b, juce::MidiBuffer&) override
        {
            const int n = b.getNumSamples();
            for (int i = 0; i < n; ++i)
            {
                float in[2] = { b.getSample (0, i), mono ? b.getSample (0, i) : b.getSample (1, i) };
                for (int c = 0; c < 2; ++c)
                {
                    auto& line = lines[(size_t) c];
                    line[(size_t) pos] = in[c];
                    b.setSample (c, i, gain * line[(size_t) ((pos + 1) % (int) line.size())]);
                }
                pos = (pos + 1) % (delay + 1);
            }
        }

        const juce::String getName() const override { return "Test plugin"; }
        double getTailLengthSeconds() const override { return 0.0; }
        bool acceptsMidi() const override { return false; }
        bool producesMidi() const override { return false; }
        juce::AudioProcessorEditor* createEditor() override { return nullptr; }
        bool hasEditor() const override { return false; }
        int getNumPrograms() override { return 1; }
        int getCurrentProgram() override { return 0; }
        void setCurrentProgram (int) override {}
        const juce::String getProgramName (int) override { return {}; }
        void changeProgramName (int, const juce::String&) override {}
        void getStateInformation (juce::MemoryBlock& m) override { m.append (&gain, sizeof (gain)); }
        void setStateInformation (const void* d, int size) override { if (size == sizeof (gain)) std::memcpy (&gain, d, sizeof (gain)); }

        float gain;
        const int delay;
        const bool mono;
        std::vector<std::vector<float>> lines;
        int pos = 0;
    };

    juce::PluginDescription testDescription (const juce::String& name)
    {
        juce::PluginDescription d;
        d.name = name;
        d.pluginFormatName = "Test";
        return d;
    }

    /** Sends one click into interface input 1 and records main L for `blocks` blocks. */
    std::vector<float> clickResponse (AudioEngine& e, int blocks)
    {
        Buffers b (1, 2, 256);
        std::vector<float> out;
        for (int k = 0; k < blocks; ++k)
        {
            std::fill (b.in[0].begin(), b.in[0].end(), 0.0f);
            if (k == 2)
                b.in[0][10] = 0.25f;   // quiet enough that doubled paths stay under the -3 dBFS limiter
            b.run (e);
            out.insert (out.end(), b.out[0].begin(), b.out[0].end());
        }
        return out;
    }

    std::vector<int> peaksAbove (const std::vector<float>& x, float threshold)
    {
        std::vector<int> idx;
        for (size_t i = 0; i < x.size(); ++i)
            if (std::abs (x[i]) > threshold)
                idx.push_back ((int) i);
        return idx;
    }

    void testDelayCompensationOutputs()
    {
        std::puts ("Plugin delay compensation: aux and sub outputs stay in step with main; off: nothing waits");
        using P = AudioEngine::Patch;
        TestEngine e;
        // Outputs: main 1/2, aux 1 on 3, sub 1 on 4/5.
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1, 2, 3, 4 }), 0);
        mapOnly (e, 0, 0);
        e.setAuxOutput (0, 2);
        e.setSubOutput (0, 0, 3);
        e.setSubOutput (0, 1, 4);
        auto& s = *e.inputStrips[0];
        s.controls.auxLevel[0]->set (0.5f);   // a cue send
        s.controls.sub[0]->set (1.0f);
        e.subInserts[0]->setSlot (0, std::make_unique<TestPlugin> (1.0f, 100), testDescription ("Delay 100"));

        // An impulse at sample 10 of block 2; the first output sample above the threshold on each output.
        const auto arrivals = [&e] ()
        {
            Buffers b (1, 5, 256);
            std::array<int, 5> first;
            first.fill (-1);
            for (int k = 0; k < 12; ++k)
            {
                std::fill (b.in[0].begin(), b.in[0].end(), 0.0f);
                if (k == 2)
                    b.in[0][10] = 0.25f;
                b.run (e);
                for (int o = 0; o < 5; ++o)
                    for (int i = 0; i < b.n && first[(size_t) o] < 0; ++i)
                        if (std::abs (b.out[(size_t) o][(size_t) i]) > 0.02f)
                            first[(size_t) o] = k * b.n + i;
            }
            return first;
        };
        arrivals();   // the chain reports its latency
        auto at = arrivals();
        std::printf ("      main %d, aux 1 out %d, sub 1 out %d\n", at[0], at[2], at[3]);
        const int expected = 2 * 256 + 10 + 100;
        check (at[0] == expected && at[2] == expected && at[3] == expected, "main, the aux cue and the sub out all arrive together");

        e.pdcOn->set (0.0f);
        arrivals();
        at = arrivals();
        std::printf ("      compensation off: main %d, aux 1 out %d, sub 1 out %d\n", at[0], at[2], at[3]);
        check (at[0] == 2 * 256 + 10 && at[2] == 2 * 256 + 10 && at[3] == expected, "off: the dry paths don't wait (the sub plugin is late)");
        check (e.getPluginLatency() == 0, "off: overdubs aren't shifted for the bus plugins");
        juce::ignoreUnused (P::mainL);
    }

    void testInserts()
    {
        std::puts ("Insert slots, aux returns, latency compensation");
        {
            SineRig r;
            r.e.masterInserts.setSlot (0, std::make_unique<TestPlugin> (0.5f, 0), testDescription ("Half"));
            check (nearDb (r.measure (1000.0f, 0.1f) / 0.1f, -6.02f, 0.05f), "master insert (gain 0.5) halves the output");
            r.e.masterInserts.setBypassed (0, true);
            check (nearDb (r.measure (1000.0f, 0.1f) / 0.1f, 0.0f, 0.05f), "bypass passes audio untouched");
            r.e.masterInserts.setBypassed (0, false);
            r.e.masterInserts.clearSlot (0);
            check (nearDb (r.measure (1000.0f, 0.1f) / 0.1f, 0.0f, 0.05f), "empty slot passes audio untouched");
        }
        {
            // Strip 1 feeds main directly AND through sub 1, which has a 100-sample plugin on it.
            TestEngine e;
            e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }), 0);
            mapOnly (e, 0, 0);
            e.inputStrips[0]->controls.sub[0]->set (1.0f);
            e.subInserts[0]->setSlot (0, std::make_unique<TestPlugin> (1.0f, 100), testDescription ("Delay 100"));
            clickResponse (e, 4);   // let the chain report its latency
            const auto out = clickResponse (e, 12);
            const auto p = peaksAbove (out, 0.1f);
            std::printf ("      sub plugin latency 100: click arrives at %s (plugin latency now %d)\n",
                         p.size() == 1 ? juce::String (p[0]).toRawUTF8() : "several places", e.getPluginLatency());
            for (auto i : p) std::printf ("      peak at %d = %.4f\n", i, out[(size_t) i]);
            check (p.size() == 1 && near (out[(size_t) p[0]], 0.25f * 2.0f * pan, 1.0e-3f), "direct and sub paths line up (one click, double height)");
            check (p.size() == 1 && p[0] == 2 * 256 + 10 + 100, "everything is delayed by the slowest chain (100 samples)");
            check (e.getPluginLatency() == 100 && e.tape.getLatency() >= 100, "overdub compensation includes the plugin delay");
        }
        {
            // Aux 1 send with a 64-sample "reverb" on the return.
            TestEngine e;
            e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }), 0);
            mapOnly (e, 0, 0);
            e.inputStrips[0]->controls.auxLevel[0]->set (1.0f);   // send x 1.5
            auto silent = peaksAbove (clickResponse (e, 12), 0.1f);
            check (silent.size() == 1, "aux not assigned to main: the send is not added to main");

            e.auxInserts[0]->setSlot (0, std::make_unique<TestPlugin> (1.0f, 64), testDescription ("Verb"));
            e.auxMain[0]->set (1.0f);
            clickResponse (e, 4);
            const auto out = clickResponse (e, 12);
            const auto p = peaksAbove (out, 0.1f);
            check (p.size() == 1 && near (out[(size_t) p[0]], 0.25f * (pan + 1.5f), 1.0e-3f), "aux return lines up with the dry signal");

            e.auxReturnPan[0]->set (-1.0f);
            clickResponse (e, 8);
            const auto left = clickResponse (e, 12);
            check (near (left[2 * 256 + 10 + 64], 0.25f * (pan + 1.5f), 1.0e-3f), "return panned left: the left side keeps the whole return");

            e.auxReturnPan[0]->set (1.0f);
            clickResponse (e, 8);   // let the left side of the return glide down
            const auto quiet = clickResponse (e, 12);
            check (near (quiet[2 * 256 + 10 + 64], 0.25f * pan, 1.0e-3f), "return panned right: only the (compensated) dry click on the left");

            // Solo: the soloed strip is heard with its effect, in step; a strip that isn't soloed stays out of it.
            e.auxReturnPan[0]->set (0.0f);
            e.inputStrips[0]->controls.solo->set (1.0f);
            clickResponse (e, 8);
            const auto soloed = clickResponse (e, 12);
            const auto ps = peaksAbove (soloed, 0.1f);
            check (ps.size() == 1 && ps[0] == p[0] && near (soloed[(size_t) ps[0]], 0.25f * (pan + 1.5f), 1.0e-3f),
                   "solo: the strip's aux send comes back through the effect, lined up with the dry signal");
            e.inputStrips[0]->controls.solo->set (0.0f);
            e.inputStrips[1]->controls.solo->set (1.0f);   // a silent strip soloed instead
            clickResponse (e, 8);
            check (peaksAbove (clickResponse (e, 12), 0.01f).empty(), "solo elsewhere: an unsoloed strip's send is not heard through the effect");
            e.inputStrips[1]->controls.solo->set (0.0f);
        }
        {
            // A plugin with a mono input on the stereo master: gets (L+R)/2, output on both sides.
            TestEngine e;
            e.inputStrips[0]->controls.pan->set (-1.0f);
            e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }), 0);
            mapOnly (e, 0, 0);
            e.masterInserts.setSlot (0, std::make_unique<TestPlugin> (1.0f, 0, true), testDescription ("Mono"));
            Buffers b (1, 2, 256);
            std::fill (b.in[0].begin(), b.in[0].end(), 0.4f);
            settle (e, b);
            check (near (b.out[0][100], 0.2f, 1.0e-3f) && near (b.out[1][100], 0.2f, 1.0e-3f), "mono-input plugin: (L+R)/2 in, both sides out");
        }
        {
            InsertChain chain ("Test");
            chain.prepare (48000.0, 512);
            chain.setSlot (0, std::make_unique<TestPlugin> (0.5f, 0), testDescription ("A"));
            chain.setSlot (2, std::make_unique<TestPlugin> (2.0f, 0), testDescription ("B"));
            chain.moveSlot (2, 1);
            check (chain.getDescription (1).name == "B" && chain.getDescription (2).name.isEmpty(), "move a plugin up");
            const auto xml = chain.toXml();
            check (xml->getNumChildElements() == 2 && xml->getChildElement (1)->getIntAttribute ("index") == 1, "chain saves its slots");

            // The FX light follows the chain even when nothing processes it (e.g. an aux off main).
            check (chain.isActive(), "a chain with plugins is active before any audio");
            chain.setBypassed (0, true);
            chain.setBypassed (1, true);
            check (! chain.isActive(), "every plugin bypassed: not active");
            chain.setBypassed (0, false);
            chain.clearAll();
            check (! chain.isActive() && chain.getLatency() == 0, "emptied without processing: not active");
        }
    }

    void testBusAssignsAndAuxLinks()
    {
        std::puts ("Sub and aux main assigns, linked aux pairs");
        const auto rig = [] (TestEngine& e, Buffers& b)
        {
            e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1, 2, 3 }));
            mapOnly (e, 0, 0);
            e.inputStrips[0]->controls.main->set (0.0f);
            std::fill (b.in[0].begin(), b.in[0].end(), 0.1f);
        };
        {
            TestEngine e;
            Buffers b (1, 4, 256);
            rig (e, b);
            e.inputStrips[0]->controls.sub[0]->set (1.0f);
            e.setSubOutput (0, 0, 2);
            settle (e, b);
            check (near (b.out[0][200], 0.1f * pan, 1.0e-3f), "sub 1 reaches main (assigned by default)");
            e.subMain[0]->set (0.0f);
            settle (e, b);
            check (near (b.out[0][200], 0.0f) && near (b.out[1][200], 0.0f), "sub 1 unassigned: nothing on main");
            check (near (b.out[2][200], 0.1f * pan, 1.0e-3f), "sub 1 unassigned still feeds its output");
        }
        {
            TestEngine e;
            Buffers b (1, 4, 256);
            rig (e, b);
            e.inputStrips[0]->controls.auxLevel[0]->set (1.0f);
            e.setAuxOutput (0, 2);
            settle (e, b);
            check (near (b.out[0][200], 0.0f) && near (b.out[2][200], 0.15f, 1.0e-3f), "aux 1 not assigned to main by default; its output still works");
            e.auxMain[0]->set (1.0f);
            settle (e, b);
            check (near (b.out[0][200], 0.15f, 1.0e-3f) && near (b.out[1][200], 0.15f, 1.0e-3f), "aux 1 assigned: the return reaches main without a plugin");
            e.auxMain[0]->set (0.0f);
            settle (e, b);
            check (near (b.out[0][200], 0.0f) && near (b.out[2][200], 0.15f, 1.0e-3f), "aux 1 unassigned again: only its output");
        }
        {
            TestEngine e;
            Buffers b (1, 4, 256);
            rig (e, b);
            auto& c = e.inputStrips[0]->controls;
            c.auxLevel[1]->set (0.9f);
            e.setAuxLink (0, true);
            check (c.auxLevel[1]->get() == 0.5f && e.returnStrips[5]->controls.auxLevel[1]->get() == 0.5f, "linking centres every channel's pan (A2 knob)");
            e.auxMaster[0]->set (faderFor (-6.0f));
            e.auxMain[1]->set (1.0f);
            check (e.auxMaster[1]->get() == e.auxMaster[0]->get() && e.auxMain[0]->on(), "linked masters and main assigns move together");
            e.auxMaster[0]->set (80.0f);
            e.auxMain[0]->set (0.0f);

            e.setAuxOutput (0, 2);
            e.setAuxOutput (1, 3);
            c.auxLevel[0]->set (1.0f);
            c.auxLevel[1]->set (0.0f);
            settle (e, b);
            check (near (b.out[2][200], 0.15f, 1.0e-3f) && near (b.out[3][200], 0.0f, 1.0e-4f), "stereo send panned left: all on A1");
            c.auxLevel[1]->set (1.0f);
            settle (e, b);
            check (near (b.out[2][200], 0.0f, 1.0e-4f) && near (b.out[3][200], 0.15f, 1.0e-3f), "stereo send panned right: all on A2");
            c.auxLevel[1]->set (0.5f);
            settle (e, b);
            check (near (b.out[2][200], 0.15f * pan, 1.0e-3f) && near (b.out[3][200], 0.15f * pan, 1.0e-3f), "stereo send centred: -3 dB each side");

            // One stereo chain (A1's) for the pair; A2's own return stays out of the mix.
            e.auxInserts[0]->setSlot (0, std::make_unique<TestPlugin> (0.5f, 0), testDescription ("Half"));
            e.auxInserts[1]->setSlot (0, std::make_unique<TestPlugin> (4.0f, 0), testDescription ("Idle"));
            e.auxMain[0]->set (1.0f);
            c.auxLevel[1]->set (1.0f);
            settle (e, b);
            check (near (b.out[0][200], 0.0f, 1.0e-4f) && near (b.out[1][200], 0.075f, 1.0e-3f), "linked return: A1+A2 through one stereo chain, right stays right");

            e.auxInserts[0]->setSlot (1, std::make_unique<TestPlugin> (1.0f, 0, true), testDescription ("Mono"));
            check (e.auxInserts[0]->isStereoRefused (1), "a mono-input plugin is left out of a linked pair");
            const auto notStereo = e.setAuxLink (0, false);
            check (notStereo.isEmpty() && ! e.auxInserts[0]->isStereoRefused (1) && ! e.auxInserts[0]->isStereoOnly(), "unlinking takes it back in");
            check (e.setAuxLink (0, true).contains ("Mono"), "relinking reports it");
        }
        {
            // Linked channels 1+2 panned hard left/right, then aux pair 1+2 linked: the sends are stereo too.
            TestEngine e;
            auto& a = e.inputStrips[0]->controls;
            auto& b = e.inputStrips[1]->controls;
            e.inputLinks.link (0, 1);
            a.pan->set (-1.0f);
            check (b.pan->get() == 1.0f, "linked channels: main pans mirror");
            e.setAuxLink (0, true);
            check (a.auxLevel[1]->get() == 0.0f && b.auxLevel[1]->get() == 1.0f, "linking the aux pair starts each aux pan at the main pan");
            a.auxLevel[1]->set (0.2f);
            check (near (b.auxLevel[1]->get(), 0.8f), "linked channels: aux pans mirror");
            b.auxLevel[1]->set (0.4f);
            check (near (a.auxLevel[1]->get(), 0.6f), "either channel moves the other the opposite way");
            a.auxLevel[0]->set (0.7f);
            check (b.auxLevel[0]->get() == 0.7f, "aux send levels still move together");
            e.setAuxLink (0, false);
            a.auxLevel[1]->set (0.3f);
            check (b.auxLevel[1]->get() == 0.3f, "aux pair unlinked: A2 is a send level again and copies straight");
        }
    }

    void testPunchAndLoop()
    {
        std::puts ("Tape: auto-punch and loop");
        TestEngine e;
        e.inputStrips[0]->controls.main->set (0.0f);   // hear tape (return 1) only
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }), 0);
        mapOnly (e, 0, 0);
        auto& tape = e.tape;
        tape.characterOn = false;
        e.setPatch (AudioEngine::Patch::returnIn + 0, std::uint64_t (1) << (AudioEngine::Patch::tapeOut + 0));   // armed: normal open

        // An old take on track 1: 0.5 everywhere.
        std::vector<float> old (48000, 0.5f);
        tape.loadTrack (0, old.data(), (juce::int64) old.size());
        tape.setLength ((juce::int64) old.size());

        // Punch in at 10000, out at 20000, playing a new take of 0.25 from the start.
        tape.setInPoint (10000);
        tape.setOutPoint (20000);
        tape.punchOn = true;
        tape.arm[0]->set (1.0f);
        tape.setRecordEnabled (true);
        tape.service();
        tape.play();
        Buffers b (1, 2, 500);
        std::fill (b.in[0].begin(), b.in[0].end(), 0.25f);
        float heardBefore = 0.0f, heardDuring = 0.0f;
        for (int k = 0; k < 96; ++k)   // 48000 samples
        {
            tape.service();
            b.run (e);
            if (k == 10) heardBefore = b.out[0][250] / pan;   // around sample 5250
            if (k == 30) heardDuring = b.out[0][250] / pan;   // around sample 15250
        }
        tape.stop();
        tape.setRecordEnabled (false);
        tape.arm[0]->set (0.0f);

        std::vector<float> got (48000);
        tape.readTrack (0, 0, got.data(), 48000);
        check (got[9999] == 0.5f && got[20000] == 0.5f && got[47999] == 0.5f, "nothing outside In..Out was touched");
        check (got[10480] == 0.25f && got[15000] == 0.25f && got[19519] == 0.25f, "the new take fills the region between the fades");
        constexpr int fade = 480;   // 10 ms at 48 kHz
        std::printf ("      punch-in fade: %.3f at the In point, %.3f halfway, %.3f after 10 ms\n",
                     got[10000], got[10000 + fade / 2], got[10000 + fade]);
        check (near (got[10000], 0.5f, 1.0e-3f) && near (got[10000 + fade / 2], 0.375f, 0.01f) && near (got[19999], 0.5f, 1.0e-3f),
               "10 ms crossfades at punch-in and punch-out");
        float maxStep = 0.0f;
        for (int i = 9990; i < 20010; ++i)
            maxStep = juce::jmax (maxStep, std::abs (got[(size_t) i + 1] - got[(size_t) i]));
        check (maxStep < 0.002f, "no jumps at the punch points (smooth)");
        check (near (heardBefore, 0.5f) && near (heardDuring, 0.25f), "armed track plays the old take before the punch, the input during it");

        // Loop: a ramp on track 2, In 1000, Out 3000.
        std::vector<float> ramp (8000);
        for (size_t i = 0; i < ramp.size(); ++i)
            ramp[i] = (float) i / 8000.0f;
        tape.loadTrack (1, ramp.data(), (juce::int64) ramp.size());
        tape.setLength (48000);
        for (int r = 0; r < Config::numReturnStrips; ++r)
            e.returnStrips[r]->controls.main->set (r == 1 ? 1.0f : 0.0f);
        tape.punchOn = false;
        tape.setInPoint (1000);
        tape.setOutPoint (3000);
        tape.loopOn = true;
        tape.locate (0);
        std::fill (b.in[0].begin(), b.in[0].end(), 0.0f);
        settle (e, b);   // let the return strip mutes settle (tape not rolling yet)
        tape.locate (0);
        tape.play();
        std::vector<float> stream;
        for (int k = 0; k < 12; ++k)   // 6000 samples
        {
            b.run (e);
            stream.insert (stream.end(), b.out[0].begin(), b.out[0].end());
        }
        tape.stop();
        check (near (stream[2999] / pan, ramp[2999]) && near (stream[3000] / pan, ramp[1000]) && near (stream[5000] / pan, ramp[1000]),
               "loop jumps from Out back to In on the exact sample");
        check (tape.getPosition() == 1000 + (6000 - 3000) % 2000, "position after looping");
        tape.loopOn = false;
    }

    /** Clicks every 4800 samples on track 1, played back: how much the click positions wander. */
    int wowWander (int speedIndex, bool wowOn)
    {
        TestEngine e;
        e.inputStrips[0]->controls.main->set (0.0f);
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }), 0);
        mapOnly (e, 0, 0);
        e.tape.speed->set ((float) speedIndex);
        e.tape.wowFlutter->set (wowOn ? 1.0f : 0.0f);
        std::vector<float> clicks (48000 * 4, 0.0f);
        for (size_t i = 2400; i < clicks.size(); i += 4800)
            clicks[i] = 0.5f;
        e.tape.loadTrack (0, clicks.data(), (juce::int64) clicks.size());
        e.tape.setLength ((juce::int64) clicks.size());
        e.tape.play();

        Buffers b (1, 2, 480);
        std::vector<float> stream;
        for (int k = 0; k < 400; ++k)
        {
            b.run (e);
            stream.insert (stream.end(), b.out[0].begin(), b.out[0].end());
        }

        int lo = 1 << 30, hi = -(1 << 30);
        for (size_t c = 2400; c + 4800 < stream.size(); c += 4800)
        {
            size_t best = c;
            for (size_t i = c; i < c + 200; ++i)
                if (std::abs (stream[i]) > std::abs (stream[best]))
                    best = i;
            lo = juce::jmin (lo, (int) (best - c));
            hi = juce::jmax (hi, (int) (best - c));
        }
        return hi - lo;
    }

    void testWinding()
    {
        std::puts ("Tape: rewind and fast forward wind up and brake like a real transport");
        TestEngine e;
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }), 0);
        auto& tape = e.tape;
        Buffers b (1, 2, 480);   // 10 ms blocks
        const double sr = 48000.0;
        const auto seconds = [&] { return (double) tape.getPosition() / sr; };
        const auto runFor = [&] (double s) { for (int i = 0; i < juce::roundToInt (s * 100.0); ++i) b.run (e); };
        const auto runUntilStopped = [&] { for (int i = 0; i < 6000 && tape.isWinding(); ++i) b.run (e); };

        tape.setLength ((juce::int64) (60.0 * sr));   // a minute of recording
        tape.locate (0);
        tape.fastForward();
        runFor (1.0);
        // Speeding up by 20x over 3 s: after 1 s it runs at 6.7x and has wound 3.3 s of tape.
        check (std::abs (tape.getWindSpeed() - 6.67f) < 0.1f && std::abs (seconds() - 3.33) < 0.1, "fast forward speeds up gradually");
        runFor (2.5);
        check (std::abs (tape.getWindSpeed() - 20.0f) < 0.01f, "full winding speed is 20x play speed");
        runUntilStopped();
        check (tape.getPosition() == tape.getLength() && ! tape.isWinding() && tape.getWindDirection() == 0,
               "fast forward arrives exactly at the end of the recording and stops");

        tape.rewind();
        runFor (1.0);
        check (std::abs (seconds() - (60.0 - 3.33)) < 0.1 && tape.getWindSpeed() < 0.0f, "rewind speeds up the same way");
        runFor (3.0);
        const double atStop = seconds();
        tape.stop();
        runUntilStopped();
        // From 20x, braking over 0.6 s: v^2 / 2b = 6 s of tape.
        check (std::abs ((atStop - seconds()) - 6.0) < 0.3 && tape.getWindSpeed() == 0.0f, "stop brakes the tape over about 6 s of tape");

        tape.rewind();
        runUntilStopped();
        check (tape.getPosition() == 0 && tape.getWindSpeed() == 0.0f, "rewind arrives exactly at the start and stops");

        tape.fastForward();
        runFor (0.5);
        tape.play();
        b.run (e);
        check (tape.isPlaying() && ! tape.isWinding(), "play takes over from a wind at once");
        tape.stop();

        tape.locate ((juce::int64) (30.0 * sr));
        tape.rewind();
        runFor (0.5);
        tape.locate (0);
        b.run (e);
        check (tape.getPosition() == 0 && ! tape.isWinding(), "locate cancels a wind");

        // Autolocate (RTZ and the locate memories): the tape winds there and arrives exactly.
        tape.locate ((juce::int64) (40.0 * sr));
        b.run (e);
        tape.windTo ((juce::int64) (12.5 * sr));
        runFor (0.5);
        check (tape.isWinding() && tape.getWindSpeed() < 0.0f && tape.getPosition() > (juce::int64) (12.5 * sr), "windTo winds the tape (no jump)");
        int blocks = 50;
        for (; blocks < 6000 && tape.isWinding(); ++blocks)
            b.run (e);
        std::printf ("      autolocate 40 s -> 12.5 s took %.1f s\n", blocks / 100.0);
        check (tape.getPosition() == (juce::int64) (12.5 * sr) && tape.getWindDirection() == 0, "and arrives exactly at the target");

        tape.rewind();
        runFor (1.0);
        const auto from = tape.getPosition();
        tape.windTo (from + (juce::int64) (5.0 * sr));
        runUntilStopped();
        check (tape.getPosition() == from + (juce::int64) (5.0 * sr), "autolocate against a running rewind: brakes, then winds forward to the target");

        // Holding FF down: up to 40x; let go and it settles back to 20x, still winding.
        tape.setLength ((juce::int64) (30.0 * 60.0 * sr));   // half an hour, room to wind
        tape.locate (0);
        tape.setWindHeld (true);
        tape.fastForward();
        runFor (3.5);
        std::printf ("      held: %.1fx after 3.5 s\n", tape.getWindSpeed());
        check (std::abs (tape.getWindSpeed() - 40.0f) < 0.01f, "held down: 40x play speed");
        tape.setWindHeld (false);
        runFor (1.5);
        check (std::abs (tape.getWindSpeed() - 20.0f) < 0.01f && tape.getWindDirection() > 0, "let go: back to 20x, still winding");
        tape.setWindHeld (true);
        tape.stop();
        runUntilStopped();
        tape.fastForward();
        runFor (3.5);
        check (std::abs (tape.getWindSpeed() - 20.0f) < 0.01f, "stop lets go of the hold: the next wind is 20x");
        tape.stop();
        runUntilStopped();
    }

    void testScenes()
    {
        std::puts ("Scenes: faders, knobs and mutes, saved with the session");
        TestEngine e;
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        auto& s = e.scenes;
        auto& ch = *e.inputStrips[3];
        ch.controls.fader->set (70.0f);
        ch.controls.pan->set (-0.5f);
        ch.eq.gain[FourBandEq::HF]->set (6.0f);
        ch.controls.mute->set (0.0f);
        e.tape.pitch->set (0.0f);
        s.store (4, "Verse");
        check (s.isStored (4) && s.getTitle (4) == "Verse" && s.getCurrent() == 4 && ! s.isEdited(), "store keeps the scene and makes it current");

        ch.controls.fader->set (20.0f);
        ch.controls.pan->set (0.5f);
        ch.eq.gain[FourBandEq::HF]->set (-3.0f);
        ch.controls.mute->set (1.0f);
        e.tape.pitch->set (4.0f);
        check (s.isEdited(), "moving a fader shows the scene as edited");
        s.store (9, "");
        check (s.getTitle (9) == "Scene 10", "an untitled scene is called Scene NN");

        s.select (s.nextStored (-1));
        check (s.getSelected() == 4 && s.getCurrent() == 9, "previous selects the stored scene before (no recall yet)");
        check (ch.controls.fader->get() == 20.0f, "selecting does not recall");
        check (! s.recall (20), "an empty scene recalls nothing");
        check (s.recall (s.getSelected()), "go recalls the selected scene");
        check (ch.controls.fader->get() == 70.0f && ch.controls.pan->get() == -0.5f && ch.eq.gain[FourBandEq::HF]->get() == 6.0f,
               "faders and knobs come back");
        check (! ch.controls.mute->on(), "mutes come back too");
        check (e.tape.pitch->get() == 4.0f && ! e.inputStrips[3]->controls.solo->on(), "other switches and the tape machine stay as they are");

        // Fades are stored with scenes as their fade out. Scene 05 again, now with a 2 s fade; scene 10 has 0 (the
        // knob when it was stored).
        s.fadeTime->set (2.0f);
        s.store (4, "Verse");
        check (s.getStoredFade (4) == 2.0f && s.getStoredFade (9) == 0.0f && s.getStoredFade (0) < 0.0f, "store keeps the fade knob with the scene");
        s.fadeTime->set (0.0f);   // the knob no longer decides: leaving 05 takes 05's fade out

        // A 2 s fade from scene 05 (fader 70) to scene 10 (fader 20): halfway there after 1 s, there after 2 s.
        const double t0 = juce::Time::getMillisecondCounterHiRes();
        s.recall (9);
        check (s.isFading() && ch.controls.fader->get() == 70.0f, "leaving a scene with a stored fade starts a glide (nothing jumps)");
        check (s.fadeTime->get() == 0.0f, "the knob shows the recalled scene's own fade out");
        s.advanceFade (t0 + 1000.0);
        const float mid = ch.controls.fader->get();
        std::printf ("      fader halfway through the fade: %.1f\n", mid);
        check (mid > 35.0f && mid < 55.0f, "halfway through the fade the fader is about halfway");
        check (! ch.controls.mute->on(), "a channel going out of the scene mutes only when the fade ends");
        e.inputStrips[5]->controls.fader->set (33.0f);   // grab another fader mid-fade
        const auto otherBefore = e.inputStrips[5]->controls.fader->get();
        s.advanceFade (t0 + 2500.0);
        check (! s.isFading() && ch.controls.fader->get() == 20.0f && ch.eq.gain[FourBandEq::HF]->get() == -3.0f, "the fade ends exactly on the scene");
        check (ch.controls.mute->on(), "and then it mutes");
        check (e.inputStrips[5]->controls.fader->get() == otherBefore, "a fader moved by hand during the fade stays where it was put");
        check (! SceneMemory::isSceneControl (*s.fadeTime), "the fade time itself is not part of a scene");
        s.fadeTime->set (4.0f);
        s.recall (4);
        check (! s.isFading() && ch.controls.fader->get() == 70.0f, "leaving scene 10 (fade 0) is instant, whatever the knob says");
        check (! ch.controls.mute->on(), "an unmute is instant");
        check (s.fadeTime->get() == 2.0f, "and the knob shows scene 05's fade");

        // Through a session file and back.
        const auto folder = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("Oxide3216TestScenes");
        folder.deleteRecursively();
        check (Session::save (e, folder).ok, "session with scenes saved");
        TestEngine b;
        b.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        check (Session::load (b, nullptr, folder).ok, "and loaded");
        check (b.scenes.isStored (4) && b.scenes.isStored (9) && ! b.scenes.isStored (0) && b.scenes.getTitle (4) == "Verse"
               && b.scenes.getCurrent() == 4, "scenes restored");
        check (b.scenes.getStoredFade (4) == 2.0f && b.scenes.getStoredFade (9) == 0.0f, "stored fades come back");
        b.inputStrips[3]->controls.fader->set (1.0f);
        b.scenes.recall (9);   // from 05: its 2 s fade
        b.scenes.advanceFade (juce::Time::getMillisecondCounterHiRes() + 3000.0);
        check (b.inputStrips[3]->controls.fader->get() == 20.0f, "a loaded scene recalls");
        folder.deleteRecursively();

        // Scenes from before fades were stored: none of their own, so the knob decides.
        auto old = b.scenes.toVar();
        for (auto& o : *old["scenes"].getArray())
            o.getDynamicObject()->removeProperty ("fade");
        b.scenes.fromVar (old);
        check (b.scenes.getStoredFade (4) < 0.0f, "an old scene has no stored fade");
        b.scenes.fadeTime->set (1.5f);
        check (b.scenes.fadeIntoNext() == 1.5f, "leaving it uses the fade knob");
    }

    void testShuttleJogScrub()
    {
        std::puts ("Tape: shuttle ring, jog wheel and scrub");
        TestEngine e;
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }), 0);
        auto& tape = e.tape;
        Buffers b (1, 2, 480);   // 10 ms blocks
        const double sr = 48000.0;
        const auto seconds = [&] { return (double) tape.getPosition() / sr; };
        const auto runFor = [&] (double s) { for (int i = 0; i < juce::roundToInt (s * 100.0); ++i) b.run (e); };

        // A minute of a 440 Hz tone on track 1.
        std::vector<float> tone ((size_t) (60.0 * sr));
        for (size_t i = 0; i < tone.size(); ++i)
            tone[i] = 0.5f * (float) std::sin (juce::MathConstants<double>::twoPi * 440.0 * (double) i / sr);
        tape.writeTrack (0, 0, tone.data(), (int) tone.size());
        tape.setLength ((juce::int64) tone.size());

        tape.locate ((juce::int64) (10.0 * sr));
        tape.setShuttle (4.0f);
        runFor (1.0);
        std::printf ("      shuttle at 4x for 1 s from 10 s: at %.3f s\n", seconds());
        check (std::abs (tape.getWindSpeed() - 4.0f) < 0.01f && std::abs (seconds() - 13.875) < 0.05, "shuttle gets to its speed at once (4x within 1/16 s)");
        tape.takeOutputPeak (0);
        runFor (0.2);
        check (tape.takeOutputPeak (0) == 0.0f, "Jog mode: the shuttle moves the tape silently");

        tape.scrubOn = true;
        runFor (0.2);
        check (tape.takeOutputPeak (0) > 0.3f, "Scrub mode: you hear the tape while shuttling");

        tape.setShuttle (0.0f);
        runFor (0.2);
        const auto held = tape.getPosition();
        tape.takeOutputPeak (0);
        runFor (0.2);
        check (tape.getPosition() == held && tape.getWindSpeed() == 0.0f, "ring back at the centre: the tape stops");
        check (tape.takeOutputPeak (0) < 0.01f, "and goes quiet");

        tape.setShuttle (-32.0f);
        runFor (1.0);
        check (tape.getPosition() == 0 && tape.getWindSpeed() == 0.0f, "shuttling back stops at the start");

        tape.locate ((juce::int64) (20.0 * sr));
        b.run (e);
        tape.jog (0.25 * sr);
        tape.jog (0.25 * sr);   // two quarter turns
        tape.takeOutputPeak (0);
        runFor (0.5);
        check (tape.getPosition() == (juce::int64) (20.5 * sr), "jog moves the tape exactly as far as the wheel turned");
        check (tape.takeOutputPeak (0) > 0.3f, "Scrub mode: you hear the jog");
        tape.jog (-sr);
        runFor (0.5);
        check (tape.getPosition() == (juce::int64) (19.5 * sr), "jog backwards");

        tape.play();
        b.run (e);
        check (tape.isPlaying() && tape.getPosition() > (juce::int64) (19.5 * sr), "play takes over from the jog");
        tape.setShuttle (8.0f);
        b.run (e);
        check (! tape.isPlaying() && tape.getWindSpeed() > 0.0f, "the shuttle takes over from play");
        tape.stop();
        runFor (0.5);
        check (tape.getWindSpeed() == 0.0f && tape.getShuttle() == 0.0f, "stop ends the shuttle (braking, as from a wind)");
    }

    void testTempoAndClick()
    {
        std::puts ("Tempo: bar | beat | tick on the tape, and the click");
        TestEngine e;
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        auto& t = e.tempo;
        check (t.getBeatsPerBar() == 4 && t.getBeatUnit() == 4 && near (t.bpm->get(), 120.0f), "starts at 120 in 4/4");
        auto p = t.positionAt (48000 * 5 / 2, 48000.0);   // 2.5 s = 5 beats
        check (p.bar == 2 && p.beat == 2 && p.tick == 0, "2.5 s at 120 in 4/4 is bar 2 beat 2");
        check (Tempo::format (t.positionAt (0, 48000.0)) == "001 | 1 | 000", "the tape start is bar 1");
        p = t.positionAt (48000 / 4 * 3 / 2, 48000.0);   // three-eighths of a second = 3/4 of a beat
        check (p.bar == 1 && p.beat == 1 && p.tick == 720, "ticks count 960 a beat");
        t.setSignature (6, 8);
        check (t.signatureText() == "6/8", "6/8");
        p = t.positionAt (48000 * 5 / 2, 48000.0);        // 2.5 s = 10 eighths
        check (p.bar == 2 && p.beat == 5, "in 6/8 the eighth note gets the beat");
        t.setSignature (4, 4);

        // Click while the tape plays: a blip at every beat (0, 0.5 s, 1 s), none while stopped or switched off.
        Buffers b (1, 2, 480);
        const auto onsets = [&] (double seconds)
        {
            std::vector<int> found;
            bool inClick = false;
            int quiet = 0;
            for (int block = 0; block < (int) (seconds * 100.0); ++block)
            {
                b.run (e);
                for (int i = 0; i < b.n; ++i)
                {
                    const bool loud = std::abs (b.out[0][(size_t) i]) > 0.02f;
                    if (loud && ! inClick)
                        found.push_back (block * b.n + i);
                    quiet = loud ? 0 : quiet + 1;
                    inClick = loud || (inClick && quiet < 2000);
                }
            }
            return found;
        };
        t.clickOn->set (1.0f);
        check (onsets (0.3).empty(), "no click while the tape is stopped");
        e.tape.arm[0]->set (1.0f);   // a blank tape only plays on while it records
        e.tape.setRecordEnabled (true);
        e.tape.play();
        const auto beats = onsets (1.2);
        std::printf ("      click onsets (samples):");
        for (int s : beats) std::printf (" %d", s);
        std::puts ("");
        check (beats.size() == 3, "three beats in 1.2 s at 120");
        check (beats.size() == 3 && beats[1] - beats[0] > 23900 && beats[1] - beats[0] < 24100, "half a second apart");
        t.clickOn->set (0.0f);
        check (onsets (0.6).empty(), "click off: silent");
        e.tape.stop();
        e.tape.setRecordEnabled (false);
    }

    void testTempoMap()
    {
        std::puts ("Tempo map: tempo and signature changes along the song");
        TestEngine e;
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        auto& t = e.tempo;
        constexpr double q = Tempo::ticksPerQuarter;
        const auto close = [] (double a, double b) { return std::abs (a - b) < 1.0e-6 * juce::jmax (1.0, std::abs (b)); };
        check (! t.hasMap() && t.getChanges().size() == 1, "no map at first: one tempo from the controls");

        // Bars 1-2 in 4/4 at 120 (4 s), bars 3-5 in 3/4 at 60 (3 s each), then 6/8 at 90.
        t.setMap ({ { 0.0, 120.0, 4, 4 }, { 8.0 * q, 60.0, 3, 4 }, { 17.0 * q, 90.0, 6, 8 } });
        check (t.hasMap() && t.getMap().size() == 3, "the map is in");
        check (close (t.secondsAt (8.0 * q), 4.0f) && close (t.secondsAt (17.0 * q), 13.0f), "seconds follow the tempo changes");
        check (close (t.ticksAtSeconds (7.0), (float) (11.0 * q)), "and back: 7 s is three quarters into the 60 BPM part");
        check (close (t.bpmAt (10.0 * q), 60.0f) && t.signatureAt (10.0 * q).beats == 3, "tempo and signature where the tape is");
        auto b = t.barAt (11.0 * q);
        check (b.number == 4 && close (b.tick, (float) (11.0 * q)) && b.beats == 3 && close (b.length, (float) (3.0 * q)), "bar 4 is a 3/4 bar");
        auto p = t.positionAt (48000 * 53 / 4, 48000.0);   // 13.25 s: 0.375 quarters into the 6/8
        check (p.bar == 6 && p.beat == 1 && p.tick == 360, "bar | beat | tick in 6/8 after the change");
        check (close (t.samplesAt (8.0 * q, 48000.0), 4.0f * 48000.0f), "samples follow too");

        // Saved and loaded; the controls take the opening tempo; clearing keeps it.
        const auto saved = juce::JSON::toString (t.mapToVar());
        TestEngine other;
        other.tempo.mapFromVar (juce::JSON::parse (saved));
        check (other.tempo.getMap() == t.getMap(), "the map is saved");
        t.setMap ({ { 0.0, 96.0, 7, 8 }, { 7.0 * q, 140.0, 7, 8 } });
        check (near (t.bpm->get(), 96.0f) && t.signatureText() == "7/8", "the controls take the map's opening tempo and signature");
        t.clearMap();
        check (! t.hasMap() && near (t.bpm->get(), 96.0f) && t.signatureText() == "7/8", "clearing leaves that one tempo");
        t.setSignature (4, 4);
        t.bpm->set (120.0f);

        // A signature change part-way through a bar ends that bar there.
        t.setMap ({ { 0.0, 120.0, 4, 4 }, { 2.0 * q, 120.0, 3, 4 } });
        check (close (t.barAt (0.0).length, (float) (2.0 * q)) && t.barAt (2.0 * q).number == 2, "a cut-short bar, then bar 2");

        // The click follows: two beats at 120, then 60 (0, 0.5, 1.0, 2.0 s).
        t.setMap ({ { 0.0, 120.0, 4, 4 }, { 2.0 * q, 60.0, 4, 4 } });
        Buffers buf (1, 2, 480);
        std::vector<int> found;
        bool inClick = false;
        int quiet = 0;
        t.clickOn->set (1.0f);
        e.tape.arm[0]->set (1.0f);
        e.tape.setRecordEnabled (true);
        e.tape.play();
        for (int block = 0; block < 230; ++block)
        {
            buf.run (e);
            for (int i = 0; i < buf.n; ++i)
            {
                const bool loud = std::abs (buf.out[0][(size_t) i]) > 0.02f;
                if (loud && ! inClick)
                    found.push_back (block * buf.n + i);
                quiet = loud ? 0 : quiet + 1;
                inClick = loud || (inClick && quiet < 2000);
            }
        }
        e.tape.stop();
        e.tape.setRecordEnabled (false);
        check (found.size() == 4 && std::abs (found[1] - found[0] - 24000) < 100 && std::abs (found[2] - found[1] - 24000) < 100
               && std::abs (found[3] - found[2] - 48000) < 100, "the click slows down with the map");

        // MIDI clips stay on their bars: a note on bar 2 beat 1 sounds at 2 s at 120, at 4 s at 60.
        t.clearMap();
        check (close (t.secondsAt (4.0 * q), 2.0f), "bar 2 at 120");
        t.setMap ({ { 0.0, 60.0, 4, 4 } });
        check (close (t.secondsAt (4.0 * q), 4.0f), "bar 2 at 60");
        t.clearMap();
        t.bpm->set (120.0f);
    }

    //==========================================================================
    /** A stand-in instrument: while a note is held it outputs velocity / 127 (on every output), sample accurately. */
    struct TestSynth : juce::AudioPluginInstance
    {
        explicit TestSynth (bool stereo)
            : juce::AudioPluginInstance (BusesProperties().withOutput ("Out", stereo ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono(), true)),
              outs (stereo ? 2 : 1) {}

        void fillInPluginDescription (juce::PluginDescription& d) const override { d.name = "Test synth"; d.isInstrument = true; d.pluginFormatName = "Test"; }
        const juce::String getName() const override { return "Test synth"; }
        void prepareToPlay (double, int) override {}
        void releaseResources() override {}
        void processBlock (juce::AudioBuffer<float>& b, juce::MidiBuffer& m) override
        {
            int pos = 0;
            const auto fill = [&] (int until)
            {
                for (int c = 0; c < b.getNumChannels(); ++c)
                    for (int i = pos; i < until; ++i)
                        b.setSample (c, i, level);
                pos = until;
            };
            for (const auto meta : m)
            {
                fill (meta.samplePosition);
                const auto msg = meta.getMessage();
                if (msg.isNoteOn()) { level = msg.getFloatVelocity(); held = msg.getNoteNumber(); ++noteOns; }
                else if (msg.isNoteOff() && msg.getNoteNumber() == held) level = 0.0f;
                else if (msg.isController()) controllers.push_back ({ msg.getControllerNumber(), msg.getControllerValue() });
                else if (msg.isProgramChange()) program = msg.getProgramChangeNumber();
            }
            fill (b.getNumSamples());
        }
        bool isBusesLayoutSupported (const BusesLayout& l) const override { return l.getMainOutputChannels() == outs; }
        double getTailLengthSeconds() const override { return 0.0; }
        bool acceptsMidi() const override { return true; }
        bool producesMidi() const override { return false; }
        juce::AudioProcessorEditor* createEditor() override { return nullptr; }
        bool hasEditor() const override { return false; }
        int getNumPrograms() override { return 1; }
        int getCurrentProgram() override { return 0; }
        void setCurrentProgram (int) override {}
        const juce::String getProgramName (int) override { return {}; }
        void changeProgramName (int, const juce::String&) override {}
        void getStateInformation (juce::MemoryBlock& mb) override { mb.append ("synth", 5); }
        void setStateInformation (const void*, int) override {}

        float level = 0.0f;
        int held = -1, noteOns = 0;
        std::vector<std::pair<int, int>> controllers;   // number, value, as they came
        int program = -1;
        const int outs;
    };

    /** The first sample of output 0 above a threshold over a number of blocks, or -1. */
    int firstSound (AudioEngine& e, Buffers& b, int blocks, float threshold = 0.05f)
    {
        int found = -1;
        for (int k = 0; k < blocks; ++k)
        {
            b.run (e);
            for (int i = 0; i < b.n && found < 0; ++i)
                if (std::abs (b.out[0][(size_t) i]) > threshold)
                    found = k * b.n + i;
        }
        return found;
    }

    void testMidiPlayback()
    {
        std::puts ("MIDI page: an instrument plays its clip in step with the tape, into the console through the patch bay");
        using P = AudioEngine::Patch;
        TestEngine e;
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        auto& m = e.midi;
        const int k = m.addTrack ("Keys");
        check (k == 0 && m.isUsed (0) && m.getName (0) == "Keys", "a track takes the first slot");
        auto synth = std::make_unique<TestSynth> (true);
        auto* raw = synth.get();
        m.setInstrument (k, std::move (synth), {});
        check (m.isStereo (k), "a stereo instrument");

        // One note, a beat long, at bar 2 (2 s at 120 in 4/4).
        Midi::Clip clip;
        clip.start = 4 * Tempo::ticksPerQuarter;
        clip.length = 4 * Tempo::ticksPerQuarter;
        clip.notes.push_back ({ 0, Tempo::ticksPerQuarter, 60, 127 });
        m.setClips (k, { clip });
        check (m.songEnd() == 8 * Tempo::ticksPerQuarter, "the song ends with the last clip");

        e.routeInstrument (k, { Midi::Route::input, 0 });
        check (e.getPatch (P::channelIn + 0) == PatchMask::bit (P::instrumentOut + 0)
               && e.getPatch (P::channelIn + 1) == PatchMask::bit (P::instrumentOut + 1), "routing patches L and R into strips 1 and 2 (sources past 64)");
        check (e.getInstrumentRoute (k) == Midi::Route { Midi::Route::input, 0 }, "the route reads back from the patch");

        m.tick();   // the tape plays on to the end of the clip
        e.tape.play();
        Buffers b (1, 2, 480);
        const int onset = firstSound (e, b, 300);   // 3 s
        std::printf ("      note heard from sample %d (bar 2 = 96000)\n", onset);
        check (onset >= 96000 && onset <= 96001, "the note starts on bar 2 to the sample");
        check (e.tape.isPlaying(), "a blank tape plays on while clips are ahead");
        check (raw->noteOns == 1, "one note on");
        const int quiet = firstSound (e, b, 1);
        check (raw->level == 0.0f, "the note ends after a beat");
        juce::ignoreUnused (quiet);

        // Back to just before the note: it plays again; stopping mid-note ends it.
        e.tape.locate (96000 - 4800);
        firstSound (e, b, 1);
        const int again = firstSound (e, b, 20);
        check (again >= 4800 - 480 - 2 && again <= 4800 - 480 + 2 && raw->noteOns == 2, "after a locate the note plays again on time");
        e.tape.stop();
        firstSound (e, b, 2);
        check (raw->level == 0.0f, "stop ends whatever the clips had sounding");

        m.setMuted (k, true);
        e.tape.locate (96000 - 4800);
        e.tape.play();
        firstSound (e, b, 30);
        check (raw->noteOns == 2, "a muted track plays nothing");
        e.tape.stop();
    }

    void testMidiRouting()
    {
        std::puts ("MIDI page: the routing button patches the console and puts it back");
        using P = AudioEngine::Patch;
        TestEngine e;
        e.prepare (48000.0, channels ({ 0, 1, 2, 3 }), channels ({ 0, 1 }));
        auto& m = e.midi;
        const int a = m.addTrack(), b = m.addTrack();
        m.setInstrument (a, std::make_unique<TestSynth> (true), {});
        m.setInstrument (b, std::make_unique<TestSynth> (false), {});
        check (! m.isStereo (b), "a mono instrument");

        e.setInputSource (2, 2);
        e.setInputSource (3, 3);
        e.routeInstrument (a, { Midi::Route::input, 3 });   // a stereo instrument on strip 4 lands on the pair 3+4
        check (e.getPatch (P::channelIn + 2).test (P::instrumentOut + 0) && e.getPatch (P::channelIn + 3).test (P::instrumentOut + 1),
               "stereo goes to an odd / even pair");
        check (e.getInputSource (2) == -1 && e.getInputSource (3) == -1, "the strips' interface inputs come out");
        check (e.inputLinks.partner (2) == 3, "the pair is linked");

        e.routeInstrument (b, { Midi::Route::input, 3 });   // the mono one takes strip 4: the stereo one gives up the pair
        check (e.getInstrumentRoute (a).kind == Midi::Route::none, "the other track is unrouted");
        check (e.getInputSource (2) == 2, "strip 3 has its interface input back");
        check (e.getPatch (P::channelIn + 3) == PatchMask::bit (P::instrumentOut + 2), "strip 4 now hears the mono instrument (track 2 left)");
        check (e.inputLinks.partner (2) < 0 && e.inputLinks.partner (3) < 0, "the link is put back as it was");

        e.routeInstrument (b, {});
        check (e.getInputSource (3) == 3 && ! e.getPatch (P::channelIn + 3).any(), "Not routed: strip 4 is back on interface input 4");

        e.routeInstrument (a, { Midi::Route::tape, 4 });
        check (e.getPatch (P::tapeIn + 4).test (P::instrumentOut + 0) && e.getPatch (P::tapeIn + 5).test (P::instrumentOut + 1),
               "to tape 5+6");
        check (e.instrumentRoutedInto (P::tapeIn + 5) == a, "the tape in knows which track feeds it");

        e.removeMidiTrack (a);
        check (! e.getPatch (P::tapeIn + 4).any() && ! e.getPatch (P::tapeIn + 5).any() && ! m.isUsed (a), "removing a track takes its routing with it");

        e.routeInstrument (b, { Midi::Route::input, 0 });
        e.resetPatchToDefault();
        check (e.getInstrumentRoute (b).kind == Midi::Route::none && e.getInputSource (0) == 0, "Pull all cables unroutes the instruments");
    }

    void testMidiRecording()
    {
        std::puts ("MIDI page: playing an armed track while the tape records makes a clip");
        TestEngine e;
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        auto& m = e.midi;
        const int k = m.addTrack();
        auto synth = std::make_unique<TestSynth> (true);
        auto* raw = synth.get();
        m.setInstrument (k, std::move (synth), {});
        m.setArmed (k, true);

        Buffers b (1, 2, 480);
        m.injectLive (k, juce::MidiMessage::noteOn (1, 64, (juce::uint8) 90));
        b.run (e);
        check (raw->noteOns == 1, "the armed track plays what comes in, tape stopped or not");
        m.injectLive (k, juce::MidiMessage::noteOff (1, 64));
        b.run (e);

        e.tape.setRecordEnabled (true);
        e.tape.play();
        for (int i = 0; i < 100; ++i) b.run (e);                // 1 s
        m.injectLive (k, juce::MidiMessage::noteOn (1, 60, (juce::uint8) 100));
        for (int i = 0; i < 50; ++i) b.run (e);                 // 0.5 s
        m.injectLive (k, juce::MidiMessage::noteOff (1, 60));
        for (int i = 0; i < 10; ++i) b.run (e);
        m.tick();
        check (m.getClips (k).empty(), "no clip while still recording");
        e.tape.stop();
        e.tape.setRecordEnabled (false);
        m.tick();
        const auto& clips = m.getClips (k);
        check (clips.size() == 1, "stopping makes the take a clip");
        if (clips.size() == 1)
        {
            const auto& c = clips.front();
            std::printf ("      clip %lld..%lld, note at %lld for %lld ticks\n", (long long) c.start, (long long) c.end(),
                         c.notes.empty() ? -1LL : (long long) c.notes[0].start, c.notes.empty() ? -1LL : (long long) c.notes[0].length);
            check (c.start == 0 && c.length == 4 * Tempo::ticksPerQuarter, "the clip covers the bar played in");
            check (c.notes.size() == 1 && c.notes[0].pitch == 60 && c.notes[0].velocity == 100, "the note and its velocity");
            check (c.notes.size() == 1 && std::abs (c.notes[0].start - 1920) <= 20 && std::abs (c.notes[0].length - 960) <= 20,
                   "at 1 s (beat 3), half a second long, to a block");
        }
    }

    void testMidiControllers()
    {
        std::puts ("MIDI page: CC and program change automation, chased when the tape starts part-way");
        TestEngine e;
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        auto& m = e.midi;
        const int k = m.addTrack();
        auto synth = std::make_unique<TestSynth> (true);
        auto* raw = synth.get();
        m.setInstrument (k, std::move (synth), {});

        // Program 5 and sustain down on beat 1, volume 100 on beat 2, sustain up on beat 3 (120 bpm: 0.5 s a beat).
        Midi::Clip clip;
        clip.length = 4 * Tempo::ticksPerQuarter;
        clip.controls = { { 2 * Tempo::ticksPerQuarter, 64, 0 }, { 0, 64, 127 }, { Tempo::ticksPerQuarter, 7, 100 }, { 0, Midi::programChange, 4 } };
        m.setClips (k, { clip });
        check (m.getClips (k)[0].controls[0].tick == 0 && m.getClips (k)[0].controls.back().tick == 2 * Tempo::ticksPerQuarter, "points are kept in time order");
        m.tick();
        Buffers b (1, 2, 480);
        e.tape.play();
        for (int i = 0; i < 160; ++i) b.run (e);   // 1.6 s
        check (raw->program == 4, "the program change plays");
        const std::vector<std::pair<int, int>> expected { { 64, 127 }, { 7, 100 }, { 64, 0 } };
        check (raw->controllers == expected, "the controllers play in order");

        // Start again from 0.75 s: the program and the last value of each controller come first.
        e.tape.stop();
        b.run (e);
        raw->controllers.clear();
        raw->program = -1;
        e.tape.locate (36000);   // 0.75 s: after the volume, before the pedal comes up
        e.tape.play();
        b.run (e);
        const std::vector<std::pair<int, int>> chased { { 7, 100 }, { 64, 127 } };   // CC numbers in order
        check (raw->program == 4 && raw->controllers == chased, "chased: program 5, volume 100, sustain down");
        e.tape.stop();

        // Recording catches the sustain pedal.
        m.setArmed (k, true);
        e.tape.setRecordEnabled (true);
        e.tape.locate (0);
        e.tape.play();
        for (int i = 0; i < 50; ++i) b.run (e);
        m.injectLive (k, juce::MidiMessage::controllerEvent (1, 64, 127));
        for (int i = 0; i < 20; ++i) b.run (e);
        m.injectLive (k, juce::MidiMessage::controllerEvent (1, 64, 0));
        b.run (e);
        e.tape.stop();
        e.tape.setRecordEnabled (false);
        m.tick();
        const auto& clips = m.getClips (k);
        check (clips.size() == 2 && clips[1].controls.size() == 2 && clips[1].controls[0].number == 64 && clips[1].controls[0].value == 127,
               "a take with only the pedal in it becomes a clip");

        // Saved with the session.
        const auto saved = juce::JSON::toString (m.toVar());
        TestEngine other;
        other.midi.fromVar (juce::JSON::parse (saved), {});
        check (other.midi.getClips (0).size() == 2 && other.midi.getClips (0)[0].controls == m.getClips (k)[0].controls, "the points are saved");
    }

    void testMidiFiles()
    {
        std::puts ("MIDI page: a MIDI file (a plugin's groove dragged out) becomes a clip");
        juce::MidiMessageSequence seq;
        // 480 ticks a quarter: a kick on 1 and a snare on 2, an eighth note each, on the drum channel.
        seq.addEvent (juce::MidiMessage::noteOn (10, 36, (juce::uint8) 110), 0.0);
        seq.addEvent (juce::MidiMessage::noteOff (10, 36), 240.0);
        seq.addEvent (juce::MidiMessage::noteOn (10, 38, (juce::uint8) 90), 480.0);
        seq.addEvent (juce::MidiMessage::noteOff (10, 38), 720.0);
        seq.addEvent (juce::MidiMessage::controllerEvent (10, 4, 90), 480.0);   // hi-hat pedal
        seq.updateMatchedPairs();
        juce::MidiFile mf;
        mf.setTicksPerQuarterNote (480);
        mf.addTrack (seq);
        const auto file = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("Oxide groove test.mid");
        file.deleteFile();
        {
            juce::FileOutputStream out (file);
            mf.writeTo (out);
        }
        juce::String error;
        TestEngine e;
        auto clip = MidiEngine::readMidiFile (file, e.tempo, error);
        check (error.isEmpty() && clip.name == "Oxide groove test", "read, named after the file");
        check (clip.notes.size() == 2 && clip.notes[0].start == 0 && clip.notes[1].start == 960 && clip.notes[0].length == 480
               && clip.notes[0].pitch == 36 && clip.notes[1].velocity == 90, "notes on our grid (960 a quarter)");
        check (clip.length == 3840, "the clip is one bar long");
        check (clip.controls.size() == 1 && clip.controls[0].number == 4 && clip.controls[0].value == 90 && clip.controls[0].tick == 960, "its controllers come too");
        check (clip.notes[0].channel == 10 && clip.controls[0].channel == 10, "notes and controllers keep their channel");
        e.tempo.setSignature (6, 8);
        clip = MidiEngine::readMidiFile (file, e.tempo, error);
        check (clip.notes.size() == 2 && clip.notes[1].start == 960 && clip.length == 2880, "in 6/8 a quarter is still 960 ticks; the clip is one 6/8 bar");
        e.tempo.setSignature (4, 4);

        // Its tempo map: none in this one; one with tempo and signature changes.
        error = {};
        check (MidiEngine::readTempoMap (file, error).empty() && error.isNotEmpty(), "no tempo map in a plain groove");
        {
            juce::MidiMessageSequence meta;
            meta.addEvent (juce::MidiMessage::tempoMetaEvent (500000), 0.0);            // 120
            meta.addEvent (juce::MidiMessage::timeSignatureMetaEvent (3, 4), 0.0);
            meta.addEvent (juce::MidiMessage::tempoMetaEvent (1000000), 1440.0);        // 60 after one 3/4 bar
            meta.addEvent (juce::MidiMessage::timeSignatureMetaEvent (6, 8), 2880.0);
            juce::MidiFile withMap;
            withMap.setTicksPerQuarterNote (480);
            withMap.addTrack (meta);
            withMap.addTrack (seq);
            file.deleteFile();
            juce::FileOutputStream out (file);
            withMap.writeTo (out);
        }
        error = {};
        const auto map = MidiEngine::readTempoMap (file, error);
        check (map.size() == 3 && map[0].bpm > 119.9 && map[0].beats == 3 && map[1].tick == 2880.0 && map[1].bpm < 60.1 && map[1].beats == 3
               && map[2].tick == 5760.0 && map[2].beats == 6 && map[2].unit == 8 && map[2].bpm < 60.1, "the tempo map in our ticks, each change carrying tempo and signature");
        file.deleteFile();
        MidiEngine::readMidiFile (file, e.tempo, error);
        check (error.isNotEmpty(), "a missing file is an error, not a crash");
    }

    void testMidiSession()
    {
        std::puts ("MIDI page: tracks and clips are saved with the session");
        TestEngine a;
        const int k = a.midi.addTrack ("Bass");
        a.midi.addTrack ("Pad");
        a.midi.removeTrack (1);
        const int k3 = a.midi.addTrack ("Strings");
        a.midi.setMuted (k, true);
        a.midi.setInput (k3, "");
        Midi::Clip c;
        c.name = "Riff";
        c.start = 7680;
        c.length = 3840;
        c.notes = { { 0, 480, 40, 90 }, { 960, 240, 43, 70 } };
        a.midi.setClips (k, { c });
        const auto saved = juce::JSON::toString (a.midi.toVar());

        TestEngine b;
        b.midi.fromVar (juce::JSON::parse (saved), {});
        check (b.midi.usedSlots() == juce::Array<int> { 0, 1 } && b.midi.getName (1) == "Strings", "the tracks come back in their slots");
        check (b.midi.isMuted (0) && b.midi.getInput (1).isEmpty() && b.midi.getInput (0) == MidiEngine::allInputs, "mute and inputs");
        const auto& clips = b.midi.getClips (0);
        check (clips.size() == 1 && clips[0].name == "Riff" && clips[0].start == 7680 && clips[0].length == 3840
               && clips[0].notes == c.notes, "the clip and its notes");
    }

    void testMidiControl()
    {
        std::puts ("MIDI control: shortcuts and the Jog / shuttle window learn notes and controllers");
        const auto note = [] (int ch, int n) { return juce::MidiMessage::noteOn (ch, n, (juce::uint8) 100); };
        const auto cc = [] (int ch, int n, int v) { return juce::MidiMessage::controllerEvent (ch, n, v); };

        // Shortcuts: learn, invoke, one press per command, saved.
        MidiShortcuts s;
        std::vector<int> done;
        s.invoke = [&] (int c) { done.push_back (c); };
        s.learn (7);
        check (s.handle (note (2, 60)) && s.get (7) == MidiBinding { MidiBinding::note, 2, 60 } && s.getLearning() == -1, "learn a note (with its channel)");
        s.handle (note (2, 60));
        s.handle (note (3, 60));
        s.handle (juce::MidiMessage::noteOff (2, 60));
        check (done == std::vector<int> { 7 }, "the note does the command; other channels and note offs don't");
        s.learn (9);
        s.handle (cc (1, 20, 127));
        s.handle (cc (1, 20, 0));
        s.handle (cc (1, 20, 127));
        check (done == std::vector<int> { 7, 9 }, "a controller presses on values above 0 only");
        s.learn (8);
        s.handle (note (2, 60));
        check (! s.get (7).isSet() && s.get (8).isSet(), "learning a press already in use moves it");
        MidiShortcuts loaded;
        loaded.fromString (s.toString());
        check (loaded.get (8) == s.get (8) && loaded.get (9) == s.get (9) && ! loaded.get (7).isSet(), "saved and loaded");

        // Jog / shuttle: input and channel, encoder modes, ring, keys.
        ShuttleMidi m;
        std::vector<std::pair<int, int>> acts;
        m.act = [&] (ShuttleMidi::Control c, int amount) { acts.push_back ({ (int) c, amount }); };
        m.learn (ShuttleMidi::jogWheel);
        check (! m.handle (cc (1, 16, 1), "jog"), "no input chosen: nothing");
        m.setInput (ShuttleMidi::allInputs);
        m.learn (ShuttleMidi::jogWheel);
        check (! m.handle (note (1, 40), "jog") && m.getLearning() == ShuttleMidi::jogWheel, "the wheel won't learn a note");
        m.handle (cc (1, 16, 1), "jog");
        check (m.get (ShuttleMidi::jogWheel).kind == MidiBinding::cc && m.get (ShuttleMidi::jogWheel).number == 16, "the wheel learns a controller");
        m.handle (cc (1, 16, 3), "jog");
        m.handle (cc (1, 16, 126), "jog");
        m.setEncoder (ShuttleMidi::Encoder::offset64);
        m.handle (cc (1, 16, 66), "jog");
        m.setEncoder (ShuttleMidi::Encoder::absolute);
        m.handle (cc (1, 16, 10), "jog");
        m.handle (cc (1, 16, 14), "jog");
        const std::vector<std::pair<int, int>> jogs { { 0, 3 }, { 0, -2 }, { 0, 2 }, { 0, 4 } };
        check (acts == jogs, "relative (+3, -2), around 64 (+2), absolute (first sets, then +4)");
        acts.clear();
        m.learn (ShuttleMidi::shuttleRing);
        m.handle (cc (1, 17, 64), "jog");
        m.handle (cc (1, 17, 127), "jog");
        m.handle (cc (1, 17, 0), "jog");
        m.learn (ShuttleMidi::slot3);
        m.handle (note (1, 50), "jog");
        m.handle (note (1, 50), "jog");
        const std::vector<std::pair<int, int>> rest { { 1, 7 }, { 1, -7 }, { ShuttleMidi::slot3, 1 } };
        check (acts == rest, "the ring follows its controller (64 = centre, learning sends nothing), a key presses");
        m.setChannel (2);
        acts.clear();
        m.handle (note (1, 50), "jog");
        check (acts.empty(), "the window's channel only");
        ShuttleMidi loadedM;
        loadedM.fromString (m.toString());
        check (loadedM.input == ShuttleMidi::allInputs && loadedM.channel == 2 && loadedM.encoder == ShuttleMidi::Encoder::absolute
               && loadedM.get (ShuttleMidi::slot3) == m.get (ShuttleMidi::slot3), "saved and loaded");
    }

    void testAutomation()
    {
        std::puts ("Automation: curves move the controls, Touch and Latch write them");
        TestEngine e;
        juce::BigInteger none;
        e.prepare (48000.0, none, none);
        auto& a = e.automation;
        auto& tape = e.tape;
        auto* strip = e.returnStrips[2];
        const int s = Automation::stripIndex (true, 2);
        std::vector<float> l (512), r (512);
        const auto run = [&] (int blocks) { for (int i = 0; i < blocks; ++i) e.renderOffline (l.data(), r.data(), 512); };

        // A ramp on the fader, a muted stretch: the value follows the tape, listeners hear of it on the message thread.
        a.setCurve (s, Automation::fader, { { 0, 0.0f }, { 48000, 1.0f } });
        a.setMuteRange (s, 24000, 36000, true);
        check (a.getCurve (s, Automation::mute).size() == 3, "a muted stretch is two steps");
        const auto startPrint = e.params.changeCount();
        tape.setPlayOnUntil (10 * 48000);
        tape.locate (0);
        tape.play();
        run (50);    // ~25600
        const float pos = (float) tape.getPosition();
        check (near (strip->controls.fader->get(), 100.0f * (pos - 512.0f) / 48000.0f, 2.0f), "the fader follows the curve");
        check (strip->controls.mute->on(), "muted inside the stretch");
        check (e.params.changeCount() == startPrint, "automation moves are no change of the session");
        run (40);
        check (! strip->controls.mute->on(), "unmuted after it");
        tape.stop();
        run (2);
        strip->controls.fader->set (20.0f);
        run (4);
        check (strip->controls.fader->get() == 20.0f, "stopped: the control is free");
        tape.locate (24000);
        run (2);
        check (near (strip->controls.fader->get(), 50.0f, 0.5f), "a locate chases the curve");

        // Off: nothing moves.
        a.setMode (s, Automation::Mode::off);
        strip->controls.fader->set (33.0f);
        tape.locate (0);
        tape.play();
        run (10);
        check (strip->controls.fader->get() == 33.0f, "mode Off: the curve does nothing");
        tape.stop();
        run (1);

        // Latch: a move takes over until the tape stops; the curve before and after it stands.
        a.clearStrip (s);
        a.setMode (s, Automation::Mode::read);
        a.setCurve (s, Automation::pan, { { 0, 0.5f }, { 480000, 0.5f } });
        a.setMode (s, Automation::Mode::latch);
        tape.locate (9600);
        tape.play();
        run (10);
        strip->controls.pan->set (0.5f);
        run (2);
        a.tick();
        const auto from = tape.getPosition();
        run (10);
        strip->controls.pan->set (-0.5f);   // 0.25 of the travel
        run (10);
        check (strip->controls.pan->get() == -0.5f, "latched: the control stays where it was moved");
        tape.stop();
        run (2);
        a.tick();
        const auto to = tape.getPosition();
        check (Automation::evaluate (a.getCurve (s, Automation::pan), Automation::pan, from - 2000) == 0.5f, "the curve before the write stands");
        check (near (Automation::evaluate (a.getCurve (s, Automation::pan), Automation::pan, to - 100), 0.25f, 0.01f), "the move is on the curve");
        check (Automation::evaluate (a.getCurve (s, Automation::pan), Automation::pan, to + 100) == 0.5f, "the curve after the write stands");

        // Touch on a blank curve: back where it was after letting go, the move stays on the curve.
        a.clearStrip (s);
        a.setMode (s, Automation::Mode::touch);
        strip->controls.fader->set (80.0f);
        tape.locate (0);
        tape.play();
        run (10);
        strip->controls.fader->set (40.0f);
        run (10);
        check (! a.getWriting (s, Automation::fader).empty(), "being written");
        juce::Thread::sleep (juce::roundToInt (Automation::touchReleaseMs) + 60);
        a.tick();
        check (a.getWriting (s, Automation::fader).empty(), "Touch lets go");
        const auto& c = a.getCurve (s, Automation::fader);
        check (! c.empty(), "the move is on the curve");
        check (near (Automation::evaluate (c, Automation::fader, 0), 0.8f, 0.001f), "Touch: the start is held at the old level");
        check (near (Automation::evaluate (c, Automation::fader, c.back().pos + 1), 0.8f, 0.001f), "Touch goes back to where it was");
        tape.stop();
        run (1);

        // Saved and read back.
        a.setCurve (s, Automation::mute, { { 100, 1.0f }, { 200, 0.0f } });
        a.setMode (s, Automation::Mode::latch);
        const auto saved = juce::JSON::toString (a.toVar());
        const auto faderCurve = a.getCurve (s, Automation::fader);
        a.clearAll();
        check (! a.hasCurves (s), "cleared");
        a.fromVar (juce::JSON::parse (saved));
        check (a.getMode (s) == Automation::Mode::latch, "the mode is read back");
        check (a.getCurve (s, Automation::mute) == Automation::Curve ({ { 100, 1.0f }, { 200, 0.0f } }), "the mute curve is read back");
        check (a.getCurve (s, Automation::fader).size() == faderCurve.size(), "fader curve read back");
    }

    void testAraSlots (juce::String path = {})
    {
        std::puts ("ARA slots: a plugin plays the track, and saves its edits with the session");
        if (! AraSlots::isAvailable())
        {
            std::puts ("built without the ARA SDK: skipped");
            return;
        }
        const juce::File pluginFile (path.isNotEmpty() ? juce::File (path)
                                                       : juce::File::getSpecialLocation (juce::File::globalApplicationsDirectory).getChildFile ("Common Files/VST3/Pitcher.vst3"));
        if (! pluginFile.exists())
        {
            std::puts ("Pitcher.vst3 not installed: skipped");
            return;
        }

        juce::AudioPluginFormatManager fm;
        fm.addFormat (new juce::VST3PluginFormat());
        juce::OwnedArray<juce::PluginDescription> types;
        juce::VST3PluginFormat().findAllTypesForFile (types, pluginFile.getFullPathName());
        check (! types.isEmpty() && types[0]->hasARAExtension, "Pitcher offers ARA");
        if (types.isEmpty())
            return;

        auto engine = std::make_unique<TestEngine>();
        auto& e = *engine;
        juce::BigInteger none;
        e.prepare (48000.0, none, none);
        e.tape.characterOn = false;

        // A note on track 4.
        std::vector<float> audio (48000 * 2);
        for (size_t i = 0; i < audio.size(); ++i)
            audio[i] = 0.25f * (float) std::sin (2.0 * juce::MathConstants<double>::pi * 220.0 * (double) i / 48000.0);
        e.tape.writeTrack (3, 0, audio.data(), (int) audio.size());
        e.tape.setLength ((juce::int64) audio.size());

        const auto create = [&] (const juce::PluginDescription& d, juce::String& error) { return fm.createPluginInstance (d, 48000.0, Config::maxBlock, error); };
        const auto loadOn = [&] (int track)
        {
            juce::String problem ("not called");
            e.ara.load (track, create, *types[0], {}, {}, [&] (const juce::String& p) { problem = p; });
            check (problem.isEmpty(), "the plugin takes the track");
        };
        loadOn (3);
        check (e.ara.isLoaded (3), "the plugin is in its slot");
        check (! e.ara.isLoaded (4), "the next slot is empty");

        // Give it time to read the tape: what it plays is what is on the tape.
        std::vector<float> rendered (48000);
        const auto renderAt = [&] (juce::int64 at)
        {
            std::fill (rendered.begin(), rendered.end(), 0.0f);
            return e.ara.render (3, at, rendered.data(), (int) rendered.size());
        };
        float peak = 0.0f;
        for (int i = 0; i < 200 && peak < 0.1f; ++i)
        {
            e.ara.tick();
            juce::MessageManager::getInstance()->runDispatchLoopUntil (50);
            check (renderAt (12000), "the plugin renders");
            peak = juce::FloatVectorOperations::findMaximum (rendered.data(), (int) rendered.size());
        }
        check (peak > 0.1f, "the plugin plays the track");
        float worst = 0.0f;
        for (size_t i = 0; i < rendered.size(); ++i)
            worst = juce::jmax (worst, std::abs (rendered[i] - audio[i + 12000]));
        check (worst < 1.0e-5f, "unedited, it is what is on the tape");

        // Through the tape machine: the same.
        e.tape.locate (0);
        std::vector<float> l (512), r (512);
        e.tape.play();
        for (int i = 0; i < 8; ++i)
            e.renderOffline (l.data(), r.data(), 512);
        e.tape.stop();

        // Bypass and an empty slot leave the tape alone.
        e.ara.setBypassed (3, true);
        check (! renderAt (0), "bypassed: the plain tape");
        e.ara.setBypassed (3, false);
        check (! e.ara.render (5, 0, rendered.data(), 512), "an empty slot: the plain tape");
        std::fill (rendered.begin(), rendered.end(), 1.0f);
        check (e.ara.render (3, 12000, rendered.data(), 512, false), "stopped, the plugin still runs");
        check (juce::FloatVectorOperations::findMaximum (rendered.data(), 512) == 0.0f, "and plays nothing off the tape");

        // Recording over the track: the plugin hears about the longer tape.
        std::vector<float> more (48000, 0.1f);
        e.tape.writeTrack (3, (juce::int64) audio.size(), more.data(), (int) more.size());
        e.ara.tick();
        check (renderAt (0), "plays on after the tape changed");

        // A different take over the same place: the plugin plays the new audio, not its old copy.
        if (! path.containsIgnoreCase ("Melodyne"))
        {
            std::vector<float> take (24000);
            for (size_t i = 0; i < take.size(); ++i)
                take[i] = 0.3f * (float) std::sin (2.0 * juce::MathConstants<double>::pi * 330.0 * (double) i / 48000.0);
            e.tape.writeTrack (3, 12000, take.data(), (int) take.size());
            std::vector<float> check24k (24000);
            float bad = 1.0f;
            for (int i = 0; i < 200 && bad > 1.0e-4f; ++i)
            {
                e.ara.tick();
                juce::MessageManager::getInstance()->runDispatchLoopUntil (50);
                e.ara.render (3, 12000, check24k.data(), (int) check24k.size());
                bad = 0.0f;
                for (size_t k = 0; k < take.size(); ++k)
                    bad = juce::jmax (bad, std::abs (check24k[k] - take[k]));
            }
            check (bad <= 1.0e-4f, "the plugin plays the new take");
        }

        // Saved beside the session and loaded back.
        const auto folder = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("oxide-ara-test");
        folder.deleteRecursively();
        folder.createDirectory();
        const auto saved = e.ara.save (folder);
        check (folder.getChildFile ("ARA Track 04.bin").getSize() > 0, "the edits are in a file");
        check (saved.size() == 1, "one slot in the session");
        const juce::String json = juce::JSON::toString (saved);
        check (e.ara.restore (juce::JSON::parse (json), folder, create).isEmpty(), "nothing missing on load");
        check (e.ara.isLoaded (3), "the plugin is back");

        // Duplicate: the same plugin on another track reads that track; remove leaves the file behind no more.
        std::vector<float> other (48000);
        for (size_t i = 0; i < other.size(); ++i)
            other[i] = 0.2f * (float) std::sin (2.0 * juce::MathConstants<double>::pi * 550.0 * (double) i / 48000.0);
        e.tape.writeTrack (7, 0, other.data(), (int) other.size());
        loadOn (7);
        check (e.ara.isLoaded (7), "duplicated");
        check (e.ara.numDocuments() == 1, "one document for every track on a plugin");
        check (e.ara.getTrackName (7) == "Tape track 8", "with no name, the tape track's");
        e.ara.trackName = [] (int t) { return t == 7 ? juce::String ("Lead Vox") : juce::String(); };
        e.ara.tick();
        check (e.ara.getTrackName (7) == "Lead Vox", "the channel's name reaches the plugin");
        e.ara.trackName = nullptr;
        check (e.ara.getDescription (7).name == e.ara.getDescription (3).name, "the same plugin");
        {
            std::vector<float> seven (24000);
            float bad = 1.0f;
            for (int i = 0; i < 200 && bad > 1.0e-4f; ++i)
            {
                e.ara.tick();
                juce::MessageManager::getInstance()->runDispatchLoopUntil (50);
                e.ara.render (7, 0, seven.data(), (int) seven.size());
                bad = 0.0f;
                for (size_t k = 0; k < seven.size(); ++k)
                    bad = juce::jmax (bad, std::abs (seven[k] - other[k]));
            }
            check (bad <= 1.0e-4f, "the second track in the document plays its own audio");
        }
        e.ara.clear (3);
        e.ara.save (folder);
        check (! folder.getChildFile ("ARA Track 04.bin").exists(), "a removed slot leaves no file");
        check (folder.getChildFile ("ARA Track 08.bin").exists(), "the other slot keeps its file");
        e.ara.clearAll();
        folder.deleteRecursively();
    }

    void testWowFlutterKnobs()
    {
        std::puts ("Tape: Wow and Flutter knobs");
        TestEngine e;
        auto& tape = e.tape;
        check (tape.wowAmount->get() == 100.0f && tape.flutterAmount->get() == 100.0f, "both start at 100 % (the machine as it was)");
        check (! SceneMemory::isSceneControl (*tape.wowAmount) && ! SceneMemory::isSceneControl (*tape.flutterAmount), "not part of scenes (tape machine)");
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        tape.characterOn = true;
        Buffers b (1, 2, 256);
        b.run (e);
        const auto delayBefore = tape.getRecordDelay();
        tape.wowAmount->set (500.0f);
        tape.flutterAmount->set (0.0f);
        for (int i = 0; i < 4; ++i) b.run (e);
        check (delayBefore > tape.getLatency() && tape.getRecordDelay() == delayBefore, "turning them never moves the record delay (recordings stay lined up)");
    }

    void testSceneMidi()
    {
        std::puts ("Scenes over MIDI: a controller per scene selects it, a program change is Go");
        TestEngine e;
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        auto& s = e.scenes;
        auto& fader = *e.inputStrips[0]->controls.fader;
        fader.set (70.0f);
        s.store (0, "Intro");
        fader.set (20.0f);
        s.store (2, "Verse");
        check (s.getMidiSettings().cc[0] == 1 && s.getMidiSettings().cc[98] == 99 && s.getMidiSettings().goProgram == 0,
               "defaults: scene NN on CC NN, Go on program 1");

        const auto cc = [] (int ch, int n, int v) { return juce::MidiMessage::controllerEvent (ch, n, v); };
        check (! s.handleMidi (cc (1, 1, 127), false, "keys"), "no MIDI input chosen: hardware is ignored");
        s.setMidiInput (SceneMemory::allInputs);
        check (s.handleMidi (cc (1, 1, 127), false, "keys") && s.getSelected() == 0, "CC 1 selects scene 01");
        check (! s.handleMidi (cc (1, 3, 0), false, "keys") && s.getSelected() == 0, "value 0 (a button let go) does nothing");
        check (s.handleMidi (juce::MidiMessage::programChange (1, 0), false, "keys") && s.getCurrent() == 0 && fader.get() == 70.0f,
               "program 1 is Go: scene 01 recalled");
        s.setMidiInput ("pedal");
        check (! s.handleMidi (cc (1, 3, 127), false, "keys") && s.handleMidi (cc (1, 3, 127), false, "pedal") && s.getSelected() == 2,
               "one input chosen: only it is heard");
        s.setMidiChannel (2);
        check (! s.handleMidi (cc (1, 1, 127), false, "pedal") && s.handleMidi (cc (2, 1, 127), false, "pedal"), "channel 2 only");
        s.setMidiChannel (0);

        // Learn.
        s.select (0);
        s.learn (SceneMemory::Learn::sceneCc, 0);
        s.handleMidi (cc (5, 20, 64), false, "pedal");
        check (s.getMidiSettings().cc[0] == 20 && s.getMidiSettings().cc[19] == -1 && s.getLearning() == SceneMemory::Learn::none,
               "learn: CC 20 now selects 01, scene 20 gives it up");
        s.learn (SceneMemory::Learn::goProgram);
        s.handleMidi (juce::MidiMessage::programChange (1, 9), false, "pedal");
        check (s.getMidiSettings().goProgram == 9, "learn: program 10 is Go");

        // From a MIDI page track: a clip selects scene 03 on beat 1 and presses Go on beat 2.
        auto& m = e.midi;
        const int k = m.addTrack ("Scenes");
        Midi::Clip clip;
        clip.length = 4 * Tempo::ticksPerQuarter;
        clip.controls = { { 0, 3, 127 }, { Tempo::ticksPerQuarter, Midi::programChange, 9 } };
        m.setClips (k, { clip });
        m.setToScenes (k, true);
        m.tick();
        s.select (0);
        e.tape.play();
        Buffers b (1, 2, 480);
        for (int i = 0; i < 80; ++i) b.run (e);   // 0.8 s: past beat 2
        e.tape.stop();
        m.deliverSceneMidi();
        check (s.getSelected() == 2 && s.getCurrent() == 2 && fader.get() == 20.0f, "the track selected 03 and pressed Go");
        s.setMidiFromPage (false);
        check (! s.handleMidi (cc (1, 3, 127), true, {}), "MIDI page tracks switched off: ignored");

        // Saved with the session.
        const auto saved = juce::JSON::toString (s.toVar());
        TestEngine other;
        other.scenes.fromVar (juce::JSON::parse (saved));
        const auto& o = other.scenes.getMidiSettings();
        check (o.input == "pedal" && ! o.fromMidiPage && o.goProgram == 9 && o.cc[0] == 20 && o.cc[19] == -1, "MIDI control is saved");
        const auto tracks = juce::JSON::toString (m.toVar());
        other.midi.fromVar (juce::JSON::parse (tracks), {});
        check (other.midi.sendsToScenes (0), "a track's Send to scene control is saved");
    }

    void testStopAndCopySettings()
    {
        std::puts ("Stop takes Record off (tracks stay armed); a strip's copyable settings");
        TestEngine e;
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        auto& tape = e.tape;
        tape.setArmState (0, TapeMachine::ArmState::armed);
        tape.setRecordEnabled (true);
        tape.play();
        tape.stop();
        check (! tape.isRecordEnabled(), "Stop takes the master Record off");
        check (tape.getArmState (0) == TapeMachine::ArmState::armed, "the track stays armed");

        auto& s = *e.inputStrips[9];   // ch10: its prefix must not catch ch1's and the reverse
        const auto settings = s.copyableSettings();
        const auto has = [&] (const Param* p) { return std::find (settings.begin(), settings.end(), p) != settings.end(); };
        check (! has (s.controls.fader) && ! has (s.controls.solo), "fader and solo are not copied");
        check (has (s.controls.gain) && has (s.controls.pan) && has (s.controls.mute) && has (s.eq.gain[0])
                   && has (s.comp.type) && has (s.gate.release) && has (s.controls.auxLevel[3]), "knobs and switches are");
        bool ownOnly = true;
        for (auto* p : settings)
            ownOnly = ownOnly && p->id.startsWith ("ch10.");
        check (ownOnly, "only the strip's own parameters");
        bool ch1Clean = true;
        for (auto* p : e.inputStrips[0]->copyableSettings())
            ch1Clean = ch1Clean && p->id.startsWith ("ch1.");
        check (ch1Clean, "ch1 does not pick up ch10-16");
    }

    void testArmPlayback()
    {
        std::puts ("Tape: record arm yellow plays the tape back until Record, red is input only");
        TestEngine e;
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        e.setInputSource (0, 0);
        e.tape.characterOn = false;
        auto& tape = e.tape;
        using A = TapeMachine::ArmState;

        tape.stepArmState (0);
        check (tape.getArmState (0) == A::playback && tape.arm[0]->on(), "a click: grey -> yellow (armed)");
        tape.stepArmState (0);
        check (tape.getArmState (0) == A::armed, "then red");
        tape.stepArmState (0);
        check (tape.getArmState (0) == A::off && ! tape.arm[0]->on(), "then grey");

        // A take of 0.25 on track 1.
        Buffers b (1, 2, 256);
        std::fill (b.in[0].begin(), b.in[0].end(), 0.25f);
        tape.setArmState (0, A::armed);
        tape.locate (0);   // makes room on tape for the armed track
        tape.setRecordEnabled (true);
        tape.play();
        for (int i = 0; i < 200; ++i) b.run (e);   // about 1 s
        tape.stop();
        tape.setRecordEnabled (false);
        b.run (e);

        // Now 0.5 at the input, track 1 yellow: the take plays back to tape out and return 1.
        std::fill (b.in[0].begin(), b.in[0].end(), 0.5f);
        tape.setArmState (0, A::playback);
        tape.locate (0);
        tape.play();
        for (int i = 0; i < 20; ++i) b.run (e);
        tape.takeOutputPeak (0);
        e.returnStrips[0]->takePeak();
        for (int i = 0; i < 20; ++i) b.run (e);
        const float played = tape.takeOutputPeak (0);
        const float onReturn = e.returnStrips[0]->takePeak();
        std::printf ("      yellow, no Record: tape out %.3f, return 1 %.3f\n", played, onReturn);
        check (near (played, 0.25f) && onReturn > 0.0f, "yellow without Record: the tape plays back, return 1 hears it");
        check (! tape.isRecording (0), "and nothing records");

        // Record on: input only, nothing on return 1, and it records.
        tape.setRecordEnabled (true);
        for (int i = 0; i < 20; ++i) b.run (e);
        tape.takeOutputPeak (0);
        e.returnStrips[0]->takePeak();
        for (int i = 0; i < 20; ++i) b.run (e);
        check (near (tape.takeOutputPeak (0), 0.5f) && e.returnStrips[0]->takePeak() == 0.0f && tape.isRecording (0),
               "yellow with Record: the input goes to tape, return 1 hears nothing, it records");
        tape.stop();
        tape.setRecordEnabled (false);
        b.run (e);

        // Red without Record: input only, as before.
        tape.setArmState (0, A::armed);
        tape.locate (0);
        tape.play();
        for (int i = 0; i < 20; ++i) b.run (e);
        tape.takeOutputPeak (0);
        e.returnStrips[0]->takePeak();
        for (int i = 0; i < 20; ++i) b.run (e);
        check (near (tape.takeOutputPeak (0), 0.5f) && e.returnStrips[0]->takePeak() == 0.0f, "red: input only, nothing from tape");
        tape.stop();
    }

    void testMidiOut()
    {
        std::puts ("MIDI page: a track plays hardware through a MIDI out, on its channel");
        TestEngine e;
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        auto& m = e.midi;
        auto& outs = m.outs();
        const int k = m.addTrack ("Synth");
        auto synth = std::make_unique<TestSynth> (true);
        auto* raw = synth.get();
        m.setInstrument (k, std::move (synth), {});
        check (m.getChannel (k) == 1 && m.getOutput (k).isEmpty(), "a new track: channel 1, no MIDI out");

        // A note on channel 10 (as from a groove) at bar 2, and a CC before it.
        Midi::Clip clip;
        clip.length = 8 * Tempo::ticksPerQuarter;
        clip.notes.push_back ({ 4 * Tempo::ticksPerQuarter, Tempo::ticksPerQuarter, 36, 110, 10 });
        clip.controls.push_back ({ Tempo::ticksPerQuarter, 7, 90, 10 });
        m.setClips (k, { clip });
        m.setOutput (k, "test out");
        const int port = outs.portFor ("test out");
        check (port == 0 && ! outs.isOpen (port), "the device gets a port (not opened in the tests)");
        m.tick();

        const auto run = [&] (int blocks) { Buffers b (1, 2, 480); for (int i = 0; i < blocks; ++i) b.run (e); };
        const auto queued = [&] (int forPort)
        {
            std::vector<juce::MidiMessage> v;
            for (auto& item : outs.takeQueued())
                if (item.port == forPort)
                    v.push_back (item.message());
            return v;
        };
        const auto find = [] (const std::vector<juce::MidiMessage>& v, const std::function<bool (const juce::MidiMessage&)>& f)
        {
            return std::find_if (v.begin(), v.end(), f) != v.end();
        };

        // Channel 3: everything goes out on 3.
        m.setChannel (k, 3);
        outs.takeQueued();
        e.tape.play();
        run (250);   // 2.5 s: the note is on
        auto sent = queued (port);
        check (find (sent, [] (const juce::MidiMessage& x) { return x.isNoteOn() && x.getNoteNumber() == 36 && x.getChannel() == 3; }), "the note goes out on channel 3");
        check (find (sent, [] (const juce::MidiMessage& x) { return x.isController() && x.getControllerNumber() == 7 && x.getChannel() == 3; }), "and the controller");
        check (raw->noteOns == 1, "the instrument plays it too");

        // Unplugging the track from the device mid-note ends the note there.
        m.setOutput (k, {});
        run (1);
        sent = queued (port);
        check (find (sent, [] (const juce::MidiMessage& x) { return x.isNoteOff() && x.getNoteNumber() == 36 && x.getChannel() == 3; }),
               "taking the MIDI out away sends the held note's off to it");
        e.tape.stop();
        run (1);

        // As recorded: channel 10, as in the clip. Locate past the CC: it is chased on its channel.
        m.setOutput (k, "test out");
        m.setChannel (k, MidiEngine::asRecorded);
        e.tape.locate (72000);   // 1.5 s
        outs.takeQueued();
        e.tape.play();
        run (100);
        sent = queued (port);
        check (! sent.empty() && sent.front().isController() && sent.front().getChannel() == 10 && sent.front().getControllerValue() == 90,
               "starting part-way: the controller is chased first, on channel 10");
        check (find (sent, [] (const juce::MidiMessage& x) { return x.isNoteOn() && x.getChannel() == 10; }), "as recorded: the note on channel 10");
        check (std::is_sorted (sent.begin(), sent.end(), [] (const juce::MidiMessage& a, const juce::MidiMessage& b) { return a.getTimeStamp() < b.getTimeStamp(); }),
               "queued in time order");
        e.tape.stop();
        run (1);
        sent = queued (port);
        check (find (sent, [] (const juce::MidiMessage& x) { return x.isNoteOff() && x.getChannel() == 10; }) || raw->level == 0.0f, "stop ends the note on the hardware");

        // Live keyboard on channel 2 through a channel 5 track: plays on 5, records as played (2).
        m.setChannel (k, 5);
        m.setArmed (k, true);
        e.tape.setRecordEnabled (true);
        e.tape.locate (0);
        outs.takeQueued();
        e.tape.play();
        run (10);
        m.injectLive (k, juce::MidiMessage::noteOn (2, 64, (juce::uint8) 100));
        run (20);
        m.injectLive (k, juce::MidiMessage::noteOff (2, 64));
        run (5);
        e.tape.stop();
        e.tape.setRecordEnabled (false);
        m.tick();
        sent = queued (port);
        check (find (sent, [] (const juce::MidiMessage& x) { return x.isNoteOn() && x.getNoteNumber() == 64 && x.getChannel() == 5; }), "the keyboard plays through on channel 5");
        const auto& clips = m.getClips (k);
        check (clips.size() == 2 && clips[1].notes.size() == 1 && clips[1].notes[0].channel == 2, "the take keeps the channel it was played on");
        m.setArmed (k, false);

        // Saved with the session.
        m.setOutputOffset (k, -7.5);
        m.setClockOutput ("clock out", true);
        m.setClockOffset (3.0);
        const auto saved = juce::JSON::toString (m.toVar());
        TestEngine other;
        other.midi.fromVar (juce::JSON::parse (saved), {});
        check (other.midi.getOutput (0) == "test out" && other.midi.getChannel (0) == 5 && other.midi.getOutputOffset (0) == -7.5,
               "MIDI out, channel and offset are saved");
        check (other.midi.sendsClockTo ("clock out") && other.midi.getClockOffset() == 3.0, "clock outputs and offset are saved");
        check (other.midi.getClips (0).size() == 2 && other.midi.getClips (0)[1].notes == clips[1].notes
               && other.midi.getClips (0)[0].controls == clip.controls, "channels in the clips are saved");
        juce::var old = juce::JSON::parse (saved);
        old["tracks"][0].getDynamicObject()->removeProperty ("channel");
        other.midi.fromVar (old, {});
        check (other.midi.getChannel (0) == 1, "older sessions: channel 1");
    }

    void testMidiClock()
    {
        std::puts ("MIDI clock out: song position, start / continue / stop, 24 clocks a quarter on the tempo");
        TestEngine e;
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        auto& m = e.midi;
        auto& outs = m.outs();
        m.setClockOutput ("drum machine", true);
        const int port = outs.portFor ("drum machine");
        Midi::Clip empty;   // a long clip keeps the blank tape playing
        empty.length = 64 * 4 * Tempo::ticksPerQuarter;
        m.setClips (m.addTrack(), { empty });
        m.tick();
        const auto run = [&] (int blocks) { Buffers b (1, 2, 480); for (int i = 0; i < blocks; ++i) b.run (e); };
        const auto bytes = [&]
        {
            std::vector<int> v;
            for (auto& item : outs.takeQueued())
                if (item.port == port)
                    v.push_back (item.data[0]);
            return v;
        };
        const auto count = [] (const std::vector<int>& v, int status) { return (int) std::count (v.begin(), v.end(), status); };

        run (2);
        check (bytes().empty(), "nothing while the tape is stopped");

        // From the top at 120: start, then a clock every 1/48 s.
        e.tape.play();
        run (100);   // 1 s
        auto v = bytes();
        check (v.size() >= 2 && v[0] == 0xf2 && v[1] == 0xfa, "song position 0, then start");
        std::printf ("      %d clocks in 1 s at 120\n", count (v, 0xf8));
        check (count (v, 0xf8) == 48, "48 clocks a second at 120 BPM");
        e.tape.stop();
        run (1);
        v = bytes();
        check (count (v, 0xfc) == 1, "stop");

        // From part-way (1.1 s = beat 3 + a bit): song position on the next sixteenth, continue.
        e.tape.locate (52800);
        e.tape.play();
        run (1);
        std::vector<MidiOuts::Item> items = outs.takeQueued();
        check (items.size() >= 2 && items[0].data[0] == 0xf2 && items[1].data[0] == 0xfb, "song position, then continue");
        if (! items.empty())
        {
            const int spp = items[0].data[1] | (items[0].data[2] << 7);
            std::printf ("      song position %d sixteenths\n", spp);
            check (spp == 9, "1.1 s at 120 is 8.8 sixteenths: the next one is 9");
        }
        // Locate while playing: stop, then a new position.
        e.tape.locate (96000);
        run (2);
        v = bytes();
        check (v.size() >= 3 && v[0] == 0xfc && v[1] == 0xf2 && v[2] == 0xfb, "a locate while playing: stop, song position, continue");

        // Twice the tempo, twice the clocks.
        e.tape.stop();
        run (1);
        e.tempo.bpm->set (240.0f);
        e.tape.locate (0);
        bytes();
        e.tape.play();
        run (100);
        v = bytes();
        check (count (v, 0xf8) == 96, "96 clocks a second at 240 BPM");

        // Switched off while running: stop goes out, and nothing after.
        m.setClockOutput ("drum machine", false);
        run (5);
        v = bytes();
        check (v.size() == 1 && v[0] == 0xfc, "switching the clock off while running sends stop");
        e.tape.stop();
        run (1);
    }

    void testClickJack()
    {
        using P = AudioEngine::Patch;
        std::puts ("The click on the patch bay");
        TestEngine e;
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1, 2, 3 }));
        e.masterInserts.setSlot (0, std::make_unique<TestPlugin> (1.0f, 100), testDescription ("Delay 100"));
        e.tape.characterOn = false;
        const std::vector<float> silence (480000, 0.0f);
        e.tape.writeTrack (0, 0, silence.data(), (int) silence.size());   // a blank tape does not play
        e.tape.setLength ((juce::int64) silence.size());
        e.tempo.clickOn->set (1.0f);
        e.tempo.clickMain->set (0.0f);
        e.setPatch (P::interfaceOut + 3, PatchMask::bit (P::clickOut));

        Buffers b (1, 4, 256);
        std::vector<float> outs[4];
        const auto play = [&]
        {
            for (auto& o : outs) o.clear();
            e.tape.locate (0);
            b.run (e);
            e.tape.play();
            for (int i = 0; i < 100; ++i)
            {
                b.run (e);
                for (int o = 0; o < 4; ++o)
                    outs[o].insert (outs[o].end(), b.out[(size_t) o].begin(), b.out[(size_t) o].end());
            }
            e.tape.stop();
            for (int i = 0; i < 40; ++i) b.run (e);
        };
        const auto peak = [] (const std::vector<float>& v) { float p = 0.0f; for (float x : v) p = juce::jmax (p, std::abs (x)); return p; };
        const auto first = [] (const std::vector<float>& v) { for (size_t i = 0; i < v.size(); ++i) if (std::abs (v[i]) > 0.001f) return (int) i; return -1; };
        play();
        check (peak (outs[3]) > 0.05f, "click jack into interface out 4");
        check (peak (outs[0]) < 0.001f && peak (outs[1]) < 0.001f && peak (outs[2]) < 0.001f, "and nowhere else with its main send off");
        const int withMix = first (outs[3]);
        check (std::abs (b.out[3][200]) == 0.0f, "silent once the tape has stopped");

        PatchPreset::builtIn()[2].recall (e);
        check (! e.getPatch (P::interfaceOut + 3).test (P::clickOut), "External Mix takes the output for the tape");
        e.setPatch (P::interfaceOut + 3, PatchMask::bit (P::clickOut));
        play();
        check (first (outs[3]) == withMix - 100, "External Mix: the click is in step with the tape outs, not the plugins");
        const auto kept = PatchPreset::listFromVar (PatchPreset::listToVar ([&] { auto p = PatchPreset::capture (e); p.name = "A"; return std::vector<PatchPreset> { p }; }()));
        check (kept.size() == 1 && kept[0].matches (e), "a saved patch keeps the click's cable");
    }

    void testClickStrip()
    {
        std::puts ("Click strip: aux sends for the headphones, the main send, pan, EQ");
        TestEngine e;
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1, 2 }));
        e.setAuxOutput (2, 2);   // Aux 3 on interface output 3
        auto& t = e.tempo;
        t.clickOn->set (1.0f);
        t.clickMain->set (0.0f);
        t.clickAux[2]->set (1.0f);
        e.tape.arm[0]->set (1.0f);
        e.tape.setRecordEnabled (true);
        e.tape.play();
        Buffers b (1, 3, 480);
        float mainPeak = 0.0f, auxPeak = 0.0f;
        for (int k = 0; k < 10; ++k)
        {
            b.run (e);
            for (int i = 0; i < b.n; ++i)
            {
                mainPeak = juce::jmax (mainPeak, std::abs (b.out[0][(size_t) i]), std::abs (b.out[1][(size_t) i]));
                auxPeak = juce::jmax (auxPeak, std::abs (b.out[2][(size_t) i]));
            }
        }
        std::printf ("      main %.4f, aux 3 %.4f\n", mainPeak, auxPeak);
        check (mainPeak < 0.001f, "main send off: nothing on the main outs");
        check (auxPeak > 0.1f, "the click is on aux 3's output");

        // Main on, panned hard left.
        e.tape.stop();
        e.tape.locate (0);
        t.clickMain->set (1.0f);
        t.clickPan->set (-1.0f);
        t.clickAux[2]->set (0.0f);
        e.tape.play();
        float left = 0.0f, right = 0.0f;
        for (int k = 0; k < 10; ++k)
        {
            b.run (e);
            for (int i = 0; i < b.n; ++i)
            {
                left = juce::jmax (left, std::abs (b.out[0][(size_t) i]));
                right = juce::jmax (right, std::abs (b.out[1][(size_t) i]));
            }
        }
        check (left > 0.1f && right < 0.001f, "panned left: only the left main out");
        e.tape.stop();
        e.tape.setRecordEnabled (false);
        check (e.params.find ("click.eq.hf.gain") != nullptr && ! SceneMemory::isSceneControl (*e.params.find ("click.eq.hf.gain")),
               "the click EQ is there and stays out of scenes");
    }

    void testExports()
    {
        std::puts ("Exports: Bounce Song records the main mix in real time; Export From Tape writes tracks straight off the tape");
        const auto dir = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("Oxide export test");
        dir.deleteRecursively();
        {
            TestEngine e;
            e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
            // Track 2: a ramp, track 5: a constant; track 1 stays blank.
            std::vector<float> ramp (48000), level (48000, 0.25f);
            for (size_t i = 0; i < ramp.size(); ++i)
                ramp[i] = (float) i / 48000.0f;
            e.tape.writeTrack (1, 0, ramp.data(), (int) ramp.size());
            e.tape.writeTrack (4, 0, level.data(), (int) level.size());
            e.returnStrips[4]->name = "Bass";
            juce::Array<juce::File> written;
            const auto r = Session::exportTapeTracks (e, dir, "Song", { 1, 4 }, 12000, 36000, {}, &written);
            check (r.ok && written.size() == 2, "two tracks written");
            check (written.size() == 2 && written[0].getFileName() == "Song Track 02.wav" && written[1].getFileName() == "Song Track 05 Bass.wav",
                   "named by track (and the renamed return strip)");
            juce::AudioFormatManager fm;
            fm.registerBasicFormats();
            if (written.size() == 2)
            {
                std::unique_ptr<juce::AudioFormatReader> reader (fm.createReaderFor (written[0]));
                check (reader != nullptr && reader->numChannels == 1 && reader->lengthInSamples == 24000 && reader->bitsPerSample == 24,
                       "mono, 24-bit, In to Out long");
                if (reader != nullptr)
                {
                    juce::AudioBuffer<float> b (1, 24000);
                    reader->read (&b, 0, 24000, 0, true, false);
                    check (std::abs (b.getSample (0, 0) - 0.25f) < 1.0e-5f && std::abs (b.getSample (0, 23999) - 35999.0f / 48000.0f) < 1.0e-5f,
                           "the audio exactly as it is on the tape");
                }
            }
        }
        {
            // Bounce: an interface input through strip 1 to main, captured from the audio callback.
            TestEngine e;
            e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
            mapOnly (e, 0, 0);
            const auto file = dir.getChildFile ("Bounce.wav");
            juce::TimeSliceThread thread ("test writer");
            thread.startThread();
            juce::WavAudioFormat wav;
            auto stream = file.createOutputStream();
            auto* writer = wav.createWriterFor (stream.get(), 48000.0, 2, 24, {}, 0);
            stream.release();
            auto threaded = std::make_unique<juce::AudioFormatWriter::ThreadedWriter> (writer, thread, 1 << 16);
            e.inputStrips[1]->controls.solo->set (1.0f);   // a silent strip soloed: ignored by the bounce
            e.startBounce (threaded.get(), 0, 4800);
            Buffers b (1, 2, 480);
            std::fill (b.in[0].begin(), b.in[0].end(), 0.5f);
            for (int k = 0; k < 20; ++k)
                b.run (e);
            check (e.isBounceDone() && e.getBounced() == 4800, "stops after the samples it was asked for");
            e.stopBounce();
            threaded = nullptr;
            thread.stopThread (2000);
            juce::AudioFormatManager fm;
            fm.registerBasicFormats();
            std::unique_ptr<juce::AudioFormatReader> reader (fm.createReaderFor (file));
            check (reader != nullptr && reader->numChannels == 2 && reader->lengthInSamples == 4800, "a stereo file of that length");
            if (reader != nullptr)
            {
                juce::AudioBuffer<float> got (2, 4800);
                reader->read (&got, 0, 4800, 0, true, true);
                check (std::abs (got.getSample (0, 4000) - 0.5f * pan) < 1.0e-4f, "the main mix, as the main outs carry it");
                check (std::abs (b.out[0][479] - 0.5f * pan) < 1.0e-4f, "while bouncing the main outs ignore solo too");
            }
        }
        dir.deleteRecursively();
    }

    void testWowFlutter()
    {
        std::puts ("Tape: wow and flutter");
        const int off = wowWander (0, false), slow = wowWander (0, true), fast = wowWander (2, true);
        std::printf ("      click timing wander over 4 s: W&F off %d samples, 7.5 ips %d, 30 ips %d\n", off, slow, fast);
        check (off == 0, "off: perfectly steady");
        check (slow >= 6 && slow <= 22, "7.5 ips: subtle wander (about +/-0.2 ms)");
        check (fast < slow && fast >= 1, "30 ips: steadier than 7.5 ips");
    }

    void testOldCompressorSession()
    {
        std::puts ("Sessions: older compressor settings");
        const auto folder = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("Oxide3216TestOldComp");
        folder.deleteRecursively();
        folder.createDirectory();
        // ch1: before 0.1.0 (Input / Output); ch2: 0.1.0 (Threshold / Make-up); ch3: with a compressor type.
        folder.getChildFile (Session::fileName).replaceWithText (
            R"({ "format": "Oxide-3216 session", "controls": { "ch1.comp.input": 4.0, "ch1.comp.output": -2.0,)"
            R"( "ch2.comp.thr": -30.0, "ch2.comp.makeup": 10.0, "ch3.comp.type": 3.0 } })");

        TestEngine e;
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        check (Session::load (e, nullptr, folder).ok, "old session loaded");
        const auto& c1 = e.inputStrips[0]->comp;
        const auto& c2 = e.inputStrips[1]->comp;
        check (c1.getType() == ChannelCompressor::fet76 && c2.getType() == ChannelCompressor::fet76,
               "sessions from before the compressor types keep the 76");
        check (c1.fet.input->get() == 4.0f && c1.fet.output->get() == -2.0f, "Input 4 / Output -2 load as they were");
        std::printf ("      threshold -30, make-up +10 -> Input %.2f, Output %.2f\n", c2.fet.input->get(), c2.fet.output->get());
        check (near (c2.fet.input->get(), 16.0f / 3.0f, 1.0e-4f) && near (c2.fet.output->get(), -6.0f, 1.0e-4f),
               "0.1.0 threshold -30 / make-up +10 -> Input 5.33 (16 dB) / Output -6 (the same sound)");
        check (e.inputStrips[2]->comp.getType() == ChannelCompressor::sslG, "a session's compressor type is kept");
        folder.deleteRecursively();
    }

    void testOldTrimSession()
    {
        std::puts ("Sessions: the preamp gain knob used to be called Trim");
        const auto folder = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("Oxide3216TestOldTrim");
        folder.deleteRecursively();
        folder.createDirectory();
        // ch1: before 0.1.6 (one "trim", the preamp gain); ch2: with gain and trim. Scene 1 is from before 0.1.6.
        folder.getChildFile (Session::fileName).replaceWithText (
            R"({ "format": "Oxide-3216 session", "controls": { "ch1.trim": 25.0, "ch2.gain": 10.0, "ch2.trim": -4.0, "ch2.gain.link": 0.0 },)"
            R"( "scenes": { "scenes": [ { "number": 1, "title": "Old", "values": { "ch3.trim": 18.0 } } ] } })");

        TestEngine e;
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        check (Session::load (e, nullptr, folder).ok, "old session loaded");
        const auto& c1 = e.inputStrips[0]->controls;
        const auto& c2 = e.inputStrips[1]->controls;
        check (c1.gain->get() == 25.0f && c1.trim->get() == 0.0f && c1.gainLink->on(),
               "an old Trim of +25 loads as Gain +25, trim 0, linked");
        check (c2.gain->get() == 10.0f && c2.trim->get() == -4.0f && ! c2.gainLink->on(), "gain, trim and link load as saved");
        e.scenes.recall (0);
        const auto& c3 = e.inputStrips[2]->controls;
        check (c3.gain->get() == 18.0f && c3.trim->get() == 0.0f, "an old scene's Trim recalls as the gain");
        folder.deleteRecursively();
    }

    std::vector<float> readWav (const juce::File& file)
    {
        juce::AudioFormatManager fm;
        fm.registerBasicFormats();
        std::unique_ptr<juce::AudioFormatReader> reader (fm.createReaderFor (file));
        if (reader == nullptr)
            return {};
        std::vector<float> data ((size_t) reader->lengthInSamples);
        float* channels[] = { data.data() };
        reader->read (channels, 1, 0, (int) data.size());
        return data;
    }

    std::vector<float> readTape (TapeMachine& tape, int track, juce::int64 n)
    {
        std::vector<float> data ((size_t) n);
        tape.readTrack (track, 0, data.data(), (int) n);
        return data;
    }

    void testTapeFilesLoad (const juce::File& folder, const std::vector<float>& track4)   // own function: two engines overflow the stack
    {
        TestEngine b;
        b.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        check (Session::load (b, nullptr, folder).ok, "session loaded");
        check (readTape (b.tape, 3, 2500) == track4 && ! b.tape.trackHasAudio (1), "loaded tape matches the files the tape wrote");
    }

    void testTapeFileRate()
    {
        std::puts ("Tape files: a track file's header names the tape's sample rate");
        const auto dir = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("Oxide3216TestRate");
        dir.deleteRecursively();
        dir.createDirectory();
        const auto file = dir.getChildFile (Session::trackFileName (0));
        const auto headerRate = [&]
        {
            juce::FileInputStream in (file);
            in.setPosition (24);
            return in.readInt();
        };
        {
            // A 48 kHz file (written before the interface changed rate): mono float, 1000 samples.
            juce::FileOutputStream out (file);
            out.write ("RIFF", 4); out.writeInt (36 + 4000); out.write ("WAVE", 4);
            out.write ("fmt ", 4); out.writeInt (16); out.writeShort (3); out.writeShort (1);
            out.writeInt (48000); out.writeInt (48000 * 4); out.writeShort (4); out.writeShort (32);
            out.write ("data", 4); out.writeInt (4000);
            for (int i = 0; i < 1000; ++i) out.writeFloat (0.25f);
        }
        {
            TestEngine e;
            TapeFiles files (e.tape);
            files.setFolder (dir);
            files.flush();
            check (headerRate() == 48000, "no audio device yet (rate only a default): left alone");
            e.prepare (44100.0, channels ({ 0 }), channels ({ 0, 1 }));
            files.flush();
            check (headerRate() == 44100, "at 44.1 kHz the header says 44100");
            juce::FileInputStream in (file);
            in.setPosition (28);
            const int byteRate = in.readInt();
            in.setPosition (44);
            check (byteRate == 44100 * 4 && in.readFloat() == 0.25f && file.getSize() == 44 + 4000, "byte rate too; the audio is untouched");
            files.setFolder ({});
        }
        dir.deleteRecursively();
    }

    void testTapeFiles()
    {
        std::puts ("Tape files: recording goes straight to the session's track WAVs");
        const auto folder = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("Oxide3216TestTapeFiles");
        folder.deleteRecursively();
        const auto file2 = folder.getChildFile ("Track 02.wav"), file4 = folder.getChildFile ("Track 04.wav");

        TestEngine a;
        a.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        TapeFiles files (a.tape);
        files.setFolder (folder);

        std::vector<float> take (150000);
        for (size_t i = 0; i < take.size(); ++i)
            take[i] = 0.3f * (float) std::sin ((double) i * 0.0523);
        a.tape.writeTrack (1, 0, take.data(), (int) take.size());
        a.tape.setLength ((juce::int64) take.size());
        check (files.flush().isEmpty() && file2.existsAsFile() && ! folder.getChildFile ("Track 01.wav").exists(), "a take makes its track file");
        check (readWav (file2) == take, "the file holds the take bit for bit");

        // A punch in the middle: only that part of the file is rewritten.
        std::vector<float> punch (1000, 0.5f);
        a.tape.writeTrack (1, 70000, punch.data(), (int) punch.size());
        std::copy (punch.begin(), punch.end(), take.begin() + 70000);
        check (files.flush().isEmpty() && readWav (file2) == take, "a punch-in lands in the file");

        // Recording past the end grows the file; the gap is silence.
        a.tape.writeTrack (1, 300000, punch.data(), (int) punch.size());
        take.resize (301000, 0.0f);
        std::copy (punch.begin(), punch.end(), take.begin() + 300000);
        check (files.flush().isEmpty() && readWav (file2) == take, "recording past the end grows the file, silence between");

        a.tape.eraseSection (1, 0, 10000);
        check (files.flush().isEmpty() && readWav (file2) == readTape (a.tape, 1, 301000), "erasing a section erases it in the file");

        a.tape.eraseTrack (1);
        check (files.flush().isEmpty() && ! file2.exists(), "erasing a track deletes its file");

        // A file written whole by Session::save (JUCE's own WAV layout) is patched too.
        a.tape.writeTrack (3, 0, punch.data(), (int) punch.size());
        a.tape.setLength (1000);
        check (Session::save (a, folder).ok && file4.existsAsFile(), "full save");
        a.tape.markFilesInStep();
        files.setFolder (folder);
        std::vector<float> more (2000, -0.25f);
        a.tape.writeTrack (3, 500, more.data(), (int) more.size());
        check (files.flush().isEmpty() && readWav (file4) == readTape (a.tape, 3, 2500), "an older track file takes changes too");

        // session.json alone, then load: the files the tape wrote are the session's audio.
        a.tape.setLength (2500);
        check (Session::saveSettings (a, folder).ok, "settings saved");
        testTapeFilesLoad (folder, readTape (a.tape, 3, 2500));
        folder.deleteRecursively();
    }

    void testSessions()
    {
        std::puts ("Sessions: save, load, export");
        const auto folder = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("Oxide3216TestSession");
        folder.deleteRecursively();

        std::vector<float> take (100000);
        for (size_t i = 0; i < take.size(); ++i)
            take[i] = 0.3f * (float) std::sin ((double) i * 0.0523);   // ~400 Hz at -10 dBFS

        Session::TrackRevisions written {};
        {
            TestEngine a;
            a.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
            a.projectName = "My Song";
            a.inputStrips[2]->controls.trim->set (7.5f);
            a.inputStrips[2]->eq.gain[FourBandEq::HMF]->set (-4.0f);
            a.returnStrips[5]->controls.fader->set (64.0f);
            a.busComp.ratio->set (4.0f);
            a.tape.speed->set (0.0f);
            a.inputStrips[0]->name = "Kick";
            a.subNames[1] = "Drums";
            a.auxNames[0] = "Plate";
            a.setPatch (AudioEngine::Patch::returnIn + 3, std::uint64_t (1) << (AudioEngine::Patch::auxOut + 1));
            a.tape.writeTrack (4, 0, take.data(), (int) take.size());
            a.tape.setLength ((juce::int64) take.size());
            a.tape.setInPoint (1000);
            a.tape.setOutPoint (5000);
            a.tape.loopOn = true;
            a.tape.setMemory (2, 4321);
            a.tape.setMemory (98, 8765);   // memory 99
            a.returnStrips[2]->scribbleColour = 4;   // green
            const auto r = Session::save (a, folder, &written);
            check (r.ok, "session saved");
            check (folder.getChildFile ("session.json").existsAsFile() && folder.getChildFile ("Track 05.wav").existsAsFile()
                   && ! folder.getChildFile ("Track 01.wav").exists(), "session.json plus a WAV for each track with audio");

            // Saving again without changes does not rewrite the track.
            const auto before = folder.getChildFile ("Track 05.wav").getLastModificationTime();
            juce::Thread::sleep (1100);
            Session::save (a, folder, &written);
            check (folder.getChildFile ("Track 05.wav").getLastModificationTime() == before, "unchanged tracks are not rewritten");
        }
        {
            TestEngine b;
            b.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
            const auto r = Session::load (b, nullptr, folder);
            check (r.ok, "session loaded");
            check (b.projectName.toString() == "My Song", "project name");
            check (b.inputStrips[2]->controls.trim->get() == 7.5f && b.inputStrips[2]->eq.gain[FourBandEq::HMF]->get() == -4.0f
                   && b.returnStrips[5]->controls.fader->get() == 64.0f && b.busComp.ratio->get() == 4.0f && b.tape.speed->get() == 0.0f,
                   "controls restored");
            check (b.inputStrips[0]->name == "Kick" && b.inputStrips[1]->name == "Input 2", "strip names restored");
            check (b.subNames[1] == "Drums" && b.subNames[0] == "Sub 1" && b.auxNames[0] == "Plate" && b.auxNames[1] == "A2", "sub and aux names restored");
            check (b.getPatch (AudioEngine::Patch::returnIn + 3) == (std::uint64_t (1) << (AudioEngine::Patch::auxOut + 1)), "patch cables restored");
            check (b.tape.getLength() == (juce::int64) take.size() && b.tape.getInPoint() == 1000 && b.tape.getOutPoint() == 5000 && b.tape.loopOn,
                   "tape length and locators restored");
            check (b.tape.getMemory (2) == 4321 && b.tape.getMemory (98) == 8765 && b.tape.getMemory (0) == -1, "locate memories restored (all 99)");
            check (b.returnStrips[2]->scribbleColour == 4 && b.inputStrips[2]->scribbleColour == 0, "scribble strip colours restored");
            std::vector<float> got (take.size());
            b.tape.readTrack (4, 0, got.data(), (int) got.size());
            check (got == take, "track audio restored bit for bit (32-bit float WAV)");

            // Export the mix (track 5 through return 5, everything else at defaults).
            b.inputStrips[0]->controls.solo->set (1.0f);   // a silent strip soloed: the export ignores it
            const auto wav = folder.getChildFile ("mix.wav");
            const auto e = Session::exportMix (b, wav, 0, b.tape.getLength(), 1.0, [] (double) { return true; });
            check (e.ok, "export finished");
            juce::AudioFormatManager fm;
            fm.registerBasicFormats();
            std::unique_ptr<juce::AudioFormatReader> reader (fm.createReaderFor (wav));
            check (reader != nullptr && reader->bitsPerSample == 24 && reader->numChannels == 2, "24-bit stereo WAV");
            if (reader != nullptr)
            {
                check (reader->lengthInSamples == (juce::int64) take.size() + 48000, "length = tape + 1 s tail");
                float lo[2] {}, hi[2] {};
                juce::Range<float> ranges[2];
                reader->readMaxLevels (0, reader->lengthInSamples, ranges, 2);
                const float peak = juce::jmax (ranges[0].getEnd(), -ranges[0].getStart());
                std::printf ("      exported peak %.1f dBFS\n", toDb (peak));
                check (peak > 0.05f && peak <= AudioEngine::limiterCeiling + 1.0e-3f, "mix is in the file, under the -3 dBFS limiter");
                juce::ignoreUnused (lo, hi);
            }
            check (! b.tape.isPlaying() && b.tape.getPosition() == 0 && ! b.tape.exporting, "transport put back after export");
            b.inputStrips[0]->controls.solo->set (0.0f);

            // In to Out, into the Bounced Audio folder (created by the export).
            const auto bounced = Session::bounceFolder (folder);
            check (! bounced.exists(), "no Bounced Audio folder before exporting into it");
            const auto part = bounced.getChildFile ("part.wav");
            const auto e2 = Session::exportMix (b, part, b.tape.getInPoint(), b.tape.getOutPoint(), 0.0, [] (double) { return true; });
            std::unique_ptr<juce::AudioFormatReader> partReader (fm.createReaderFor (part));
            check (e2.ok && bounced.isDirectory() && partReader != nullptr, "In to Out export written into Bounced Audio");
            check (partReader != nullptr && partReader->lengthInSamples == 4000, "length = Out - In (4000 samples), no tail");
            partReader.reset();
            check (b.tape.getPosition() == 0 && ! b.tape.isPlaying(), "transport put back after a region export");
            check (! Session::exportMix (b, part, 5000, 1000, 0.0, [] (double) { return true; }).ok, "Out before In is refused");
        }
        {
            TestEngine c;
            c.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
            c.inputStrips[0]->controls.trim->set (10.0f);
            c.tape.writeTrack (0, 0, take.data(), 1000);
            Session::reset (c);
            check (c.inputStrips[0]->controls.trim->get() == 0.0f && c.tape.getLength() == 0 && ! c.tape.trackHasAudio (0), "new session clears everything");
        }
        folder.deleteRecursively();
    }

    void testImport()
    {
        std::puts ("Import audio onto tape tracks");
        const auto dir = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("Oxide3216TestImport");
        dir.deleteRecursively();
        dir.createDirectory();

        const auto writeWav = [] (const juce::File& f, double rate, const std::vector<std::vector<float>>& chans)
        {
            juce::WavAudioFormat wav;
            f.deleteFile();
            std::unique_ptr<juce::OutputStream> out (f.createOutputStream().release());
            std::unique_ptr<juce::AudioFormatWriter> w (wav.createWriterFor (out.get(), rate, (unsigned) chans.size(), 32, {}, 0));
            if (w == nullptr)
                return false;
            out.release();
            std::vector<const float*> ptrs;
            for (auto& c : chans)
                ptrs.push_back (c.data());
            return w->writeFromFloatArrays (ptrs.data(), (int) ptrs.size(), (int) chans[0].size());
        };

        std::vector<float> mono (70000), left (44100), right (44100);
        for (size_t i = 0; i < mono.size(); ++i)
            mono[i] = 0.25f * (float) std::sin ((double) i * 0.05);
        for (size_t i = 0; i < left.size(); ++i)
        {
            left[i] = 0.5f * (float) std::sin (juce::MathConstants<double>::twoPi * 441.0 * (double) i / 44100.0);
            right[i] = 0.1f * (float) std::sin (juce::MathConstants<double>::twoPi * 441.0 * (double) i / 44100.0);
        }
        const auto monoFile = dir.getChildFile ("mono.wav"), stereoFile = dir.getChildFile ("stereo.wav");
        check (writeWav (monoFile, 48000.0, { mono }) && writeWav (stereoFile, 44100.0, { left, right }), "test files written");

        TestEngine e;
        e.prepare (48000.0, channels ({ 0 }), channels ({ 0, 1 }));
        const auto none = [] (double) { return true; };

        auto info = AudioImport::probe (stereoFile);
        check (info.ok && info.channels == 2 && info.tracksNeeded() == 2 && info.sampleRate == 44100.0 && info.length == 44100, "probe: stereo 44.1 kHz, 1 s");
        check (! AudioImport::probe (dir.getChildFile ("missing.wav")).ok, "probe: unreadable file is refused");

        // Mono at the tape's rate: bit for bit, from the start position given.
        auto a = AudioImport::read (monoFile, 48000.0, e.tape.getCapacity(), none);
        check (a.ok && a.channels.size() == 1 && a.length() == (juce::int64) mono.size() && a.channels[0] == mono, "mono, same rate: unchanged");
        AudioImport::place (e.tape, a, 6, 1000);
        std::vector<float> got (mono.size());
        e.tape.readTrack (6, 1000, got.data(), (int) got.size());
        check (got == mono && e.tape.trackHasAudio (6) && ! e.tape.trackHasAudio (5) && ! e.tape.trackHasAudio (7), "mono lands on track 7 only");
        check (e.tape.getLength() == 1000 + (juce::int64) mono.size(), "tape length covers the import");

        // Stereo at 44.1 kHz onto tracks 15 + 16: converted to 48 kHz, left and right on their own tracks.
        a = AudioImport::read (stereoFile, 48000.0, e.tape.getCapacity(), none);
        check (a.ok && a.channels.size() == 2 && a.length() == 48000, "stereo converted to 48 kHz: 1 s = 48000 samples");
        AudioImport::place (e.tape, a, 14, 0);
        std::vector<float> l (48000), r (48000);
        e.tape.readTrack (14, 0, l.data(), 48000);
        e.tape.readTrack (15, 0, r.data(), 48000);
        float peakL = 0, peakR = 0;
        for (int i = 4800; i < 43200; ++i)
        {
            peakL = juce::jmax (peakL, std::abs (l[(size_t) i]));
            peakR = juce::jmax (peakR, std::abs (r[(size_t) i]));
        }
        check (std::abs (peakL - 0.5f) < 0.02f && std::abs (peakR - 0.1f) < 0.01f, "left on track 15, right on track 16, levels kept");
        {
            // Any two tracks: left on 10, right on 3.
            AudioImport::place (e.tape, a, 9, 0, 2);
            std::vector<float> l2 (48000), r2 (48000);
            e.tape.readTrack (9, 0, l2.data(), 48000);
            e.tape.readTrack (2, 0, r2.data(), 48000);
            check (l2 == l && r2 == r && ! e.tape.trackHasAudio (10), "a stereo file onto any two tracks: left on 10, right on 3");
        }
        int crossings = 0;
        for (int i = 4801; i < 43200; ++i)
            crossings += (l[(size_t) i - 1] < 0.0f) != (l[(size_t) i] < 0.0f) ? 1 : 0;
        check (std::abs (crossings - 2 * 441 * 38400 / 48000) <= 2, "pitch kept after rate conversion (441 Hz)");
        check (e.tape.getLength() == 1000 + (juce::int64) mono.size(), "a shorter import does not shorten the tape");

        // Cancel and truncation.
        a = AudioImport::read (monoFile, 48000.0, e.tape.getCapacity(), [] (double) { return false; });
        check (! a.ok && a.channels.empty(), "cancel stops the import");
        a = AudioImport::read (monoFile, 48000.0, 5000, none);
        check (a.ok && a.truncated && a.length() == 5000, "cut off at the end of the tape");

        dir.deleteRecursively();
    }

    void testNoDeviceIsSafe()
    {
        std::puts ("Callback with zero channels");
        TestEngine e;
        e.prepare (48000.0, {}, {});
        Buffers b (0, 0, 64);
        b.run (e);
        check (true, "no crash");
    }

    /** Worst case: every strip with all EQ bands, gate, compressor and all sends on,
        16 tracks playing back, 64-sample blocks. Reports CPU use of one core. */
    /** Times every block: the average says little about dropouts, the slowest blocks do. */
    void reportBlockTimes (const char* what, std::vector<double>& ms)
    {
        const double budget = 64.0 / 48.0;   // ms per 64-sample block at 48 kHz
        std::sort (ms.begin(), ms.end());
        double sum = 0.0;
        for (auto x : ms) sum += x;
        const auto pct = [&] (double p) { return ms[(size_t) juce::jlimit (0.0, (double) ms.size() - 1, p * (double) ms.size())]; };
        const auto over = std::count_if (ms.begin(), ms.end(), [&] (double x) { return x > budget * 0.5; });
        std::printf ("  %s: average %.3f ms, 99%% %.3f ms, 99.9%% %.3f ms, slowest %.3f ms (budget %.3f ms); %d blocks over half the budget\n",
                     what, sum / (double) ms.size(), pct (0.99), pct (0.999), ms.back(), budget, (int) over);
    }

    void benchmark()
    {
        std::puts ("\nBenchmark (worst case, 64-sample blocks, 48 kHz):");
        TestEngine e;
        // BENCH_PRIORITY=1: time-critical, like a real audio thread, so the slowest blocks are the engine's
        // own and not Windows scheduling. BENCH_NO_CHARACTER=1: tape character off.
        if (juce::SystemStats::getEnvironmentVariable ("BENCH_PRIORITY", {}) == "1")
        {
           #if JUCE_WINDOWS
            SetThreadPriority (GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
           #endif
        }
        if (juce::SystemStats::getEnvironmentVariable ("BENCH_NO_CHARACTER", {}) == "1")
            e.tape.characterOn = false;
        auto all = [&] (auto fn) { for (auto* s : e.inputStrips) fn (*s); for (auto* s : e.returnStrips) fn (*s); };
        all ([] (ChannelStrip& s)
        {
            for (int b = 0; b < FourBandEq::numBands; ++b)
                s.eq.gain[b]->set (3.0f);
            s.controls.hpf->set (80.0f);
            s.gate.threshold->set (-50.0f);
            s.comp.in->set (1.0f);
            s.comp.type->set ((float) ChannelCompressor::fet76);
            s.comp.fet.input->set (5.0f);
            for (int k = 0; k < Config::numAux; ++k)
                s.controls.auxLevel[k]->set (0.5f);
            s.controls.sub[0]->set (1.0f);
        });
        for (auto* eq : e.groupEq)
            eq->gain[0]->set (2.0f);

        juce::BigInteger ins;
        ins.setRange (0, 16, true);
        e.prepare (48000.0, ins, channels ({ 0, 1 }));

        // Fill 16 tracks with 10 s of noise by recording, then play them back.
        Buffers b (16, 2, 64);
        juce::Random rnd (1);
        auto fill = [&] { for (auto& ch : b.in) for (auto& x : ch) x = rnd.nextFloat() * 0.2f - 0.1f; };
        for (int t = 0; t < TapeMachine::numTracks; ++t)
            e.tape.arm[(size_t) t]->set (1.0f);
        e.tape.setRecordEnabled (true);
        e.tape.play();
        const int blocks = 48000 * 10 / 64;
        std::vector<double> recordMs;
        for (int i = 0; i < blocks; ++i)
        {
            if (i % 64 == 0)
                e.tape.service();
            fill();
            const auto t0 = juce::Time::getHighResolutionTicks();
            b.run (e);
            recordMs.push_back (1000.0 * juce::Time::highResolutionTicksToSeconds (juce::Time::getHighResolutionTicks() - t0));
        }
        reportBlockTimes ("recording 16 tracks", recordMs);
        e.tape.stop();
        e.tape.setRecordEnabled (false);
        for (int t = 0; t < TapeMachine::numTracks; ++t)
            e.tape.arm[(size_t) t]->set (0.0f);
        e.tape.locate (0);
        e.tape.play();

        const auto start = juce::Time::getHighResolutionTicks();
        std::vector<double> playMs;
        for (int i = 0; i < blocks; ++i)
        {
            fill();
            const auto t0 = juce::Time::getHighResolutionTicks();
            b.run (e);
            playMs.push_back (1000.0 * juce::Time::highResolutionTicksToSeconds (juce::Time::getHighResolutionTicks() - t0));
            if (juce::SystemStats::getEnvironmentVariable ("BENCH_TRACE", {}) == "1" && playMs.back() > 0.4)
                std::printf ("    slow block %d: %.3f ms at tape sample %lld (%lld into its chunk)\n", i, playMs.back(),
                             (long long) e.tape.getPosition(), (long long) (e.tape.getPosition() % TapeMachine::chunkSize));
        }
        reportBlockTimes ("playing 16 tracks", playMs);
        const double secs = juce::Time::highResolutionTicksToSeconds (juce::Time::getHighResolutionTicks() - start);
        std::printf ("  10 s of audio processed in %.2f s: %.0f%% of one CPU core\n", secs, secs / 10.0 * 100.0);
    }

    /** Loads a real VST3 onto the master insert and runs a sine through it. */
    void hostRealPlugin (const juce::String& path)
    {
        std::printf ("\nHosting %s\n", path.toRawUTF8());
        juce::AudioPluginFormatManager fm;
        fm.addFormat (new juce::VST3PluginFormat());
        juce::OwnedArray<juce::PluginDescription> found;
        fm.getFormat (0)->findAllTypesForFile (found, path);
        check (! found.isEmpty(), "plugin found");
        if (found.isEmpty())
            return;

        SineRig r;
        juce::String error;
        auto instance = fm.createPluginInstance (*found[0], 48000.0, Config::maxBlock, error);
        check (instance != nullptr, "plugin created");
        if (instance == nullptr)
        {
            std::printf ("      %s\n", error.toRawUTF8());
            return;
        }
        auto* raw = instance.get();
        r.e.masterInserts.setSlot (0, std::move (instance), *found[0]);
        std::printf ("      %s by %s: main bus %d in / %d out\n", found[0]->name.toRawUTF8(), found[0]->manufacturerName.toRawUTF8(),
                     raw->getMainBusNumInputChannels(), raw->getMainBusNumOutputChannels());

        const float g = r.measure (1000.0f, 0.1f) / 0.1f;
        std::printf ("      1 kHz at -20 dBFS through it: %+.1f dB, plugin latency %d samples, overdub compensation +%d\n",
                     toDb (g), raw->getLatencySamples(), r.e.getPluginLatency());
        check (std::isfinite (g) && g > 0.001f, "audio passes through the plugin");

        const auto xml = r.e.masterInserts.toXml();
        check (xml->getNumChildElements() == 1 && xml->getChildElement (0)->getChildByName ("STATE") != nullptr, "plugin state saved");
        r.e.masterInserts.clearSlot (0);
        check (r.e.masterInserts.numLoaded() == 0, "plugin removed cleanly");
    }

    /** Save a chain with a real plugin, restore it into a fresh chain, and check a missing plugin is reported. */
    void testRestoreInserts (const juce::String& realPluginPath)
    {
        std::puts ("\nRestoring saved inserts");
        juce::TemporaryFile settingsFile ("settings");
        juce::PropertiesFile props (settingsFile.getFile(), {});
        PluginManager pm (props);

        juce::OwnedArray<juce::PluginDescription> found;
        pm.formats.getFormat (0)->findAllTypesForFile (found, realPluginPath);
        if (found.isEmpty())
        {
            check (false, "real plugin found for the restore test");
            return;
        }

        InsertChain original ("Master");
        original.prepare (48000.0, Config::maxBlock);
        juce::String error;
        original.setSlot (2, pm.create (*found[0], 48000.0, Config::maxBlock, error), *found[0]);
        original.setBypassed (2, true);
        auto saved = original.toXml();

        // Add a slot for a plugin that is not installed.
        auto* ghost = saved->createNewChildElement ("SLOT");
        ghost->setAttribute ("index", 0);
        juce::PluginDescription missing;
        missing.name = "Imaginary Verb";
        missing.manufacturerName = "Nobody";
        missing.pluginFormatName = "VST3";
        missing.fileOrIdentifier = "C:\\nowhere\\Imaginary Verb.vst3";
        ghost->addChildElement (missing.createXml().release());

        InsertChain restored ("Master");
        restored.prepare (48000.0, Config::maxBlock);
        const auto notFound = pm.restore (restored, *saved, 48000.0, Config::maxBlock);
        std::printf ("      missing: %s\n", notFound.joinIntoString (", ").toRawUTF8());
        check (restored.getProcessor (2) != nullptr && restored.getDescription (2).name == found[0]->name, "real plugin restored into its slot");
        check (restored.isBypassed (2), "bypass restored");
        check (notFound.size() == 1 && notFound[0].contains ("Imaginary Verb"), "missing plugin reported by name");
        check (restored.getProcessor (0) == nullptr, "missing plugin's slot left empty");
    }

    void listDevices()
    {
        std::puts ("\nAudio drivers and devices on this PC:");
        juce::AudioDeviceManager dm;
        juce::OwnedArray<juce::AudioIODeviceType> types;
        dm.createAudioDeviceTypes (types);
        for (auto* t : types)
        {
            t->scanForDevices();
            std::printf ("  %s\n", t->getTypeName().toRawUTF8());
            for (auto& name : t->getDeviceNames (false))
                std::printf ("      out: %s\n", name.toRawUTF8());
            if (t->hasSeparateInputsAndOutputs())
                for (auto& name : t->getDeviceNames (true))
                    std::printf ("      in:  %s\n", name.toRawUTF8());
        }
    }
}


/** One HTTP request to the remote server on this computer; everything it sends back until it goes quiet. */
static std::string httpExchange (int port, const juce::String& request)
{
    juce::StreamingSocket client;
    if (! client.connect ("127.0.0.1", port, 2000))
        return {};
    client.write (request.toRawUTF8(), (int) request.getNumBytesAsUTF8());
    juce::MemoryBlock got;
    std::vector<char> buffer (65536);
    for (int quiet = 0; quiet < 10;)
    {
        if (client.waitUntilReady (true, 30) <= 0)
        {
            ++quiet;
            continue;
        }
        const int n = client.read (buffer.data(), (int) buffer.size(), false);
        if (n <= 0)
            break;
        got.append (buffer.data(), (size_t) n);
    }
    return std::string (static_cast<const char*> (got.getData()), got.getSize());
}

/** The Wi-Fi remote's server: the key in the link, the page, the WebSocket state and messages from the phone. */
static void testRemoteServer()
{
    std::puts ("Wi-Fi remote server");
    RemoteServer::Options options;
    options.address = "127.0.0.1";   // (the real remote: every adapter; here no firewall prompt)
    options.key = "secret123";
    options.page = "<html>tape remote</html>";
    RemoteServer server (52896, options);
    juce::var received;
    server.makeState = [] { return juce::String ("{\"type\":\"state\",\"time\":\"00:12.3\"}"); };
    server.onMessage = [&received] (const juce::var& m) { received = m; };
    int meterTicks = 0;
    server.addFeed ([] { return juce::String ("{\"type\":\"strips\",\"n\":\"Kick\"}"); }, false);
    server.addFeed ([&meterTicks] { return juce::String ("{\"type\":\"meters\",\"t\":") + juce::String (++meterTicks) + "}"; }, true);
    for (int i = 0; i < 50 && ! server.isListening(); ++i)
        juce::Thread::sleep (20);
    check (server.isListening(), "remote listening");

    const auto page = httpExchange (52896, "GET /?k=secret123 HTTP/1.1\r\nHost: x\r\n\r\n");
    check (page.rfind ("HTTP/1.1 200", 0) == 0 && page.find ("tape remote") != std::string::npos, "the page is served with the right key");
    const auto wrong = httpExchange (52896, "GET /?k=old HTTP/1.1\r\nHost: x\r\n\r\n");
    check (wrong.rfind ("HTTP/1.1 403", 0) == 0 && wrong.find ("tape remote") == std::string::npos, "a wrong key gets nothing");
    const auto none = httpExchange (52896, "GET / HTTP/1.1\r\nHost: x\r\n\r\n");
    check (none.rfind ("HTTP/1.1 403", 0) == 0, "no key gets nothing");
    const auto socketNoKey = httpExchange (52896, "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                                  "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n");
    check (socketNoKey.rfind ("HTTP/1.1 403", 0) == 0, "no WebSocket without the key");
    check (RemoteServer::acceptKey ("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=", "WebSocket accept key (RFC 6455 example)");

    juce::StreamingSocket client;
    if (! client.connect ("127.0.0.1", 52896, 2000))
    {
        check (false, "phone connects");
        return;
    }
    const juce::String request = "GET /ws?k=secret123 HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                 "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    client.write (request.toRawUTF8(), (int) request.getNumBytesAsUTF8());
    for (int i = 0; i < 50 && server.numClients() == 0; ++i)
        juce::Thread::sleep (20);
    juce::Thread::sleep (100);   // the handshake
    server.tick();               // a new phone gets the state
    juce::MemoryBlock got;
    std::vector<char> buffer (65536);
    while (client.waitUntilReady (true, 300) > 0)
    {
        const int n = client.read (buffer.data(), (int) buffer.size(), false);
        if (n <= 0)
            break;
        got.append (buffer.data(), (size_t) n);
    }
    const std::string raw (static_cast<const char*> (got.getData()), got.getSize());
    check (raw.rfind ("HTTP/1.1 101", 0) == 0 && raw.find ("00:12.3") != std::string::npos, "WebSocket with the key gets the state");
    check (raw.find ("Kick") != std::string::npos && raw.find ("\"meters\"") != std::string::npos, "a new phone gets the strips and the meters");
    server.tick();   // nothing changed: only the meters go again
    juce::MemoryBlock again;
    while (client.waitUntilReady (true, 300) > 0)
    {
        const int n = client.read (buffer.data(), (int) buffer.size(), false);
        if (n <= 0)
            break;
        again.append (buffer.data(), (size_t) n);
    }
    const std::string second (static_cast<const char*> (again.getData()), again.getSize());
    check (second.find ("Kick") == std::string::npos && second.find ("\"meters\"") != std::string::npos,
           "an unchanged feed is not sent again; an every-tick one is");

    const juce::String text ("{\"type\":\"arm\",\"track\":3}");
    juce::MemoryBlock frame;
    const juce::uint8 mask[4] = { 9, 8, 7, 6 };
    const juce::uint8 head[2] = { 0x81, (juce::uint8) (0x80 | text.length()) };
    frame.append (head, 2);
    frame.append (mask, 4);
    for (int i = 0; i < text.length(); ++i)
    {
        const auto b = (juce::uint8) ((juce::uint8) text[i] ^ mask[i % 4]);
        frame.append (&b, 1);
    }
    client.write (frame.getData(), (int) frame.getSize());
    juce::Thread::sleep (200);
    server.processIncoming();
    check (received.getProperty ("type", {}).toString() == "arm" && (int) received.getProperty ("track", -1) == 3,
           "a message from the phone reaches Oxide");
    client.close();
}

int main (int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    if (std::getenv ("TEST_UNBUFFERED") != nullptr) std::setvbuf (stdout, nullptr, _IONBF, 0);

    testPassThrough();
    testInputMappingWithInactiveChannels();
    testOutputMapping();
    testMainFaderToneAndLargeBlocks();
    testOscillator();
    testStripLink();
    testStripControls();
    testRecordingIsLatencyCompensated();
    testTapeStorageAndTransport();
    testUnarmedPlaybackAndArmedMonitoring();
    testEq();
    testGate();
    testEqExtras();
    testGateRelease();
    testGateSideChain();
    testEqGateInSwitches();
    testDeEsser();
    testFetCompressor();
    testOtherCompressors();
    testSends();
    testTapeCharacter();
    testTapeOutMeters();
    testSpeedAndPitch();
    testEraseSections();
    testTalkback();
    testInterfaceOuts();
    testPreampColour();
    testPreamp73();
    testBusCompressor();
    testMasterSection();
    testPatchBay();
    testPatchPresets();
    testMainCables();
    testClickJack();
    testInserts();
    testDelayCompensationOutputs();
    testBusAssignsAndAuxLinks();
    testPunchAndLoop();
    testWinding();
    testShuttleJogScrub();
    testTempoAndClick();
    testTempoMap();
    testClickStrip();
    testExports();
    testMidiPlayback();
    testMidiRouting();
    testMidiRecording();
    testMidiControllers();
    testMidiFiles();
    testArmPlayback();
    testStopAndCopySettings();
    testSceneMidi();
    testMidiControl();
    testWowFlutterKnobs();
    testAutomation();
    testAraSlots();
    testMidiOut();
    testMidiClock();
    testMidiSession();
    testScenes();
    testWowFlutter();
    testTapeFiles();
    testTapeFileRate();
    testSessions();
    testOldCompressorSession();
    testOldTrimSession();
    testImport();
    testNoDeviceIsSafe();
    testRemoteServer();

    for (int i = 1; i < argc; ++i)
    {
        if (juce::String (argv[i]) == "--devices") listDevices();
        if (juce::String (argv[i]) == "--ara" && i + 1 < argc) testAraSlots (argv[++i]);
        if (juce::String (argv[i]) == "--bench")   benchmark();
        if (juce::String (argv[i]) == "--vst3" && i + 1 < argc) hostRealPlugin (argv[++i]);
        if (juce::String (argv[i]) == "--restore" && i + 1 < argc) testRestoreInserts (argv[++i]);
    }

    std::printf ("\n%s (%d failure%s)\n", failures == 0 ? "ALL TESTS PASSED" : "TESTS FAILED", failures, failures == 1 ? "" : "s");
    return failures == 0 ? 0 : 1;
}
