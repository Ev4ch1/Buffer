// Opt-in local control pipe (config "enable_ipc_pipe"): \\.\pipe\Buffer.
// One low-priority thread, one client at a time, newline-terminated ASCII commands:
//   CLIP_NOW, CLIP_SHORT, CLIP_3, PAUSE, RESUME, STATUS, RECORD_START, RECORD_STOP, BOOKMARK   ->   one reply line each ("OK ...", "BUSY ...", "ERR ...", or STATUS JSON).
// Only the current user (and SYSTEM) may connect; remote clients are rejected. Everything waits on events,
// so the thread uses no CPU between commands, and it owns no GDI/USER objects.
#include "replay.h"
#include <sddl.h>

namespace {

std::thread g_th;
HANDLE g_stop = nullptr;
std::atomic<bool> g_running{ false };
std::string (*g_handler)(const std::string&) = nullptr;

constexpr wchar_t kPipeName[] = L"\\\\.\\pipe\\Buffer";
constexpr DWORD kIdleTimeoutMs = 30000;   // a client that goes quiet is disconnected
constexpr size_t kMaxLine = 1024;

// D:P(A;;GA;;;SY)(A;;GA;;;<current user SID>): nobody else on the machine can drive the recorder.
bool OwnerOnlySecurity(SECURITY_ATTRIBUTES& sa) {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    BYTE buf[256];
    DWORD len = 0;
    bool ok = GetTokenInformation(tok, TokenUser, buf, sizeof buf, &len) != 0;
    CloseHandle(tok);
    if (!ok) return false;
    LPWSTR sid = nullptr;
    if (!ConvertSidToStringSidW(((TOKEN_USER*)buf)->User.Sid, &sid)) return false;
    std::wstring sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;" + std::wstring(sid) + L")";
    LocalFree(sid);
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) return false;
    sa = { sizeof sa, sd, FALSE };
    return true;
}

// Waits for an overlapped operation, the stop event or a timeout. Returns bytes, or -1 (stopped/timeout/broken).
long WaitIo(HANDLE pipe, OVERLAPPED& ov, BOOL started, DWORD timeoutMs) {
    DWORD n = 0;
    if (started) { GetOverlappedResult(pipe, &ov, &n, FALSE); return (long)n; }
    if (GetLastError() != ERROR_IO_PENDING) return -1;
    HANDLE hs[2] = { g_stop, ov.hEvent };
    const DWORD r = WaitForMultipleObjects(2, hs, FALSE, timeoutMs);
    if (r != WAIT_OBJECT_0 + 1) {
        CancelIoEx(pipe, &ov);
        GetOverlappedResult(pipe, &ov, &n, TRUE);   // let the cancelled I/O finish before ov goes away
        return -1;
    }
    if (!GetOverlappedResult(pipe, &ov, &n, FALSE)) return -1;
    return (long)n;
}

void Serve(HANDLE pipe, HANDLE ev) {
    std::string pending;
    char buf[256];
    for (;;) {
        OVERLAPPED ov{};
        ov.hEvent = ev;
        ResetEvent(ev);
        const long n = WaitIo(pipe, ov, ReadFile(pipe, buf, sizeof buf, nullptr, &ov), kIdleTimeoutMs);
        if (n <= 0) return;   // client closed, idle timeout or shutdown
        pending.append(buf, (size_t)n);
        for (size_t nl; (nl = pending.find('\n')) != std::string::npos;) {
            std::string line = pending.substr(0, nl);
            pending.erase(0, nl + 1);
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
            while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.erase(0, 1);
            if (line.empty()) continue;
            for (char& c : line) if (c >= 'a' && c <= 'z') c = (char)(c - 32);
            std::string reply = g_handler ? g_handler(line) : "ERR not ready";
            reply += "\n";
            OVERLAPPED wo{};
            wo.hEvent = ev;
            ResetEvent(ev);
            if (WaitIo(pipe, wo, WriteFile(pipe, reply.data(), (DWORD)reply.size(), nullptr, &wo), 5000) < 0) return;
        }
        if (pending.size() > kMaxLine) return;   // not our protocol: drop the client
    }
}

void PipeThread() {
    MakeBackgroundThread(L"RB ipc pipe");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    SECURITY_ATTRIBUTES sa{};
    const bool secured = OwnerOnlySecurity(sa);
    if (!secured) Log("IPC pipe: could not build an owner-only ACL (%lu); not listening", GetLastError());
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    bool logged = false;
    while (secured && ev && WaitForSingleObject(g_stop, 0) != WAIT_OBJECT_0) {
        HANDLE pipe = CreateNamedPipeW(kPipeName, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                       PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                       1, 4096, 4096, 0, &sa);
        if (pipe == INVALID_HANDLE_VALUE) {
            Log("IPC pipe: CreateNamedPipe failed (%lu)%s", GetLastError(),
                GetLastError() == ERROR_ACCESS_DENIED ? " - another program already owns \\\\.\\pipe\\Buffer" : "");
            WaitForSingleObject(g_stop, 10000);   // retry later, or stop
            continue;
        }
        if (!logged) { Log("IPC pipe: listening on \\\\.\\pipe\\Buffer (CLIP_NOW, CLIP_SHORT, CLIP_3, PAUSE, RESUME, STATUS, RECORD_START, RECORD_STOP, BOOKMARK)"); logged = true; }
        OVERLAPPED ov{};
        ov.hEvent = ev;
        ResetEvent(ev);
        bool connected = ConnectNamedPipe(pipe, &ov) != 0;
        if (!connected) {
            const DWORD e = GetLastError();
            if (e == ERROR_PIPE_CONNECTED) connected = true;
            else if (e == ERROR_IO_PENDING) connected = WaitIo(pipe, ov, FALSE, INFINITE) >= 0;
        }
        if (connected) Serve(pipe, ev);
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
    }
    if (ev) CloseHandle(ev);
    if (secured) LocalFree(sa.lpSecurityDescriptor);
    g_running = false;
}

}  // namespace

bool StartIpcPipe(std::string (*handler)(const std::string&)) {
    if (g_th.joinable()) return true;
    g_handler = handler;
    g_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_stop) return false;
    g_running = true;
    g_th = std::thread(PipeThread);
    return true;
}

void StopIpcPipe() {
    if (!g_th.joinable()) return;
    SetEvent(g_stop);
    // The pipe thread may be inside SendMessageTimeout to our window (a command in flight). Keep handling
    // sent messages while waiting, so stopping never stalls on it (the handler answers "ERR shutting down").
    HANDLE th = g_th.native_handle();
    while (MsgWaitForMultipleObjects(1, &th, FALSE, INFINITE, QS_SENDMESSAGE) == WAIT_OBJECT_0 + 1) {
        MSG m;
        PeekMessageW(&m, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);   // dispatches pending sent messages
    }
    g_th.join();
    CloseHandle(g_stop);
    g_stop = nullptr;
    Log("IPC pipe: stopped");
}

bool IpcPipeRunning() { return g_running; }
