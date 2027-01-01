// Separate profile for joining copies. The game takes its user folders only from SHGetFolderPathW:
// CSIDL_APPDATA (ini files, MEMORY\CurrentGame level state) and CSIDL_PERSONAL (SaveGames). For a
// joining copy both are redirected to %LOCALAPPDATA%\BioShockCoop\profiles\<name>\{AppData,Documents},
// so it can never write to the player's real saves (which may sync to the cloud). The real saves are
// copied in at startup so the joining copy can load the same game as the host.
#include "profile.h"

#include <windows.h>
#include <shlobj.h>
#include <string>

#include "config.h"
#include "iat_hook.h"
#include "log.h"

namespace coop {
namespace {
using SHGetFolderPathW_t = HRESULT(WINAPI*)(HWND, int, HANDLE, DWORD, LPWSTR);
SHGetFolderPathW_t g_orig = nullptr;
std::wstring g_appData, g_documents;  // redirected roots (empty = not active)

std::wstring Widen(const std::string& s) {
    std::wstring w(s.size(), L'\0');
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), static_cast<int>(w.size()));
    w.resize(n > 0 ? n : 0);
    return w;
}

std::wstring SafeName(const std::string& name) {
    std::wstring w = Widen(name.empty() ? std::string("Guest") : name);
    for (auto& c : w)
        if (!(iswalnum(c) || c == L'-' || c == L'_')) c = L'_';
    return w;
}

void MakeDirs(const std::wstring& path) {
    for (size_t i = 3; i <= path.size(); ++i)
        if (i == path.size() || path[i] == L'\\') CreateDirectoryW(path.substr(0, i).c_str(), nullptr);
}

// Copies every file in src (non-recursive) to dst, overwriting; keeps timestamps (CopyFileW does).
int MirrorFiles(const std::wstring& src, const std::wstring& dst, bool overwrite) {
    MakeDirs(dst);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((src + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int n = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const std::wstring to = dst + L"\\" + fd.cFileName;
        if (overwrite) {
            // Newer wins: a save the profile wrote itself (a test host's QuickSave) is never replaced by an older
            // one of the same name from the real folder (2026-12-23: restarts went back to an old QuickSave).
            WIN32_FILE_ATTRIBUTE_DATA da{};
            if (GetFileAttributesExW(to.c_str(), GetFileExInfoStandard, &da) &&
                CompareFileTime(&da.ftLastWriteTime, &fd.ftLastWriteTime) >= 0)
                continue;
        }
        if (CopyFileW((src + L"\\" + fd.cFileName).c_str(), to.c_str(), overwrite ? FALSE : TRUE))
            ++n;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return n;
}

HRESULT WINAPI HookSHGetFolderPathW(HWND hwnd, int csidl, HANDLE token, DWORD flags, LPWSTR out) {
    const int folder = csidl & 0xFF;
    const std::wstring* root = folder == CSIDL_APPDATA ? &g_appData : folder == CSIDL_PERSONAL ? &g_documents : nullptr;
    if (root && !root->empty() && out && root->size() < MAX_PATH) {
        wcscpy_s(out, MAX_PATH, root->c_str());
        return S_OK;
    }
    return g_orig(hwnd, csidl, token, flags, out);
}
}  // namespace

void InstallProfileRedirect() {
    if (Cfg().netMode != NetMode::Join && !Cfg().separateProfile) return;
    HMODULE exe = GetModuleHandleW(nullptr);
    g_orig = reinterpret_cast<SHGetFolderPathW_t>(
        HookIat(exe, "SHELL32.dll", "SHGetFolderPathW", reinterpret_cast<void*>(&HookSHGetFolderPathW)));
    if (!g_orig) {
        Log("profile: could not hook SHGetFolderPathW; refusing to share the real profile, exiting");
        // A joining copy must never write into the real save folder.
        TerminateProcess(GetCurrentProcess(), 3);
        return;
    }
    wchar_t local[MAX_PATH], realApp[MAX_PATH], realDocs[MAX_PATH];
    if (FAILED(g_orig(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local)) ||
        FAILED(g_orig(nullptr, CSIDL_APPDATA, nullptr, 0, realApp)) ||
        FAILED(g_orig(nullptr, CSIDL_PERSONAL, nullptr, 0, realDocs))) {
        Log("profile: could not resolve user folders; exiting");
        TerminateProcess(GetCurrentProcess(), 3);
        return;
    }
    const std::wstring base = std::wstring(local) + L"\\BioShock2Coop\\profiles\\" + SafeName(Cfg().playerName);
    g_appData = base + L"\\AppData";
    g_documents = base + L"\\Documents";
    // Settings: copy once (keep the profile's own changes afterwards).
    int ini = MirrorFiles(std::wstring(realApp) + L"\\BioshockHD\\Bioshock2", g_appData + L"\\BioshockHD\\Bioshock2", false);
    // Saves: refresh from the real ones every launch, so Continue/Load see the host's latest save.
    int saves = MirrorFiles(std::wstring(realDocs) + L"\\BioshockHD\\Bioshock2\\SaveGames",
                            g_documents + L"\\BioshockHD\\Bioshock2\\SaveGames", true);
    Log("profile: separate profile at %ls (%d settings files seeded, %d saves copied)", base.c_str(), ini, saves);
    // Test copies: -coopwindow=WxH makes this profile windowed at that size (a profile the game creates
    // fresh starts in borderless fullscreen). Only this separate profile's Shared.ini is touched; it is
    // backed up once as Shared.ini.bak.
    if (const wchar_t* w = wcsstr(GetCommandLineW(), L"-coopwindow=")) {
        int cx = 0, cy = 0;
        if (swscanf_s(w + 12, L"%dx%d", &cx, &cy) == 2 && cx >= 320 && cy >= 200) {
            const std::wstring ini = g_appData + L"\\BioshockHD\\Bioshock2\\Shared.ini";
            CreateDirectoryW((g_appData + L"\\BioshockHD").c_str(), nullptr);
            CreateDirectoryW((g_appData + L"\\BioshockHD\\Bioshock2").c_str(), nullptr);
            CopyFileW(ini.c_str(), (ini + L".bak").c_str(), TRUE);  // fails harmlessly if there is no file or a backup
            WritePrivateProfileStringW(L"SharedOptions", L"WindowDisplayMode", L"0", ini.c_str());
            WritePrivateProfileStringW(L"SharedOptions", L"ViewportX", std::to_wstring(cx).c_str(), ini.c_str());
            WritePrivateProfileStringW(L"SharedOptions", L"ViewportY", std::to_wstring(cy).c_str(), ini.c_str());
            Log("profile: test window %dx%d (windowed) written to the profile's Shared.ini", cx, cy);
        }
    }
}

bool ProfileRedirectActive() { return !g_appData.empty(); }
std::wstring ProfileDocumentsDir() { return g_documents; }
}  // namespace coop
