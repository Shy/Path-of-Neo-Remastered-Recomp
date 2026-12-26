// LOCAL (ETM): the launcher's music, decoded by Windows (Media Foundation); no file, or no sound card: silence.
// LOCAL (PON): the player's own track, the first .mp3/.m4a/.wav/.wma/.flac in launcher_music\ beside the exe (or the file named by
// launcher_music_file in settings.toml; the old launcher\music.mp3 still works). Nothing ships in the repo or the exe. The first
// bass drop is found by analysing the low frequencies (the time goes in the log); playback starts a few seconds before it with a
// fade in, loops from that start point and fades out when Play is pressed or the launcher closes. PON_LAUNCHER_MUSIC=0: off;
// =analyse: decode, find the drop and run the fades in the log with no sound device at all (tests); XBE_MUTE: silent voice.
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
#include <propvarutil.h>
#include <wrl/client.h>
#include <xaudio2.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cwctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "app/app.h"
#include "app/launcher_music.h"
#include "core/log.h"

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

namespace app::launcher {

namespace {

using Microsoft::WRL::ComPtr;

constexpr double kLeadIn = 4.0;     // LOCAL (PON): playback starts this long before the drop
constexpr double kDefaultDrop = 25.0;  // when the analysis finds nothing
constexpr float kLoud = 0.6f;
constexpr double kFadeIn = 0.8;  // LOCAL (PON): was 3.0: the music sounded about two seconds late

std::thread g_thread;
std::atomic<bool> g_on{true}, g_stop{false};
std::atomic<float> g_gain{1.0f};  // LOCAL (PON): the master volume, 0..1
bool g_analyse = false;           // LOCAL (PON): no sound device
std::string g_file_setting;       // LOCAL (PON): launcher_music_file
double g_drop = -1;               // LOCAL (PON): found by Analyse, seconds

// LOCAL (PON): the first bass drop: the low band (under about 120 Hz) jumps from the 2 s before to the 0.5 s after
double FindDrop(const std::vector<uint8_t>& pcm) {
    const int16_t* x = reinterpret_cast<const int16_t*>(pcm.data());
    const size_t frames = pcm.size() / 4, hop = 441;
    const size_t n = std::min(frames / hop, size_t(100 * 100));  // the first 100 s
    std::vector<double> env(n, 0.0);
    const double a = 1.0 - std::exp(-2.0 * 3.14159265358979 * 120.0 / 44100.0);
    double l1 = 0, l2 = 0;
    for (size_t i = 0; i < n; i++) {
        double e = 0;
        for (size_t j = 0; j < hop; j++) {
            const size_t k = i * hop + j;
            const double m = (double(x[2 * k]) + double(x[2 * k + 1])) * (0.5 / 32768.0);
            l1 += a * (m - l1);
            l2 += a * (l1 - l2);
            e += l2 * l2;
        }
        env[i] = e / double(hop);
    }
    double top = 0;
    for (double v : env) top = std::max(top, v);
    const double eps = std::max(top * 1e-4, 1e-12);
    const size_t pre = 200, post = 50;
    std::vector<double> score(n, 0.0);
    double best = 0;
    for (size_t i = 500; i + post < n; i++) {  // from 5 s
        double p = 0, q = 0;
        for (size_t j = 0; j < pre; j++) p += env[i - pre + j];
        for (size_t j = 0; j < post; j++) q += env[i + j];
        score[i] = std::log((q / post + eps) / (p / pre + eps));
        best = std::max(best, score[i]);
    }
    if (best < 0.5) {
        LOGW("launcher music: no bass drop found (best %.2f), using %.1f s", best, kDefaultDrop);
        return kDefaultDrop;
    }
    size_t at = 0;
    for (size_t i = 500; i + post < n; i++)
        if (score[i] >= 0.7 * best) {
            at = i;
            break;
        }
    for (size_t i = at; i < at + 150 && i + post < n; i++)  // up the slope to its top
        if (score[i] > score[at]) at = i;
    LOGR("launcher music: bass drop at %.2f s (jump %.2f, strongest %.2f)", double(at) * 0.01, score[at], best);
    return double(at) * 0.01;
}

// LOCAL (PON): the track: the setting, launcher_music\, then launcher\music.mp3
std::filesystem::path File() {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!g_file_setting.empty()) {
        fs::path f = fs::u8path(g_file_setting);
        if (f.is_relative()) f = ExeDir() / "launcher_music" / f;
        if (fs::is_regular_file(f, ec)) return f;
    }
    const fs::path dir = ExeDir() / L"launcher_music";
    std::vector<fs::path> found;
    if (fs::is_directory(dir, ec))
        for (const auto& e : fs::directory_iterator(dir, ec)) {
            std::wstring ext = e.path().extension().wstring();
            for (auto& ch : ext) ch = wchar_t(std::towlower(ch));
            if (e.is_regular_file(ec) && (ext == L".mp3" || ext == L".m4a" || ext == L".wav" || ext == L".wma" || ext == L".flac" || ext == L".aac"))
                found.push_back(e.path());
        }
    std::sort(found.begin(), found.end());
    if (!found.empty()) return found.front();
    const fs::path old = ExeDir() / L"launcher" / L"music.mp3";
    return fs::exists(old, ec) ? old : fs::path();
}

bool Disabled() {
    const char* e = std::getenv("PON_LAUNCHER_MUSIC");
    return e && !std::strcmp(e, "0");
}

// 16 bit stereo 44.1 kHz from kFrom to the end; empty on failure or when stopped
std::vector<uint8_t> Decode(const std::filesystem::path& file) {
    std::vector<uint8_t> pcm;
    ComPtr<IMFSourceReader> reader;
    ComPtr<IMFMediaType> want;
    if (FAILED(MFCreateSourceReaderFromURL(file.c_str(), nullptr, &reader)) || FAILED(MFCreateMediaType(&want))) return pcm;
    want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    want->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    want->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    want->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    want->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 44100);
    want->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
    want->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 44100 * 4);
    const DWORD audio = DWORD(MF_SOURCE_READER_FIRST_AUDIO_STREAM);
    if (FAILED(reader->SetCurrentMediaType(audio, nullptr, want.Get()))) return pcm;
    bool first = true;
    while (!g_stop) {
        DWORD flags = 0;
        LONGLONG time = 0;
        ComPtr<IMFSample> sample;
        if (FAILED(reader->ReadSample(audio, 0, nullptr, &flags, &time, &sample)) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
        if (!sample) continue;
        ComPtr<IMFMediaBuffer> buffer;
        BYTE* data = nullptr;
        DWORD size = 0;
        if (FAILED(sample->ConvertToContiguousBuffer(&buffer)) || FAILED(buffer->Lock(&data, nullptr, &size))) break;
        if (first) LOGR("launcher music: decoding from %.2f s", double(time) / 1e7);
        first = false;
        pcm.insert(pcm.end(), data, data + size);
        buffer->Unlock();
    }
    pcm.resize(pcm.size() & ~size_t(3));
    return pcm;
}

void Play(const std::vector<uint8_t>& pcm) {
    ComPtr<IXAudio2> engine;
    IXAudio2MasteringVoice* master = nullptr;
    IXAudio2SourceVoice* voice = nullptr;
    WAVEFORMATEX f{WAVE_FORMAT_PCM, 2, 44100, 44100 * 4, 4, 16, 0};
    XAUDIO2_BUFFER b{};
    if (!g_analyse) {  // LOCAL (PON): analyse mode never opens a sound device
        if (FAILED(XAudio2Create(&engine)) || FAILED(engine->CreateMasteringVoice(&master)) ||
            FAILED(engine->CreateSourceVoice(&voice, &f))) {
            LOGW("launcher music: no sound output");
            if (master) master->DestroyVoice();
            return;
        }
        b.AudioBytes = UINT32(pcm.size());
        b.pAudioData = pcm.data();
        b.Flags = XAUDIO2_END_OF_STREAM;
        b.LoopCount = XAUDIO2_LOOP_INFINITE;
    }
    const char* mute = std::getenv("XBE_MUTE");  // self tests
    const bool silent = mute && *mute && *mute != '0';
    float now = 0;
    if (voice) {
        voice->SetVolume(0);
        voice->SubmitSourceBuffer(&b);
    }
    bool running = false, was_want = false, full_logged = false;
    const ULONGLONG t0 = GetTickCount64();
    auto stamp = [&] { return double(GetTickCount64() - t0) / 1000.0; };
    for (;;) {
        constexpr DWORD kStep = 15;
        const bool want = g_on && !g_stop;
        if (want && !running) {
            if (voice) voice->Start();
            running = true;
            LOGR("launcher music: playing from %.2f s of the track, fade in over %.1f s (t=%.2f)", g_drop >= 0 ? std::max(0.0, g_drop - kLeadIn) : 0.0, kFadeIn, stamp());
        }
        if (want != was_want) {
            if (!want && running) LOGR("launcher music: fade out begins (t=%.2f, volume %.2f)", stamp(), now);
            was_want = want;
            full_logged = false;
        }
        // up in kFadeIn seconds, down in under half a second
        const float up = float(kStep / 1000.0 / kFadeIn), down = kStep / 400.0f;
        now = want ? std::min(1.0f, now + up) : std::max(0.0f, now - down);
        if (want && now >= 1.0f && !full_logged) full_logged = true, LOGR("launcher music: full volume (t=%.2f, the drop is %.1f s after the start)", stamp(), g_drop - std::max(0.0, g_drop - kLeadIn));
        if (voice) voice->SetVolume(silent ? 0.0f : kLoud * now * now * g_gain.load());
        if (!want && now <= 0) {
            if (running) LOGR("launcher music: silent (t=%.2f)", stamp());
            if (g_stop) break;
            if (voice && running) voice->Stop();
            running = false;
        }
        Sleep(kStep);
    }
    if (voice) voice->DestroyVoice();
    if (master) master->DestroyVoice();
}

void Run(std::filesystem::path file) {
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return;
    if (SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        std::vector<uint8_t> pcm = Decode(file);
        LOGR("launcher music: %.1f s decoded", double(pcm.size()) / (44100 * 4));
        std::vector<uint8_t> from;
        if (!pcm.empty() && !g_stop) {
            g_drop = FindDrop(pcm);
            const double start = std::max(0.0, g_drop - kLeadIn);  // the loop begins here, not at the start of the track
            from.assign(pcm.begin() + std::min(pcm.size(), size_t(start * 44100) * 4), pcm.end());
            pcm = std::vector<uint8_t>();
            LOGR("launcher music: start offset %.2f s (%.1f s before the drop)", start, g_drop - start);
            Play(from);
        }
        MFShutdown();
    }
    CoUninitialize();
}

}  // namespace

bool HaveMusic() { return !Disabled() && !File().empty(); }
void SetMusicFile(const std::string& f) { g_file_setting = f; }
void SetMusicVolume(float v) { g_gain = std::clamp(v, 0.0f, 1.0f); }
void StartMusic(bool on) {
    if (g_thread.joinable() || !HaveMusic()) return;
    const char* e = std::getenv("PON_LAUNCHER_MUSIC");
    g_analyse = e && !std::strcmp(e, "analyse");
    g_on = on;
    g_stop = false;
    g_thread = std::thread(Run, File());
}
void MusicOn(bool on) { g_on = on; }
void StopMusic() {
    g_stop = true;
    if (g_thread.joinable()) g_thread.join();
}

}  // namespace app::launcher
