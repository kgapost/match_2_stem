#include "Analysis.h"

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

StemSpectra measureStem (const juce::AudioBuffer<float>& audio, double rate)
{
    constexpr int maxParts = 8;
    const int order = (int) std::lround (std::log2 (rate / 3));
    const int n = 1 << order, hop = n / 2, channels = audio.getNumChannels();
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
    VectorXf pink (numBands), byFrequency (numBands);
    for (int i = 0; i < numBands; ++i)
    {
        byFrequency[i] = (float) centre (i);
        pink[i] = 1.0f / byFrequency[i];
    }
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
/** Response in dB of a standard (RBJ cookbook) shelf or bell. type: 0 low shelf, 1 bell, 2 high shelf. */
static double eqResponse (int type, double f0, double gain, double q, double f)
{
    constexpr double rate = 48000;
    const double A = std::pow (10.0, gain / 40), w0 = juce::MathConstants<double>::twoPi * f0 / rate;
    const double cs = std::cos (w0), alpha = std::sin (w0) / (2 * q);
    double b[3], a[3];
    if (type == 1)
    {
        b[0] = 1 + alpha * A;  b[1] = -2 * cs;  b[2] = 1 - alpha * A;
        a[0] = 1 + alpha / A;  a[1] = -2 * cs;  a[2] = 1 - alpha / A;
    }
    else
    {
        const double s = type == 0 ? 1 : -1, r = 2 * std::sqrt (A) * alpha;
        b[0] = A * ((A + 1) - s * (A - 1) * cs + r);  b[1] = s * 2 * A * ((A - 1) - s * (A + 1) * cs);  b[2] = A * ((A + 1) - s * (A - 1) * cs - r);
        a[0] = (A + 1) + s * (A - 1) * cs + r;        a[1] = -s * 2 * ((A - 1) + s * (A + 1) * cs);     a[2] = (A + 1) + s * (A - 1) * cs - r;
    }
    const std::complex<double> z = std::polar (1.0, -juce::MathConstants<double>::twoPi * f / rate);
    return 20 * std::log10 (std::abs ((b[0] + b[1] * z + b[2] * z * z) / (a[0] + a[1] * z + a[2] * z * z)));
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

    const double freqs[3] = { s.lowShelf, s.bell, s.highShelf }, qs[3] = { 0.7071, 1.0, 0.7071 };
    MatrixXd shapes = MatrixXd::Zero (n, 3);
    if (s.eqDb > 0)
        for (int k = 0; k < 3; ++k)
            for (int i = 0; i < n; ++i)
                shapes (i, k) = eqResponse (k, freqs[k], s.eqDb, qs[k], curves.f[i]) / s.eqDb;

    // Each gain is either free, at the lower limit or at the upper limit. Trying all 27 cases and
    // keeping the best valid one gives the exact optimum.
    std::vector<Match> all (pool.size());
    MatrixXd residual = MatrixXd::Zero (n, (Eigen::Index) pool.size());
    std::vector<double> best (pool.size(), std::numeric_limits<double>::max());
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

    std::vector<int> order (pool.size());
    std::iota (order.begin(), order.end(), 0);
    for (size_t i = 0; i < pool.size(); ++i)
    {
        all[i].entry = pool[i];
        all[i].score = best[i];
    }
    std::stable_sort (order.begin(), order.end(), [&] (int a, int b) { return best[(size_t) a] < best[(size_t) b]; });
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
