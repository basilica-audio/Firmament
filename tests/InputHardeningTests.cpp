#include "PluginProcessor.h"
#include "params/ParameterIds.h"
#include "TestHelpers.h"

#include <catch2/catch_test_macros.hpp>

#include <limits>
#include <random>

// Untrusted data: huge input samples, non-finite parameter values and damaged
// session state (issue #50). No case calls reset() between poison and check.

namespace
{
    constexpr int blockSize = 512;
    constexpr double sampleRate = 48000.0;

    void setValue (FirmamentAudioProcessor& processor, const char* id, float realValue)
    {
        auto* param = processor.apvts.getParameter (id);
        REQUIRE (param != nullptr);
        param->setValueNotifyingHost (param->convertTo0to1 (realValue));
    }

    juce::AudioBuffer<float> processSines (FirmamentAudioProcessor& processor)
    {
        juce::AudioBuffer<float> buffer (2, blockSize);
        juce::MidiBuffer midi;
        TestHelpers::fillStereoWithDistinctSines (buffer, sampleRate, 1000.0, 1300.0, 0.5f);
        processor.processBlock (buffer, midi);
        return buffer;
    }

    void checkStillWorks (FirmamentAudioProcessor& processor)
    {
        CHECK (TestHelpers::allSamplesFinite (processSines (processor)));

        for (int i = 0; i < 16; ++i)
            processSines (processor);

        const auto settled = processSines (processor);
        CHECK (TestHelpers::allSamplesFinite (settled));
        CHECK (TestHelpers::peakAbsolute (settled) > 0.1f);
        CHECK (TestHelpers::peakAbsolute (settled) < 10.0f);
    }

    juce::MemoryBlock stateWithAttribute (FirmamentAudioProcessor& processor, const char* paramId, const char* text)
    {
        juce::MemoryBlock original;
        processor.getStateInformation (original);

        const auto xml = juce::AudioProcessor::getXmlFromBinary (original.getData(), static_cast<int> (original.getSize()));
        REQUIRE (xml != nullptr);

        auto* child = xml->getChildByAttribute ("id", paramId);
        REQUIRE (child != nullptr);
        child->setAttribute ("value", text);

        juce::MemoryBlock damaged;
        juce::AudioProcessor::copyXmlToBinary (*xml, damaged);
        return damaged;
    }
}

TEST_CASE ("Huge finite input does not latch the crossover filters", "[robustness][hardening]")
{
    for (const auto mode : { 0.0f, 1.0f })
    {
        FirmamentAudioProcessor processor;
        setValue (processor, ParamIDs::bassMonoFreq, 200.0f);
        setValue (processor, ParamIDs::bassMonoMode, mode);
        processor.prepareToPlay (sampleRate, blockSize);

        juce::AudioBuffer<float> poisoned (2, blockSize);
        juce::MidiBuffer midi;
        TestHelpers::fillStereoWithDistinctSines (poisoned, sampleRate, 1000.0, 1300.0, 0.5f);

        for (const auto position : { 0, blockSize / 2, blockSize - 1 })
        {
            poisoned.setSample (0, position, 3.0e38f);
            poisoned.setSample (1, position, -3.0e38f);
        }

        processor.processBlock (poisoned, midi);

        CAPTURE (mode);
        CHECK (TestHelpers::allSamplesFinite (poisoned));
        checkStillWorks (processor);
    }
}

TEST_CASE ("Non-finite parameter values never reach the DSP", "[robustness][hardening]")
{
    FirmamentAudioProcessor processor;
    setValue (processor, ParamIDs::bassMonoFreq, 200.0f);
    processor.prepareToPlay (sampleRate, blockSize);
    processSines (processor);

    const char* ids[] = { ParamIDs::width, ParamIDs::lowWidth, ParamIDs::bassMonoFreq, ParamIDs::haasTimeMs,
                          ParamIDs::output, ParamIDs::autoMonoSafetyFloorDb, ParamIDs::decorrelateAmount,
                          ParamIDs::highSplitFreq, ParamIDs::highWidth, ParamIDs::decorrelateMode,
                          ParamIDs::bassMonoMode, ParamIDs::safetyMode };

    for (const auto* id : ids)
    {
        auto* raw = processor.apvts.getRawParameterValue (id);
        REQUIRE (raw != nullptr);
        const auto previous = raw->load();

        raw->store (std::numeric_limits<float>::quiet_NaN());
        const auto output = processSines (processor);
        raw->store (previous);

        CAPTURE (id);
        CHECK (TestHelpers::allSamplesFinite (output));
        checkStillWorks (processor);
    }
}

TEST_CASE ("A non-finite value in the session state restores the parameter default", "[state][hardening]")
{
    for (const auto* text : { "nan", "inf", "-inf" })
    {
        FirmamentAudioProcessor processor;
        processor.prepareToPlay (sampleRate, blockSize);
        setValue (processor, ParamIDs::width, 150.0f);

        const auto damaged = stateWithAttribute (processor, ParamIDs::width, text);
        processor.setStateInformation (damaged.getData(), static_cast<int> (damaged.getSize()));

        auto* width = processor.apvts.getParameter (ParamIDs::width);
        CAPTURE (text);
        CHECK (width->getValue() == width->getDefaultValue());
        checkStillWorks (processor);
    }
}

TEST_CASE ("Malformed session state is ignored without side effects", "[state][hardening]")
{
    FirmamentAudioProcessor processor;
    processor.prepareToPlay (sampleRate, blockSize);
    setValue (processor, ParamIDs::width, 150.0f);

    auto* width = processor.apvts.getParameter (ParamIDs::width);
    const auto expected = width->getValue();

    juce::MemoryBlock valid;
    processor.getStateInformation (valid);

    juce::MemoryBlock foreign;
    juce::AudioProcessor::copyXmlToBinary (juce::XmlElement ("SomeOtherPlugin"), foreign);

    juce::MemoryBlock garbage (1 << 20);
    std::mt19937 random (50);

    for (size_t i = 0; i < garbage.getSize(); ++i)
        garbage[i] = static_cast<char> (random() & 0xff);

    processor.setStateInformation (nullptr, 0);
    processor.setStateInformation (valid.getData(), 10);
    processor.setStateInformation (foreign.getData(), static_cast<int> (foreign.getSize()));
    processor.setStateInformation (garbage.getData(), static_cast<int> (garbage.getSize()));

    CHECK (width->getValue() == expected);
    checkStillWorks (processor);
}

TEST_CASE ("A nonsense stateVersion does not break loading", "[state][hardening]")
{
    for (const auto* text : { "abc", "-7", "99999999999999999999", "1e999" })
    {
        FirmamentAudioProcessor processor;
        processor.prepareToPlay (sampleRate, blockSize);

        juce::MemoryBlock original;
        processor.getStateInformation (original);

        const auto xml = juce::AudioProcessor::getXmlFromBinary (original.getData(), static_cast<int> (original.getSize()));
        REQUIRE (xml != nullptr);
        xml->setAttribute ("stateVersion", text);

        juce::MemoryBlock changed;
        juce::AudioProcessor::copyXmlToBinary (*xml, changed);

        CAPTURE (text);
        CHECK_NOTHROW (processor.setStateInformation (changed.getData(), static_cast<int> (changed.getSize())));
        checkStillWorks (processor);
    }
}
