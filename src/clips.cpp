// Small clip helpers shared by the main window, the hub, Settings and Quick Trim: listing clips (also in
// game subfolders), the clip sidecar (<clip>.json: bookmarks and the AI highlight), the foreground app's
// name (organize_by_game, auto-stop) and a tiny synthesized chime (no sound files shipped).
#include "replay.h"
#include <mmsystem.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#pragma comment(lib, "winmm.lib")

namespace {

void AddMp4s(const std::wstring& dir, std::vector<ClipFile>& out) {
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((dir + L"\\*.mp4").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        out.push_back({ dir + L"\\" + fd.cFileName, fd.ftLastWriteTime, (uint64_t)fd.nFileSizeHigh << 32 | fd.nFileSizeLow });
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}

std::string ReadSmallFile(const std::wstring& path, size_t max = 1 << 20) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") || !f) return {};
    std::string s;
    char buf[8192];
    size_t n;
    while (s.size() < max && (n = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
    fclose(f);
    return s;
}

// The number after "key": in a JSON text (our own files: no need for a full parser).
bool FindNumber(const std::string& s, const char* key, double& v) {
    const std::string k = std::string("\"") + key + "\"";
    size_t p = s.find(k);
    if (p == std::string::npos) return false;
    p = s.find(':', p + k.size());
    if (p == std::string::npos) return false;
    p++;
    while (p < s.size() && isspace((unsigned char)s[p])) p++;
    char* end = nullptr;
    v = strtod(s.c_str() + p, &end);
    return end != s.c_str() + p;
}
std::vector<double> FindNumberArray(const std::string& s, const char* key) {
    std::vector<double> r;
    const std::string k = std::string("\"") + key + "\"";
    size_t p = s.find(k);
    if (p == std::string::npos) return r;
    p = s.find('[', p + k.size());
    const size_t e = p == std::string::npos ? p : s.find(']', p);
    if (e == std::string::npos) return r;
    for (p++; p < e;) {
        while (p < e && (isspace((unsigned char)s[p]) || s[p] == ',')) p++;
        if (p >= e) break;
        char* end = nullptr;
        const double v = strtod(s.c_str() + p, &end);
        if (end == s.c_str() + p) break;   // not a plain number list
        r.push_back(v);
        p = end - s.c_str();
    }
    return r;
}

std::wstring SidecarPath(const std::wstring& clip) {
    const size_t dot = clip.find_last_of(L'.');
    const size_t slash = clip.find_last_of(L'\\');
    return (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash) ? clip.substr(0, dot) : clip) + L".json";
}

// 16-bit mono PCM WAV in memory: a short, quiet two-partial bell (or a single soft tick).
std::vector<uint8_t> MakeChime(bool soft) {
    const int rate = 44100;
    const double len = soft ? 0.14 : 0.42;
    const int n = (int)(rate * len);
    std::vector<int16_t> pcm(n);
    for (int i = 0; i < n; i++) {
        const double t = (double)i / rate;
        const double attack = std::min(1.0, t / 0.006);
        double v;
        if (soft) v = 0.16 * std::sin(2 * 3.14159265358979 * 1760.0 * t) * std::exp(-t * 28);
        else v = 0.15 * std::sin(2 * 3.14159265358979 * 1318.5 * t) * std::exp(-t * 9) +
                 0.08 * std::sin(2 * 3.14159265358979 * 1975.5 * t) * std::exp(-t * 14) +
                 0.04 * std::sin(2 * 3.14159265358979 * 2637.0 * t) * std::exp(-t * 22);
        pcm[i] = (int16_t)std::lrint(std::clamp(v * attack, -1.0, 1.0) * 32767);
    }
    std::vector<uint8_t> w(44 + n * 2);
    auto u32 = [&](size_t o, uint32_t v) { memcpy(&w[o], &v, 4); };
    auto u16 = [&](size_t o, uint16_t v) { memcpy(&w[o], &v, 2); };
    memcpy(&w[0], "RIFF", 4); u32(4, (uint32_t)(36 + n * 2)); memcpy(&w[8], "WAVEfmt ", 8);
    u32(16, 16); u16(20, 1); u16(22, 1); u32(24, rate); u32(28, rate * 2); u16(32, 2); u16(34, 16);
    memcpy(&w[36], "data", 4); u32(40, (uint32_t)(n * 2));
    memcpy(&w[44], pcm.data(), n * 2);
    return w;
}

}  // namespace

std::vector<ClipFile> ListClips(const std::wstring& dir, size_t max) {
    std::vector<ClipFile> v;
    AddMp4s(dir, v);
    WIN32_FIND_DATAW fd;   // organize_by_game: one level of game folders
    HANDLE f = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
            AddMp4s(dir + L"\\" + fd.cFileName, v);
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    std::sort(v.begin(), v.end(), [](const ClipFile& a, const ClipFile& b) { return CompareFileTime(&a.time, &b.time) > 0; });
    if (max && v.size() > max) v.resize(max);
    return v;
}

void PlayChime(bool soft) {
    static const std::vector<uint8_t> bell = MakeChime(false), tick = MakeChime(true);
    const auto& w = soft ? tick : bell;
    PlaySoundW((LPCWSTR)w.data(), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}

std::wstring ForegroundAppName(DWORD* pidOut) {
    if (pidOut) *pidOut = 0;
    HWND w = GetForegroundWindow();
    if (!w) return {};
    wchar_t cls[64] = L"";
    GetClassNameW(w, cls, 64);
    if (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW") || !wcscmp(cls, L"Shell_TrayWnd")) return {};
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (!pid || pid == GetCurrentProcessId()) return {};
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return {};
    wchar_t path[MAX_PATH];
    DWORD n = MAX_PATH;
    const BOOL ok = QueryFullProcessImageNameW(p, 0, path, &n);
    CloseHandle(p);
    if (!ok) return {};
    std::wstring name = path;
    name = name.substr(name.find_last_of(L'\\') + 1);
    if (name.size() > 4 && !_wcsicmp(name.c_str() + name.size() - 4, L".exe")) name.resize(name.size() - 4);
    static const wchar_t* const kShell[] = { L"explorer", L"ShellExperienceHost", L"StartMenuExperienceHost", L"SearchHost",
                                             L"SearchApp", L"ApplicationFrameHost", L"TextInputHost", L"LockApp", L"dwm",
                                             L"Taskmgr", L"SystemSettings", L"Buffer" };
    for (auto s : kShell) if (!_wcsicmp(name.c_str(), s)) return {};
    for (const wchar_t* junk : { L"-Win64-Shipping", L"-WinGDK-Shipping", L"_x64", L"-Win64", L"_dx12", L"_dx11", L"_x86" })
        for (size_t q; (q = name.find(junk)) != std::wstring::npos;) name.erase(q, wcslen(junk));
    std::wstring clean;
    for (wchar_t c : name) if (iswalnum(c) || c == L'-' || c == L'_' || c == L' ') clean += c;
    while (!clean.empty() && (clean.back() == L' ' || clean.back() == L'.')) clean.pop_back();
    if (clean.size() > 40) clean.resize(40);
    if (clean.empty()) return {};
    if (pidOut) *pidOut = pid;
    return clean;
}

bool ReadClipMarkers(const std::wstring& clip, ClipMarkers& m) {
    m = {};
    const std::string s = ReadSmallFile(SidecarPath(clip));
    if (s.empty()) return false;
    double v;
    if (FindNumber(s, "highlight_sec", v) && v >= 0) m.highlight = v;
    m.bookmarks = FindNumberArray(s, "bookmarks");
    return true;
}

bool WriteRecordingBookmarks(const std::wstring& clip, const std::vector<double>& secs) {
    std::string name = Narrow(clip.substr(clip.find_last_of(L'\\') + 1)), esc;
    for (char c : name) { if (c == '"' || c == '\\') esc += '\\'; esc += c; }
    std::string j = "{\n  \"clip\": \"" + esc + "\",\n  \"kind\": \"recording\",\n  \"bookmarks\": [";
    char b[32];
    for (size_t i = 0; i < secs.size(); i++) { sprintf_s(b, "%s%.2f", i ? ", " : "", secs[i]); j += b; }
    j += "]\n}\n";
    FILE* f = nullptr;
    if (_wfopen_s(&f, SidecarPath(clip).c_str(), L"wb") || !f) return false;
    const bool ok = fwrite(j.data(), 1, j.size(), f) == j.size();
    fclose(f);
    return ok;
}

// Length of an MP4 from its mvhd box (top level + moov only: a few small reads, no decoding).
double Mp4Duration(const std::wstring& path) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") || !f) return 0;
    auto be32 = [](const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; };
    double secs = 0;
    int64_t pos = 0, end = INT64_MAX, moovEnd = -1;
    _fseeki64(f, 0, SEEK_END);
    end = _ftelli64(f);
    for (int guard = 0; guard < 64 && pos + 8 <= end; guard++) {
        uint8_t h[16];
        _fseeki64(f, pos, SEEK_SET);
        if (fread(h, 1, 8, f) != 8) break;
        uint64_t size = be32(h);
        int hdr = 8;
        if (size == 1) { if (fread(h + 8, 1, 8, f) != 8) break; size = (uint64_t)be32(h + 8) << 32 | be32(h + 12); hdr = 16; }
        else if (size == 0) size = end - pos;
        if (size < (uint64_t)hdr) break;
        if (!memcmp(h + 4, "moov", 4)) { moovEnd = pos + (int64_t)size; pos += hdr; continue; }  // descend
        if (!memcmp(h + 4, "mvhd", 4) && moovEnd > 0) {
            uint8_t m[32];
            size_t n = fread(m, 1, sizeof m, f);
            if (n >= 20 && m[0] == 0) { uint32_t ts = be32(m + 12), du = be32(m + 16); if (ts) secs = (double)du / ts; }
            else if (n >= 32 && m[0] == 1) { uint32_t ts = be32(m + 20); uint64_t du = (uint64_t)be32(m + 24) << 32 | be32(m + 28); if (ts) secs = (double)du / ts; }
            break;
        }
        pos += (int64_t)size;
    }
    fclose(f);
    return secs;
}
