"""
STEP 1 of 2: measure your cab IRs, NAM models and TONEX presets once, and write the library
file that the Tone Match plugin (step 2) searches.

  python scan_library.py --irs "C:\\IRs" --nam "C:\\NAM"
  python scan_library.py --irs "C:\\IRs" --irs "D:\\More IRs" --exclude AMPG-BASS
  python scan_library.py --nam "C:\\NAM amps" --nam-rigs "C:\\NAM with cab" --no-tonex

Run it again whenever you add files: finished measurements are remembered, so only new files
take time. Every folder you want in the library has to be named each time.

  IRs     the frequency response of the file
  NAM     the model is played with a guitar DI (--di FILE, or a built-in synthetic one).
          Models that already contain a cab are listed as full rigs. That is read from the
          model's own description; when it has none, it is judged from the treble roll-off.
          Use --nam-rigs for folders where every model includes a cab.
  TONEX   every .txp preset in your library is played by the TONEX plugin with the same DI

Needs numpy, and pedalboard for TONEX. NAM needs nam_render.exe next to this script.
"""
import argparse
import json
import subprocess
import sys
import tempfile
from collections import Counter
from pathlib import Path

import numpy as np

import tone_match as tm

HERE = Path(__file__).resolve().parent
NAM_RENDER = HERE / "nam_render.exe"
DEFAULT_OUT = Path.home() / "ToneMatch" / "library.tmlib"
MAGIC = b"TMLIB001"
RATE = 48000
QUIETER_DB = 12.0  # second pass used to measure how much a model distorts


class NamAnalyser:
    """Measures one .nam model: its spectrum with a guitar DI, plus how hard it distorts."""

    def __init__(self, di):
        self.di = np.concatenate([di, np.zeros(RATE // 4, np.float32)]).astype(np.float32)
        self.tmp = tempfile.TemporaryDirectory(prefix="tonematch_")
        self.inputs = {}

    def _inputs(self, rate):
        """DI files (normal and quieter) at the sample rate the model was trained at."""
        if rate not in self.inputs:
            x = tm.resample(self.di, RATE, rate).astype(np.float32)
            loud, quiet = Path(self.tmp.name) / f"loud_{rate}.f32", Path(self.tmp.name) / f"quiet_{rate}.f32"
            x.tofile(loud)
            (x[: 4 * rate] * 10 ** (-QUIETER_DB / 20)).astype(np.float32).tofile(quiet)
            self.inputs[rate] = loud, quiet
        return self.inputs[rate]

    def __call__(self, path):
        rate = int(read_nam(path).get("sample_rate") or RATE)
        loud, quiet = self._inputs(rate)
        with tempfile.TemporaryDirectory(dir=self.tmp.name) as work:
            outs = Path(work) / "loud.f32", Path(work) / "quiet.f32"
            run = subprocess.run([str(NAM_RENDER), str(path), str(rate), str(loud), str(outs[0]), str(quiet), str(outs[1])],
                                 capture_output=True, text=True, timeout=600)
            if run.returncode:
                raise ValueError(run.stderr.strip() or f"nam_render failed ({run.returncode})")
            y, z = (np.fromfile(o, np.float32).astype(np.float64) for o in outs)
        if not np.all(np.isfinite(y)) or np.abs(y).max() < 1e-6:
            raise ValueError("model produced no usable sound")
        # A clean amp follows the 12 dB drop in full; a high-gain one hardly gets quieter.
        a = y[: 4 * rate] - y[: 4 * rate].mean()
        drop = 10 * np.log10(np.mean(a ** 2) / max(np.mean((z - z.mean()) ** 2), 1e-20))
        drive = float(np.clip(1 - drop / QUIETER_DB, 0, 1))
        return np.append(tm.ltas(y[:, None], rate), drive)


def read_nam(path):
    with open(path, encoding="utf-8") as f:
        return json.load(f)


def treble_rolloff(bands):
    """Level at 7-10 kHz relative to 1.5-3 kHz, in dB."""
    def level(lo, hi):
        use = (tm.FREQ >= lo) & (tm.FREQ <= hi)
        return 10 * np.log10((bands[use] * tm.BANDWIDTH[use]).sum() / tm.BANDWIDTH[use].sum() + 1e-20)
    return level(7000, 10000) - level(1500, 3000)


# How much darker than the DI a model must be to count as "includes a cab". Clipping without a
# cab measures about 0 dB, amp-with-cab presets typically -20 dB.
CAB_ROLLOFF_DB = -9.0


def nam_kind(path, bands, di_rolloff):
    """('amp' | 'rig' | 'pedal', guessed?)"""
    gear = str((read_nam(path).get("metadata") or {}).get("gear_type") or "").lower()
    if "cab" in gear:
        return "rig", False
    if gear == "pedal":
        return "pedal", False
    if gear:
        return "amp", False
    return ("rig" if treble_rolloff(bands) - di_rolloff < CAB_ROLLOFF_DB else "amp"), True


def nam_name(path):
    meta = read_nam(path).get("metadata") or {}
    make = " ".join(str(meta.get(k) or "") for k in ("gear_make", "gear_model")).strip()
    return Path(path).stem + (f"  [{make}]" if make else "")


def write_library(path, entries, bands):
    head = json.dumps({"bands": len(tm.FREQ), "lowest_hz": 20.0, "bands_per_octave": 24, "entries": entries},
                      ensure_ascii=False).encode("utf-8")
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(".tmp")
    with open(tmp, "wb") as f:
        f.write(MAGIC + len(head).to_bytes(4, "little") + head)
        f.write(np.asarray(bands, "<f4").tobytes())
    tmp.replace(path)


def main():
    p = argparse.ArgumentParser(description="Measure IRs, NAM models and TONEX presets for the Tone Match plugin.")
    p.add_argument("--irs", action="append", default=[], metavar="DIR", help="folder with cab IRs, repeatable")
    p.add_argument("--nam", action="append", default=[], metavar="DIR", help="folder with NAM models, repeatable")
    p.add_argument("--nam-rigs", action="append", default=[], metavar="DIR", help="folder with NAM models that all include a cab, repeatable")
    p.add_argument("--no-tonex", action="store_true", help="leave out TONEX presets")
    p.add_argument("--tonex-presets", action="append", default=[], metavar="DIR", help="folder with .txp presets (default: your TONEX library)")
    p.add_argument("--di", metavar="FILE", help="your own clean guitar DI (first 30 s are used)")
    p.add_argument("--include", action="append", default=[], metavar="TEXT", help="path must contain TEXT, repeatable")
    p.add_argument("--exclude", action="append", default=[], metavar="TEXT", help="path must not contain TEXT, repeatable")
    p.add_argument("--out", type=Path, default=DEFAULT_OUT, help=f"library file (default {DEFAULT_OUT})")
    p.add_argument("--rebuild", action="store_true", help="measure everything again")
    a = p.parse_args()
    if not (a.irs or a.nam or a.nam_rigs) and a.no_tonex:
        p.error("nothing to scan: name at least one folder")
    for d in a.irs + a.nam + a.nam_rigs + a.tonex_presets:
        if not Path(d).is_dir():
            p.error(f"folder not found: {d}")
    if (a.nam or a.nam_rigs) and not NAM_RENDER.exists():
        p.error(f"{NAM_RENDER.name} is missing next to this script")

    try:
        session = tm.TonexSession(a.di, a.tonex_presets)
    except (OSError, ValueError) as e:
        raise SystemExit(f"Could not read the DI: {e}")
    entries, rows, seen = [], [], set()

    def add(kind, path, name, bands, **extra):
        if path not in seen:
            seen.add(path)
            entries.append({"kind": kind, "path": path, "name": name, **extra})
            rows.append(bands)

    if a.irs:
        paths, bands = tm.scan(a.irs, "ir", a.include, a.exclude, a.rebuild, tm.ir_bands, {".wav"})
        for path, b in zip(paths, bands):
            add("ir", path, Path(path).stem, b)

    guessed = 0
    if a.nam or a.nam_rigs:
        analyse = NamAnalyser(session.di)
        di_rolloff = treble_rolloff(tm.ltas(session.di[:, None].astype(np.float64), RATE))
        for folders, forced in ((a.nam_rigs, "rig"), (a.nam, None)):
            if folders:
                paths, bands = tm.scan(folders, "nam", a.include, a.exclude, a.rebuild, analyse, {".nam"},
                                       session.version, width=len(tm.FREQ) + 1)
                for path, b in zip(paths, bands):
                    kind, guess = (forced, False) if forced else nam_kind(path, b[:-1], di_rolloff)
                    guessed += guess and path not in seen
                    add(kind, path, nam_name(path), b[:-1], drive=round(float(b[-1]), 3))

    if not a.no_tonex:
        if session.folders:
            paths, bands = tm.scan(session.folders, "tonex", a.include, a.exclude, a.rebuild, session.bands,
                                   {".txp"}, session.version, parallel=False)
            for path, b in zip(paths, bands):
                add("tonex", path, Path(path).stem.strip(), b)
        else:
            print("TONEX: no preset folder found, skipped (use --tonex-presets DIR)")

    if not entries:
        raise SystemExit("Nothing usable was found, no library written.")
    write_library(a.out, entries, rows)
    count = Counter(e["kind"] for e in entries)
    print(f"\nLibrary: {a.out}")
    for kind, text in (("ir", "cab IRs"), ("amp", "NAM amps"), ("rig", "NAM full rigs (with cab)"),
                       ("pedal", "NAM pedals (not matched)"), ("tonex", "TONEX presets")):
        if count[kind]:
            print(f"  {count[kind]:6} {text}")
    if guessed:
        print(f"  {guessed} NAM models do not say whether they include a cab; that was judged from their treble roll-off.\n"
              "  If some are listed wrongly, put the ones with a cab in their own folder and use --nam-rigs.")


if __name__ == "__main__":
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    main()
