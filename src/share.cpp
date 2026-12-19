// Share Full Quality (Link): uploads one clip, only when you press the button, and returns a direct .mp4 link
// that Discord embeds and plays (no 20 MB limit). This file holds the only network code in Buffer.exe.
//
//   litterbox  https://litterbox.catbox.moe  temporary (72 hours), up to 1 GB, anonymous
//   catbox     https://catbox.moe            up to 200 MB, anonymous, removed after 2 years without a view (bigger clips go to Litterbox)
//   webhook    your own Discord webhook      posted to your channel; the server's upload limit applies
//
// WinHTTP (part of Windows), one background thread per upload, the file streamed in 256 KB chunks so a
// 1 GB clip never sits in memory. Progress and the result are posted back to the window that asked.
#include "replay.h"
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")

namespace {

constexpr uint64_t kLitterboxMax = 1000ull * 1024 * 1024;   // 1 GB
constexpr uint64_t kCatboxMax = 200ull * 1024 * 1024;       // 200 MB
const wchar_t kLitterboxUrl[] = L"https://litterbox.catbox.moe/resources/internals/api.php";
const wchar_t kCatboxUrl[] = L"https://catbox.moe/user/api.php";

std::string U8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
std::wstring W(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}
std::string TrimWs(std::string s) {
    while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back();
    size_t i = 0;
    while (i < s.size() && isspace((unsigned char)s[i])) i++;
    return s.substr(i);
}
bool LooksLikeHttpsUrl(const std::string& s) {
    if (s.rfind("https://", 0) != 0 || s.size() > 2048) return false;
    for (unsigned char c : s) if (c <= ' ' || c == '"' || c == '<' || c == '>') return false;
    return true;
}
bool IsDiscordWebhook(const std::wstring& u) {
    for (const wchar_t* p : { L"https://discord.com/api/webhooks/", L"https://discordapp.com/api/webhooks/",
                              L"https://ptb.discord.com/api/webhooks/", L"https://canary.discord.com/api/webhooks/" })
        if (u.rfind(p, 0) == 0) return true;
    return false;
}
// "url" of the first attachment in Discord's message JSON.
std::string AttachmentUrl(const std::string& json) {
    size_t p = json.find("\"attachments\"");
    if (p == std::string::npos) return {};
    p = json.find("\"url\"", p);
    if (p == std::string::npos) return {};
    p = json.find('"', json.find(':', p) + 1);
    if (p == std::string::npos) return {};
    std::string r;
    for (size_t i = p + 1; i < json.size() && json[i] != '"'; i++) {
        if (json[i] == '\\' && i + 1 < json.size()) { i++; if (json[i] == '/') { r += '/'; continue; } if (json[i] == 'u') { r += '&'; i += 4; continue; } }
        r += json[i];
    }
    return r;
}

// Plain words for a refused upload. Hosts often answer with a whole HTML error page: never show that.
std::wstring HttpFailure(const std::wstring& target, DWORD status, const std::string& body) {
    const std::wstring host = target == L"webhook" ? L"Discord" : target == L"catbox" ? L"Catbox" : L"Litterbox";
    const std::wstring code = L" (HTTP " + std::to_wstring(status) + L")";
    if (status >= 500) return host + L" had a server error" + code + L", try again later";
    if (status == 429) return host + L" is getting too many uploads" + code + L", try again later";
    if (status == 403) return host + L" blocked the upload" + code;
    std::string why = TrimWs(body.substr(0, 120));
    if (!why.empty() && why[0] == '<') why.clear();
    for (auto& c : why) if (c == '\r' || c == '\n') c = ' ';
    return L"upload failed" + code + (why.empty() ? L"" : L": " + W(why));
}

struct Upload {
    std::wstring file, target, webhook;
    HWND notify;
    UINT msg;
    std::shared_ptr<std::atomic<bool>> cancel;
};

void Post(const Upload& u, ShareResult* r) {
    if (!PostMessageW(u.notify, u.msg, 1, (LPARAM)r)) delete r;   // the window is gone
}

// One multipart/form-data POST. Returns false with err set; on success status + body (up to 64 KB).
bool PostMultipart(const Upload& u, const std::wstring& url, const std::vector<std::pair<std::string, std::string>>& fields,
                   const char* fileField, HANDLE file, uint64_t fileSize, DWORD& status, std::string& body, std::wstring& err) {
    URL_COMPONENTS uc{ sizeof uc };
    wchar_t host[256], path[2048];
    uc.lpszHostName = host; uc.dwHostNameLength = (DWORD)std::size(host);
    uc.lpszUrlPath = path; uc.dwUrlPathLength = (DWORD)std::size(path);
    wchar_t extra[1024];
    uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = (DWORD)std::size(extra);
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS) { err = L"invalid upload address"; return false; }
    const std::wstring object = std::wstring(path) + extra;

    std::string name = U8(u.file.substr(u.file.find_last_of(L'\\') + 1));
    for (auto& c : name) if (c == '"' || c == '\r' || c == '\n') c = '_';
    char bnd[64];
    sprintf_s(bnd, "----BufferUpload%08X%08X", GetTickCount(), (unsigned)GetCurrentThreadId());
    const std::string boundary = bnd;
    std::string head;
    for (auto& f : fields) head += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + f.first + "\"\r\n\r\n" + f.second + "\r\n";
    head += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + fileField + "\"; filename=\"" + name +
            "\"\r\nContent-Type: video/mp4\r\n\r\n";
    const std::string tail = "\r\n--" + boundary + "--\r\n";
    const uint64_t total = head.size() + fileSize + tail.size();
    if (total > 0xFFFFFFFFull) { err = L"file too large"; return false; }

    HINTERNET ses = WinHttpOpen(L"Buffer/1.0 (clip share)", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) ses = WinHttpOpen(L"Buffer/1.0 (clip share)", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) { err = L"networking unavailable"; return false; }
    DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | 0x00002000 /*TLS 1.3*/;
    if (!WinHttpSetOption(ses, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof protocols)) {
        protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        WinHttpSetOption(ses, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof protocols);
    }
    WinHttpSetTimeouts(ses, 15000, 20000, 120000, 180000);
    HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
    HINTERNET req = con ? WinHttpOpenRequest(con, L"POST", object.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;
    bool ok = req != nullptr;
    if (!ok) err = L"could not reach " + std::wstring(host);
    const std::wstring ctype = L"Content-Type: multipart/form-data; boundary=" + W(boundary);
    if (ok && !WinHttpSendRequest(req, ctype.c_str(), (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, (DWORD)total, 0)) {
        ok = false;
        err = L"could not connect to " + std::wstring(host) + L" (error " + std::to_wstring(GetLastError()) + L")";
    }
    auto write = [&](const void* p, DWORD n) {
        DWORD done = 0;
        return WinHttpWriteData(req, p, n, &done) && done == n;
    };
    if (ok && !write(head.data(), (DWORD)head.size())) { ok = false; err = L"upload interrupted"; }
    std::vector<char> buf(256 * 1024);
    uint64_t sent = 0;
    int lastPct = -1;
    while (ok && sent < fileSize) {
        if (*u.cancel) { ok = false; err = L"cancelled"; break; }
        DWORD n = 0;
        if (!ReadFile(file, buf.data(), (DWORD)std::min<uint64_t>(buf.size(), fileSize - sent), &n, nullptr) || !n) { ok = false; err = L"could not read the clip"; break; }
        if (!write(buf.data(), n)) { ok = false; err = L"upload interrupted (connection lost)"; break; }
        sent += n;
        const int pct = (int)(sent * 100 / std::max<uint64_t>(fileSize, 1));
        if (pct != lastPct) { lastPct = pct; PostMessageW(u.notify, u.msg, 0, std::min(pct, 99)); }
    }
    if (ok && !write(tail.data(), (DWORD)tail.size())) { ok = false; err = L"upload interrupted"; }
    if (ok && !WinHttpReceiveResponse(req, nullptr)) { ok = false; err = L"no answer from " + std::wstring(host) + L" (error " + std::to_wstring(GetLastError()) + L")"; }
    if (ok) {
        DWORD sz = sizeof status;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
        char rb[8192];
        DWORD n = 0;
        while (WinHttpReadData(req, rb, sizeof rb, &n) && n) if (body.size() < 65536) body.append(rb, n);
    }
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return ok;
}

void Run(Upload u) {
    MakeBackgroundThread(L"RB share upload");
    auto* r = new ShareResult;
    r->target = u.target;
    HANDLE f = CreateFileW(u.file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    LARGE_INTEGER size{};
    if (f == INVALID_HANDLE_VALUE || !GetFileSizeEx(f, &size)) {
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        r->error = L"the clip can't be opened";
        Post(u, r);
        return;
    }
    const uint64_t bytes = (uint64_t)size.QuadPart;
    std::wstring target = u.target;
    if (target == L"catbox" && bytes > kCatboxMax) {   // Catbox keeps files up to 200 MB: use the 72-hour host instead
        target = L"litterbox";
        r->fellBack = true;
    }
    DWORD status = 0;
    std::string body;
    std::wstring err;
    bool ok = false;
    if (target == L"webhook") {
        if (!IsDiscordWebhook(u.webhook)) err = L"no Discord webhook saved (Settings > Sharing)";
        else {
            std::wstring url = u.webhook;
            url += url.find(L'?') == std::wstring::npos ? L"?wait=true" : L"&wait=true";
            ok = PostMultipart(u, url, {}, "files[0]", f, bytes, status, body, err);
        }
    } else if (bytes > kLitterboxMax) {
        err = L"the clip is over 1 GB: trim it first";
    } else if (target == L"catbox") {
        ok = PostMultipart(u, kCatboxUrl, { { "reqtype", "fileupload" } }, "fileToUpload", f, bytes, status, body, err);
    } else {
        ok = PostMultipart(u, kLitterboxUrl, { { "reqtype", "fileupload" }, { "time", "72h" } }, "fileToUpload", f, bytes, status, body, err);
    }
    CloseHandle(f);
    r->target = target;
    if (ok) {
        std::string link = target == L"webhook" ? AttachmentUrl(body) : TrimWs(body);
        if (status == 200 && LooksLikeHttpsUrl(link)) { r->ok = true; r->url = W(link); }
        else if (status == 413) r->error = target == L"webhook" ? L"too big for this Discord server's upload limit" : L"the host refused the size";
        else if (status == 401 || status == 404) r->error = target == L"webhook" ? L"the webhook was deleted or is wrong (Settings > Sharing)" : L"upload refused (HTTP " + std::to_wstring(status) + L")";
        else r->error = HttpFailure(target, status, body);
    } else {
        r->error = err;
    }
    Log("Share (%s, %.1f MB): %s", Narrow(target).c_str(), bytes / 1048576.0, r->ok ? "link copied" : Narrow(r->error).c_str());
    Post(u, r);
}

}  // namespace

std::wstring ShareTargetLabel(const std::wstring& target) {
    if (target == L"catbox") return L"Long-term link (Catbox, up to 200 MB)";
    if (target == L"webhook") return L"My Discord webhook";
    return L"Temporary link (72 hours, up to 1 GB)";
}

bool StartShareUpload(const std::wstring& file, const std::wstring& target, const std::wstring& webhookUrl,
                      HWND notify, UINT msg, std::shared_ptr<std::atomic<bool>> cancel) {
    try {
        std::thread(Run, Upload{ file, target, webhookUrl, notify, msg, std::move(cancel) }).detach();
        return true;
    } catch (...) {
        return false;
    }
}
