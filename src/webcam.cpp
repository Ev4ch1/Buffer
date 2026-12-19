// Webcam: Media Foundation device source -> async source reader (smallest native mode >= overlay
// size, ~30 fps, uncompressed preferred) -> NV12/YUY2 (BGRA fallback) uploaded into a small D3D11
// texture. The video pipeline's overlay pixel shader samples that texture into each encoded frame.
// Frames arrive on MF's work queue via a callback, so no thread ever blocks on the camera.
#include "replay.h"
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <algorithm>
#include <cmath>

struct Webcam;
namespace { void Upload(Webcam* c, IMFSample* s); }

// Refcounted separately from Webcam: MF may deliver a late callback after Stop, so the
// callback outlives the Webcam and simply ignores frames once detached (owner == nullptr).
class ReaderCallback : public IMFSourceReaderCallback {
public:
    std::mutex m;
    Webcam* owner = nullptr;
    IMFSourceReader* reader = nullptr;  // weak; valid while owner is set
    HANDLE wake = nullptr;              // signalled on stream error
    STDMETHODIMP QueryInterface(REFIID iid, void** pv) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFSourceReaderCallback)) { *pv = static_cast<IMFSourceReaderCallback*>(this); AddRef(); return S_OK; }
        *pv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
    STDMETHODIMP_(ULONG) Release() override { ULONG r = --ref_; if (!r) delete this; return r; }
    STDMETHODIMP OnReadSample(HRESULT hr, DWORD, DWORD flags, LONGLONG, IMFSample* s) override {
        std::lock_guard<std::mutex> l(m);
        if (!owner) return S_OK;
        if (FAILED(hr) || (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM))) {
            Log("Webcam: stream ended (0x%08X), reopening", (unsigned)hr);
            SetEvent(wake);
            return S_OK;
        }
        if (s) Upload(owner, s);
        if (FAILED(reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, nullptr, nullptr, nullptr))) SetEvent(wake);
        return S_OK;
    }
    STDMETHODIMP OnFlush(DWORD) override { return S_OK; }
    STDMETHODIMP OnEvent(DWORD, IMFMediaEvent*) override { return S_OK; }
private:
    std::atomic<ULONG> ref_{1};
};

struct Webcam {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    int targetW = 320;
    bool yuy2Ok = true;

    std::atomic<bool> stop{false};
    HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);  // stop or stream error
    std::thread th;                     // supervisor: opens/reopens; idle (blocked on `wake`) while streaming
    std::mutex m;                       // guards tex/w/h/fmt/gen/ready and source
    ComPtr<IMFMediaSource> source;
    ComPtr<ID3D11Texture2D> tex;
    UINT w = 0, h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_NV12;
    bool ready = false;
    uint64_t gen = 0;
    std::vector<uint8_t> tmp;
};

namespace {

// Settings preview: a small BGRA copy of the newest camera frame, made only while Settings asks for it.
std::atomic<bool> g_prevWant{false};
std::mutex g_prevMx;
std::vector<uint32_t> g_prevPx;
int g_prevW = 0, g_prevH = 0;
ULONGLONG g_prevAt = 0;   // GetTickCount64 of the newest thumbnail

inline uint8_t Clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
inline uint32_t Yuv(int y, int u, int v) {   // BT.601 limited range -> 0xFFRRGGBB
    const int c = 298 * (y - 16), d = u - 128, e = v - 128;
    return 0xFF000000u | (uint32_t)Clamp8((c + 409 * e + 128) >> 8) << 16 | (uint32_t)Clamp8((c - 100 * d - 208 * e + 128) >> 8) << 8 |
           Clamp8((c + 516 * d + 128) >> 8);
}
// Nearest-neighbour thumbnail (~200 px wide) straight from the locked camera buffer; at most 10 a second.
void MaybeThumbnail(const BYTE* src, LONG pitch, UINT w, UINT h, DXGI_FORMAT fmt) {
    if (!g_prevWant.load(std::memory_order_relaxed) || !w || !h) return;
    const ULONGLONG now = GetTickCount64();
    {
        std::lock_guard<std::mutex> l(g_prevMx);
        if (now - g_prevAt < 100) return;
    }
    const int tw = (int)std::min<UINT>(w, 200), th = std::max(1, (int)((uint64_t)h * tw / w));
    std::vector<uint32_t> px((size_t)tw * th);
    for (int ty = 0; ty < th; ty++) {
        const UINT y = (UINT)((uint64_t)ty * h / th);
        const BYTE* row = src + (size_t)y * pitch;
        const BYTE* uv = fmt == DXGI_FORMAT_NV12 ? src + (size_t)pitch * h + (size_t)(y / 2) * pitch : nullptr;
        for (int tx = 0; tx < tw; tx++) {
            const UINT x = (UINT)((uint64_t)tx * w / tw);
            uint32_t c;
            if (fmt == DXGI_FORMAT_NV12) c = Yuv(row[x], uv[x & ~1u], uv[(x & ~1u) + 1]);
            else if (fmt == DXGI_FORMAT_YUY2) { const BYTE* q = row + (size_t)(x & ~1u) * 2; c = Yuv(row[(size_t)x * 2], q[1], q[3]); }
            else { const BYTE* q = row + (size_t)x * 4; c = 0xFF000000u | (uint32_t)q[2] << 16 | (uint32_t)q[1] << 8 | q[0]; }
            px[(size_t)ty * tw + tx] = c;
        }
    }
    std::lock_guard<std::mutex> l(g_prevMx);
    g_prevPx.swap(px);
    g_prevW = tw; g_prevH = th; g_prevAt = now;
}

bool OpenCamera(Webcam* c, ReaderCallback* cb, ComPtr<IMFSourceReader>& reader, UINT& w, UINT& h, DXGI_FORMAT& fmt) {
    ComPtr<IMFAttributes> a;
    MFCreateAttributes(&a, 1);
    a->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    IMFActivate** devs = nullptr;
    UINT32 n = 0;
    if (FAILED(MFEnumDeviceSources(a.Get(), &devs, &n)) || n == 0) { CoTaskMemFree(devs); return false; }
    ComPtr<IMFMediaSource> src;
    HRESULT hr = devs[0]->ActivateObject(IID_PPV_ARGS(&src));
    WCHAR* name = nullptr; UINT32 len = 0;
    devs[0]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len);
    std::string camName = name ? Narrow(name) : "?";
    CoTaskMemFree(name);
    for (UINT32 i = 0; i < n; i++) devs[i]->Release();
    CoTaskMemFree(devs);
    if (FAILED(hr)) return false;

    ComPtr<IMFAttributes> ra;
    MFCreateAttributes(&ra, 2);
    ra->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);  // decode/convert only if needed
    ra->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, cb);
    if (FAILED(MFCreateSourceReaderFromMediaSource(src.Get(), ra.Get(), &reader))) { src->Shutdown(); return false; }

    // Choose a native mode: fps >= 24, width >= target (smallest such), uncompressed preferred, fps closest to 30.
    ComPtr<IMFMediaType> best;
    double bestScore = -1e18;
    const DWORD VS = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;
    for (DWORD i = 0;; i++) {
        ComPtr<IMFMediaType> t;
        if (FAILED(reader->GetNativeMediaType(VS, i, &t))) break;
        GUID sub{};
        t->GetGUID(MF_MT_SUBTYPE, &sub);
        UINT32 tw = 0, thh = 0, fn = 0, fd = 1;
        MFGetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, &tw, &thh);
        MFGetAttributeRatio(t.Get(), MF_MT_FRAME_RATE, &fn, &fd);
        if (!tw || !thh) continue;
        double fps = fd ? (double)fn / fd : 0;
        bool uncompressed = sub == MFVideoFormat_YUY2 || sub == MFVideoFormat_NV12;
        bool known = uncompressed || sub == MFVideoFormat_MJPG || sub == MFVideoFormat_RGB32 || sub == MFVideoFormat_RGB24;
        double score = 0;
        if (fps >= 24) score += 1e12;
        if ((int)tw >= c->targetW) score += 1e11 - (double)tw * thh * 10;  // smallest that still covers overlay
        else score += (double)tw * thh * 10;                               // else largest available
        if (uncompressed) score += 1e5;
        if (known) score += 5e4;
        score -= std::fabs(fps - 30) * 100;
        if (score > bestScore) { bestScore = score; best = t; }
    }
    if (!best) { src->Shutdown(); return false; }
    reader->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    reader->SetStreamSelection(VS, TRUE);
    if (FAILED(reader->SetCurrentMediaType(VS, nullptr, best.Get()))) { src->Shutdown(); return false; }

    GUID nsub{};
    best->GetGUID(MF_MT_SUBTYPE, &nsub);
    MFGetAttributeSize(best.Get(), MF_MT_FRAME_SIZE, &w, &h);
    w &= ~1u; h &= ~1u;
    UINT32 fn = 30, fd = 1;
    MFGetAttributeRatio(best.Get(), MF_MT_FRAME_RATE, &fn, &fd);

    auto setOut = [&](const GUID& sub) -> bool {
        if (sub == nsub) return true;  // passthrough, zero conversion
        ComPtr<IMFMediaType> o;
        MFCreateMediaType(&o);
        o->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        o->SetGUID(MF_MT_SUBTYPE, sub);
        MFSetAttributeSize(o.Get(), MF_MT_FRAME_SIZE, w, h);
        MFSetAttributeRatio(o.Get(), MF_MT_FRAME_RATE, fn, fd);
        o->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        return SUCCEEDED(reader->SetCurrentMediaType(VS, nullptr, o.Get()));
    };
    // Prefer YUV the GPU converts for free: native NV12/YUY2 is a pure passthrough (no CPU work).
    fmt = DXGI_FORMAT_UNKNOWN;
    if (c->yuy2Ok) {
        if (nsub == MFVideoFormat_YUY2 && setOut(MFVideoFormat_YUY2)) fmt = DXGI_FORMAT_YUY2;
        else if (setOut(MFVideoFormat_NV12)) fmt = DXGI_FORMAT_NV12;
        else if (setOut(MFVideoFormat_YUY2)) fmt = DXGI_FORMAT_YUY2;
    }
    if (fmt == DXGI_FORMAT_UNKNOWN) {
        if (!setOut(MFVideoFormat_RGB32)) { src->Shutdown(); return false; }
        fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    }

    char fcc[5] = { (char)(nsub.Data1), (char)(nsub.Data1 >> 8), (char)(nsub.Data1 >> 16), (char)(nsub.Data1 >> 24), 0 };
    if (nsub.Data1 < 256) strcpy_s(fcc, "RGB");
    const char* outName = fmt == DXGI_FORMAT_NV12 ? "NV12" : fmt == DXGI_FORMAT_YUY2 ? "YUY2" : "BGRA";
    Log("Webcam: \"%s\" %ux%u @ %.0f fps (%s -> %s%s)", camName.c_str(), w, h, fd ? (double)fn / fd : 0.0, fcc, outName,
        IsEqualGUID(nsub, fmt == DXGI_FORMAT_NV12 ? MFVideoFormat_NV12 : fmt == DXGI_FORMAT_YUY2 ? MFVideoFormat_YUY2 : MFVideoFormat_RGB32) ? ", passthrough" : ", converted");
    std::lock_guard<std::mutex> l(c->m);
    c->source = src;
    return true;
}

void Upload(Webcam* c, IMFSample* s) {
    const UINT w = c->w, h = c->h;
    const DXGI_FORMAT fmt = c->fmt;
    ComPtr<IMFMediaBuffer> b;
    if (FAILED(s->GetBufferByIndex(0, &b))) return;
    const bool bgra = fmt == DXGI_FORMAT_B8G8R8A8_UNORM;
    const UINT rowBytes = fmt == DXGI_FORMAT_NV12 ? w : fmt == DXGI_FORMAT_YUY2 ? w * 2 : w * 4;
    const UINT rows = fmt == DXGI_FORMAT_NV12 ? h * 3 / 2 : h;  // NV12: Y rows then interleaved UV rows
    BYTE* p = nullptr;
    LONG pitch = 0;
    ComPtr<IMF2DBuffer> b2;
    bool locked2d = SUCCEEDED(b.As(&b2)) && SUCCEEDED(b2->Lock2D(&p, &pitch));
    DWORD len = 0;
    if (!locked2d) {
        if (FAILED(b->Lock(&p, nullptr, &len))) return;
        pitch = (LONG)rowBytes;
        if (len < (DWORD)rowBytes * rows) { b->Unlock(); return; }
        if (bgra) { p += (size_t)(h - 1) * rowBytes; pitch = -pitch; }  // RGB32 is bottom-up in plain buffers
    }
    const BYTE* src = p;
    LONG srcPitch = pitch;
    if (pitch < 0 || bgra) {  // normalize rows (and force alpha=255 for BGRA); YUV is uploaded as-is
        c->tmp.resize((size_t)rowBytes * rows);
        for (UINT y = 0; y < rows; y++) {
            BYTE* dst = c->tmp.data() + (size_t)y * rowBytes;
            memcpy(dst, p + (ptrdiff_t)y * pitch, rowBytes);
            if (bgra) for (UINT x = 0; x < w; x++) dst[x * 4 + 3] = 255;
        }
        src = c->tmp.data();
        srcPitch = (LONG)rowBytes;
    }
    c->ctx->UpdateSubresource(c->tex.Get(), 0, nullptr, src, (UINT)srcPitch, 0);
    MaybeThumbnail(src, srcPitch, w, h, fmt);
    if (locked2d) b2->Unlock2D(); else b->Unlock();
    if (!c->ready) { std::lock_guard<std::mutex> l(c->m); c->ready = true; }
}

void CamLoop(Webcam* c) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MakeBackgroundThread(L"RB webcam");
    bool warned = false;
    while (!c->stop) {
        ComPtr<IMFSourceReader> reader;
        UINT w = 0, h = 0;
        DXGI_FORMAT fmt = DXGI_FORMAT_NV12;
        auto cb = new ReaderCallback();
        cb->wake = c->wake;
        if (!OpenCamera(c, cb, reader, w, h, fmt)) {
            cb->Release();
            if (!warned) Log("Webcam: none found or in use by another app (retrying every 5 s)");
            warned = true;
            WaitForSingleObject(c->wake, 5000);  // returns early on stop
            continue;
        }
        warned = false;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = fmt;
        // Sampled directly by the overlay pixel shader (NV12 via R8/R8G8 plane views, YUY2 via RGBA8).
        td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> tex;
        bool texOk = SUCCEEDED(c->dev->CreateTexture2D(&td, nullptr, &tex));
        if (texOk) {
            {
                std::lock_guard<std::mutex> l(c->m);
                c->tex = tex; c->w = w; c->h = h; c->fmt = fmt; c->ready = false; c->gen++;
            }
            {
                std::lock_guard<std::mutex> l(cb->m);
                cb->owner = c;
                cb->reader = reader.Get();
            }
            if (FAILED(reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, nullptr, nullptr, nullptr))) SetEvent(c->wake);
            WaitForSingleObject(c->wake, INFINITE);  // idle until stop or a stream error
        } else Log("Webcam: texture create failed");

        {   // detach: any in-flight or late callback now ignores the frame
            std::lock_guard<std::mutex> l(cb->m);
            cb->owner = nullptr;
            cb->reader = nullptr;
        }
        {
            std::lock_guard<std::mutex> l(c->m);
            c->tex.Reset(); c->ready = false; c->gen++;
            if (c->source) c->source->Shutdown();
            c->source.Reset();
        }
        reader.Reset();
        cb->Release();
        if (!texOk) break;
        if (!c->stop) WaitForSingleObject(c->wake, 1000);  // brief pause before reopening
    }
    CoUninitialize();
}

}  // namespace

Webcam* WebcamStart(ID3D11Device* dev, int targetW, bool yuy2Ok) {
    auto c = new Webcam();
    c->dev = dev;
    dev->GetImmediateContext(&c->ctx);
    c->targetW = targetW;
    c->yuy2Ok = yuy2Ok;
    c->th = std::thread(CamLoop, c);
    return c;
}

void WebcamStop(Webcam* c) {
    if (!c) return;
    c->stop = true;
    SetEvent(c->wake);
    if (c->th.joinable()) c->th.join();
    CloseHandle(c->wake);
    delete c;
}

void WebcamPreviewWanted(bool on) {
    g_prevWant = on;
    if (!on) {   // Settings closed: drop the thumbnail
        std::lock_guard<std::mutex> l(g_prevMx);
        std::vector<uint32_t>().swap(g_prevPx);
        g_prevW = g_prevH = 0;
        g_prevAt = 0;
    }
}

bool WebcamPreviewFrame(std::vector<uint32_t>& bgra, int& w, int& h) {
    std::lock_guard<std::mutex> l(g_prevMx);
    if (g_prevPx.empty() || GetTickCount64() - g_prevAt > 1000) return false;
    bgra = g_prevPx;
    w = g_prevW; h = g_prevH;
    return true;
}

bool WebcamCurrent(Webcam* c, ComPtr<ID3D11Texture2D>& tex, UINT& w, UINT& h, UINT& fmt, uint64_t& gen) {
    std::lock_guard<std::mutex> l(c->m);
    if (!c->ready || !c->tex) return false;
    tex = c->tex; w = c->w; h = c->h; fmt = (UINT)c->fmt; gen = c->gen;
    return true;
}
