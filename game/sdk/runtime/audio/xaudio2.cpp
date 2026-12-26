// mixer output through XAudio2
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmreg.h>
#include <xaudio2.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <future>
#include <optional>
#include <thread>
#include <string>
#include <vector>
#include <cmath>
#include <cstring>
#include <mmdeviceapi.h>
#include <propidl.h>
#include <propsys.h>
#include <algorithm>
#include <cctype>

#include "audio/audio.h"
#include "core/log.h"

namespace audio {

namespace {

// the console's stereo downmix in the DOLBY image: centre and back pair at -3 dB, no sub
constexpr float kCentreFold = 0.707f;
constexpr float kBackFold = 0.707f;
constexpr DWORD kFront = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY;
constexpr DWORD kBack = SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT;
constexpr DWORD kSide = SPEAKER_SIDE_LEFT | SPEAKER_SIDE_RIGHT;
// the speaker of each source channel, in the bins' order
constexpr DWORD kSourceSpeaker[kChannels] = {SPEAKER_FRONT_LEFT, SPEAKER_FRONT_RIGHT, SPEAKER_FRONT_CENTER,
                                             SPEAKER_LOW_FREQUENCY, SPEAKER_BACK_LEFT, SPEAKER_BACK_RIGHT};

std::atomic<bool> g_surround{false};
std::atomic<bool> g_mono{false};
std::atomic<uint32_t> g_mode{kOutputAuto};
std::atomic<bool> g_mode_changed{false};
// LOCAL (ETM): volumes, stats, limiter
std::atomic<uint32_t> g_vol_master{100}, g_vol_effects{100}, g_vol_streams{100};
std::atomic<uint32_t> g_starved{0}, g_stalls{0}, g_reopens{0}, g_limited{0};
std::atomic<float> g_peak{0};
std::atomic<uint64_t> g_frames{0};

uint32_t EnvPercent(const char* name, uint32_t v) {
    const char* e = std::getenv(name);
    return e ? std::min<uint32_t>(uint32_t(std::max(0, std::atoi(e))), 200) : v;
}

// LOCAL (ETM): ETM_AUDIO_DEVICE=text picks the render device whose name contains text (default: the system default)
std::wstring FindDevice() {
    std::wstring id;
    const char* want = std::getenv("ETM_AUDIO_DEVICE");
    if (!want || !*want) return id;
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return id;
    IMMDeviceCollection* list = nullptr;
    UINT n = 0;
    if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &list)) && SUCCEEDED(list->GetCount(&n))) {
        static const PROPERTYKEY kName = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
        std::string needle(want);
        for (char& c : needle) c = char(std::tolower((unsigned char)c));
        for (UINT i = 0; i < n && id.empty(); i++) {
            IMMDevice* d = nullptr;
            if (FAILED(list->Item(i, &d))) continue;
            IPropertyStore* ps = nullptr;
            if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps))) {
                PROPVARIANT pv;
                PropVariantInit(&pv);
                if (SUCCEEDED(ps->GetValue(kName, &pv)) && pv.vt == VT_LPWSTR) {
                    std::string name;
                    for (const wchar_t* w = pv.pwszVal; *w; w++) name += char(std::tolower(*w < 128 ? *w : '?'));
                    LOGR("audio: device %u: %s", i, name.c_str());
                    if (name.find(needle) != std::string::npos) {
                        LPWSTR w = nullptr;
                        if (SUCCEEDED(d->GetId(&w))) { id = w; CoTaskMemFree(w); }
                    }
                }
                PropVariantClear(&pv);
                ps->Release();
            }
            d->Release();
        }
    }
    if (list) list->Release();
    en->Release();
    if (id.empty()) LOGR("audio: ETM_AUDIO_DEVICE '%s' not found, using the default", want);
    return id;
}

// XAudio2 stops for good once its device goes (unplugged, an HDMI display changing mode)
struct DeviceWatch : IXAudio2EngineCallback {
    std::atomic<bool> lost{false};
    void STDMETHODCALLTYPE OnProcessingPassStart() override {}
    void STDMETHODCALLTYPE OnProcessingPassEnd() override {}
    void STDMETHODCALLTYPE OnCriticalError(HRESULT) override { lost = true; }
};
DeviceWatch g_device;

// LOCAL (PON): follow the Windows default output. A master voice opened on the default device keeps the endpoint it
// got when the old device stays present (the user picks another default, a headset switched on), so a change of the
// default render device (console role) reopens the output on the new default. Not with ETM_AUDIO_DEVICE set.
struct DefaultWatch : IMMNotificationClient {
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMMNotificationClient)) {
            *out = this;
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && role == eConsole) {
            LOGR("audio: Windows default output changed, reopening on it");
            g_device.lost = true;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
};
DefaultWatch g_default_watch;

void WatchDefaultDevice() {
    const char* want = std::getenv("ETM_AUDIO_DEVICE");
    if (want && *want) return;
    IMMDeviceEnumerator* en = nullptr;  // kept for the life of the process
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return;
    if (FAILED(en->RegisterEndpointNotificationCallback(&g_default_watch))) en->Release();
}

// LOCAL (PON): name of the Windows default output, for the log
std::string DefaultDeviceName() {
    std::string name;
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return name;
    IMMDevice* d = nullptr;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &d))) {
        static const PROPERTYKEY kName = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
        IPropertyStore* ps = nullptr;
        if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps))) {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(ps->GetValue(kName, &pv)) && pv.vt == VT_LPWSTR)
                for (const wchar_t* w = pv.pwszVal; *w; w++) name += char(*w < 128 ? *w : '?');
            PropVariantClear(&pv);
            ps->Release();
        }
        d->Release();
    }
    en->Release();
    return name;
}

constexpr uint32_t kFrames = kRate / 100;  // 10 ms
constexpr uint32_t kRetryBlocks = 100;     // a second between tries to open a device

struct Output {
    IXAudio2* xa = nullptr;
    IXAudio2MasteringVoice* master = nullptr;
    IXAudio2SourceVoice* voice = nullptr;
};

// the master's speakers have a centre, a sub and a back or side pair
bool HasSurround(DWORD mask) {
    bool back = (mask & kBack) == kBack;
    bool side = (mask & kSide) == kSide;
    return (mask & kFront) == kFront && (back || side);
}

bool WantSurround(uint32_t mode, DWORD mask) {
    if (mode == kOutputAuto) return HasSurround(mask);
    return mode == kOutputSurround;
}

WAVEFORMATEXTENSIBLE MixFormat() {
    // KSDATAFORMAT_SUBTYPE_IEEE_FLOAT: ksmedia.h needs ks.h, which breaks GUID_NULL
    static const GUID kFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
    WAVEFORMATEXTENSIBLE wf{};
    wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wf.Format.nChannels = kChannels;
    wf.Format.nSamplesPerSec = kRate;
    wf.Format.wBitsPerSample = 32;
    wf.Format.nBlockAlign = kChannels * sizeof(float);
    wf.Format.nAvgBytesPerSec = kRate * kChannels * sizeof(float);
    wf.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    wf.Samples.wValidBitsPerSample = 32;
    wf.dwChannelMask = kFront | kBack;
    wf.SubFormat = kFloat;
    return wf;
}

// output index of a speaker in a channel mask, outputs follow the mask's bit order
int OutputOf(DWORD mask, DWORD speaker) {
    if (!(mask & speaker)) return -1;
    DWORD below = mask & (speaker - 1);
    int index = 0;
    for (; below; below &= below - 1) index++;
    return index;
}

// every source channel on its own speaker, the back pair on the side pair when the master has no back pair
std::vector<float> SurroundMatrix(DWORD mask, uint32_t outputs) {
    std::vector<float> m(outputs * kChannels, 0.0f);
    bool no_back = (mask & kBack) != kBack;
    for (uint32_t s = 0; s < kChannels; s++) {
        DWORD speaker = kSourceSpeaker[s];
        if (no_back && speaker == SPEAKER_BACK_LEFT) speaker = SPEAKER_SIDE_LEFT;
        if (no_back && speaker == SPEAKER_BACK_RIGHT) speaker = SPEAKER_SIDE_RIGHT;
        int o = OutputOf(mask, speaker);
        if (o >= 0) m[o * kChannels + s] = 1.0f;
    }
    return m;
}

// L = FL + kCentreFold C + kBackFold BL and R = FR + kCentreFold C + kBackFold BR without the sub, on the first two
// outputs. Mono, or a mono master, hears the average of the two, as the console's mono downmix.
std::vector<float> FoldToStereo(uint32_t outputs, bool mono) {
    static const float kLeft[kChannels] = {1, 0, kCentreFold, 0, kBackFold, 0};
    static const float kRight[kChannels] = {0, 1, kCentreFold, 0, 0, kBackFold};
    std::vector<float> m(outputs * kChannels, 0.0f);
    bool average = mono || outputs == 1;
    for (uint32_t s = 0; s < kChannels; s++) {
        float left = kLeft[s];
        float right = kRight[s];
        if (average) {
            left = (kLeft[s] + kRight[s]) * 0.5f;
            right = left;
        }
        m[s] = left;
        if (outputs > 1) m[kChannels + s] = right;
    }
    return m;
}

uint32_t MasterOutputs(IXAudio2MasteringVoice* master) {
    XAUDIO2_VOICE_DETAILS details{};
    master->GetVoiceDetails(&details);
    return details.InputChannels;
}

DWORD MasterMask(IXAudio2MasteringVoice* master, uint32_t outputs) {
    DWORD mask = 0;
    master->GetChannelMask(&mask);
    // a stereo device that names no speakers is the front pair
    if (!mask && outputs == 2) mask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    return mask;
}

const char* OutputName() {
    if (g_mono) return "mono";
    return g_surround ? "5.1" : "stereo";
}

void ApplyMatrix(Output& out) {
    uint32_t outputs = MasterOutputs(out.master);
    DWORD mask = MasterMask(out.master, outputs);
    uint32_t mode = g_mode;
    g_surround = WantSurround(mode, mask);
    g_mono = mode == kOutputMono;
    // a 5.1 mix on a device without 5.1 speakers is folded to stereo
    bool own_speakers = g_surround && HasSurround(mask);
    std::vector<float> m = own_speakers ? SurroundMatrix(mask, outputs) : FoldToStereo(outputs, g_mono);
    out.voice->SetOutputMatrix(out.master, kChannels, outputs, m.data());
    LOGR("audio: %s output, %u device channels", OutputName(), outputs);
}

void Close(Output& out) {
    if (out.voice) out.voice->DestroyVoice();
    if (out.master) out.master->DestroyVoice();
    if (out.xa) out.xa->Release();
    out = Output{};
}

std::optional<Output> Open() {
    g_device.lost = false;
    Output out;
    WAVEFORMATEXTENSIBLE wf = MixFormat();
    bool ok = SUCCEEDED(XAudio2Create(&out.xa, 0, XAUDIO2_DEFAULT_PROCESSOR));
    ok = ok && SUCCEEDED(out.xa->RegisterForCallbacks(&g_device));
    std::wstring dev = FindDevice();  // LOCAL (ETM)
    ok = ok && SUCCEEDED(out.xa->CreateMasteringVoice(&out.master, XAUDIO2_DEFAULT_CHANNELS, XAUDIO2_DEFAULT_SAMPLERATE, 0,
                                                       dev.empty() ? nullptr : dev.c_str()));
    if (ok && std::getenv("XBE_MUTE")) out.master->SetVolume(0.0f);  // LOCAL (ETM): muted self-test runs
    ok = ok && SUCCEEDED(out.xa->CreateSourceVoice(&out.voice, &wf.Format));
    if (!ok) {
        Close(out);
        return std::nullopt;
    }
    if (dev.empty()) LOGR("audio: output on the Windows default device: %s", DefaultDeviceName().c_str());  // LOCAL (PON)
    ApplyMatrix(out);
    return out;
}

uint32_t g_stall_total = 0;  // LOCAL (PON) agent/cutcomposite: output thread only

// with no device the mix still runs at its rate, so the title's sounds play out and end
void RenderUnheard(const std::function<void(float*, uint32_t)>& render) {
    std::vector<float> buf(kFrames * kChannels);
    auto start = std::chrono::steady_clock::now();
    for (uint32_t done = 0; done < kRetryBlocks;) {
        auto due = std::chrono::steady_clock::now() - start;
        for (; done < kRetryBlocks && done * std::chrono::milliseconds(10) < due; done++) render(buf.data(), kFrames);
        Sleep(2);
    }
}

// LOCAL (PON): PON_AUDIO_DUMP=file.wav writes the mix as handed to the device (6 channels, 16 bit, after the limiter,
// before the device volume, so a muted test run records what a player would hear). The header is kept current.
void DumpMix(const float* b, uint32_t frames) {
    static FILE* f = [] {
        const char* p = std::getenv("PON_AUDIO_DUMP");
        return p && *p ? std::fopen(p, "wb") : nullptr;
    }();
    if (!f) return;
    static uint32_t bytes = 0, calls = 0;
    auto header = [&] {
        struct { char riff[4]; uint32_t size; char wave[8]; uint32_t fmt_size; uint16_t tag, channels; uint32_t rate, bps;
                 uint16_t align, bits; char data[4]; uint32_t data_size; } h = {
            {'R','I','F','F'}, 36 + bytes, {'W','A','V','E','f','m','t',' '}, 16, 1, uint16_t(kChannels), kRate,
            kRate * kChannels * 2, uint16_t(kChannels * 2), 16, {'d','a','t','a'}, bytes};
        std::fseek(f, 0, SEEK_SET);
        std::fwrite(&h, sizeof h, 1, f);
        std::fseek(f, 0, SEEK_END);
    };
    if (!calls) header();
    static std::vector<int16_t> pcm;
    pcm.resize(size_t(frames) * kChannels);
    for (size_t k = 0; k < pcm.size(); k++) pcm[k] = int16_t(std::clamp(b[k], -1.0f, 1.0f) * 32767.0f);
    bytes += uint32_t(std::fwrite(pcm.data(), 1, pcm.size() * 2, f));
    if (++calls % 100 == 0) { header(); std::fflush(f); }
}

void Pump(Output& out, const std::function<void(float*, uint32_t)>& render) {
    out.voice->Start();
    constexpr uint32_t kMinQueued = 3;
    constexpr uint32_t kMaxQueued = 10;
    // one slot more than can be queued, so the one rendered is never one XAudio2 still reads
    constexpr uint32_t kSlots = kMaxQueued + 1;
    std::vector<float> bufs(kSlots * kFrames * kChannels);
    uint32_t depth = kMinQueued;
    // LOCAL (ETM): a voice that stops taking buffers is silent with no error: say so and open the output again
    auto submitted = std::chrono::steady_clock::now();
    auto checked = submitted;
    uint32_t last_master = 1000;
    uint32_t known_outputs = MasterOutputs(out.master);
    DWORD known_mask = MasterMask(out.master, known_outputs);
    for (uint32_t n = 0;;) {
        if (g_device.lost) return;
        // LOCAL (ETM): the default device can change under the master voice (headset plugged in): fit the matrix
        if (std::chrono::steady_clock::now() - checked > std::chrono::seconds(2)) {
            checked = std::chrono::steady_clock::now();
            uint32_t o = MasterOutputs(out.master);
            DWORD m = MasterMask(out.master, o);
            if (o != known_outputs || m != known_mask) {
                known_outputs = o;
                known_mask = m;
                LOGR("audio: device layout changed to %u channels", o);
                ApplyMatrix(out);
            }
        }
        {
            uint32_t vm = g_vol_master;
            if (vm != last_master) {
                last_master = vm;
                out.master->SetVolume(std::getenv("XBE_MUTE") ? 0.0f : float(vm) / 100.0f);
            }
        }
        if (g_mode_changed.exchange(false)) ApplyMatrix(out);
        XAUDIO2_VOICE_STATE st;
        out.voice->GetState(&st, XAUDIO2_VOICE_NOSAMPLESPLAYED);
        // a starved voice crackles: queue one buffer more each time, up to kMaxQueued
        if (n && !st.BuffersQueued && depth < kMaxQueued) {
            depth++;
            g_starved++;
            LOGI("audio: output starved, queueing %u ms", depth * 10);
        }
        if (st.BuffersQueued >= depth) {
            if (std::chrono::steady_clock::now() - submitted > std::chrono::seconds(2)) {
                g_stalls++;
                g_stall_total++;
                LOGR("audio: output stalled, %u buffers not taken for 2 s", st.BuffersQueued);
                return;
            }
            Sleep(2);
            continue;
        }
        float* b = &bufs[(n % kSlots) * kFrames * kChannels];
        render(b, kFrames);
        // LOCAL (ETM): soft limiter: samples over 0.9 are folded smoothly towards 1, so a loud mix never hard clips
        {
            float peak = 0;
            bool over = false;
            for (uint32_t k = 0; k < kFrames * kChannels; k++) {
                float a = std::fabs(b[k]);
                if (!(a <= 1e6f)) { b[k] = 0; continue; }  // NaN or absurd
                peak = std::max(peak, a);
                if (a > 0.9f) {
                    over = true;
                    float over_by = a - 0.9f;
                    float y = 0.9f + 0.1f * std::tanh(over_by / 0.1f);
                    b[k] = b[k] < 0 ? -y : y;
                }
            }
            if (over) g_limited++;
            float old = g_peak.load();
            while (peak > old && !g_peak.compare_exchange_weak(old, peak)) {}
        }
        DumpMix(b, kFrames);  // LOCAL (PON)
        g_frames += kFrames;
        XAUDIO2_BUFFER xb{};
        xb.AudioBytes = kFrames * kChannels * sizeof(float);
        xb.pAudioData = reinterpret_cast<const BYTE*>(b);
        HRESULT hr = out.voice->SubmitSourceBuffer(&xb);
        submitted = std::chrono::steady_clock::now();
        if (FAILED(hr)) {  // LOCAL (ETM)
            LOGR("audio: submit failed %08X", unsigned(hr));
            return;
        }
        n++;  // only a submitted buffer takes a slot, XAudio2 still reads the queued ones
    }
}

}  // namespace

bool IsSurround() { return g_surround; }

void SetVolumes(uint32_t master, uint32_t effects, uint32_t streams) {
    g_vol_master = EnvPercent("ETM_VOL_MASTER", std::min(master, 200u));
    g_vol_effects = EnvPercent("ETM_VOL_EFFECTS", std::min(effects, 200u));
    g_vol_streams = EnvPercent("ETM_VOL_STREAMS", std::min(streams, 200u));
}
float EffectsGain() { return float(g_vol_effects) / 100.0f; }
float StreamsGain() { return float(g_vol_streams) / 100.0f; }
Stats TakeStats() {
    Stats s;
    s.starved = g_starved.exchange(0);
    s.stalls = g_stalls.exchange(0);
    s.reopens = g_reopens.exchange(0);
    s.limited_blocks = g_limited.exchange(0);
    s.peak = g_peak.exchange(0);
    return s;
}
uint64_t FramesSubmitted() { return g_frames; }

bool IsMono() { return g_mono; }

void SetOutputMode(uint32_t mode) {
    if (g_mode.exchange(mode) != mode) g_mode_changed = true;
}

void StartOutput(std::function<void(float*, uint32_t)> render) {
    std::promise<void> opened;
    std::future<void> known = opened.get_future();
    std::thread([render, opened = std::move(opened)]() mutable {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (std::getenv("PON_AUDIO_NULL")) {  // LOCAL (PON) agent/cutcomposite: test runs: no device at all, the mix on the PC's clock
            opened.set_value();
            LOGR("audio: PON_AUDIO_NULL, no device; the mix (and PON_AUDIO_DUMP) starts now");
            std::vector<float> buf(kFrames * kChannels);
            const auto start = std::chrono::steady_clock::now();
            for (uint64_t done = 0;; Sleep(1))
                for (; start + done * std::chrono::milliseconds(10) <= std::chrono::steady_clock::now(); done++) {
                    render(buf.data(), kFrames);
                    DumpMix(buf.data(), kFrames);
                }
        }
        WatchDefaultDevice();  // LOCAL (PON)
        std::optional<Output> out = Open();
        opened.set_value();
        if (!out) LOGE("audio: XAudio2 unavailable, no sound");
        uint32_t stalled = 0;  // LOCAL (PON) agent/cutcomposite: stalls in a row
        for (;;) {
            if (out) {
                const uint32_t before = g_stall_total;
                const auto from = std::chrono::steady_clock::now();
                Pump(*out, render);
                Close(*out);
                g_reopens++;
                LOGR("audio: output device lost, reopening");
                // LOCAL (PON) agent/cutcomposite: a device that is there but takes no sound (a wireless headset switched off) held the
                // mix still: 2 s of waiting per try, for ever, so every sound and film sound of the game stood too. The mix now
                // runs on unheard between the tries (1, 2, 4, 8 s), unless Windows' default output changes.
                if (g_stall_total == before || std::chrono::steady_clock::now() - from > std::chrono::seconds(10)) stalled = 0;
                if (g_stall_total != before) {
                    g_device.lost = false;
                    for (uint32_t k = 0; k < (1u << std::min(stalled, 3u)) && !g_device.lost; k++) RenderUnheard(render);
                    stalled++;
                }
            } else {
                RenderUnheard(render);
            }
            out = Open();
        }
    }).detach();
    known.wait();
}

}  // namespace audio
