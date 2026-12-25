#include "PluginProcessor.h"
#include "PluginEditor.h"

using namespace tonematch;

static juce::AudioProcessorValueTreeState::ParameterLayout createParameters()
{
    auto gain = [] (const char* id, const char* name)
    {
        return std::make_unique<juce::AudioParameterFloat> (juce::ParameterID { id, 1 }, name,
                                                            juce::NormalisableRange<float> (-24.0f, 24.0f, 0.1f), 0.0f,
                                                            juce::AudioParameterFloatAttributes().withLabel ("dB"));
    };
    return { gain ("input", "Input"), gain ("output", "Output") };
}

ToneMatchProcessor::ToneMatchProcessor()
    : AudioProcessor (BusesProperties().withInput ("Input", juce::AudioChannelSet::stereo()).withOutput ("Output", juce::AudioChannelSet::stereo())),
      parameters (*this, nullptr, "ToneMatch", createParameters())
{
    inputDb = parameters.getRawParameterValue ("input");
    outputDb = parameters.getRawParameterValue ("output");
    libraryFile = juce::File::getSpecialLocation (juce::File::userHomeDirectory).getChildFile ("ToneMatch/library.tmlib");
    status = libraryFile.existsAsFile() ? "Drop a guitar stem here, then press Match."
                                        : "No library yet: run scan_library.py first, or choose a library file.";
}

ToneMatchProcessor::~ToneMatchProcessor()
{
    worker.removeAllJobs (true, 30000);
    cancelPendingUpdate();
}

//==============================================================================
bool ToneMatchProcessor::isBusesLayoutSupported (const BusesLayout& layout) const
{
    const auto in = layout.getMainInputChannelSet(), out = layout.getMainOutputChannelSet();
    return (in == juce::AudioChannelSet::mono() || in == juce::AudioChannelSet::stereo())
           && (out == juce::AudioChannelSet::stereo() || out == in);
}

void ToneMatchProcessor::prepareToPlay (double rate, int maxBlock)
{
    currentRate = rate;
    currentBlock = juce::jmax (1, maxBlock);
    mono.assign ((size_t) currentBlock, 0.0f);
    cab.prepare ({ rate, (juce::uint32) currentBlock, 2 });
    if (nam != nullptr)
        nam->prepare (rate, currentBlock);
    inputGain.reset (rate, 0.02);
    outputGain.reset (rate, 0.02);
    inputGain.setCurrentAndTargetValue (juce::Decibels::decibelsToGain (inputDb->load()));
    outputGain.setCurrentAndTargetValue (juce::Decibels::decibelsToGain (outputDb->load()));
    updateLatency();
}

void ToneMatchProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;
    const int ins = getTotalNumInputChannels(), outs = getTotalNumOutputChannels();
    inputGain.setTargetValue (juce::Decibels::decibelsToGain (inputDb->load()));
    outputGain.setTargetValue (juce::Decibels::decibelsToGain (outputDb->load()));

    for (int start = 0; start < buffer.getNumSamples(); start += currentBlock)
    {
        const int n = juce::jmin (currentBlock, buffer.getNumSamples() - start);

        // A guitar is mono: both input channels are averaged.
        for (int i = 0; i < n; ++i)
        {
            float x = 0;
            for (int c = 0; c < ins; ++c)
                x += buffer.getSample (c, start + i);
            mono[(size_t) i] = x / (float) juce::jmax (1, ins) * inputGain.getNextValue();
        }

        {
            const juce::SpinLock::ScopedTryLockType lock (namLock);
            if (lock.isLocked() && nam != nullptr)
                nam->process (mono.data(), n);
        }

        for (int c = 0; c < outs; ++c)
            buffer.copyFrom (c, start, mono.data(), n);

        if (cabLoaded)
        {
            auto block = juce::dsp::AudioBlock<float> (buffer).getSubsetChannelBlock (0, (size_t) outs).getSubBlock ((size_t) start, (size_t) n);
            cab.process (juce::dsp::ProcessContextReplacing<float> (block));
        }

        for (int i = 0; i < n; ++i)
        {
            const float g = outputGain.getNextValue();
            for (int c = 0; c < outs; ++c)
                buffer.getWritePointer (c)[start + i] *= g;
        }
    }
}

//==============================================================================
void ToneMatchProcessor::swapNam (std::unique_ptr<NamPlayer> next)
{
    if (next != nullptr)
        next->prepare (currentRate, currentBlock);
    {
        const juce::SpinLock::ScopedLockType lock (namLock);
        std::swap (nam, next);
    }
    updateLatency(); // the old model is freed here, not on the audio thread
}

void ToneMatchProcessor::updateLatency()
{
    setLatencySamples (nam != nullptr ? nam->getLatency() : 0);
}

juce::String ToneMatchProcessor::loadNam (const juce::File& file)
{
    try
    {
        swapNam (std::make_unique<NamPlayer> (file));
    }
    catch (const std::exception& e)
    {
        return "Could not load " + file.getFileName() + ": " + e.what();
    }
    namFile = file;
    sendChangeMessage();
    return {};
}

juce::String ToneMatchProcessor::loadIr (const juce::File& file)
{
    juce::AudioFormatManager formats;
    formats.registerBasicFormats();
    std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (file));
    if (reader == nullptr || reader->lengthInSamples < 1)
        return "Could not load " + file.getFileName();

    constexpr double maxSeconds = 0.5; // a close-miked cab has died away long before that
    const int length = (int) juce::jmin ((double) reader->lengthInSamples, maxSeconds * reader->sampleRate);
    juce::AudioBuffer<float> ir ((int) juce::jmin (2u, reader->numChannels), length);
    reader->read (&ir, 0, length, 0, true, true);
    if (ir.getMagnitude (0, length) <= 0)
        return file.getFileName() + " is blank.";
    if (length < reader->lengthInSamples)
        ir.applyGainRamp (length - length / 10, length / 10, 1.0f, 0.0f);

    const auto stereo = ir.getNumChannels() == 2 ? juce::dsp::Convolution::Stereo::yes : juce::dsp::Convolution::Stereo::no;
    cab.loadImpulseResponse (std::move (ir), reader->sampleRate, stereo, juce::dsp::Convolution::Trim::no,
                             juce::dsp::Convolution::Normalise::yes);
    cabLoaded = true;
    irFile = file;
    sendChangeMessage();
    return {};
}

void ToneMatchProcessor::clearNam()
{
    swapNam (nullptr);
    namFile = juce::File();
    sendChangeMessage();
}

void ToneMatchProcessor::clearIr()
{
    cabLoaded = false;
    irFile = juce::File();
    sendChangeMessage();
}

//==============================================================================
void ToneMatchProcessor::setStatus (const juce::String& text)
{
    status = text;
    sendChangeMessage();
}

void ToneMatchProcessor::setLibraryFile (const juce::File& file)
{
    libraryFile = file;
    setStatus ("Library: " + file.getFileName());
}

void ToneMatchProcessor::setStemFile (const juce::File& file)
{
    stemFile = file;
    setStatus ("Stem: " + file.getFileName() + ". Press Match.");
}

ToneMatchProcessor::Results ToneMatchProcessor::runMatch (std::shared_ptr<const Library> library, const juce::File& libraryFile,
                                                          const juce::File& stemFile, const Settings& s, float minDrive, float maxDrive)
{
    Results r;
    auto fail = [&] (const juce::String& why)
    {
        r.failed = true;
        r.message = why;
        return r;
    };

    if (s.high < s.low * 4.1)
        return fail ("The range between Low and High must be at least two octaves.");
    if (library == nullptr || library->file != libraryFile)
    {
        auto fresh = std::make_shared<Library>();
        if (const auto error = fresh->load (libraryFile); error.isNotEmpty())
            return fail (error);
        library = fresh;
    }
    r.library = library;

    juce::AudioFormatManager formats;
    formats.registerBasicFormats();
    juce::String error;
    const auto stem = measureStem (stemFile, formats, error);
    if (! stem)
        return fail (error);

    r.stem = *stem;
    r.cabs = matchResonances (r.stem, *library, s, false);
    r.rigs = matchResonances (r.stem, *library, s, true);
    if (! r.cabs.rows.empty())
    {
        r.cabEntry = r.cabs.rows.front().entry;
        r.amps = matchAmps (r.stem, *library, s, r.cabEntry, minDrive, maxDrive);
    }
    if (r.cabs.rows.empty() && r.rigs.rows.empty())
        return fail ("Nothing in the library passes the filter.");
    r.message = "Matched " + stemFile.getFileName() + " against " + juce::String ((int) library->entries.size()) + " tones.";
    return r;
}

void ToneMatchProcessor::startMatch()
{
    if (busy)
        return;
    if (! stemFile.existsAsFile())
        return setStatus ("Choose a guitar stem first.");

    busy = true;
    setStatus ("Matching...");
    const auto modified = libraryFile.getLastModificationTime();
    auto known = results.library != nullptr && libraryModified == modified ? results.library : nullptr;
    libraryModified = modified;
    worker.addJob ([this, known, library = libraryFile, stem = stemFile, s = settings, lo = minDrive, hi = maxDrive]
    {
        auto r = std::make_unique<Results> (runMatch (known, library, stem, s, lo, hi));
        {
            const juce::ScopedLock lock (pendingLock);
            pending = std::move (r);
        }
        triggerAsyncUpdate();
    });
}

void ToneMatchProcessor::handleAsyncUpdate()
{
    std::unique_ptr<Results> r;
    {
        const juce::ScopedLock lock (pendingLock);
        r = std::move (pending);
    }
    if (r == nullptr)
        return;

    busy = false;
    if (r->failed)
        return setStatus (r->message);

    results = std::move (*r);
    juce::StringArray problems;
    auto entry = [this] (const Match& m) { return results.library->entries[(size_t) m.entry]; };
    if (! results.cabs.rows.empty())
        problems.add (loadIr (juce::File (entry (results.cabs.rows.front()).path)));
    if (! results.amps.rows.empty())
        problems.add (loadNam (juce::File (entry (results.amps.rows.front()).path)));
    problems.removeEmptyStrings();
    setStatus (problems.isEmpty() ? results.message : problems.joinIntoString (" "));
}

void ToneMatchProcessor::rankAmpsFor (int cabEntry)
{
    if (results.library == nullptr || cabEntry < 0)
        return;
    results.cabEntry = cabEntry;
    results.amps = matchAmps (results.stem, *results.library, settings, cabEntry, minDrive, maxDrive);
    sendChangeMessage();
}

//==============================================================================
void ToneMatchProcessor::getStateInformation (juce::MemoryBlock& block)
{
    auto state = parameters.copyState();
    state.setProperty ("nam", namFile.getFullPathName(), nullptr);
    state.setProperty ("ir", irFile.getFullPathName(), nullptr);
    state.setProperty ("library", libraryFile.getFullPathName(), nullptr);
    state.setProperty ("stem", stemFile.getFullPathName(), nullptr);
    state.setProperty ("low", settings.low, nullptr);
    state.setProperty ("high", settings.high, nullptr);
    state.setProperty ("broad", settings.broad, nullptr);
    state.setProperty ("lowShelf", settings.lowShelf, nullptr);
    state.setProperty ("bell", settings.bell, nullptr);
    state.setProperty ("highShelf", settings.highShelf, nullptr);
    state.setProperty ("eqDb", settings.eqDb, nullptr);
    state.setProperty ("filter", settings.filter, nullptr);
    state.setProperty ("minDrive", minDrive, nullptr);
    state.setProperty ("maxDrive", maxDrive, nullptr);
    if (const auto xml = state.createXml())
        copyXmlToBinary (*xml, block);
}

void ToneMatchProcessor::setStateInformation (const void* data, int size)
{
    const auto xml = getXmlFromBinary (data, size);
    if (xml == nullptr)
        return;
    const auto state = juce::ValueTree::fromXml (*xml);
    if (! state.hasType (parameters.state.getType()))
        return;
    parameters.replaceState (state);

    auto file = [&] (const char* name)
    {
        const auto path = state[name].toString();
        return juce::File::isAbsolutePath (path) ? juce::File (path) : juce::File();
    };
    auto number = [&] (const char* name, double fallback) { return (double) state.getProperty (name, fallback); };
    const Settings defaults;
    settings.low = number ("low", defaults.low);
    settings.high = number ("high", defaults.high);
    settings.broad = number ("broad", defaults.broad);
    settings.lowShelf = number ("lowShelf", defaults.lowShelf);
    settings.bell = number ("bell", defaults.bell);
    settings.highShelf = number ("highShelf", defaults.highShelf);
    settings.eqDb = number ("eqDb", defaults.eqDb);
    settings.filter = state["filter"].toString();
    minDrive = (float) number ("minDrive", 0);
    maxDrive = (float) number ("maxDrive", 1);
    if (file ("library") != juce::File())
        libraryFile = file ("library");
    stemFile = file ("stem");

    juce::StringArray problems;
    const auto namToLoad = file ("nam"), irToLoad = file ("ir");
    if (namToLoad == juce::File())
        clearNam();
    else
        problems.add (loadNam (namToLoad));
    if (irToLoad == juce::File())
        clearIr();
    else
        problems.add (loadIr (irToLoad));
    problems.removeEmptyStrings();
    if (! problems.isEmpty())
        status = problems.joinIntoString (" ");
    else if (stemFile != juce::File())
        status = "Stem: " + stemFile.getFileName() + ". Press Match to see the lists.";
    sendChangeMessage();
}

juce::AudioProcessorEditor* ToneMatchProcessor::createEditor() { return new ToneMatchEditor (*this); }

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new ToneMatchProcessor(); }
