// M5, story sync (after BioShock 1's gamesync.cpp, simplified for BS2):
//
// 1. Save transfer. The host runs the real game; a joining guest gets the host's state as an ordinary
//    save named BSCoopSync. The host runs "SAVEGAME BSCoopSync", waits until the .bsb in its own
//    profile's SaveGames folder stops changing, hashes it (FNV-1a 64) and sends it in reliable chunks
//    (messages 65/66). The guest checks size and hash, writes it to its own profile's SaveGames folder
//    and runs "LOADGAME BSCoopSync". Test copies use separate profiles (-coopprofile), so the user's
//    real saves are never written.
// 2. Travel. When the host's map changes and its pawn exists for 3 s, it tells everyone (message 68);
//    a guest on another map asks for a fresh sync.
//    A guest never takes a level exit alone (as BS1 does): its own GameInfo.ProcessServerTravel (the level's exit
//    script: the Education train, a bathysphere) is blocked and sent to the host as a travel request (message 69).
//    The host runs the same LevelInfo.ServerTravel, so it travels with its state, and every guest follows on the
//    travel notice above. A NextURL the blocked travel left on the guest's LevelInfo is cleared.
// 3. A guest asks for a sync once after connecting (message 64), and again when the host's map differs
//    from its own for 10 s (missed notice).
#include "gamesync.h"
#include "wire_policy.h"
#include <map>
#include "session.h"

#include <windows.h>
#include <shlobj.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "config.h"
#include "engine.h"
#include "parity.h"
#include "puppets.h"
#include "log.h"
#include "net.h"
#include "profile.h"
#include "loadscreen.h"
#include "modes.h"
#include "wire_str.h"

namespace coop {
namespace {
constexpr wchar_t kSaveName[] = L"BSCoopSync";
enum : uint8_t {
    kMsgSyncRequest = 64,  // guest -> host: {}
    kMsgSaveBegin = 65,    // host -> guest: SaveBegin
    kMsgSaveChunk = 66,    // host -> guest: uint32 offset + data
    kMsgSaveDone = 67,     // guest -> host: {ok}
    kMsgTravel = 68,       // host -> all: map name
    kMsgTravelRequest = 69,  // guest -> host: the level URL of a level exit the guest used
};
#pragma pack(push, 1)
struct SaveBegin {
    uint32_t size;
    uint64_t hash;
    char map[64];
};
#pragma pack(pop)
constexpr size_t kChunk = 960;

uint64_t Fnv1a(const std::vector<uint8_t>& d) {
    uint64_t h = 1469598103934665603ull;
    for (uint8_t b : d) h = (h ^ b) * 1099511628211ull;
    return h;
}

// The engine's save folder in this copy's separate profile. Never the user's real Documents: our
// own SHGetFolderPathW call is not redirected (only the exe's imports are), so the profile module
// is asked directly, and sync is off without a separate profile.
std::wstring SaveDir() {
    const std::wstring docs = ProfileDocumentsDir();
    if (docs.empty()) return L"";
    return docs + L"\\BioshockHD\\Bioshock2\\SaveGames";
}
std::wstring SavePath() {
    const std::wstring dir = SaveDir();
    return dir.empty() ? L"" : dir + L"\\" + kSaveName + L".bsb";
}

bool ReadFileAll(const std::wstring& path, std::vector<uint8_t>& out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    GetFileSizeEx(f, &sz);
    out.resize(static_cast<size_t>(sz.QuadPart));
    DWORD got = 0;
    const bool ok = out.empty() || (ReadFile(f, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) && got == out.size());
    CloseHandle(f);
    return ok;
}
bool WriteFileAll(const std::wstring& path, const std::vector<uint8_t>& d) {
    CreateDirectoryW(SaveDir().c_str(), nullptr);
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    const bool ok = WriteFile(f, d.data(), static_cast<DWORD>(d.size()), &put, nullptr) && put == d.size();
    CloseHandle(f);
    return ok;
}
// Last write time + size, to see when the engine has finished writing the save.
bool FileStamp(const std::wstring& path, uint64_t& stamp) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return false;
    stamp = (static_cast<uint64_t>(a.ftLastWriteTime.dwHighDateTime) << 32 | a.ftLastWriteTime.dwLowDateTime) ^
            (static_cast<uint64_t>(a.nFileSizeLow) << 1);
    return true;
}

// Newest .bsb in the save folder written after `after` (FILETIME as uint64); empty if none.
std::wstring NewestSaveSince(uint64_t after) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((SaveDir() + L"\\*.bsb").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return L"";
    std::wstring best;
    uint64_t bestT = after;
    do {
        const uint64_t t = static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32 | fd.ftLastWriteTime.dwLowDateTime;
        if (t > bestT && _wcsicmp(fd.cFileName, (std::wstring(kSaveName) + L".bsb").c_str()) != 0) {
            bestT = t;
            best = SaveDir() + L"\\" + fd.cFileName;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return best;
}
uint64_t NowFileTime() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return static_cast<uint64_t>(ft.dwHighDateTime) << 32 | ft.dwLowDateTime;
}

// ---- host ----------------------------------------------------------------------------------------
struct HostState {
    std::vector<uint8_t> waiting;  // players waiting for the save being made
    bool saving = false;
    DWORD saveStartMs = 0, stableSinceMs = 0;
    uint64_t lastStamp = 0;
    std::string map, announcedMap;
    DWORD mapSinceMs = 0;
    uint64_t issuedAt = 0;  // FILETIME when SAVEGAME was issued
    std::wstring file;      // the save it produced
} g_host;

static bool SafeReadInt(const void* a, int& v) {
    __try {
        v = *static_cast<const int*>(a);
        return true;
    } __except (1) {
        return false;
    }
}

// The player's input context (PlayerController.LastPlayerInputContext) has "Prelude" in it: the game's intro runs.
static bool SafeHasPrelude(const wchar_t* d, int n) {
    __try {
        for (int i = 0; i + 7 <= n; ++i)
            if (!wcsncmp(d + i, L"Prelude", 7)) return true;
        return false;
    } __except (1) {
        return false;
    }
}
static bool IntroRunning(void* pc) {
    const int off = pc ? FindPropertyOffset(pc, "LastPlayerInputContext") : -1;
    if (off < 0) return false;
    const uint8_t* f = static_cast<const uint8_t*>(pc) + off;
    int ptr = 0, num = 0;
    if (!SafeReadInt(f, ptr) || !SafeReadInt(f + 4, num) || !ptr || num <= 0 || num >= 64) return false;
    return SafeHasPrelude(reinterpret_cast<const wchar_t*>(static_cast<uintptr_t>(ptr)), num);
}

// -coopnosave (or !saves off|on): no host saves at all (sync or autopilot). Saves are held, never forced.
bool g_noSaves = wcsstr(GetCommandLineW(), L"-coopnosave") != nullptr;
bool SaveAllowedImpl(const char** why) {
    if (g_noSaves) return why && (*why = "saves are off (-coopnosave)"), false;
    LocalPlayer p = ReadLocalPlayer();
    if (!p.controller) return why && (*why = "no controller"), false;
    const int off = FindPropertyOffset(p.controller, "SaveGameOptionDisabled");
    int disabled = 0;
    if (off >= 0 && !SafeReadInt(static_cast<const uint8_t*>(p.controller) + off, disabled)) disabled = 0;
    if (disabled != 0) return why && (*why = "the game has saving disabled (SaveGameOptionDisabled)"), false;
    // Live 12-30 Prelude-2: a guest that loaded a save made during the intro (PreludeUIActive) restarted it at the Electro
    // Bolt equip screen and waited there for input, while the host's own intro ended by itself 3.5 min in. A join save
    // waits for the intro's end.
    if (IntroRunning(p.controller)) return why && (*why = "the intro runs (PreludeUIActive)"), false;
    // The sister and combat holds below were stopgaps for the save crash, whose cause was dangling AI
    // references (now cleared by SanitizeDanglingRefs before each save; 2026-12-23 16:04-16:11, eight
    // co-op saves in a row with the autopilot fighting and a sister out all fine). -coopstrictsave keeps them.
    static const bool strict = wcsstr(GetCommandLineW(), L"-coopstrictsave") != nullptr;
    if (!strict) return true;
    // A Little Sister near the player not on the player's back (adopt, gather, pick-up), and 60 s after: SAVEGAME threw
    // and the copy crashed seconds later (2026-12-23 11:38, 12:48, 13:26, 13:38, 13:46).
    static DWORD lastBusy = 0;
    const DWORD now = GetTickCount();
    for (void* g : FindObjectsOfClass("Gatherer", nullptr, 16)) {
        if (!ActorLive(g) || GetBoolProp(g, "bIsBeingCarried") == 1) continue;
        const FVector l = ActorLocation(g);
        const float dx = l.X - p.location.X, dy = l.Y - p.location.Y, dz = l.Z - p.location.Z;
        if (dx * dx + dy * dy + dz * dz < 4000.f * 4000.f) lastBusy = now;
    }
    // 60 s after: 13:55:40 a save 2 s after the GPS let go of a just-picked-up sister threw again (saves with her carried
    // for minutes, 12:18 / 13:10 / 13:24, were fine).
    if (lastBusy && now - lastBusy < 60000) return why && (*why = "a Little Sister nearby is busy"), false;
    // Nor in or right after combat: a live, hostile AI within 2000 uu, and 30 s after the last one (14:09:27 the host's
    // sync save threw 5 s into a fight with a pistol splicer and the copy crashed).
    static DWORD lastFight = 0, lastScan = 0;
    const bool scan = now - lastScan > 1000;
    if (scan) lastScan = now;
    for (void* a : scan ? FindObjectsOfClass("BaseShockAI", nullptr, 256) : std::vector<void*>()) {
        if (!ActorLive(a) || GetBoolProp(a, "bHidden") == 1) continue;
        const bool puppet = PuppetOwnerOf(a) >= 0;
        if (puppet) continue;
        const std::string c = ClassName(a);
        if (c.find("Gatherer") != std::string::npos || c.find("Scout") != std::string::npos) continue;
        const int ho = FindPropertyOffset(a, "Health");
        float h = 0.f;
        if (ho < 0 || !SafeReadInt(static_cast<const uint8_t*>(a) + ho, *reinterpret_cast<int*>(&h)) || !(h > 0.f)) continue;
        const FVector l = ActorLocation(a);
        const float dx = l.X - p.location.X, dy = l.Y - p.location.Y, dz = l.Z - p.location.Z;
        if (dx * dx + dy * dy + dz * dz < 2000.f * 2000.f) lastFight = now;
    }
    if (lastFight && now - lastFight < 30000) return why && (*why = "enemies nearby (combat)"), false;
    return true;
}

void StartHostSave() {
    if (g_host.saving) return;
    g_host.issuedAt = NowFileTime() - 20000000ull;  // 2 s slack for file-time granularity
    g_host.file.clear();
    // The save lands in QuickSave.bsb (or <date>.bsb from the SAVEGAME fallback): the newest .bsb written since is ours.
    // The game's own quick save (ShockPlayerController.QuickSave -> QuickSave.bsb), not the console SAVEGAME: that threw
    // inside the engine at times and the copy crashed seconds later (2026-12-23, six times in Education).
    LocalPlayer me = ReadLocalPlayer();
    // Puppet bodies out of the level first: they were written into saves (and came back as splicers), and carry the
    // mod's vtable copy, inert controller and damage state. Spawned again next frame.
    // Puppet bodies stay: removing them before each save churned bodies and was not the cause of the save
    // crash (dangling AI references, cleared by SanitizeDanglingRefs below).
    // No SAVEGAME fallback after a failed QuickSave: at 14:09:27 the fallback ran into the same exception right away.
    const bool haveQuick = me.controller && FunctionParmsSize(me.controller, L"QuickSave") >= 0;
    SanitizeDanglingRefs(CurrentMapName().c_str());
    const bool ok = haveQuick ? CallFunction(me.controller, L"QuickSave") : ExecConsole(L"SAVEGAME");
    g_host.saving = true;
    g_host.saveStartMs = GetTickCount();
    g_host.stableSinceMs = 0;
    g_host.lastStamp = 0;
    Log("sync: host save (QuickSave) issued (%d) for %u player(s)", ok, static_cast<unsigned>(g_host.waiting.size()));
}

void SendSave(const std::vector<uint8_t>& d, uint8_t to) {
    SaveBegin b{};
    b.size = static_cast<uint32_t>(d.size());
    b.hash = Fnv1a(d);
    if (!wire::Put(b.map, CurrentMapName())) {  // bound wire strings: never a cut map
        LogWireSkip("sync save map", CurrentMapName());
        return;
    }
    SendMsg(kMsgSaveBegin, &b, sizeof(b), to);
    std::vector<uint8_t> buf(4 + kChunk);
    for (uint32_t off = 0; off < d.size(); off += kChunk) {
        const size_t n = (std::min)(kChunk, d.size() - off);
        memcpy(buf.data(), &off, 4);
        memcpy(buf.data() + 4, d.data() + off, n);
        SendMsg(kMsgSaveChunk, buf.data(), 4 + n, to);
    }
    Log("sync: sent save (%u bytes, hash %016llx, map %s) to player %u", b.size, static_cast<unsigned long long>(b.hash),
        b.map, to);
}

void HostTick() {
    const DWORD now = GetTickCount();
    LocalPlayer p = ReadLocalPlayer();
    const std::string map = p.pawn ? CurrentMapName() : std::string();
    // Travel notice once the host has been on a new map for 3 s.
    if (map != g_host.map) {
        g_host.map = map;
        g_host.mapSinceMs = now;
    }
    if (!map.empty() && map != g_host.announcedMap && now - g_host.mapSinceMs > 3000) {
        g_host.announcedMap = map;
        SendMsg(kMsgTravel, map.c_str(), map.size() + 1, kToAll);
        Log("sync: host on %s: travel notice sent", map.c_str());
    }
    if (!g_host.saving) {
        if (!g_host.waiting.empty() && p.pawn) {
            static DWORD heldSince = 0;
            const char* why = "";
            // A level's first seconds: its opening script has not set the input context yet (live 12-30: the save
            // started 0.2 s before the Prelude intro's PreludeUIActive came, and the guest got the intro's start).
            if (now - g_host.mapSinceMs < 5000) why = "the level just started";
            if (*why || !SaveAllowedImpl(&why)) {
                if (!heldSince) {
                    heldSince = now;
                    Log("sync: host save held: %s", why);
                }
                return;
            }
            heldSince = 0;
            StartHostSave();
        }
        return;
    }
    if (g_host.file.empty()) g_host.file = NewestSaveSince(g_host.issuedAt);
    uint64_t st = 0;
    if (!g_host.file.empty() && FileStamp(g_host.file, st)) {
        if (st != g_host.lastStamp) {
            g_host.lastStamp = st;
            g_host.stableSinceMs = now;
        } else if (now - g_host.stableSinceMs > 1500) {
            std::vector<uint8_t> d;
            if (ReadFileAll(g_host.file, d) && !d.empty()) {
                for (uint8_t to : g_host.waiting) SendSave(d, to);
                // The transfer save is the game's QuickSave now: it is kept (it is the host's newest progress, and
                // restarts load it; deleting it sent restarts back to an old save, 2026-12-23). Other files made only
                // for the transfer (the SAVEGAME fallback) are removed to keep the save list clean.
                const bool quick = g_host.file.find(L"QuickSave") != std::wstring::npos;
                if (quick) Log("sync: transfer save %ls kept", g_host.file.c_str());
                else Log("sync: removed the transfer save %ls (%d)", g_host.file.c_str(), DeleteFileW(g_host.file.c_str()) ? 1 : 0);
            } else {
                Log("sync: could not read %ls", g_host.file.c_str());
            }
            g_host.waiting.clear();
            g_host.saving = false;
        }
    } else if (now - g_host.saveStartMs > 20000) {
        Log("sync: SAVEGAME wrote no new .bsb in %ls within 20 s; giving up this round", SaveDir().c_str());
        g_host.waiting.clear();
        g_host.saving = false;
    }
}

void OnSyncRequest(uint8_t from, const uint8_t*, size_t) {
    if (!IsHost()) return;
    for (uint8_t w : g_host.waiting)
        if (w == from) return;
    static std::map<uint8_t, DWORD> lastAt;  // each request makes the host save: one per player every 10 s
    auto it = lastAt.find(from);
    if (it != lastAt.end() && GetTickCount() - it->second < 10000) {
        Log("sync: player %u asked for the host's save again within 10 s: ignored", from);
        return;
    }
    lastAt[from] = GetTickCount();
    g_host.waiting.push_back(from);
    Log("sync: player %u asked for the host's save", from);
}
void OnSaveDone(uint8_t from, const uint8_t* d, size_t n) {
    Log("sync: player %u loaded the save: %s", from, n && d[0] ? "ok" : "FAILED");
}

// ---- guest ---------------------------------------------------------------------------------------
struct GuestState {
    bool requested = false;
    DWORD requestMs = 0;
    SaveBegin begin{};
    std::vector<uint8_t> data;
    uint32_t got = 0;
    bool receiving = false;
    std::string hostMap;
    DWORD mismatchSinceMs = 0;
    DWORD loadIssuedMs = 0;
    std::string blockedUrl;  // a level exit of ours that was blocked and sent to the host
    DWORD blockedMs = 0;
} g_guest;

void RequestSync(const char* why) {
    SendMsg(kMsgSyncRequest, nullptr, 0, kToHost);
    g_guest.requested = true;
    g_guest.requestMs = GetTickCount();
    Log("sync: asked the host for its save (%s)", why);
}

void OnSaveBegin(uint8_t from, const uint8_t* d, size_t n) {
    if (IsHost() || from != 0 || n < sizeof(SaveBegin)) return;
    SaveBegin b;
    memcpy(&b, d, sizeof(SaveBegin));
    if (!wire::Terminated(b.map)) return;
    if (!wire::SaveSizeOk(b.size)) {  // only the host (player 0) sends saves; a save is a few MB
        Log("sync: a save of %u bytes refused (a save is %u to %u bytes)", b.size, wire::kMinSaveBytes, wire::kMaxSaveBytes);
        return;
    }
    g_guest.begin = b;
    g_guest.data.assign(g_guest.begin.size, 0);
    g_guest.got = 0;
    g_guest.receiving = true;
    Log("sync: receiving the host's save (%u bytes, map %s)", g_guest.begin.size, g_guest.begin.map);
}
void OnSaveChunk(uint8_t from, const uint8_t* d, size_t n) {
    if (IsHost() || from != 0 || !g_guest.receiving || n < 4) return;
    uint32_t off = 0;
    memcpy(&off, d, 4);
    const size_t len = n - 4, size = g_guest.data.size();
    if (!wire::ChunkFits(off, len, size)) return;
    memcpy(g_guest.data.data() + off, d + 4, len);
    g_guest.got += static_cast<uint32_t>(len);
    if (g_guest.got < g_guest.data.size()) return;
    g_guest.receiving = false;
    const uint64_t h = Fnv1a(g_guest.data);
    uint8_t ok = 0;
    int sanitized = 0;
    const wire::SaveCheck check = h == g_guest.begin.hash ? wire::CheckReceivedSave(g_guest.data.data(), g_guest.data.size(), &sanitized)
                                                          : wire::SaveCheck::Ok;
    if (sanitized) Log("sync: %d characters of the save's slot name replaced (written as %ls anyway)", sanitized, kSaveName);
    if (h != g_guest.begin.hash) {
        Log("sync: save hash mismatch (%016llx != %016llx)", static_cast<unsigned long long>(h),
            static_cast<unsigned long long>(g_guest.begin.hash));
    } else if (check != wire::SaveCheck::Ok) {
        Log("sync: the host's save refused: %s", check == wire::SaveCheck::BadSize ? "not a save's size" : "not a save's header");
    } else if (!WriteFileAll(SavePath(), g_guest.data)) {
        Log("sync: could not write %ls", SavePath().c_str());
    } else {
        const std::wstring cmd = std::wstring(L"LOADGAME ") + kSaveName;
        // The first join starts from the host's state (16:45: the guest's own AutoSave state was kept over it);
        // a later load of the host's save (save-based level change, the host reloading) keeps the guest's own.
        static bool joined = false;
        if (joined) KeepOwnStateAcross("the host's save");
        else ExpectFreshJoin();
        joined = true;
        ArmAutoContinueOnce();  // an away-from-keyboard guest must not hold up the host
        PrepareMapChange("LOADGAME of the host's save");
        ok = ExecConsole(cmd.c_str()) ? 1 : 0;
        g_guest.loadIssuedMs = GetTickCount();
        Log("sync: wrote %ls and issued LOADGAME (%d)", SavePath().c_str(), ok);
    }
    SendMsg(kMsgSaveDone, &ok, 1, kToHost);
}
// [Coop] TravelSync=snapshot (default) | save. snapshot: on a level change the guest travels to the host's map
// itself and its state comes from the host's live snapshot (parity.cpp: quests, plasmids, weapons, ADAM,
// Little Sister counts), so the host never shows a save screen. The host save is only used on join.
bool SnapshotTravel() {
    static int v = -1;
    if (v < 0) {
        wchar_t buf[32] = {};
        GetPrivateProfileStringW(L"Coop", L"TravelSync", L"snapshot", buf, 32, ConfigPath().c_str());
        v = _wcsicmp(buf, L"save") == 0 ? 0 : 1;
        Log("sync: travel sync = %s", v ? "snapshot (no host save on level changes)" : "save");
    }
    return v == 1;
}
void TravelMyself(const std::string& map, const char* why, bool force = false) {
    static std::string last;
    static DWORD lastMs = 0;
    const DWORD now = GetTickCount();
    if (!force && last == map && now - lastMs < 60000) return;
    if (!wire::SaneTravelUrl(map) || map.find_first_of("#?") != std::string::npos) {  // a bare map name only
        Log("sync: travel to '%s' refused: not a map name", map.c_str());
        return;
    }
    last = map, lastMs = now;
    const std::wstring cmd = L"open " + std::wstring(map.begin(), map.end());
    KeepOwnStateAcross("my own travel");
    PrepareMapChange("my own travel");
    ArmAutoContinueOnce();
    Log("sync: travelling to the host's map %s myself (%s) -> %d", map.c_str(), why, ExecConsole(cmd.c_str()));
    g_guest.loadIssuedMs = now;
    ExpectSnapshotArrival(map.c_str());
}
void OnTravel(uint8_t from, const uint8_t* d, size_t n) {
    if (IsHost() || from != 0 || !n) return;
    std::string hostMap;
    if (!wire::Get(d, n, 255, hostMap)) return;  // a map with its NUL inside the payload, or nothing
    g_guest.hostMap = hostMap;
    const std::string mine = CurrentMapName();
    Log("sync: host travelled to %s (we are on %s)", g_guest.hostMap.c_str(), mine.c_str());
    if (mine == g_guest.hostMap) return;
    if (SnapshotTravel()) TravelMyself(g_guest.hostMap, "host travelled; state from its snapshot");
    else RequestSync("host travelled");
}

void ClearBlockedNextUrl();
void GuestTick() {
    const DWORD now = GetTickCount();
    ClearBlockedNextUrl();
    if (!g_guest.requested && GetNetStatus().state.find("connected") != std::string::npos) {
        RequestSync("joined");
        return;
    }
    // Missed travel notice: host map differs from ours for 10 s (and no load in progress).
    std::string hostMap;
    for (const auto& r : RemotePlayers())
        if (r.id == 0) hostMap = r.map;
    const std::string mine = CurrentMapName();
    const bool busy = g_guest.receiving || (g_guest.loadIssuedMs && now - g_guest.loadIssuedMs < 60000) ||
                      (now - g_guest.requestMs < 30000);
    if (!hostMap.empty() && !mine.empty() && hostMap != mine && !busy) {
        if (!g_guest.mismatchSinceMs) g_guest.mismatchSinceMs = now;
        if (now - g_guest.mismatchSinceMs > 10000 && SnapshotTravel() && g_guest.begin.map[0]) {
            // Already joined once (a save was loaded): a later map change never takes the host's save.
            g_guest.mismatchSinceMs = 0;
            TravelMyself(hostMap, "host is on another map");
        } else if (now - g_guest.mismatchSinceMs > 10000) {
            g_guest.mismatchSinceMs = 0;
            // No save after 40 s on another map (the host holds it while the game has saving disabled, e.g.
            // a level's opening, 18:43 Ghetto): travel there directly, once per map, so the guest sees the
            // level start with the host. The host's save still follows once saving is allowed.
            static std::string travelledTo;
            static DWORD firstAsk = 0;
            if (!firstAsk) firstAsk = now;
            if (travelledTo != hostMap && now - firstAsk > 40000) {
                travelledTo = hostMap;
                firstAsk = 0;
                const std::wstring cmd = L"open " + std::wstring(hostMap.begin(), hostMap.end());
                PrepareMapChange("travel myself (no save)");
                ArmAutoContinueOnce();
                Log("sync: no save from the host for 40 s: travelling to %s myself -> %d", hostMap.c_str(), ExecConsole(cmd.c_str()));
                g_guest.loadIssuedMs = now;
                g_guest.requested = true;
                RequestSync("travelled myself; save when allowed");
            } else {
                RequestSync("host is on another map");
            }
        }
    } else {
        g_guest.mismatchSinceMs = 0;
    }
    if (g_guest.loadIssuedMs && !mine.empty() && mine == g_guest.begin.map && now - g_guest.loadIssuedMs > 2000) {
        Log("sync: on the host's map %s", mine.c_str());
        g_guest.loadIssuedMs = 0;
    }
}

// ---- level exits (message 69) ----------------------------------------------------------------------
// 2026-12-26 14:32 / 14:45 (Education): g1's bot rode the train (Mover3); g1's own exit script ran
// GameInfo.ProcessServerTravel and g1 alone went to Ghetto while the host and g2 stayed. As in BS1 (LevelInfo.ServerTravel
// blocked on a client and sent as a travel request; the host travels and everyone follows), a guest's level exit is the
// host's travel.
struct FStrParm { const wchar_t* d; int n, m; };
// Copies an FString's text (ASCII) into buf; SEH-guarded, no C++ objects here.
bool CopyFStr(const void* at, char* buf, int cap) {
    buf[0] = 0;
    __try {
        const FStrParm* f = static_cast<const FStrParm*>(at);
        if (!f->d || f->n <= 0 || f->n >= 512) return false;
        int i = 0;
        for (; i < f->n && i < cap - 1 && f->d[i]; ++i) buf[i] = static_cast<char>(f->d[i] < 128 ? f->d[i] : '?');
        buf[i] = 0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        buf[0] = 0;
        return false;
    }
}
bool ZeroFStrFirst(const void* at) {
    __try {
        const FStrParm* f = static_cast<const FStrParm*>(at);
        if (!f->d) return false;
        *const_cast<wchar_t*>(f->d) = 0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
std::string ReadFStr(const void* at) {
    char buf[512];
    CopyFStr(at, buf, sizeof(buf));
    return buf;
}
std::string MapOfUrl(const std::string& url) {
    const size_t e = url.find_first_of("?#");
    return url.substr(0, e);
}
// A URL the host may run: "Map[#Label][?TRAVEL][?quiet]" (wire_policy).
bool SaneTravelUrl(const std::string& url) { return wire::SaneTravelUrl(url); }
// The front end, credits and logo maps are a guest's own business (leaving the game), never the host's travel.
bool IsFrontEndMap(const std::string& map) {
    std::string l;
    for (char c : map) l += static_cast<char>(tolower(static_cast<unsigned char>(c)));
    for (const char* k : {"menu", "front", "entry", "credit", "logo", "startup", "outro"})
        if (l.find(k) != std::string::npos) return true;
    return false;
}
void* LevelInfoHere() {
    LocalPlayer p = ReadLocalPlayer();
    return p.pawn ? GetObjectProp(p.pawn, "Level") : nullptr;
}
void SendTravelRequest(const std::string& url) {
    const DWORD now = GetTickCount();
    if (url == g_guest.blockedUrl && now - g_guest.blockedMs < 5000) return;
    g_guest.blockedUrl = url;
    g_guest.blockedMs = now;
    SendMsg(kMsgTravelRequest, url.c_str(), url.size() + 1, kToHost);
    Log("travel: my level exit to '%s' blocked: asked the host to travel (everyone follows)", url.c_str());
}
// Guest: the blocked travel may have set LevelInfo.NextURL before ProcessServerTravel ran (native ServerTravel); the
// engine's tick would act on it, so it is cleared for 10 s after the block.
void ClearBlockedNextUrl() {
    if (!g_guest.blockedMs || GetTickCount() - g_guest.blockedMs > 10000) return;
    void* li = LevelInfoHere();
    if (!li) return;
    const int off = CheckedPropOffset(li, "NextURL", "StrProperty", sizeof(FStrParm));
    if (off < 0) return;
    const uint8_t* at = static_cast<const uint8_t*>(li) + off;
    const std::string next = ReadFStr(at);
    if (next.empty()) return;
    const bool cleared = ZeroFStrFirst(at);
    Log("travel: cleared LevelInfo.NextURL '%s' left by my blocked level exit (%d)", next.c_str(), cleared);
}
// HOST: a guest used a level exit: the host runs that travel itself (its own state goes with it), and the guests follow
// on the travel notice once the host is there.
void OnTravelRequest(uint8_t from, const uint8_t* d, size_t n) {
    if (!IsHost() || !n) return;
    std::string url;
    if (!wire::Get(d, n, wire::kMaxModPayload, url)) return;  // a URL with its NUL inside the payload, or nothing
    const std::string map = MapOfUrl(url);
    static DWORD lastMs = 0;
    const DWORD now = GetTickCount();
    const char* refuse = !SaneTravelUrl(url) ? "not a level URL"
                         : IsFrontEndMap(map) ? "a front-end map"
                         : ModesAny() ? "a match mode is running"
                         : !LevelInfoHere() ? "no level here"
                         : _stricmp(map.c_str(), CurrentMapName().c_str()) == 0 ? "already on that map"
                         : (lastMs && now - lastMs < 15000) ? "a travel is already under way"
                         : nullptr;
    if (refuse) {
        Log("travel: player %u used a level exit to '%s': ignored (%s)", from, url.c_str(), refuse);
        return;
    }
    lastMs = now;
    void* li = LevelInfoHere();
    const int ps = FunctionParmsSize(li, L"ServerTravel");
    bool ok = false;
    const char* how = "LevelInfo.ServerTravel";
    std::wstring w(url.begin(), url.end());
    if (ps >= static_cast<int>(sizeof(FStrParm)) && ps <= 64) {
        uint8_t parms[64] = {};
        // ProcessEvent frees only a function's locals: this caller-owned string is ours (ServerTravel copies it).
        FStrParm f{w.c_str(), static_cast<int>(w.size() + 1), static_cast<int>(w.size() + 1)};
        memcpy(parms, &f, sizeof(f));
        ok = CallFunction(li, L"ServerTravel", parms, static_cast<size_t>(ps));
    } else {
        how = "console servertravel";
        ok = ExecConsole((L"servertravel " + w).c_str());
    }
    Log("travel: player %u used a level exit: host travels to '%s' (%s, parms %d) -> %d; everyone follows", from, url.c_str(),
        how, ps, ok);
}
}  // namespace
void DebugTravelMyself(const char* map) { TravelMyself(map, "!travelme (test)"); }
// Forced: a travel here a minute ago (the join) loaded the host's story state, which is what the match must not keep.
// Host: its level-change sync is not over yet (BS1 39879f5 HostLevelSyncOut): the travel notice for its map is not sent
// yet, or a save for a guest is being made or waits to be made. The match warmup waits for it.
bool HostLevelSyncOut() {
    if (!IsHost() || !IsNetActive() || SaveDir().empty()) return false;  // GameSyncTick runs no host sync without a profile
    const std::string map = ReadLocalPlayer().pawn ? CurrentMapName() : std::string();
    return (!map.empty() && map != g_host.announcedMap) || g_host.saving || !g_host.waiting.empty();
}

void GuestReopenForMatch(const char* map) { TravelMyself(map, "the host's match opened a fresh copy of this map", true); }

// Guest, from the travel hook (session.cpp): true blocks this ProcessServerTravel (a level exit of our own while connected).
bool GuestBlocksLevelTravel(void* func, void* parms) {
    if (IsHost() || !IsNetActive() || !func || !parms || ObjectName(func) != "ProcessServerTravel") return false;
    const std::string url = ReadFStr(parms);
    const std::string map = MapOfUrl(url);
    if (url.empty() || IsFrontEndMap(map)) {
        Log("travel: my ProcessServerTravel('%s') allowed (%s)", url.c_str(), url.empty() ? "no URL read" : "front end");
        return false;
    }
    if (ModesAny()) {
        Log("travel: my ProcessServerTravel('%s') blocked: a match mode is running (not sent)", url.c_str());
        return true;
    }
    SendTravelRequest(url);
    return true;
}

void StartGameSync() {
    RegisterMsgHandler(kMsgTravelRequest, &OnTravelRequest);
    RegisterMsgHandler(kMsgSyncRequest, &OnSyncRequest);
    RegisterMsgHandler(kMsgSaveBegin, &OnSaveBegin);
    RegisterMsgHandler(kMsgSaveChunk, &OnSaveChunk);
    RegisterMsgHandler(kMsgSaveDone, &OnSaveDone);
    RegisterMsgHandler(kMsgTravel, &OnTravel);
    if (SaveDir().empty()) Log("sync: no separate profile (-coopprofile); save transfer off");
    else Log("sync: save folder %ls", SaveDir().c_str());
}

void GameSyncTick() {
    if (!IsNetActive() || SaveDir().empty()) return;  // no separate profile: no save transfer
    if (IsHost()) HostTick();
    else GuestTick();
}

// Everyone is down on a map with no Vita-Chamber (combat.cpp): the host loads its newest save (not the BSCoopSync
// transfer file); the guests then ask for the host's save and load that.
bool HostReloadLastSave(const char* why) {
    if (!IsHost() || SaveDir().empty()) return false;
    const std::wstring path = NewestSaveSince(0);
    if (path.empty()) {
        Log("sync: no save to reload (%s)", why);
        return false;
    }
    std::wstring name = path.substr(path.find_last_of(L"\\") + 1);
    if (name.size() > 4) name.resize(name.size() - 4);  // .bsb
    PrepareMapChange("reload of the host's last save");
    ArmAutoContinueOnce();
    const bool ok = ExecConsole((L"LOADGAME " + name).c_str());
    Log("sync: %s: LOADGAME %ls (the host's newest save) -> %d", why, name.c_str(), ok);
    return ok;
}
void RequestGameSync() {
    if (!IsHost()) RequestSync("command");
}
bool GameSaveAllowed(const char** why) { return SaveAllowedImpl(why); }
void SetSavesOff(bool off) {
    g_noSaves = off;
    Log("save: host saves %s", off ? "OFF" : "on (gated)");
}
bool SaveWithoutPuppets(void* controller) {
    // Puppet bodies are no longer removed before the save (see StartHostSave).
    if (controller) SanitizeDanglingRefs(CurrentMapName().c_str());
    return controller && CallFunction(controller, L"QuickSave");
}
}  // namespace coop
