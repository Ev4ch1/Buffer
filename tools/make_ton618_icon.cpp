// Build-time helper (build.bat runs it when assets\ton618.ico is missing): renders the TON 618 logo
// (src\ton618.h) into a multi-resolution Windows icon for Buffer.exe, plus an optional PNG preview.
//   make_ton618_icon.exe <out.ico> [preview.png [size]] [--accent RRGGBB]
// 16..64 px frames are 32-bit DIBs (sharpest in Explorer and the taskbar); 256 px is PNG-compressed.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincodec.h>
#include <cstdio>
#include <string>
#include <vector>
#include "../src/ton618.h"
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

static bool Png(const std::vector<uint32_t>& px, int s, std::vector<BYTE>& out, const wchar_t* file) {
    IWICImagingFactory* f = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return false;
    IStream* mem = nullptr;
    IWICStream* fs = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* fr = nullptr;
    bool ok = false;
    if (file) { f->CreateStream(&fs); if (fs && SUCCEEDED(fs->InitializeFromFilename(file, GENERIC_WRITE))) mem = fs; }
    else CreateStreamOnHGlobal(nullptr, TRUE, &mem);
    if (mem && SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) && SUCCEEDED(enc->Initialize(mem, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) && SUCCEEDED(fr->Initialize(nullptr))) {
        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
        fr->SetSize(s, s);
        fr->SetPixelFormat(&fmt);
        ok = SUCCEEDED(fr->WritePixels(s, s * 4, s * s * 4, (BYTE*)px.data())) && SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit());
    }
    if (ok && !file) {
        STATSTG st{};
        mem->Stat(&st, STATFLAG_NONAME);
        out.resize((size_t)st.cbSize.QuadPart);
        LARGE_INTEGER z{};
        mem->Seek(z, STREAM_SEEK_SET, nullptr);
        ULONG got = 0;
        mem->Read(out.data(), (ULONG)out.size(), &got);
        ok = got == out.size();
    }
    if (fr) fr->Release();
    if (enc) enc->Release();
    if (fs) fs->Release();
    else if (mem) mem->Release();
    f->Release();
    return ok;
}

static std::vector<BYTE> Dib(const std::vector<uint32_t>& px, int s) {
    BITMAPINFOHEADER h{ sizeof h, s, s * 2, 1, 32, BI_RGB };
    std::vector<BYTE> out(sizeof h);
    memcpy(out.data(), &h, sizeof h);
    for (int y = s - 1; y >= 0; y--) {   // bottom-up rows
        const BYTE* row = (const BYTE*)&px[(size_t)y * s];
        out.insert(out.end(), row, row + s * 4);
    }
    const size_t maskRow = ((s + 31) / 32) * 4;   // AND mask: all zero (alpha does the work)
    out.insert(out.end(), maskRow * s, 0);
    return out;
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) { fwprintf(stderr, L"usage: make_ton618_icon <out.ico> [preview.png [size]] [--accent RRGGBB]\n"); return 2; }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    uint32_t accent = 0x38BDF8;   // Quasar Cyan, the default accent_color
    std::vector<std::wstring> pos;
    for (int i = 1; i < argc; i++) {
        if (std::wstring(argv[i]) == L"--accent" && i + 1 < argc) accent = wcstoul(argv[++i], nullptr, 16);
        else pos.push_back(argv[i]);
    }
    const int sizes[] = { 16, 20, 24, 32, 40, 48, 64, 256 };
    std::vector<std::vector<BYTE>> imgs;
    for (int s : sizes) {
        std::vector<uint32_t> px;
        ton618::Render(px, s, accent);
        std::vector<BYTE> data;
        if (s >= 256) { if (!Png(px, s, data, nullptr)) { fwprintf(stderr, L"PNG encode failed\n"); return 1; } }
        else data = Dib(px, s);
        imgs.push_back(std::move(data));
    }
    FILE* f = nullptr;
    if (_wfopen_s(&f, pos[0].c_str(), L"wb") || !f) { fwprintf(stderr, L"cannot write %s\n", pos[0].c_str()); return 1; }
    const WORD hdr[3] = { 0, 1, (WORD)std::size(sizes) };
    fwrite(hdr, sizeof hdr, 1, f);
    DWORD offset = 6 + 16 * (DWORD)std::size(sizes);
    for (size_t i = 0; i < std::size(sizes); i++) {
        BYTE e[16] = {};
        e[0] = (BYTE)(sizes[i] >= 256 ? 0 : sizes[i]);
        e[1] = e[0];
        *(WORD*)(e + 4) = 1;    // planes
        *(WORD*)(e + 6) = 32;   // bpp
        *(DWORD*)(e + 8) = (DWORD)imgs[i].size();
        *(DWORD*)(e + 12) = offset;
        fwrite(e, 16, 1, f);
        offset += (DWORD)imgs[i].size();
    }
    for (auto& d : imgs) fwrite(d.data(), 1, d.size(), f);
    fclose(f);
    if (pos.size() > 1) {
        const int ps = pos.size() > 2 ? _wtoi(pos[2].c_str()) : 512;
        std::vector<uint32_t> px;
        ton618::Render(px, ps, accent);
        std::vector<BYTE> unused;
        if (!Png(px, ps, unused, pos[1].c_str())) { fwprintf(stderr, L"preview failed\n"); return 1; }
    }
    wprintf(L"Wrote %s (%zu sizes)\n", pos[0].c_str(), std::size(sizes));
    CoUninitialize();
    return 0;
}
