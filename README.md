# Philharmonia Cello

A JACK Audio Connection Kit cello instrument. Receives MIDI input, plays pre-recorded Philharmonia cello samples, and outputs audio through JACK.

## Dependencies

- JACK2 (`libjack-jackd2-dev`)
- libsndfile (`libsndfile1-dev`)
- CMake 3.21+

On Ubuntu/Debian:
```bash
sudo apt-get install libjack-jackd2-dev libsndfile1-dev
```

## Build

```bash
cmake -B cmake-build-debug
cmake --build cmake-build-debug
```

## Run

Run from the project root so the default sample path resolves:

```bash
./cmake-build-debug/jack_cello
# or with an explicit path to the arco-normal directory:
./cmake-build-debug/jack_cello sources/arco-normal
```

Then connect the ports in qjackctl or with `jack_connect`:
- **midi_in** — connect your MIDI keyboard or sequencer
- **audio_out** — connect to your audio output or DAW input

Samples are 44100 Hz mono. A warning is printed if JACK is running at a different rate.

## How it works

On startup all WAV samples are loaded into memory — there is no disk I/O during playback.

**MIDI → sample selection:**

| Velocity  | Loudness    |
|-----------|-------------|
| 0 – 25    | pianissimo  |
| 26 – 51   | piano       |
| 52 – 76   | mezzo-piano |
| 77 – 102  | forte       |
| 103 – 127 | fortissimo  |

All five loudness levels from the sample library are used directly. If a level is missing for a given note, the nearest available level is substituted at load time.

**Note lifecycle:**
- **Note-on** — sample starts with a short 5 ms gain ramp to avoid a click transient.
- **Sustain** — sample plays at full gain until note-off or end of sample.
- **Note-off** — 40 ms fade-out instead of a hard cut.

Polyphony is unlimited — all 128 MIDI notes can play simultaneously.

## Sample library

Philharmonia cello samples from https://philharmonia.co.uk/resources/sound-samples/, organised under `sources/`:

```
sources/
  arco-normal/          ← primary playing mode (used for playback)
    025/                  0.25 s samples
    05/                   0.5 s samples
    1/                    1 s samples
    15/                   1.5 s samples  ← preferred (longest)
    phrase/               crescendo-decrescendo phrases
      {note}/
        {loudness}.wav
  arco-au-talon/
  arco-legato/
  pizz-normal/
  ...                   (19 modes total)
```

Coverage of notes and loudness levels for `arco-normal` is documented in `docs/arco-normal-coverage.md`.

The longest available sample is preferred for each note so that held notes sound natural; playback stops on note-off regardless of remaining sample length.
