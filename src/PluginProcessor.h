#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_dsp/juce_dsp.h>

#include "dsp/FirmamentEngine.h"
#include "presets/PresetManager.h"

#include <mutex>

// Firmament: a stereo widener/imager built around Mid/Side encode/decode.
// Signal flow lives in FirmamentEngine (src/dsp) so it stays unit-testable
// independent of this AudioProcessor; this class is just APVTS + host
// plumbing around it. Firmament fundamentally needs a stereo signal to
// operate on (Mid/Side encoding requires both L and R) - see
// isBusesLayoutSupported() and processBlock() for how a mono input bus is
// handled gracefully rather than rejected outright.
//
// v0.3.0 message-thread servicing: the Linear Phase bass-mono mode makes
// two things message-thread work that previously did not exist in this
// codebase - (a) the FIR kernel recompute + Convolution::loadImpulseResponse
// handoff on cutoff changes (coalesced to at most one recompute per 50 ms;
// see LinearPhaseCrossover.h) and (b) forwarding the engine's now-dynamic
// latency via setLatencySamples. Both are driven by a lightweight 50 ms
// juce::Timer (handleMessageThreadServicing()) rather than by
// AsyncUpdater::triggerAsyncUpdate() from the audio thread: triggerAsyncUpdate
// posts a message (a heap allocation) when none is pending, which would
// violate the zero-allocation audio-thread contract asserted by
// tests/AllocationGuardTests.cpp - and parameter changes can arrive on the
// audio thread under host automation. The timer achieves the same
// "message-thread hop, coalesced" semantics allocation-free on the audio
// side; tests call handleMessageThreadServicing() directly (or pump the
// message loop, which fires the timer) for determinism.
//
// CROSS-THREAD HARDENING (binding, ported from the suite's Nave/Crypta bug
// class fix - basilica-audio/nave PR #28, basilica-audio/crypta PR #72; see
// tests/CrossThreadReprepareTests.cpp for the full audit and red-verification
// evidence). handleMessageThreadServicing() is driven by the real juce::Timer
// above and therefore always runs on JUCE's actual message thread, but
// prepareToPlay() does NOT have that guarantee - the VST3/AU contract only
// promises it is not the audio thread, not that it is the message thread.
// A host whose prepareToPlay()-calling thread differs from JUCE's message
// thread (true of pluginval) can therefore call prepareToPlay() concurrently
// with a timer-driven handleMessageThreadServicing(). Two things are
// synchronised against that: LinearPhaseCrossover's own internal mutex
// (guards its FIR kernel recompute + Convolution::loadImpulseResponse
// handoff and its getLatencySamples() accessor - see LinearPhaseCrossover.h)
// and this class's latencyReportMutex (guards the two setLatencySamples()
// calls below, since juce::AudioProcessor::setLatencySamples() itself reads-
// then-writes a plain, non-atomic base-class member with no thread-safety
// guarantee of its own).
class FirmamentAudioProcessor final : public juce::AudioProcessor,
                                      private juce::Timer
{
public:
    FirmamentAudioProcessor();
    ~FirmamentAudioProcessor() override;

    //==============================================================================
    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    void reset() override;

    bool isBusesLayoutSupported (const BusesLayout& layouts) const override;

    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    // Host bypass: the dry signal delayed by the reported latency, so a
    // bypassed instance stays aligned with the host's delay compensation. A
    // mono input is copied to both outputs.
    void processBlockBypassed (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    //==============================================================================
    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override;

    //==============================================================================
    const juce::String getName() const override;

    bool acceptsMidi() const override;
    bool producesMidi() const override;
    bool isMidiEffect() const override;
    double getTailLengthSeconds() const override;

    //==============================================================================
    int getNumPrograms() override;
    int getCurrentProgram() override;
    void setCurrentProgram (int index) override;
    const juce::String getProgramName (int index) override;
    void changeProgramName (int index, const juce::String& newName) override;

    //==============================================================================
    void getStateInformation (juce::MemoryBlock& destData) override;
    void setStateInformation (const void* data, int sizeInBytes) override;

    static juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout();

    juce::AudioProcessorValueTreeState apvts;

    // M2 preset system (.scaffold/specs/preset-system-m2.md,
    // src/presets/PresetManager.h). Constructed after apvts (its
    // constructor registers APVTS parameter listeners) and public so
    // FirmamentAudioProcessorEditor's PresetBar can talk to it directly -
    // the same "processor owns it, editor references it" pattern apvts
    // itself already uses.
    basilica::presets::PresetManager presetManager;

    // The most recent block's correlation/phase estimate of the plugin's
    // input (see FirmamentEngine::getCorrelationValue()), refreshed from the
    // engine at the end of every processBlock() call. Safe to read from any
    // thread. Not yet consumed by the GUI - the v0.1 editor is a placeholder
    // (see PluginEditor.*); wiring an actual meter widget to this value is
    // M3 (GUI & accessibility) scope, not M1.
    float getCorrelationMeterValue() const noexcept { return correlationMeterValue.load (std::memory_order_relaxed); }

    // v0.3.0 meter surface (brief, feature 8): per-band input correlation
    // (bands defined by the bass-mono and high-split crossovers) and the
    // broadband *output* (post-processing) correlation, all refreshed once
    // per processBlock() and safe to read from any thread. Consumed by the
    // M3 GUI later; asserted by tests/CorrelationMeterTests.cpp now.
    float getCorrelationMeterLowValue() const noexcept { return correlationMeterLow.load (std::memory_order_relaxed); }
    float getCorrelationMeterHighValue() const noexcept { return correlationMeterHigh.load (std::memory_order_relaxed); }
    float getCorrelationMeterMidBandValue() const noexcept { return correlationMeterMidBand.load (std::memory_order_relaxed); }
    float getCorrelationMeterHighBandValue() const noexcept { return correlationMeterHighBand.load (std::memory_order_relaxed); }
    float getOutputCorrelationMeterValue() const noexcept { return outputCorrelationMeter.load (std::memory_order_relaxed); }

    // v0.3.0 message-thread service entry point (see the class comment):
    // forwards Linear Phase kernel recomputes to the engine and reports
    // latency changes via setLatencySamples. Normally driven by the internal
    // 50 ms timer; public so tests can invoke the exact same hop
    // deterministically. Message thread only.
    void handleMessageThreadServicing (bool forceKernelReload = false);

    // Deterministic Linear Phase kernel ready-signal, for tests (see
    // LinearPhaseCrossover::kernelEpoch()).
    juce::uint64 getLinearPhaseKernelEpoch() const noexcept { return engine.getLinearPhaseKernelEpoch(); }

    // The state-schema version found in the most recently loaded state (1
    // for v0.1.x/v0.2.0 states without a stateVersion attribute, 2 for
    // v0.3.0+). Fresh instances report the current version.
    int getLoadedStateVersion() const noexcept { return loadedStateVersion; }

    static constexpr int currentStateVersion = 2;

private:
    void timerCallback() override { handleMessageThreadServicing(); }

    // Feeds the bypass delay line with this block. With writeDelayed the
    // buffer is replaced by the delayed signal, otherwise it is left as is.
    void runBypassDelay (juce::AudioBuffer<float>&, bool writeDelayed) noexcept;

    FirmamentEngine engine;

    // Sized in prepareToPlay() for the largest latency the engine can report
    // at that sample rate. processBlock() feeds it too, so engaging bypass
    // mid-stream continues the signal instead of starting from silence.
    juce::dsp::DelayLine<float, juce::dsp::DelayLineInterpolationTypes::None> bypassDelay;

    // Copy of the value last passed to setLatencySamples(), readable from the
    // audio thread (the base class's own member is not atomic).
    std::atomic<int> reportedLatencySamples { 0 };

    // Serialises setLatencySamples() calls from prepareToPlay() and
    // handleMessageThreadServicing() against each other - see both methods'
    // comments in PluginProcessor.cpp. Never taken by processBlock().
    std::mutex latencyReportMutex;

    // Raw atomic pointers into the APVTS-managed parameter values, resolved
    // once at construction time so processBlock() never has to search for
    // them (no allocation/locks on the audio thread).
    std::atomic<float>* widthPercent = nullptr;
    std::atomic<float>* lowWidthPercent = nullptr;
    std::atomic<float>* bassMonoFreqHz = nullptr;
    std::atomic<float>* autoMonoSafetyEnabled = nullptr;
    std::atomic<float>* haasEnabled = nullptr;
    std::atomic<float>* haasTimeMs = nullptr;
    std::atomic<float>* outputDb = nullptr;

    // v0.2.0 additions - see ParameterIds.h.
    std::atomic<float>* autoMonoSafetyFloorDb = nullptr;
    std::atomic<float>* autoMonoSafetyMultiband = nullptr;
    std::atomic<float>* decorrelateEnabled = nullptr;
    std::atomic<float>* decorrelateAmount = nullptr;

    // v0.3.0 additions - see ParameterIds.h.
    std::atomic<float>* decorrelateMode = nullptr;
    std::atomic<float>* bassMonoMode = nullptr;
    std::atomic<float>* highSplitFreq = nullptr;
    std::atomic<float>* highWidth = nullptr;
    std::atomic<float>* safetyMode = nullptr;
    std::atomic<float>* widthComp = nullptr;
    std::atomic<float>* monoAudition = nullptr;

    std::atomic<float> correlationMeterValue { 0.0f };
    std::atomic<float> correlationMeterLow { 0.0f };
    std::atomic<float> correlationMeterHigh { 0.0f };
    std::atomic<float> correlationMeterMidBand { 0.0f };
    std::atomic<float> correlationMeterHighBand { 0.0f };
    std::atomic<float> outputCorrelationMeter { 0.0f };

    int loadedStateVersion = currentStateVersion;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (FirmamentAudioProcessor)
};
