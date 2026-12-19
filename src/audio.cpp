// Audio: WASAPI loopback (game/system) + mic (the Windows defaults, or the devices chosen in Settings)
//        -> 48 kHz stereo float FIFOs (mic optionally downmixed to centred mono)
//        -> clocked mixer -> 16-bit PCM -> Media Foundation AAC-LC encoder.
// With separate_audio_tracks, the same mixer thread also encodes the game and the mic on their own
// (tracks 2 and 3) next to the mix (track 1): no extra threads, the same 10 ms loop.
#include "replay.h"
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <avrt.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <wmcodecdsp.h>
#include <algorithm>
#include <cmath>

namespace {

constexpr int kRate = 48000;
constexpr int kAacFrame = 1024;
constexpr int64_t kMixDelay = kHnsPerSec / 20;  // mixer runs 50 ms behind real time to absorb capture jitter

struct Fmt { UINT ch = 2, rate = kRate, bits = 32, align = 8; bool isFloat = true; };

struct Source {
    const char* name = "";
    bool loopback = false;
    std::wstring deviceId;            // "" = the Windows default
    bool mono = false;                // mic: centre a one-sided / mono input in both channels
    std::atomic<float> gain{1.0f};
    std::mutex m;
    std::deque<float> fifo;  // interleaved stereo @ 48 kHz
    std::thread th;
    // linear resampler state
    double pos = 0.0;
    float prevL = 0, prevR = 0;
    std::vector<float> tmp;
};

std::atomic<bool> g_stop{false};
std::atomic<bool> g_paused{false};
std::vector<std::unique_ptr<Source>> g_sources;
std::thread g_mixer;
ReplayBuffer* g_rb = nullptr;
int g_aacBytesPerSec = 20000;
bool g_separate = false;

Fmt FromWfx(const WAVEFORMATEX* w) {
    Fmt f;
    f.ch = w->nChannels; f.rate = w->nSamplesPerSec; f.bits = w->wBitsPerSample; f.align = w->nBlockAlign;
    f.isFloat = w->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
    if (w->wFormatTag == WAVE_FORMAT_EXTENSIBLE)
        f.isFloat = IsEqualGUID(reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(w)->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != 0;
    return f;
}

inline float ReadSample(const BYTE* frame, UINT c, const Fmt& f) {
    switch (f.bits) {
        case 32: return f.isFloat ? reinterpret_cast<const float*>(frame)[c]
                                  : reinterpret_cast<const int32_t*>(frame)[c] / 2147483648.0f;
        case 16: return reinterpret_cast<const int16_t*>(frame)[c] / 32768.0f;
        case 24: { const BYTE* p = frame + c * 3; int32_t v = (p[0] << 8) | (p[1] << 16) | (p[2] << 24); return v / 2147483648.0f; }
        case 8:  return (frame[c] - 128) / 128.0f;
    }
    return 0.0f;
}

void Convert(Source* s, const Fmt& f, const BYTE* data, UINT32 frames) {
    // 1) to stereo float at source rate
    s->tmp.resize((size_t)frames * 2);
    double eL = 0, eR = 0;
    for (UINT32 i = 0; i < frames; i++) {
        float l = 0, r = 0;
        if (data) {
            const BYTE* fr = data + (size_t)i * f.align;
            l = ReadSample(fr, 0, f);
            r = f.ch > 1 ? ReadSample(fr, 1, f) : l;
        }
        s->tmp[2 * i] = l; s->tmp[2 * i + 1] = r;
        eL += (double)l * l; eR += (double)r * r;
    }
    if (s->mono && data && frames) {
        // Interfaces (XLR / USB) often deliver the mic on input 1 only, so it would play in one ear. Use the live
        // channel when the other is (near) silent, else average the two; both channels then carry the result.
        const int mode = eR < eL * 0.01 ? 1 : eL < eR * 0.01 ? 2 : 0;
        for (UINT32 i = 0; i < frames; i++) {
            const float l = s->tmp[2 * i], r = s->tmp[2 * i + 1];
            const float m = mode == 1 ? l : mode == 2 ? r : (l + r) * 0.5f;
            s->tmp[2 * i] = s->tmp[2 * i + 1] = m;
        }
    }
    std::lock_guard<std::mutex> lk(s->m);
    if (f.rate == kRate) {
        s->fifo.insert(s->fifo.end(), s->tmp.begin(), s->tmp.end());
    } else if (frames > 0) {
        // 2) streaming linear resample to 48 kHz (index -1 = last sample of previous buffer)
        const double step = (double)f.rate / kRate;
        const double last = (double)frames - 1;
        double p = s->pos;
        while (p < last) {
            int i = (int)std::floor(p);
            double fr = p - i;
            float aL = i < 0 ? s->prevL : s->tmp[2 * i], aR = i < 0 ? s->prevR : s->tmp[2 * i + 1];
            float bL = s->tmp[2 * (i + 1)], bR = s->tmp[2 * (i + 1) + 1];
            s->fifo.push_back(aL + (float)((bL - aL) * fr));
            s->fifo.push_back(aR + (float)((bR - aR) * fr));
            p += step;
        }
        s->pos = p - frames;
        s->prevL = s->tmp[2 * (frames - 1)]; s->prevR = s->tmp[2 * (frames - 1) + 1];
    }
    // never let a stalled mixer grow memory: keep at most 2 s
    if (s->fifo.size() > (size_t)kRate * 4) s->fifo.erase(s->fifo.begin(), s->fifo.end() - kRate * 4);
}

std::wstring DefaultId(IMMDeviceEnumerator* en, bool loopback) {
    ComPtr<IMMDevice> d;
    if (FAILED(en->GetDefaultAudioEndpoint(loopback ? eRender : eCapture, eConsole, &d))) return {};
    LPWSTR id = nullptr;
    d->GetId(&id);
    std::wstring r = id ? id : L"";
    CoTaskMemFree(id);
    return r;
}

// The pinned device when it is present and active, else the default endpoint. pinned = we got the pinned one.
HRESULT OpenEndpoint(IMMDeviceEnumerator* en, Source* s, ComPtr<IMMDevice>& dev, bool& pinned) {
    pinned = false;
    if (!s->deviceId.empty()) {
        DWORD state = 0;
        if (SUCCEEDED(en->GetDevice(s->deviceId.c_str(), &dev)) && SUCCEEDED(dev->GetState(&state)) && state == DEVICE_STATE_ACTIVE) {
            pinned = true;
            return S_OK;
        }
        dev.Reset();
    }
    return en->GetDefaultAudioEndpoint(s->loopback ? eRender : eCapture, eConsole, &dev);
}
bool PinnedAvailable(IMMDeviceEnumerator* en, const std::wstring& id) {
    ComPtr<IMMDevice> d;
    DWORD state = 0;
    return !id.empty() && SUCCEEDED(en->GetDevice(id.c_str(), &d)) && SUCCEEDED(d->GetState(&state)) && state == DEVICE_STATE_ACTIVE;
}

std::string FriendlyName(IMMDevice* d) {
    ComPtr<IPropertyStore> ps;
    if (FAILED(d->OpenPropertyStore(STGM_READ, &ps))) return "?";
    PROPVARIANT v;
    PropVariantInit(&v);
    std::string r = "?";
    if (SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR) r = Narrow(v.pwszVal);
    PropVariantClear(&v);
    return r;
}

void SourceLoop(Source* s) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    // No MMCSS "Audio" boost: a 200 ms WASAPI buffer polled every 10 ms has plenty of slack at below-normal.
    MakeBackgroundThread(L"RB audio capture");
    HANDLE av = nullptr;
    bool warned = false;
    while (!g_stop) {
        ComPtr<IMMDeviceEnumerator> en;
        ComPtr<IMMDevice> dev;
        ComPtr<IAudioClient> client;
        ComPtr<IAudioCaptureClient> cap;
        Fmt fmt;
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
        bool pinned = false;
        if (SUCCEEDED(hr)) hr = OpenEndpoint(en.Get(), s, dev, pinned);
        if (SUCCEEDED(hr) && !s->deviceId.empty() && !pinned && !warned) Log("Audio %s: the chosen device is not connected; using the Windows default until it is back", s->name);
        if (SUCCEEDED(hr)) hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)client.GetAddressOf());
        const DWORD baseFlags = s->loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
        if (SUCCEEDED(hr)) {
            // Ask Windows to hand us 48 kHz stereo float directly (its resampler/downmixer).
            WAVEFORMATEXTENSIBLE want{};
            want.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
            want.Format.nChannels = 2;
            want.Format.nSamplesPerSec = kRate;
            want.Format.wBitsPerSample = 32;
            want.Format.nBlockAlign = 8;
            want.Format.nAvgBytesPerSec = kRate * 8;
            want.Format.cbSize = 22;
            want.Samples.wValidBitsPerSample = 32;
            want.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
            want.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                    baseFlags | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                    2000000, 0, &want.Format, nullptr);
            if (SUCCEEDED(hr)) fmt = FromWfx(&want.Format);
            else {
                // Fallback: device mix format + our own converter.
                client.Reset();
                hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)client.GetAddressOf());
                WAVEFORMATEX* mix = nullptr;
                if (SUCCEEDED(hr)) hr = client->GetMixFormat(&mix);
                if (SUCCEEDED(hr)) { hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, baseFlags, 2000000, 0, mix, nullptr); fmt = FromWfx(mix); }
                CoTaskMemFree(mix);
            }
        }
        if (SUCCEEDED(hr)) hr = client->GetService(IID_PPV_ARGS(&cap));
        if (SUCCEEDED(hr)) hr = client->Start();
        if (FAILED(hr)) {
            if (!warned) Log("Audio %s: no device / open failed 0x%08X (retrying every 2 s)", s->name, (unsigned)hr);
            warned = true;
            for (int i = 0; i < 20 && !g_stop; i++) Sleep(100);
            continue;
        }
        warned = false;
        std::wstring id = DefaultId(en.Get(), s->loopback);
        Log("Audio %s: \"%s\"%s %u Hz %u ch %u-bit%s%s", s->name, FriendlyName(dev.Get()).c_str(), pinned ? " (chosen)" : "", fmt.rate, fmt.ch,
            fmt.bits, fmt.isFloat ? " float" : "", s->mono ? ", mono downmix" : "");
        s->pos = 0; s->prevL = s->prevR = 0;

        int64_t lastCheck = NowHns();
        while (!g_stop) {
            Sleep(10);
            UINT32 pk = 0;
            while (SUCCEEDED(hr = cap->GetNextPacketSize(&pk)) && pk > 0) {
                BYTE* data = nullptr; UINT32 frames = 0; DWORD flags = 0;
                if (FAILED(hr = cap->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;
                Convert(s, fmt, (flags & AUDCLNT_BUFFERFLAGS_SILENT) ? nullptr : data, frames);
                cap->ReleaseBuffer(frames);
            }
            if (FAILED(hr)) { Log("Audio %s: device lost (0x%08X), reopening", s->name, (unsigned)hr); break; }
            int64_t now = NowHns();
            if (now - lastCheck > 2 * kHnsPerSec) {  // follow default-device changes (headphones etc.)
                lastCheck = now;
                if (pinned) continue;   // a chosen device stays until it disappears (the read above then fails)
                if (!s->deviceId.empty() && PinnedAvailable(en.Get(), s->deviceId)) { Log("Audio %s: the chosen device is back", s->name); break; }
                if (DefaultId(en.Get(), s->loopback) != id) { Log("Audio %s: default device changed", s->name); break; }
            }
        }
        client->Stop();
    }
    if (av) AvRevertMmThreadCharacteristics(av);
    CoUninitialize();
}

// ---------------------------------------------------------------- AAC
struct Aac {
    ComPtr<IMFTransform> t;
    DWORD outCb = 8192;
    int64_t T0 = 0;
    int64_t outPackets = 0;
    int64_t skipped = 0;   // samples discarded while paused
    uint8_t track = 0;     // Packet::track
};

bool InitAac(Aac& a, bool log) {
    HRESULT hr = CoCreateInstance(CLSID_AACMFTEncoder, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&a.t));
    if (FAILED(hr)) { Log("AAC encoder create failed 0x%08X", (unsigned)hr); return false; }
    ComPtr<IMFMediaType> in, out;
    MFCreateMediaType(&in);
    in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    in->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    in->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    in->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kRate);
    in->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    in->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
    in->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kRate * 4);
    if (FAILED(hr = a.t->SetInputType(0, in.Get(), 0))) { Log("AAC SetInputType failed 0x%08X", (unsigned)hr); return false; }
    MFCreateMediaType(&out);
    out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    out->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    out->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    out->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kRate);
    out->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    out->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, g_aacBytesPerSec);
    out->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);  // raw AAC frames
    out->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);
    if (FAILED(hr = a.t->SetOutputType(0, out.Get(), 0))) { Log("AAC SetOutputType failed 0x%08X", (unsigned)hr); return false; }
    MFT_OUTPUT_STREAM_INFO si{};
    a.t->GetOutputStreamInfo(0, &si);
    if (si.cbSize > a.outCb) a.outCb = si.cbSize;
    a.t->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    a.t->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    if (log) Log("AAC-LC encoder: 48 kHz stereo %d kbps", g_aacBytesPerSec * 8 / 1000);
    return true;
}

void DrainAac(Aac& a) {
    for (;;) {
        ComPtr<IMFSample> s;
        ComPtr<IMFMediaBuffer> b;
        MFCreateSample(&s);
        MFCreateMemoryBuffer(a.outCb, &b);
        s->AddBuffer(b.Get());
        MFT_OUTPUT_DATA_BUFFER ob{};
        ob.pSample = s.Get();
        DWORD st = 0;
        HRESULT hr = a.t->ProcessOutput(0, 1, &ob, &st);
        if (ob.pEvents) ob.pEvents->Release();
        if (FAILED(hr)) break;
        BYTE* p = nullptr; DWORD len = 0;
        if (FAILED(b->Lock(&p, nullptr, &len))) break;
        if (len > 0) {
            auto pkt = std::make_shared<Packet>();
            pkt->data.assign(p, p + len);
            pkt->pts = a.T0 + (a.outPackets * kAacFrame + a.skipped) * kHnsPerSec / kRate;
            pkt->key = true;
            pkt->track = a.track;
            g_rb->PushAudio(std::move(pkt));
            a.outPackets++;
        }
        b->Unlock();
    }
}

void EncodeAac(Aac& a, const int16_t* pcm, int64_t pts) {
    ComPtr<IMFSample> s;
    ComPtr<IMFMediaBuffer> b;
    MFCreateSample(&s);
    MFCreateMemoryBuffer(kAacFrame * 4, &b);
    BYTE* p = nullptr;
    b->Lock(&p, nullptr, nullptr);
    memcpy(p, pcm, kAacFrame * 4);
    b->Unlock();
    b->SetCurrentLength(kAacFrame * 4);
    s->AddBuffer(b.Get());
    s->SetSampleTime(pts);
    s->SetSampleDuration((LONGLONG)kAacFrame * kHnsPerSec / kRate);
    HRESULT hr = a.t->ProcessInput(0, s.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) { DrainAac(a); a.t->ProcessInput(0, s.Get(), 0); }
    DrainAac(a);
}

void MixLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MakeBackgroundThread(L"RB audio mix+AAC");
    HANDLE av = nullptr;
    // lane 0 = the mix; lanes 1, 2 = game only, mic only (separate_audio_tracks with both sources on)
    struct Lane { Aac aac; std::vector<int16_t> acc; std::vector<float> pcm; };
    Lane lanes[kAudioTracks];
    const int nLanes = g_separate && g_sources.size() == 2 ? 3 : 1;
    for (int i = 0; i < nLanes; i++) {
        lanes[i].aac.track = (uint8_t)i;
        if (!InitAac(lanes[i].aac, i == 0)) { CoUninitialize(); return; }
    }
    if (nLanes == 3) Log("Separate audio tracks: 1 = game + mic, 2 = game, 3 = mic");
    else if (g_separate) Log("Separate audio tracks: needs both game audio and the microphone on; writing the mix only");
    std::vector<int16_t>& acc = lanes[0].acc;

    const int64_t T0 = NowHns();
    for (auto& l : lanes) l.aac.T0 = T0;
    int64_t produced = 0, encodedFrames = 0;
    std::vector<float>& mix = lanes[0].pcm;
    while (!g_stop) {
        Sleep(10);
        int64_t target = (NowHns() - T0 - kMixDelay) * kRate / kHnsPerSec;
        if (target <= produced) continue;
        size_t need = (size_t)(target - produced);
        if (g_paused) {  // idle: discard input, no mixing or AAC work; keep the timeline in step
            for (auto& s : g_sources) { std::lock_guard<std::mutex> lk(s->m); s->fifo.clear(); }
            encodedFrames += (int64_t)acc.size() / 2;
            for (int i = 0; i < nLanes; i++) {
                lanes[i].aac.skipped += (int64_t)need + (int64_t)lanes[i].acc.size() / 2;
                lanes[i].acc.clear();
            }
            produced += need;
            encodedFrames += need;
            Sleep(40);
            continue;
        }
        mix.assign(need * 2, 0.0f);
        for (int i = 1; i < nLanes; i++) lanes[i].pcm.assign(need * 2, 0.0f);
        int si = 0;
        for (auto& s : g_sources) {
            const int lane = ++si;   // sources are [system, mic]: lanes 1 and 2
            std::lock_guard<std::mutex> lk(s->m);
            size_t avail = s->fifo.size() / 2;
            if (avail > need + kRate / 5) {  // >200 ms backlog (clock drift): drop down to 50 ms
                size_t drop = (avail - need - kRate / 20) * 2;
                s->fifo.erase(s->fifo.begin(), s->fifo.begin() + drop);
                avail = s->fifo.size() / 2;
            }
            size_t take = std::min(avail, need);
            const float g = s->gain.load(std::memory_order_relaxed);
            for (size_t i = 0; i < take * 2; i++) mix[i] += s->fifo[i] * g;
            if (lane < nLanes) for (size_t i = 0; i < take * 2; i++) lanes[lane].pcm[i] = s->fifo[i] * g;
            s->fifo.erase(s->fifo.begin(), s->fifo.begin() + take * 2);
        }
        for (int i = 0; i < nLanes; i++)
            for (float x : lanes[i].pcm) lanes[i].acc.push_back((int16_t)lrintf(std::clamp(x, -1.0f, 1.0f) * 32767.0f));
        produced += need;
        size_t off = 0;
        while (acc.size() - off >= kAacFrame * 2) {   // every lane holds the same number of samples
            const int64_t pts = T0 + encodedFrames * kHnsPerSec / kRate;
            for (int i = 0; i < nLanes; i++) EncodeAac(lanes[i].aac, lanes[i].acc.data() + off, pts);
            encodedFrames += kAacFrame;
            off += kAacFrame * 2;
        }
        for (int i = 0; i < nLanes; i++) lanes[i].acc.erase(lanes[i].acc.begin(), lanes[i].acc.begin() + off);
    }
    if (av) AvRevertMmThreadCharacteristics(av);
    CoUninitialize();
}

}  // namespace

bool StartAudio(const Config& cfg, ReplayBuffer& rb) {
    g_stop = false;
    g_sources.clear();
    g_rb = &rb;
    int kbps = cfg.audio_bitrate_kbps;
    kbps = kbps <= 112 ? 96 : kbps <= 144 ? 128 : kbps <= 176 ? 160 : 192;  // MF AAC encoder accepts only these
    g_aacBytesPerSec = kbps * 1000 / 8;
    g_separate = cfg.separate_audio_tracks;
    if (cfg.capture_system_audio) {
        auto s = std::make_unique<Source>();
        s->name = "system"; s->loopback = true; s->gain = (float)cfg.system_volume;
        s->deviceId = cfg.output_device;
        g_sources.push_back(std::move(s));
    }
    if (cfg.capture_microphone) {
        auto s = std::make_unique<Source>();
        s->name = "mic"; s->loopback = false; s->gain = (float)cfg.mic_volume;
        s->deviceId = cfg.mic_device;
        s->mono = cfg.mono_mic;
        g_sources.push_back(std::move(s));
    }
    if (g_sources.empty()) { Log("Audio disabled"); return true; }
    for (auto& s : g_sources) s->th = std::thread(SourceLoop, s.get());
    g_mixer = std::thread(MixLoop);
    return true;
}

void StopAudio() {
    g_stop = true;
    if (g_mixer.joinable()) g_mixer.join();
    for (auto& s : g_sources) if (s->th.joinable()) s->th.join();
    g_sources.clear();
}

void SetAudioPaused(bool paused) { g_paused = paused; }

std::vector<AudioDevice> ListAudioDevices(bool capture) {
    std::vector<AudioDevice> r;
    ComPtr<IMMDeviceEnumerator> en;
    ComPtr<IMMDeviceCollection> col;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return r;
    if (FAILED(en->EnumAudioEndpoints(capture ? eCapture : eRender, DEVICE_STATE_ACTIVE, &col))) return r;
    UINT n = 0;
    col->GetCount(&n);
    for (UINT i = 0; i < n; i++) {
        ComPtr<IMMDevice> d;
        if (FAILED(col->Item(i, &d))) continue;
        LPWSTR id = nullptr;
        if (FAILED(d->GetId(&id)) || !id) continue;
        AudioDevice a;
        a.id = id;
        CoTaskMemFree(id);
        ComPtr<IPropertyStore> ps;
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps)) && SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR) a.name = v.pwszVal;
        PropVariantClear(&v);
        if (a.name.empty()) a.name = L"Audio device";
        r.push_back(std::move(a));
    }
    return r;
}

void SetAudioGains(double system, double mic) {
    for (auto& s : g_sources) s->gain = (float)(s->loopback ? system : mic);
}
