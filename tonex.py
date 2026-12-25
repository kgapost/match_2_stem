"""
Plays a guitar DI through TONEX presets without opening TONEX (used by tone_match.py).

A .txp preset file is the same block of text that TONEX keeps in its own plugin state, so a
preset is selected by putting the file, unmodified, into that state. Preset files are only read.

Needs: python -m pip install pedalboard
"""
import ctypes
import re
import time
from pathlib import Path

import numpy as np

VST3 = Path(r"C:\Program Files\Common Files\VST3\TONEX.vst3\Contents\x86_64-win\TONEX.vst3")
PRESET_DIRS = [Path.home() / "OneDrive" / "Documents" / "IK Multimedia" / "TONEX" / "Library" / "Presets",
               Path.home() / "Documents" / "IK Multimedia" / "TONEX" / "Library" / "Presets"]
RATE = 48000
PRESET_TEXT = re.compile(rb"\d+\.[A-Za-z0-9.+]{1000,}")
COMPONENT = re.compile(rb"(<IComponent>)(.*?)(</IComponent>)", re.S)

# JUCE writes binary data as "<byte count>.<6 bits per character>".
ALPHABET = b".ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+"
LOOKUP = np.zeros(256, np.uint8)
LOOKUP[np.frombuffer(ALPHABET, np.uint8)] = np.arange(64)


def decode(text):
    size, chars = text.split(b".", 1)
    values = LOOKUP[np.frombuffer(chars, np.uint8)]
    bits = ((values[:, None] >> np.arange(6)) & 1).astype(np.uint8).ravel()
    return np.packbits(bits, bitorder="little").tobytes()[:int(size)]


def encode(data):
    bits = np.unpackbits(np.frombuffer(data, np.uint8), bitorder="little")
    bits = np.pad(bits, (0, -len(bits) % 6)).reshape(-1, 6)
    values = (bits * (1 << np.arange(6))).sum(axis=1)
    return str(len(data)).encode() + b"." + np.frombuffer(ALPHABET, np.uint8)[values].tobytes()


def default_di():
    """Synthetic guitar DI (plucked-string model): power chords, single notes and palm mutes."""
    rng = np.random.default_rng(7)
    out = []

    def pluck(freq, seconds, damping):
        period = int(round(RATE / freq))
        loop = rng.uniform(-1, 1, period)
        for _ in range(3):  # soften the pick attack
            loop = 0.5 * loop + 0.5 * np.roll(loop, 1)
        note, pos = np.empty(int(seconds * RATE)), 0
        while pos < len(note):
            n = min(period, len(note) - pos)
            note[pos:pos + n] = loop[:n]
            pos += n
            loop = damping * (0.5 * loop + 0.5 * np.roll(loop, 1))
        return note

    for root in (82.41, 98.0, 110.0, 123.47, 146.83, 73.42):
        out.append(sum(pluck(root * k, 1.0, 0.997) for k in (1, 1.4983, 2)))
        out.extend(sum(pluck(root * k, 0.18, 0.93) for k in (1, 1.4983)) for _ in range(2))
        out.append(pluck(root * 3, 0.4, 0.997))
    x = np.concatenate(out)
    return (x / np.abs(x).max() * 10 ** (-9 / 20)).astype(np.float32)


class Tonex:
    def __init__(self):
        if not VST3.exists():
            raise RuntimeError(f"TONEX plugin not found at {VST3}")
        try:
            import pedalboard
        except ImportError:
            raise RuntimeError("the pedalboard package is missing: python -m pip install pedalboard")
        self.plugin = pedalboard.load_plugin(str(VST3))
        # TONEX finishes starting up only while Windows messages are being handled.
        limit = time.time() + 30
        while not self._current():
            if time.time() > limit:
                raise RuntimeError("TONEX did not start. Check that it opens normally in your DAW.")
            self._messages(0.1)

    @staticmethod
    def _messages(seconds):
        from ctypes import wintypes
        user32, msg, end = ctypes.windll.user32, wintypes.MSG(), time.time() + seconds
        while time.time() < end:
            while user32.PeekMessageW(ctypes.byref(msg), None, 0, 0, 1):
                user32.TranslateMessage(ctypes.byref(msg))
                user32.DispatchMessageW(ctypes.byref(msg))
            time.sleep(0.005)

    def _current(self):
        """(whole state, decoded component block, position of the preset text in it), or None."""
        raw = self.plugin.raw_state
        part = COMPONENT.search(raw)
        data = decode(part.group(2)) if part else b""
        text = PRESET_TEXT.search(data)
        return (raw, part, data, text) if text else None

    def load(self, path):
        preset = PRESET_TEXT.match(Path(path).read_bytes())
        if not preset:
            raise ValueError("not a TONEX preset file")
        raw, part, data, text = self._current()
        if len(preset.group()) != text.end() - text.start():
            raise ValueError("preset was saved by a different TONEX version; open and re-save it in TONEX")
        data = data[:text.start()] + preset.group() + data[text.end():]
        body = (raw[8:part.start(2)] + encode(data) + raw[part.end(2):]).rstrip(b"\0")
        self.plugin.raw_state = b"VC2!" + len(body).to_bytes(4, "little") + body + b"\0"
        self._messages(0.05)

    def render(self, path, di):
        """Stereo output (frames x 2) of the preset playing `di` (mono, 48 kHz)."""
        self.load(path)
        quiet = np.zeros(RATE // 2, np.float32)  # lets the previous preset's reverb die away
        x = np.concatenate([quiet, di.astype(np.float32), quiet])
        y = self.plugin(np.stack([x, x]), RATE, reset=False)
        return np.asarray(y, np.float64).T[len(quiet):]
