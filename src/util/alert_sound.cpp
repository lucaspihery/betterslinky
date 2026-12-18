#include "util/alert_sound.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace slinky::sound {

namespace {

constexpr int kSampleRate = 44100;
constexpr double kTwoPi = 6.283185307179586;

struct Partial {
    double ratio;  // Frequency relative to the note.
    double gain;   // Loudness relative to the fundamental.
    double decay;  // Seconds for the partial to fall to ~37%.
};

struct Note {
    double start;     // Seconds.
    double frequency; // Hz.
    double gain;
};

// Adds a struck note with a short attack (no click) and exponential decay.
void add_note(std::vector<float>& out, const Note& note, const Partial* partials, int partial_count,
              double attack) {
    const size_t first = static_cast<size_t>(note.start * kSampleRate);
    for (size_t i = first; i < out.size(); ++i) {
        const double t = static_cast<double>(i - first) / kSampleRate;
        const double envelope_in = std::min(1.0, t / attack);
        double sample = 0.0;
        for (int p = 0; p < partial_count; ++p) {
            const Partial& partial = partials[p];
            sample += partial.gain * std::exp(-t / partial.decay) *
                      std::sin(kTwoPi * note.frequency * partial.ratio * t);
        }
        out[i] += static_cast<float>(note.gain * envelope_in * envelope_in * sample);
    }
}

std::vector<float> synthesize(Style style, double pitch) {
    std::vector<float> out;
    switch (style) {
    case Style::Double: {
        // Two short pulses of the same note, with a quick fade so each one stays round.
        static constexpr Partial kPartials[] = {{1.0, 1.0, 0.05}, {2.0, 0.2, 0.03}};
        out.assign(static_cast<size_t>(0.34 * kSampleRate), 0.0f);
        add_note(out, {0.0, 1174.7 * pitch, 0.75}, kPartials, 2, 0.004);
        add_note(out, {0.14, 1174.7 * pitch, 0.75}, kPartials, 2, 0.004);
        break;
    }
    case Style::Chime: {
        // E6 then B6: a soft "ding-ding" with a warm octave overtone.
        static constexpr Partial kPartials[] = {{1.0, 1.0, 0.28}, {2.0, 0.25, 0.12}, {3.0, 0.06, 0.06}};
        out.assign(static_cast<size_t>(0.75 * kSampleRate), 0.0f);
        add_note(out, {0.0, 1318.5 * pitch, 0.55}, kPartials, 3, 0.004);
        add_note(out, {0.11, 1975.5 * pitch, 0.45}, kPartials, 3, 0.004);
        break;
    }
    case Style::Pling: {
        static constexpr Partial kPartials[] = {{1.0, 1.0, 0.22}, {2.0, 0.35, 0.10}, {4.0, 0.08, 0.04}};
        out.assign(static_cast<size_t>(0.6 * kSampleRate), 0.0f);
        add_note(out, {0.0, 1046.5 * pitch, 0.7}, kPartials, 3, 0.003);
        break;
    }
    case Style::Bell: {
        // Inharmonic partials give the bell colour; the high ones die quickly.
        static constexpr Partial kPartials[] = {
            {1.0, 1.0, 0.55}, {2.0, 0.5, 0.35}, {2.76, 0.35, 0.22}, {5.40, 0.15, 0.10}, {8.93, 0.06, 0.05}};
        out.assign(static_cast<size_t>(1.3 * kSampleRate), 0.0f);
        add_note(out, {0.0, 880.0 * pitch, 0.5}, kPartials, 5, 0.002);
        break;
    }
    case Style::Pop:
    default: {
        // A low sine whose pitch rises a little, cut short: a soft "bloop".
        out.assign(static_cast<size_t>(0.16 * kSampleRate), 0.0f);
        double phase = 0.0;
        for (size_t i = 0; i < out.size(); ++i) {
            const double t = static_cast<double>(i) / kSampleRate;
            const double frequency = pitch * (520.0 + 380.0 * std::min(1.0, t / 0.06));
            phase += kTwoPi * frequency / kSampleRate;
            const double envelope = std::min(1.0, t / 0.005) * std::exp(-t / 0.045);
            out[i] = static_cast<float>(0.8 * envelope * std::sin(phase));
        }
        break;
    }
    }
    // A short fade at the end so that no sound stops on a click.
    const size_t fade = std::min<size_t>(out.size(), kSampleRate / 50);
    for (size_t i = 0; i < fade; ++i) {
        out[out.size() - 1 - i] *= static_cast<float>(i) / static_cast<float>(fade);
    }
    return out;
}

void put_u32(std::vector<uint8_t>& out, uint32_t value) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(value >> (8 * i)));
}
void put_u16(std::vector<uint8_t>& out, uint16_t value) {
    out.push_back(static_cast<uint8_t>(value));
    out.push_back(static_cast<uint8_t>(value >> 8));
}
void put_tag(std::vector<uint8_t>& out, const char* tag) {
    out.insert(out.end(), tag, tag + 4);
}

// 16-bit mono PCM WAV, as PlaySound(SND_MEMORY) expects.
void build_wav(const std::vector<float>& samples, float volume, std::vector<uint8_t>* out) {
    const uint32_t data_bytes = static_cast<uint32_t>(samples.size() * 2);
    out->clear();
    out->reserve(44 + data_bytes);
    put_tag(*out, "RIFF");
    put_u32(*out, 36 + data_bytes);
    put_tag(*out, "WAVE");
    put_tag(*out, "fmt ");
    put_u32(*out, 16);
    put_u16(*out, 1); // PCM
    put_u16(*out, 1); // Mono
    put_u32(*out, kSampleRate);
    put_u32(*out, kSampleRate * 2);
    put_u16(*out, 2);
    put_u16(*out, 16);
    put_tag(*out, "data");
    put_u32(*out, data_bytes);
    for (float sample : samples) {
        const float scaled = std::clamp(sample * volume, -1.0f, 1.0f) * 32767.0f;
        put_u16(*out, static_cast<uint16_t>(static_cast<int16_t>(std::lround(scaled))));
    }
}

std::mutex s_mutex;
std::vector<uint8_t> s_wav; // Must stay alive while PlaySound reads it asynchronously.
int s_cached_style = -1;
float s_cached_pitch = 0.0f;
float s_cached_volume = -1.0f;

} // namespace

void play(Style style, float pitch, float volume) noexcept {
    std::lock_guard<std::mutex> lock(s_mutex);
    volume = std::clamp(volume, 0.0f, 1.0f);
    if (volume <= 0.0f) {
        return;
    }
    // Stopping first (synchronous) releases the buffer before it is rebuilt.
    PlaySoundW(nullptr, nullptr, 0);
    if (static_cast<int>(style) != s_cached_style || pitch != s_cached_pitch || volume != s_cached_volume) {
        try {
            build_wav(synthesize(style, pitch), volume, &s_wav);
        } catch (...) {
            s_wav.clear();
        }
        s_cached_style = static_cast<int>(style);
        s_cached_pitch = pitch;
        s_cached_volume = volume;
    }
    if (!s_wav.empty()) {
        PlaySoundW(reinterpret_cast<LPCWSTR>(s_wav.data()), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
    }
}

} // namespace slinky::sound
