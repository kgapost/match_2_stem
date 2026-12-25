#include "Analysis.h"
#include "Eq.h"

#include <juce_dsp/juce_dsp.h>

#include <algorithm>
#include <cmath>
#include <numeric>

namespace tonematch
{
using Eigen::MatrixXd;
using Eigen::MatrixXf;
using Eigen::VectorXd;
using Eigen::VectorXf;

static double edge (int i)      { return 20.0 * std::pow (2.0, i / 24.0); }
static double centre (int i)    { return std::sqrt (edge (i) * edge (i + 1)); }
static double bandwidth (int i) { return edge (i + 1) - edge (i); }

//==============================================================================
juce::String Library::load (const juce::File& source)
{
    juce::FileInputStream in (source);
    if (! in.openedOk())
        return "Library not found: " + source.getFullPathName();

    char magic[8] = {};
    if (in.read (magic, 8) != 8 || std::memcmp (magic, "TMLIB001", 8) != 0)
        return "Not a Tone Match library: " + source.getFileName();

    const auto headSize = (juce::uint32) in.readInt();
    if (headSize > (juce::uint64) in.getNumBytesRemaining())
        return "The library file is damaged. Run scan_library.py again.";

    juce::MemoryBlock head;
    in.readIntoMemoryBlock (head, (juce::ssize_t) headSize);
    const auto json = juce::JSON::parse (juce::String::fromUTF8 ((const char*) head.getData(), (int) head.getSize()));
    const auto* list = json["entries"].getArray();

    if (list == nullptr || (int) json["bands"] != numBands
        || in.getNumBytesRemaining() != (juce::int64) list->size() * numBands * (juce::int64) sizeof (float))
        return "The library file is damaged. Run scan_library.py again.";

    std::vector<Entry> newEntries;
    newEntries.reserve ((size_t) list->size());
    for (const auto& item : *list)
    {
        Entry e;
        const auto kind = item["kind"].toString();
        e.kind = kind == "ir"    ? Entry::Kind::ir
               : kind == "amp"   ? Entry::Kind::amp
               : kind == "rig"   ? Entry::Kind::rig
               : kind == "tonex" ? Entry::Kind::tonex
                                 : Entry::Kind::other;
        e.path = item["path"].toString();
        e.name = item["name"].toString();
        e.drive = item.hasProperty ("drive") ? (float) (double) item["drive"] : -1.0f;
        newEntries.push_back (std::move (e));
    }

    MatrixXf newBands (numBands, (Eigen::Index) newEntries.size());
    const auto bytes = newBands.size() * (Eigen::Index) sizeof (float);
    if (in.read (newBands.data(), (size_t) bytes) != (juce::ssize_t) bytes)
        return "The library file could not be read completely.";

    entries = std::move (newEntries);
    bands = std::move (newBands);
    file = source;
    return {};
}

bool passesFilter (const juce::String& path, const juce::String& filter)
{
    for (const auto& word : juce::StringArray::fromTokens (filter, " ", "\""))
    {
        const auto text = word.unquoted();
        if (text.startsWithChar ('-') && text.length() > 1)
        {
            if (path.containsIgnoreCase (text.substring (1).unquoted()))
                return false;
        }
        else if (text.isNotEmpty() && text != "-" && ! path.containsIgnoreCase (text))
            return false;
    }
    return true;
}

//==============================================================================
/** Average the power of the FFT bins inside each band. */
static VectorXd toBands (const std::vector<double>& power, double rate)
{
    const auto bins = (int) power.size();
    const double df = rate / 2 / (bins - 1);
    std::vector<double> sum ((size_t) bins + 1, 0.0);
    for (int i = 0; i < bins; ++i)
        sum[(size_t) i + 1] = sum[(size_t) i] + power[(size_t) i] * df;

    auto upTo = [&] (double hz)
    {
        const double x = juce::jlimit (0.0, (double) bins, hz / df + 0.5);
        const auto i = juce::jmin ((int) x, bins - 1);
        return sum[(size_t) i] + (x - i) * (sum[(size_t) i + 1] - sum[(size_t) i]);
    };

    VectorXd out (numBands);
    for (int b = 0; b < numBands; ++b)
        out[b] = (upTo (edge (b + 1)) - upTo (edge (b))) / bandwidth (b);
    return out;
}

int getFrameSize (double rate) { return 1 << (int) std::lround (std::log2 (rate / 3)); }

VectorXd measureFrame (const float* samples, int n, double rate)
{
    juce::dsp::FFT fft (juce::roundToInt (std::log2 (n)));
    std::vector<float> buffer ((size_t) n * 2, 0.0f);
    for (int i = 0; i < n; ++i)
        buffer[(size_t) i] = samples[i] * (float) (0.5 - 0.5 * std::cos (juce::MathConstants<double>::twoPi * i / (n - 1)));
    fft.performFrequencyOnlyForwardTransform (buffer.data(), true);
    std::vector<double> power ((size_t) n / 2 + 1);
    for (size_t i = 0; i < power.size(); ++i)
        power[i] = juce::square ((double) buffer[i]);
    return toBands (power, rate);
}

VectorXf measureIr (const juce::AudioBuffer<float>& ir, double rate)
{
    const int order = (int) std::ceil (std::log2 (juce::jmax (rate / 2, (double) ir.getNumSamples())));
    const auto n = (size_t) 1 << order;
    juce::dsp::FFT fft (order);
    std::vector<double> power (n / 2 + 1, 0.0);
    for (int c = 0; c < ir.getNumChannels(); ++c)
    {
        std::vector<float> buffer (n * 2, 0.0f);
        std::copy_n (ir.getReadPointer (c), ir.getNumSamples(), buffer.begin());
        fft.performFrequencyOnlyForwardTransform (buffer.data(), true);
        for (size_t i = 0; i < power.size(); ++i)
            power[i] += juce::square ((double) buffer[i]);
    }
    return toBands (power, rate).cast<float>();
}

StemSpectra measureStem (const juce::AudioBuffer<float>& audio, double rate)
{
    constexpr int maxParts = 8;
    const int n = getFrameSize (rate), order = juce::roundToInt (std::log2 (n));
    const int hop = n / 2, channels = audio.getNumChannels();
    const int length = juce::jmax (n, audio.getNumSamples());

    std::vector<int> starts;
    std::vector<double> level;
    for (int s = 0; s + n <= length; s += hop)
    {
        const int available = juce::jlimit (0, n, audio.getNumSamples() - s);
        double energy = 0;
        for (int c = 0; c < channels; ++c)
            for (int i = 0; i < available; ++i)
                energy += juce::square ((double) audio.getSample (c, s + i));
        starts.push_back (s);
        level.push_back (energy / n / juce::jmax (1, channels));
    }

    auto sorted = level;
    std::sort (sorted.begin(), sorted.end());
    if (sorted.empty() || sorted.back() <= 0)
        return {};

    const double position = 0.95 * (double) (sorted.size() - 1);
    const auto below = (size_t) position;
    const auto above = juce::jmin (below + 1, sorted.size() - 1);
    const double loud = sorted[below] + (position - (double) below) * (sorted[above] - sorted[below]);

    std::vector<int> active; // skip pauses: more than 30 dB below the loud parts
    for (size_t i = 0; i < starts.size(); ++i)
        if (level[i] > loud * 1.0e-3)
            active.push_back (starts[i]);

    juce::dsp::FFT fft (order);
    std::vector<float> window ((size_t) n), buffer ((size_t) n * 2);
    for (int i = 0; i < n; ++i)
        window[(size_t) i] = (float) (0.5 - 0.5 * std::cos (juce::MathConstants<double>::twoPi * i / (n - 1)));

    const int total = (int) active.size(), parts = juce::jmin (maxParts, total);
    StemSpectra result (numBands, parts);
    for (int part = 0, next = 0; part < parts; ++part)
    {
        const int count = total / parts + (part < total % parts ? 1 : 0);
        std::vector<double> power ((size_t) n / 2 + 1, 0.0);
        for (int k = 0; k < count; ++k, ++next)
            for (int c = 0; c < channels; ++c)
            {
                std::fill (buffer.begin(), buffer.end(), 0.0f);
                const int s = active[(size_t) next], available = juce::jlimit (0, n, audio.getNumSamples() - s);
                for (int i = 0; i < available; ++i)
                    buffer[(size_t) i] = audio.getSample (c, s + i) * window[(size_t) i];
                fft.performFrequencyOnlyForwardTransform (buffer.data(), true);
                for (size_t i = 0; i < power.size(); ++i)
                    power[i] += juce::square ((double) buffer[i]);
            }
        for (auto& p : power)
            p /= count;
        result.col (part) = toBands (power, rate);
    }
    return result;
}

std::optional<StemSpectra> measureStem (const juce::File& file, juce::AudioFormatManager& formats, juce::String& error)
{
    std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (file));
    if (reader == nullptr)
    {
        error = "Cannot read " + file.getFileName() + ". Try exporting it as WAV.";
        return {};
    }
    constexpr double maxSeconds = 20 * 60;
    const auto samples = (int) juce::jmin ((double) reader->lengthInSamples, reader->sampleRate * maxSeconds);
    juce::AudioBuffer<float> audio ((int) reader->numChannels, samples);
    reader->read (&audio, 0, samples, 0, true, true);

    auto spectra = measureStem (audio, reader->sampleRate);
    if (spectra.size() == 0)
    {
        error = file.getFileName() + " is silent.";
        return {};
    }
    return spectra;
}

//==============================================================================
/** Turns band powers into smoothed dB curves inside the chosen frequency range. */
struct Curves
{
    int first = 0, count = 0;
    VectorXd f;
    MatrixXf smoothing;

    Curves (double low, double high)
    {
        int last = -1;
        first = numBands;
        for (int i = 0; i < numBands; ++i)
            if (edge (i) >= low * 0.999 && edge (i + 1) <= high * 1.001)
            {
                first = juce::jmin (first, i);
                last = i;
            }
        count = juce::jmax (0, last - first + 1);
        if (! valid())
            return;

        constexpr double fraction = 3.0; // 1/3-octave smoothing
        f.resize (count);
        MatrixXd w = MatrixXd::Zero (count, count);
        for (int i = 0; i < count; ++i)
            f[i] = centre (first + i);
        for (int i = 0; i < count; ++i)
        {
            for (int j = 0; j < count; ++j)
                if (std::abs (std::log2 (f[i] / f[j])) <= 0.5 / fraction + 1e-9)
                    w (i, j) = bandwidth (first + j);
            w.row (i) /= w.row (i).sum();
        }
        smoothing = w.cast<float>();
    }

    bool valid() const { return count >= 48; } // two octaves

    MatrixXf operator() (const Eigen::Ref<const MatrixXf>& bands) const
    {
        MatrixXf p = smoothing * bands.middleRows (first, count);
        return 10.0f * (p.array() + 1.0e-20f).log10().matrix();
    }
};

static std::vector<float> toVector (const Eigen::Ref<const VectorXf>& v) { return { v.data(), v.data() + v.size() }; }

/** Best rows first; near-identical candidates (such as 44.1/48 kHz copies) are folded together. */
static void pickTop (MatchList& list, const std::vector<int>& order, const MatrixXf& curves, int top, const std::vector<Match>& all)
{
    constexpr float sameDb = 0.25f;
    std::vector<int> chosen;
    for (int i : order)
    {
        bool twin = false;
        for (size_t k = 0; k < chosen.size() && ! twin; ++k)
            if (std::sqrt ((curves.col (i) - curves.col (chosen[k])).squaredNorm() / (float) curves.rows()) < sameDb)
            {
                ++list.rows[k].twins;
                twin = true;
            }
        if (twin)
            continue;
        if ((int) chosen.size() == top)
            break;
        chosen.push_back (i);
        list.rows.push_back (all[(size_t) i]);
    }
}

static MatrixXf gather (const Library& library, const std::vector<int>& entries, const VectorXf& multiplier)
{
    MatrixXf m (numBands, (Eigen::Index) entries.size());
    for (size_t i = 0; i < entries.size(); ++i)
        m.col ((Eigen::Index) i) = library.bands.col (entries[i]).cwiseProduct (multiplier);
    return m;
}

/** 1/f in every band: stands in for the unknown amp when only cabs are compared. */
static VectorXf genericSource()
{
    VectorXf pink (numBands);
    for (int i = 0; i < numBands; ++i)
        pink[i] = 1.0f / (float) centre (i);
    return pink;
}

MatchList matchResonances (const StemSpectra& stem, const Library& library, const Settings& s, bool fullRigs)
{
    MatchList list;
    const Curves curves (s.low, s.high);
    std::vector<int> pool;
    for (int i = 0; i < (int) library.entries.size(); ++i)
    {
        const auto& e = library.entries[(size_t) i];
        const bool wanted = fullRigs ? e.kind == Entry::Kind::rig || e.kind == Entry::Kind::tonex : e.kind == Entry::Kind::ir;
        if (wanted && passesFilter (e.path, s.filter))
            pool.push_back (i);
    }
    if (! curves.valid() || pool.empty() || stem.size() == 0)
        return list;

    // Smoothing spline that follows bumps wider than `broad` octaves. What it follows is "EQ" and
    // is subtracted; what remains is the resonances.
    const int n = curves.count;
    MatrixXd bend = MatrixXd::Zero (n - 2, n);
    for (int i = 0; i < n - 2; ++i)
    {
        bend (i, i) = 1;
        bend (i, i + 1) = -2;
        bend (i, i + 2) = 1;
    }
    const double stiffness = std::pow (2 * std::sin (juce::MathConstants<double>::pi / (24 * 2 * s.broad)), -4);
    const MatrixXf broad = (MatrixXd::Identity (n, n) + stiffness * bend.transpose() * bend).inverse().cast<float>();
    auto detail = [&] (const MatrixXf& bands) -> MatrixXf
    {
        const MatrixXf c = curves (bands);
        return c - broad * c;
    };

    const MatrixXf parts = stem.cast<float>();
    const VectorXf mean = stem.rowwise().mean().cast<float>();
    VectorXf stemDetail = detail (mean).col (0);

    // Trust: detail that changes from one part of the stem to the next comes from the notes, and
    // regions far below the loudest one are mostly noise.
    VectorXd trust = VectorXd::Ones (n);
    if (parts.cols() >= 4)
    {
        const MatrixXd d = detail (parts).cast<double>();
        const VectorXd centred = d.rowwise().mean();
        const VectorXd wobble = (d.colwise() - centred).rowwise().squaredNorm() / (double) ((d.cols() - 1) * d.cols());
        VectorXd smooth (n);
        for (int i = 0; i < n; ++i)
        {
            double sum = 0;
            for (int k = -6; k <= 6; ++k)
                sum += wobble[juce::jlimit (0, n - 1, i + k)];
            smooth[i] = sum / 13;
        }
        const double steady = juce::jmax (stemDetail.cast<double>().squaredNorm() / n - smooth.mean(), 0.05 * smooth.mean());
        trust = (steady / (steady + smooth.array() + 1e-12)).matrix();
    }
    const VectorXf pink = genericSource(), byFrequency = pink.cwiseInverse();
    const VectorXd level = curves (mean.cwiseProduct (byFrequency)).col (0).cast<double>();
    trust = trust.array() * ((level.array() - level.maxCoeff() + 45) / 20).max (0.0).min (1.0);
    const VectorXf p = (trust / trust.sum()).cast<float>();

    MatrixXf candidates = detail (gather (library, pool, fullRigs ? VectorXf::Ones (numBands) : pink));
    stemDetail.array() -= stemDetail.dot (p);
    candidates.rowwise() -= (p.transpose() * candidates).eval();

    const float stemEnergy = stemDetail.cwiseAbs2().dot (p);
    const VectorXf weighted = stemDetail.cwiseProduct (p);
    const VectorXf shared = candidates.transpose() * weighted;
    const VectorXf energy = candidates.cwiseAbs2().transpose() * p;

    std::vector<Match> all (pool.size());
    std::vector<int> order (pool.size());
    std::iota (order.begin(), order.end(), 0);
    for (size_t i = 0; i < pool.size(); ++i)
    {
        all[i].entry = pool[i];
        // Agreement of shape AND strength: a featureless cab scores 0, not "close enough".
        all[i].score = 100.0 * 2.0 * shared[(Eigen::Index) i] / (energy[(Eigen::Index) i] + stemEnergy);
        all[i].curve = {};
    }
    std::stable_sort (order.begin(), order.end(), [&] (int a, int b) { return all[(size_t) a].score > all[(size_t) b].score; });
    pickTop (list, order, candidates, s.top, all);

    for (auto& row : list.rows)
        row.curve = toVector (candidates.col (std::lower_bound (pool.begin(), pool.end(), row.entry) - pool.begin()));
    list.stem = toVector (stemDetail);
    for (int i = 0; i < n; ++i)
        list.frequencies.push_back ((float) curves.f[i]);
    return list;
}

//==============================================================================
/** Best gains within the limit for every column of `target` (stem minus candidate, in dB). */
static std::vector<Match> solveEq (const Curves& curves, const MatrixXd& target, const Settings& s, MatrixXd& residual)
{
    const int n = curves.count;
    const double freqs[3] = { s.lowShelf, s.bell, s.highShelf };
    MatrixXd shapes = MatrixXd::Zero (n, 3);
    if (s.eqDb > 0)
        for (int k = 0; k < 3; ++k)
        {
            const auto filter = designEq ((EqBand) (lowShelf + k), freqs[k], s.eqDb, 48000);
            for (int i = 0; i < n; ++i)
                shapes (i, k) = filter.getDecibels (curves.f[i], 48000) / s.eqDb;
        }

    // Each gain is either free, at the lower limit or at the upper limit. Trying all 27 cases and
    // keeping the best valid one gives the exact optimum.
    std::vector<Match> all ((size_t) target.cols());
    residual = MatrixXd::Zero (n, target.cols());
    std::vector<double> best ((size_t) target.cols(), std::numeric_limits<double>::max());
    for (int combo = 0; combo < 27; ++combo)
    {
        const int state[3] = { combo % 3, combo / 3 % 3, combo / 9 };
        VectorXd offset = VectorXd::Zero (n);
        double fixed[3] = {};
        std::vector<int> free;
        for (int k = 0; k < 3; ++k)
        {
            if (state[k] == 0)
                free.push_back (k);
            else
                offset += shapes.col (k) * (fixed[k] = state[k] == 1 ? -s.eqDb : s.eqDb);
        }
        MatrixXd basis = MatrixXd::Ones (n, 1 + (Eigen::Index) free.size());
        for (size_t k = 0; k < free.size(); ++k)
            basis.col (1 + (Eigen::Index) k) = shapes.col (free[k]);

        const MatrixXd y = target.colwise() - offset;
        const MatrixXd coefficients = basis.completeOrthogonalDecomposition().solve (y);
        const MatrixXd left = y - basis * coefficients;
        for (Eigen::Index i = 0; i < left.cols(); ++i)
        {
            const double rms = std::sqrt (left.col (i).squaredNorm() / n);
            const bool valid = free.empty() || coefficients.col (i).tail ((Eigen::Index) free.size()).cwiseAbs().maxCoeff() <= s.eqDb + 1e-9;
            if (valid && rms < best[(size_t) i])
            {
                best[(size_t) i] = rms;
                residual.col (i) = left.col (i);
                for (int k = 0; k < 3; ++k)
                    all[(size_t) i].gains[k] = fixed[k];
                for (size_t k = 0; k < free.size(); ++k)
                    all[(size_t) i].gains[free[k]] = coefficients (1 + (Eigen::Index) k, i);
            }
        }
    }
    for (size_t i = 0; i < all.size(); ++i)
        all[i].score = best[i];
    return all;
}

Match fitEq (const StemSpectra& stem, const VectorXf& tone, const Settings& s)
{
    const Curves curves (s.low, s.high);
    if (! curves.valid() || stem.size() == 0 || tone.size() != numBands)
        return {};
    MatrixXd residual;
    const MatrixXd target = (curves (stem.rowwise().mean().cast<float>()) - curves (tone)).cast<double>();
    return solveEq (curves, target, s, residual).front();
}

DesignedEq designEqCurve (const StemSpectra& stem, const VectorXf& tone, const Settings& s)
{
    DesignedEq result;
    result.values.bellQ = 0.7; // two octaves wide
    const Curves curves (s.low, s.high);
    if (! curves.valid() || stem.size() == 0 || tone.size() != numBands)
        return result;

    const int n = curves.count;
    VectorXd target = (curves (stem.rowwise().mean().cast<float>()) - curves (tone)).cast<double>().col (0);
    target.array() -= target.mean(); // overall level does not matter

    // Shapes for a gain of 1 dB on a third-octave grid of frequencies, within the compared range.
    const std::vector<double> grids[3] = { { 80, 100, 125, 160, 200, 250, 320 },
                                           { 350, 440, 560, 700, 880, 1100, 1400, 1800, 2200, 2800 },
                                           { 2000, 2500, 3200, 4000, 5000, 6300, 8000 } };
    const double size = juce::jmax (0.1, s.eqDb);
    std::vector<double> hz[3];
    MatrixXd shapes[3];
    for (int k = 0; k < 3; ++k)
    {
        for (double f : grids[k])
            if (f >= s.low && f <= s.high)
                hz[k].push_back (f);
        if (hz[k].empty())
            hz[k].push_back (juce::jlimit (s.low, s.high, grids[k][grids[k].size() / 2]));
        shapes[k].resize (n, (Eigen::Index) hz[k].size());
        for (size_t j = 0; j < hz[k].size(); ++j)
        {
            const auto filter = designEq ((EqBand) (lowShelf + k), hz[k][j], size, 48000, result.values.bellQ);
            auto column = shapes[k].col ((Eigen::Index) j);
            for (int i = 0; i < n; ++i)
                column[i] = filter.getDecibels (curves.f[i], 48000) / size;
            column.array() -= column.mean();
        }
    }

    const double start = target.squaredNorm();
    double best = std::numeric_limits<double>::max();
    Eigen::Matrix<double, Eigen::Dynamic, 3> a (n, 3);
    for (size_t x = 0; x < hz[0].size(); ++x)
        for (size_t y = 0; y < hz[1].size(); ++y)
            for (size_t z = 0; z < hz[2].size(); ++z)
            {
                a.col (0) = shapes[0].col ((Eigen::Index) x);
                a.col (1) = shapes[1].col ((Eigen::Index) y);
                a.col (2) = shapes[2].col ((Eigen::Index) z);
                const Eigen::Matrix3d g = a.transpose() * a;
                const Eigen::Vector3d b = a.transpose() * target;
                Eigen::Vector3d gain = Eigen::Vector3d::Zero();
                for (int round = 0; round < 200; ++round) // one gain at a time; exact for this convex problem
                {
                    const Eigen::Vector3d old = gain;
                    for (int i = 0; i < 3; ++i)
                        gain[i] = juce::jlimit (-s.eqDb, s.eqDb, (b[i] - g.row (i).dot (gain) + g (i, i) * gain[i]) / g (i, i));
                    if ((gain - old).cwiseAbs().maxCoeff() < 1e-5)
                        break;
                }
                const double error = start - 2 * b.dot (gain) + gain.dot (g * gain);
                if (error < best)
                {
                    best = error;
                    result.values.hz = { s.low, hz[0][x], hz[1][y], hz[2][z], s.high };
                    result.values.gain = { 0, gain[0], gain[1], gain[2], 0 };
                }
            }
    result.before = std::sqrt (start / n);
    result.after = std::sqrt (juce::jmax (0.0, best) / n);
    return result;
}

MatchList matchAmps (const StemSpectra& stem, const Library& library, const Settings& s, int cab, float minDrive, float maxDrive)
{
    MatchList list;
    const bool unknownDriveToo = minDrive <= 0 && maxDrive >= 1;
    const Curves curves (s.low, s.high);
    std::vector<int> pool;
    for (int i = 0; i < (int) library.entries.size(); ++i)
    {
        const auto& e = library.entries[(size_t) i];
        if (e.kind == Entry::Kind::amp && (e.drive < 0 ? unknownDriveToo : e.drive >= minDrive && e.drive <= maxDrive) && passesFilter (e.path, s.filter))
            pool.push_back (i);
    }
    if (! curves.valid() || pool.empty() || stem.size() == 0 || cab < 0 || cab >= (int) library.entries.size())
        return list;

    const VectorXf stemCurve = curves (stem.rowwise().mean().cast<float>()).col (0);
    const MatrixXf candidates = curves (gather (library, pool, library.bands.col (cab)));
    const MatrixXd target = ((-candidates).colwise() + stemCurve).cast<double>();
    const int n = curves.count;

    MatrixXd residual;
    auto all = solveEq (curves, target, s, residual);

    std::vector<int> order (pool.size());
    std::iota (order.begin(), order.end(), 0);
    for (size_t i = 0; i < pool.size(); ++i)
    {
        all[i].entry = pool[i];
    }
    std::stable_sort (order.begin(), order.end(), [&] (int a, int b) { return all[(size_t) a].score < all[(size_t) b].score; });
    MatrixXf shapesOnly = candidates;
    shapesOnly.rowwise() -= candidates.colwise().mean().eval();
    pickTop (list, order, shapesOnly, s.top, all);

    const VectorXf shown = stemCurve.array() - stemCurve.mean();
    for (auto& row : list.rows)
        row.curve = toVector (shown - residual.col (std::lower_bound (pool.begin(), pool.end(), row.entry) - pool.begin()).cast<float>());
    list.stem = toVector (shown);
    for (int i = 0; i < n; ++i)
        list.frequencies.push_back ((float) curves.f[i]);
    return list;
}
} // namespace tonematch
