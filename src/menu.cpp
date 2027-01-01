// M10: co-op menu (ImGui, drawn by the name-tag overlay). F10 opens and closes it, on the main menu and in
// game. Same approach as BioShock 1's menu.cpp, cut down to what BS2 has: Host / Join / Stop and the PvP toggle,
// over ENet (address) or Steam's relay network (SteamID, friends' games, invites; steamnet.h).
//
// Profile rule (as in BS1): a copy that JOINS someone else must run on a separate profile (profile.cpp) so
// it never writes into the player's real saves, and that is decided at launch. So Join in a copy started
// normally saves Mode=join + the address to coop.ini and asks for a restart; a copy already on a separate
// profile joins at once. Host and Stop work at runtime in any copy.
//
// While the menu is open the game gets no keyboard/mouse input (input_isolation's UI capture); ImGui gets the
// window messages, and the mouse from the game's mouse device when DirectInput holds the cursor.
#include "menu.h"

#include <windows.h>
#include <shellapi.h>
#include <imgui.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include "browser.h"
#include "combat.h"
#include "config.h"
#include "modes.h"
#include "input_isolation.h"
#include "log.h"
#include "net.h"
#include "profile.h"
#include "steamnet.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace coop {
namespace {
volatile LONG g_visible = 0;
volatile LONG g_page = 0;  // 0 co-op menu, 1 ADAM shop, 2 server list
bool g_imguiReady = false;
DWORD g_lastOsMouse = 0;
ImVec2 g_mouse(-1.f, -1.f);
char g_addr[64] = "127.0.0.1", g_name[24] = "", g_note[160] = "", g_password[64] = "";
int g_port = 27970;
bool g_filled = false;
int g_transportSel = 0;      // 0 direct IP (ENet), 1 Steam relay
char g_steamHost[32] = "";   // join over Steam: the host's SteamID as typed

enum class Action { None, Host, Join, Stop, PvpOn, PvpOff };
std::mutex g_mu;
Action g_pending = Action::None;

bool IsInputMessage(UINT m) { return (m >= WM_KEYFIRST && m <= WM_KEYLAST) || (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST); }

void SetVisible(bool on) {
    InterlockedExchange(&g_visible, on ? 1 : 0);
    SetUiInputCapture(on);
    if (on) ClipCursor(nullptr);
    Log("menu: %s", on ? "open" : "closed");
}

// Test (`!menu press <button label>`, command-file copies only): background test copies get no mouse, so a named
// button of the open menu counts as clicked once, on the overlay thread, in the same `if (Btn(...))` the click takes.
std::mutex g_pressMu;
std::string g_testPress;
bool Btn(const char* label, const ImVec2& size = ImVec2(0, 0)) {
    const bool clicked = ImGui::Button(label, size);
    std::lock_guard<std::mutex> l(g_pressMu);
    if (!g_testPress.empty() && g_testPress == label) {
        g_testPress.clear();
        Log("menu: TEST press '%s'", label);
        return true;
    }
    return clicked;
}

void Queue(Action a) {
    std::lock_guard<std::mutex> l(g_mu);
    g_pending = a;
}

const char* ModeText(const NetStatus& s) {
    if (Cfg().netMode == NetMode::Host) return "hosting";
    if (Cfg().netMode == NetMode::Join) return s.peers ? "connected" : "connecting";
    return "off";
}

// Fills the menu fields from coop.ini / the session once (render or game thread, before first use).
void DrawMenuFill() {
    g_filled = true;
    const Config& c = Cfg();
    if (!c.address.empty()) strncpy_s(g_addr, c.address.c_str(), _TRUNCATE);
    if (c.port > 0) g_port = c.port;
    const NetStatus s = GetNetStatus();
    strncpy_s(g_name, !s.name.empty() ? s.name.c_str() : c.playerName.c_str(), _TRUNCATE);
    strncpy_s(g_password, c.joinPassword.c_str(), _TRUNCATE);
    g_transportSel = c.transport == NetTransport::Steam ? 1 : 0;
    if (c.steamHost) strncpy_s(g_steamHost, steamnet::SteamIdString(c.steamHost).c_str(), _TRUNCATE);
}

void FeedMouse() {
    ImGuiIO& io = ImGui::GetIO();
    io.MouseDrawCursor = true;
    UiMouseInput mi = TakeUiMouseInput();
    if (g_mouse.x < 0.f) g_mouse = ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f);
    if (GetTickCount() - g_lastOsMouse < 500 || !mi.valid) {
        // The Windows cursor moves (ImGui's backend has it), or nothing came from the device: keep the
        // virtual cursor where ImGui's is so it never jumps back.
        if (io.MousePos.x >= 0.f) g_mouse = io.MousePos;
        return;
    }
    g_mouse.x = (std::max)(0.f, (std::min)(io.DisplaySize.x - 1.f, g_mouse.x + static_cast<float>(mi.dx)));
    g_mouse.y = (std::max)(0.f, (std::min)(io.DisplaySize.y - 1.f, g_mouse.y + static_cast<float>(mi.dy)));
    io.AddMousePosEvent(g_mouse.x, g_mouse.y);
    if (mi.buttonsKnown)
        for (int b = 0; b < 3; ++b) io.AddMouseButtonEvent(b, mi.buttons[b]);
    if (mi.wheel) io.AddMouseWheelEvent(0.f, static_cast<float>(mi.wheel) / WHEEL_DELTA);
}
}  // namespace

bool MenuVisible() { return g_visible != 0; }
void ToggleMenu() {
    InterlockedExchange(&g_page, 0);
    SetVisible(!MenuVisible());
}
int MenuPage() { return g_page; }
void SetMenuPage(int page) {
    if (page < 0) {
        if (MenuVisible()) SetVisible(false);
        InterlockedExchange(&g_page, 0);
        return;
    }
    InterlockedExchange(&g_page, page);
    if (!MenuVisible()) SetVisible(true);
}

bool MenuWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT* result) {
    // F10 toggles on release; it is a Windows "system" key, so it is always swallowed (no menu loop).
    // Only a release that follows a press seen here toggles: a stray key-up (seen once while the game set up
    // its window during a load) must not reopen the menu.
    static bool f10Down = false;
    if (wp == VK_F10 && (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYUP)) {
        if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) f10Down = true;
        else if (f10Down) {
            f10Down = false;
            ToggleMenu();
        }
        *result = 0;
        return true;
    }
    // B: the Horde ADAM shop between waves (opens and closes it).
    if (msg == WM_KEYUP && wp == 'B' && (MenuPage() == 1 || !MenuVisible()) && (ModesShopVisible() || ModesShopAvailable())) {
        ModesShopToggle();
        *result = 0;
        return true;
    }
    if (!MenuVisible()) return false;
    if (msg == WM_KEYUP && wp == VK_ESCAPE) {  // close on release: the game never sees the press
        SetVisible(false);
        *result = 0;
        return true;
    }
    if (msg == WM_MOUSEMOVE) g_lastOsMouse = GetTickCount();
    if (g_imguiReady) ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
    if (IsInputMessage(msg)) {
        const bool release = msg == WM_KEYUP || msg == WM_SYSKEYUP || msg == WM_LBUTTONUP || msg == WM_RBUTTONUP ||
                             msg == WM_MBUTTONUP;
        const bool altF4 = msg == WM_SYSKEYDOWN && wp == VK_F4;
        if (!release && !altF4) {
            *result = 0;
            return true;
        }
    }
    return false;
}

const char* RepoDisplay() {
    static std::string s;
    s = Cfg().repoUrl;
    if (s.rfind("https://", 0) == 0) s = s.substr(8);
    return s.c_str();
}

void DrawSessionBanner() {
    static bool shown = false;
    static DWORD until = 0;
    if (!shown) {
        const NetStatus ns = GetNetStatus();
        const bool session = (ns.mode == "join" && ns.peers > 0) || (ns.mode == "host" && ns.peers > 0);
        if (!session) return;
        shown = true;
        until = GetTickCount() + 12000;
        Log("menu: session started: banner '%s - %s' shown", kModName, RepoDisplay());
    }
    if (GetTickCount() > until) return;
    char text[256];
    snprintf(text, sizeof(text), "%s - %s", kModName, RepoDisplay());
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const ImVec2 ts = ImGui::CalcTextSize(text);
    const ImVec2 at(io.DisplaySize.x * 0.5f - ts.x * 0.5f, io.DisplaySize.y - 90.f);
    dl->AddRectFilled(ImVec2(at.x - 10.f, at.y - 6.f), ImVec2(at.x + ts.x + 10.f, at.y + ts.y + 6.f), IM_COL32(0, 0, 0, 150), 4.f);
    dl->AddText(at, IM_COL32(230, 230, 230, 255), text);
}

void DrawMenu() {
    g_imguiReady = true;
    ImGuiIO& io = ImGui::GetIO();
    if (!MenuVisible()) {
        io.ConfigFlags |= ImGuiConfigFlags_NoMouse;  // name tags take no input
        io.MouseDrawCursor = false;
        g_mouse = ImVec2(-1.f, -1.f);
        return;
    }
    if (!g_filled) DrawMenuFill();
    io.ConfigFlags &= ~ImGuiConfigFlags_NoMouse;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    FeedMouse();
    if (MenuPage() == 1) {
        DrawModesShop();
        return;
    }
    if (MenuPage() == 2) {
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2((std::min)(760.f, io.DisplaySize.x - 20.f), 0.f), ImGuiCond_Always);
        ImGui::Begin("Server list  (F10 / Esc to close)", nullptr,
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);
        if (Btn("< Back")) InterlockedExchange(&g_page, 0);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(180.f);
        ImGui::InputText("Join password", g_password, sizeof(g_password), ImGuiInputTextFlags_Password);
        BrowserJoin j;
        if (DrawServerListPage(&j)) {
            g_transportSel = j.steam ? 1 : 0;
            if (j.steam) strncpy_s(g_steamHost, steamnet::SteamIdString(j.steamHost).c_str(), _TRUNCATE);
            else strncpy_s(g_addr, j.address.c_str(), _TRUNCATE);
            if (j.port > 0) g_port = j.port;
            if (j.password && !g_password[0]) {
                _snprintf_s(g_note, _TRUNCATE, "That game needs a join password: type it above, then press Join again.");
            } else {
                Queue(Action::Join);
                InterlockedExchange(&g_page, 0);
            }
        }
        if (g_note[0]) ImGui::TextWrapped("%s", g_note);
        ImGui::End();
        return;
    }
    const NetStatus s = GetNetStatus();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(380.f, 0.f), ImGuiCond_Always);
    ImGui::Begin("BioShock 2 Co-op  (F10 / Esc to close)", nullptr,
                 ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings);
    ImGui::Text("Status: %s", ModeText(s));
    if (Cfg().netMode != NetMode::Off) {
        ImGui::SameLine();
        ImGui::TextDisabled("| %u other player(s)%s", static_cast<unsigned>(RemotePlayers().size()),
                            Cfg().netMode == NetMode::Join && s.pingMs ? "" : "");
        if (Cfg().netMode == NetMode::Join && s.pingMs) ImGui::TextDisabled("Ping %u ms", s.pingMs);
    }
    ImGui::Separator();
    ImGui::InputText("Name", g_name, sizeof(g_name));
    ImGui::RadioButton("Direct IP", &g_transportSel, 0);
    ImGui::SameLine();
    ImGui::RadioButton("Steam (friends, no port forwarding)", &g_transportSel, 1);
    const bool steamSel = g_transportSel == 1;
    if (steamSel) {
        const uint64_t me = steamnet::LocalSteamId();
        if (me) ImGui::TextDisabled("Your SteamID: %s", steamnet::SteamIdString(me).c_str());
        else ImGui::TextDisabled("%s", steamnet::StatusText().c_str());
    } else {
        ImGui::InputInt("Port", &g_port);
        if (g_port < 1 || g_port > 65535) g_port = 27970;
    }
    ImGui::InputText("Join password", g_password, sizeof(g_password), ImGuiInputTextFlags_Password);
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Host: joiners must give it (empty = anyone). Join: the host's password.");
    if (Btn("Host a game", ImVec2(-1, 0))) Queue(Action::Host);
    ImGui::Spacing();
    if (steamSel) {
        if (Cfg().netMode == NetMode::Host && s.transport == "steam" && ImGui::Button("Invite friends (Steam overlay)", ImVec2(-1, 0)))
            steamnet::OpenInviteOverlay();
        ImGui::InputText("Host SteamID", g_steamHost, sizeof(g_steamHost), ImGuiInputTextFlags_CharsDecimal);
        if (Btn("Join", ImVec2(-1, 0))) Queue(Action::Join);
        const std::vector<steamnet::FriendHost> friends = steamnet::FriendsHosting();
        for (size_t i = 0; i < friends.size() && i < 6; ++i) {
            ImGui::PushID(static_cast<int>(i));
            const std::string label = "Join " + friends[i].name + (friends[i].status.empty() ? "" : " (" + friends[i].status + ")");
            if (Btn(label.c_str(), ImVec2(-1, 0))) {
                strncpy_s(g_steamHost, steamnet::SteamIdString(friends[i].hostId).c_str(), _TRUNCATE);
                Queue(Action::Join);
            }
            ImGui::PopID();
        }
    } else {
        ImGui::InputText("Host address", g_addr, sizeof(g_addr));
        if (Btn("Join", ImVec2(-1, 0))) Queue(Action::Join);
    }
    if (Btn("Server list...", ImVec2(-1, 0))) InterlockedExchange(&g_page, 2);
    if (Cfg().netMode != NetMode::Off && Btn("Stop / leave", ImVec2(-1, 0))) Queue(Action::Stop);
    if (ImGui::CollapsingHeader("Server listing (when hosting)")) DrawListingOptions();
    ImGui::Separator();
    bool pvp = PvpOn();
    if (Cfg().netMode == NetMode::Join) ImGui::BeginDisabled();
    if (ImGui::Checkbox("PvP (players can hurt each other; the host decides)", &pvp))
        Queue(pvp ? Action::PvpOn : Action::PvpOff);
    if (Cfg().netMode == NetMode::Join) ImGui::EndDisabled();
    DrawModesMenuSection();
    if (g_note[0]) {
        ImGui::Separator();
        ImGui::TextWrapped("%s", g_note);
    }
    ImGui::Separator();
    ImGui::TextDisabled("%s %s - %s", kModName, kModVersion, RepoDisplay());
    ImGui::SameLine();
    // Opens the browser only on the player's own click, and only the configured https link (never network data).
    if (ImGui::SmallButton("Open page")) {
        const std::string url = Cfg().repoUrl;
        if (url.rfind("https://", 0) == 0) {
            const std::wstring w(url.begin(), url.end());
            const auto r = reinterpret_cast<intptr_t>(ShellExecuteW(nullptr, L"open", w.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
            Log("menu: project page opened on the player's click -> %d", static_cast<int>(r));
        }
    }
    ImGui::End();
}

// Game thread: runs what the menu asked for (net start/stop must happen there).
bool MenuCommand(const char* line) {
    if (strncmp(line, "menu", 4) != 0 || (line[4] && line[4] != ' ')) return false;  // the leading '!' is cut off
    const char* a = line[4] ? line + 5 : "";
    if (!strcmp(a, "open")) SetMenuPage(0);
    else if (!strcmp(a, "close")) SetMenuPage(-1);
    else if (!strncmp(a, "press ", 6) && a[6]) {
        std::lock_guard<std::mutex> l(g_pressMu);
        g_testPress.assign(a + 6, strnlen(a + 6, 64));
        Log("menu: TEST press '%s' queued (menu open %d)", g_testPress.c_str(), MenuVisible() ? 1 : 0);
    } else Log("menu: usage: !menu open | close | press <button label>");
    return true;
}
void UpdateMenu() {
    ModesMenuGameTick();
    BrowserFrame();
    uint64_t steamJoin = 0;
    if (steamnet::TakeJoinRequest(steamJoin)) {
        // "Join Game" in the Steam friends list / an accepted invite while the game runs. A normally launched copy
        // saves the join and asks for a restart (separate profile), like the Join button.
        if (!g_filled) DrawMenuFill();
        g_transportSel = 1;
        strncpy_s(g_steamHost, steamnet::SteamIdString(steamJoin).c_str(), _TRUNCATE);
        Queue(Action::Join);
        SetMenuPage(0);
    }
    Action a;
    {
        std::lock_guard<std::mutex> l(g_mu);
        a = g_pending;
        g_pending = Action::None;
    }
    if (a == Action::None) return;
    const std::string addr = g_addr, name = g_name, password = g_password;
    const bool steam = g_transportSel == 1;
    const NetTransport tr = steam ? NetTransport::Steam : NetTransport::Enet;
    uint64_t steamHost = 0;
    if (a == Action::Join && steam && !steamnet::ParseSteamId(g_steamHost, steamHost)) {
        _snprintf_s(g_note, _TRUNCATE, "Enter the host's SteamID first (17 digits, starts with 7656; shown in the host's F10 menu).");
        Log("menu: %s", g_note);
        return;
    }
    if (a == Action::Join && !steam) LogAddAddressSecret(addr);  // log privacy: the note below is logged (log.h)
    if (a == Action::Host || a == Action::Join) SetNextNetPassword(password);
    switch (a) {
    case Action::Host: {
        const bool ok = StartNetRuntimeTransport(NetMode::Host, tr, 0, "", g_port, name);
        if (steam)
            _snprintf_s(g_note, _TRUNCATE, ok ? "Hosting through Steam. Friends join from their Steam friends list (Join Game), "
                                                "your invite, or your SteamID.%s"
                                              : "Could not start hosting through Steam.%s",
                        ProfileRedirectActive() ? "" : " (Save transfer to joiners needs a separate profile.)");
        else
            _snprintf_s(g_note, _TRUNCATE, ok ? "Hosting on port %d. Others join with this PC's address.%s"
                                              : "Could not start hosting on port %d.%s",
                        g_port, ProfileRedirectActive() ? "" : " (Save transfer to joiners needs a separate profile.)");
        break;
    }
    case Action::Join:
        if (ProfileRedirectActive()) {
            const bool ok = StartNetRuntimeTransport(NetMode::Join, tr, steamHost, steam ? std::string() : addr, g_port, name);
            if (steam) _snprintf_s(g_note, _TRUNCATE, ok ? "Joining the Steam host..." : "Could not start joining the Steam host.");
            else _snprintf_s(g_note, _TRUNCATE, ok ? "Joining %s:%d..." : "Could not start joining %s:%d.", addr.c_str(), g_port);
        } else {
            // A joining copy must use its own profile, chosen at launch: save the choice for the next start.
            const std::wstring ini = ConfigPath();
            const std::wstring waddr(addr.begin(), addr.end()), wname(name.begin(), name.end());
            const std::wstring wport = std::to_wstring(g_port);
            WritePrivateProfileStringW(L"Net", L"Mode", L"join", ini.c_str());
            WritePrivateProfileStringW(L"Net", L"JoinOnce", L"1", ini.c_str());  // the next start only (config.cpp)
            WritePrivateProfileStringW(L"Net", L"Transport", steam ? L"steam" : L"enet", ini.c_str());
            if (steam) {
                const std::string id = steamnet::SteamIdString(steamHost);
                const std::wstring wid(id.begin(), id.end());
                WritePrivateProfileStringW(L"Net", L"SteamHost", wid.c_str(), ini.c_str());
            } else {
                WritePrivateProfileStringW(L"Net", L"Address", waddr.c_str(), ini.c_str());
            }
            WritePrivateProfileStringW(L"Net", L"Port", wport.c_str(), ini.c_str());
            if (!name.empty()) WritePrivateProfileStringW(L"Net", L"Name", wname.c_str(), ini.c_str());
            const std::wstring wpass(password.begin(), password.end());
            WritePrivateProfileStringW(L"Net", L"Password", wpass.c_str(), ini.c_str());
            const std::string target = steam ? std::string("the Steam host") : addr + ":" + std::to_string(g_port);
            _snprintf_s(g_note, _TRUNCATE,
                        "Saved: join %s. Restart the game to join (a joining copy runs on its own profile, so "
                        "your saves are never touched).",
                        target.c_str());
        }
        break;
    case Action::Stop: {
        _snprintf_s(g_note, _TRUNCATE, StopNet() ? "Stopped." : "Could not stop the session.");
        // Stop also ends a join saved in coop.ini: the next start does not join again.
        const std::wstring ini = ConfigPath();
        wchar_t mode[16] = {};
        GetPrivateProfileStringW(L"Net", L"Mode", L"off", mode, 16, ini.c_str());
        if (_wcsicmp(mode, L"join") == 0) {
            WritePrivateProfileStringW(L"Net", L"Mode", L"off", ini.c_str());
            WritePrivateProfileStringW(L"Net", L"JoinOnce", nullptr, ini.c_str());
            Log("menu: coop.ini Mode=join reset to off (stopped)");
        }
        break;
    }
    case Action::PvpOn:
    case Action::PvpOff:
        DebugPvp(a == Action::PvpOn ? 1 : 0);
        break;
    default:
        break;
    }
    Log("menu: %s", g_note);
}
}  // namespace coop
