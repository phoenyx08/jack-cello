#include <jack/jack.h>
#include <jack/midiport.h>
#include <sndfile.h>

#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <unistd.h>

// ---------------------------------------------------------------------------
// Types
// ---------------------------------------------------------------------------

enum Loudness {
    PIANISSIMO  = 0,
    PIANO       = 1,
    MEZZO_PIANO = 2,
    FORTE       = 3,
    FORTISSIMO  = 4,
    LOUDNESS_COUNT = 5
};

struct Sample {
    std::vector<float> frames;
    bool valid() const { return !frames.empty(); }
};

// ~5 ms fade-in on note-on prevents transient click without masking natural attack
// ~40 ms fade-out on note-off prevents hard-stop click
static constexpr float ATTACK_RATE  = 1.0f / 220;   // 5 ms at 44100 Hz
static constexpr float RELEASE_RATE = 1.0f / 1764;  // 40 ms at 44100 Hz

enum class VoiceState : uint8_t { INACTIVE, ATTACK, SUSTAIN, RELEASE };

struct Voice {
    const Sample* sample = nullptr;
    size_t        pos    = 0;
    float         gain   = 0.0f;
    VoiceState    state  = VoiceState::INACTIVE;
};

// ---------------------------------------------------------------------------
// Globals (all written before jack_activate; read-only in process callback)
// ---------------------------------------------------------------------------

static Sample sample_bank[128][LOUDNESS_COUNT];
static Voice  voices[128];

static jack_client_t* client        = nullptr;
static jack_port_t*   midi_in_port  = nullptr;
static jack_port_t*   audio_out_port = nullptr;

static std::atomic<bool> running{true};

// ---------------------------------------------------------------------------
// Signal / shutdown
// ---------------------------------------------------------------------------

static void signal_handler(int) { running = false; }

static void jack_shutdown(void*) {
    fprintf(stderr, "JACK shut down\n");
    running = false;
}

// ---------------------------------------------------------------------------
// Sample loading
// ---------------------------------------------------------------------------

// MIDI standard: C4 = 60, so note = (octave+1)*12 + semitone
static std::string midi_to_note_name(int midi) {
    static const char* names[] = {"C","Cs","D","Ds","E","F","Fs","G","Gs","A","As","B"};
    int octave  = midi / 12 - 1;
    int semitone = midi % 12;
    if (octave < 2 || octave > 6) return {};
    return std::string(names[semitone]) + std::to_string(octave);
}

static bool load_wav(const std::string& path, Sample& s) {
    SF_INFO info{};
    SNDFILE* sf = sf_open(path.c_str(), SFM_READ, &info);
    if (!sf) return false;

    std::vector<float> raw(info.frames * info.channels);
    sf_readf_float(sf, raw.data(), info.frames);
    sf_close(sf);

    if (info.channels == 1) {
        s.frames = std::move(raw);
    } else {
        // mix down to mono
        s.frames.resize(info.frames);
        float scale = 1.0f / info.channels;
        for (sf_count_t i = 0; i < info.frames; i++) {
            float sum = 0;
            for (int c = 0; c < info.channels; c++)
                sum += raw[i * info.channels + c];
            s.frames[i] = sum * scale;
        }
    }
    return true;
}

static void load_samples(const char* root) {
    // Prefer longer samples since we stop on note-off
    static const char* lengths[] = {"15", "1", "05", "025", nullptr};

    // One filename per level, softness ascending
    static const char* loudness_files[LOUDNESS_COUNT] = {
        "pianissimo",
        "piano",
        "mezzo-piano",
        "forte",
        "fortissimo",
    };

    int loaded = 0, missing = 0;

    for (int n = 0; n < 128; n++) {
        std::string nn = midi_to_note_name(n);
        if (nn.empty()) continue;

        for (int l = 0; l < LOUDNESS_COUNT; l++) {
            Sample& s = sample_bank[n][l];
            for (int li = 0; lengths[li] && !s.valid(); li++) {
                std::string path = std::string(root) + "/" +
                                   lengths[li] + "/" + nn + "/" +
                                   loudness_files[l] + ".wav";
                if (load_wav(path, s)) loaded++;
            }
            if (!s.valid()) missing++;
        }
    }

    // Fill loudness gaps: for each missing slot scan outward (lower first, then
    // higher) and copy the nearest available level.
    for (int n = 0; n < 128; n++) {
        for (int l = 0; l < LOUDNESS_COUNT; l++) {
            if (sample_bank[n][l].valid()) continue;
            for (int d = 1; d < LOUDNESS_COUNT; d++) {
                if (l - d >= 0 && sample_bank[n][l - d].valid()) {
                    sample_bank[n][l] = sample_bank[n][l - d];
                    break;
                }
                if (l + d < LOUDNESS_COUNT && sample_bank[n][l + d].valid()) {
                    sample_bank[n][l] = sample_bank[n][l + d];
                    break;
                }
            }
        }
    }

    printf("Loaded %d samples (%d notes/loudness combos filled from nearest fallback)\n",
           loaded, missing);
}

// ---------------------------------------------------------------------------
// Velocity -> loudness  (128 values split into 5 bands)
//   0–25:    pianissimo
//   26–51:   piano
//   52–76:   mezzo-piano
//   77–102:  forte
//   103–127: fortissimo
// ---------------------------------------------------------------------------

static Loudness velocity_to_loudness(uint8_t vel) {
    if (vel < 26)  return PIANISSIMO;
    if (vel < 52)  return PIANO;
    if (vel < 77)  return MEZZO_PIANO;
    if (vel < 103) return FORTE;
    return FORTISSIMO;
}

// ---------------------------------------------------------------------------
// Note-off handler — begins a short fade-out instead of cutting abruptly.
// Isolated here for future replacement with a natural sample tail.
// ---------------------------------------------------------------------------

static void handle_note_off(uint8_t note) {
    Voice& v = voices[note];
    if (v.state != VoiceState::INACTIVE)
        v.state = VoiceState::RELEASE;
}

// ---------------------------------------------------------------------------
// JACK process callback
// ---------------------------------------------------------------------------

static int process(jack_nframes_t nframes, void*) {
    void*  midi_buf = jack_port_get_buffer(midi_in_port,   nframes);
    float* out      = (float*)jack_port_get_buffer(audio_out_port, nframes);

    memset(out, 0, nframes * sizeof(float));

    jack_nframes_t n_events = jack_midi_get_event_count(midi_buf);
    jack_nframes_t ev_idx   = 0;
    jack_midi_event_t ev;
    if (n_events > 0) jack_midi_event_get(&ev, midi_buf, 0);

    for (jack_nframes_t i = 0; i < nframes; i++) {
        // Dispatch MIDI events at their correct sample offset
        while (ev_idx < n_events && ev.time == i) {
            if (ev.size >= 3) {
                uint8_t status = ev.buffer[0] & 0xF0;
                uint8_t note   = ev.buffer[1] & 0x7F;
                uint8_t vel    = ev.buffer[2] & 0x7F;

                if (status == 0x90 && vel > 0) {
                    Loudness l = velocity_to_loudness(vel);
                    const Sample* s = &sample_bank[note][l];
                    if (s->valid())
                        voices[note] = {s, 0, 0.0f, VoiceState::ATTACK};
                } else if (status == 0x80 || (status == 0x90 && vel == 0)) {
                    handle_note_off(note);
                }
            }
            if (++ev_idx < n_events)
                jack_midi_event_get(&ev, midi_buf, ev_idx);
        }

        // Mix all active voices
        for (auto& v : voices) {
            if (v.state == VoiceState::INACTIVE) continue;
            if (v.pos >= v.sample->frames.size()) { v.state = VoiceState::INACTIVE; continue; }

            if (v.state == VoiceState::ATTACK) {
                v.gain += ATTACK_RATE;
                if (v.gain >= 1.0f) { v.gain = 1.0f; v.state = VoiceState::SUSTAIN; }
            } else if (v.state == VoiceState::RELEASE) {
                v.gain -= RELEASE_RATE;
                if (v.gain <= 0.0f) { v.state = VoiceState::INACTIVE; continue; }
            }

            out[i] += v.sample->frames[v.pos++] * v.gain;
        }
    }

    return 0;
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    const char* samples_root = (argc > 1) ? argv[1] : "sources/arco-normal";

    printf("Loading samples from '%s'...\n", samples_root);
    load_samples(samples_root);

    jack_status_t status;
    client = jack_client_open("jack-cello", JackNullOption, &status);
    if (!client) {
        fprintf(stderr, "Failed to open JACK client (status 0x%02x)\n", status);
        return 1;
    }

    jack_nframes_t sr = jack_get_sample_rate(client);
    if (sr != 44100)
        fprintf(stderr, "Warning: JACK sample rate is %u Hz but samples are 44100 Hz\n", sr);

    jack_set_process_callback(client, process, nullptr);
    jack_on_shutdown(client, jack_shutdown, nullptr);

    midi_in_port   = jack_port_register(client, "midi_in",   JACK_DEFAULT_MIDI_TYPE,  JackPortIsInput,  0);
    audio_out_port = jack_port_register(client, "audio_out", JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0);
    if (!midi_in_port || !audio_out_port) {
        fprintf(stderr, "Failed to register JACK ports\n");
        jack_client_close(client);
        return 1;
    }

    if (jack_activate(client)) {
        fprintf(stderr, "Failed to activate JACK client\n");
        jack_client_close(client);
        return 1;
    }

    signal(SIGINT,  signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGQUIT, signal_handler);

    printf("jack-cello running. Connect midi_in and audio_out in your JACK patchbay.\n");
    printf("Press Ctrl+C to quit.\n");

    while (running) usleep(10'000);

    jack_deactivate(client);
    jack_client_close(client);
    return 0;
}
