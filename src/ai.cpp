// AI Integration (optional): clip naming, searchable .json metadata, a highlight marker, a YouTube upload
// pack, chapters for recordings and bug-report notes, set up entirely from Settings.
//
// Buffer.exe itself never talks to an AI provider. When "ai_enabled" is on, after each save it starts
// ai_worker.py (next to the exe) with Python, at below-normal priority and without a window. The provider,
// preset and API key are passed in the child's environment block (CreateProcessW), never on a command
// line, so they don't show up in process listings. The key is stored in config.json encrypted with Windows
// DPAPI (CryptProtectData), which only this Windows user on this PC can decrypt.
#include "replay.h"
#include <wincrypt.h>
#include <shlobj.h>
#include <mutex>
#pragma comment(lib, "crypt32.lib")

namespace {

const char kEntropy[] = "Buffer.ai_key.v1";

std::string ToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
std::wstring FromUtf8(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}
template <class S> void Wipe(S& s) { if (!s.empty()) SecureZeroMemory(s.data(), s.size() * sizeof(s[0])); s.clear(); }

std::wstring ExeDir() {
    std::wstring d = OwnExePath();
    d.resize(d.find_last_of(L'\\'));
    return d;
}

std::wstring RegPath(HKEY root, const wchar_t* key) {
    wchar_t buf[8192];
    DWORD cb = sizeof buf - sizeof(wchar_t), type = 0;
    if (RegGetValueW(root, key, L"Path", RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, &type, buf, &cb) != ERROR_SUCCESS) return {};
    wchar_t out[8192];
    DWORD n = ExpandEnvironmentStringsW(buf, out, (DWORD)std::size(out));
    return n && n <= std::size(out) ? out : buf;
}

// PATH as a fresh login would see it: ours, plus the user and machine PATH from the registry (a Python or
// ffmpeg that winget installed after Buffer started), plus winget's Links folder.
std::wstring SearchPathList() {
    std::wstring p;
    wchar_t cur[8192];
    if (GetEnvironmentVariableW(L"PATH", cur, (DWORD)std::size(cur))) p = cur;
    for (const std::wstring& extra : { RegPath(HKEY_CURRENT_USER, L"Environment"),
                                       RegPath(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment") })
        if (!extra.empty()) p += L";" + extra;
    PWSTR la = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &la))) p += L";" + std::wstring(la) + L"\\Microsoft\\WinGet\\Links";
    CoTaskMemFree(la);
    return p;
}

std::wstring FindOnPath(const wchar_t* exe, const std::wstring& path) {
    wchar_t out[MAX_PATH];
    return SearchPathW(path.c_str(), exe, nullptr, MAX_PATH, out, nullptr) ? out : std::wstring();
}

// Runs a hidden child, collects stdout + stderr (up to 64 KB). Kills it after timeoutMs.
bool RunCapture(std::wstring cmd, const wchar_t* env, DWORD timeoutMs, std::string& out, DWORD& exitCode) {
    out.clear();
    exitCode = (DWORD)-1;
    SECURITY_ATTRIBUTES sa{ sizeof sa, nullptr, TRUE };
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return false;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{ sizeof si };
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = wr;
    si.hStdInput = nullptr;
    PROCESS_INFORMATION pi{};
    const std::wstring dir = ExeDir();
    const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS | (env ? CREATE_UNICODE_ENVIRONMENT : 0),
                                   (LPVOID)env, dir.c_str(), &si, &pi);
    CloseHandle(wr);
    if (!ok) { CloseHandle(rd); return false; }
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    char buf[4096];
    for (;;) {
        DWORD avail = 0, n = 0;
        while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail &&
               ReadFile(rd, buf, std::min<DWORD>(avail, sizeof buf), &n, nullptr) && n) {
            if (out.size() < 65536) out.append(buf, n);
        }
        if (WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0) break;
        if (GetTickCount64() > deadline) { TerminateProcess(pi.hProcess, 1); WaitForSingleObject(pi.hProcess, 2000); break; }
    }
    DWORD n = 0;
    while (ReadFile(rd, buf, sizeof buf, &n, nullptr) && n) if (out.size() < 65536) out.append(buf, n);
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(rd);
    return true;
}

std::string Trim(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) s.pop_back();
    size_t i = 0;
    while (i < s.size() && (s[i] == '\r' || s[i] == '\n' || s[i] == ' ')) i++;
    return s.substr(i);
}
std::string LastLine(const std::string& s) {
    std::string t = Trim(s);
    size_t p = t.find_last_of('\n');
    return Trim(p == std::string::npos ? t : t.substr(p + 1));
}

// "C:\...\py.exe" -3   or   "C:\...\python.exe". Checked by running --version: the Microsoft Store alias
// python.exe (that only opens the Store) fails that test. Cached once found.
std::mutex g_pyMutex;
std::wstring g_python, g_pythonVersion;

std::wstring FindPython(const std::wstring& path, std::wstring* version = nullptr) {
    {
        std::lock_guard<std::mutex> l(g_pyMutex);
        if (!g_python.empty()) { if (version) *version = g_pythonVersion; return g_python; }
    }
    struct Cand { const wchar_t* exe; const wchar_t* args; };
    for (const Cand& c : { Cand{ L"py.exe", L" -3" }, Cand{ L"python.exe", L"" }, Cand{ L"python3.exe", L"" } }) {
        const std::wstring exe = FindOnPath(c.exe, path);
        if (exe.empty()) continue;
        const std::wstring prefix = L"\"" + exe + L"\"" + c.args;
        std::string out;
        DWORD code = 0;
        if (!RunCapture(prefix + L" --version", nullptr, 10000, out, code) || code != 0) continue;
        out = LastLine(out);
        if (out.rfind("Python 3", 0) != 0) continue;
        std::lock_guard<std::mutex> l(g_pyMutex);
        g_python = prefix;
        g_pythonVersion = FromUtf8(out);
        if (version) *version = g_pythonVersion;
        return g_python;
    }
    return {};
}

// Environment block for ai_worker.py: our own environment minus anything we set, plus the fresh PATH and
// the BUFFER_AI_* settings. Returned double-NUL terminated, ready for CREATE_UNICODE_ENVIRONMENT.
std::wstring ChildEnv(const Config& cfg, const std::wstring& key, const std::wstring& path, const std::wstring& ffmpeg,
                      const wchar_t* kind = L"clip") {
    std::wstring block;
    if (LPWCH env = GetEnvironmentStringsW()) {
        for (const wchar_t* p = env; *p; p += wcslen(p) + 1) {
            if (!_wcsnicmp(p, L"PATH=", 5) || !_wcsnicmp(p, L"BUFFER_AI_", 10) || !_wcsnicmp(p, L"FFMPEG_PATH=", 12)) continue;
            block.append(p);
            block.push_back(L'\0');
        }
        FreeEnvironmentStringsW(env);
    }
    auto add = [&](const wchar_t* k, const std::wstring& v) {
        std::wstring clean = v;
        for (auto& ch : clean) if (ch == L'\0' || ch == L'\r' || ch == L'\n') ch = L' ';
        block += k; block += L'='; block += clean; block.push_back(L'\0');
    };
    add(L"PATH", path);
    add(L"BUFFER_AI_KIND", kind);
    add(L"BUFFER_AI_PROVIDER", cfg.ai_provider);
    add(L"BUFFER_AI_PRESET", cfg.ai_preset);
    if (!cfg.ai_custom_prompt.empty()) add(L"BUFFER_AI_PROMPT", cfg.ai_custom_prompt);
    if (!cfg.ai_model.empty()) add(L"BUFFER_AI_MODEL", cfg.ai_model);
    add(L"BUFFER_AI_UPLOAD_PACK", cfg.ai_generate_upload_pack ? L"1" : L"0");
    add(L"BUFFER_AI_CHAPTERS", cfg.ai_chapters_on_recording ? L"1" : L"0");
    add(L"BUFFER_AI_NAME_RECORDINGS", cfg.run_ai_on_normal_recording ? L"1" : L"0");
    if (!ffmpeg.empty()) add(L"FFMPEG_PATH", ffmpeg);
    if (!key.empty()) add(L"BUFFER_AI_KEY", key);
    block.push_back(L'\0');
    return block;
}

}  // namespace

std::wstring ProtectSecret(const std::wstring& plain) {
    if (plain.empty()) return {};
    std::string u = ToUtf8(plain);
    DATA_BLOB in{ (DWORD)u.size(), (BYTE*)u.data() }, ent{ (DWORD)(sizeof kEntropy - 1), (BYTE*)kEntropy }, out{};
    const BOOL ok = CryptProtectData(&in, L"Buffer secret", &ent, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out);
    Wipe(u);
    if (!ok) { Log("Buffer: could not encrypt a secret (error %lu)", GetLastError()); return {}; }
    DWORD n = 0;
    CryptBinaryToStringW(out.pbData, out.cbData, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &n);
    std::wstring b64(n, L'\0');
    CryptBinaryToStringW(out.pbData, out.cbData, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, b64.data(), &n);
    b64.resize(n);
    LocalFree(out.pbData);
    return b64;
}

std::wstring UnprotectSecret(const std::wstring& b64) {
    if (b64.empty()) return {};
    DWORD n = 0;
    if (!CryptStringToBinaryW(b64.c_str(), 0, CRYPT_STRING_BASE64, nullptr, &n, nullptr, nullptr) || !n) return {};
    std::vector<BYTE> raw(n);
    if (!CryptStringToBinaryW(b64.c_str(), 0, CRYPT_STRING_BASE64, raw.data(), &n, nullptr, nullptr)) return {};
    DATA_BLOB in{ n, raw.data() }, ent{ (DWORD)(sizeof kEntropy - 1), (BYTE*)kEntropy }, out{};
    if (!CryptUnprotectData(&in, nullptr, &ent, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        Log("Buffer: a saved key / webhook can't be decrypted (another Windows user or PC?); enter it again in Settings");
        return {};
    }
    std::string s((const char*)out.pbData, out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    std::wstring w = FromUtf8(s);
    Wipe(s);
    return w;
}

std::wstring AiWorkerPath() {
    const std::wstring p = ExeDir() + L"\\ai_worker.py";
    return GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES ? std::wstring() : p;
}

bool AiIntegrationWanted(const Config& cfg) {
    if (!cfg.ai_enabled) return false;
    std::wstring hook = cfg.on_clip_saved_cmd;
    for (auto& ch : hook) ch = (wchar_t)towlower(ch);
    return hook.find(L"ai_worker.py") == std::wstring::npos;   // the old manual setup already runs it
}

void RunAiIntegration(const Config& cfg, const std::wstring& clip, bool recording) {
    const std::wstring worker = AiWorkerPath();
    if (worker.empty()) { Log("AI Integration: ai_worker.py is not next to Buffer.exe; skipped"); return; }
    const std::wstring path = SearchPathList();
    const std::wstring python = FindPython(path);
    if (python.empty()) { Log("AI Integration: Python 3 not found (Settings > AI Integration > Test AI Setup); skipped"); return; }
    std::wstring key = UnprotectSecret(cfg.ai_key_dpapi);
    if (key.empty() && cfg.ai_provider != L"ollama") { Log("AI Integration: no API key saved for %s; skipped", Narrow(cfg.ai_provider).c_str()); return; }
    std::wstring env = ChildEnv(cfg, key, path, FindOnPath(L"ffmpeg.exe", path), recording ? L"recording" : L"clip");
    Wipe(key);
    std::wstring cmd = python + L" -I \"" + worker + L"\" \"" + clip + L"\"";
    const std::wstring dir = ExeDir();
    STARTUPINFOW si{ sizeof si };
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS | CREATE_UNICODE_ENVIRONMENT, env.data(), dir.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        Log("AI Integration started (pid %lu, %s, %s%s) for %s", pi.dwProcessId, Narrow(cfg.ai_provider).c_str(),
            Narrow(cfg.ai_preset).c_str(), recording ? ", recording" : "", Narrow(clip).c_str());
    } else {
        Log("AI Integration failed to start (error %lu)", GetLastError());
    }
    Wipe(env);
}

AiTestResult TestAiSetup(const Config& cfg, const std::wstring& keyPlain) {
    AiTestResult r;
    const std::wstring worker = AiWorkerPath();
    r.worker = !worker.empty();
    const std::wstring path = SearchPathList();
    std::wstring ver;
    const std::wstring python = FindPython(path, &ver);
    r.python = !python.empty();
    r.pythonInfo = r.python ? ver : L"Python 3 not found";
    const std::wstring ffmpeg = FindOnPath(L"ffmpeg.exe", path);
    if (!ffmpeg.empty()) {
        std::string out;
        DWORD code = 0;
        r.ffmpeg = RunCapture(L"\"" + ffmpeg + L"\" -hide_banner -version", nullptr, 10000, out, code) && code == 0;
        out = Trim(out);
        r.ffmpegInfo = r.ffmpeg ? FromUtf8(out.substr(0, std::min(out.find('\n'), out.find(" Copyright")))) : L"ffmpeg found but won't run";
    } else {
        r.ffmpegInfo = L"ffmpeg not found";
    }
    if (!r.worker) { r.providerInfo = L"ai_worker.py is missing: put it next to Buffer.exe"; return r; }
    if (!r.python) { r.providerInfo = L"Provider not checked (needs Python)"; return r; }
    std::wstring key = keyPlain;
    std::wstring env = ChildEnv(cfg, key, path, ffmpeg);
    Wipe(key);
    std::string out;
    DWORD code = 0;
    if (RunCapture(python + L" -I \"" + worker + L"\" --test", env.c_str(), 45000, out, code)) {
        std::string line = LastLine(out);
        if (line.rfind("OK ", 0) == 0) { r.provider = true; line = line.substr(3); }
        else if (line.rfind("ERR ", 0) == 0) line = line.substr(4);
        else if (line.empty()) line = "no answer from ai_worker.py (exit code " + std::to_string((int)code) + ")";
        r.providerInfo = FromUtf8(line.substr(0, 300));
    } else {
        r.providerInfo = L"could not run ai_worker.py";
    }
    Wipe(env);
    Log("AI Integration test: python %s, ffmpeg %s, %s: %s", r.python ? "ok" : "missing", r.ffmpeg ? "ok" : "missing",
        Narrow(cfg.ai_provider).c_str(), Narrow(r.providerInfo).c_str());
    return r;
}

bool LaunchDependencyInstaller(bool python, bool ffmpeg) {
    std::wstring script = L"$ErrorActionPreference='Continue'; Write-Host 'Buffer AI Integration: installing Python / FFmpeg with winget...' -ForegroundColor Cyan; ";
    const wchar_t* flags = L" --accept-source-agreements --accept-package-agreements; ";
    if (python) script += std::wstring(L"winget install -e --id Python.Python.3.12") + flags;
    if (ffmpeg) script += std::wstring(L"winget install -e --id Gyan.FFmpeg") + flags;
    script += L"Write-Host ''; Write-Host 'Done. Go back to Buffer and press Test AI Setup.' -ForegroundColor Green; Read-Host 'Press Enter to close'";
    std::wstring params = L"-NoProfile -Command \"" + script + L"\"";
    HINSTANCE h = ShellExecuteW(nullptr, L"open", L"powershell.exe", params.c_str(), nullptr, SW_SHOWNORMAL);
    const bool ok = (INT_PTR)h > 32;
    Log("AI Integration: dependency installer %s (python %d, ffmpeg %d)", ok ? "started" : "failed to start", python, ffmpeg);
    return ok;
}
