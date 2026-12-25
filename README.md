# Match 2 Stem

Finds which guitar cab and amp in your collection sound closest to a guitar stem.

Give it a guitar track from a song you like. It searches your cab impulse responses (IRs), NAM amp models and
TONEX presets, and lists the best matches. A plugin then loads the cab and amp so you can play through them.

## How it matches

Every speaker cab has its own small peaks and dips, a bit like a fingerprint. EQ can easily make a cab brighter or
warmer, but it can't easily copy that fingerprint. So the cab search ignores overall brightness and warmth, and
compares only the fingerprint.

The amp is then chosen by how close the whole sound gets, allowing for a little EQ (±2 dB by default).

## How to use it

Windows only. First [build it](#build), then:

**1. Scan your collection.** This measures your files and saves the results in a library file.

```powershell
pip install numpy pedalboard
python scan_library.py --irs "C:\my IRs" --nam "C:\my NAM models"
```

TONEX presets are included if TONEX is installed. If not, add `--no-tonex`. Run the scan again when you add files.

**2. Match in your DAW.** Put the Tone Match plugin on a clean guitar (DI) track and drop a stem on its window.
It loads the best cab and amp. Click any other result to try it.

There is also `tone_match.py`, which matches from the command line without the plugin.

## Good to know

- Use a stem with only guitar in it, and more than a few seconds long.
- It can't tell how distorted the amp is, so set the drive menu by ear.
- The graph shows the EQ it applies: highpass, low shelf, bell, high shelf and lowpass. You can switch it off.
- Turn on **Design** to get the cab even closer: play for about 10 seconds, and it designs a low shelf, a wide bell and a
  high shelf (up to 2 dB each) for what it hears. Press **Listen** again after changing your amp or guitar.
- TONEX presets are listed, but you have to open them in TONEX. Put TONEX before this plugin to use the EQ on it.
- So far it has been tested on made-up stems, not on real songs.

## Build

You need Visual Studio 2022 Build Tools (C++), [JUCE 9.0.7](https://github.com/juce-framework/JUCE) and
[NeuralAmpModelerCore 0.6.2](https://github.com/sdatkinson/NeuralAmpModelerCore), cloned with `--recursive` so that it
includes Eigen.

```powershell
.\plugin\build.ps1 -Juce C:\src\JUCE -Nam C:\src\NeuralAmpModelerCore -Eigen C:\src\NeuralAmpModelerCore\Dependencies\eigen
```

From `C:\tmbuild`, copy `nam_render.exe` next to `scan_library.py`, and `ToneMatch_artefacts\Release\VST3\Tone Match.vst3`
to `C:\Program Files\Common Files\VST3`. The plugin needs a processor with AVX2 (most since 2015).

JUCE is free under the AGPLv3 licence. If you share the built plugin, you must share its source code too.
