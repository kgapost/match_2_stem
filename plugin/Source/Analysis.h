#pragma once

// The same measurements and scores as tone_match.py, so both rank candidates identically.

#include <juce_audio_formats/juce_audio_formats.h>
#include <Eigen/Dense>

#include "Eq.h"

#include <optional>
#include <vector>

namespace tonematch
{
constexpr int numBands = 240; // 1/24-octave bands from 20 Hz to 20 kHz

/** Average spectra of several successive stretches of a recording: one column per stretch. */
using StemSpectra = Eigen::MatrixXd;

struct Entry
{
    enum class Kind { ir, amp, rig, tonex, other };
    Kind kind = Kind::other;
    juce::String path, name;
    float drive = -1.0f; // 0 = clean, 1 = fully saturated, negative = unknown
};

/** The file written by scan_library.py. */
struct Library
{
    std::vector<Entry> entries;
    Eigen::MatrixXf bands; // numBands x entries
    juce::File file;

    /** Returns an error message, empty on success. */
    juce::String load (const juce::File&);
};

struct Settings
{
    double low = 80, high = 10000, broad = 1.25;                      // resonance matching
    double lowShelf = 200, bell = 800, highShelf = 4000, eqDb = 2;    // amp matching
    int top = 50;
    juce::String filter; // words the path must contain; a leading "-" excludes
};

struct Match
{
    int entry = -1, twins = 0;
    double score = 0;                  // resonance match in %, or dB left over for amps
    double gains[3] = { 0, 0, 0 };     // amps only: low shelf, bell, high shelf in dB
    std::vector<float> curve;          // for display, on the frequencies of the result
};

struct MatchList
{
    std::vector<Match> rows; // best first
    std::vector<float> frequencies, stem;
};

/** Reads and measures an audio file. Returns nothing and fills `error` if that fails. */
std::optional<StemSpectra> measureStem (const juce::File&, juce::AudioFormatManager&, juce::String& error);

StemSpectra measureStem (const juce::AudioBuffer<float>&, double sampleRate);

/** Samples per analysis frame: about a third of a second. */
int getFrameSize (double sampleRate);

/** Power in every band of one frame of getFrameSize() samples. */
Eigen::VectorXd measureFrame (const float*, int numSamples, double sampleRate);

/** Power response of a cab IR in every band. */
Eigen::VectorXf measureIr (const juce::AudioBuffer<float>&, double sampleRate);

bool passesFilter (const juce::String& path, const juce::String& filter);

/** Ranks cab IRs or full rigs by their resonances only; anything a broad EQ could change is ignored. */
MatchList matchResonances (const StemSpectra&, const Library&, const Settings&, bool fullRigs);

/** The gains (low shelf, bell, high shelf) that bring one tone closest to the stem, and the dB left over. */
Match fitEq (const StemSpectra&, const Eigen::VectorXf& toneBands, const Settings&);

struct DesignedEq
{
    EqValues values;
    double before = 0, after = 0; // average difference to the stem in dB
};

/** Like fitEq, but also finds the best frequencies for the shelves and a wide bell. */
DesignedEq designEqCurve (const StemSpectra&, const Eigen::VectorXf& toneBands, const Settings&);

/** Ranks amps by how well amp + the given cab reach the stem's whole curve with the limited EQ.
    minDrive..maxDrive limits how distorted they may be. */
MatchList matchAmps (const StemSpectra&, const Library&, const Settings&, int cabEntry, float minDrive, float maxDrive);
} // namespace tonematch
