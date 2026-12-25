// Command-line access to the plugin's own code, for checking it without a DAW.
//   tone_match_tests match library.tmlib stem.wav [filter]            ranks, one line per result
//   tone_match_tests render in.wav out.wav rate block nam|- ir|-      plays a file through the plugin
//   tone_match_tests window library.tmlib stem.wav out.png            picture of the window after a match
#include "PluginEditor.h"

#include <iostream>

static void pumpMessages (int ms) { juce::MessageManager::getInstance()->runDispatchLoopUntil (ms); }

static int match (const juce::StringArray& a)
{
    tonematch::Settings s;
    s.top = 20;
    s.filter = a[3];
    const auto start = juce::Time::getMillisecondCounterHiRes();
    const auto r = ToneMatchProcessor::runMatch (nullptr, juce::File (a[1]), juce::File (a[2]), s, 0, 1);
    std::cerr << r.message << "  " << (int) (juce::Time::getMillisecondCounterHiRes() - start) << " ms\n";
    if (r.failed)
        return 1;
    auto print = [&] (const char* name, const tonematch::MatchList& list)
    {
        for (const auto& m : list.rows)
            std::cout << name << "\t" << juce::String (m.score, 4) << "\t" << m.twins << "\t" << juce::String (m.gains[0], 3) << "\t"
                      << juce::String (m.gains[1], 3) << "\t" << juce::String (m.gains[2], 3) << "\t"
                      << r.library->entries[(size_t) m.entry].path.toStdString() << "\n";
    };
    print ("cab", r.cabs);
    print ("amp", r.amps);
    print ("rig", r.rigs);
    return 0;
}

static int render (const juce::StringArray& a)
{
    juce::AudioFormatManager formats;
    formats.registerBasicFormats();
    std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (juce::File (a[1])));
    if (reader == nullptr)
        return 1;
    const double rate = a[3].getDoubleValue();
    const int block = a[4].getIntValue(), length = (int) reader->lengthInSamples;
    juce::AudioBuffer<float> audio (2, length);
    reader->read (&audio, 0, length, 0, true, true);

    ToneMatchProcessor p;
    p.setPlayConfigDetails (2, 2, rate, block);
    p.prepareToPlay (rate, block);
    for (auto error : { a[5] == "-" ? juce::String() : p.loadNam (juce::File (a[5])), a[6] == "-" ? juce::String() : p.loadIr (juce::File (a[6])) })
        if (error.isNotEmpty())
        {
            std::cerr << error << "\n";
            return 1;
        }

    juce::MidiBuffer midi;
    juce::AudioBuffer<float> warmUp (2, block);
    for (int i = 0; i < 50; ++i) // the cab is swapped in by a background thread
    {
        warmUp.clear();
        p.processBlock (warmUp, midi);
        juce::Thread::sleep (10);
    }

    const auto start = juce::Time::getMillisecondCounterHiRes();
    std::vector<double> times;
    for (int pos = 0; pos < length; pos += block)
    {
        const auto t = juce::Time::getMillisecondCounterHiRes();
        juce::AudioBuffer<float> part (audio.getArrayOfWritePointers(), 2, pos, juce::jmin (block, length - pos));
        p.processBlock (part, midi);
        times.push_back ((juce::Time::getMillisecondCounterHiRes() - t) / (block / rate * 1000) * 100);
    }
    const double took = juce::Time::getMillisecondCounterHiRes() - start;
    const auto over = std::count_if (times.begin(), times.end(), [] (double t) { return t > 100; });
    const auto slowest = (int) (std::max_element (times.begin(), times.end()) - times.begin());
    std::sort (times.begin(), times.end());
    std::cout << "latency " << p.getLatencySamples() << "  cpu " << juce::String (took / (length / rate * 1000) * 100, 1)
              << "%  block time: median " << juce::roundToInt (times[times.size() / 2]) << "%, 99.9% of blocks under "
              << juce::roundToInt (times[(size_t) ((double) (times.size() - 1) * 0.999)]) << "%, slowest " << juce::roundToInt (times.back())
              << "% (block " << slowest << "), " << over << " of " << times.size() << " too late\n";
    juce::File out (a[2]);
    out.deleteFile();
    juce::WavAudioFormat wav;
    std::unique_ptr<juce::OutputStream> stream = out.createOutputStream();
    if (stream == nullptr)
        return 1;
    auto writer = wav.createWriterFor (stream, juce::AudioFormatWriterOptions().withSampleRate (rate).withNumChannels (2).withBitsPerSample (32));
    return writer != nullptr && writer->writeFromAudioSampleBuffer (audio, 0, length) ? 0 : 1;
}

static int window (const juce::StringArray& a)
{
    ToneMatchProcessor p;
    p.setPlayConfigDetails (2, 2, 48000, 512);
    p.prepareToPlay (48000, 512);
    p.setLibraryFile (juce::File (a[1]));
    p.setStemFile (juce::File (a[2]));
    std::unique_ptr<juce::AudioProcessorEditor> editor (p.createEditor());
    p.startMatch();
    for (int i = 0; i < 600 && p.isMatching(); ++i)
        pumpMessages (50);
    pumpMessages (300);
    std::cout << p.getStatus() << "\nnam " << p.getNamFile().getFileName() << "\nir " << p.getIrFile().getFileName() << "\n";

    // Saving and restoring must bring back the same amp and cab.
    juce::MemoryBlock state;
    p.getStateInformation (state);
    juce::File (a[3]).withFileExtension ("state").replaceWithData (state.getData(), state.getSize());
    ToneMatchProcessor q;
    q.prepareToPlay (48000, 512);
    q.setStateInformation (state.getData(), (int) state.getSize());
    std::cout << "restored " << (q.getNamFile() == p.getNamFile() && q.getIrFile() == p.getIrFile() && q.getStemFile() == p.getStemFile() ? "yes" : "NO") << "\n";

    juce::File out (a[3]);
    out.deleteFile();
    juce::FileOutputStream stream (out);
    juce::PNGImageFormat png;
    return png.writeImageToStream (editor->createComponentSnapshot (editor->getLocalBounds()), stream) ? 0 : 1;
}

int wmain (int argc, wchar_t** argv)
{
    juce::ScopedJuceInitialiser_GUI gui;
    juce::StringArray a;
    for (int i = 1; i < argc; ++i)
        a.add (juce::String (argv[i]));
    if (a.size() >= 3 && a[0] == "match")  return match (a);
    if (a.size() == 7 && a[0] == "render") return render (a);
    if (a.size() == 4 && a[0] == "window") return window (a);
    std::cerr << "usage: match | render | window (see Tests.cpp)\n";
    return 2;
}
