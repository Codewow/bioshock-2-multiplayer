// M8 step 1: one-shot story triggers are mirrored between copies (messages 110). A simpler cousin of
// BioShock 1's story.cpp: there the host ran the scripts and clients replayed them; here every copy runs
// its own level scripts (all copies loaded the host's save) and only the trigger that starts them is
// shared, so a player walking ahead starts the same scripted event (radio, Kismet-style sequence, door,
// spawn) on every copy.
//
// Level triggers (same classes as BS1): TriggerVolume.PawnEnteredVolume / PawnLeavingVolume (TriggerOnlyOnce,
// AlreadyTriggeredEntered/Leaving, Disabled), TriggerRadius.Touch (MaxEnterCount / EnterCount, -1 = no limit),
// InPlayerViewTrigger.TriggerMessage (the local player looked at it; enabled, KeepEnabledAfterTriggered).
// A received radius fire is applied with TriggerRadius.DispatchEnter, not Touch (Touch needs the pawn inside the radius).
//   - When the LOCAL pawn fires a one-shot trigger here, the others are told (kind + trigger path). Each
//     receiver fires the same trigger with its own local pawn if it has not fired there yet, so its own
//     once-state is used and the trigger cannot fire twice on a copy.
//   - Repeatable triggers (water, depth of field, ambience, -1 counts) stay local: they are per player.
//   - Remote player bodies never fire triggers on any copy (they are splicer pawns; a TriggerRadius with no
//     label filter would otherwise start scripts for a body).
#include "triggers.h"

#include <windows.h>

#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include "perf.h"
#include <string>
#include <unordered_map>
#include <vector>
#include <algorithm>

#include "autopilot.h"
#include "config.h"
#include "engine.h"
#include "log.h"
#include "modes.h"
#include "net.h"
#include "puppets.h"
#include "scripthook.h"
#include "wire_policy.h"
#include "wire_str.h"

namespace coop {
namespace {
constexpr uint8_t kMsgTrigger = 110;
enum Kind : uint8_t { kVolEnter, kVolLeave, kRadiusTouch, kView, kNumKinds };
const struct {
    const char* cls;
    const wchar_t* fn;
} kFns[kNumKinds] = {{"TriggerVolume", L"PawnEnteredVolume"},
                     {"TriggerVolume", L"PawnLeavingVolume"},
                     {"TriggerRadius", L"Touch"},
                     {"InPlayerViewTrigger", L"TriggerMessage"}};
#pragma pack(push, 1)
struct TriggerMsg {
    uint8_t kind;
    char path[160];
};
#pragma pack(pop)
std::map<void*, uint8_t> g_kindByFunc;
// Echo suppression (2026-12-25, Eden TriggerRadius27, MaxEnterCount > 1, a layer switch of the Little Sister part): the
// host fired it, the guest's copy fired it with the guest's pawn, the guest's own touch then sent it back and the host
// fired it again "with my pawn": the host flipped between the layers every 1-2 s (05:30, 8 flips in 30 s). Within 15 s
// a trigger applied from another player is not sent again, and one I fired myself is not applied again.
std::map<void*, DWORD> g_appliedAt, g_firedAt;
constexpr DWORD kEchoMs = 15000;
bool g_applying = false;
unsigned g_sent = 0, g_applied = 0, g_bodyBlocked = 0;
DWORD g_lastSentMs = 0;  // the last trigger this player fired and sent to the others

int IntProp(void* o, const char* name, int def) {
    const int off = FindPropertyOffset(o, name);
    return off >= 0 ? *reinterpret_cast<int*>(static_cast<uint8_t*>(o) + off) : def;
}
bool IsBody(void* a) {
    return PuppetOwnerOf(a) >= 0;
}
// True when firing this trigger now would be its one and only time here.
bool OneShotReady(void* t, uint8_t kind) {
    switch (kind) {
    case kVolEnter:
        return GetBoolProp(t, "TriggerOnlyOnce") == 1 && GetBoolProp(t, "Disabled") != 1 &&
               GetBoolProp(t, "AlreadyTriggeredEntered") != 1;
    case kVolLeave:
        return GetBoolProp(t, "TriggerOnlyOnce") == 1 && GetBoolProp(t, "Disabled") != 1 &&
               GetBoolProp(t, "AlreadyTriggeredLeaving") != 1;
    case kRadiusTouch: {
        // Disabled counts too: Touch runs for a disabled radius as well (only DispatchEnter's CanTrigger stops it), and
        // a receiver now really fires what it gets (DispatchEnter), so a touch of a not-yet-active trigger must not go out.
        const int max = IntProp(t, "MaxEnterCount", -1);
        return max > 0 && IntProp(t, "EnterCount", 0) < max && GetBoolProp(t, "Disabled") != 1;
    }
    case kView:
        return GetBoolProp(t, "enabled") == 1 && GetBoolProp(t, "KeepEnabledAfterTriggered") != 1;
    default:
        return false;
    }
}

bool OnTrigger(void* self, void* func, void* parms) {
    auto it = g_kindByFunc.find(func);
    if (it == g_kindByFunc.end() || !self || g_applying) return false;
    const uint8_t kind = it->second;
    void* other = (kind != kView && parms) ? *static_cast<void**>(parms) : nullptr;
    if (other && IsBody(other)) {
        if (++g_bodyBlocked % 20 == 1) Log("triggers: a player body touched %s: ignored (%u)", ObjectPath(self).c_str(), g_bodyBlocked);
        return true;  // bodies never fire triggers
    }
    if (!IsNetActive() || ModesAny()) return false;  // match modes: the story's triggers stay on each copy
    LocalPlayer me = ReadLocalPlayer();
    if (kind != kView && (!me.pawn || other != me.pawn)) return false;
    if (!OneShotReady(self, kind)) return false;
    {
        auto ap = g_appliedAt.find(self);
        if (ap != g_appliedAt.end() && GetTickCount() - ap->second < kEchoMs) {
            Log("triggers: I fired %s (%ls), applied from another player %u ms ago: not sent back", ObjectPath(self).c_str(),
                kFns[kind].fn, GetTickCount() - ap->second);
            return false;
        }
    }
    // Sent again at most every 3 s: a radius trigger whose EnterCount never rose here (its touch did not count) was sent
    // every frame while the player stood in it (Ghetto 20:54, TriggerRadius72: 2659 messages, all "already fired" there).
    if (auto fa = g_firedAt.find(self); fa != g_firedAt.end() && GetTickCount() - fa->second < 3000) return false;
    g_firedAt[self] = GetTickCount();
    TriggerMsg m{};
    m.kind = kind;
    if (!wire::Put(m.path, ObjectPath(self))) {  // bound wire strings: never a cut trigger path
        LogWireSkip("trigger path", ObjectPath(self));
        return false;
    }
    SendMsg(kMsgTrigger, &m, sizeof(m), kToAll);
    ++g_sent;
    g_lastSentMs = GetTickCount();
    Log("triggers: I fired %s (%ls) -> fire it for the others", m.path, kFns[kind].fn);
    return false;
}

struct LateTrig {
    uint8_t from;
    TriggerMsg m;
    DWORD at;
};
std::vector<LateTrig> g_lateTrig;  // fires that came while this copy was loading their level
bool g_retryingTrig = false;
DWORD g_lateTrigUpAt = 0;  // when this copy's level was first seen up with fires waiting
void OnTriggerMsg(uint8_t from, const uint8_t* d, size_t n);
void RetryLateTriggers() {
    if (g_lateTrig.empty()) return;
    LocalPlayer me = ReadLocalPlayer();
    const DWORD now = GetTickCount();
    for (size_t i = 0; i < g_lateTrig.size();) {
        LateTrig q = g_lateTrig[i];
        const std::string path = q.m.path;
        const std::string pmap = path.substr(0, path.find('.'));
        if (now - q.at > 30000) {
            Log("triggers: player %u fired %s: still not in this world 30 s later: dropped", q.from, q.m.path);
            g_lateTrig.erase(g_lateTrig.begin() + static_cast<long>(i));
            continue;
        }
        if (!me.pawn || _stricmp(pmap.c_str(), CurrentMapName().c_str()) != 0) { g_lateTrigUpAt = 0; ++i; continue; }
        // The level up for 3 s first: the host's trigger states (Disabled after its script ran) and the snapshot land
        // before the fire, so a trigger the host's script already turned off is not run here (OneShotReady below).
        if (!g_lateTrigUpAt) g_lateTrigUpAt = now;
        if (now - g_lateTrigUpAt < 3000) { ++i; continue; }
        g_lateTrig.erase(g_lateTrig.begin() + static_cast<long>(i));
        Log("triggers: player %u fired %s %u ms ago while this level was loading: fired now", q.from, q.m.path, now - q.at);
        g_retryingTrig = true;
        OnTriggerMsg(q.from, reinterpret_cast<const uint8_t*>(&q.m), sizeof(q.m));
        g_retryingTrig = false;
    }
}
void OnTriggerMsg(uint8_t from, const uint8_t* d, size_t n) {
    if (n < sizeof(TriggerMsg) || ModesAny()) return;
    TriggerMsg m;
    memcpy(&m, d, sizeof(m));
    if (!wire::Terminated(m.path) || m.kind >= kNumKinds) return;
    const std::string path = m.path;
    void* t = nullptr;
    for (void* o : FindObjectsOfClass(kFns[m.kind].cls, path.substr(path.find_last_of('.') + 1).c_str(), 8))
        if (ObjectPath(o) == path) t = o;
    LocalPlayer me = ReadLocalPlayer();
    if (!t || !me.pawn) {
        // Fired on a level this copy is still loading (the path's map is not this copy's map yet, or no pawn yet): the
        // script would never run here (every copy runs its own level scripts; the trigger starts them). Kept 30 s and
        // fired once the level is up: its own once-state still keeps it from running twice.
        const std::string pmap = path.substr(0, path.find('.'));
        const bool loading = !me.pawn || _stricmp(pmap.c_str(), CurrentMapName().c_str()) != 0;
        // One entry per trigger (several players can fire the same one while this copy loads): fired once at most.
        bool queued = false;
        for (const LateTrig& q : g_lateTrig) queued |= strcmp(q.m.path, m.path) == 0 && q.m.kind == m.kind;
        if (loading && !queued && !g_retryingTrig && g_lateTrig.size() < 32) g_lateTrig.push_back({from, m, GetTickCount()});
        if (!g_retryingTrig) Log("triggers: player %u fired %s, but it is not in this world%s", from, m.path, loading ? " (level still loading here: kept)" : "");
        return;
    }
    // Host: a guest's touch counts only from near the trigger (its replicated place) and within a per-level budget, so a
    // peer cannot fire story triggers from across the map. Slack for latency and big volumes (the location is the brush's
    // centre): radius +800 uu, volume 4000, view trigger 8000 (looked at from afar). A late retry (level still loading
    // when it came) is exempt: the guest has moved on since.
    if (IsHost() && from != 0 && !g_retryingTrig) {
        static std::string lvl;
        static wire::EnterBudget budget(400);
        if (lvl != LevelKey()) lvl = LevelKey(), budget.Reset();
        bool have = false;
        FVector at{};
        for (const PlayerState& r : RemotePlayers())
            if (r.id == from) at = r.location, have = true;
        const FVector tl = ActorLocation(t);
        float rad = 0.f, hh = 0.f;
        if (m.kind == kRadiusTouch) {
            const int ro = CheckedPropOffset(t, "CollisionRadius", "FloatProperty", 4);
            const int ho = CheckedPropOffset(t, "CollisionHeight", "FloatProperty", 4);
            if (ro >= 0) rad = *reinterpret_cast<const float*>(static_cast<const uint8_t*>(t) + ro);
            if (ho >= 0) hh = *reinterpret_cast<const float*>(static_cast<const uint8_t*>(t) + ho);
        }
        const float slack = m.kind == kRadiusTouch && rad > 0.f ? 800.f : m.kind == kView ? 8000.f : 4000.f;
        const char* why = !have ? "no place for that player"
                          : !wire::WithinTrigger(at.X - tl.X, at.Y - tl.Y, at.Z - tl.Z, rad, hh, slack) ? "that player is not near it"
                          : !budget.Allow(from) ? "over the trigger budget for this level" : nullptr;
        if (why) {
            Log("triggers: player %u fired %s: refused (%s; player at (%.0f, %.0f, %.0f), trigger at (%.0f, %.0f, %.0f))", from, m.path,
                why, at.X, at.Y, at.Z, tl.X, tl.Y, tl.Z);
            return;
        }
    }
    // A guest's trigger that is disabled here: a script on the guest's copy enabled it (its own quest step), and it never
    // ran here (Education 12-26 14:40: g1 entered TriggerVolume4 'BigSisIntroTV', Disabled 1 on the host, so the Big
    // Sister never spawned for anyone and EDU_KillBigSister could not be done by a guest). The host enables and fires it.
    if (IsHost() && from != 0 && m.kind != kView && GetBoolProp(t, "Disabled") == 1 &&
        GetBoolProp(t, "AlreadyTriggeredEntered") != 1) {
        const bool en = SetBoolProp(t, "Disabled", false);
        Log("triggers: player %u fired %s, disabled here: enabled it (%d) to fire it", from, m.path, en);
    }
    if (!OneShotReady(t, m.kind)) {
        Log("triggers: player %u fired %s; already fired here", from, m.path);
        return;
    }
    {
        auto fa = g_firedAt.find(t);
        if (fa != g_firedAt.end() && GetTickCount() - fa->second < kEchoMs) {
            Log("triggers: player %u fired %s; I fired it myself %u ms ago: not again", from, m.path, GetTickCount() - fa->second);
            return;
        }
    }
    g_appliedAt[t] = GetTickCount();
    // The host started a scripted moment: the guest is put next to it first, looking the same way, so it
    // sees the scene (autopilot guests, or [Coop] SceneSnap=1).
    static const bool snap = GetPrivateProfileIntW(L"Coop", L"SceneSnap", 0, ConfigPath().c_str()) != 0;
    // Pass 2 (2026-12-25): only when the guest is well away from the host. Within 700 uu it walks up itself (the trail
    // follow); 9 of the first 10 Abyss snaps were trigger snaps while it was already next to the host.
    if (from == 0 && !IsHost() && (snap || AutopilotOn()) && m.kind != kVolLeave) {
        float gap = 1e9f;
        for (const PlayerState& r : RemotePlayers())
            if (r.id == 0) {
                const float dx = r.location.X - me.location.X, dy = r.location.Y - me.location.Y, dz = r.location.Z - me.location.Z;
                gap = sqrtf(dx * dx + dy * dy + dz * dz);
            }
        if (gap > 700.f) SnapNextToHost(m.path);
    }
    void* pawn = me.pawn;
    uint8_t parms[16] = {};
    memcpy(parms, &pawn, 4);
    // TriggerRadius.Touch(Other) starts with `if (!IsOverlapping(Other))`: it only removes Other from the Touching lists
    // and fires nothing. With this copy's pawn far away (Gallery 12-26, g1 in TriggerRadius38 'ExecParkDaddySceneTR',
    // the host 10,000 uu off) Touch returned 1 and Script510, the park Big Daddy scene, never ran here. Inside the
    // radius Touch calls MeetsTriggerCriteria (trace, visibility) and then DispatchEnter(Other), which does the rest:
    // CanTrigger (Disabled, alive, triggeredByFilter against the pawn's Label), MaxEnterCount, ++EnterCount and the
    // MessageTriggerEnter(Label, Other.Label) that the level scripts wait for. The player who fired it met the trace and
    // visibility test on its copy, so DispatchEnter is called here directly with this copy's pawn (the filter's "Player").
    // TriggerVolume.PawnEnteredVolume / PawnLeavingVolume and InPlayerViewTrigger.TriggerMessage test no position.
    const wchar_t* fn = kFns[m.kind].fn;
    if (m.kind == kRadiusTouch && FunctionParmsSize(t, L"DispatchEnter") >= 4) fn = L"DispatchEnter";
    const int before = m.kind == kRadiusTouch ? IntProp(t, "EnterCount", -1) : 0;
    const int size = FunctionParmsSize(t, fn);
    g_applying = true;
    const bool ok = size >= 0 && size <= 16 && CallFunction(t, fn, parms, static_cast<size_t>(size));
    g_applying = false;
    ++g_applied;
    if (m.kind == kRadiusTouch) {
        const int after = IntProp(t, "EnterCount", -1);
        Log("triggers: player %u fired %s -> %ls here with my pawn (%d): EnterCount %d -> %d%s", from, m.path, fn, ok, before,
            after, after > before ? "" : " (not taken: Disabled or the filter rejects my pawn here)");
        return;
    }
    // InPlayerViewTrigger: its WatchForTrigger loop clears `enabled` after TriggerMessage (unless KeepEnabledAfterTriggered);
    // the direct call does not, so this copy's own look would fire it again later.
    if (m.kind == kView && ok && GetBoolProp(t, "KeepEnabledAfterTriggered") != 1) SetBoolProp(t, "enabled", false);
    Log("triggers: player %u fired %s -> fired here with my pawn (%d)", from, m.path, ok);
}
// Trigger enabled state (msg 111). A level script that enables a trigger can run on one copy only:
// - on the host only (Ghetto 21:38, gate test: TriggerRadius104 'GetCameraArrowOffTV' was Disabled 0 on the host and 1
//   on BTGuest, so the guest standing in it never replaced GTO_GetCamera with GTO_GetCamera1);
// - on a guest only: its own purchase, pickup or other personal event. Education 12-26 23:16:42: g1 bought Incinerate,
//   and on MessageReceivedInventory(IncinerationBasicPlasmid) only g1's copy ran Script704 'NAR_BuyIncinerate' (enables
//   BS_TKTeaseTR, NAR_BigSisIntroTR = TriggerRadius49, NAR_TVBurstTR, NAR_TVBurstLightingTR, NAR_WarmUpBigSisTV) and
//   Script700 'QuestLine_BuyIncinerate' (enables IncinerateMimicIntroExhibitTR = 45, ..._BackupTR = 52,
//   IceMeltTrainingTR = 59, SplicerWithEveOnReturn_TR = 61, SinclairNagToMeltIceTR = 81, BigSisIntroTV, ...). The
//   host got only the quest change. The host's 30 s full resend then put "disabled" back on g1 (23:17:08: 45, 49, 51,
//   52, 59, 61, 81), g1 never fired NAR_BigSisIntroTR, and no Big Sister came for anyone.
// So both ways: each copy polls every Trigger's Disabled flag (and an InPlayerViewTrigger's `enabled`) once a second.
// The host sends its changes to all (all of them every 30 s); a guest sends its own changes (made by its scripts, not
// by applying the host's) to the host, which applies them, so they reach every copy as the host's state. A guest
// never lets the host's resend overwrite a change of its own that the host has not confirmed yet (8 s).
constexpr uint8_t kMsgTrigState = 111;
struct TrigStateEntry {
    char name[48];  // object name within the map
    uint8_t disabled;
    uint8_t view;  // InPlayerViewTrigger: 1 + its `enabled`; 0 for other triggers
    uint8_t pad[2];
};
struct TrigFlags {
    int disabled = -1, view = 0;
    bool operator!=(const TrigFlags& o) const { return disabled != o.disabled || view != o.view; }
};
TrigFlags ReadFlags(void* t) {
    TrigFlags f;
    f.disabled = GetBoolProp(t, "Disabled");
    if (IsA(t, "InPlayerViewTrigger")) {
        const int en = GetBoolProp(t, "enabled");
        f.view = en < 0 ? 0 : 1 + en;
    }
    return f;
}
std::map<void*, TrigFlags> g_trigSeen;   // what this copy last saw / applied / sent per trigger
std::map<void*, DWORD> g_trigLocalAt;    // guest: when its own script last changed it (not yet confirmed by the host)
std::string g_trigLevel;
void TrigLevelCheck() {
    if (g_trigLevel != LevelKey()) g_trigLevel = LevelKey(), g_trigSeen.clear(), g_trigLocalAt.clear();
}
void OnTrigStateMsg(uint8_t from, const uint8_t* d, size_t n) {
    if (n < 32 || ModesAny()) return;
    const bool fromGuest = IsHost() && from != 0;
    if (!fromGuest && (from != 0 || IsHost())) return;
    std::string map;
    if (!wire::Get(d, 32, 31, map) || CurrentMapName() != map) return;  // never a cut map
    TrigLevelCheck();
    const std::string pre = std::string(map) + ".";
    const DWORD now = GetTickCount();
    for (size_t off = 32; off + sizeof(TrigStateEntry) <= n; off += sizeof(TrigStateEntry)) {
        TrigStateEntry e;
        memcpy(&e, d + off, sizeof(e));
        if (!wire::Terminated(e.name)) continue;  // never a cut trigger name
        void* t = nullptr;
        for (void* o : FindObjectsOfClass("Trigger", e.name, 4))
            if (ObjectPath(o) == pre + e.name) t = o;
        if (!t) continue;
        const TrigFlags cur = ReadFlags(t);
        TrigFlags want = cur;
        want.disabled = e.disabled;
        if (e.view && cur.view) want.view = e.view;
        if (!fromGuest) {
            // A change of this guest's own that the host has not answered yet, or one the poll has not sent yet (the
            // trigger differs from what this copy last saw): not overwritten. It goes to the host, which sends it back.
            auto la = g_trigLocalAt.find(t);
            const bool pending = la != g_trigLocalAt.end() && now - la->second < 8000;
            auto sn = g_trigSeen.find(t);
            const bool unsent = sn != g_trigSeen.end() && sn->second != cur;
            if (want != cur && (pending || unsent)) {
                static int said = 0;
                if (said++ < 40) Log("triggers: host has %s %s, but my own script changed it: kept (sent to the host)", e.name, e.disabled ? "disabled" : "enabled");
                continue;
            }
            if (la != g_trigLocalAt.end() && !(want != cur)) g_trigLocalAt.erase(la);  // the host agrees now
        }
        if (!(want != cur)) {
            if (!fromGuest) g_trigSeen[t] = cur;
            continue;
        }
        if (want.disabled != cur.disabled) SetBoolProp(t, "Disabled", want.disabled != 0);
        if (want.view != cur.view && want.view) SetBoolProp(t, "enabled", want.view == 2);
        if (!fromGuest) g_trigSeen[t] = ReadFlags(t);  // applied: not one of this guest's own changes
        // On the host, g_trigSeen is left alone: the host's poll sees the change and sends it to everyone.
        Log("triggers: %s has %s %s%s: same here", fromGuest ? "a guest's script" : "host", e.name,
            want.disabled != cur.disabled ? (want.disabled ? "disabled" : "enabled") : "",
            want.view != cur.view ? (want.view == 2 ? " (view enabled)" : " (view disabled)") : "");
        if (fromGuest) Log("triggers: (player %u's own script changed %s; applied on the host for every copy)", from, e.name);
    }
}
void UpdateTrigState() {
    static DWORD last = 0, lastFull = 0;
    const DWORD now = GetTickCount();
    if (!IsNetActive() || ModesAny() || now - last < 1000) return;
    last = now;
    const std::string map = CurrentMapName();
    if (map.empty()) return;
    if (g_trigLevel != LevelKey()) TrigLevelCheck(), lastFull = now;
    RetryLateTriggers();
    const bool host = IsHost();
    const bool full = host && now - lastFull > 30000;
    if (full) lastFull = now;
    const std::string pre = map + ".";
    std::vector<uint8_t> out(32, 0);
    if (map.size() > 31) {  // bound wire strings: never a cut map
        LogWireSkip("trigger state map", map);
        return;
    }
    memcpy(out.data(), map.c_str(), map.size());
    auto flush = [&] {
        if (out.size() > 32) SendMsg(kMsgTrigState, out.data(), out.size(), host ? kToAll : kToHost);
        out.resize(32);
    };
    // Trigger paths cached per actor (building ~4000 paths each second was most of a 3-7 ms frame, round 10); the
    // cache goes with the level (triggers are placed in the level: their addresses are not reused within it).
    static std::unordered_map<void*, std::string> pathOf;
    static std::string pathLevel;
    if (pathLevel != LevelKey() || pathOf.size() > 20000) pathOf.clear(), pathLevel = LevelKey();
    for (void* t : FindObjectsOfClass("Trigger", "", 4000)) {
        auto pc = pathOf.find(t);
        if (pc == pathOf.end()) pc = pathOf.emplace(t, ObjectPath(t)).first;
        const std::string& path = pc->second;
        if (path.compare(0, pre.size(), pre) != 0 || path.size() - pre.size() >= 48) continue;
        const TrigFlags f = ReadFlags(t);
        if (f.disabled < 0) continue;
        auto it = g_trigSeen.find(t);
        const bool changed = it == g_trigSeen.end() ? false : it->second != f;  // first sight: the level's own state
        g_trigSeen[t] = f;
        if (changed && !host) g_trigLocalAt[t] = now;
        if (!changed && !full) continue;
        TrigStateEntry e{};
        if (!wire::Put(e.name, path.c_str() + pre.size())) {  // never a cut trigger name
            LogWireSkip("trigger state name", path);
            continue;
        }
        e.disabled = static_cast<uint8_t>(f.disabled);
        e.view = static_cast<uint8_t>(f.view);
        const size_t at = out.size();
        out.resize(at + sizeof(e));
        memcpy(out.data() + at, &e, sizeof(e));
        if (out.size() + sizeof(e) > 1000) flush();
        if (changed)
            Log("triggers: %s now %s%s here -> sent%s", path.c_str(), f.disabled ? "disabled" : "enabled",
                f.view ? (f.view == 2 ? " (view enabled)" : " (view disabled)") : "", host ? "" : " to the host (my own script)");
    }
    flush();
}
// ---- Story scripts started by a player's own action (message 99). A level Script starts from a Message its
// dispatcher sends to every script (Script.onMessage -> execute(msg) -> state ExecuteScript runs the actions). Many of
// those messages come only from the local player's own action, so the script runs only on that player's copy: a
// purchase or pickup (MessageReceivedInventory: Education Script700 'QuestLine_BuyIncinerate' and Script704
// 'NAR_BuyIncinerate' after the Garden buy), a keypad code, a look, a Telekinesis pull, a map region, a Little Sister
// adopted or saved, a photo. Their world effects (collision, resistance sets, show/hide, Vita-Chambers, doors, other
// scripts, spawns) then never happened on the other copies (12-26 Education: the host and g2 kept the Big Sister
// doorway blockers and the unmeltable door ice after g1's buy).
//   - When such a script starts here by itself and holds a world action (here or in a script it runs, 3 deep), it is
//     sent to the host. The host runs it once (if it has not run here) and sends it to every guest; each copy that
//     has not run it runs it once (by path, Script.execute with the script's own message filter as the message, so
//     waits and nested actions run as the game runs them). Once per script per session.
//   - On a copy that runs it for another player, the actions that belong to the player who did it are switched off
//     for that run (Action.bIsEnabled, put back when the script and the scripts it started are done): items, ADAM,
//     plasmids, stats, achievements, quests on guests (the host runs them: it is the quest authority), HUD, training messages, input, the camera.
//     A run that holds a level change or game end is never mirrored.
//   - A later run on a copy that already has the world part (every player buys Incinerate) runs with the world
//     actions switched off: its player still gets its own part, the world part does not happen twice.
//   - Spawns go through rep's matching like any script's (one host enemy; a guest's own spawn is matched and hidden).
// Normal co-op sync: no test path, no stats change.
constexpr uint8_t kMsgStoryScript = 99;
struct StoryScriptMsg {
    uint8_t origin;  // player whose action started it
    char path[191];
};
// Message classes sent only to the copy of the player who did it (already-shared ones stay out: uses and hacks are
// replayed by world.cpp, Vita-Chamber revivals and Trials challenges are per player).
const char* const kPersonalMsgs[] = {
    "MessageReceivedInventory", "MessagePlayerRemovedItemFromContainer", "MessagePlayerPutItemInContainer",
    "MessagePlayerOpenedContainer", "MessagePlayerClosedContainer", "MessagePlayerUsedAbility", "MessagePlayerEquippedPlasmid",
    "MessagePlayerEquippedWeaponOrPlasmid", "MessagePlayerUnEquippedWeaponOrPlasmid", "MessagePlayerFiredWeapon",
    "MessagePlayerFiredWeaponAlternateMeleeAttack", "MessagePlayerCraftedItem", "MessagePlayerDestroyedItem",
    "MessageObjectPhotographed", "MessageResearchLevelCompleted", "MessageResearchSessionComplete",
    "MessageResearchedByPlayerForTheFirstTime", "MessagePlayerStartedUsingMachine", "MessagePlayerUsedMachine",
    "MessagePlayerFinishedUsingMachine", "MessagePlayerIsLookingAt", "MessagePlayerIsNotLookingAt",
    "MessageDoorKeypadUsed", "MessageKeypadContainerUsed",
    "MessageTelekinesisStartedPullingActor", "MessageTelekinesisStartedHoldingActor",
    "MessageTelekinesisStartedManipulatingActor", "MessageTelekinesisStartedThrowingActor", "MessageReactiveActorHitByTKObject",
    "MessagePlayerAdoptedGatherer", "MessagePlayerStartedAdoptingGatherer", "MessagePlayerSavedGatherer",
    "MessagePlayerStartedSavingGatherer", "MessagePlayerPacifiedGatherer", "MessagePlayerStartedPacifyingGatherer",
    "MessagePlayerFinishedHarvesting", "MessagePlayerStartedHarvesting", "MessagePlayerDeployedGatherer",
    "MessageScoutPlasmidModeExited", "MessageHitByDaddyDash"};
// Not in the list: MessagePlayerChangedMapUIRegion. Its scripts are per-player visibility and streaming (Education
// Script319 'Moment_RideSceneVisibility', HideOrShowActor by region, 12-27 00:06): mirrored, every copy's own later
// region changes ran with its world actions off, so its scene actors stayed as the first player's region left them.
// Shared world state: what makes a script worth mirroring, and what a repeat run here leaves out.
const char* const kWorldActions[] = {
    "ActionChangeCollision", "ActionChangeResistanceSet", "ActionHideOrShowActor", "ActionActivateResurrectionStation",
    "ActionDisableOrEnableResurrectionStation", "ActionSetProperty", "ActionOpenDoor", "ActionCloseDoor", "ActionUnlockDoor",
    "ActionLockDoor", "ActionOpenDoorUsingButton", "ActionSetDoorBrokenState", "ActionSpawnAI", "ActionSpawnActor",
    "ActionSpawnActorAtActorLocation", "ActionSpawnReactiveActor", "ActionSpawnLinkedGathererAndProtector",
    "ActionSpawnSecurityBot", "ActionSpawnTurret", "ActionDestroyActor", "ActionDestroyAIs", "ActionTriggerReactiveActor",
    "ActionPlayAnimation", "ActionTranslateMover", "ActionResumeMover", "ActionStopMover",
    "ActionEnableOrDisableCascadingWaterVolume", "ActionEnableOrDisableDamageVolume", "ActionDisableOrEnableMachine",
    "ActionSendTriggerMessage", "ActionChangeStaticMesh", "ActionChangeSkinAtIndex", "ActionSetLightProperties",
    "ActionChangePressure", "ActionManipulateSpawnZoneRepopulation", "ActionSetSpawnerRepopulationState", "ActionSetAIState",
    "ActionPostMovementGoal", "ActionRemoveGoal", "ActionSetScriptControl", "ActionAttackTarget", "ActionToggleAIAttacking",
    "ActionSetScriptedBigSisterExists", "ActionUnlockBathysphereDestination", "ActionApplyImpulse",
    "ActionTriggerHavokForceActor", "ActionEnableOrDisableHavokForceActor", "ActionFreezeHavokActor", "ActionDealDamage",
    "ActionDealDamageInRadius", "ActionSetPawnHealth", "ActionSetMaterialSwitchIndex", "ActionTriggerMaterials"};
// The player's own part: off on a copy that runs the script for another player.
const char* const kPersonalActions[] = {
    "ActionAwardAchievement", "ActionGiveItemsToPlayer", "ActionRemoveItemsFromPlayer", "ActionRemoveAvailablePlasmid",
    "ActionRemoveAvailableHoldable", "ActionEquipPlasmid", "ActionEquipWeapon", "ActionUnEquipAllPlasmids",
    "ActionUnEquipAllWeapons", "ActionReEquipAllWeapons", "ActionSwitchToWeaponBeforeCameraOrSomeOtherWeapon",
    "ActionReadyAbility", "ActionGrantTrialsADAM", "ActionModifyStat", "ActionAddWeaponStat", "ActionShockInventory",
    "ActionFilterItem", "ActionPlaceItemInContainer", "ActionPlaceItemInContainerSlot", "ActionRemoveItemFromContainer",
    "ActionRemoveItemFromContainerSlot", "ActionClearContainer", "ActionSpawnPickup", "ActionAddOrRemovePlayerFlashlight",
    "ActionDisableOrEnablePlasmids", "ActionSetPlasmidSlotLockedState", "ActionSetHUDDisplayState", "ActionEnableADAMCounter",
    "ActionExitAdoptionState", "ActionChangeAdoptionAnimations", "ActionResetAdoptionAnimations",
    "ActionSetAdoptionAmbushTime", "ActionDisablePlayerCrouch", "ActionDisablePlayerMovement", "ActionForcePlayerCrouch",
    "ActionForcePlayerMove", "ActionChangePlayerLimitedLook", "ActionAttachPlayerViewToActor",
    "ActionEnableBathysphereModeForPlayer", "ActionShowBathysphereUI", "ActionSetPlayerInvincibility",
    "ActionSetPlayerTakeDamageButDoNotDie", "ActionStartLittleSisterMode", "ActionStopLittleSisterMode",
    "ActionShowTrainingMessage", "ActionClearTrainingMessage", "ActionEnableOrDisableTrainingMessages", "ActionSetTipPriority",
    "ActionShowManualEntry", "ActionActivateChoiceUI", "ActionOpenMenu", "ActionPlayMovie", "ActionStopMovie",
    "ActionCinematicEnter", "ActionCinematicExit", "ActionCinematicFadeView", "ActionSlowTime", "ActionSetOrUnsetInputContext",
    "ActionSetDefaultInputContext", "ActionPlayScriptedHandAnimation", "ActionStartScriptedHandAnimationSequence",
    "ActionStopScriptedHandAnimationSequence", "ActionApplyScriptedHandAttachment", "ActionRemoveScriptedHandAttachment",
    "ActionApplyScriptedGathererAttachment", "ActionRemoveScriptedGathererAttachment", "ActionPlayScriptedGathererAnimation",
    "ActionTelekinesisDropObject", "ActionTeleportPawnToLocation", "ActionTeleportPawnToRelativeLocation", "ActionAutoSave",
    "ActionEnableOrDisableLevelSaving", "ActionEnableOrDisableLevelSwitching", "ActionCanChangeLevel",
    "ActionRunConsoleCommand", "ActionKillQueuedLogs", "ActionWaitForQuestLogToFinish", "ActionPlayHUD", "ActionStopHUD",
    "ActionDisplayMapHUDRegion", "ActionShowMapHUDMessages", "ActionHideAllMessagesButSubtitles",
    "ActionSuppressAmbushUIElements", "ActionSetPhotoReticuleGood", "ActionModifyConceptKnowledge",
    "ActionSetConceptKnowledge", "ActionDisableOrEnableConcept", "ActionSetForceResearchLevelCompletionForTrackNextSession",
    "ActionDisableOrEnableAdaptiveDifficulty", "ActionSetTrialsMultiplier", "ActionCompleteQuest", "ActionInitiateQuest",
    "ActionFailQuest", "ActionReplaceQuest", "ActionCompleteQuestObjective", "ActionUnCompleteQuestObjective",
    "ActionToggleQuestVisibility", "ActionPrintClientMessage", "ActionDisplayOnScreenDebugMessage",
    // the player's own sound: mix states (muffled, underwater, scare stings), engine parameters, volume fades, the area's
    // background sound set (12-27 review of the 569 mirrored scripts: 19 ClearMixState, 9 EnableMixState, 5
    // SetAudioEngineParameter, 3 FadeVolumeOverride, 2 SwitchBGSoundSets)
    "ActionClearMixState", "ActionEnableMixState", "ActionClearAllMixStates", "ActionEnableOrDisableMixStateActor",
    "ActionSetAudioEngineParameter", "ActionFadeVolumeOverride", "ActionSwitchBGSoundSets"};
// Quest steps (in kPersonalActions for guests): kept on in the host's run for a guest.
const char* const kQuestActions[] = {"ActionCompleteQuest", "ActionInitiateQuest", "ActionFailQuest", "ActionReplaceQuest",
                                     "ActionCompleteQuestObjective", "ActionUnCompleteQuestObjective",
                                     "ActionToggleQuestVisibility"};
// Never run for another player: the whole script stays on its own copy.
const char* const kNeverMirror[] = {"ActionChangeLevel", "ActionEndGame", "ActionReturnToMainMenu", "ActionEndTrialMatch"};

bool InList(const std::string& s, const char* const* list, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (s == list[i]) return true;
    return false;
}
#define IN_LIST(s, l) InList((s), (l), sizeof(l) / sizeof((l)[0]))

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}
std::string LabelOf(const void* o) {
    const int off = o ? CheckedPropOffset(o, "Label", "NameProperty", 8) : -1;
    return off >= 0 ? NameEntryText(*reinterpret_cast<const FNameValue*>(static_cast<const uint8_t*>(o) + off)) : "";
}
std::string NameProp(const void* o, const char* n) {
    const int off = o ? CheckedPropOffset(o, n, "NameProperty", 8) : -1;
    return off >= 0 ? NameEntryText(*reinterpret_cast<const FNameValue*>(static_cast<const uint8_t*>(o) + off)) : "";
}

// Per-level index: every level Action by its parentScript (nested If / Sequence actions included), scripts by Label.
std::string g_ssLevel;
std::map<void*, std::vector<void*>> g_actsOf;
std::map<std::string, std::vector<void*>> g_scriptsByLabel;
std::map<std::string, void*> g_scriptByPath;
bool g_ssIndexed = false;
void SsIndex() {
    if (g_ssIndexed) return;
    g_ssIndexed = true;
    for (void* a : FindObjectsOfClass("Action", "", 300000))
        if (void* sc = GetObjectProp(a, "parentScript")) g_actsOf[sc].push_back(a);
    for (void* sc : FindObjectsOfClass("Script", "", 40000)) {
        g_scriptByPath[ObjectPath(sc)] = sc;
        const std::string l = LabelOf(sc);
        if (!l.empty() && l != "None") g_scriptsByLabel[Lower(l)].push_back(sc);
    }
    Log("storyscript: indexed %u scripts with actions, %u scripts", static_cast<unsigned>(g_actsOf.size()),
        static_cast<unsigned>(g_scriptByPath.size()));
}
std::vector<void*> ChildScripts(void* sc, void* execAction) {
    std::vector<void*> out;
    const std::string t = NameProp(execAction, "targetScript");
    auto it = t.empty() ? g_scriptsByLabel.end() : g_scriptsByLabel.find(Lower(t));
    if (it != g_scriptsByLabel.end())
        for (void* s2 : it->second)
            if (s2 != sc) out.push_back(s2);
    return out;
}
struct ScriptInfo {
    bool worthy = false, never = false;
    bool visOnly = true;     // every world action (3 deep) is a show/hide: per-player presentation
    bool lookPres = true;    // every world action (3 deep) is a look scare's presentation (kLookPresentation)
    bool selfOff = false;    // the script turns a script off (runs once): not repeatable
    bool selfDisables = false;  // the script sets its own enabled property (SetProperty <own label> enabled): runs once
    std::string why;
};
// Presentation only: what one player sees (show/hide, lights, skins, materials). A repeatable script of only these is
// never mirrored.
const char* const kPresentationActions[] = {"ActionHideOrShowActor", "ActionSetLightProperties", "ActionChangeSkinAtIndex",
                                            "ActionSetMaterialSwitchIndex", "ActionTriggerMaterials"};
// A look scare (MessagePlayerIsLookingAt / IsNotLookingAt: Gallery Script324 'SawShadowDude', Ghetto Script502
// 'FlashlightFlicker1Script', Gulag Script208-213 'DoorBulge', RedLight Script913/914 water sprays) is for the player who
// looked: run for the others it played where they were not looking, and their own look later found it spent. Scripts
// started by a look whose world actions are all of these stay per player.
const char* const kLookPresentation[] = {"ActionHideOrShowActor", "ActionSetLightProperties", "ActionChangeSkinAtIndex",
                                         "ActionSetMaterialSwitchIndex", "ActionTriggerMaterials", "ActionPlayAnimation"};
std::map<void*, ScriptInfo> g_infoCache;
ScriptInfo Inspect(void* sc, int depth = 0) {
    if (depth == 0) {
        auto it = g_infoCache.find(sc);
        if (it != g_infoCache.end()) return it->second;
    }
    ScriptInfo r;
    if (depth > 3) return r;
    for (void* a : g_actsOf[sc]) {
        const std::string cn = ClassName(a);
        if (IN_LIST(cn, kNeverMirror)) r.never = true, r.why = cn;
        if (IN_LIST(cn, kWorldActions) && !r.worthy) r.worthy = true, r.why = cn;
        if (IN_LIST(cn, kWorldActions) && !IN_LIST(cn, kPresentationActions)) r.visOnly = false;
        if (IN_LIST(cn, kWorldActions) && !IN_LIST(cn, kLookPresentation)) r.lookPres = false;
        if (cn.find("Script") != std::string::npos && (cn.find("Disable") != std::string::npos || cn.find("Enable") != std::string::npos))
            r.selfOff = true;
        if (depth == 0 && cn == "ActionSetProperty" && _stricmp(NameProp(a, "Property").c_str(), "enabled") == 0) {
            const std::string own = LabelOf(sc), obj = NameProp(a, "Object");
            if (!own.empty() && own != "None" && _stricmp(obj.c_str(), own.c_str()) == 0) r.selfDisables = r.selfOff = true;
        }
        if (cn.find("ExecuteScript") != std::string::npos)
            for (void* s2 : ChildScripts(sc, a)) {
                const ScriptInfo c = Inspect(s2, depth + 1);
                r.never |= c.never;
                if (c.worthy) r.visOnly &= c.visOnly, r.lookPres &= c.lookPres;
                if (c.worthy && !r.worthy) r.worthy = true, r.why = LabelOf(s2) + ">" + c.why;
            }
    }
    // A repeatable script that only shows or hides actors is per-player presentation: never mirrored.
    if (depth == 0 && r.worthy && r.visOnly && !r.selfOff && !r.never) r.never = true, r.why = "repeatable show/hide only";
    if (depth == 0) g_infoCache[sc] = r;
    return r;
}

// Actions switched off for one run, put back when its scripts are done.
struct Switched {
    std::vector<void*> actions;
    std::vector<void*> scripts;
    DWORD at;
    std::string what;
};
std::vector<Switched> g_switched;
void SwitchOff(Switched& s, void* a) {
    if (GetBoolProp(a, "bIsEnabled") == 1 && SetBoolProp(a, "bIsEnabled", false)) s.actions.push_back(a);
}
// For another player's run: the player's own actions off, in the script and the world scripts it runs.
void PrepareMirror(Switched& s, void* sc, int depth = 0) {
    if (depth > 3 || std::find(s.scripts.begin(), s.scripts.end(), sc) != s.scripts.end()) return;
    s.scripts.push_back(sc);
    for (void* a : g_actsOf[sc]) {
        const std::string cn = ClassName(a);
        if (IN_LIST(cn, kPersonalActions)) {
            // The host is the quest authority: a guest's quest step in a story script runs here (Eden 12-30 21:40:
            // g1's look ran Script409 'SCRIPT_EleanorOffersPlasmid', whose InitiateQuest
            // EDN_PickUpSummonBigSisterPlasmid was switched off here, and the host never started the quest). Quest sync
            // then brings every guest along; on a guest, another player's quest steps stay off (they come from the host).
            if (IsHost() && IN_LIST(cn, kQuestActions)) continue;
            SwitchOff(s, a);
        } else if (cn.find("ExecuteScript") != std::string::npos) {
            bool any = false;
            for (void* s2 : ChildScripts(sc, a))
                if (Inspect(s2).worthy) any = true, PrepareMirror(s, s2, depth + 1);
            if (!any) SwitchOff(s, a);  // a script of only the player's own things (GotAlcohol_Common)
        }
    }
}
// Played on this copy with the first run (for another player) already: a voice line, music or effect, and the waits on
// them. A repeat run plays them again (Education Script704 'NAR_BuyIncinerate': Sinclair's line once per buyer, on
// every copy), so they are off for it too.
const char* const kHeardActions[] = {"ActionPlayEffect", "ActionPlayEffectAndWaitForStart", "ActionAISpeech",
                                     "ActionWaitForEffectEventToFinish", "ActionWaitForEffectEventToBegin",
                                     "ActionWaitForCriticalMessageStart"};
// For a repeat run here: the world actions and what was heard here off (they ran here already), the player's own part on.
void PrepareRepeat(Switched& s, void* sc) {
    s.scripts.push_back(sc);
    for (void* a : g_actsOf[sc]) {
        const std::string cn = ClassName(a);
        if (IN_LIST(cn, kWorldActions) || IN_LIST(cn, kHeardActions)) {
            SwitchOff(s, a);
        } else if (cn.find("ExecuteScript") != std::string::npos) {
            for (void* s2 : ChildScripts(sc, a))
                if (Inspect(s2).worthy) {
                    SwitchOff(s, a);
                    break;
                }
        }
    }
}
void RestoreSwitched(bool all) {
    const DWORD now = GetTickCount();
    for (size_t i = 0; i < g_switched.size();) {
        Switched& s = g_switched[i];
        bool busy = now - s.at < 3000;
        for (void* sc : s.scripts) busy |= GetBoolProp(sc, "bIsExecuting") == 1;
        if (!all && busy && now - s.at < 600000) {
            ++i;
            continue;
        }
        if (!all)
            for (void* a : s.actions) SetBoolProp(a, "bIsEnabled", true);
        Log("storyscript: %s done, %u actions back on%s", s.what.c_str(), static_cast<unsigned>(s.actions.size()),
            all ? " (level gone: dropped)" : "");
        g_switched.erase(g_switched.begin() + static_cast<long>(i));
    }
}

// Script.execute calls per script since the level loaded (the bot's purchase checks whether the game's own dispatch
// reached a script)
std::map<void*, unsigned> g_execCount;
std::set<std::string> g_ranHere;    // world part ran on this copy (level key | path): only scripts that really ran here
std::set<std::string> g_mirroredHere;  // ran here for another player, no own run since (level key | path)
std::set<std::string> g_skipHere;   // another player's script not run here (disabled here / never mirrored): no repeat rule
std::string RanKey(const std::string& path) { return LevelKey() + "|" + path; }
std::set<std::string> g_hostSent;   // host: sent to the guests
struct PendingRun {
    std::string path;
    uint8_t origin;
    DWORD since;
};
std::vector<PendingRun> g_pending;  // waits for the script to be free (bIsExecuting) or loaded
bool g_inMirror = false;
void* g_hookedExecute = nullptr;
wire::KeypadRunGate g_keypadGate;
wire::EnterBudget g_enterBudget(32);  // host: a peer's relayed run-once trigger enters per level  // host: a peer's coded keypad runs (once for the right code, wrong codes capped)

// Reaction sources (NoteReactSource): what each player used or broke lately, by label and place.
struct ReactSource {
    uint8_t peer;
    std::string label;
    FVector at;
    DWORD t;
};
std::vector<ReactSource> g_reactSrc;
wire::EnterBudget g_reactBudget(48);  // host: a peer's mirrored reaction scripts per level
constexpr DWORD kReactWindowMs = 15000;
// The source of a reaction script the player `peer` started: a recent use or break of an actor whose label starts it.
const ReactSource* RecentReactSource(uint8_t peer, void* sc) {
    const std::vector<std::string> by = ScriptTriggeredBy(sc);
    const DWORD now = GetTickCount();
    for (auto it = g_reactSrc.rbegin(); it != g_reactSrc.rend(); ++it) {
        if (it->peer != peer || now - it->t > kReactWindowMs) continue;
        for (const std::string& b : by)
            if (_stricmp(b.c_str(), it->label.c_str()) == 0) return &*it;
    }
    return nullptr;
}
void SsLevelCheck() {
    const std::string k = LevelKey();
    if (k == g_ssLevel) return;
    g_reactSrc.clear();
    g_reactBudget.Reset();
    if (!g_switched.empty()) RestoreSwitched(true);
    g_ssLevel = k, g_ssIndexed = false, g_actsOf.clear(), g_scriptsByLabel.clear(), g_scriptByPath.clear(), g_infoCache.clear();
    g_execCount.clear();
    g_hookedExecute = nullptr;
    g_keypadGate.Reset();
    g_enterBudget.Reset();
}

// Runs another player's script here. false = try again later.
bool RunMirror(const std::string& path, uint8_t origin) {
    if (g_ranHere.count(RanKey(path)) || g_skipHere.count(RanKey(path))) return true;
    SsIndex();
    std::string code, door;
    const std::string base = wire::SplitKeypadKey(path, code, door);
    auto it = g_scriptByPath.find(base);
    if (it == g_scriptByPath.end() || !ObjectInGObjects(it->second)) return false;
    void* sc = it->second;
    const std::string lbl = LabelOf(sc);
    if (GetBoolProp(sc, "enabled") != 1) {
        g_skipHere.insert(RanKey(path));
        Log("storyscript: %s '%s' from player %u: disabled here (ran already or the story turned it off): not run", path.c_str(),
            lbl.c_str(), origin);
        return true;
    }
    if (GetBoolProp(sc, "bIsExecuting") == 1) return false;
    const ScriptInfo info = Inspect(sc);
    if (info.never) {
        g_skipHere.insert(RanKey(path));
        Log("storyscript: %s '%s' holds %s: not run for another player", path.c_str(), lbl.c_str(), info.why.c_str());
        return true;
    }
    Switched s;
    s.at = GetTickCount();
    s.what = "run of " + path + " '" + lbl + "' for player " + std::to_string(origin);
    PrepareMirror(s, sc);
    void* filter = GetObjectProp(sc, "messageFilter");
    bool ok;
    g_inMirror = true;
    void* keypadMsg = nullptr;
    if (!code.empty() && FunctionParmsSize(sc, L"execute") == 4)  // the code the player entered (the script tests it)
        keypadMsg = MakeKeypadMessage(filter && IsA(filter, "MessageDoorKeypadUsed") ? filter : nullptr, sc, code, door);
    if (keypadMsg) {
        void* parm = keypadMsg;
        ok = CallFunction(sc, L"execute", &parm, sizeof(parm));
    } else if (filter && IsA(filter, "Message") && FunctionParmsSize(sc, L"execute") == 4) {
        void* parm = filter;  // execute copies the message's properties: the filter's item class, label, amount
        ok = CallFunction(sc, L"execute", &parm, sizeof(parm));
    } else {
        ok = CallFunction(sc, L"executeFromExec", nullptr, 0);
    }
    g_inMirror = false;
    g_ranHere.insert(RanKey(path));
    g_mirroredHere.insert(RanKey(path));
    Log("storyscript: ran %s '%s' for player %u (%s) -> %d, %u of the player's own actions off for it", path.c_str(), lbl.c_str(),
        origin, keypadMsg ? "MessageDoorKeypadUsed with the player's code" : filter ? ClassName(filter).c_str() : "no message", ok,
        static_cast<unsigned>(s.actions.size()));
    g_switched.push_back(std::move(s));
    return true;
}
void QueueOrRun(const std::string& path, uint8_t origin) {
    if (RunMirror(path, origin)) return;
    if (g_pending.size() >= 64) {  // a bounded queue: the oldest waits are dropped
        static DWORD said = 0;
        if (GetTickCount() - said > 5000) said = GetTickCount(), Log("storyscript: 64 runs waiting: the oldest dropped");
        g_pending.erase(g_pending.begin());
    }
    g_pending.push_back({path, origin, GetTickCount()});
}
void HostShare(const std::string& path, uint8_t origin) {
    if (g_hostSent.size() >= 4096) return;  // bounded (cleared per level); a level runs a few hundred
    if (!g_hostSent.insert(RanKey(path)).second) return;
    StoryScriptMsg m{};
    m.origin = origin;
    if (!wire::Put(m.path, path)) {  // bound wire strings: never a cut script path
        LogWireSkip("story script path", path);
        return;
    }
    SendMsg(kMsgStoryScript, &m, sizeof(m), kToAll);
}

// Script.execute(msg): a script accepted a message on this copy.
bool OnScriptExecute(void* sc, void* func, void* parms) {
    // Inside a replay of another player's use (world.cpp, ScopedNoScriptHooks): only a reaction run is recorded here.
    const bool quiet = ScriptHookSuppressDepth() > 0;
    if (func && !g_inMirror && !quiet) ++g_execCount[sc];  // func is null for NoteMyStoryScript (no real execute)
    if (g_inMirror || !parms || !IsNetActive() || ModesAny()) return false;
    void* msg = *static_cast<void**>(parms);
    if (!msg || !ObjectInGObjects(msg)) return false;
    const std::string mc = ClassName(msg);
    // A guest's enter of a repeatable radius (MaxEnterCount -1: never forwarded) whose script turns itself off: Gallery
    // Script512 'MeetStanley' (NearControlBoothTR) runs TurnOnBigDaddyScenes (the three Little Sister pairs), which ran
    // on the guest only (12-30 19:18). Sent like a personal message; the host's run turns it off there too.
    const bool onceEnter = mc == "MessageTriggerEnter" && !IsHost();
    // A reaction (MessageRAReacted: a switch pulled, a destructible broken). The use or break is replayed on every copy,
    // but the replay did not always react there: Gulag's release lever Switch18 (DockClamp), pulled by g1 (12-31
    // 02:54), ran Script642 'DockClampScript' on g1 only, so the host's DockTube pipes kept InvulnerableResistanceSet
    // and GUL_DestroyPipes could not end there. A guest's own reaction script with a world action goes to the host like
    // a personal one (checked there: that guest used or broke the actor that starts it); every copy records its own
    // runs, so a mirror never runs one twice. The host's own reactions are not sent (its uses replay as before).
    const bool reacted = mc == "MessageRAReacted";
    if (!IN_LIST(mc, kPersonalMsgs) && !onceEnter && !reacted) return false;
    if (quiet && !reacted) return false;
    SsIndex();
    const ScriptInfo info = Inspect(sc);
    if (!info.worthy || info.never) return false;
    if (onceEnter && !info.selfDisables) return false;
    if (info.lookPres && (mc == "MessagePlayerIsLookingAt" || mc == "MessagePlayerIsNotLookingAt")) {
        static std::set<void*> told;
        if (told.insert(sc).second)
            Log("storyscript: %s '%s' (%s): a look's presentation only, stays mine", ObjectPath(sc).c_str(), LabelOf(sc).c_str(), mc.c_str());
        return false;
    }
    std::string path = ObjectPath(sc);
    if (mc == "MessageDoorKeypadUsed") {  // once per code entered (SplitKeypadKey)
        const std::string code = KeypadMessageCode(msg);
        const std::string door = NameProp(msg, "DoorLabel");
        std::string c2, d2;
        if (!code.empty()) {
            const std::string key = path + "#" + code + "#" + door;
            wire::SplitKeypadKey(key, c2, d2);
            if (!c2.empty()) path = key;
            // the host's own right code counts too: no peer replays that outcome after it
            if (!c2.empty() && IsHost() && code == KeypadScriptCode(sc)) g_keypadGate.Allow(LocalPlayerId(), ObjectPath(sc), true, GetTickCount());
        }
    }
    // The repeat rule is for this copy's first own run after it ran the script for another player (every player buys
    // Incinerate: the world part happened here with the first buyer's run). A script this copy started itself and runs
    // again is the game's own repeat and runs whole (Script319 ran with its world actions off on the copy that
    // started it, 12-27 00:06); a skipped one (disabled here, never mirrored) never counts as run.
    if (g_ranHere.count(RanKey(path)) && !g_mirroredHere.erase(RanKey(path))) return false;
    if (g_ranHere.count(RanKey(path))) {
        Switched s;
        s.at = GetTickCount();
        s.what = "repeat of " + path + " '" + LabelOf(sc) + "'";
        PrepareRepeat(s, sc);
        Log("storyscript: %s '%s' runs again here (%s): its world part ran here already, %u world actions off for it", path.c_str(),
            LabelOf(sc).c_str(), mc.c_str(), static_cast<unsigned>(s.actions.size()));
        g_switched.push_back(std::move(s));
        return false;
    }
    g_ranHere.insert(RanKey(path));
    if (reacted && (quiet || IsHost() || !RecentReactSource(LocalPlayerId(), sc))) {
        Log("storyscript: %s '%s' ran here on a reaction (world: %s): recorded, not sent", path.c_str(), LabelOf(sc).c_str(), info.why.c_str());
        return false;
    }
    Log("storyscript: %s '%s' started here by my %s (world: %s) -> %s", path.c_str(), LabelOf(sc).c_str(), mc.c_str(),
        info.why.c_str(), IsHost() ? "sent to the guests" : "sent to the host");
    if (IsHost()) {
        HostShare(path, LocalPlayerId());
    } else {
        StoryScriptMsg m{};
        m.origin = LocalPlayerId();
        if (wire::Put(m.path, path)) SendMsg(kMsgStoryScript, &m, sizeof(m), kToHost);
        else LogWireSkip("story script path", path);  // never a cut script path
    }
    return false;
}
// Host: a peer's run-once trigger-enter script (MessageTriggerEnter; not a personal message) runs only if it is a level
// script that turns itself off, the peer is at one of its triggers (its replicated place, 400 uu slack) and within its
// budget (32 a level). It then runs once like any story script (g_ranHere, and its own enabled=false).
bool EnterFromPlausible(uint8_t from, void* sc, const std::string& path) {
    const ScriptInfo info = Inspect(sc);
    const char* why = nullptr;
    if (!info.worthy || info.never || !info.selfDisables) why = "not a run-once trigger script";
    FVector at{};
    bool have = false;
    for (const PlayerState& r : RemotePlayers())
        if (r.id == from) at = r.location, have = true;
    if (!why && !have) why = "no place for that player";
    bool atTrigger = false;
    if (!why) {
        const std::vector<std::string> by = ScriptTriggeredBy(sc);
        const std::string pre = CurrentMapName() + ".";
        for (const char* cls : {"TriggerRadius", "TriggerVolume"})
            for (void* t : FindObjectsOfClass(cls, "", 4000)) {
                if (atTrigger || _strnicmp(ObjectPath(t).c_str(), pre.c_str(), pre.size()) != 0) continue;
                const std::string lb = LabelOf(t);
                bool mine = false;
                for (const std::string& b : by) mine |= _stricmp(b.c_str(), lb.c_str()) == 0;
                if (!mine) continue;
                const FVector tl = ActorLocation(t);
                float rad = 0.f, hh = 0.f;
                if (IsA(t, "TriggerRadius")) {
                    const int ro = CheckedPropOffset(t, "CollisionRadius", "FloatProperty", 4);
                    const int ho = CheckedPropOffset(t, "CollisionHeight", "FloatProperty", 4);
                    if (ro >= 0) rad = *reinterpret_cast<const float*>(static_cast<const uint8_t*>(t) + ro);
                    if (ho >= 0) hh = *reinterpret_cast<const float*>(static_cast<const uint8_t*>(t) + ho);
                }
                atTrigger = wire::WithinTrigger(at.X - tl.X, at.Y - tl.Y, at.Z - tl.Z, rad, hh, rad > 0.f ? 400.f : 1500.f);
            }
        if (!atTrigger) why = "that player is not at its trigger";
    }
    if (!why && !g_enterBudget.Allow(from)) why = "over the trigger-enter budget for this level";
    if (why) Log("storyscript: player %u's trigger-enter %s: refused (%s)", from, path.c_str(), why);
    return why == nullptr;
}
void OnStoryScriptMsg(uint8_t from, const uint8_t* d, size_t n) {
    if (n < sizeof(StoryScriptMsg) || ModesAny()) return;
    StoryScriptMsg m;
    memcpy(&m, d, sizeof(m));
    if (!wire::Terminated(m.path)) return;
    const std::string path = m.path;
    SsLevelCheck();
    if (IsHost()) {
        if (from == 0) return;
        static std::map<uint8_t, std::pair<DWORD, int>> rate;  // at most 20 a second per player
        auto& r = rate[from];
        if (GetTickCount() - r.first >= 1000) r = {GetTickCount(), 0};
        if (++r.second > 20) return;
        std::string code, door;
        const std::string base = wire::SplitKeypadKey(path, code, door);
        if (base != path) {  // a keypad run with a code: the script must be here and the gate must let it through
            if (code.empty()) return;
            SsIndex();
            auto it = g_scriptByPath.find(base);
            if (it == g_scriptByPath.end() || !ObjectInGObjects(it->second)) return;
            const bool right = code == KeypadScriptCode(it->second);
            if (!g_keypadGate.Allow(from, base, right, GetTickCount())) {
                Log("storyscript: player %u's keypad run of %s (%s code): refused (once per level for the right code; wrong codes capped)",
                    from, base.c_str(), right ? "right" : "wrong");
                return;
            }
        }
        if (base == path) {  // a guest's trigger-enter script (OnScriptExecute onceEnter): only a real one, from where it is
            SsIndex();
            auto it = g_scriptByPath.find(path);
            void* sc = it != g_scriptByPath.end() && ObjectInGObjects(it->second) ? it->second : nullptr;
            void* smc = sc ? GetObjectProp(sc, "scriptMessageClass") : nullptr;
            if (smc && ObjectName(smc) == "MessageTriggerEnter" && !EnterFromPlausible(from, sc, path)) return;
            // A guest's reaction script: that guest used or broke (replayed here) the actor that starts it lately, it is
            // near that actor, and within its budget.
            if (smc && ObjectName(smc) == "MessageRAReacted") {
                // Its actor: the one that guest's replayed use or break named, else (a use that is not replayed) the
                // level's reactive actor with a label that starts it.
                const ReactSource* src = RecentReactSource(from, sc);
                std::vector<FVector> places;
                if (src) places.push_back(src->at);
                if (places.empty()) {
                    const std::vector<std::string> by = ScriptTriggeredBy(sc);
                    const std::string pre = CurrentMapName() + ".";
                    for (void* a : FindObjectsOfClass("ReactiveActor", "", 20000)) {
                        if (places.size() >= 8 || ObjectPath(a).compare(0, pre.size(), pre) != 0) continue;
                        const std::string lb = LabelOf(a);
                        for (const std::string& b : by)
                            if (!lb.empty() && _stricmp(b.c_str(), lb.c_str()) == 0) places.push_back(ActorLocation(a));
                    }
                }
                const char* why = places.empty() ? "no actor here starts it" : nullptr;
                if (!why) {
                    bool inReach = false;
                    for (const PlayerState& r : RemotePlayers())
                        if (r.id == from)
                            for (const FVector& at : places)
                                inReach |= wire::BreakReachOk(r.location.X - at.X, r.location.Y - at.Y, r.location.Z - at.Z);
                    if (!inReach) why = "that player is not near its actor";
                }
                if (!why && !g_ranHere.count(RanKey(path)) && !g_reactBudget.Allow(from)) why = "over the reaction budget for this level";
                if (why) {
                    Log("storyscript: player %u's reaction %s '%s': refused (%s)", from, path.c_str(), LabelOf(sc).c_str(), why);
                    return;
                }
            }
        }
        Log("storyscript: player %u's %s%s", from, path.c_str(), g_hostSent.count(RanKey(path)) ? ": shared already" : "");
        QueueOrRun(path, from);
        HostShare(path, from);
    } else if (from == 0) {
        QueueOrRun(path, m.origin);
    }
}
void UpdateStoryScripts() {
    SsLevelCheck();
    if (!IsNetActive() || ModesAny() || g_ssLevel.empty()) return;
    if (!g_hookedExecute && EnsureScriptHook()) {
        static DWORD tried = 0;
        if (GetTickCount() - tried > 5000) {
            tried = GetTickCount();
            for (void* sc : FindObjectsOfClass("Script", "", 1))
                if (void* f = FindFunctionObject(sc, L"execute")) {
                    g_hookedExecute = f;
                    HookScriptFunctionAlways(f, &OnScriptExecute);  // a replayed use's reactions are recorded too
                    Log("storyscript: watching Script.execute %p", f);
                    SsIndex();  // once per level, here rather than at the first message
                }
        }
    }
    if (!g_switched.empty()) RestoreSwitched(false);
    for (size_t i = 0; i < g_pending.size();) {
        const PendingRun p = g_pending[i];
        if (RunMirror(p.path, p.origin)) {
            g_pending.erase(g_pending.begin() + static_cast<long>(i));
        } else if (GetTickCount() - p.since > 30000) {
            Log("storyscript: %s for player %u: not found or busy here for 30 s: dropped", p.path.c_str(), p.origin);
            g_pending.erase(g_pending.begin() + static_cast<long>(i));
        } else {
            ++i;
        }
    }
}
}  // namespace

void NoteReactSource(uint8_t peer, void* actor) {
    if (!actor) return;
    SsLevelCheck();
    const std::string l = LabelOf(actor);
    if (l.empty() || l == "None") return;
    if (g_reactSrc.size() >= 64) g_reactSrc.erase(g_reactSrc.begin());
    g_reactSrc.push_back({peer, l, ActorLocation(actor), GetTickCount()});
}

void StartTriggerSync() {
    RegisterMsgHandler(kMsgTrigger, &OnTriggerMsg);
    RegisterMsgHandler(kMsgTrigState, &OnTrigStateMsg);
    RegisterMsgHandler(kMsgStoryScript, &OnStoryScriptMsg);
}

void UpdateTriggerSync() {
    { PERF_SCOPE("trig.state"); UpdateTrigState(); }
    { PERF_SCOPE("trig.scripts"); UpdateStoryScripts(); }
    PERF_SCOPE("trig.hooks");
    static DWORD last = 0;
    static std::string level;
    const DWORD now = GetTickCount();
    if (level == LevelKey() && now - last < 5000) return;
    if (!EnsureScriptHook()) return;
    if (level != LevelKey()) level = LevelKey(), g_kindByFunc.clear(), g_appliedAt.clear(), g_firedAt.clear();
    last = now;
    // by class pointer (two ClassName strings per actor, up to 400 actors per kind, was 4-8 ms every 5 s)
    for (uint8_t k = 0; k < kNumKinds; ++k) {
        std::set<void*> seen;
        for (void* a : FindObjectsOfClass(kFns[k].cls, "", 400)) {
            void* ac = nullptr;
            memcpy(&ac, static_cast<uint8_t*>(a) + 0x30, 4);  // UObject.Class
            if (!seen.insert(ac).second) continue;
            void* f = FindFunctionObject(a, kFns[k].fn);
            if (!f || g_kindByFunc.count(f)) continue;
            g_kindByFunc[f] = k;
            HookScriptFunction(f, &OnTrigger);
            Log("triggers: watching %s.%ls %p", ClassName(a).c_str(), kFns[k].fn, f);
        }
    }
}
unsigned TriggerSentAgeMs() { return g_lastSentMs ? GetTickCount() - g_lastSentMs : 0xFFFFFFFFu; }
// The bot's gene bank buy runs a ReceivedInventory script's actions directly (autopilot RunScriptActions: execute did not
// run it), so Script.execute never sees it. The bot reports it here first, as if the script had accepted its message.
unsigned ScriptExecuteCount(void* sc) {
    auto it = g_execCount.find(sc);
    return it == g_execCount.end() ? 0 : it->second;
}
bool ScriptExecuteWatched() { return g_hookedExecute != nullptr; }
void NoteMyStoryScript(void* sc) {
    void* filter = sc ? GetObjectProp(sc, "messageFilter") : nullptr;
    if (filter && IsA(filter, "Message")) OnScriptExecute(sc, nullptr, &filter);
}
}  // namespace coop
