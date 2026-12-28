#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_dsp/juce_dsp.h>

#include "Analysis.h"
#include "Eq.h"
#include "InputListener.h"
#include "NamPlayer.h"

class ToneMatchProcessor final : public juce::AudioProcessor,
                                 public juce::ChangeBroadcaster,
                                 private juce::AsyncUpdater,
                                 private juce::Timer
{
public:
    ToneMatchProcessor();
    ~ToneMatchProcessor() override;

    //==============================================================================
    // Message thread only
    juce::String loadNam (const juce::File&); // returns an error message, empty on success
    juce::String loadIr (const juce::File&);
    void clearNam();
    void clearIr();
    juce::File getNamFile() const { return namFile; }
    juce::File getIrFile() const { return irFile; }

    void setLibraryFile (const juce::File&);
    void setStemFile (const juce::File&);
    juce::File getLibraryFile() const { return libraryFile; }
    juce::File getStemFile() const { return stemFile; }

    /** Measures the stem and ranks everything in the background, then loads the best cab and amp. */
    void startMatch();
    /** Ranks the amps again for a cab from the library. */
    void rankAmpsFor (int cabEntry);
    bool isMatching() const { return busy; }

    /** Works out the EQ for the loaded tone again; call it after changing `settings`. */
    void updateEq();
    /** Switches the amp and cab off and fits the EQ to a TONEX preset; TONEX itself goes before this plugin. */
    void useTonex (int entry);
    struct EqResult
    {
        bool valid = false;
        tonematch::EqValues values;
        juce::String title;
    };
    const EqResult& getEq() const { return eq; }

    /** Hears the signal in front of the cab for a while; the designed EQ is then fitted to it. */
    void startListening();
    bool isListening() const { return listener.isListening(); }
    double getSecondsHeard() const { return listener.getSecondsHeard(); }
    double getCurrentRate() const { return currentRate; }

    tonematch::Settings settings;
    float minDrive = 0.0f, maxDrive = 1.0f;

    struct Results
    {
        std::shared_ptr<const tonematch::Library> library;
        tonematch::StemSpectra stem;
        tonematch::MatchList cabs, amps, rigs;
        int cabEntry = -1;
        juce::String message;
        bool failed = false;
    };
    const Results& getResults() const { return results; }
    juce::String getStatus() const { return status; }
    void setStatus (const juce::String&);

    /** The whole match on the calling thread (used by the background job and the tests). */
    static Results runMatch (std::shared_ptr<const tonematch::Library>, const juce::File& library, const juce::File& stem,
                             const tonematch::Settings&, float minDrive, float maxDrive);

    juce::AudioProcessorValueTreeState parameters;

    //==============================================================================
    void prepareToPlay (double, int) override;
    void releaseResources() override {}
    bool isBusesLayoutSupported (const BusesLayout&) const override;
    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    using AudioProcessor::processBlock;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "Tone Match"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.5; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}
    void getStateInformation (juce::MemoryBlock&) override;
    void setStateInformation (const void*, int) override;

private:
    void handleAsyncUpdate() override;
    void timerCallback() override;
    void forgetHeard();
    bool isDesigning() const { return design->load() > 0.5f; }
    void swapNam (std::unique_ptr<NamPlayer>);
    void updateLatency();
    void fitEqToTone();
    void publishEq();

    juce::File namFile, irFile, libraryFile, stemFile;

    juce::SpinLock namLock; // held only for a pointer swap; the audio thread never waits for it
    std::unique_ptr<NamPlayer> nam;
    juce::dsp::Convolution cab { juce::dsp::Convolution::NonUniform { 512 } };
    std::atomic<bool> cabLoaded { false };
    juce::SmoothedValue<float> inputGain, outputGain;

    EqResult eq;
    InputListener listener;
    Eigen::VectorXf heard, irBands; // empty when unknown
    std::vector<float> rawInput;
    bool wasDesigning = false;
    int shownSeconds = 0;
    int tonexEntry = -1;
    std::array<tonematch::EqPlayer, 2> eqPlayers;
    std::atomic<bool> namLoaded { false };
    juce::SpinLock eqLock; // the audio thread never waits for it
    tonematch::EqFilters newEqFilters, eqFilters; // the second one belongs to the audio thread
    std::atomic<bool> eqValid { false };
    std::atomic<float>*eqOn = nullptr, *eqCuts = nullptr, *design = nullptr;
    std::vector<float> mono, right;
    double currentRate = 48000;
    int currentBlock = 512;
    std::atomic<float>*inputDb = nullptr, *outputDb = nullptr;

    Results results;
    juce::String status;
    bool busy = false;
    juce::Time libraryModified;
    juce::CriticalSection pendingLock;
    std::unique_ptr<Results> pending;
    juce::ThreadPool worker { juce::ThreadPoolOptions{}.withNumberOfThreads (1) };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (ToneMatchProcessor)
};
