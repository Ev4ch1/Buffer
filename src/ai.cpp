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
#include <algorithm>
#include <cmath>
#include <map>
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
    add(L"BUFFER_AI_PROGRESS", L"1");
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

// ---- jobs. ai_worker.py reports each step on its stdout (see emit() there); a small thread per job reads it.
struct AiReg {
    std::mutex m;
    std::vector<AiJob> jobs;                       // oldest first
    std::map<int, HANDLE> procs;                   // job objects of running workers, for Cancel
    std::map<std::wstring, std::wstring> renamed;
    int next = 1;
    HWND notify = nullptr;
    UINT msg = 0;
};
AiReg& Reg() { static AiReg* r = new AiReg; return *r; }   // never destroyed: reader threads may outlive main

template <class F> void Change(int id, F f) {
    AiReg& r = Reg();
    std::lock_guard<std::mutex> l(r.m);
    for (auto& j : r.jobs) {
        if (j.id != id || !j.Running()) continue;
        const AiStage was = j.stage;
        f(j);
        const ULONGLONG now = GetTickCount64();
        if (j.stage != was) j.stageAt = now;
        if (!j.Running()) j.ended = now;
        if (r.notify) PostMessageW(r.notify, r.msg, id, j.Running() ? 0 : 1);
    }
}
void Fail(int id, const std::wstring& why) {
    bool changed = false;   // a job that already ended keeps its own reason
    Change(id, [&](AiJob& j) { j.stage = AiStage::Failed; j.error = why; changed = true; });
    if (changed) Log("AI Integration: job %d failed: %s", id, Narrow(why).c_str());
}

void OnWorkerLine(int id, const std::string& line) {
    if (line.empty() || line[0] != '@') return;
    std::vector<std::wstring> f;
    const std::wstring w = FromUtf8(line.substr(1));
    for (size_t p = 0;;) {
        const size_t e = w.find(L'\t', p);
        f.push_back(w.substr(p, e == std::wstring::npos ? e : e - p));
        if (e == std::wstring::npos) break;
        p = e + 1;
    }
    if (f[0] == L"fail" && f.size() > 1) { Fail(id, f[1]); return; }
    if (f[0] == L"ok" && f.size() > 1) Log("AI Integration: job %d done: %s", id, Narrow(f[1]).c_str());
    Change(id, [&](AiJob& j) {
        if (f[0] == L"model" && f.size() > 1) j.model = f[1];
        else if (f[0] == L"step" && f.size() > 3) {
            j.stage = f[1] == L"asking" ? AiStage::Asking : f[1] == L"writing" ? AiStage::Writing : f[1] == L"renaming" ? AiStage::Renaming : AiStage::Frames;
            j.percent = (float)_wtoi(f[2].c_str());
            j.note = f[3];
        } else if (f[0] == L"named" && f.size() > 1) {
            Reg().renamed[j.clip] = f[1];
            Reg().renamed.erase(f[1]);   // back to an earlier name: no loop
            j.clip = f[1];
        } else if (f[0] == L"ok" && f.size() > 1) { j.title = f[1]; j.stage = AiStage::Done; }
    });
}

void ReadWorker(int id, HANDLE rd, HANDLE proc, HANDLE job) {
    std::string line;
    char buf[2048];
    auto drain = [&] {
        DWORD avail = 0, n = 0;
        while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail && ReadFile(rd, buf, std::min<DWORD>(avail, sizeof buf), &n, nullptr) && n)
            for (DWORD i = 0; i < n; i++) {
                if (buf[i] == '\n') { while (!line.empty() && line.back() == '\r') line.pop_back(); OnWorkerLine(id, line); line.clear(); }
                else if (line.size() < 8192) line += buf[i];
            }
    };
    while (WaitForSingleObject(proc, 60) == WAIT_TIMEOUT) drain();
    drain();
    DWORD code = 0;
    GetExitCodeProcess(proc, &code);
    { std::lock_guard<std::mutex> l(Reg().m); Reg().procs.erase(id); }
    CloseHandle(job);
    CloseHandle(proc);
    CloseHandle(rd);
    if (code == 0) Change(id, [](AiJob& j) { j.stage = AiStage::Done; });   // an older ai_worker.py reports nothing
    else Fail(id, L"The AI script stopped early (exit code " + std::to_wstring(code) + L"). See ai_worker.log");   // no-op if it said why
}

// ---- the sidecar (our own flat JSON: strings, numbers, lists of strings)
size_t JsonValue(const std::string& s, const char* key) {   // position of the value, npos if missing
    const std::string k = std::string("\"") + key + "\"";
    for (size_t p = 0; (p = s.find(k, p)) != std::string::npos; p += k.size()) {
        size_t q = p + k.size();
        while (q < s.size() && isspace((unsigned char)s[q])) q++;
        if (q >= s.size() || s[q] != ':') continue;   // the same word as a value
        for (q++; q < s.size() && isspace((unsigned char)s[q]);) q++;
        return q < s.size() ? q : std::string::npos;
    }
    return std::string::npos;
}
std::wstring JsonText(const std::string& s, size_t& p) {   // p at the opening quote; moves past the closing one
    std::string o;
    std::wstring r;
    auto flush = [&] { r += FromUtf8(o); o.clear(); };
    for (p++; p < s.size() && s[p] != '"'; p++) {
        if (s[p] != '\\' || p + 1 >= s.size()) { o += s[p]; continue; }
        const char c = s[++p];
        if (c == 'u' && p + 4 < s.size()) { flush(); r += (wchar_t)strtoul(s.substr(p + 1, 4).c_str(), nullptr, 16); p += 4; }
        else o += c == 'n' || c == 't' || c == 'r' ? ' ' : c;
    }
    if (p < s.size()) p++;
    flush();
    return r;
}
std::wstring JsonString(const std::string& s, const char* key) {
    size_t p = JsonValue(s, key);
    return p != std::string::npos && s[p] == '"' ? JsonText(s, p) : std::wstring();
}
double JsonNumber(const std::string& s, const char* key) {
    const size_t p = JsonValue(s, key);
    return p != std::string::npos && (isdigit((unsigned char)s[p]) || s[p] == '-') ? strtod(s.c_str() + p, nullptr) : -1;
}
std::vector<std::wstring> JsonList(const std::string& s, const char* key) {
    std::vector<std::wstring> v;
    size_t p = JsonValue(s, key);
    if (p == std::string::npos || s[p] != '[') return v;
    for (p++; p < s.size() && s[p] != ']';) { if (s[p] == '"') v.push_back(JsonText(s, p)); else p++; }
    return v;
}

}  // namespace

std::vector<AiJob> AiJobs() {
    std::lock_guard<std::mutex> l(Reg().m);
    return { Reg().jobs.rbegin(), Reg().jobs.rend() };
}
bool AiJobFor(const std::wstring& clip, AiJob& job) {
    std::lock_guard<std::mutex> l(Reg().m);
    for (auto it = Reg().jobs.rbegin(); it != Reg().jobs.rend(); ++it)
        if (!_wcsicmp(it->clip.c_str(), clip.c_str())) { job = *it; return true; }
    return false;
}
bool AiJobById(int id, AiJob& job) {
    std::lock_guard<std::mutex> l(Reg().m);
    for (auto& j : Reg().jobs) if (j.id == id) { job = j; return true; }
    return false;
}
int AiRunningCount() {
    std::lock_guard<std::mutex> l(Reg().m);
    return (int)std::count_if(Reg().jobs.begin(), Reg().jobs.end(), [](const AiJob& j) { return j.Running(); });
}
bool CancelAiJob(int id) {
    bool stopped = false;
    Change(id, [&](AiJob& j) {   // holds the lock, so the process handle is still ours
        auto it = Reg().procs.find(id);
        if (j.stage > AiStage::Asking || it == Reg().procs.end()) return;
        TerminateJobObject(it->second, 1);
        j.stage = AiStage::Cancelled;
        stopped = true;
    });
    if (stopped) Log("AI Integration: job %d cancelled", id);
    return stopped;
}
void MarkAiJobSeen(int id) {
    std::lock_guard<std::mutex> l(Reg().m);
    for (auto& j : Reg().jobs) if (j.id == id) j.seen = true;
}
float AiJobProgress(const AiJob& j) {
    if (!j.Running()) return 1;
    float p = j.percent / 100;
    if (j.stage == AiStage::Asking) p += 0.46f * (1 - std::exp(-(float)(GetTickCount64() - j.stageAt) / 8000));   // no real figure: ease towards the next step
    return std::clamp(p, 0.02f, 1.0f);
}
std::wstring AiCurrentPath(const std::wstring& clip) {
    std::lock_guard<std::mutex> l(Reg().m);
    std::wstring p = clip;
    for (int i = 0; i < 16; i++) {
        auto it = Reg().renamed.find(p);
        if (it == Reg().renamed.end()) break;
        p = it->second;
    }
    return p;
}
std::wstring AiProviderName(const std::wstring& p) { return p == L"gemini" ? L"Google Gemini" : p == L"ollama" ? L"Ollama" : L"OpenRouter"; }
void SetAiNotify(HWND w, UINT msg) {
    std::lock_guard<std::mutex> l(Reg().m);
    Reg().notify = w;
    Reg().msg = msg;
}
bool ReadAiInfo(const std::wstring& clip, AiInfo& a) {
    a = {};
    const size_t dot = clip.find_last_of(L'.');
    FILE* f = nullptr;
    if (_wfopen_s(&f, (clip.substr(0, dot) + L".json").c_str(), L"rb") || !f) return false;
    std::string s;
    char buf[8192];
    size_t n;
    while (s.size() < (1 << 20) && (n = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
    fclose(f);
    a.provider = JsonString(s, "provider");
    a.event = JsonString(s, "event");
    if (a.provider.empty() || a.event.empty()) return false;   // bookmarks only
    a.game = JsonString(s, "game_name");
    a.level = JsonString(s, "level_or_map");
    a.summary = JsonString(s, "summary");
    a.model = JsonString(s, "model");
    a.titles = JsonList(s, "youtube_titles");
    a.tags = JsonList(s, "tags");
    a.highlight = JsonNumber(s, "highlight_sec");
    a.seconds = JsonNumber(s, "ai_seconds");
    a.cost = JsonNumber(s, "cost_usd");
    a.tokens = (int)(std::max(0.0, JsonNumber(s, "tokens_in")) + std::max(0.0, JsonNumber(s, "tokens_out")));
    return true;
}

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

void RunAiIntegration(const Config& cfg, const std::wstring& clip, bool recording, bool manual) {
    int id;
    {
        AiReg& r = Reg();
        std::lock_guard<std::mutex> l(r.m);
        for (auto& j : r.jobs) if (j.Running() && j.clip == clip) return;   // already on it
        AiJob j;
        j.id = id = r.next++;
        j.clip = j.origin = clip;
        j.provider = cfg.ai_provider;
        j.model = cfg.ai_model;
        j.note = L"Starting";
        j.started = j.stageAt = GetTickCount64();
        j.recording = recording;
        j.manual = manual;
        r.jobs.push_back(j);
        if (r.jobs.size() > 40 && !r.jobs.front().Running()) r.jobs.erase(r.jobs.begin());
        if (r.notify) PostMessageW(r.notify, r.msg, id, 0);
    }
    const std::wstring worker = AiWorkerPath();
    if (worker.empty()) { Fail(id, L"ai_worker.py is missing. Put it next to Buffer.exe"); return; }
    const std::wstring path = SearchPathList();
    const std::wstring python = FindPython(path);
    if (python.empty()) { Fail(id, L"Python 3 wasn't found. Run Test Setup in Settings"); return; }
    std::wstring key = UnprotectSecret(cfg.ai_key_dpapi);
    if (key.empty() && cfg.ai_provider != L"ollama") { Fail(id, L"No API key saved for " + AiProviderName(cfg.ai_provider) + L". Add it in Settings"); return; }
    std::wstring env = ChildEnv(cfg, key, path, FindOnPath(L"ffmpeg.exe", path), recording ? L"recording" : L"clip");
    Wipe(key);
    std::wstring cmd = python + L" -I \"" + worker + L"\" \"" + clip + L"\"";
    const std::wstring dir = ExeDir();
    SECURITY_ATTRIBUTES sa{ sizeof sa, nullptr, TRUE };
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) { Wipe(env); Fail(id, L"Couldn't start the AI script"); return; }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{ sizeof si };
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = wr;
    PROCESS_INFORMATION pi{};
    HANDLE job = CreateJobObjectW(nullptr, nullptr);   // no kill-on-close: the worker may outlive Buffer
    const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED, env.data(), dir.c_str(), &si, &pi);
    const DWORD startError = ok ? 0 : GetLastError();
    CloseHandle(wr);
    if (ok) {
        AssignProcessToJobObject(job, pi.hProcess);
        { std::lock_guard<std::mutex> l(Reg().m); Reg().procs[id] = job; }
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        std::thread(ReadWorker, id, rd, pi.hProcess, job).detach();
        Log("AI Integration started (pid %lu, %s, %s%s) for %s", pi.dwProcessId, Narrow(cfg.ai_provider).c_str(),
            Narrow(cfg.ai_preset).c_str(), recording ? ", recording" : "", Narrow(clip).c_str());
    } else {
        CloseHandle(rd);
        CloseHandle(job);
        Fail(id, L"Couldn't start the AI script (error " + std::to_wstring(startError) + L")");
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
