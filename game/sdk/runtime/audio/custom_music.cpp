// LOCAL (PON) agent/music: the player's own track (custom_music\ beside the exe), decoded by Windows (Media Foundation) and added
// to the game's mix. Nothing here runs until the game side asks for it.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "audio/audio.h"
#include "audio/custom_music.h"
#include "core/log.h"

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

namespace audio::custom {
namespace {

using Microsoft::WRL::ComPtr;
using Track = std::vector<int16_t>;  // interleaved stereo at audio::kRate

constexpr uint64_t kMostFrames = uint64_t(kRate) * 60 * 20;  // a longer file is cut at 20 minutes

std::mutex g_lock;
std::shared_ptr<const Track> g_track;
float g_level = 1;  // brings the loaded track to kLoudness
// every track is played at the same loudness (RMS, of full scale), about the loudest of the game's own fight music: a mastered
// song is some 15 dB above that and would bury effects and speech
constexpr double kLoudness = 0.16;
std::filesystem::path g_asked;
std::filesystem::file_time_type g_asked_time{};
// all below under g_lock
bool g_playing = false, g_paused = false;
uint64_t g_pos = 0, g_from = 0;  // frames; g_from: where it starts and where a loop goes back to
float g_env = 0, g_env_step = 0;  // per frame; negative while fading out
float g_gain = 1, g_gain_now = 1;
float g_hold = 1;  // 0 while paused, ramped so that a pause does not click
uint32_t g_loops = 0;
double g_sum = 0, g_played = 0;  // for the line every 5 s
float g_peak = 0;

std::shared_ptr<const Track> Decode(const std::filesystem::path& file) {
    ComPtr<IMFSourceReader> reader;
    HRESULT hr = MFCreateSourceReaderFromURL(file.wstring().c_str(), nullptr, &reader);
    if (FAILED(hr)) { LOGR("custom music: cannot open %s (%08X): wav, mp3 and flac work on every PC", file.string().c_str(), unsigned(hr)); return nullptr; }
    ComPtr<IMFMediaType> type;
    MFCreateMediaType(&type);
    type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kRate);
    type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
    type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kRate * 4);
    reader->SetStreamSelection(DWORD(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    reader->SetStreamSelection(DWORD(MF_SOURCE_READER_FIRST_AUDIO_STREAM), TRUE);
    hr = reader->SetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, type.Get());
    if (FAILED(hr)) { LOGR("custom music: cannot decode %s (%08X)", file.string().c_str(), unsigned(hr)); return nullptr; }
    auto out = std::make_shared<Track>();
    while (out->size() / 2 < kMostFrames) {
        DWORD flags = 0;
        ComPtr<IMFSample> sample;
        if (FAILED(reader->ReadSample(DWORD(MF_SOURCE_READER_FIRST_AUDIO_STREAM), 0, nullptr, &flags, nullptr, &sample))) break;
        if (sample) {
            ComPtr<IMFMediaBuffer> buf;
            BYTE* p = nullptr;
            DWORD n = 0;
            if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && SUCCEEDED(buf->Lock(&p, nullptr, &n))) {
                const int16_t* s = reinterpret_cast<const int16_t*>(p);
                out->insert(out->end(), s, s + (n / 4) * 2);
                buf->Unlock();
            }
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
    }
    if (out->size() < 2 * kRate / 10) { LOGR("custom music: %s holds no sound", file.string().c_str()); return nullptr; }
    return out;
}

}  // namespace

void Load(const std::filesystem::path& file) {
    std::error_code ec;
    const auto time = std::filesystem::last_write_time(file, ec);
    {
        std::lock_guard<std::mutex> lock(g_lock);
        if (file == g_asked && time == g_asked_time) return;
        g_asked = file;
        g_asked_time = time;
        g_track.reset();
    }
    std::thread([file] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        std::shared_ptr<const Track> track;
        if (SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
            track = Decode(file);
            MFShutdown();
        }
        CoUninitialize();
        if (!track) return;
        double sum = 0;
        for (int16_t v : *track) sum += double(v) * v;
        const double rms = std::sqrt(sum / double(track->size())) / 32768.0;
        const float level = rms > 1e-4 ? float(std::min(kLoudness / rms, 2.0)) : 1.0f;
        std::lock_guard<std::mutex> lock(g_lock);
        if (file != g_asked) return;
        g_track = track;
        g_level = level;
        LOGR("custom music: %s ready, %.1f s, rms %.3f, played at x %.3f", file.filename().string().c_str(), track->size() / 2.0 / kRate, rms, level);
    }).detach();
}

double Position() {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_pos / double(kRate);
}

void Play(float fade_in_s, double from_s, double at_s) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_playing && g_env_step >= 0) return;
    g_from = uint64_t(std::max(from_s, 0.0) * kRate);
    g_pos = std::max(g_from, uint64_t(std::max(at_s, 0.0) * kRate)), g_env = 0, g_loops = 0, g_gain_now = g_gain, g_hold = g_paused ? 0.0f : 1.0f;
    g_playing = true;
    g_env_step = 1.0f / (std::max(fade_in_s, 0.01f) * kRate);
}

void Stop(float fade_out_s) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (!g_playing) return;
    g_env_step = -1.0f / (std::max(fade_out_s, 0.01f) * kRate);
}

void SetGain(float gain) {
    std::lock_guard<std::mutex> lock(g_lock);
    g_gain = std::isfinite(gain) ? std::clamp(gain, 0.0f, 2.0f) : 0.0f;
}
void SetPaused(bool paused) {
    std::lock_guard<std::mutex> lock(g_lock);
    g_paused = paused;
}
float Envelope() {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_playing && g_track ? g_env : 0.0f;  // a file that does not decode leaves the game's music alone
}
bool Playing() {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_playing;
}

void Mix(float* out, uint32_t frames) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (!g_playing || !g_track) return;
    const Track& t = *g_track;
    const uint64_t length = t.size() / 2;
    if (g_from >= length) g_from = 0;  // a shorter file than the start asked for: from its beginning
    if (g_pos >= length) g_pos = g_from;
    for (uint32_t i = 0; i < frames; i++) {
        g_env = std::min(g_env + g_env_step, 1.0f);
        if (g_env <= 0 && g_env_step < 0) {
            g_env = 0;
            g_playing = false;
            LOGR("custom music: faded out at %.1f s, loop %u", g_pos / double(kRate), g_loops);
            return;
        }
        g_hold = std::clamp(g_hold + (g_paused ? -1.0f : 1.0f) / (0.05f * kRate), 0.0f, 1.0f);
        if (g_hold <= 0) continue;  // paused: the position stands
        g_gain_now += std::clamp(g_gain - g_gain_now, -1.0f / (0.1f * kRate), 1.0f / (0.1f * kRate));
        const float level = g_env * g_hold * g_gain_now * g_level / 32768.0f;
        const float l = t[g_pos * 2] * level, r = t[g_pos * 2 + 1] * level;
        out[size_t(i) * kChannels + 0] += l;
        out[size_t(i) * kChannels + 1] += r;
        g_sum += double(l) * l + double(r) * r;
        g_peak = std::max({g_peak, std::fabs(l), std::fabs(r)});
        g_played += 1;
        if (++g_pos >= length) {
            g_pos = g_from, g_loops++;
            LOGR("custom music: loop %u, back to %.1f s", g_loops, g_from / double(kRate));
        }
        if (g_played >= 5.0 * kRate) {
            LOGR("custom music: playing, at %.1f s of %.1f, loop %u, gain %.3f, rms %.4f peak %.4f", g_pos / double(kRate),
                 length / double(kRate), g_loops, g_gain_now, std::sqrt(g_sum / (g_played * 2)), g_peak);
            g_sum = g_played = 0;
            g_peak = 0;
        }
    }
}

}  // namespace audio::custom
