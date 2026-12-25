"""
tone_match.py - find the cab IRs / amp-sim presets that share the character of a guitar stem.

  python tone_match.py stem.wav
  python tone_match.py stem.wav --low 90 --high 7000 --top 15
  python tone_match.py stem.wav --match tone --low-shelf 150 --bell 700 --high-shelf 3500

Two ways of matching
  --match cab   (default) Compares only the resonances: the peaks, dips and notches of speaker,
                cab and mic. Anything a broad EQ could change (brightness, warmth, overall
                tilt; bumps wider than --broad octaves) is removed from both sides first.
                Score: 100% = same resonances at the same strength, 0% = unrelated.
  --match tone  Compares the whole curve after the best low-shelf / bell / high-shelf gains
                within +/- --eq-db. Score: average dB difference left over, lower is better.

What is compared
  stem     long-term average spectrum of the parts where the guitar is playing
  IRs      the response of the IR itself. --match tone also needs the sound of the amp in front
           of it: --source FILE (an amp-sim recording with the CAB OFF) or --source-preset NAME
           (a TONEX preset saved with the cab off); otherwise a generic slope is assumed
  TONEX    every .txp preset in your library is played by the TONEX plugin itself, fed with a
           guitar DI (--di FILE, or a built-in synthetic one)
  renders  recordings of any other amp sim (--renders DIR)

Needs numpy; pedalboard for TONEX; matplotlib for the picture; soundfile for non-WAV files.
"""
import argparse
import csv
import hashlib
import itertools
import os
import struct
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
CACHE = HERE / "cache"
IR_DIRS = [Path(r"C:\impulces"), Path.home() / "Desktop" / "irs"]  # first one that exists is used
AUDIO_EXT = {".wav", ".flac", ".aif", ".aiff", ".ogg", ".mp3"}

# Analysis grid: 1/24-octave bands from 20 Hz to 20 kHz.
EDGES = 20.0 * 2 ** (np.arange(int(np.log2(1000) * 24) + 2) / 24)
FREQ = np.sqrt(EDGES[:-1] * EDGES[1:])
BANDWIDTH = np.diff(EDGES)
FLOOR = 1e-20


class BlankFile(ValueError):
    pass


# ------------------------------------------------------------------ audio files
def read_wav(path, max_seconds=None):
    """Minimal WAV reader (8/16/24/32-bit PCM, 32/64-bit float). Returns (frames x channels, rate)."""
    with open(path, "rb") as f:
        magic = f.read(4)
        if magic == b"\0\0\0\0" and not any(f.read()):
            raise BlankFile("file is blank, probably a broken download")
        if magic not in (b"RIFF", b"RF64"):
            raise ValueError("not a WAV file")
        f.read(8)
        fmt = None
        while True:
            head = f.read(8)
            if len(head) < 8:
                raise ValueError("no audio data found")
            tag, size = head[:4], struct.unpack("<I", head[4:])[0]
            if tag == b"fmt ":
                raw = f.read(size + (size & 1))
                code, ch, rate, _, align, bits = struct.unpack("<HHIIHH", raw[:16])
                if code == 0xFFFE:
                    code = struct.unpack("<H", raw[24:26])[0]
                fmt = code
            elif tag == b"data":
                if fmt is None:
                    raise ValueError("damaged WAV header")
                if max_seconds:
                    size = min(size, int(max_seconds * rate) * align)
                data = f.read(size)
                break
            else:
                f.seek(size + (size & 1), 1)
    data = data[: len(data) // align * align]
    if fmt == 3:
        x = np.frombuffer(data, "<f4" if bits == 32 else "<f8").astype(np.float64)
    elif fmt == 1 and bits == 24:
        b = np.frombuffer(data, np.uint8).reshape(-1, 3).astype(np.int32)
        x = ((b[:, 0] << 8 | b[:, 1] << 16 | b[:, 2] << 24) >> 8) / 2.0 ** 23
    elif fmt == 1 and bits in (16, 32):
        x = np.frombuffer(data, f"<i{bits // 8}") / 2.0 ** (bits - 1)
    elif fmt == 1 and bits == 8:
        x = (np.frombuffer(data, np.uint8).astype(np.float64) - 128) / 128
    else:
        raise ValueError(f"unsupported WAV format (code {fmt}, {bits} bit)")
    return x.reshape(-1, ch), rate


def read_audio(path, max_seconds=None):
    if Path(path).suffix.lower() == ".wav":
        try:
            return read_wav(path, max_seconds)
        except BlankFile:
            raise
        except ValueError:
            pass  # unusual WAV: let soundfile try
    try:
        import soundfile
    except ImportError:
        raise ValueError("cannot read this file: export it as WAV, or run: python -m pip install soundfile")
    with soundfile.SoundFile(str(path)) as f:
        n = int(max_seconds * f.samplerate) if max_seconds else -1
        return f.read(n, dtype="float64", always_2d=True), f.samplerate


# ------------------------------------------------------------------ spectra
def to_bands(power, rate):
    """Average the power of FFT bins inside each 1/24-octave band."""
    df = (rate / 2) / (len(power) - 1)
    cum = np.concatenate([[0.0], np.cumsum(power)]) * df
    bin_edges = (np.arange(len(power) + 1) - 0.5) * df
    c = np.interp(EDGES, bin_edges, cum)
    return np.diff(c) / BANDWIDTH


def resample(x, rate, new_rate):
    """Change the sample rate of a mono signal."""
    if rate == new_rate:
        return x
    spec, n = np.fft.rfft(x), int(round(len(x) * new_rate / rate))
    keep = min(len(spec), n // 2 + 1)
    return np.fft.irfft(np.concatenate([spec[:keep], np.zeros(n // 2 + 1 - keep)]), n) * n / len(x)


def ir_bands(path):
    x, rate = read_audio(path, max_seconds=5.0)
    if len(x) < 32 or not np.any(x):
        raise ValueError("empty file")
    if len(x) >= 5.0 * rate:
        raise ValueError("longer than 5 s, not a cab IR")
    n = 1 << int(np.ceil(np.log2(max(len(x), rate / 3))))
    return to_bands((np.abs(np.fft.rfft(x, n, axis=0)) ** 2).sum(axis=1), rate)


def ltas_bands(path):
    return ltas(*read_audio(path))


def ltas(x, rate, gate_db=30.0, parts=None):
    """Long-term average spectrum. Channels are power-summed; quiet passages are skipped.

    With parts=N: N spectra, one for each successive stretch of the recording.
    """
    n = 1 << int(np.round(np.log2(rate / 3)))
    if len(x) < n:
        x = np.pad(x, ((0, n - len(x)), (0, 0)))
    starts = np.arange(0, len(x) - n + 1, n // 2)
    win = np.hanning(n)[:, None]
    level = np.array([np.mean(x[s:s + n] ** 2) for s in starts])
    if level.max() <= 0:
        raise ValueError("file is silent")
    active = starts[level > np.percentile(level, 95) * 10 ** (-gate_db / 10)]
    result = []
    for group in np.array_split(active, min(parts or 1, len(active))):
        total = np.zeros(n // 2 + 1)
        for s in group:
            total += (np.abs(np.fft.rfft(x[s:s + n] * win, axis=0)) ** 2).sum(axis=1)
        result.append(to_bands(total / len(group), rate))
    return np.array(result) if parts else result[0]


def scan(folders, kind, include, exclude, rebuild, analyse, exts, version="", parallel=True,
         width=len(FREQ)):
    """Band spectra of every matching file below `folders`, cached between runs."""
    files = {}
    for folder in folders:
        for root, _, names in os.walk(folder):
            for name in names:
                p = os.path.join(root, name)
                if os.path.splitext(name)[1].lower() in exts and not name.startswith("._"):
                    low = p.lower()
                    if all(t.lower() in low for t in include) and not any(t.lower() in low for t in exclude):
                        st = os.stat(p)
                        files[p] = f"{p}|{st.st_size}|{st.st_mtime_ns}|{version}"
    cache_file = CACHE / f"{kind}_v2.npz"
    known = {}
    if cache_file.exists():
        with np.load(cache_file) as z:  # must be closed before the file can be replaced on Windows
            known = dict(zip(z["keys"].tolist(), z["bands"]))
    todo = [p for p, k in files.items() if rebuild or k not in known]
    failed = []
    if todo:
        print(f"Analysing {len(todo)} new {kind} files...", flush=True)
        workers = max(1, min(8, (os.cpu_count() or 4) - 2)) if parallel else 0

        def work(p):
            try:
                return p, analyse(p).astype(np.float32), None
            except Exception as e:  # one bad file must not stop the scan
                return p, None, e

        t0 = last = time.time()
        with ThreadPoolExecutor(workers or 1) as pool:
            for i, (p, bands, err) in enumerate((pool.map if parallel else map)(work, todo), 1):
                if isinstance(err, BlankFile):
                    known[files[p]] = np.full(width, np.nan, np.float32)  # remembered as unusable
                elif err:
                    failed.append((p, err))
                else:
                    known[files[p]] = bands
                if time.time() - last > 5:
                    last = time.time()
                    print(f"  {i}/{len(todo)}  ({last - t0:.0f} s)", flush=True)
        CACHE.mkdir(exist_ok=True)
        tmp = cache_file.with_suffix(".tmp.npz")
        np.savez(tmp, keys=np.array(list(known)), bands=np.array(list(known.values()), np.float32))
        os.replace(tmp, cache_file)
    if failed:
        print(f"  skipped {len(failed)} files, e.g. {Path(failed[0][0]).name}: {failed[0][1]}")
    blank = [p for p, k in files.items() if k in known and np.isnan(known[k][0])]
    if blank:
        print(f"  ignored {len(blank)} blank files (broken download?), e.g. {blank[0]}")
    paths = [p for p, k in files.items() if k in known and not np.isnan(known[k][0])]
    bands = np.array([known[files[p]] for p in paths], dtype=np.float64).reshape(len(paths), width)
    return paths, bands


class TonexSession:
    """Starts the TONEX plugin only when a preset is not in the cache yet."""

    def __init__(self, di_file, folders):
        import tonex
        self.api, self.host, self.error = tonex, None, None
        self.folders = [Path(d) for d in folders] or [d for d in tonex.PRESET_DIRS if d.exists()][:1]
        if di_file:
            x, rate = read_audio(di_file, max_seconds=30)
            self.di = resample(x.mean(axis=1), rate, tonex.RATE).astype(np.float32)
        else:
            self.di = tonex.default_di()
        self.version = hashlib.md5(self.di.tobytes()).hexdigest()[:12]

    def bands(self, path):
        if self.error:
            raise self.error
        if self.host is None:
            try:
                self.host = self.api.Tonex()
            except Exception as e:  # remember it, so 200 presets do not mean 200 failed starts
                self.error = RuntimeError(f"TONEX unavailable: {e}")
                raise self.error
        y = self.host.render(path, self.di)
        if np.abs(y).max() < 1e-6:
            raise ValueError("preset produced silence")
        return ltas(y, self.api.RATE)

    def find(self, name):
        hits = [p for d in self.folders for p in d.rglob("*.txp")]
        exact = [p for p in hits if p.stem.strip().lower() == name.strip().lower()]
        if len(exact) == 1:
            return exact[0]
        near = [p.stem for p in hits if name.lower() in p.stem.lower()]
        raise ValueError(f"{len(exact)} TONEX presets are called '{name}'"
                         + (f"; similar: {', '.join(near[:8])}" if near and not exact else ""))


# ------------------------------------------------------------------ EQ and matching
def eq_db(kind, f0, gain, q, freqs, rate=48000):
    """Response in dB of a standard (RBJ cookbook) shelf or bell."""
    A, w0 = 10 ** (gain / 40), 2 * np.pi * f0 / rate
    cs, alpha = np.cos(w0), np.sin(w0) / (2 * q)
    if kind == "bell":
        b, a = (1 + alpha * A, -2 * cs, 1 - alpha * A), (1 + alpha / A, -2 * cs, 1 - alpha / A)
    else:
        s = 1 if kind == "low" else -1
        r = 2 * np.sqrt(A) * alpha
        b = (A * ((A + 1) - s * (A - 1) * cs + r), s * 2 * A * ((A - 1) - s * (A + 1) * cs),
             A * ((A + 1) - s * (A - 1) * cs - r))
        a = ((A + 1) + s * (A - 1) * cs + r, -s * 2 * ((A - 1) + s * (A + 1) * cs),
             (A + 1) + s * (A - 1) * cs - r)
    z = np.exp(-2j * np.pi * np.asarray(freqs) / rate)
    return 20 * np.log10(np.abs((b[0] + b[1] * z + b[2] * z * z) / (a[0] + a[1] * z + a[2] * z * z)))


def fit(target, shapes, limit):
    """For each row of target: least-squares level + shape gains, every gain within +/- limit.

    Each gain is either free, at -limit or at +limit. Trying all those cases and keeping the
    best valid one gives the exact optimum. Returns (rms error, gains, residual).
    """
    n, k = len(target), len(shapes)
    best = np.full(n, np.inf)
    gains, residual = np.zeros((n, k)), np.zeros_like(target)
    ones = np.ones((1, target.shape[1]))
    for state in itertools.product((None, -limit, limit), repeat=k):
        free = [i for i in range(k) if state[i] is None]
        fixed = np.array([0.0 if s is None else s for s in state])
        y = target - (fixed @ shapes if k else 0.0)
        basis = np.vstack([ones] + [shapes[i:i + 1] for i in free])
        coef = y @ np.linalg.pinv(basis)
        res = y - coef @ basis
        rms = np.sqrt(np.mean(res ** 2, axis=1))
        ok = np.all(np.abs(coef[:, 1:]) <= limit + 1e-9, axis=1) & (rms < best)
        g = np.tile(fixed, (n, 1))
        g[:, free] = coef[:, 1:]
        best[ok], gains[ok], residual[ok] = rms[ok], g[ok], res[ok]
    return best, gains, residual


class Matcher:
    def __init__(self, low, high, smooth, eqs, limit):
        """eqs: list of (kind, frequency, q)."""
        self.use = (EDGES[:-1] >= low * 0.999) & (EDGES[1:] <= high * 1.001)
        if self.use.sum() < 24:
            raise SystemExit("The range between --low and --high must be at least one octave, within 20-20000 Hz.")
        self.f, self.eqs, self.limit = FREQ[self.use], eqs, limit
        # Smoothing only ever sees bands inside the range, so ignored frequencies cannot leak in.
        near = np.abs(np.log2(self.f[:, None] / self.f[None, :])) <= 0.5 / smooth + 1e-9
        w = near * BANDWIDTH[self.use]
        self.w = w / w.sum(axis=1, keepdims=True)
        self.shapes = np.array([eq_db(k, f0, limit, q, self.f) / limit for k, f0, q in eqs]).reshape(-1, len(self.f))

    def curve(self, bands):
        return 10 * np.log10(np.atleast_2d(bands)[:, self.use] @ self.w.T + FLOOR)

    def match(self, stem_bands, cand_bands):
        return fit(self.curve(stem_bands) - self.curve(cand_bands), self.shapes, self.limit)


class CabMatcher(Matcher):
    """Compares only the fine structure of the spectrum: the peaks, dips and notches of speaker,
    cab and mic. Everything a broad EQ could change is removed from both sides first."""

    def __init__(self, low, high, smooth, broad):
        super().__init__(low, high, smooth, [], 1.0)
        if self.use.sum() < 48:
            raise SystemExit("Matching cab resonances needs at least two octaves between --low and --high.")
        # Smoothing spline: follows bumps wider than `broad` octaves, ignores narrower ones.
        n = len(self.f)
        bend = np.diff(np.eye(n), 2, axis=0)
        stiffness = (2 * np.sin(np.pi / (24 * 2 * broad))) ** -4
        self.broad = np.linalg.inv(np.eye(n) + stiffness * bend.T @ bend)

    def detail(self, bands):
        c = self.curve(bands)
        return c - c @ self.broad.T

    def weights(self, stem_parts):
        """How far each frequency can be trusted: 0 = says nothing about the cab, 1 = reliable.

        A cab colours the whole recording equally while the notes keep changing, so detail that
        differs from one part of the stem to the next comes from the playing.
        """
        w = np.ones(len(self.f))
        stem = stem_parts.mean(axis=0)
        k = len(stem_parts)
        if k >= 4:
            wobble = self.detail(stem_parts).var(axis=0, ddof=1) / k
            wobble = np.convolve(np.pad(wobble, 6, mode="edge"), np.ones(13) / 13, "valid")
            steady = max(np.mean(self.detail(stem) ** 2) - wobble.mean(), 0.05 * wobble.mean())
            w = steady / (steady + wobble + 1e-12)
        # Parts of the stem far below its loudest region are mostly noise, bleed or codec artefacts.
        level = self.curve(stem * FREQ)[0]
        return w * np.clip((level - level.max() + 45) / 20, 0, 1)

    def score(self, stem_parts, cand_bands):
        """Match in % (100 = same resonances at the same strength, 0 = unrelated)."""
        w = self.weights(stem_parts)
        p = w / w.sum()
        s = self.detail(stem_parts.mean(axis=0))[0]
        c = self.detail(cand_bands)
        s, c = s - s @ p, c - (c @ p)[:, None]
        # Agreement of shape AND strength: a featureless cab scores 0, not "close enough".
        return 100 * 2 * (c * p) @ s / ((c ** 2) @ p + (s ** 2) @ p), s, c, w


def pick_top(order, curves, count, same_db):
    """Best `count` rows, folding near-identical candidates (e.g. 44.1/48 kHz copies) together."""
    shapes = curves - curves.mean(axis=1, keepdims=True)
    chosen, twins = [], []
    for i in order:
        for j, c in enumerate(chosen):
            if np.sqrt(np.mean((shapes[i] - shapes[c]) ** 2)) < same_db:
                twins[j] += 1
                break
        else:
            if len(chosen) == count:
                break
            chosen.append(i)
            twins.append(0)
    return chosen, twins


# ------------------------------------------------------------------ output
def draw(path, title, f, rows, cand_label, unit):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    from matplotlib.ticker import NullFormatter, NullLocator

    ink, soft, grid, blue, orange = "#191919", "#666666", "#e7e7e7", "#257de0", "#f47230"
    cols = min(3, len(rows))
    lines = int(np.ceil(len(rows) / cols))
    fig, axes = plt.subplots(lines, cols, figsize=(5 * cols, 3 * lines + 0.9), squeeze=False,
                             sharex=True, sharey=True, facecolor="white")
    ticks = [t for t in (30, 60, 125, 250, 500, 1000, 2000, 4000, 8000, 16000) if f[0] <= t <= f[-1]]
    for ax, row in itertools.zip_longest(axes.flat, rows):
        if row is None:
            ax.set_visible(False)
            continue
        ax.plot(f, row["curve"], color=orange, lw=2, label=cand_label)
        ax.plot(f, row["stem_curve"], color=blue, lw=2, label="Stem")
        name = row["name"] if len(row["name"]) <= 44 else row["name"][:41] + "..."
        ax.set_title(f"{row['rank']}. {name}\n{row['headline']}", fontsize=9, color=ink, loc="left",
                     parse_math=False)
        ax.set_xscale("log")
        ax.set_xlim(f[0], f[-1])
        ax.set_xticks(ticks, [f"{t // 1000}k" if t >= 1000 else str(t) for t in ticks])
        ax.xaxis.set_minor_locator(NullLocator())
        ax.xaxis.set_minor_formatter(NullFormatter())
        ax.grid(color=grid, lw=0.8)
        ax.set_axisbelow(True)
        ax.tick_params(colors=soft, labelsize=8, length=0, labelbottom=True)
        for s in ax.spines.values():
            s.set_visible(False)
    for ax in axes[:, 0]:
        ax.set_ylabel(unit, color=soft, fontsize=8)
    for ax in axes[-1]:
        ax.set_xlabel("Frequency (Hz)", color=soft, fontsize=8)
    top = 1 - 0.55 / fig.get_figheight()
    fig.suptitle(title, x=0.01, y=0.995, ha="left", fontsize=11, color=ink, parse_math=False)
    handles, labels = axes[0, 0].get_legend_handles_labels()
    fig.legend(handles[::-1], labels[::-1], loc="upper right", ncol=2, frameon=False, fontsize=9, labelcolor=ink)
    fig.tight_layout(rect=(0, 0, 1, top))
    fig.savefig(path, dpi=130)
    plt.close(fig)


def parse_args(argv=None):
    p = argparse.ArgumentParser(description="Rank cab IRs and amp-sim tones by how closely they match a guitar stem.")
    p.add_argument("stem", help="guitar stem (WAV; other formats need the soundfile package)")
    p.add_argument("--top", type=int, default=10, help="how many matches to list (default 10)")
    p.add_argument("--match", choices=("cab", "tone"), default="cab",
                   help="cab: compare only resonances, ignoring anything a broad EQ can fix (default); "
                        "tone: compare the whole curve after the limited EQ below")
    p.add_argument("--broad", type=float, default=1.25, metavar="OCT",
                   help="--match cab: features wider than this many octaves count as EQ and are ignored (default 1.25)")
    g = p.add_argument_group("frequency range")
    g.add_argument("--low", type=float, default=80, help="ignore everything below this many Hz (default 80)")
    g.add_argument("--high", type=float, default=10000, help="ignore everything above this many Hz (default 10000)")
    g = p.add_argument_group("--match tone only: EQ you are willing to apply afterwards (frequency in Hz, 0 = none)")
    g.add_argument("--low-shelf", type=float, default=200, metavar="HZ", help="default 200")
    g.add_argument("--bell", type=float, default=800, metavar="HZ", help="default 800")
    g.add_argument("--high-shelf", type=float, default=4000, metavar="HZ", help="default 4000")
    g.add_argument("--eq-db", type=float, default=2, help="largest boost or cut of each (default 2)")
    g.add_argument("--bell-q", type=float, default=1.0, help="width of the bell (default Q 1.0)")
    g = p.add_argument_group("what to search")
    g.add_argument("--irs", action="append", metavar="DIR", help="IR folder, repeatable (default: C:\\impulces, else Desktop\\irs)")
    g.add_argument("--no-irs", action="store_true", help="do not search cab IRs")
    g.add_argument("--no-tonex", action="store_true", help="do not search TONEX presets")
    g.add_argument("--tonex-presets", action="append", default=[], metavar="DIR",
                   help="folder with .txp presets, repeatable (default: your TONEX library)")
    g.add_argument("--di", metavar="FILE", help="your own clean guitar DI to play through TONEX (first 30 s are used)")
    g.add_argument("--renders", action="append", default=[], metavar="DIR", help="folder of recorded amp-sim presets, repeatable")
    g.add_argument("--include", action="append", default=[], metavar="TEXT", help="path must contain TEXT, repeatable")
    g.add_argument("--exclude", action="append", default=[], metavar="TEXT", help="path must not contain TEXT, repeatable")
    g = p.add_argument_group("--match tone only: amp in front of the IRs")
    g.add_argument("--source", metavar="FILE", help="recording of your amp sim with the CAB OFF (recommended)")
    g.add_argument("--source-preset", metavar="NAME", help="same, but rendered from a TONEX preset saved with the cab off")
    g.add_argument("--source-tilt", type=float, default=0.0, metavar="DB",
                   help="without --source: slope of the generic amp in dB/octave relative to pink noise (default 0)")
    g = p.add_argument_group("other")
    g.add_argument("--smooth", type=float, default=3, help="1/N octave smoothing; 6 compares finer detail but is more easily fooled by the notes played (default 3)")
    g.add_argument("--same-db", type=float, default=0.25, help="fold candidates closer than this together (default 0.25)")
    g.add_argument("--out", metavar="NAME", help="base name of the .csv and .png (default: results/<stem name>)")
    g.add_argument("--rebuild", action="store_true", help="ignore the cache and analyse everything again")
    a = p.parse_args(argv)
    if a.source and a.source_preset:
        p.error("use either --source or --source-preset, not both")
    if a.top < 1 or a.smooth <= 0 or a.eq_db < 0 or a.bell_q <= 0 or a.broad <= 0:
        p.error("--top, --smooth, --broad and --bell-q must be positive and --eq-db cannot be negative")
    for f in (a.low_shelf, a.bell, a.high_shelf):
        if f and not 10 <= f <= 20000:
            p.error("EQ frequencies must be between 10 and 20000 Hz, or 0 for none")
    return a


def rank_cab(a, m, stem_parts, bands):
    """Rows, best first, for --match cab."""
    score, stem_detail, detail, _ = m.score(stem_parts, bands)
    chosen, twins = pick_top(np.argsort(-score), detail, a.top, a.same_db)
    return [dict(index=i, twins=n, values=[score[i]], curve=detail[i], stem_curve=stem_detail,
                 headline=f"{score[i]:.0f}% resonance match") for i, n in zip(chosen, twins)]


def rank_tone(a, m, stem_parts, bands):
    """Rows, best first, for --match tone."""
    stem = stem_parts.mean(axis=0)
    rms, gains, res = m.match(stem, bands)
    chosen, twins = pick_top(np.argsort(rms), m.curve(bands), a.top, a.same_db)
    ref = m.curve(stem)[0]
    ref = ref - ref.mean()
    return [dict(index=i, twins=n, values=[rms[i], np.abs(res[i]).max(), *gains[i]], curve=ref - res[i],
                 stem_curve=ref, headline=f"{rms[i]:.2f} dB off") for i, n in zip(chosen, twins)]


def main(argv=None):
    a = parse_args(argv)
    cab = a.match == "cab"
    if cab:
        m = CabMatcher(a.low, a.high, a.smooth, a.broad)
        columns = [("match %", "{:7.0f}")]
        about = "match = how alike the resonances are, 100% = identical"
        settings = f"resonances only, anything wider than {a.broad:g} octaves ignored"
        if a.source or a.source_preset:
            print("NOTE: --source and --source-preset are only used with --match tone.")
    else:
        eqs = [(k, f, q) for k, f, q in (("low", a.low_shelf, 0.7071), ("bell", a.bell, a.bell_q),
                                         ("high", a.high_shelf, 0.7071)) if f and a.eq_db]
        m = Matcher(a.low, a.high, a.smooth, eqs, a.eq_db or 1.0)
        label = {"low": "low shelf", "bell": "bell", "high": "high shelf"}
        columns = [("error dB", "{:8.2f}"), ("worst dB", "{:8.1f}")]
        columns += [(f"{label[k]} {f:g} Hz", "{:+.1f}") for k, f, _ in eqs]
        about = "error = average difference left after EQ, lower is better"
        settings = f"whole curve, EQ up to +/-{a.eq_db:g} dB" if eqs else "whole curve, no EQ"
    use_source = not cab and not a.no_irs
    try:
        stem_parts = ltas(*read_audio(a.stem), parts=8)
        need_tonex = not a.no_tonex or (use_source and a.source_preset)
        session = TonexSession(a.di, a.tonex_presets) if need_tonex else None
        source = None
        if use_source and a.source:
            source = ltas_bands(a.source)
        elif use_source and a.source_preset:
            source = session.bands(session.find(a.source_preset))
    except (OSError, ValueError, RuntimeError) as e:
        raise SystemExit(f"Could not prepare the stem, DI or amp source: {e}")

    groups = []
    if not a.no_tonex:
        missing = [str(d) for d in session.folders if not d.exists()]
        if missing or not session.folders:
            print(f"TONEX presets skipped: preset folder not found {missing or ''}. Use --tonex-presets DIR.")
        else:
            groups.append(("TONEX PRESETS", session.folders,
                           *scan(session.folders, "tonex", a.include, a.exclude, a.rebuild, session.bands,
                                 {".txp"}, session.version, parallel=False)))
    if not a.no_irs:
        folders = [Path(d) for d in a.irs] if a.irs else [d for d in IR_DIRS if d.exists()][:1]
        missing = [str(d) for d in folders if not d.exists()]
        if missing or not folders:
            raise SystemExit(f"IR folder not found: {missing or [str(d) for d in IR_DIRS]}. Use --irs DIR.")
        print("IR folder:", ", ".join(map(str, folders)))
        paths, bands = scan(folders, "ir", a.include, a.exclude, a.rebuild, ir_bands, {".wav"})
        if source is None:
            source = 10 ** (a.source_tilt * np.log2(FREQ / 1000) / 10) / FREQ
            if not cab:
                print("NOTE: no --source or --source-preset given, so the amp in front of the IRs is only guessed.\n"
                      "      Treat the IR ranking as a rough hint.")
        groups.append(("CAB IRs", folders, paths, bands * source))
    if a.renders:
        folders = [Path(d) for d in a.renders]
        for d in folders:
            if not d.exists():
                raise SystemExit(f"Renders folder not found: {d}")
        groups.append(("RECORDED PRESETS", folders,
                       *scan(folders, "render", a.include, a.exclude, a.rebuild, ltas_bands, AUDIO_EXT)))

    out = Path(a.out) if a.out else HERE / "results" / Path(a.stem).stem
    out.parent.mkdir(parents=True, exist_ok=True)
    print(f"\nRange {a.low:g}-{a.high:g} Hz | {settings}")
    for title, folders, paths, bands in groups:
        if not paths:
            print(f"\n{title}: nothing found")
            continue
        rows = (rank_cab if cab else rank_tone)(a, m, stem_parts, bands)
        print(f"\n{title}: best {len(rows)} of {len(paths)}  ({about})")
        print("  #  " + "  ".join(name for name, _ in columns) + "  name")
        for rank, r in enumerate(rows, 1):
            r["rank"], r["path"] = rank, paths[r["index"]]
            r["name"] = Path(r["path"]).stem
            shown = r["path"]
            for d in folders:
                if Path(shown).is_relative_to(d):
                    shown = str(Path(shown).relative_to(d))
                    break
            cells = "  ".join(form.format(v).rjust(len(name)) for (name, form), v in zip(columns, r["values"]))
            print(f"{rank:>3}  {cells}  {shown}" + (f"  (+{r['twins']} near-identical)" if r["twins"] else ""))
        tag = {"CAB IRs": "irs", "TONEX PRESETS": "tonex"}.get(title, "renders")
        base = f"{out}_{a.match}_{tag}"
        with open(base + ".csv", "w", newline="", encoding="utf-8-sig") as fh:
            w = csv.writer(fh)
            w.writerow(["rank"] + [name for name, _ in columns] + ["near_identical", "path"])
            for r in rows:
                w.writerow([r["rank"]] + [f"{v:.2f}" for v in r["values"]] + [r["twins"], r["path"]])
        try:
            draw(base + ".png", f"{Path(a.stem).name}: closest {title}" + (", resonances only" if cab else ""), m.f,
                 rows[:6], "Candidate" if cab else "Candidate after EQ",
                 "Resonances (dB)" if cab else "Level (dB)")
            print(f"Saved {base}.csv and .png")
        except ImportError:
            print(f"Saved {base}.csv (install matplotlib to get a picture too)")


if __name__ == "__main__":
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    main()
