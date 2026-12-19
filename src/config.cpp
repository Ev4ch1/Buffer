// Minimal flat-JSON config reader/writer (no external deps).
#include "replay.h"
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <map>
#include <algorithm>

namespace {

struct JVal { enum T { Str, Num, Bool, Null } t = Null; std::string s; double n = 0; bool b = false; };

struct Parser {
    const std::string& src; size_t i = 0; std::string err;
    explicit Parser(const std::string& s) : src(s) {}
    void ws() {
        for (;;) {
            while (i < src.size() && isspace((unsigned char)src[i])) i++;
            // tolerate // comments
            if (i + 1 < src.size() && src[i] == '/' && src[i + 1] == '/') { while (i < src.size() && src[i] != '\n') i++; continue; }
            break;
        }
    }
    bool str(std::string& out) {
        if (i >= src.size() || src[i] != '"') { err = "expected string"; return false; }
        i++;
        while (i < src.size() && src[i] != '"') {
            char c = src[i++];
            if (c == '\\' && i < src.size()) {
                char e = src[i++];
                switch (e) {
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case '/': out += '/'; break;
                    case 'n': out += '\n'; break;
                    case 't': out += '\t'; break;
                    case 'u': {
                        if (i + 4 > src.size()) { err = "bad \\u"; return false; }
                        unsigned cp = strtoul(src.substr(i, 4).c_str(), nullptr, 16); i += 4;
                        if (cp < 0x80) out += (char)cp;
                        else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3F)); }
                        else { out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
                        break;
                    }
                    default: out += '\\'; out += e; break;  // lenient: keep "C:\Users" style paths
                }
            } else out += c;
        }
        if (i >= src.size()) { err = "unterminated string"; return false; }
        i++;
        return true;
    }
    bool value(JVal& v) {
        ws();
        if (i >= src.size()) { err = "unexpected end"; return false; }
        char c = src[i];
        if (c == '"') { v.t = JVal::Str; return str(v.s); }
        if (src.compare(i, 4, "true") == 0) { v.t = JVal::Bool; v.b = true; i += 4; return true; }
        if (src.compare(i, 5, "false") == 0) { v.t = JVal::Bool; v.b = false; i += 5; return true; }
        if (src.compare(i, 4, "null") == 0) { v.t = JVal::Null; i += 4; return true; }
        char* end = nullptr;
        v.n = strtod(src.c_str() + i, &end);
        if (end == src.c_str() + i) { err = "bad value"; return false; }
        v.t = JVal::Num;
        i = end - src.c_str();
        return true;
    }
    bool object(std::map<std::string, JVal>& out) {
        ws();
        if (i >= src.size() || src[i] != '{') { err = "expected {"; return false; }
        i++;
        ws();
        if (i < src.size() && src[i] == '}') { i++; return true; }
        for (;;) {
            ws();
            std::string k;
            if (!str(k)) return false;
            ws();
            if (i >= src.size() || src[i] != ':') { err = "expected :"; return false; }
            i++;
            JVal v;
            if (!value(v)) return false;
            out[k] = v;
            ws();
            if (i < src.size() && src[i] == ',') { i++; ws(); if (i < src.size() && src[i] == '}') { i++; return true; } continue; }
            if (i < src.size() && src[i] == '}') { i++; return true; }
            err = "expected , or }";
            return false;
        }
    }
};

std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::string JsonEscape(const std::string& s) {
    std::string o;
    for (char c : s) { if (c == '"' || c == '\\') o += '\\'; o += c; }
    return o;
}

}  // namespace

const wchar_t* const kCornerNames[4] = { L"top-left", L"top-right", L"bottom-left", L"bottom-right" };

uint32_t AccentRGB(const Config& c) {
    const wchar_t* s = c.accent_color.c_str();
    while (*s == L' ' || *s == L'#') s++;
    wchar_t* end = nullptr;
    unsigned long v = wcstoul(s, &end, 16);
    size_t n = end - s;
    if (n == 3) v = ((v & 0xF00) * 0x1100) | ((v & 0x0F0) * 0x110) | ((v & 0x00F) * 0x11);  // #RGB
    else if (n != 6) v = 0x38BDF8;
    return (uint32_t)v & 0xFFFFFF;
}

int CornerIndex(const std::wstring& corner) {
    for (int i = 0; i < 4; i++) if (_wcsicmp(corner.c_str(), kCornerNames[i]) == 0) return i;
    return 3;
}

bool SaveConfig(const std::wstring& path, const Config& c) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") || !f) return false;
    fprintf(f,
        "{\n"
        "  \"output_height\": %d,\n"
        "  \"fps\": %d,\n"
        "  \"video_bitrate_kbps\": %d,\n"
        "  \"buffer_seconds\": %d,\n"
        "  \"hotkey\": \"%s\",\n"
        "  \"monitor\": %d,\n"
        "  \"capture_system_audio\": %s,\n"
        "  \"capture_microphone\": %s,\n"
        "  \"system_volume\": %.2f,\n"
        "  \"mic_volume\": %.2f,\n"
        "  \"audio_bitrate_kbps\": %d,\n"
        "  \"output_folder\": \"%s\",\n"
        "  \"beep\": %s,\n"
        "  \"open_after_save\": %s,\n"
        "  \"show_console\": %s,\n"
        "  \"webcam_enabled\": %s,\n"
        "  \"webcam_corner\": \"%s\",\n"
        "  \"webcam_scale\": %.2f,\n"
        "  \"webcam_border_width\": %d,\n"
        "  \"webcam_rounded\": %s,\n"
        "  \"accent_color\": \"#%06X\",\n"
        "  \"dark_mode\": %s,\n"
        "  \"theme\": \"%s\",\n"
        "  \"only_record_games\": %s,\n"
        "  \"save_overlay\": %s,\n"
        "  \"custom_icon\": \"%s\",\n"
        "  \"on_clip_saved_cmd\": \"%s\",\n"
        "  \"enable_ipc_pipe\": %s,\n"
        "  \"record_hotkey\": \"%s\",\n"
        "  \"run_ai_on_normal_recording\": %s,\n"
        "  \"short_clip_seconds\": %d,\n"
        "  \"short_clip_hotkey\": \"%s\",\n"
        "  \"clip3_seconds\": %d,\n"
        "  \"clip3_hotkey\": \"%s\",\n"
        "  \"separate_audio_tracks\": %s,\n"
        "  \"ai_enabled\": %s,\n"
        "  \"ai_provider\": \"%s\",\n"
        "  \"ai_preset\": \"%s\",\n"
        "  \"ai_custom_prompt\": \"%s\",\n"
        "  \"ai_model\": \"%s\",\n"
        "  \"ai_key_dpapi\": \"%s\",\n"
        "  \"ai_generate_upload_pack\": %s,\n"
        "  \"ai_chapters_on_recording\": %s,\n"
        "  \"share_target\": \"%s\",\n"
        "  \"share_consent\": %s,\n"
        "  \"share_webhook_dpapi\": \"%s\",\n"
        "  \"mic_device\": \"%s\",\n"
        "  \"output_device\": \"%s\",\n"
        "  \"mono_mic\": %s,\n"
        "  \"bookmark_hotkey\": \"%s\",\n"
        "  \"stop_recording_on_game_exit\": %s,\n"
        "  \"organize_by_game\": %s\n"
        "}\n",
        c.output_height, c.fps, c.video_bitrate_kbps, c.buffer_seconds, JsonEscape(Narrow(c.hotkey)).c_str(),
        c.monitor, c.capture_system_audio ? "true" : "false", c.capture_microphone ? "true" : "false",
        c.system_volume, c.mic_volume, c.audio_bitrate_kbps, JsonEscape(Narrow(c.output_folder)).c_str(),
        c.beep ? "true" : "false", c.open_after_save ? "true" : "false", c.show_console ? "true" : "false",
        c.webcam_enabled ? "true" : "false", Narrow(kCornerNames[CornerIndex(c.webcam_corner)]).c_str(), c.webcam_scale,
        c.webcam_border_width, c.webcam_rounded ? "true" : "false", AccentRGB(c),
        c.dark_mode ? "true" : "false", Narrow(c.theme).c_str(), c.only_record_games ? "true" : "false", c.save_overlay ? "true" : "false",
        JsonEscape(Narrow(c.custom_icon)).c_str(), JsonEscape(Narrow(c.on_clip_saved_cmd)).c_str(),
        c.enable_ipc_pipe ? "true" : "false", JsonEscape(Narrow(c.record_hotkey)).c_str(),
        c.run_ai_on_normal_recording ? "true" : "false", c.short_clip_seconds, JsonEscape(Narrow(c.short_clip_hotkey)).c_str(),
        c.clip3_seconds, JsonEscape(Narrow(c.clip3_hotkey)).c_str(),
        c.separate_audio_tracks ? "true" : "false", c.ai_enabled ? "true" : "false",
        JsonEscape(Narrow(c.ai_provider)).c_str(), JsonEscape(Narrow(c.ai_preset)).c_str(), JsonEscape(Narrow(c.ai_custom_prompt)).c_str(),
        JsonEscape(Narrow(c.ai_model)).c_str(), JsonEscape(Narrow(c.ai_key_dpapi)).c_str(),
        c.ai_generate_upload_pack ? "true" : "false", c.ai_chapters_on_recording ? "true" : "false",
        JsonEscape(Narrow(c.share_target)).c_str(), c.share_consent ? "true" : "false", JsonEscape(Narrow(c.share_webhook_dpapi)).c_str(),
        JsonEscape(Narrow(c.mic_device)).c_str(), JsonEscape(Narrow(c.output_device)).c_str(), c.mono_mic ? "true" : "false",
        JsonEscape(Narrow(c.bookmark_hotkey)).c_str(), c.stop_recording_on_game_exit ? "true" : "false", c.organize_by_game ? "true" : "false");
    bool ok = ferror(f) == 0;
    fclose(f);
    return ok;
}

// ---------------------------------------------------------------- hotkeys
namespace {
struct KeyName { UINT vk; const wchar_t* name; };
// Every key of a full-size (100 %) keyboard plus media / browser / launch keys. The first name per key is what
// Buffer writes; config.json may use any listed spelling. Punctuation keys are named by their US-layout
// character ('+' is the separator, so the =/+ key is "=" and the numpad's is "NumAdd").
const KeyName kKeys[] = {
    // editing / navigation cluster
    { VK_SNAPSHOT, L"PrintScreen" }, { VK_SCROLL, L"ScrollLock" }, { VK_PAUSE, L"Pause" }, { VK_CANCEL, L"Break" },
    { VK_INSERT, L"Insert" }, { VK_HOME, L"Home" }, { VK_PRIOR, L"PageUp" }, { VK_DELETE, L"Delete" },
    { VK_END, L"End" }, { VK_NEXT, L"PageDown" },
    { VK_UP, L"Up" }, { VK_DOWN, L"Down" }, { VK_LEFT, L"Left" }, { VK_RIGHT, L"Right" },
    // main block
    { VK_SPACE, L"Space" }, { VK_RETURN, L"Enter" }, { VK_TAB, L"Tab" }, { VK_BACK, L"Backspace" },
    { VK_ESCAPE, L"Esc" }, { VK_CAPITAL, L"CapsLock" }, { VK_APPS, L"Menu" },
    { VK_OEM_3, L"`" }, { VK_OEM_MINUS, L"-" }, { VK_OEM_PLUS, L"=" }, { VK_OEM_4, L"[" }, { VK_OEM_6, L"]" },
    { VK_OEM_5, L"\\" }, { VK_OEM_1, L";" }, { VK_OEM_7, L"'" }, { VK_OEM_COMMA, L"," }, { VK_OEM_PERIOD, L"." },
    { VK_OEM_2, L"/" }, { VK_OEM_102, L"OEM102" }, { VK_OEM_8, L"OEM8" },
    // numpad (digits are Num0..Num9, below)
    { VK_NUMLOCK, L"NumLock" }, { VK_DIVIDE, L"NumDiv" }, { VK_MULTIPLY, L"NumMul" }, { VK_SUBTRACT, L"NumSub" },
    { VK_ADD, L"NumAdd" }, { VK_DECIMAL, L"NumDec" }, { VK_SEPARATOR, L"NumSep" }, { VK_CLEAR, L"Clear" },
    // media, browser and launch keys
    { VK_MEDIA_PLAY_PAUSE, L"PlayPause" }, { VK_MEDIA_STOP, L"MediaStop" }, { VK_MEDIA_NEXT_TRACK, L"NextTrack" },
    { VK_MEDIA_PREV_TRACK, L"PrevTrack" }, { VK_VOLUME_UP, L"VolUp" }, { VK_VOLUME_DOWN, L"VolDown" },
    { VK_VOLUME_MUTE, L"Mute" }, { VK_BROWSER_BACK, L"BrowserBack" }, { VK_BROWSER_FORWARD, L"BrowserForward" },
    { VK_BROWSER_REFRESH, L"BrowserRefresh" }, { VK_BROWSER_STOP, L"BrowserStop" }, { VK_BROWSER_SEARCH, L"BrowserSearch" },
    { VK_BROWSER_FAVORITES, L"BrowserFavorites" }, { VK_BROWSER_HOME, L"BrowserHome" }, { VK_LAUNCH_MAIL, L"Mail" },
    { VK_LAUNCH_MEDIA_SELECT, L"MediaSelect" }, { VK_LAUNCH_APP1, L"App1" }, { VK_LAUNCH_APP2, L"App2" },
    { VK_SLEEP, L"Sleep" }, { VK_HELP, L"Help" }, { VK_SELECT, L"Select" }, { VK_PRINT, L"Print" }, { VK_EXECUTE, L"Execute" },
    // other accepted spellings (never written)
    { VK_SNAPSHOT, L"PrtSc" }, { VK_SNAPSHOT, L"PrintScr" }, { VK_SCROLL, L"ScrLk" }, { VK_INSERT, L"Ins" },
    { VK_DELETE, L"Del" }, { VK_PRIOR, L"PgUp" }, { VK_NEXT, L"PgDn" }, { VK_RETURN, L"Return" }, { VK_ESCAPE, L"Escape" },
    { VK_BACK, L"Back" }, { VK_APPS, L"Apps" }, { VK_APPS, L"ContextMenu" }, { VK_UP, L"ArrowUp" }, { VK_DOWN, L"ArrowDown" },
    { VK_LEFT, L"ArrowLeft" }, { VK_RIGHT, L"ArrowRight" }, { VK_OEM_3, L"Backtick" }, { VK_OEM_3, L"Grave" },
    { VK_OEM_MINUS, L"Minus" }, { VK_OEM_PLUS, L"Equals" }, { VK_OEM_PLUS, L"Plus" }, { VK_OEM_4, L"LeftBracket" },
    { VK_OEM_6, L"RightBracket" }, { VK_OEM_5, L"Backslash" }, { VK_OEM_1, L"Semicolon" }, { VK_OEM_7, L"Quote" },
    { VK_OEM_7, L"Apostrophe" }, { VK_OEM_COMMA, L"Comma" }, { VK_OEM_PERIOD, L"Period" }, { VK_OEM_2, L"Slash" },
    { VK_DIVIDE, L"NumpadDivide" }, { VK_MULTIPLY, L"NumpadMultiply" }, { VK_SUBTRACT, L"NumpadSubtract" },
    { VK_ADD, L"NumpadAdd" }, { VK_DECIMAL, L"NumpadDecimal" }, { VK_SEPARATOR, L"NumpadSeparator" },
    { VK_MEDIA_PLAY_PAUSE, L"MediaPlayPause" }, { VK_MEDIA_NEXT_TRACK, L"MediaNext" }, { VK_MEDIA_PREV_TRACK, L"MediaPrev" },
    { VK_VOLUME_UP, L"VolumeUp" }, { VK_VOLUME_DOWN, L"VolumeDown" }, { VK_VOLUME_MUTE, L"VolumeMute" },
};
}

bool ParseHotkey(const std::wstring& spec, UINT& mods, UINT& vk) {
    mods = 0; vk = 0;
    size_t start = 0;
    for (;;) {
        size_t end = spec.find(L'+', start);
        if (end == std::wstring::npos) end = spec.size();
        std::wstring tok = spec.substr(start, end - start);
        while (!tok.empty() && iswspace(tok.front())) tok.erase(0, 1);
        while (!tok.empty() && iswspace(tok.back())) tok.pop_back();
        if (!tok.empty()) {
            std::wstring up = tok;
            for (auto& ch : up) ch = (wchar_t)towupper(ch);
            bool known = true;
            if (up == L"ALT") mods |= MOD_ALT;
            else if (up == L"CTRL" || up == L"CONTROL") mods |= MOD_CONTROL;
            else if (up == L"SHIFT") mods |= MOD_SHIFT;
            else if (up == L"WIN" || up == L"WINDOWS" || up == L"META") mods |= MOD_WIN;
            else if (up[0] == L'F' && up.size() > 1 && iswdigit(up[1])) { int n = _wtoi(up.c_str() + 1); if (n >= 1 && n <= 24) vk = VK_F1 + n - 1; else known = false; }
            else if (up.size() == 1 && ((up[0] >= L'A' && up[0] <= L'Z') || (up[0] >= L'0' && up[0] <= L'9'))) vk = up[0];
            else if (up.size() == 7 && up.compare(0, 6, L"NUMPAD") == 0 && iswdigit(up[6])) vk = VK_NUMPAD0 + (up[6] - L'0');
            else if (up.size() == 4 && up.compare(0, 3, L"NUM") == 0 && iswdigit(up[3])) vk = VK_NUMPAD0 + (up[3] - L'0');
            else {
                known = false;
                for (auto& k : kKeys) if (_wcsicmp(k.name, tok.c_str()) == 0) { vk = k.vk; known = true; break; }
            }
            if (!known) return false;
        }
        if (end >= spec.size()) break;
        start = end + 1;
    }
    return vk != 0;
}

std::wstring HotkeyToString(UINT mods, UINT vk) {
    std::wstring key;
    if (vk >= VK_F1 && vk <= VK_F24) key = L"F" + std::to_wstring(vk - VK_F1 + 1);
    else if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) key = std::wstring(1, (wchar_t)vk);
    else if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) key = L"Num" + std::to_wstring(vk - VK_NUMPAD0);
    else for (auto& k : kKeys) if (k.vk == vk) { key = k.name; break; }   // first = canonical spelling
    if (key.empty()) return {};
    std::wstring s;
    if (mods & MOD_CONTROL) s += L"Ctrl+";
    if (mods & MOD_ALT) s += L"Alt+";
    if (mods & MOD_SHIFT) s += L"Shift+";
    if (mods & MOD_WIN) s += L"Win+";
    return s + key;
}

bool LoadConfig(const std::wstring& path, Config& cfg, std::string& err) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") || !f) {
        SaveConfig(path, cfg);
        return true;
    }
    std::string text;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
    fclose(f);
    if (text.size() >= 3 && (unsigned char)text[0] == 0xEF) text.erase(0, 3);  // UTF-8 BOM

    std::map<std::string, JVal> m;
    Parser p(text);
    if (!p.object(m)) {
        char where[64];
        snprintf(where, sizeof where, " at byte %zu", p.i);
        err = p.err + where;
        return false;
    }
    auto num = [&](const char* k, int& dst) { auto it = m.find(k); if (it != m.end() && it->second.t == JVal::Num) dst = (int)it->second.n; };
    auto dbl = [&](const char* k, double& dst) { auto it = m.find(k); if (it != m.end() && it->second.t == JVal::Num) dst = it->second.n; };
    auto bl = [&](const char* k, bool& dst) { auto it = m.find(k); if (it != m.end() && it->second.t == JVal::Bool) dst = it->second.b; };
    auto st = [&](const char* k, std::wstring& dst) { auto it = m.find(k); if (it != m.end() && it->second.t == JVal::Str) dst = Widen(it->second.s); };

    num("output_height", cfg.output_height);
    num("fps", cfg.fps);
    num("video_bitrate_kbps", cfg.video_bitrate_kbps);
    num("buffer_seconds", cfg.buffer_seconds);
    st("hotkey", cfg.hotkey);
    num("monitor", cfg.monitor);
    bl("capture_system_audio", cfg.capture_system_audio);
    bl("capture_microphone", cfg.capture_microphone);
    dbl("system_volume", cfg.system_volume);
    dbl("mic_volume", cfg.mic_volume);
    num("audio_bitrate_kbps", cfg.audio_bitrate_kbps);
    st("output_folder", cfg.output_folder);
    bl("beep", cfg.beep);
    bl("open_after_save", cfg.open_after_save);
    bl("show_console", cfg.show_console);
    bl("webcam_enabled", cfg.webcam_enabled);
    st("webcam_corner", cfg.webcam_corner);
    dbl("webcam_scale", cfg.webcam_scale);
    num("webcam_border_width", cfg.webcam_border_width);
    bl("webcam_rounded", cfg.webcam_rounded);
    st("accent_color", cfg.accent_color);
    bl("dark_mode", cfg.dark_mode);
    {   // theme: "dark" | "light" | "mono"; older files only have dark_mode
        const bool had = m.count("theme") != 0;
        st("theme", cfg.theme);
        for (auto& ch : cfg.theme) ch = (wchar_t)towlower(ch);
        if (!had) cfg.theme = cfg.dark_mode ? L"dark" : L"light";
        if (cfg.theme != L"light" && cfg.theme != L"mono") cfg.theme = L"dark";
        cfg.dark_mode = cfg.theme != L"light";
    }
    bl("only_record_games", cfg.only_record_games);
    bl("save_overlay", cfg.save_overlay);
    st("custom_icon", cfg.custom_icon);
    st("on_clip_saved_cmd", cfg.on_clip_saved_cmd);
    bl("enable_ipc_pipe", cfg.enable_ipc_pipe);
    st("record_hotkey", cfg.record_hotkey);
    bl("run_ai_on_normal_recording", cfg.run_ai_on_normal_recording);
    num("short_clip_seconds", cfg.short_clip_seconds);
    st("short_clip_hotkey", cfg.short_clip_hotkey);
    num("clip3_seconds", cfg.clip3_seconds);
    st("clip3_hotkey", cfg.clip3_hotkey);
    bl("separate_audio_tracks", cfg.separate_audio_tracks);
    bl("ai_enabled", cfg.ai_enabled);
    st("ai_provider", cfg.ai_provider);
    st("ai_game_mode", cfg.ai_preset);   // the earlier name of ai_preset
    st("ai_preset", cfg.ai_preset);
    st("ai_custom_prompt", cfg.ai_custom_prompt);
    st("ai_model", cfg.ai_model);
    st("ai_key_dpapi", cfg.ai_key_dpapi);
    bl("ai_generate_upload_pack", cfg.ai_generate_upload_pack);
    bl("ai_chapters_on_recording", cfg.ai_chapters_on_recording);
    st("share_target", cfg.share_target);
    bl("share_consent", cfg.share_consent);
    st("share_webhook_dpapi", cfg.share_webhook_dpapi);
    st("mic_device", cfg.mic_device);
    st("output_device", cfg.output_device);
    bl("mono_mic", cfg.mono_mic);
    st("bookmark_hotkey", cfg.bookmark_hotkey);
    bl("stop_recording_on_game_exit", cfg.stop_recording_on_game_exit);
    bl("organize_by_game", cfg.organize_by_game);
    for (auto* s : { &cfg.ai_provider, &cfg.ai_preset, &cfg.share_target }) for (auto& ch : *s) ch = (wchar_t)towlower(ch);
    if (cfg.ai_provider != L"gemini" && cfg.ai_provider != L"ollama") cfg.ai_provider = L"openrouter";
    if (cfg.ai_preset != L"youtube" && cfg.ai_preset != L"geometry_dash" && cfg.ai_preset != L"bug_report" && cfg.ai_preset != L"custom")
        cfg.ai_preset = L"general";
    if (cfg.share_target != L"catbox" && cfg.share_target != L"webhook") cfg.share_target = L"litterbox";
    cfg.short_clip_seconds = std::clamp(cfg.short_clip_seconds, 5, 600);
    cfg.clip3_seconds = std::clamp(cfg.clip3_seconds, 5, 600);
    cfg.webcam_border_width = std::clamp(cfg.webcam_border_width, 0, 20);
    cfg.webcam_corner = kCornerNames[CornerIndex(cfg.webcam_corner)];
    if (cfg.webcam_scale < 0.05) cfg.webcam_scale = 0.05;
    if (cfg.webcam_scale > 0.6) cfg.webcam_scale = 0.6;
    if (cfg.system_volume < 0) cfg.system_volume = 0;
    if (cfg.mic_volume < 0) cfg.mic_volume = 0;

    // sanity clamps
    if (cfg.fps < 10) cfg.fps = 10;
    if (cfg.fps > 240) cfg.fps = 240;
    if (cfg.buffer_seconds < 5) cfg.buffer_seconds = 5;
    if (cfg.buffer_seconds > 600) cfg.buffer_seconds = 600;
    if (cfg.video_bitrate_kbps < 500) cfg.video_bitrate_kbps = 500;
    if (cfg.video_bitrate_kbps > 100000) cfg.video_bitrate_kbps = 100000;
    if (cfg.output_height < 0) cfg.output_height = 0;
    int ab = cfg.audio_bitrate_kbps;  // MF AAC encoder accepts only 96/128/160/192
    cfg.audio_bitrate_kbps = ab <= 112 ? 96 : ab <= 144 ? 128 : ab <= 176 ? 160 : 192;
    return true;
}
