// Video: DXGI Desktop Duplication -> GPU copy -> D3D11 VideoProcessor (scale + BGRA->NV12)
//        -> webcam overlay pixel shader (rounded corners + border, drawn into the NV12 planes)
//        -> hardware H.264 MFT (fed DXGI surfaces, frames never leave the GPU).
#include "replay.h"
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <strmif.h>
#include <avrt.h>
#include <dwmapi.h>
#include <algorithm>

#define CHK(x) do { HRESULT _hr = (x); if (FAILED(_hr)) { Log("%s failed: 0x%08X (line %d)", #x, (unsigned)_hr, __LINE__); return false; } } while (0)

namespace {

constexpr int kPool = 16;

struct Video {
    Config cfg;
    ReplayBuffer* rb = nullptr;
    int fps = 60, outW = 0, outH = 0, bitrate = 0;

    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput1> output;
    LUID luid{};
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11VideoDevice> vdev;
    ComPtr<ID3D11VideoContext> vctx;

    ComPtr<IDXGIOutputDuplication> dup;
    int64_t lastDupTry = 0;
    bool dupWarned = false;
    HRESULT lastDupHr = S_OK;      // last DuplicateOutput result (health check)
    int64_t dupFailSince = 0;      // when duplication started failing (0 = working)
    std::atomic<bool> lost{false}; // pipeline is dead; the main thread restarts it

    ComPtr<ID3D11Texture2D> src;
    UINT srcW = 0, srcH = 0;
    DXGI_FORMAT srcFmt = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11VideoProcessorEnumerator> vpEnum;
    ComPtr<ID3D11VideoProcessor> vp;
    ComPtr<ID3D11VideoProcessorInputView> inView;
    ComPtr<ID3D11Texture2D> pool[kPool];
    ComPtr<ID3D11VideoProcessorOutputView> outView[kPool];
    unsigned poolIdx = 0;
    bool haveFrame = false;

    UINT resetToken = 0;
    ComPtr<IMFDXGIDeviceManager> mgr;
    ComPtr<IMFTransform> enc;
    ComPtr<ICodecAPI> codec;
    ComPtr<IMFMediaEventGenerator> events;
    bool async = false, providesSamples = false;
    DWORD inId = 0, outId = 0, outCb = 0;

    // Async MFT input handoff: credits = unanswered METransformNeedInput events.
    // If a frame is ready but no credit, it waits in `pending` and is submitted the
    // instant the encoder asks (a newer frame replaces it = one dropped frame).
    std::mutex inMutex;
    int credits = 0;
    ComPtr<IMFSample> pending;
    std::atomic<int> framesSinceKey{0};
    std::atomic<bool> stop{false};
    std::atomic<bool> evDone{false};
    std::thread capThread, evThread;

    std::vector<uint8_t> sps, pps;
    std::atomic<uint64_t> framesIn{0}, framesDropped{0}, packetsOut{0};

    // Live options (webcam, accent, only_record_games). Written by SetVideoOptions on the UI
    // thread, copied by the capture thread when `optsDirty` is set.
    std::mutex optMutex;
    Config opts;
    std::atomic<bool> optsDirty{true};

    // Webcam overlay, drawn by a pixel shader straight into each NV12 frame. Capture thread only.
    Webcam* cam = nullptr;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11SamplerState> samp;
    ComPtr<ID3D11BlendState> blend;
    ComPtr<ID3D11RasterizerState> rast;
    ComPtr<ID3D11RenderTargetView> rtvY[kPool], rtvUV[kPool];
    bool overlayOk = false;
    ComPtr<ID3D11ShaderResourceView> camA, camB;
    uint64_t camGen = 0;
    UINT camW = 0, camH = 0, camFmt = 0;

    // Smart idle: pause capture+encode while no fullscreen/borderless window is in front.
    HMONITOR hmon = nullptr;
    bool paused = false;
};
void (*g_pauseCb)(bool paused) = nullptr;
std::atomic<bool> g_userPause{ false };   // Pause button; outlives pipeline restarts
void (*g_lostCb)() = nullptr;
std::wstring g_encTag;     // short name of the running encoder (Control Hub telemetry)
bool g_wrongGpu = false;   // last StartVideo failed because this process's GPU can't duplicate the monitor
// Each pipeline thread (and the thread that called StartVideo) sees its own Video*, so a
// restarted pipeline never shares state with a previous instance's lingering threads.
thread_local Video* V = nullptr;

// ---------------------------------------------------------------- setup helpers
// Every (adapter, output) pair that shows the wanted monitor, in DXGI order. index -1 = the primary
// monitor. On hybrid (Optimus / AMD switchable) laptops the same panel can appear under more than one
// adapter, but only the GPU that actually scans it out can duplicate it; StartVideo tries each in turn.
struct OutputCandidate { ComPtr<IDXGIAdapter1> adapter; ComPtr<IDXGIOutput1> output; };

std::vector<OutputCandidate> FindOutputs(int index) {
    std::vector<OutputCandidate> all;
    std::vector<HMONITOR> mons;
    ComPtr<IDXGIFactory1> f;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return all;
    for (UINT a = 0;; a++) {
        ComPtr<IDXGIAdapter1> ad;
        if (f->EnumAdapters1(a, &ad) == DXGI_ERROR_NOT_FOUND) break;
        for (UINT o = 0;; o++) {
            ComPtr<IDXGIOutput> out;
            if (ad->EnumOutputs(o, &out) == DXGI_ERROR_NOT_FOUND) break;
            ComPtr<IDXGIOutput1> o1;
            DXGI_OUTPUT_DESC od;
            if (FAILED(out.As(&o1)) || FAILED(out->GetDesc(&od)) || !od.AttachedToDesktop) continue;
            all.push_back({ ad, o1 });
            if (std::find(mons.begin(), mons.end(), od.Monitor) == mons.end()) mons.push_back(od.Monitor);
        }
    }
    HMONITOR want = MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    if (index >= 0) {
        if (index < (int)mons.size()) want = mons[index];
        else Log("Monitor index %d not found, using the primary monitor", index);
    }
    std::vector<OutputCandidate> r;
    for (auto& c : all) { DXGI_OUTPUT_DESC od; c.output->GetDesc(&od); if (od.Monitor == want) r.push_back(c); }
    return r;
}

bool CreateDevice() {
    D3D_FEATURE_LEVEL fl[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    CHK(D3D11CreateDevice(V->adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                          D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                          fl, 2, D3D11_SDK_VERSION, &V->dev, nullptr, &V->ctx));
    ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(V->ctx.As(&mt))) mt->SetMultithreadProtected(TRUE);  // MFT uses the device from its own threads
    CHK(V->dev.As(&V->vdev));
    CHK(V->ctx.As(&V->vctx));
    CHK(MFCreateDXGIDeviceManager(&V->resetToken, &V->mgr));
    CHK(V->mgr->ResetDevice(V->dev.Get(), V->resetToken));
    return true;
}

bool CreatePool() {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = V->outW;
    td.Height = V->outH;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
    if (FAILED(V->dev->CreateTexture2D(&td, nullptr, &V->pool[0]))) {
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        CHK(V->dev->CreateTexture2D(&td, nullptr, &V->pool[0]));
    }
    for (int i = 1; i < kPool; i++) CHK(V->dev->CreateTexture2D(&td, nullptr, &V->pool[i]));
    return true;
}

// ---------------------------------------------------------------- webcam overlay (GPU)
#include "overlay_vs.h"
#include "overlay_ps.h"

struct OverlayCB { float camRect[4]; float prm[4]; float border[4]; float camSize[4]; };

bool InitOverlay() {
    CHK(V->dev->CreateVertexShader(g_overlayVS, sizeof g_overlayVS, nullptr, &V->vs));
    CHK(V->dev->CreatePixelShader(g_overlayPS, sizeof g_overlayPS, nullptr, &V->ps));
    D3D11_BUFFER_DESC bd{ sizeof(OverlayCB), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER };
    CHK(V->dev->CreateBuffer(&bd, nullptr, &V->cb));
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    CHK(V->dev->CreateSamplerState(&sd, &V->samp));
    D3D11_BLEND_DESC bl{};
    bl.RenderTarget[0].BlendEnable = TRUE;
    bl.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bl.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bl.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    CHK(V->dev->CreateBlendState(&bl, &V->blend));
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    CHK(V->dev->CreateRasterizerState(&rd, &V->rast));
    // Per-plane render targets on the NV12 encoder surfaces (D3D11.1 planar RTVs).
    for (int i = 0; i < kPool; i++) {
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        rv.Format = DXGI_FORMAT_R8_UNORM;
        CHK(V->dev->CreateRenderTargetView(V->pool[i].Get(), &rv, &V->rtvY[i]));
        rv.Format = DXGI_FORMAT_R8G8_UNORM;
        CHK(V->dev->CreateRenderTargetView(V->pool[i].Get(), &rv, &V->rtvUV[i]));
    }
    return true;
}

// BT.709 limited-range YUV of an 0xRRGGBB colour (matches what the encoder receives).
void AccentToYuv(uint32_t rgb, float out[4]) {
    float r = ((rgb >> 16) & 255) / 255.0f, g = ((rgb >> 8) & 255) / 255.0f, b = (rgb & 255) / 255.0f;
    float y = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    out[0] = 16.0f / 255 + y * 219.0f / 255;
    out[1] = 0.5f + (b - y) / 1.8556f * 224.0f / 255;
    out[2] = 0.5f + (r - y) / 1.5748f * 224.0f / 255;
    out[3] = 0;
}

void DrawOverlay(unsigned i, const Config& o) {
    if (!V->overlayOk || !V->cam) return;
    ComPtr<ID3D11Texture2D> tex;
    UINT w = 0, h = 0, fmt = 0;
    uint64_t gen = 0;
    if (!WebcamCurrent(V->cam, tex, w, h, fmt, gen)) return;
    if (gen != V->camGen) {  // new camera texture: (re)create shader views
        V->camGen = gen;
        V->camA.Reset(); V->camB.Reset();
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D.MipLevels = 1;
        sv.Format = fmt == DXGI_FORMAT_NV12 ? DXGI_FORMAT_R8_UNORM : fmt == DXGI_FORMAT_YUY2 ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
        HRESULT hr = V->dev->CreateShaderResourceView(tex.Get(), &sv, &V->camA);
        if (SUCCEEDED(hr) && fmt == DXGI_FORMAT_NV12) {
            sv.Format = DXGI_FORMAT_R8G8_UNORM;
            hr = V->dev->CreateShaderResourceView(tex.Get(), &sv, &V->camB);
        }
        if (FAILED(hr)) { Log("Webcam: shader view failed 0x%08X", (unsigned)hr); V->camA.Reset(); V->camB.Reset(); }
        V->camW = w; V->camH = h; V->camFmt = fmt;
    }
    if (!V->camA) return;

    double scale = std::clamp(o.webcam_scale, 0.05, 0.6);
    int bw = std::clamp(o.webcam_border_width, 0, 20);
    int ow = ((int)(V->outW * scale)) & ~1;
    int oh = ((int)((double)ow * V->camH / V->camW)) & ~1;
    if (ow < 16 || oh < 16) return;
    int m = ((V->outH / 48) & ~1) + bw;
    int corner = CornerIndex(o.webcam_corner);
    int x = (corner & 1) ? V->outW - ow - m : m;
    int y = (corner & 2) ? V->outH - oh - m : m;
    float radius = o.webcam_rounded ? std::min(ow, oh) * 0.12f : 0.0f;

    OverlayCB c{};
    c.camRect[0] = (float)x; c.camRect[1] = (float)y; c.camRect[2] = (float)ow; c.camRect[3] = (float)oh;
    c.prm[0] = radius; c.prm[1] = (float)bw;
    c.prm[2] = V->camFmt == DXGI_FORMAT_NV12 ? 0.0f : V->camFmt == DXGI_FORMAT_YUY2 ? 1.0f : 2.0f;
    AccentToYuv(AccentRGB(o), c.border);
    c.camSize[0] = (float)V->camW; c.camSize[1] = (float)V->camH;

    // Lock the device across the whole sequence so the encoder's threads can't interleave state.
    ComPtr<ID3D11Multithread> mt;
    V->ctx.As(&mt);
    if (mt) mt->Enter();
    ID3D11ShaderResourceView* srvs[2] = { V->camA.Get(), V->camB.Get() };
    V->ctx->IASetInputLayout(nullptr);
    V->ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    V->ctx->VSSetShader(V->vs.Get(), nullptr, 0);
    V->ctx->PSSetShader(V->ps.Get(), nullptr, 0);
    V->ctx->PSSetShaderResources(0, 2, srvs);
    V->ctx->PSSetSamplers(0, 1, V->samp.GetAddressOf());
    V->ctx->PSSetConstantBuffers(0, 1, V->cb.GetAddressOf());
    V->ctx->RSSetState(V->rast.Get());
    V->ctx->OMSetBlendState(V->blend.Get(), nullptr, 0xFFFFFFFF);
    const int pad = bw + 2;  // border + anti-alias fringe
    for (int plane = 0; plane < 2; plane++) {
        c.prm[3] = (float)plane;
        V->ctx->UpdateSubresource(V->cb.Get(), 0, nullptr, &c, 0, 0);
        const float s = plane ? 0.5f : 1.0f;
        D3D11_VIEWPORT vp{ (x - pad) * s, (y - pad) * s, (ow + 2 * pad) * s, (oh + 2 * pad) * s, 0, 1 };
        V->ctx->RSSetViewports(1, &vp);
        ID3D11RenderTargetView* rtv = plane ? V->rtvUV[i].Get() : V->rtvY[i].Get();
        V->ctx->OMSetRenderTargets(1, &rtv, nullptr);
        V->ctx->Draw(3, 0);
    }
    ID3D11RenderTargetView* none = nullptr;
    V->ctx->OMSetRenderTargets(1, &none, nullptr);  // release the surface for the encoder
    ID3D11ShaderResourceView* noSrv[2] = {};
    V->ctx->PSSetShaderResources(0, 2, noSrv);
    if (mt) mt->Leave();
}

// Fullscreen or borderless window in front, on the captured monitor? (exclusive fullscreen,
// borderless-windowed games and fullscreen video all qualify; maximized app windows do not)
bool ForegroundIsFullscreen(std::string* who = nullptr) {
    HWND fg = GetForegroundWindow();
    if (!fg || !IsWindowVisible(fg) || IsIconic(fg) || IsZoomed(fg)) return false;
    wchar_t cls[64] = {};
    GetClassNameW(fg, cls, 64);
    static const wchar_t* const kShell[] = { L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd",
                                             L"Windows.UI.Core.CoreWindow", L"XamlExplorerHostIslandWindow", L"ForegroundStaging",
                                             L"MultitaskingViewFrame", L"TaskListThumbnailWnd", L"LockScreenControllerProxyWindow" };
    for (auto s : kShell) if (!wcscmp(cls, s)) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid == GetCurrentProcessId()) return false;
    BOOL cloaked = FALSE;
    DwmGetWindowAttribute(fg, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
    if (cloaked) return false;
    if (GetWindowLongW(fg, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) return false;
    if (MonitorFromWindow(fg, MONITOR_DEFAULTTONULL) != V->hmon) return false;
    MONITORINFO mi{ sizeof mi };
    RECT r;
    if (!GetMonitorInfoW(V->hmon, &mi) || !GetWindowRect(fg, &r)) return false;
    bool full = r.left <= mi.rcMonitor.left && r.top <= mi.rcMonitor.top && r.right >= mi.rcMonitor.right && r.bottom >= mi.rcMonitor.bottom;
    if (full && who) {
        wchar_t exe[MAX_PATH] = L"?";
        DWORD n = MAX_PATH;
        if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) { QueryFullProcessImageNameW(p, 0, exe, &n); CloseHandle(p); }
        std::wstring e = exe;
        *who = Narrow(e.substr(e.find_last_of(L'\\') + 1)) + " [" + Narrow(cls) + "]";
    }
    return full;
}

// (Re)build the copy texture + video processor for a given desktop size/format.
bool SetupSource(UINT w, UINT h, DXGI_FORMAT fmt) {
    V->src.Reset(); V->inView.Reset(); V->vp.Reset(); V->vpEnum.Reset();
    for (auto& ov : V->outView) ov.Reset();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1; td.Format = fmt;
    td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    CHK(V->dev->CreateTexture2D(&td, nullptr, &V->src));

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputFrameRate = { (UINT)V->fps, 1 };
    cd.InputWidth = w; cd.InputHeight = h;
    cd.OutputFrameRate = { (UINT)V->fps, 1 };
    cd.OutputWidth = V->outW; cd.OutputHeight = V->outH;
    cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
    CHK(V->vdev->CreateVideoProcessorEnumerator(&cd, &V->vpEnum));
    CHK(V->vdev->CreateVideoProcessor(V->vpEnum.Get(), 0, &V->vp));

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv{};
    iv.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    CHK(V->vdev->CreateVideoProcessorInputView(V->src.Get(), V->vpEnum.Get(), &iv, &V->inView));
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov{};
    ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    for (int i = 0; i < kPool; i++)
        CHK(V->vdev->CreateVideoProcessorOutputView(V->pool[i].Get(), V->vpEnum.Get(), &ov, &V->outView[i]));

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCs{};   // full-range RGB
    inCs.RGB_Range = 0;
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCs{};  // BT.709 limited range YUV
    outCs.YCbCr_Matrix = 1;
    outCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    V->vctx->VideoProcessorSetStreamColorSpace(V->vp.Get(), 0, &inCs);
    V->vctx->VideoProcessorSetOutputColorSpace(V->vp.Get(), &outCs);
    V->vctx->VideoProcessorSetStreamFrameFormat(V->vp.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    V->vctx->VideoProcessorSetStreamAutoProcessingMode(V->vp.Get(), 0, FALSE);

    // Letterbox if the desktop aspect differs from the encode aspect (e.g. resolution changed mid-run).
    RECT dst{ 0, 0, V->outW, V->outH };
    double sa = (double)w / h, oa = (double)V->outW / V->outH;
    if (sa > oa + 0.01) { int hh = (int)(V->outW / sa) & ~1; dst.top = (V->outH - hh) / 2; dst.bottom = dst.top + hh; }
    else if (sa < oa - 0.01) { int ww = (int)(V->outH * sa) & ~1; dst.left = (V->outW - ww) / 2; dst.right = dst.left + ww; }
    V->vctx->VideoProcessorSetStreamDestRect(V->vp.Get(), 0, TRUE, &dst);
    D3D11_VIDEO_COLOR black{};
    black.YCbCr = { 0.0625f, 0.5f, 0.5f, 1.0f };
    V->vctx->VideoProcessorSetOutputBackgroundColor(V->vp.Get(), TRUE, &black);

    V->srcW = w; V->srcH = h; V->srcFmt = fmt;
    Log("Capture source %ux%u -> encode %dx%d @ %d fps", w, h, V->outW, V->outH, V->fps);
    return true;
}

bool OpenDuplication() {
    V->dup.Reset();
    HRESULT hr = V->output->DuplicateOutput(V->dev.Get(), &V->dup);
    V->lastDupHr = hr;
    if (FAILED(hr)) {
        if (!V->dupFailSince) V->dupFailSince = NowHns();
        if (!V->dupWarned) Log("DuplicateOutput failed 0x%08X (will retry)", (unsigned)hr);
        V->dupWarned = true;
        return false;
    }
    V->dupFailSince = 0;
    if (V->dupWarned) Log("Desktop duplication restored");
    V->dupWarned = false;
    return true;
}

// ---------------------------------------------------------------- encoder
constexpr int kGopSeconds = 3;   // keyframe interval; also the lossless-trim cut granularity

void SetCodecProps(IMFTransform* t) {
    ComPtr<ICodecAPI> c;
    if (FAILED(t->QueryInterface(IID_PPV_ARGS(&c)))) return;
    auto setU = [&](const GUID& g, ULONG v) { VARIANT var{}; var.vt = VT_UI4; var.ulVal = v; c->SetValue(&g, &var); };
    setU(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
    setU(CODECAPI_AVEncCommonMeanBitRate, (ULONG)V->bitrate);
    setU(CODECAPI_AVEncMPVGOPSize, (ULONG)(V->fps * kGopSeconds));  // keyframe every 3 s: lighter on the GPU
    setU(CODECAPI_AVEncCommonQualityVsSpeed, 0);              // fastest / lowest-power Quick Sync preset
    setU(CODECAPI_AVEncMPVDefaultBPictureCount, 0);           // no B-frames: pts == dts, no ctts needed
    VARIANT b{}; b.vt = VT_BOOL; b.boolVal = VARIANT_TRUE;
    c->SetValue(&CODECAPI_AVLowLatencyMode, &b);
}

bool TryEncoder(IMFActivate* act, bool hw) {
    ComPtr<IMFTransform> t;
    if (FAILED(act->ActivateObject(IID_PPV_ARGS(&t)))) return false;
    auto fail = [&](const char* what, HRESULT hr) { Log("Encoder setup: %s failed 0x%08X", what, (unsigned)hr); act->ShutdownObject(); return false; };

    ComPtr<IMFAttributes> at;
    t->GetAttributes(&at);
    UINT32 isAsync = 0, d3d = 0;
    if (at) { at->GetUINT32(MF_TRANSFORM_ASYNC, &isAsync); at->GetUINT32(MF_SA_D3D11_AWARE, &d3d); }
    HRESULT hr;
    if (isAsync && FAILED(hr = at->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE))) return fail("async unlock", hr);
    if (d3d && FAILED(hr = t->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)V->mgr.Get()))) return fail("set D3D manager", hr);
    if (at) at->SetUINT32(MF_LOW_LATENCY, TRUE);

    DWORD inId = 0, outId = 0;
    hr = t->GetStreamIDs(1, &inId, 1, &outId);
    if (hr == E_NOTIMPL) { inId = outId = 0; } else if (FAILED(hr)) return fail("GetStreamIDs", hr);

    SetCodecProps(t.Get());

    ComPtr<IMFMediaType> ot;
    MFCreateMediaType(&ot);
    ot->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    ot->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    ot->SetUINT32(MF_MT_AVG_BITRATE, V->bitrate);
    MFSetAttributeSize(ot.Get(), MF_MT_FRAME_SIZE, V->outW, V->outH);
    MFSetAttributeRatio(ot.Get(), MF_MT_FRAME_RATE, V->fps, 1);
    MFSetAttributeRatio(ot.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    ot->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    ot->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
    if (FAILED(hr = t->SetOutputType(outId, ot.Get(), 0))) {
        ot->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
        if (FAILED(hr = t->SetOutputType(outId, ot.Get(), 0))) return fail("SetOutputType", hr);
    }

    ComPtr<IMFMediaType> it;
    for (DWORD i = 0;; i++) {
        ComPtr<IMFMediaType> cand;
        if (FAILED(t->GetInputAvailableType(inId, i, &cand))) break;
        GUID sub{};
        cand->GetGUID(MF_MT_SUBTYPE, &sub);
        if (sub == MFVideoFormat_NV12) { it = cand; break; }
    }
    if (!it) { MFCreateMediaType(&it); it->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); it->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12); }
    MFSetAttributeSize(it.Get(), MF_MT_FRAME_SIZE, V->outW, V->outH);
    MFSetAttributeRatio(it.Get(), MF_MT_FRAME_RATE, V->fps, 1);
    MFSetAttributeRatio(it.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    it->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (FAILED(hr = t->SetInputType(inId, it.Get(), 0))) return fail("SetInputType", hr);

    SetCodecProps(t.Get());  // some encoders only honor these after types are set

    MFT_OUTPUT_STREAM_INFO si{};
    t->GetOutputStreamInfo(outId, &si);
    V->providesSamples = (si.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
    V->outCb = si.cbSize ? si.cbSize : (DWORD)(V->outW * V->outH * 2);

    t->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    t->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    t->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    if (isAsync && FAILED(hr = t.As(&V->events))) return fail("event generator", hr);
    t.As(&V->codec);
    V->enc = t;
    V->async = isAsync != 0;
    V->inId = inId; V->outId = outId;

    WCHAR* name = nullptr; UINT32 len = 0;
    act->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, &len);
    {
        std::wstring n = name ? name : L"";
        for (auto& c : n) c = (wchar_t)towupper(c);
        g_encTag = !hw ? L"CPU H.264" : n.find(L"NVIDIA") != std::wstring::npos || n.find(L"NVENC") != std::wstring::npos ? L"NVENC"
                 : n.find(L"AMD") != std::wstring::npos || n.find(L"AMF") != std::wstring::npos ? L"AMD AMF"
                 : n.find(L"INTEL") != std::wstring::npos || n.find(L"QUICK SYNC") != std::wstring::npos ? L"INTEL QSV" : L"HW H.264";
    }
    Log("H.264 encoder: %s (%s, %s, %s) %d kbps CBR", name ? Narrow(name).c_str() : "?", hw ? "hardware" : "SOFTWARE",
        isAsync ? "async" : "sync", d3d ? "D3D11 surfaces" : "system memory", V->bitrate / 1000);
    CoTaskMemFree(name);
    return true;
}

bool InitEncoder() {
    MFT_REGISTER_TYPE_INFO inT{ MFMediaType_Video, MFVideoFormat_NV12 }, outT{ MFMediaType_Video, MFVideoFormat_H264 };
    int firstPass = 0;
#ifdef RB_TEST_INSTANCE
    if (GetEnvironmentVariableW(L"RB_TEST_FORCE_SW", nullptr, 0)) firstPass = 1;   // simulate a PC with no hardware encoder
#endif
    for (int pass = firstPass; pass < 2; pass++) {
        UINT32 flags = pass == 0 ? (MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER)
                                 : (MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER);
        IMFActivate** acts = nullptr;
        UINT32 n = 0;
        if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, &inT, &outT, &acts, &n))) n = 0;
        // Prefer the encoder on the same GPU as the captured monitor (NVENC / AMF / Quick Sync): frames
        // never leave that GPU. MFTs without an adapter LUID (Intel's) are matched by PCI vendor instead.
        DXGI_ADAPTER_DESC1 ad{};
        V->adapter->GetDesc1(&ad);
        wchar_t ven[16];
        swprintf_s(ven, L"VEN_%04X", ad.VendorId);
        std::vector<IMFActivate*> order;
        for (UINT32 i = 0; i < n; i++) {
            LUID l{}; UINT32 sz = 0;
            bool match;
            if (SUCCEEDED(acts[i]->GetBlob(MFT_ENUM_ADAPTER_LUID, (UINT8*)&l, sizeof l, &sz)))
                match = l.LowPart == V->luid.LowPart && l.HighPart == V->luid.HighPart;
            else {
                WCHAR* v = nullptr; UINT32 len = 0;
                match = SUCCEEDED(acts[i]->GetAllocatedString(MFT_ENUM_HARDWARE_VENDOR_ID_Attribute, &v, &len)) && v && _wcsicmp(v, ven) == 0;
                CoTaskMemFree(v);
            }
            if (match) order.insert(order.begin(), acts[i]); else order.push_back(acts[i]);
        }
        bool ok = false;
        for (auto a : order) if (!ok && TryEncoder(a, pass == 0)) ok = true;
        for (UINT32 i = 0; i < n; i++) acts[i]->Release();
        CoTaskMemFree(acts);
        if (ok) return true;
        if (pass == 0) Log("WARNING: no usable hardware H.264 encoder, falling back to software (high CPU)");
    }
    Log("No H.264 encoder available");
    return false;
}

// Split Annex-B into NAL units.
void SplitNals(const uint8_t* d, size_t n, std::vector<std::pair<const uint8_t*, size_t>>& out) {
    size_t i = 0, start = SIZE_MAX;
    while (i + 2 < n) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            if (start != SIZE_MAX) { size_t e = i; while (e > start && d[e - 1] == 0) e--; if (e > start) out.push_back({ d + start, e - start }); }
            i += 3; start = i;
        } else i++;
    }
    if (start != SIZE_MAX && start < n) out.push_back({ d + start, n - start });
}

void HandleSample(IMFSample* s) {
    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(s->ConvertToContiguousBuffer(&buf))) return;
    BYTE* p = nullptr; DWORD len = 0;
    if (FAILED(buf->Lock(&p, nullptr, &len))) return;
    LONGLONG pts = 0;
    s->GetSampleTime(&pts);

    auto pkt = std::make_shared<Packet>();
    pkt->pts = pts;
    std::vector<std::pair<const uint8_t*, size_t>> nals;
    SplitNals(p, len, nals);
    bool psChanged = false;
    for (auto& [d, n] : nals) {
        int type = d[0] & 0x1F;
        if (type == 7) { if (V->sps.size() != n || memcmp(V->sps.data(), d, n)) { V->sps.assign(d, d + n); psChanged = true; } continue; }
        if (type == 8) { if (V->pps.size() != n || memcmp(V->pps.data(), d, n)) { V->pps.assign(d, d + n); psChanged = true; } continue; }
        if (type == 9) continue;  // access unit delimiter
        if (type == 5) pkt->key = true;
        uint32_t L = (uint32_t)n;
        uint8_t hdr[4] = { (uint8_t)(L >> 24), (uint8_t)(L >> 16), (uint8_t)(L >> 8), (uint8_t)L };
        pkt->data.insert(pkt->data.end(), hdr, hdr + 4);
        pkt->data.insert(pkt->data.end(), d, d + n);
    }
    buf->Unlock();
    if (psChanged && !V->sps.empty() && !V->pps.empty()) V->rb->SetParamSets(V->sps, V->pps);
    if (pkt->key) V->framesSinceKey = 0;
    if (!pkt->data.empty()) { V->rb->PushVideo(std::move(pkt)); V->packetsOut++; }
}

// Fallback for encoders that only put SPS/PPS in the output media type (MF_MT_MPEG_SEQUENCE_HEADER)
// instead of in front of every IDR: without them a save can't be written. In-band ones still win.
void ParamSetsFromType() {
    ComPtr<IMFMediaType> t;
    UINT32 n = 0;
    if (!V->sps.empty() || FAILED(V->enc->GetOutputCurrentType(V->outId, &t)) ||
        FAILED(t->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &n)) || n < 8) return;
    std::vector<uint8_t> b(n);
    if (FAILED(t->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, b.data(), n, &n))) return;
    std::vector<std::pair<const uint8_t*, size_t>> nals;
    SplitNals(b.data(), n, nals);
    for (auto& [d, len] : nals) {
        if ((d[0] & 0x1F) == 7 && V->sps.empty()) V->sps.assign(d, d + len);
        if ((d[0] & 0x1F) == 8 && V->pps.empty()) V->pps.assign(d, d + len);
    }
    if (!V->sps.empty() && !V->pps.empty()) { V->rb->SetParamSets(V->sps, V->pps); Log("H.264 parameter sets taken from the encoder's media type"); }
    else { V->sps.clear(); V->pps.clear(); }
}

HRESULT PullOutput() {
    MFT_OUTPUT_DATA_BUFFER ob{};
    ob.dwStreamID = V->outId;
    ComPtr<IMFSample> own;
    if (!V->providesSamples) {
        ComPtr<IMFMediaBuffer> b;
        MFCreateSample(&own);
        MFCreateMemoryBuffer(V->outCb, &b);
        own->AddBuffer(b.Get());
        ob.pSample = own.Get();
    }
    DWORD status = 0;
    HRESULT hr = V->enc->ProcessOutput(0, 1, &ob, &status);
    if (ob.pEvents) ob.pEvents->Release();
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        ComPtr<IMFMediaType> t;
        if (SUCCEEDED(V->enc->GetOutputAvailableType(V->outId, 0, &t))) V->enc->SetOutputType(V->outId, t.Get(), 0);
        MFT_OUTPUT_STREAM_INFO si{};
        V->enc->GetOutputStreamInfo(V->outId, &si);
        if (si.cbSize) V->outCb = si.cbSize;
        ParamSetsFromType();
        return hr;
    }
    if (SUCCEEDED(hr) && ob.pSample) HandleSample(ob.pSample);
    if (V->providesSamples && ob.pSample) ob.pSample->Release();
    return hr;
}

void EventLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MakeBackgroundThread(L"RB encoder events");
    for (;;) {
        ComPtr<IMFMediaEvent> e;
        if (FAILED(V->events->GetEvent(0, &e))) break;
        MediaEventType type = MEUnknown;
        e->GetType(&type);
        if (type == METransformNeedInput) {
            std::lock_guard<std::mutex> l(V->inMutex);
            if (V->pending) {
                if (SUCCEEDED(V->enc->ProcessInput(V->inId, V->pending.Get(), 0))) V->framesIn++; else V->framesDropped++;
                V->pending.Reset();
            } else V->credits++;
        }
        else if (type == METransformHaveOutput) PullOutput();
        else if (type == METransformMarker) {}
        else if (type == MEError) { HRESULT st = S_OK; e->GetStatus(&st); Log("Encoder error event 0x%08X", (unsigned)st); break; }
        if (V->stop && type == METransformDrainComplete) break;
    }
    V->evDone = true;
    CoUninitialize();
}

void EncodeFrame(int64_t pts, const Config& o) {
    unsigned i = V->poolIdx++ % kPool;
    D3D11_VIDEO_PROCESSOR_STREAM st{};
    st.Enable = TRUE;
    st.pInputSurface = V->inView.Get();
    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(V->vctx->VideoProcessorBlt(V->vp.Get(), V->outView[i].Get(), 0, 1, &st))) { V->framesDropped++; return; }
    DrawOverlay(i, o);
    if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), V->pool[i].Get(), 0, FALSE, &buf))) {
        V->framesDropped++;
        return;
    }
    ComPtr<IMF2DBuffer> b2;
    DWORD len = 0;
    if (SUCCEEDED(buf.As(&b2))) b2->GetContiguousLength(&len);
    buf->SetCurrentLength(len);
    ComPtr<IMFSample> s;
    MFCreateSample(&s);
    s->AddBuffer(buf.Get());
    s->SetSampleTime(pts);
    s->SetSampleDuration(kHnsPerSec / V->fps);

    // Safety net: if the encoder hasn't emitted an IDR in 2 GOPs, ask for one.
    if (++V->framesSinceKey > V->fps * kGopSeconds * 2 && V->codec) {
        VARIANT v{}; v.vt = VT_UI4; v.ulVal = 1;
        V->codec->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v);
        V->framesSinceKey = 0;
    }

    if (V->async) {
        std::lock_guard<std::mutex> l(V->inMutex);
        if (V->credits > 0) {
            V->credits--;
            if (SUCCEEDED(V->enc->ProcessInput(V->inId, s.Get(), 0))) V->framesIn++; else V->framesDropped++;
        } else {
            if (V->pending) V->framesDropped++;  // encoder fell a whole frame behind
            V->pending = s;
        }
        return;
    }
    HRESULT hr = V->enc->ProcessInput(V->inId, s.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) { while (SUCCEEDED(PullOutput())) {} hr = V->enc->ProcessInput(V->inId, s.Get(), 0); }
    while (SUCCEEDED(PullOutput())) {}
    if (FAILED(hr)) V->framesDropped++; else V->framesIn++;
}

void PollDuplication() {
    if (!V->dup) {
        int64_t now = NowHns();
        if (now - V->lastDupTry < kHnsPerSec / 4) return;
        V->lastDupTry = now;
        if (!OpenDuplication()) return;
    }
    DXGI_OUTDUPL_FRAME_INFO fi{};
    ComPtr<IDXGIResource> res;
    HRESULT hr = V->dup->AcquireNextFrame(0, &fi, &res);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) return;
    if (FAILED(hr)) {  // ACCESS_LOST: mode change, UAC/secure desktop, fullscreen switch...
        V->dup.Reset();
        return;
    }
    if (fi.LastPresentTime.QuadPart != 0 || !V->haveFrame) {
        ComPtr<ID3D11Texture2D> tex;
        if (SUCCEEDED(res.As(&tex))) {
            D3D11_TEXTURE2D_DESC d;
            tex->GetDesc(&d);
            bool ok = true;
            if (d.Width != V->srcW || d.Height != V->srcH || d.Format != V->srcFmt) ok = SetupSource(d.Width, d.Height, d.Format);
            if (ok) { V->ctx->CopyResource(V->src.Get(), tex.Get()); V->haveFrame = true; }
        }
    }
    V->dup->ReleaseFrame();
}

void CaptureLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    // Below-normal + E-cores (no MMCSS boost): the game always wins. A late frame is just repeated.
    MakeBackgroundThread(L"RB capture");
    HANDLE mmcss = nullptr;
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    bool hiRes = timer != nullptr;
    if (!hiRes) { timeBeginPeriod(1); timer = CreateWaitableTimerW(nullptr, FALSE, nullptr); }

    const int64_t start = NowHns();
    int64_t lastIdx = -1, lastStat = start, lastFgCheck = 0, lastHealth = start, lastProgress = start;
    uint64_t lastPackets = 0;
    Config o;
    bool gameIdle = false;   // smart idle wants a pause (no fullscreen app in front)
    int streak = 0;  // consecutive foreground checks disagreeing with the current state
    std::string who;
    while (!V->stop) {
        if (V->optsDirty.exchange(false)) { std::lock_guard<std::mutex> l(V->optMutex); o = V->opts; }

        // ---- smart idle: only record while a fullscreen/borderless app is in front.
        // Checked 4x/s; resume after 2 agreeing checks (~0.5 s), pause after 8 (~2 s) so a
        // quick alt-tab or a popup never chops the recording.
        int64_t now = NowHns();
        if (!o.only_record_games) { gameIdle = false; streak = 0; }
        else if (now - lastFgCheck >= kHnsPerSec / 4) {
            lastFgCheck = now;
            bool idle = !ForegroundIsFullscreen(&who);
            if (idle == gameIdle) streak = 0;
            else if (++streak >= (idle ? 8 : 2)) { gameIdle = idle; streak = 0; }
        }
        const bool userPause = g_userPause;
        const bool wantPause = userPause || gameIdle;
        if (wantPause != V->paused) {
            V->paused = wantPause;
            if (wantPause && userPause) Log("Paused by you (capture, encoder and webcam idle)");
            else if (wantPause) Log("Paused: no fullscreen/borderless app in front (capture, encoder and webcam idle)");
            else if (o.only_record_games) Log("Resumed: fullscreen app in front: %s", who.c_str());
            else Log("Resumed recording");
            if (wantPause) {
                V->rb->BeginGap(now);
                V->dup.Reset();  // stop desktop duplication entirely while idle
                V->haveFrame = false;  // on resume, wait for a fresh desktop frame
            } else {
                V->rb->EndGap(now);
                V->framesSinceKey = V->fps * kGopSeconds * 2;  // next frame: request a keyframe (clean cut after the gap)
            }
            if (g_pauseCb) g_pauseCb(wantPause);
        }
        // ---- webcam follows (enabled && !paused); started/stopped only on this thread
        const bool camWanted = o.webcam_enabled && !V->paused && V->overlayOk;
        if (camWanted && !V->cam) V->cam = WebcamStart(V->dev.Get(), ((int)(V->outW * o.webcam_scale)) & ~1, true);
        if (!camWanted && V->cam) { WebcamStop(V->cam); V->cam = nullptr; V->camGen = 0; V->camA.Reset(); V->camB.Reset(); Log("Webcam: off"); }

        if (V->paused || V->lost) {  // nothing captured or encoded; wake 4x/s to re-check the foreground window
            for (int k = 0; k < 25 && !V->stop && !V->optsDirty; k++) Sleep(10);
            lastProgress = NowHns();
            continue;
        }

        PollDuplication();
        now = NowHns();

        // ---- health check (1x/s). Gaming laptops can pull the GPU out from under us: driver updates,
        // GPU resets (TDR), sleep/resume, or the panel switching between iGPU and dGPU (Advanced Optimus,
        // MUX). Instead of recording a frozen frame forever, report it; the main thread rebuilds the pipeline.
        if (now - lastHealth >= kHnsPerSec) {
            lastHealth = now;
            const uint64_t pk = V->packetsOut;
            if (pk != lastPackets || !V->haveFrame) { lastPackets = pk; lastProgress = now; }
            const HRESULT removed = V->dev->GetDeviceRemovedReason();
            const HRESULT dh = V->lastDupHr;
            const char* why = nullptr;
            if (FAILED(removed)) why = "the GPU was reset or switched (driver update, sleep/resume or graphics switching)";
            else if (!V->dup && dh == DXGI_ERROR_UNSUPPORTED) why = "the monitor is now driven by another GPU";
            else if (!V->dup && V->dupFailSince && now - V->dupFailSince > 15 * kHnsPerSec &&
                     dh != E_ACCESSDENIED && dh != DXGI_ERROR_NOT_CURRENTLY_AVAILABLE && dh != DXGI_ERROR_SESSION_DISCONNECTED)
                why = "desktop capture keeps failing";
            else if (V->async && V->evDone) why = "the encoder stopped";
            else if (now - lastProgress > 8 * kHnsPerSec) why = "the encoder stopped producing video";
#ifdef RB_TEST_INSTANCE
            wchar_t tl[16];
            if (!why && GetEnvironmentVariableW(L"RB_TEST_LOSE_AFTER", tl, 16) && now - start > _wtoi(tl) * kHnsPerSec) {
                SetEnvironmentVariableW(L"RB_TEST_LOSE_AFTER", nullptr);
                why = "test: simulated GPU loss";
            }
#endif
            if (why) {
                Log("Capture lost: %s (device 0x%08X, duplication 0x%08X). Restarting the video pipeline.", why, (unsigned)removed, (unsigned)dh);
                V->lost = true;
                V->dup.Reset();
                if (g_lostCb) g_lostCb();
                continue;
            }
        }
        int64_t idx = (now - start) * V->fps / kHnsPerSec;
        if (idx != lastIdx && V->haveFrame) {
            lastIdx = idx;
            EncodeFrame(start + idx * kHnsPerSec / V->fps, o);
        }
        if (now - lastStat > 60 * kHnsPerSec) {
            lastStat = now;
            Log("stats: encoded %llu, dropped %llu, packets %llu, buffer %.1f MB",
                (unsigned long long)V->framesIn.load(), (unsigned long long)V->framesDropped.load(),
                (unsigned long long)V->packetsOut.load(), V->rb->BytesUsed() / 1048576.0);
        }
        int64_t next = start + (idx + 1) * kHnsPerSec / V->fps;
        int64_t wait = next - NowHns();
        if (wait > 0) {
            LARGE_INTEGER due;
            due.QuadPart = -wait;
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(timer, 1000);
        }
    }
    CloseHandle(timer);
    if (!hiRes) timeEndPeriod(1);
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    CoUninitialize();
}

}  // namespace

bool StartVideo(const Config& cfg, ReplayBuffer& rb, VideoInfo& info) {
    g_wrongGpu = false;
    V = new Video();
    V->cfg = cfg;
    V->rb = &rb;
    V->fps = cfg.fps;
    V->bitrate = cfg.video_bitrate_kbps * 1000;
    auto fail = [] { delete V; V = nullptr; return false; };   // no threads yet: free everything

    {
        auto cands = FindOutputs(cfg.monitor);
        if (cands.empty()) { Log("No monitor found to capture"); return fail(); }
        bool ok = false;
        int unsupported = 0;
        for (size_t i = 0; i < cands.size() && !ok; i++) {
            V->adapter = cands[i].adapter;
            V->output = cands[i].output;
            DXGI_ADAPTER_DESC1 d;
            V->adapter->GetDesc1(&d);
            V->luid = d.AdapterLuid;
            DXGI_OUTPUT_DESC od;
            V->output->GetDesc(&od);
            if (!CreateDevice()) { V->mgr.Reset(); V->vctx.Reset(); V->vdev.Reset(); V->ctx.Reset(); V->dev.Reset(); continue; }
            // Probe duplication now: DXGI_ERROR_UNSUPPORTED means this GPU doesn't scan the panel out
            // (the other GPU of a hybrid laptop). Other errors (secure desktop, UAC) are transient.
            HRESULT hr = V->output->DuplicateOutput(V->dev.Get(), &V->dup);
#ifdef RB_TEST_INSTANCE
            if (GetEnvironmentVariableW(L"RB_TEST_WRONG_GPU", nullptr, 0) && !wcsstr(GetCommandLineW(), L"--gpu-switched")) { hr = DXGI_ERROR_UNSUPPORTED; V->dup.Reset(); }
#endif
            if (hr == DXGI_ERROR_UNSUPPORTED) {
                unsupported++;
                Log("GPU %s can't duplicate %s (hybrid graphics)%s", Narrow(d.Description).c_str(), Narrow(od.DeviceName).c_str(),
                    i + 1 < cands.size() ? ", trying the next adapter" : "");
                V->dup.Reset(); V->mgr.Reset(); V->vctx.Reset(); V->vdev.Reset(); V->ctx.Reset(); V->dev.Reset();
                continue;
            }
            Log("GPU: %s (%llu MB VRAM) | monitor %s %ldx%ld%s", Narrow(d.Description).c_str(), (unsigned long long)(d.DedicatedVideoMemory >> 20),
                Narrow(od.DeviceName).c_str(), od.DesktopCoordinates.right - od.DesktopCoordinates.left,
                od.DesktopCoordinates.bottom - od.DesktopCoordinates.top, cfg.monitor < 0 ? " (primary)" : "");
            ok = true;
        }
        if (!ok) {
            // Every adapter that lists the monitor refused: on hybrid laptops this happens when this
            // process was put on the other GPU (e.g. NVIDIA Control Panel "High-performance" globally).
            g_wrongGpu = unsupported > 0;
            if (!g_wrongGpu) Log("Could not create a D3D11 device for the monitor's GPU");
            return fail();
        }
    }

    DXGI_OUTPUT_DESC od;
    V->output->GetDesc(&od);
    int dw = od.DesktopCoordinates.right - od.DesktopCoordinates.left;
    int dh = od.DesktopCoordinates.bottom - od.DesktopCoordinates.top;
    if (cfg.output_height <= 0 || cfg.output_height >= dh) { V->outW = dw & ~1; V->outH = dh & ~1; }
    else {
        V->outH = cfg.output_height & ~1;
        V->outW = ((int)((double)dw * V->outH / dh + 1.0)) & ~1;
    }

    if (!CreatePool()) return fail();
    if (!InitEncoder()) return fail();
    ParamSetsFromType();
    V->overlayOk = InitOverlay();
    if (!V->overlayOk) Log("Webcam overlay unavailable: GPU cannot render into NV12 surfaces");
    {
        DXGI_OUTPUT_DESC d;
        V->output->GetDesc(&d);
        V->hmon = d.Monitor;
    }
    V->opts = cfg;
    if (!V->dup && !OpenDuplication()) Log("Desktop duplication not available yet, retrying in background");

    info = { V->outW, V->outH, V->fps, V->bitrate };
    Video* self = V;
    if (V->async) V->evThread = std::thread([self] { V = self; EventLoop(); });
    V->capThread = std::thread([self] { V = self; CaptureLoop(); });
    return true;
}

void SetVideoOptions(const Config& cfg) {
    if (!V) return;
    std::lock_guard<std::mutex> l(V->optMutex);
    V->opts = cfg;
    V->optsDirty = true;
}

void SetVideoPauseCallback(void (*cb)(bool paused)) { g_pauseCb = cb; }
void SetVideoUserPaused(bool paused) { g_userPause = paused; }
bool VideoUserPaused() { return g_userPause; }
void SetVideoLostCallback(void (*cb)()) { g_lostCb = cb; }
bool VideoNeedsOtherGpu() { return g_wrongGpu; }
std::wstring VideoEncoderTag() { return g_encTag; }

void StopVideo() {
    if (!V) return;
    V->stop = true;
    if (V->capThread.joinable()) V->capThread.join();
    if (V->cam) { WebcamStop(V->cam); V->cam = nullptr; }
    if (V->paused) { V->rb->EndGap(NowHns()); V->paused = false; if (g_pauseCb) g_pauseCb(false); }
    if (V->enc) {
        V->enc->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        V->enc->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        if (V->evThread.joinable()) {
            for (int i = 0; i < 100 && !V->evDone; i++) Sleep(10);
            ComPtr<IMFShutdown> sd;
            if (!V->evDone && SUCCEEDED(V->enc.As(&sd))) sd->Shutdown();
            for (int i = 0; i < 100 && !V->evDone; i++) Sleep(10);
            if (V->evDone) V->evThread.join(); else V->evThread.detach();
        }
    }
    // Free the device/encoder/textures unless an encoder thread refused to exit (then leak, safely).
    if (!V->evThread.joinable() && (V->evDone || !V->async)) delete V;
    V = nullptr;
}
