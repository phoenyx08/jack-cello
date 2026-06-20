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

enum Loudness { SOFT = 0, MEDIUM = 1, LOUD = 2, LOUDNESS_COUNT = 3 };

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

    // forte == fortissimo, piano == pianissimo per project decision
    static const char* loud_names[]   = {"fortissimo", "forte",   nullptr};
    static const char* medium_names[] = {"mezzo-piano",           nullptr};
    static const char* soft_names[]   = {"pianissimo", "piano",   nullptr};
    static const char** by_loudness[] = {soft_names, medium_names, loud_names};

    int loaded = 0, missing = 0;

    for (int n = 0; n < 128; n++) {
        std::string nn = midi_to_note_name(n);
        if (nn.empty()) continue;

        for (int l = 0; l < LOUDNESS_COUNT; l++) {
            Sample& s = sample_bank[n][l];
            for (int li = 0; lengths[li] && !s.valid(); li++) {
                for (int fi = 0; by_loudness[l][fi] && !s.valid(); fi++) {
                    std::string path = std::string(root) + "/" +
                                       lengths[li] + "/" + nn + "/" +
                                       by_loudness[l][fi] + ".wav";
                    if (load_wav(path, s)) loaded++;
                }
            }
            if (!s.valid()) missing++;
        }
    }

    // Fill loudness gaps with nearest available
    for (int n = 0; n < 128; n++) {
        if (!sample_bank[n][MEDIUM].valid()) {
            if      (sample_bank[n][LOUD].valid()) sample_bank[n][MEDIUM] = sample_bank[n][LOUD];
            else if (sample_bank[n][SOFT].valid()) sample_bank[n][MEDIUM] = sample_bank[n][SOFT];
        }
        if (!sample_bank[n][LOUD].valid()) {
            if      (sample_bank[n][MEDIUM].valid()) sample_bank[n][LOUD] = sample_bank[n][MEDIUM];
            else if (sample_bank[n][SOFT].valid())   sample_bank[n][LOUD] = sample_bank[n][SOFT];
        }
        if (!sample_bank[n][SOFT].valid()) {
            if      (sample_bank[n][MEDIUM].valid()) sample_bank[n][SOFT] = sample_bank[n][MEDIUM];
            else if (sample_bank[n][LOUD].valid())   sample_bank[n][SOFT] = sample_bank[n][LOUD];
        }
    }

    printf("Loaded %d samples (%d notes/loudness combos filled from fallback)\n",
           loaded, missing);
}

// ---------------------------------------------------------------------------
// Velocity -> loudness
//   0–42:   soft   (pianissimo)
//   43–84:  medium (mezzo-piano)
//   85–127: loud   (fortissimo)
// ---------------------------------------------------------------------------

static Loudness velocity_to_loudness(uint8_t vel) {
    if (vel < 43) return SOFT;
    if (vel < 85) return MEDIUM;
    return LOUD;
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
