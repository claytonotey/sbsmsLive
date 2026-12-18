# SBSMS Live 1.2.0

SBSMS Live fits sinusoidal tracks to audio. Change tempo and pitch independently, scrub or reverse a recording, or explore microphone and desktop audio in a live spectrogram. The same CPU engine exports audio and encodes or decodes SBS1 track files.

## Build

Run the commands below from the repository root. The desktop player needs a C++17 compiler, CMake 3.16 or newer and SDL2 development files. For Linux desktop audio capture, install the libpulse development files and pkg-config before configuring. The player can still open files and use SDL capture without libpulse.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
./build/sbsms --help
```

For file processing alone, add `-DSBSMS_UI=OFF` to the first command to omit SDL2 and libpulse. Use `-DSBSMS_NATIVE=OFF` to disable build-machine-specific SIMD flags. To install the CMake build in `~/bin`, run `cmake --install build --prefix "$HOME"`.

On Linux, `./install.sh` is a second way to build the full desktop player directly with g++ and install it in `~/bin`. Check dependencies with `pkg-config --modversion sdl2 libpulse`. The installer replaces `~/bin/sbsms` only after the new executable runs `--help` successfully. Substitute `~/bin/sbsms` for `./build/sbsms` in the examples if you chose this installer.

For a direct Linux build of the file processor with g++ alone, use the commands below. Substitute `./build-cli/sbsms` in the file and codec examples.

```bash
mkdir -p build-cli
g++ -std=c++17 -O3 -march=native -DNDEBUG -pthread main.cpp -o build-cli/sbsms
```

## Choose an input

Replace `input.wav` with a recording of your own. Run one command at a time.

```bash
./build/sbsms --ui input.wav          # Play a file
./build/sbsms --ui                    # Capture the default audio input
./build/sbsms --fb                    # Capture Linux desktop output
```

Live monitoring starts muted. Use **I**, the arrow keys and **Enter** to select an input. **M** toggles mute. For desktop output, raise **RETURN** gradually from zero. Live capture retains 1,024 seconds of track history by default. Set `--history SECONDS` for a shorter buffer or `--rate HZ` to request a capture rate.

## Export audio

```bash
./build/sbsms input.wav slower.wav --stretch 2 --threads 8
./build/sbsms input.wav higher.wav --semitones 5 --formants 0.5
./build/sbsms input.wav reverse.wav --speed -1
```

WAV input and output use the built-in reader and writer. Put `ffmpeg` and `ffprobe` on PATH for MP3, Ogg Vorbis, Opus, FLAC, AAC, M4A/MP4 and AIFF. The output filename selects the format. The first audio stream supplies the input rate. Multichannel sources are mixed to stereo. A successful export replaces any existing destination, so choose a fresh output path.

## Player controls

| Control | Action |
| --- | --- |
| Tab, H | Show the controls screen or toggle the heads-up display |
| Space, M, R | Play or pause, mute, reverse |
| I | Choose a live input |
| Left / Right | Seek 5 seconds, or 0.1 second with Shift |
| Home / End | Jump to the beginning or end. In live mode End clears loop marks, resumes normal speed and follows the latest audio. |
| A, B, L | Mark loop start, mark loop end, toggle repeat |
| Esc | Dismiss a panel or clear loop marks, then exit when the view is clear |
| + / −, Up / Down | Adjust speed or scale, transpose by semitones |
| Shift+F, Backspace | Toggle formant correction or reset speed and pitch |
| F or T | Toggle Follow without seeking |
| G, V | Toggle the grid or open display settings |
| [ / ] | Zoom the timeline in or out |
| 7 / 8, 9 / 0 | Adjust track or spectrum brightness. Hold Shift to adjust contrast. |
| Left-drag, Ctrl+left-drag | Audition a point or scrub relative to the playhead |
| Right-drag | Pan horizontally or zoom vertically |
| Middle-drag | Change speed and pitch together. Hold Ctrl to snap to harmonic ratios. |

### Linux desktop output

Play some audio, then run `./build/sbsms --fb`. The player queries the default output and opens its actual stereo monitor through libpulse. This works independently of SDL's playback driver. The player does not change your default microphone or route other applications.

The terminal and title show the monitor name and report **Signal detected** when the first audio arrives. The spectrogram works with **RETURN** at zero. The original application remains audible. Raise **RETURN** to hear the processed audio. Its gain is linear from 0 to 1. Double-click the slider to zero it. **M** mutes and restores the current setting.

```bash
./build/sbsms --fb --stretch 1.5 --return 0.10
```

This starts with a 10% return and makes each phrase 1.5 times as long. When SBSMS plays into the monitored output, its own return gets captured again. Start low.

If the terminal says **Waiting for audio**, compare the monitor with the output used by the playing application. List the names with `pactl list short sinks`. To monitor a particular output, pass its second-column name to `--fb-sink`. Use the sink name without adding a monitor suffix. This option selects the capture source only. SDL playback follows its normal output route.

**SCALE** is a linear duration multiplier from 0.50× to 2.00×. At 1× playback follows the original timing. At 2× a phrase takes twice as long. Double-click for 1×. FWD/REV selects direction. Horizontal middle-drag changes the same scale (right plays faster). Vertical drag changes pitch. A shorter-than-original duration needs buffered history. At the live edge the player can only consume new audio as it arrives. Seek back to hear faster playback at the chosen scale.

To sample a newly selected output, press **I**, choose **System output (loopback)**, and press Enter. This rechecks the default output unless you specified a fixed sink. Changing inputs clears the history and resets RETURN to zero. Ordinary `./build/sbsms --ui` still opens your usual capture input.

### Follow and overlays

The HUD shows the current mode, mapping, sample rate, Follow state, source time, visible track count at the cursor and estimated source tone. In live mode it reports how far the playhead trails the latest analyzed audio. For files it shows the visible time span. The bottom strip shows the output gain after mute.

Follow keeps the playhead visible in both directions while dragging the middle button or a slider. In LIVE, holding a point on the plot sustains that sample while new columns scroll in. Moving the pointer selects from the currently visible timeline. Release to resume from the selected sample. Selecting an older passage outside the plot shows that passage. A horizontal right-drag pans the plot and leaves Follow off. A vertical right-drag zooms without switching Follow off.

### Cursor and loops

Left-click the plot or overview bar to jump to a time. **Ctrl + left-drag** starts at the current playhead wherever you press. Drag right to move forward or left to rewind. The plot uses the visible time span, so zoom in for fine adjustments. The overview uses the whole timeline. Both gestures audition the sound while held and resume the previous play or pause state on release.

Files repeat in full by default. Press **A** at the start of a passage, then **B** at its end, during playback or while scrubbing. The overview marks both ends and highlights the range. Playback wraps at those exact source positions in either direction. **L** toggles repeat and keeps the marks. **Esc** clears both marks in one press and restores the full timeline with the current repeat setting. With the marks and panels already cleared, Esc closes the player.

Live capture follows the input until you mark a recorded passage with A and B. **End** clears the marks and returns to live input. Marks expire when the recording rolls past them.

Middle-drag right to increase signed tempo and up to raise pitch. Both axes work together. Hold Ctrl to snap tempo to a ratio of 1, 2, 3, 4, 5, 6 or 8. Reverse keeps its sign and zero holds. Pitch snaps the currently heard note onto just intervals above the recent tonal center. The local note and center are estimated from the stored partials and held for the gesture. Silence uses relative intervals above unison. Releasing Ctrl restores the continuous coordinates.

OCTAVE selects a whole octave from −3 to +3. PITCH adds a continuous offset from −12 to +12 semitones. For example, OCTAVE +1 and PITCH −5 transpose the output up seven semitones. Hold Shift while dragging PITCH or freely middle-dragging to snap to the nearest semitone. Double-click either slider to zero just that offset. Backspace resets both offsets and speed.

## Analysis and playback

**Mapping G is the default** for exports, file playback, capture and `--fb`. Use `--mapping F` to return to 1.1.4. Use `--mapping E` for 1.1.3. Mapping A retains the original windows and reference projection.

Ten native window sets feed one 8,192-cell spectrum on a fixed 360 Hz clock. Every 2.78 ms all bands contribute one observation to peak assignment and oscillator fitting. All tracks share a frequency axis and keep their ID across window boundaries. F preserves E's bass and midrange analysis, calibrated crossovers, short attack windows and 50 ms input buffer.

### Cymbal tails and quiet treble

An entire band can remain audible after its individual peaks fall below the cutoff set by a loud bass note. G keeps the long analysis windows and adds a lower threshold for quiet treble peaks. The threshold depends on nearby peaks, with the influence of adjacent 400 Hz regions tapered at the edges. This starts at 1.8 kHz and takes full effect in the treble. Longer anti-alias filters help keep images of low notes below the new threshold.

Foreground tracks still get the full gain fit. Quiet background tracks can start in the gaps and receive one gain correction in the final pass. Two nearby peaks can both start when they are locally prominent and the next observations confirm their frequencies and levels. Once active, tracks may cross. A 3 dB margin lets a quiet track continue as the sound decays. All voices are measured oscillators. This adds no noise generator or sampled audio layer.

G retains the 360 Hz observation rate, 50 ms analysis buffer and 512-track ceiling. More active tracks can increase CPU use and history memory. For comparison, use the same source recording for both exports.

```bash
./build/sbsms input.wav output-F-2x.wav --mapping F --stretch 2 --threads 8
./build/sbsms input.wav output-G-2x.wav --mapping G --stretch 2 --threads 8
```

Compare a bright transient, its decay and a passage where quiet treble overlaps loud bass.

### Tracking windows

F and G use about 64 ms of audio in the three upper tracking windows. Here are the settings at 48 kHz. The last column gives the spacing between native FFT bins, which is finer than the separation needed to distinguish two tones.

| Frequency | E duration | F and G duration | F and G long FFT | F and G bin spacing |
| --- | ---: | ---: | ---: | ---: |
| 2–4.3 kHz | 42.7 ms | 64 ms | 1,024 | 11.72 Hz |
| 4.3–8 kHz | 42.7 ms | 64 ms | 1,024 | 11.72 Hz |
| 8–20 kHz | 21.3 ms | 64 ms | 2,048 | 11.72 Hz |

Only the long transform grows. The three short transforms in each band retain 512 points. A Blackman window reduces sidelobes around loud partials. Complex interpolation locates peaks between bins. The treble analyzer centers on the nearest native sample and corrects the phase back to the tracking tick. This keeps high frequencies from changing level as the tick moves between samples. The detection threshold follows the window bandwidth to retain diffuse treble. There is no added treble EQ. Dense sounds can use more oscillators, CPU time and history memory. The 512-track limit stays in effect.

### Tracking and display

When two established tracks approach one another in mapping E, F or G, the tracker checks a short segment of the captured signal against two moving sinusoids. Each can change frequency and level through the encounter. Stereo channels have independent complex gains. The fitted frequencies, phases and levels update the same two tracks if the samples distinguish both voices. A pair with nearly indistinguishable frequencies can fit the waveform by assigning large gains that cancel. The tracker rejects that update when the two oscillators are nearly collinear and their individual energies together exceed four times the locally observed energy. When the measurement is ambiguous, ordinary peak assignment and the existing crossing predictor take over. The fit uses samples within the 50 ms input buffer. Mapping A retains the reference tracker.

The UI accumulates peak power from those same spectra into 20 columns per second of source audio. The track overlay displays the fitted oscillator amplitudes. File playback keeps the full fitted history. Live capture uses a rolling history, initially 1,024 seconds. Microphone monitoring starts muted.

The foreground gain fit defaults to nine knots and three blocked passes. The compile-time definitions `SBSMS_GAIN_KNOTS` and `SBSMS_GAIN_PASSES` also permit the lighter 5×1 and 5×2 settings. Set them consistently for every translation unit. The CPU worker count includes the processing thread.

## Tests

The codec test uses FFmpeg and ffprobe to generate and inspect temporary fixtures. The treble test checks FFT accuracy, close tones and quiet decay under loud bass. The Follow test requires SDL2 and checks scrolling and history rollover.

```bash
bash tests/codec.sh ./build/sbsms
g++ -std=c++17 -O2 -march=native -pthread tests/treble.cpp -o build/treble-test && ./build/treble-test
g++ -std=c++17 -O2 tests/follow.cpp $(pkg-config --cflags --libs sdl2) -o build/follow-test && ./build/follow-test
```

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
| `track_codec.h` | SBS1 track encoding and decoding |

To embed the processor, include `engine.h` and use the `sbsms_live` namespace. Use `Engine<float, Ch>(rate, config, automation, sink)` for continuous output. Use `Engine<float, Ch>(rate, config, history)` with a `TrackHistory<Ch>` for independent playback cursors. Call `finish()` to flush the final partial interval. Each `TrackPlayer<Ch>` owns its own playback position and oscillator phases.

## Native track codec (1.2.0)

Encode source audio into a lossy SBS1 container and decode directly with the
existing oscillator player. Decoding skips FFT and track re-analysis.

```sh
./build/sbsms --encode input.wav                        # input.sbs
./build/sbsms --encode input.wav input-128.sbs --codec-bitrate 128 --threads 8
./build/sbsms input.wav --encode input-all.sbs --codec-bitrate 0
./build/sbsms --decode input-128.sbs                    # input-128.decoded.wav
./build/sbsms input-128.sbs stretched.wav --stretch 2 --pitch 0.8
./build/sbsms input-128.sbs reverse-decoded.wav --speed -1
```

The codec defaults to a 256 kbps average target, 16-bit absolute mel frequency, 9-bit
mu-law amplitude (mu=4095, block gain scaling), 3-bit fine phase correction
with a zero symbol and a 7-bit escape, and a gain-knot tolerance of 2
mu-law quantizer steps. The higher-precision 8-bit phase anchor is used for
births and block restarts. Stereo uses independent gain and phase corrections
and a shared frequency trajectory. The codec carries reconstructed predictors
rather than unquantized ones.

`--codec-bitrate 0` keeps every analyzed curve. Quantization remains lossy.
`--codec-gain-bits 6..12`, `--codec-frequency-bits 12..18`,
`--codec-phase-bits 2..5`, `--codec-tolerance 0..32` tune distortion.
With a nonzero target, the encoder ranks complete track lifetimes by mean
fitted gain energy and trial-encodes selected subsets to constrain the file
size. The target applies to the whole file and offers no constant-bitrate guarantee.
The ranking uses energy without psychoacoustic masking. Very short or silent clips may exceed tiny targets due to
headers. Dense noisy content can lose significant energy/detail at low rates.
The predictor advances at the existing 360 Hz. Interior amplitude knots are
pruned adaptively and coded by a recursive residual tree. No PCM residual
or noise synthesis is stored.

SBS1 v1 stores a 23-byte little-endian header, then independent one-second
blocks. Each block contains a tick count, gain scale exponent, byte length,
CRC32 and a bitpacked payload. Per-tick tracks are linked by differential
parent slots. Frequency and gain differences use bounded Rice codes. All
predictors reset at block boundaries. Blocks are independently framed but
there is no on-disk seek table yet. Native track decode supports forward,
reverse, and pitch/stretch via the existing TrackPlayer. Formant envelopes
are omitted. Version 1.2.0 does not support formant correction or direct SDL
playback of `.sbs` files. Both analysis and decode retain
the complete track history in RAM. Audio export is staged before replacing
the destination. Keep backups of existing destinations.
