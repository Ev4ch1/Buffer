// Hardware auto-tuner: looks at the GPUs (DXGI), their dedicated VRAM, system RAM, CPU topology,
// the primary monitor and which hardware H.264 encoder sits on the GPU driving that monitor, then
// picks capture settings. Runs on first launch (no config.json) and from Settings > Auto-Tune.
#include "replay.h"
#include <dxgi1_6.h>
#include <mfapi.h>
#include <mftransform.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace {

std::wstring CleanName(std::wstring s) {
    for (const wchar_t* junk : { L"(R)", L"(TM)", L"(tm)", L"\x00AE", L"\x2122" }) {
        for (size_t p; (p = s.find(junk)) != std::wstring::npos;) s.erase(p, wcslen(junk));
    }
    for (size_t p; (p = s.find(L"  ")) != std::wstring::npos;) s.erase(p, 1);
    while (!s.empty() && s.back() == L' ') s.pop_back();
    return s;
}

const wchar_t* VendorName(UINT v) {
    switch (v) { case 0x10DE: return L"NVIDIA"; case 0x1002: case 0x1022: return L"AMD"; case 0x8086: return L"Intel"; default: return L""; }
}

const wchar_t* EncoderFamily(UINT v) {
    switch (v) { case 0x10DE: return L"NVENC"; case 0x1002: case 0x1022: return L"AMD AMF"; case 0x8086: return L"Quick Sync"; default: return L"hardware encoder"; }
}

std::wstring Aspect(int w, int h) {
    if (w <= 0 || h <= 0) return L"?";
    const double r = (double)std::max(w, h) / std::min(w, h);
    struct A { double r; const wchar_t* n; } known[] = { { 16 / 9.0, L"16:9" }, { 16 / 10.0, L"16:10" }, { 3 / 2.0, L"3:2" },
                                                        { 4 / 3.0, L"4:3" }, { 64 / 27.0, L"21:9" }, { 43 / 18.0, L"21:9" },
                                                        { 12 / 5.0, L"21:9" }, { 32 / 9.0, L"32:9" }, { 32 / 10.0, L"32:10" } };
    for (auto& a : known) if (std::fabs(r - a.r) < 0.03) return a.n;
    wchar_t b[32];
    swprintf_s(b, L"%.2f:1", r);
    return b;
}

// Hardware H.264 encoder MFT on the adapter with this LUID (friendly name). Not every driver tags its
// MFT with an adapter LUID (Intel's doesn't), so fall back to the PCI vendor ("VEN_8086").
std::wstring HwEncoderOn(LUID luid, UINT vendor, bool& any) {
    any = false;
    MFT_REGISTER_TYPE_INFO inT{ MFMediaType_Video, MFVideoFormat_NV12 }, outT{ MFMediaType_Video, MFVideoFormat_H264 };
    IMFActivate** acts = nullptr;
    UINT32 n = 0;
    std::wstring name;
    if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, &inT, &outT, &acts, &n))) return name;
    wchar_t ven[16];
    swprintf_s(ven, L"VEN_%04X", vendor);
    for (UINT32 i = 0; i < n; i++) {
        LUID l{}; UINT32 sz = 0;
        bool match;
        if (SUCCEEDED(acts[i]->GetBlob(MFT_ENUM_ADAPTER_LUID, (UINT8*)&l, sizeof l, &sz)))
            match = l.LowPart == luid.LowPart && l.HighPart == luid.HighPart;
        else {
            WCHAR* v = nullptr; UINT32 len = 0;
            match = SUCCEEDED(acts[i]->GetAllocatedString(MFT_ENUM_HARDWARE_VENDOR_ID_Attribute, &v, &len)) && v && _wcsicmp(v, ven) == 0;
            CoTaskMemFree(v);
        }
        if (name.empty() && match) {
            WCHAR* s = nullptr; UINT32 len = 0;
            if (SUCCEEDED(acts[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &s, &len))) { name = CleanName(s); CoTaskMemFree(s); }
            else name = L"?";
        }
        any = true;
        acts[i]->Release();
    }
    CoTaskMemFree(acts);
    return name;
}

}  // namespace

HwProfile DetectHardware() {
    HwProfile p;
    // ---- GPUs (skip the software / Basic Render adapters)
    ComPtr<IDXGIFactory1> f;
    HMONITOR primary = MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) {
        for (UINT a = 0;; a++) {
            ComPtr<IDXGIAdapter1> ad;
            if (f->EnumAdapters1(a, &ad) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_ADAPTER_DESC1 d;
            if (FAILED(ad->GetDesc1(&d)) || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) || d.VendorId == 0x1414) continue;
            HwProfile::Gpu g;
            g.name = CleanName(d.Description);
            g.vendor = d.VendorId;
            g.vramMB = d.DedicatedVideoMemory >> 20;
            g.luid = d.AdapterLuid;
            for (UINT o = 0;; o++) {
                ComPtr<IDXGIOutput> out;
                if (ad->EnumOutputs(o, &out) == DXGI_ERROR_NOT_FOUND) break;
                DXGI_OUTPUT_DESC od;
                if (SUCCEEDED(out->GetDesc(&od)) && od.Monitor == primary) g.drivesPrimary = true;
            }
            // Hybrid laptops can list the same adapter twice (or list the panel under both GPUs): keep one entry per LUID.
            bool dup = false;
            for (auto& e : p.gpus) if (e.luid.LowPart == g.luid.LowPart && e.luid.HighPart == g.luid.HighPart) { e.drivesPrimary |= g.drivesPrimary; dup = true; }
            if (!dup) p.gpus.push_back(g);
        }
    }
    for (size_t i = 0; i < p.gpus.size(); i++) {
        if (p.best < 0 || p.gpus[i].vramMB > p.gpus[p.best].vramMB) p.best = (int)i;
        if (p.capture < 0 && p.gpus[i].drivesPrimary) p.capture = (int)i;
    }
    if (p.capture < 0) p.capture = p.best;
    if (p.capture >= 0) {
        bool any = false;
        std::wstring enc = HwEncoderOn(p.gpus[p.capture].luid, p.gpus[p.capture].vendor, any);
        p.hwEncoder = !enc.empty();
        p.encoder = p.hwEncoder ? EncoderFamily(p.gpus[p.capture].vendor) : L"software H.264";
    }
    // ---- RAM, CPU
    MEMORYSTATUSEX ms{ sizeof ms };
    GlobalMemoryStatusEx(&ms);
    p.ramGB = (int)std::lround(ms.ullTotalPhys / 1073741824.0);
    CpuTopology(p.logical, p.pThreads, p.eThreads);
    // ---- primary monitor (physical pixels; this process is per-monitor DPI aware)
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof mi;
    GetMonitorInfoW(primary, &mi);
    DEVMODEW dm{};
    dm.dmSize = sizeof dm;
    if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) { p.monW = (int)dm.dmPelsWidth; p.monH = (int)dm.dmPelsHeight; p.monHz = (int)dm.dmDisplayFrequency; }
    else { p.monW = mi.rcMonitor.right - mi.rcMonitor.left; p.monH = mi.rcMonitor.bottom - mi.rcMonitor.top; }
    p.aspect = Aspect(p.monW, p.monH);
    return p;
}

std::wstring HwProfile::BestGpuName() const { return best >= 0 ? gpus[best].name : L"your GPU"; }

void ApplyAutoTune(const HwProfile& p, Config& c, std::wstring* summary) {
    const uint64_t vram = p.best >= 0 ? p.gpus[p.best].vramMB : 0;
    const bool gaming = vram >= 4000 && p.ramGB >= 15;   // "16 GB" machines report ~15.7 GB
    const bool thin = vram <= 2100;                        // integrated / entry GPUs
    int height, kbps, secs;
    const wchar_t* tier;
    if (gaming)    { height = 1080; kbps = 10000; secs = 120; tier = L"Gaming PC"; }
    else if (thin) { height = 720;  kbps = 4500;  secs = 120; tier = L"Thin / integrated"; }
    else           { height = 900;  kbps = 7000;  secs = 90;  tier = L"Mid-range"; }
    int fps = 60;
    if (!p.hwEncoder) { height = 720; kbps = 4000; fps = 30; tier = L"No hardware encoder"; }  // CPU encoding: keep it light
    if (p.ramGB > 0 && p.ramGB < 8) secs = std::min(secs, 60);
    // Wider than 16:9 has more pixels per line at the same height: give it proportionally more bits.
    if (p.monW > 0 && p.monH > 0) {
        const double k = std::clamp(((double)p.monW / p.monH) / (16.0 / 9.0), 1.0, 1.35);
        kbps = (int)std::lround(kbps * k / 500.0) * 500;
    }
    // Never upscale: on a smaller (or portrait) display record at its native size. Width always follows the
    // monitor's own aspect ratio (16:9, 16:10, 21:9...), so there are no black bars.
    c.output_height = (p.monH > 0 && p.monH <= height) ? 0 : height;
    c.fps = fps;
    c.video_bitrate_kbps = kbps;
    c.buffer_seconds = secs;
    c.monitor = -1;   // follow the primary monitor
    if (summary) {
        const int outH = c.output_height ? c.output_height : p.monH;
        const int outW = p.monH > 0 ? ((int)((double)p.monW * outH / p.monH + 1)) & ~1 : 0;
        wchar_t b[512];
        swprintf_s(b, L"%s (%s): %dx%d@%d, %.1f Mbps, %d s buffer. Detected %s%s, %d GB RAM, %d CPU threads%s, %dx%d %s monitor%s.",
                   tier, p.encoder.c_str(), outW, outH, fps, kbps / 1000.0, secs, p.BestGpuName().c_str(),
                   vram >= 1024 ? (L" " + std::to_wstring((vram + 512) / 1024) + L" GB").c_str()
                                : (L" " + std::to_wstring(vram) + L" MB").c_str(), p.ramGB, p.logical,
                   p.eThreads ? (L" (" + std::to_wstring(p.pThreads) + L" P + " + std::to_wstring(p.eThreads) + L" E)").c_str() : L"",
                   p.monW, p.monH, p.aspect.c_str(),
                   (p.capture >= 0 && p.capture != p.best) ? (L", captured on " + p.gpus[p.capture].name).c_str() : L"");
        *summary = b;
    }
}
