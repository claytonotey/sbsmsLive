# SBSMS Live 1.2.0

SBSMS analyzes audio into sinusoidal tracks. The SDL2 player can seek, scrub, reverse and change pitch or speed using the fitted track history. The same executable exports audio files.

## Install

### Native Linux build with output capture

The installer builds with g++ in C++17 mode, SDL2 and libpulse, then replaces `~/bin/sbsms` only after the new executable has started successfully with `--help`. Both libraries need development files and pkg-config metadata. Check them with `pkg-config --modversion sdl2 libpulse`. FFmpeg enables compressed audio formats.

```bash
mkdir -p ~/src/sbsms && cd ~/src/sbsms && tar -xzf ~/Downloads/sbsms-desktop-1.2.0.tar.gz && ./sbsms-desktop-1.2.0/install.sh
```

Use `~/bin/sbsms` directly if an earlier copy appears first in your PATH. Run `type -a sbsms` to check.

### CMake

The SDL player also builds without libpulse. Linux loopback needs libpulse at configure time. CMake prints a warning if it cannot enable it.

```bash
mkdir -p ~/src/sbsms && cd ~/src/sbsms && tar -xzf ~/Downloads/sbsms-desktop-1.2.0.tar.gz && CXX=g++ cmake -S sbsms-desktop-1.2.0 -B build-desktop-1.2.0 -DCMAKE_BUILD_TYPE=Release -DSBSMS_UI=ON -DCMAKE_INSTALL_PREFIX="$HOME" && cmake --build build-desktop-1.2.0 --parallel && cmake --install build-desktop-1.2.0
```

## Run

```bash
~/bin/sbsms --ui
```

Append a filename to open it in the player. For a 2× file export, run `~/bin/sbsms Mix.wav Mix-1.2.0-2x.wav --stretch 2 --threads 8`.

### Capture the desktop output on Linux

Play some audio, then run `~/bin/sbsms --fb`. The player queries the default output and opens its actual stereo monitor through libpulse. This works independently of SDL's playback driver. The player does not change your default microphone or route other applications.

The terminal and title show the monitor name and report **Signal detected** when the first audio arrives. The spectrogram works with **RETURN** at zero. The original application remains audible. Raise **RETURN** to hear the processed audio. Its gain is linear from 0 to 1. Double-click the slider to zero it. **M** mutes and restores the current setting.

```bash
~/bin/sbsms --fb --stretch 1.5 --return 0.10
```

This starts with a 10% return and makes each phrase 1.5 times as long. When SBSMS plays into the monitored output, its own return gets captured again. Start low.

If the terminal says **Waiting for audio**, compare the monitor with the output used by the playing application. List the names with `pactl list short sinks`. To monitor a particular output, pass its second-column name to `--fb-sink`. Use the sink name without adding a monitor suffix. This option selects the capture source only. SDL playback follows its normal output route.

**SCALE** is a linear duration multiplier from 0.50× to 2.00×. At 1× playback follows the original timing. At 2× a phrase takes twice as long. Double-click for 1×. FWD/REV selects direction. Horizontal middle-drag changes the same scale (right plays faster); vertical drag changes pitch. A shorter-than-original duration needs buffered history. At the live edge the player can only consume new audio as it arrives. Seek back to hear faster playback at the chosen scale.

To sample a newly selected output, press **I**, choose **System output (loopback)**, and press Enter. This rechecks the default output unless you specified a fixed sink. Changing inputs clears the history and resets RETURN to zero. Ordinary `sbsms --ui` still opens your usual capture input.

## Analysis and playback

**Mapping G is the default** for exports, file playback, capture and `--fb`. Use `--mapping F` to return to 1.1.4. Use `--mapping E` for 1.1.3. Mapping A retains the original windows and reference projection.

Ten native window sets feed one 8,192-cell spectrum on a fixed 360 Hz clock. Every 2.78 ms all bands contribute one observation to peak assignment and oscillator fitting. All tracks share a frequency axis and keep their ID across window boundaries. F preserves E's bass and midrange analysis, calibrated crossovers, short attack windows and 50 ms input buffer.

### Cymbal tails in 1.1.5

An entire band can remain audible after its individual peaks fall below the cutoff set by a loud bass note. G keeps the long analysis windows and adds a lower threshold for quiet treble peaks. The threshold depends on nearby peaks, with the influence of adjacent 400 Hz regions tapered at the edges. This starts at 1.8 kHz and takes full effect in the treble. Longer anti-alias filters help keep images of low notes below the new threshold.

Foreground tracks still get the full gain fit. Quiet background tracks can start in the gaps and receive one gain correction in the final pass. Two nearby peaks can both start when they are locally prominent and the next observations confirm their frequencies and levels. Once active, tracks may cross. A 3 dB margin lets a quiet track continue as the sound decays. All voices are measured oscillators. This adds no noise generator or sampled audio layer.

G retains the 360 Hz observation rate, 50 ms analysis buffer and 512-track ceiling. More active tracks can increase CPU use and history memory. For comparison, run these commands from the directory containing the source recording.

```bash
~/bin/sbsms Mix.wav Mix-F-2x.wav --mapping F --stretch 2 --threads 8
~/bin/sbsms Mix.wav Mix-G-2x.wav --mapping G --stretch 2 --threads 8
```

Listen near 2m11.5s and 3m20s in the original recording. At 2× duration these are 4m23s and 6m40s. The first passage has a bright attack followed by a decay. In the second, quieter treble continues under loud low notes.

### Tracking windows

F and G use about 64 ms of audio in the three upper tracking windows. Here are the settings at 48 kHz. The last column gives the spacing between native FFT bins, which is finer than the separation needed to distinguish two tones.

| Frequency | E duration | F and G duration | F and G long FFT | F and G bin spacing |
| --- | ---: | ---: | ---: | ---: |
| 2–4.3 kHz | 42.7 ms | 64 ms | 1,024 | 11.72 Hz |
| 4.3–8 kHz | 42.7 ms | 64 ms | 1,024 | 11.72 Hz |
| 8–20 kHz | 21.3 ms | 64 ms | 2,048 | 11.72 Hz |

Only the long transform grows. The three short transforms in each band retain 512 points. A Blackman window reduces sidelobes around loud partials. Complex interpolation locates peaks between bins. The treble analyzer centers on the nearest native sample and corrects the phase back to the tracking tick. This keeps high frequencies from changing level as the tick moves between samples. The detection threshold follows the window bandwidth to retain diffuse treble. There is no added treble EQ. Dense sounds can use more oscillators, CPU time and history memory. The 512-track limit stays in effect.

The standalone checks cover window support, FFT accuracy, 10,000 Hz alone or with 10,040 Hz in mono and stereo, and quiet tones and broadband decay under a strong bass note at 2× duration. Run them from the source directory.

```bash
g++ -std=c++17 -O2 -march=native -pthread tests/treble.cpp -o treble-test && ./treble-test
```

### Tracking and display

When two established tracks approach one another in mapping E, F or G, the tracker checks a short segment of the captured signal against two moving sinusoids. Each can change frequency and level through the encounter. Stereo channels have independent complex gains. The fitted frequencies, phases and levels update the same two tracks if the samples distinguish both voices. A pair with nearly indistinguishable frequencies can fit the waveform by assigning large gains that cancel. The tracker rejects that update when the two oscillators are nearly collinear and their individual energies together exceed four times the locally observed energy. When the measurement is ambiguous, ordinary peak assignment and the existing crossing predictor take over. The fit uses samples within the 50 ms input buffer. Mapping A retains the reference tracker.

The UI accumulates peak power from those same spectra into 20 columns per second of source audio. The track overlay displays the fitted oscillator amplitudes. File playback keeps the full fitted history. Live capture uses a rolling history, initially 1,024 seconds. Microphone monitoring starts muted.

### Follow and overlays in 1.1.7

| Key | Action |
| --- | --- |
| Tab | Show or hide the controls screen. Esc or a click closes it. Audio keeps running. |
| H | Toggle the heads-up display. It starts hidden. |
| F | Toggle Follow without seeking or changing speed. T also works. |
| Shift+F | Bypass or restore the last nonzero formant setting. |
| End | Return to the latest live audio at normal speed and enable Follow. |

The HUD shows the current mode, mapping, sample rate, Follow state, source time, visible track count at the cursor and estimated source tone. In live mode it reports how far the playhead trails the latest analyzed audio. For files it shows the visible time span. The bottom strip shows the output gain after mute.

Follow keeps the playhead visible in both directions while dragging the middle button or a slider. In LIVE, holding a point on the plot sustains that sample while new columns scroll in. Moving the pointer selects from the currently visible timeline. Release to resume from the selected sample. Selecting an older passage outside the plot shows that passage. A horizontal right-drag pans the plot and leaves Follow off. A vertical right-drag zooms without switching Follow off.

To check scrolling and history rollover from the source directory, run `g++ -std=c++17 -O2 tests/follow.cpp $(pkg-config --cflags --libs sdl2) -o follow-test && ./follow-test`.

### Cursor and loops

Left-click the plot or overview bar to jump to a time. **Ctrl + left-drag** starts at the current playhead wherever you press. Drag right to move forward or left to rewind. The plot uses the visible time span, so zoom in for fine adjustments. The overview uses the whole timeline. Both gestures audition the sound while held and resume the previous play or pause state on release.

Files repeat in full by default. Press **A** at the start of a passage, then **B** at its end, during playback or while scrubbing. The overview marks both ends and highlights the range. Playback wraps at those exact source positions in either direction. **L** toggles repeat and keeps the marks. **Esc** clears both marks in one press and restores the full timeline with the current repeat setting. With the marks and panels already cleared, Esc closes the player.

Live capture follows the input until you mark a recorded passage with A and B. **End** clears the marks and returns to live input. Marks expire when the recording rolls past them.

Middle-drag right to increase signed tempo and up to raise pitch. Both axes work together. Hold Ctrl to snap tempo to a ratio of 1, 2, 3, 4, 5, 6 or 8. Reverse keeps its sign and zero holds. Pitch snaps the currently heard note onto just intervals above the recent tonal center. The local note and center are estimated from the stored partials and held for the gesture. Silence uses relative intervals above unison. Releasing Ctrl restores the continuous coordinates.

OCTAVE selects a whole octave from −3 to +3. PITCH adds a continuous offset from −12 to +12 semitones. For example, OCTAVE +1 and PITCH −5 transpose the output up seven semitones. Hold Shift while dragging PITCH or freely middle-dragging to snap to the nearest semitone. Double-click either slider to zero just that offset. Backspace resets both offsets and speed.

The foreground gain fit defaults to nine knots and three blocked passes. The compile-time definitions `SBSMS_GAIN_KNOTS` and `SBSMS_GAIN_PASSES` also permit the lighter 5×1 and 5×2 settings. Set them consistently for every translation unit. The CPU worker count includes the processing thread.

## Source layout

| File | Responsibility |
| --- | --- |
| `main.cpp`, `app.h` | Command-line options, export and player entry |
| `harmony.h` | Local note estimate and ratio snapping for the player |
| `dsp.h` | Source clock, audio ring, workers and common track types |
| `analysis.h` | Native windows, FFTs, global spectrum, peak assignment and formant measurement |
| `pair_fit.h` | Local two-voice frequency and gain estimates for ambiguous peaks |
| `synthesis.h` | Oscillator trajectories, trial gain fit and SIMD mixing |
| `engine.h` | Streaming engine, fitted history and forward/reverse playback |
| `monitor.h` | Linux desktop monitor selection and stereo capture |
| `overlays.h` | Controls screen and cursor readout |
| `player.cpp`, `display.h` | Capture, audition, gestures and rendering |
| `audio_file.h` | WAV, FFmpeg codecs and staged output |

To embed the processor, include `engine.h` and use the `sbsms_live` namespace. Use `Engine<float, Ch>(rate, config, automation, sink)` for continuous output. Use `Engine<float, Ch>(rate, config, history)` with a `TrackHistory<Ch>` for independent playback cursors. Call `finish()` to flush the final partial interval. Each `TrackPlayer<Ch>` owns its own playback position and oscillator phases.

## Native track codec (1.2.0)

Encode source audio into a lossy SBS1 container and decode directly with the
existing oscillator player (no FFT or track re-analysis on decode):

```sh
sbsms --encode Mix.wav                        # Mix.sbs
sbsms --encode Mix.wav Mix-128.sbs --codec-bitrate 128 --threads 8
sbsms Mix.wav --encode Mix-all.sbs --codec-bitrate 0
sbsms --decode Mix-128.sbs                    # Mix-128.decoded.wav
sbsms Mix-128.sbs stretched.wav --stretch 2 --pitch 0.8
sbsms Mix-128.sbs reverse.wav --speed -1
```

Defaults: 256 kbps average target, 16-bit absolute mel frequency, 9-bit
mu-law amplitude (mu=4095, block gain scaling), 3-bit fine phase correction
with a zero symbol and a 7-bit escape, and a gain-knot tolerance of 2
mu-law quantizer steps. The higher-precision 8-bit phase anchor is used for
births and block restarts. Stereo uses independent gain and phase corrections
and a shared frequency trajectory. The codec carries reconstructed predictors
rather than unquantized ones.

`--codec-bitrate 0` keeps every analyzed curve; quantization is still lossy.
`--codec-gain-bits 6..12`, `--codec-frequency-bits 12..18`,
`--codec-phase-bits 2..5`, `--codec-tolerance 0..32` tune distortion.
With a nonzero target, the encoder ranks complete track lifetimes by mean
fitted gain energy and trial-encodes selected subsets to constrain the file
size. This is a whole-file average, not a CBR guarantee or a psychoacoustic
masking model. Very short or silent clips may exceed tiny targets due to
headers. Dense noisy content can lose significant energy/detail at low rates.
The predictor advances at the existing 360 Hz; interior amplitude knots are
pruned adaptively and coded by a recursive residual tree. No PCM residual
or noise synthesis is stored.

SBS1 v1 stores a 23-byte little-endian header, then independent one-second
blocks (last may be short): tick count, gain scale exponent, byte length,
CRC32 and a bitpacked payload. Per-tick tracks are linked by differential
parent slots; frequency and gain differences use bounded Rice codes. All
predictors reset at block boundaries. Blocks are independently framed but
there is no on-disk seek table yet. Native track decode supports forward,
reverse, and pitch/stretch via the existing TrackPlayer. Formant envelopes
are not serialized; formant correction and direct SDL playback of .sbs are
not supported in this first codec release. Both analysis and decode retain
the complete track history in RAM. Audio export is staged before replacing
the destination; keep backups of existing destinations.
