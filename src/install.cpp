// Self-install: Buffer.exe installs itself per user, without admin rights or an installer.
//   %LOCALAPPDATA%\Buffer\Buffer.exe (+ ai_worker.py, LICENSE, config.json)
//   Start Menu\Programs\Buffer.lnk
// Uninstall removes both shortcuts (Start Menu, Startup), this exe's GPU preference and, once Buffer has
// exited, the %LOCALAPPDATA%\Buffer folder. Clips in Videos\Replays are never touched.
#include "replay.h"
#include <shlobj.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace {

std::wstring Known(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    std::wstring s;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p))) s = p;
    CoTaskMemFree(p);
    return s;
}
std::wstring DirOf(const std::wstring& path) { return path.substr(0, path.find_last_of(L'\\')); }
bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
bool SameDir(const std::wstring& a, const std::wstring& b) {
    wchar_t fa[MAX_PATH], fb[MAX_PATH];
    if (!GetFullPathNameW(a.c_str(), MAX_PATH, fa, nullptr) || !GetFullPathNameW(b.c_str(), MAX_PATH, fb, nullptr)) return false;
    std::wstring x = fa, y = fb;
    while (!x.empty() && x.back() == L'\\') x.pop_back();
    while (!y.empty() && y.back() == L'\\') y.pop_back();
    return _wcsicmp(x.c_str(), y.c_str()) == 0;
}
bool Under(const std::wstring& path, const std::wstring& root) {
    if (root.empty() || path.size() < root.size()) return false;
    return _wcsnicmp(path.c_str(), root.c_str(), root.size()) == 0 && (path.size() == root.size() || path[root.size()] == L'\\');
}
bool Writable(const std::wstring& dir) {
    const std::wstring probe = dir + L"\\.buffer_write_test";
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}
#ifdef RB_TEST_INSTANCE   // test builds: RB_INSTALL_ROOT=<dir> stands in for %LOCALAPPDATA%, Start Menu and Startup
std::wstring TestRoot() { wchar_t b[MAX_PATH]; return GetEnvironmentVariableW(L"RB_INSTALL_ROOT", b, MAX_PATH) ? b : L""; }
#else
std::wstring TestRoot() { return {}; }
#endif
std::wstring StartMenuLink() {
    if (!TestRoot().empty()) { SHCreateDirectoryExW(nullptr, (TestRoot() + L"\\Programs").c_str(), nullptr); return TestRoot() + L"\\Programs\\Buffer.lnk"; }
    const std::wstring d = Known(FOLDERID_Programs);
    return d.empty() ? d : d + L"\\Buffer.lnk";
}
std::wstring StartupDir() { return !TestRoot().empty() ? TestRoot() + L"\\Startup" : Known(FOLDERID_Startup); }

}  // namespace

std::wstring OwnExePath() {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    return exe;
}

std::wstring InstallDir() {
    const std::wstring la = !TestRoot().empty() ? TestRoot() : Known(FOLDERID_LocalAppData);
    return la.empty() ? la : la + L"\\Buffer";
}

bool RunningFromInstallDir() { return !InstallDir().empty() && SameDir(DirOf(OwnExePath()), InstallDir()); }
bool InstalledCopyExists() { return !InstallDir().empty() && Exists(InstallDir() + L"\\Buffer.exe"); }

bool ShouldOfferInstall() {
#ifdef RB_TEST_INSTANCE
    if (GetEnvironmentVariableW(L"RB_OFFER_INSTALL", nullptr, 0)) return true;   // test hook: show the banner
#endif
    if (RunningFromInstallDir()) return false;
    const std::wstring dir = DirOf(OwnExePath());
    wchar_t tmp[MAX_PATH];
    const std::wstring temp = GetTempPathW(MAX_PATH, tmp) ? std::wstring(tmp) : std::wstring();
    std::wstring t = temp;
    while (!t.empty() && t.back() == L'\\') t.pop_back();
    return Under(dir, Known(FOLDERID_Downloads)) || Under(dir, t) || Under(dir, Known(FOLDERID_Desktop)) || !Writable(dir);
}

bool MakeShortcut(const std::wstring& link, const std::wstring& target, const std::wstring& args, const std::wstring& desc) {
    ComPtr<IShellLinkW> sl;
    ComPtr<IPersistFile> pf;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl));
    if (SUCCEEDED(hr)) {
        sl->SetPath(target.c_str());
        sl->SetArguments(args.c_str());
        sl->SetWorkingDirectory(DirOf(target).c_str());
        sl->SetIconLocation(target.c_str(), 0);
        sl->SetDescription(desc.c_str());
        hr = sl.As(&pf);
    }
    if (SUCCEEDED(hr)) hr = pf->Save(link.c_str(), TRUE);
    return SUCCEEDED(hr);
}

bool InstallToPc(const std::wstring& cfgPath, std::wstring& installedExe, std::string& err) {
    const std::wstring dir = InstallDir();
    if (dir.empty()) { err = "no %LOCALAPPDATA% folder"; return false; }
    const int mk = SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    if (mk != ERROR_SUCCESS && mk != ERROR_ALREADY_EXISTS && mk != ERROR_FILE_EXISTS) { err = "could not create " + Narrow(dir); return false; }
    const std::wstring own = OwnExePath(), srcDir = DirOf(own);
    installedExe = dir + L"\\Buffer.exe";
    if (!SameDir(srcDir, dir)) {
        if (!CopyFileW(own.c_str(), installedExe.c_str(), FALSE)) {
            err = "could not copy Buffer.exe (error " + std::to_string(GetLastError()) + ")";
            return false;
        }
        for (const wchar_t* f : { L"ai_worker.py", L"LICENSE" }) {
            const std::wstring s = srcDir + L"\\" + f;
            if (Exists(s)) CopyFileW(s.c_str(), (dir + L"\\" + f).c_str(), FALSE);
        }
        // Keep your settings (and the encrypted AI key) unless the installed copy already has its own.
        const std::wstring dstCfg = dir + L"\\config.json";
        if (!cfgPath.empty() && Exists(cfgPath) && !SameDir(DirOf(cfgPath), dir) && !Exists(dstCfg)) CopyFileW(cfgPath.c_str(), dstCfg.c_str(), TRUE);
    }
    const std::wstring sm = StartMenuLink();
    const bool smOk = !sm.empty() && MakeShortcut(sm, installedExe, L"", L"Buffer - replay buffer and recorder");
    // Start with Windows was on for the portable copy: point it at the installed one.
    const std::wstring su = StartupDir();
    if (!su.empty() && Exists(su + L"\\Buffer.lnk")) MakeShortcut(su + L"\\Buffer.lnk", installedExe, L"--minimized", L"Buffer (starts in the tray)");
    const std::wstring vids = Known(FOLDERID_Videos);
    if (!vids.empty()) SHCreateDirectoryExW(nullptr, (vids + L"\\Replays").c_str(), nullptr);
    Log("Installed to %s (Start Menu shortcut %s)", Narrow(dir).c_str(), smOk ? "created" : "FAILED");
    return true;
}

std::wstring UninstallShortcuts() {
    for (const std::wstring& l : { StartMenuLink(), StartupDir() + L"\\Buffer.lnk", StartupDir() + L"\\ReplayBuffer.lnk" })
        if (!l.empty() && Exists(l)) { DeleteFileW(l.c_str()); Log("Uninstall: removed %s", Narrow(l).c_str()); }
    // the per-app GPU preference Buffer may have set for itself (hybrid laptops)
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\DirectX\\UserGpuPreferences", 0, KEY_SET_VALUE, &k) == ERROR_SUCCESS) {
        RegDeleteValueW(k, OwnExePath().c_str());
        if (!InstallDir().empty()) RegDeleteValueW(k, (InstallDir() + L"\\Buffer.exe").c_str());
        RegCloseKey(k);
    }
    return Exists(InstallDir()) ? InstallDir() : std::wstring();
}

bool ScheduleFolderRemoval(const std::wstring& dir) {
    const std::wstring want = InstallDir();
    if (dir.empty() || want.empty() || !SameDir(dir, want) || dir.size() < 10) return false;   // only ever %LOCALAPPDATA%\Buffer
    // A hidden cmd waits ~3 s (we have exited by then and released Buffer.exe and the log) and removes the folder.
    std::wstring cmd = L"cmd.exe /d /c \"ping -n 4 127.0.0.1 >nul & rmdir /s /q \"" + want + L"\"\"";
    STARTUPINFOW si{ sizeof si };
    PROCESS_INFORMATION pi{};
    const std::wstring parent = DirOf(want);   // not inside the folder it deletes
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, parent.c_str(), &si, &pi)) return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}
