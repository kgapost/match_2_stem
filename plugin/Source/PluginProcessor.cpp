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
    auto onOff = [] (const char* id, const char* name, bool initially)
    { return std::make_unique<juce::AudioParameterBool> (juce::ParameterID { id, 1 }, name, initially); };
    return { gain ("input", "Input"), gain ("output", "Output"), onOff ("eq", "EQ", true), onOff ("cuts", "Low and high cut", true),
             onOff ("design", "Design EQ", false) };
}

ToneMatchProcessor::ToneMatchProcessor()
    : AudioProcessor (BusesProperties().withInput ("Input", juce::AudioChannelSet::stereo()).withOutput ("Output", juce::AudioChannelSet::stereo())),
      parameters (*this, nullptr, "ToneMatch", createParameters())
{
    inputDb = parameters.getRawParameterValue ("input");
    outputDb = parameters.getRawParameterValue ("output");
    eqOn = parameters.getRawParameterValue ("eq");
    eqCuts = parameters.getRawParameterValue ("cuts");
    design = parameters.getRawParameterValue ("design");
    startTimerHz (10);
    libraryFile = juce::File::getSpecialLocation (juce::File::userHomeDirectory).getChildFile ("ToneMatch/library.tmlib");
    status = libraryFile.existsAsFile() ? "Drop a guitar stem here, then press Match."
                                        : "No library yet: run scan_library.py first, or choose a library file.";
}

ToneMatchProcessor::~ToneMatchProcessor()
{
    stopTimer();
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
    right.assign ((size_t) currentBlock, 0.0f);
    rawInput.assign ((size_t) currentBlock, 0.0f);
    for (auto& player : eqPlayers)
        player.prepare (rate);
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

    EqValues eqValues;
    for (size_t i = 0; i < numEqBands; ++i)
    {
        eqValues.hz[i] = eqHz[i];
        eqValues.gain[i] = eqGain[i];
    }
    eqValues.bellQ = eqBellQ;
    const bool playEq = eqValid && eqOn->load() > 0.5f, playCuts = eqCuts->load() > 0.5f;

    for (int start = 0; start < buffer.getNumSamples(); start += currentBlock)
    {
        const int n = juce::jmin (currentBlock, buffer.getNumSamples() - start);

        // A guitar is mono: both input channels are averaged. Without an amp and cab the plugin is only
        // an EQ, for example after TONEX, and keeps stereo.
        const bool stereo = ins > 1 && outs > 1 && ! namLoaded && ! cabLoaded;
        for (int i = 0; i < n; ++i)
        {
            float x = 0;
            for (int c = 0; c < ins; ++c)
                x += buffer.getSample (c, start + i);
            const float g = inputGain.getNextValue();
            mono[(size_t) i] = stereo ? buffer.getSample (0, start + i) * g : x / (float) juce::jmax (1, ins) * g;
            if (stereo)
                right[(size_t) i] = buffer.getSample (1, start + i) * g;
        }

        std::copy_n (mono.data(), n, rawInput.data());
        {
            const juce::SpinLock::ScopedTryLockType lock (namLock);
            if (lock.isLocked() && nam != nullptr)
                nam->process (mono.data(), n);
        }

        listener.push (mono.data(), rawInput.data(), n, currentRate);
        eqPlayers[0].process (mono.data(), n, eqValues, playEq, playCuts); // before the cab: same result, one channel
        if (stereo)
            eqPlayers[1].process (right.data(), n, eqValues, playEq, playCuts);
        else
            eqPlayers[1].rest();

        for (int c = 0; c < outs; ++c)
            buffer.copyFrom (c, start, stereo && c == 1 ? right.data() : mono.data(), n);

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
        namLoaded = nam != nullptr;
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
    if (namFile != file)
        forgetHeard();
    namFile = file;
    tonexEntry = -1;
    updateEq();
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

    irBands = measureIr (ir, reader->sampleRate);
    const auto stereo = ir.getNumChannels() == 2 ? juce::dsp::Convolution::Stereo::yes : juce::dsp::Convolution::Stereo::no;
    cab.loadImpulseResponse (std::move (ir), reader->sampleRate, stereo, juce::dsp::Convolution::Trim::no,
                             juce::dsp::Convolution::Normalise::yes);
    cabLoaded = true;
    irFile = file;
    tonexEntry = -1;
    updateEq();
    return {};
}

void ToneMatchProcessor::clearNam()
{
    swapNam (nullptr);
    if (namFile != juce::File())
        forgetHeard();
    namFile = juce::File();
    tonexEntry = -1;
    updateEq();
}

void ToneMatchProcessor::clearIr()
{
    cabLoaded = false;
    irFile = juce::File();
    irBands = {};
    tonexEntry = -1;
    updateEq();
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
    tonexEntry = -1;
    juce::StringArray problems;
    auto entry = [this] (const Match& m) { return results.library->entries[(size_t) m.entry]; };
    if (! results.cabs.rows.empty())
        problems.add (loadIr (juce::File (entry (results.cabs.rows.front()).path)));
    if (! results.amps.rows.empty())
        problems.add (loadNam (juce::File (entry (results.amps.rows.front()).path)));
    problems.removeEmptyStrings();
    updateEq();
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
void ToneMatchProcessor::useTonex (int entry)
{
    clearNam();
    clearIr();
    forgetHeard(); // TONEX now plays something else
    tonexEntry = entry;
    updateEq();
}

void ToneMatchProcessor::updateEq()
{
    if (results.library != nullptr) // otherwise keep what the project was saved with
        fitEqToTone();
    publishEq();
    sendChangeMessage();
}

void ToneMatchProcessor::forgetHeard()
{
    heard = {};
    if (isDesigning())
        startListening();
}

void ToneMatchProcessor::startListening()
{
    listener.start();
    shownSeconds = 0;
    sendChangeMessage();
}

void ToneMatchProcessor::timerCallback()
{
    if (isDesigning() != wasDesigning)
    {
        wasDesigning = isDesigning();
        if (! wasDesigning)
            listener.stop();
        else if (heard.size() == 0)
            startListening();
        updateEq();
    }
    if (listener.poll())
    {
        heard = listener.getSpectrum();
        updateEq();
    }
    else if (listener.isListening() && (int) listener.getSecondsHeard() != shownSeconds)
    {
        shownSeconds = (int) listener.getSecondsHeard();
        sendChangeMessage();
    }
}

void ToneMatchProcessor::fitEqToTone()
{
    const auto& library = *results.library;
    auto find = [&] (const juce::File& file)
    {
        const auto path = file.getFullPathName();
        for (int i = 0; i < (int) library.entries.size(); ++i)
            if (library.entries[(size_t) i].path == path)
                return i;
        return -1;
    };
    auto bands = [&] (int entry) -> Eigen::VectorXf { return library.bands.col (entry); };

    eq = {};
    eq.values.hz = { settings.low, settings.lowShelf, settings.bell, settings.highShelf, settings.high };
    eq.valid = true; // without a known tone the shelves and the bell stay at 0 dB
    Eigen::VectorXf tone;
    const bool hasNam = namFile != juce::File(), hasIr = irFile != juce::File();
    if (isDesigning() && heard.size() > 0)
    {
        tone = heard;
        if (hasIr)
            tone = tone.cwiseProduct (irBands).eval();
    }
    else if (tonexEntry >= 0)
    {
        tone = bands (tonexEntry);
        eq.title = "EQ for TONEX: " + library.entries[(size_t) tonexEntry].name;
    }
    else if (hasNam || hasIr)
    {
        const int nam = hasNam ? find (namFile) : -1;
        if (hasNam && nam < 0)
        {
            eq.title = "Cuts only: amp not in the library";
            return;
        }
        if (! hasNam)
        {
            eq.title = "Cuts only: no amp loaded";
            return;
        }
        tone = bands (nam);
        if (hasIr)
            tone = tone.cwiseProduct (irBands).eval();
        eq.title = "EQ to get closer to the stem";
    }
    else
    {
        eq.valid = false;
        return;
    }

    if (isDesigning())
    {
        const auto designed = designEqCurve (results.stem, tone, settings);
        eq.values = designed.values;
        eq.title = "Designed: " + juce::String (designed.before, 1) + " to " + juce::String (designed.after, 1) + " dB off";
        return;
    }
    const auto fit = fitEq (results.stem, tone, settings);
    for (size_t i = 0; i < 3; ++i)
        eq.values.gain[lowShelf + i] = fit.gains[i];
}

void ToneMatchProcessor::publishEq()
{
    eq.values.hz[highpass] = settings.low;
    eq.values.hz[lowpass] = settings.high;
    eqBellQ = (float) eq.values.bellQ;
    for (size_t i = 0; i < numEqBands; ++i)
    {
        eqHz[i] = (float) eq.values.hz[i];
        eqGain[i] = (float) eq.values.gain[i];
    }
    eqValid = eq.valid;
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
    state.setProperty ("eqValid", eq.valid, nullptr);
    state.setProperty ("eqTitle", eq.title, nullptr);
    state.setProperty ("eqLowShelfHz", eq.values.hz[lowShelf], nullptr);
    state.setProperty ("eqBellHz", eq.values.hz[bell], nullptr);
    state.setProperty ("eqHighShelfHz", eq.values.hz[highShelf], nullptr);
    state.setProperty ("eqBellQ", eq.values.bellQ, nullptr);
    if (heard.size() > 0)
        state.setProperty ("heard", juce::Base64::toBase64 (heard.data(), (size_t) heard.size() * sizeof (float)), nullptr);
    else
        state.removeProperty ("heard", nullptr);
    state.setProperty ("eqLowShelf", eq.values.gain[lowShelf], nullptr);
    state.setProperty ("eqBell", eq.values.gain[bell], nullptr);
    state.setProperty ("eqHighShelf", eq.values.gain[highShelf], nullptr);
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
    const auto oldLibrary = libraryFile, oldStem = stemFile;
    if (file ("library") != juce::File())
        libraryFile = file ("library");
    stemFile = file ("stem");
    if (libraryFile != oldLibrary || stemFile != oldStem)
        results = {}; // the lists belong to another project; an undo step keeps them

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

    eq.valid = (bool) state.getProperty ("eqValid", false);
    eq.title = state["eqTitle"].toString();
    eq.values.gain = { 0, number ("eqLowShelf", 0), number ("eqBell", 0), number ("eqHighShelf", 0), 0 };
    eq.values.hz = { settings.low, number ("eqLowShelfHz", settings.lowShelf), number ("eqBellHz", settings.bell), number ("eqHighShelfHz", settings.highShelf), settings.high };
    eq.values.bellQ = juce::jlimit (0.1, 10.0, number ("eqBellQ", 1.0));

    juce::MemoryOutputStream bytes;
    heard = {};
    if (juce::Base64::convertFromBase64 (bytes, state["heard"].toString()) && bytes.getDataSize() == numBands * sizeof (float))
        heard = Eigen::Map<const Eigen::VectorXf> (static_cast<const float*> (bytes.getData()), numBands);
    listener.stop();
    wasDesigning = isDesigning();
    if (wasDesigning && heard.size() == 0)
        startListening();
    publishEq();
    if (! problems.isEmpty())
        status = problems.joinIntoString (" ");
    else if (stemFile != juce::File())
        status = "Stem: " + stemFile.getFileName() + ". Press Match to see the lists.";
    sendChangeMessage();
}

juce::AudioProcessorEditor* ToneMatchProcessor::createEditor() { return new ToneMatchEditor (*this); }

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new ToneMatchProcessor(); }
