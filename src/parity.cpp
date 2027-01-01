// Guest parity check (message 120). The main goal of the mod is that a guest can see and do everything
// the host can. Every 5 s the host sends a summary of its story state: map, active quest, ADAM, plasmids,
// the Little Sister's state. Each guest compares it with its own state and logs "parity:" lines when they
// differ and when they match again. Those lines fill the per-level parity table (docs/progress.md).
#include "parity.h"
#include "wire_policy.h"

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "combat.h"
#include "config.h"
#include "engine.h"
#include "log.h"
#include "modes.h"
#include "net.h"
#include "world.h"
#include "wire_str.h"

namespace coop {
static std::string g_arrivalMap;  // ExpectSnapshotArrival
bool KeepPending();  // own state waits to be put back (below)

namespace {
constexpr uint8_t kMsgParity = 120;

struct ParityMsg {
    char map[32];
    char quest[96];
    int32_t adam;
    int32_t health;
    char plasmids[400];
    char sister[160];
    char sisterName[48];   // the host's Little Sister (adopted or nearest), "" if none
    FVector sisterLoc;
    uint8_t sisterCarried, sisterGathering, pad[2];
    int32_t rescued, harvested;  // Little Sisters saved / harvested so far (the group's choice)
    char weapons[200];           // "PlayerDrill PlayerRivetGun ..." (Weapons.* without the prefix) held by the player
};

template <typename T>
bool Rd(uintptr_t a, T& out) {
    __try {
        out = *reinterpret_cast<const T*>(a);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

int IntProp(void* o, const char* name) {
    const int off = o ? FindPropertyOffset(o, name) : -1;
    int v = 0;
    return off >= 0 && Rd(reinterpret_cast<uintptr_t>(o) + off, v) ? v : -1;
}

std::string Leaf(const std::string& path) {
    const size_t dot = path.find_last_of('.');
    return dot == std::string::npos ? path : path.substr(dot + 1);
}

// Guest: Little Sisters the host listed before and no longer has (rescued, harvested, gone into a vent). This copy's
// own copy of her stayed in the level after the mirrored vent choice (12-24 Gallery: "little sister differs" after
// every rescue, and 8 s after one, a script asked IsDeployPointValid of a None sister). She is hidden here, made
// non-colliding and left out of this copy's sister list. Cleared on a map change.
std::set<std::string> g_goneSisters, g_seenOnHost;
std::string g_sisterMap;

ParityMsg Collect() {
    ParityMsg m{};
    LocalPlayer p = ReadLocalPlayer();
    wire::Put(m.map, CurrentMapName());  // bound wire strings: a map that does not fit goes empty, never cut
    if (!p.pawn) return m;
    void* qm = GetObjectProp(p.pawn, "QuestManager");
    void* q = qm ? GetObjectProp(qm, "ActiveQuest") : nullptr;
    wire::Put(m.quest, q ? Leaf(ObjectPath(q)) : std::string("(none)"));
    m.adam = IntProp(p.pawn, "ADAM");
    m.health = IntProp(p.pawn, "Health");
    std::string pl;
    int count = 0;
    if (CallFunction(p.pawn, L"GetNumAvailablePlasmids", &count, sizeof(count)) && count > 0 && count < 64) {
        for (int i = 0; i < count; ++i) {
            uint8_t parms[12] = {};
            memcpy(parms, &i, 4);
            if (!CallFunction(p.pawn, L"GetAvailablePlasmidNameByIndex", parms, sizeof(parms))) continue;
            FNameValue nv;
            memcpy(&nv, parms + 4, sizeof(nv));
            const std::string nm = NameEntryText(nv);
            if (pl.size() + 1 + nm.size() >= sizeof(m.plasmids)) continue;  // whole names only, never a cut last one
            if (!pl.empty()) pl += ' ';
            pl += nm;
        }
    }
    wire::Put(m.plasmids, pl);
    void* adopted = GetObjectProp(p.pawn, "AdoptedGatherer");
    std::string s = adopted ? "adopted " + HostSisterName(adopted) : "none adopted";
    // Sorted by name: the object order differs between copies (Gallery 09:42: the same two sisters in the other order
    // were reported as "differs").
    std::vector<std::string> parts;
    for (void* g : FindObjectsOfClass("Gatherer", "", 32)) {
        if (SisterResolved(g) || IsA(g, "GathererController") || g_goneSisters.count(HostSisterName(g))) continue;
        char b[96];
        // On the guest a sister on the host's back is this copy's hidden one (parity hides her), not bIsBeingCarried.
        const int carried = GetBoolProp(g, "bIsBeingCarried") == 1 || (!IsHost() && GetBoolProp(g, "bHidden") == 1) ? 1 : 0;
        snprintf(b, sizeof(b), "; %s carried %d gathering %d", HostSisterName(g).c_str(), carried, GetBoolProp(g, "bIsGathering"));
        parts.push_back(b);
    }
    std::sort(parts.begin(), parts.end());
    for (auto& b : parts) s += b;
    // The one deliberate cut field: the summary is diagnostic, and the receiver treats a full-length one as cut
    // (OnParityMsg `complete`); the names in it are read only up to the space after each.
    strncpy_s(m.sister, s.c_str(), _TRUNCATE);
    void* sis = adopted;
    if (!sis)
        for (void* g : FindObjectsOfClass("Gatherer", "", 8))
            if (!SisterResolved(g) && !IsA(g, "GathererController") && !g_goneSisters.count(HostSisterName(g))) { sis = g; break; }
    {
        std::string w;
        for (void* h : FindObjectsOfClass("Holdable", "", 400)) {
            if (!ActorLive(h) || GetObjectProp(h, "Holder") != p.pawn) continue;
            void* cls = *reinterpret_cast<void**>(static_cast<uint8_t*>(h) + 0x30);
            const std::string cp = ObjectPath(cls);
            // Sent without the "Weapons." prefix and only whole names: the full kit with the prefix ran past the 200
            // bytes and the cut last name ("Weapons.") was given every 5 s while the weapons after it never were.
            if (cp.compare(0, 8, "Weapons.") != 0) continue;
            const std::string nm = cp.substr(8);
            if ((" " + w + " ").find(" " + nm + " ") != std::string::npos) continue;
            if (w.size() + 1 + nm.size() >= sizeof(m.weapons)) continue;
            if (!w.empty()) w += ' ';
            w += nm;
        }
        wire::Put(m.weapons, w);  // fits: whole names under the field size
    }
    m.rescued = m.harvested = -1;
    CallFunction(p.pawn, L"GetNumRescuedGatherers", &m.rescued, 4);
    CallFunction(p.pawn, L"GetNumHarvestedGatherers", &m.harvested, 4);
    if (sis) {
        wire::Put(m.sisterName, HostSisterName(sis));  // does not fit: no sister named, never a cut name
        m.sisterLoc = ActorLocation(sis);
        m.sisterCarried = GetBoolProp(sis, "bIsBeingCarried") == 1;
        m.sisterGathering = GetBoolProp(sis, "bIsGathering") == 1;
    }
    return m;
}

// Quest state sync (message 121). Quests are advanced by each copy's own events (uses, triggers,
// purchases); a purchase or a pickup that only the host made would leave the guest's quest log behind
// (18:04: the host bought Incinerate, the guest stayed on EDU_PurchaseIncinerate). The host polls every
// Quest object once a second (Active, Completed, objectives done) and sends changes; a guest brings its
// own quest forward with the QuestManager functions (InitiateQuest, OnCompletedQuestObjective,
// CompleteQuest). It never goes backwards.
constexpr uint8_t kMsgQuest = 121;
struct QuestEntry {
    char name[56];
    uint8_t active, completed, failed, pad;
    int32_t done;
};
struct QuestState {
    uint8_t active = 0, completed = 0, failed = 0;
    int32_t done = 0;
    bool operator!=(const QuestState& o) const {
        return active != o.active || completed != o.completed || failed != o.failed || done != o.done;
    }
};

QuestState ReadQuest(void* q) {
    QuestState st;
    st.active = GetBoolProp(q, "Active") == 1;
    st.completed = GetBoolProp(q, "Completed") == 1;
    st.failed = GetBoolProp(q, "Failed") == 1;
    st.done = IntProp(q, "NumberOfObjectivesCompleted");
    return st;
}

bool CallQuestFn(void* qm, const wchar_t* fn, const char* quest, int intArg) {
    FNameValue nv;
    if (!LookupName(quest, nv)) return false;
    const int size = FunctionParmsSize(qm, fn);
    if (size <= 0 || size > 32) return false;
    uint8_t parms[32] = {};
    memcpy(parms, &nv, sizeof(nv));
    if (wcscmp(fn, L"OnCompletedQuestObjective") == 0) {
        memcpy(parms + 8, &intArg, 4);
        parms[12] = 1;  // PlayGivenQuestEffect
    } else {
        parms[8] = 1;
    }
    return CallFunction(qm, fn, parms, static_cast<size_t>(size));
}

// A guest's own quest progress goes to the host (2026-12-25, the user: a gate "needs to be completable by not just the
// host"). Ghetto gate test 20:54: BTGuest took the clinic code log, its quest script ran on the guest's copy only, and
// the host stayed on GTO_GetCamera1. The host takes from a guest only objectives done and completions of a quest that
// is active on the host (never an activation: a quest the host has replaced, active 0 completed 0, stays that way);
// the host's own sync then brings every other copy along.
// Quests ever active, done or completed on the host this level: a guest's replacement never starts one of those again
// (Ghetto 21:57: a guest's change named GTO_GetCamera3 inactive and GTO_FindGrace active, and the host went back to
// FindGrace).
std::set<std::string> g_hostSeenQuests;
std::string g_hostSeenLevel;
// Quests a guest's replacement made inactive here (map/quest). The guest completes them a moment later (Education
// 17:32:23: g1's Garden buy ran QuestLine_BuyIncinerate, which activated EDU_ThawFrozenDoor and then completed
// EDU_PurchaseIncinerate). Its completion was skipped as "not active here", so the host's QuestManager made
// PurchaseIncinerate active again when EDU_KillBigSister completed (the quest went backwards for 10 s). A completion of
// one of these is taken here even though it is inactive.
std::set<std::string> g_guestReplaced;
void OnGuestQuestMsg(uint8_t from, const uint8_t* d, size_t n) {
    std::string map;
    if (!wire::Get(d, 32, 31, map) || CurrentMapName() != map) return;  // never a cut map
    LocalPlayer p = ReadLocalPlayer();
    void* qm = p.pawn ? GetObjectProp(p.pawn, "QuestManager") : nullptr;
    if (!qm) return;
    std::map<std::string, void*> mine;
    for (void* q : FindObjectsOfClass("Quest", "", 400)) mine[ObjectName(q)] = q;
    // A replacement done on the guest (a quest trigger only the guest entered: Ghetto TriggerRadius104
    // 'GetCameraArrowOffTV' replaces GTO_GetCamera with GTO_GetCamera1): in one message, a quest the host has active
    // went inactive (not completed) there, and one the host has not started went active. Only then is the new one
    // started here; a lagging guest's full state never names a host-active quest as inactive (all-zero states are
    // not sent), so it starts nothing.
    std::vector<std::string> dropped, started;
    for (size_t off = 32; off + sizeof(QuestEntry) <= n; off += sizeof(QuestEntry)) {
        QuestEntry e;
        memcpy(&e, d + off, sizeof(e));
        if (!wire::Terminated(e.name)) continue;  // never a cut quest name
        auto it = mine.find(e.name);
        if (it == mine.end()) continue;
        const QuestState h = ReadQuest(it->second);
        // completed there counts too (Ghetto 21:45: BTGuest finished GTO_FindGrace and started GTO_ResearchSplicers in the
        // same change; the host completed FindGrace from it and had no quest after)
        if (!e.active && !e.failed && h.active && !h.completed) dropped.push_back(e.name);
        if (e.active && !e.completed && !h.active && !h.completed && !h.failed && !h.done && !g_hostSeenQuests.count(e.name))
            started.push_back(e.name);
    }
    // The host has no active quest while the guest's next one runs (live 12-30 Prelude-2: g1's look at LightsOnVT
    // completed PRE2_UseElectro on its copy, and its QuestManager went on to PRE2_FindTenenbaum; the host completed
    // UseElectro from g1's message, but its CompleteQuest call started nothing, and the host stayed on no quest while g1
    // led FindTenenbaum). A quest the host never had this level is taken then, alone or as a replacement.
    bool hostActive = false;
    for (const auto& m : mine) {
        const QuestState h = ReadQuest(m.second);
        if (h.active && !h.completed && !h.failed) hostActive = true;
    }
    if (!hostActive && dropped.empty() && started.size() == 1)
        Log("quests: the host has no active quest and player %u has %s: taking it", from, started[0].c_str());
    if ((!dropped.empty() || !hostActive) && started.size() == 1)
        for (const std::string& q : started) {
            const bool a = CallQuestFn(qm, L"InitiateQuest", q.c_str(), 0);
            const bool b = CallQuestFn(qm, L"SetQuestActive", q.c_str(), 0);
            if (!dropped.empty())
                Log("quests: player %u replaced %s with %s -> InitiateQuest %d SetQuestActive %d (%s active now %d)", from,
                    dropped[0].c_str(), q.c_str(), a, b, dropped[0].c_str(), GetBoolProp(mine[dropped[0]], "Active"));
            else
                Log("quests: player %u started %s -> InitiateQuest %d SetQuestActive %d", from, q.c_str(), a, b);
            for (const std::string& dq : dropped) g_guestReplaced.insert(std::string(map) + "/" + dq);
        }
    for (size_t off = 32; off + sizeof(QuestEntry) <= n; off += sizeof(QuestEntry)) {
        QuestEntry e;
        memcpy(&e, d + off, sizeof(e));
        if (!wire::Terminated(e.name)) continue;  // never a cut quest name
        auto it = mine.find(e.name);
        if (it == mine.end()) continue;
        const QuestState h = ReadQuest(it->second);
        if (h.completed || h.failed) continue;
        if (!h.active) {
            if (!e.completed || !g_guestReplaced.count(std::string(map) + "/" + e.name)) continue;
            g_guestReplaced.erase(std::string(map) + "/" + e.name);
            Log("quests: player %u completed %s (inactive here since that player's replacement) -> CompleteQuest %d", from, e.name,
                CallQuestFn(qm, L"CompleteQuest", e.name, 0));
            continue;
        }
        if (e.done > h.done && !e.completed) {
            int ok = 1;
            for (int k = h.done; k < e.done && k < h.done + 8; ++k) ok &= CallQuestFn(qm, L"OnCompletedQuestObjective", e.name, k) ? 1 : 0;
            Log("quests: player %u has %d objective(s) of %s done, here %d -> OnCompletedQuestObjective (%d), now %d", from, e.done,
                e.name, h.done, ok, ReadQuest(it->second).done);
        }
        if (e.completed)
            Log("quests: player %u completed %s -> CompleteQuest %d", from, e.name, CallQuestFn(qm, L"CompleteQuest", e.name, 0));
    }
}

void OnQuestMsg(uint8_t from, const uint8_t* d, size_t n) {
    if (n < 32 || ModesAny()) return;  // match modes: each player has their own kit
    if (IsHost()) {
        if (from != 0) OnGuestQuestMsg(from, d, n);
        return;
    }
    if (from != 0) return;
    std::string map;
    if (!wire::Get(d, 32, 31, map) || CurrentMapName() != map) return;  // never a cut map
    LocalPlayer p = ReadLocalPlayer();
    void* qm = p.pawn ? GetObjectProp(p.pawn, "QuestManager") : nullptr;
    if (!qm) return;
    std::map<std::string, void*> mine;
    for (void* q : FindObjectsOfClass("Quest", "", 400)) mine[ObjectName(q)] = q;
    for (size_t off = 32; off + sizeof(QuestEntry) <= n; off += sizeof(QuestEntry)) {
        QuestEntry e;
        memcpy(&e, d + off, sizeof(e));
        if (!wire::Terminated(e.name)) continue;  // never a cut quest name
        auto it = mine.find(e.name);
        if (it == mine.end()) {
            Log("quests: host quest %s is not in this world", e.name);
            continue;
        }
        const QuestState g = ReadQuest(it->second);
        if (g.completed || g.failed) continue;  // never backwards
        if (e.failed) {
            Log("quests: host failed %s -> FailQuest %d", e.name, CallQuestFn(qm, L"FailQuest", e.name, 0));
            continue;
        }
        if (e.active && !g.active && !e.completed) {
            // InitiateQuest alone left Active 0 (it repeated every 30 s, Ghetto 18:48): SetQuestActive too.
            const bool a = CallQuestFn(qm, L"InitiateQuest", e.name, 0);
            const bool b = CallQuestFn(qm, L"SetQuestActive", e.name, 0);
            Log("quests: host started %s -> InitiateQuest %d SetQuestActive %d (active now %d)", e.name, a, b,
                GetBoolProp(it->second, "Active"));
        }
        // OnCompletedQuestObjective takes the objective's index (0-based), not a count: the host's credit with done + 1
        // moved GAL_ResolveSisters from 1 to 3 done (2026-12-24 23:47). Each missing index once, in order.
        if (e.done > g.done && !e.completed) {
            int ok = 1;
            for (int k = g.done; k < e.done && k < g.done + 8; ++k) ok &= CallQuestFn(qm, L"OnCompletedQuestObjective", e.name, k) ? 1 : 0;
            Log("quests: host has %d objective(s) of %s done, here %d -> OnCompletedQuestObjective %d..%d (%d), now %d", e.done,
                e.name, g.done, g.done, e.done - 1, ok, ReadQuest(it->second).done);
        }
        if (e.completed)
            Log("quests: host completed %s -> CompleteQuest %d", e.name, CallQuestFn(qm, L"CompleteQuest", e.name, 0));
    }
}

void UpdateQuestSync() {
    static DWORD last = 0, lastFull = 0;
    static std::string lastMap;
    static std::map<std::string, QuestState> sent;
    const DWORD now = GetTickCount();
    if (now - last < 1000) return;
    last = now;
    const std::string map = CurrentMapName();
    if (map.empty() || !ReadLocalPlayer().pawn) return;
    if (map != lastMap) sent.clear(), lastMap = map;
    const bool full = now - lastFull > 30000;
    if (full) lastFull = now;
    std::vector<uint8_t> out(32, 0);
    if (map.size() > 31) {  // bound wire strings: never a cut map
        LogWireSkip("quest map", map);
        return;
    }
    memcpy(out.data(), map.c_str(), map.size());
    for (void* q : FindObjectsOfClass("Quest", "", 400)) {
        const std::string nm = ObjectName(q);
        const QuestState st = ReadQuest(q);
        if (IsHost()) {
            if (g_hostSeenLevel != LevelKey()) g_hostSeenLevel = LevelKey(), g_hostSeenQuests.clear();
            if (st.active || st.completed || st.failed || st.done) g_hostSeenQuests.insert(nm);
        }
        auto it = sent.find(nm);
        const bool changed = it == sent.end() ? (st.active || st.completed || st.failed || st.done) : it->second != st;
        if (changed && it != sent.end()) Log("quests: %s now active %d completed %d failed %d done %d", nm.c_str(), st.active,
                                             st.completed, st.failed, st.done);
        sent[nm] = st;
        if (!changed && !(full && (st.active || st.completed || st.failed || st.done))) continue;
        QuestEntry e{};
        if (!wire::Put(e.name, nm)) {  // never a cut quest name
            LogWireSkip("quest name", nm);
            continue;
        }
        e.active = st.active, e.completed = st.completed, e.failed = st.failed, e.done = st.done;
        const size_t at = out.size();
        out.resize(at + sizeof(e));
        memcpy(out.data() + at, &e, sizeof(e));
        if (out.size() + sizeof(e) > 1000) {
            SendMsg(kMsgQuest, out.data(), out.size(), IsHost() ? kToAll : kToHost);
            out.resize(32);
        }
    }
    if (out.size() > 32) SendMsg(kMsgQuest, out.data(), out.size(), IsHost() ? kToAll : kToHost);
}

// "adopted X; A carried 1 gathering 0; ..." -> "A carried 1; ..." (the parts both copies must agree on).
std::string SisterWorld(const std::string& s) {
    std::string out;
    size_t i = s.find("; ");
    while (i != std::string::npos) {
        const size_t j = s.find("; ", i + 2);
        std::string part = s.substr(i, j == std::string::npos ? std::string::npos : j - i);
        const size_t g = part.find(" gathering ");
        if (g != std::string::npos) part.erase(g);
        out += part;
        i = j;
    }
    return out.empty() ? "no sisters" : out.substr(2);
}

// ---- plasmid and tonic gains: story grants shared, pickups and purchases personal (12-27 user rule) -------------------
// Loot is picker only and vending is personal. Every copy watches its own plasmid / tonic list and sorts each gain:
//   - a tonic picked up here (this player used its X_Tonic_Pickup lately): this player's own;
//   - a gain with an ADAM drop (a Gatherer's Garden / gene bank buy): this player's own, unless a quest asks for that
//     buy (Education's EDU_PurchaseIncinerate: the frozen door needs Incinerate), which is the story's;
//   - a Little Sister gift, a research reward: the chooser's / researcher's own, as before;
//   - anything else (a level-start or scripted give, a story plasmid pickup): a story grant, sent to every player (msg
//     123, both ways: the host relays a guest's to the others).
// An own gain is announced too (msg 124), so the host's list, which late joiners still copy plasmids from, leaves it out.
constexpr uint8_t kMsgGrant = 123;
constexpr uint8_t kMsgPersonal = 124;
std::set<std::string> g_addedHere;          // added by this copy from another player (grant or the host's list)
std::set<std::string> g_personalElsewhere;  // another player's own gains: never copied here
std::set<std::string> g_myOwnGains;         // this player's own gains: left out of the comparison

std::vector<std::string> OwnPlasmids(void* pawn) {
    std::vector<std::string> out;
    int count = 0;
    if (!pawn || !CallFunction(pawn, L"GetNumAvailablePlasmids", &count, sizeof(count)) || count <= 0 || count >= 64) return out;
    for (int i = 0; i < count; ++i) {
        uint8_t parms[12] = {};
        memcpy(parms, &i, 4);
        if (!CallFunction(pawn, L"GetAvailablePlasmidNameByIndex", parms, sizeof(parms))) continue;
        FNameValue nv;
        memcpy(&nv, parms + 4, sizeof(nv));
        out.push_back(NameEntryText(nv));
    }
    return out;
}
bool AddPlasmidHere(const std::string& t, const char* why) {
    LocalPlayer p = ReadLocalPlayer();
    FNameValue nv;
    if (!p.pawn || !LookupName(t.c_str(), nv)) return false;
    for (auto& h : OwnPlasmids(p.pawn)) if (h == t) return false;
    uint8_t parms[12] = {};
    memcpy(parms, &nv, sizeof(nv));
    parms[8] = 1;
    g_addedHere.insert(t);
    // TestAddAvailablePlasmid: the plain AddAvailablePlasmid opens the gene bank screen, which then cannot be closed.
    Log("parity: %s: %s added here -> %d", why, t.c_str(), CallFunction(p.pawn, L"TestAddAvailablePlasmid", parms, sizeof(parms)));
    return true;
}
// "IncinerationBasicPlasmid" -> "Incineration", "HackersDelight_Tonic" -> "HackersDelight"
std::string GainBase(std::string t) {
    for (const char* suf : {"BasicPlasmid", "Plasmid", "_Tonic"}) {
        const size_t n = strlen(suf);
        if (t.size() > n && t.compare(t.size() - n, n, suf) == 0) { t.resize(t.size() - n); break; }
    }
    return t;
}
// A quest that asks for this buy (EDU_PurchaseIncinerate, QuestLine_BuyIncinerate): the story's, shared.
bool StoryBuy(const std::string& t) {
    std::string b = GainBase(t);
    if (b == "Incineration") b = "Incinerat";  // the quests say "Incinerate"
    for (void* q : FindObjectsOfClass("Quest", "", 400)) {
        const std::string n = ObjectName(q);
        if ((n.find("Purchase") != std::string::npos || n.find("Buy") != std::string::npos) && n.find(b) != std::string::npos) return true;
    }
    for (void* sc : FindObjectsOfClass("Script", "Buy", 50))
        if (ObjectName(sc).find(b) != std::string::npos) return true;
    return false;
}
void OnGrantMsg(uint8_t from, const uint8_t* d, size_t n) {
    if (ModesAny() || n < 2) return;
    const std::string t(reinterpret_cast<const char*>(d), strnlen(reinterpret_cast<const char*>(d), n));
    if (t.empty() || strstr(t.c_str(), "Research")) return;
    if (!wire::GeneNameOk(t)) {
        Log("parity: player %u's story grant refused: not a plasmid or tonic name", from);
        return;
    }
    {
        // The story grants a few plasmids a level: a guest's grants are budgeted per level (the host's are its own).
        static wire::EnterBudget grants(12);
        static std::string level;
        if (level != CurrentMapName()) level = CurrentMapName(), grants.Reset();
        if (from != 0 && !grants.Allow(from)) {
            Log("parity: player %u's story grant %s refused: over its grants for this level", from, t.c_str());
            return;
        }
    }
    static wire::MissCache unknown;  // a name the game does not have: not looked up again for a while
    if (unknown.Recent(t, GetTickCount())) return;
    FNameValue probe;
    if (!LookupName(t.c_str(), probe)) {
        unknown.Add(t, GetTickCount());
        Log("parity: player %u's story grant %s: no such name here", from, t.c_str());
        return;
    }
    char why[48];
    snprintf(why, sizeof(why), "player %u's story grant", from);
    if (!AddPlasmidHere(t, why)) Log("parity: player %u's story grant %s: had it already", from, t.c_str());
}
void OnPersonalMsg(uint8_t from, const uint8_t* d, size_t n) {
    if (n < 2) return;
    const std::string t(reinterpret_cast<const char*>(d), strnlen(reinterpret_cast<const char*>(d), n));
    if (t.empty() || t.size() > 64) return;
    if (g_personalElsewhere.size() >= 512 && !g_personalElsewhere.count(t)) return;  // bounded; real lists are short
    if (g_personalElsewhere.insert(t).second) Log("parity: player %u's %s is its own (picked up or bought): not copied here", from, t.c_str());
}
// Set when this player's own state is put back (a join's last session, a level change): what it has then is the new
// baseline. Live 12-30 WelcomeBack: a guest's put-back own state (11 plasmids and tonics from its last session with this
// host) came 2 s after the arrival baseline, was taken as 11 story grants and sent to every player, and the host added
// them all.
DWORD g_gainRebaseUntil = 0;  // GetTickCount: until then, every gain check rebases
// Set by a test kit (`!ap fullkit`): its plasmids are this player's own cheat, never story grants (a guest's fullkit
// went to every player as story grants, 12-31).
DWORD g_testKitUntil = 0;
// Every copy, every 2 s (and on the host right before each snapshot): sort this player's new gains.
void GainTick(bool force) {
    static DWORD last = 0;
    const DWORD now = GetTickCount();
    if (!force && now - last < 2000) return;
    last = now;
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn) return;
    static std::string map;
    static std::set<std::string> known;
    static int lastAdam = -1;
    const std::vector<std::string> have = OwnPlasmids(p.pawn);
    const int adam = IntProp(p.pawn, "ADAM");
    if (g_gainRebaseUntil && static_cast<LONG>(now - g_gainRebaseUntil) < 0) {
        const size_t before = known.size();
        known.insert(have.begin(), have.end());
        if (known.size() != before)
            Log("parity: my own state was put back: %u plasmids and tonics are the new baseline (not story grants)",
                static_cast<unsigned>(have.size()));
    }
    if (map != CurrentMapName() || have.empty()) {  // a new level (or a save loaded): what it starts with is the baseline
        if (!have.empty()) map = CurrentMapName();
        known.clear();
        known.insert(have.begin(), have.end());
        lastAdam = adam;
        return;
    }
    for (const std::string& t : have) {
        if (!known.insert(t).second) continue;
        const char* kind = nullptr;
        if (g_addedHere.count(t)) continue;  // from another player
        else if (g_testKitUntil && static_cast<LONG>(now - g_testKitUntil) < 0) kind = "a test kit grant";
        else if (strstr(t.c_str(), "Research")) kind = "a research reward";
        else if (MyGiftRecent(60000)) kind = "my Little Sister gift";
        else if (MyPickupRecent(t, 150000)) kind = "picked up here";
        else if (lastAdam >= 0 && adam >= 0 && adam < lastAdam && !StoryBuy(t)) kind = "bought here";
        if (kind) {
            g_myOwnGains.insert(t);
            SendMsg(kMsgPersonal, t.c_str(), t.size() + 1, kToAll);
            Log("parity: I gained %s (%s): mine only, the others told", t.c_str(), kind);
        } else {
            SendMsg(kMsgGrant, t.c_str(), t.size() + 1, kToAll);
            Log("parity: I gained %s (a story grant%s) -> sent to every player", t.c_str(), adam < lastAdam ? ", a buy the story asks for" : "");
        }
    }
    lastAdam = adam;
}
// The comparison leaves out what is one player's own (tonics, personal gains, research): those differ by design.
std::string SharedPart(const char* list) {
    std::string out, all = list;
    size_t i = 0;
    while (i < all.size()) {
        size_t j = all.find(' ', i);
        if (j == std::string::npos) j = all.size();
        const std::string t = all.substr(i, j - i);
        i = j + 1;
        if (t.empty() || t.find("_Tonic") != std::string::npos || strstr(t.c_str(), "Research") || g_personalElsewhere.count(t) ||
            g_myOwnGains.count(t))
            continue;
        if (!out.empty()) out += ' ';
        out += t;
    }
    return out;
}

void Compare(const char* what, const std::string& host, const std::string& mine, std::string& last) {
    const std::string now = host == mine ? "same" : "host [" + host + "] guest [" + mine + "]";
    if (now == last) return;
    if (now == "same") Log("parity: %s matches again: %s", what, mine.c_str());
    else Log("parity: %s differs: %s", what, now.c_str());
    last = now;
}

void OnParityMsg(uint8_t from, const uint8_t* d, size_t n) {
    if (from != 0 || IsHost() || n < sizeof(ParityMsg) || ModesAny()) return;  // match modes: own ADAM/plasmids
    ParityMsg h;
    memcpy(&h, d, sizeof(h));
    if (!wire::AllTerminated(h.map, h.quest, h.plasmids, h.sister, h.weapons, h.sisterName)) return;
    const ParityMsg g = Collect();
    static std::string lMap, lQuest, lAdam, lPl, lSis;
    static int lastHostAdam = -1;
    static std::string adamMap;
    if (adamMap != h.map) adamMap = h.map, lastHostAdam = -1;
    Compare("map", h.map, g.map, lMap);
    if (strcmp(h.map, g.map) != 0) return;  // the rest only means something on the same map
    Compare("quest", h.quest, g.quest, lQuest);
    Compare("ADAM", std::to_string(h.adam), std::to_string(g.adam), lAdam);
    // ADAM the host gains outside its Little Sisters (a quest award) is gained here too; each player spends their own.
    // Little Sister ADAM is the chooser's only (2026-12-24 decision): a gather while the host has her adopted, and the
    // host's harvest/rescue result, stay the host's. A gain counts as the host's sister ADAM when the host had a sister
    // adopted, or its rescue/harvest total changed, in this message or the one before (the ADAM and the count can land
    // in different 5 s messages), or a vent was used shortly before.
    static int lastHostTotal = -1;
    static bool lastHostAdopted = false;
    static DWORD hostSisterAt = 0;
    const bool hostAdopted = strncmp(h.sister, "adopted ", 8) == 0;
    const int hostTotal0 = h.rescued >= 0 && h.harvested >= 0 ? h.rescued + h.harvested : -1;
    if (hostAdopted || lastHostAdopted || (lastHostTotal >= 0 && hostTotal0 != lastHostTotal)) hostSisterAt = GetTickCount();
    lastHostAdopted = hostAdopted;
    lastHostTotal = hostTotal0;
    const bool ventUse = VentReplayTick() && GetTickCount() - VentReplayTick() < 20000;
    const bool ventNow = ventUse || (hostSisterAt && GetTickCount() - hostSisterAt < 12000);
    if (ventNow && lastHostAdam >= 0 && h.adam > lastHostAdam)
        Log("parity: host gained %d ADAM from its Little Sister (gather, harvest or rescue): not added here (chooser only; mine %d)",
            h.adam - lastHostAdam, g.adam);
    const bool giftNow = OtherPlayersGiftWindow();
    if (giftNow && !ventNow && lastHostAdam >= 0 && h.adam > lastHostAdam)
        Log("parity: host gained %d ADAM while opening its Little Sister gift: not added here (chooser only; mine %d)",
            h.adam - lastHostAdam, g.adam);
    if (!ventNow && !giftNow && lastHostAdam >= 0 && h.adam > lastHostAdam && g.adam >= 0) {
        LocalPlayer me = ReadLocalPlayer();
        const int off = me.pawn ? CheckedPropOffset(me.pawn, "ADAM", "IntProperty", 4) : -1;
        if (off >= 0) {
            const int now = g.adam + (h.adam - lastHostAdam);
            *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(me.pawn) + off) = now;
            Log("parity: host gained %d ADAM: mine %d -> %d", h.adam - lastHostAdam, g.adam, now);
        }
    }
    if (!g_arrivalMap.empty() && g_arrivalMap == h.map) {
        g_arrivalMap.clear();
        LocalPlayer me = ReadLocalPlayer();
        const int off = me.pawn ? CheckedPropOffset(me.pawn, "ADAM", "IntProperty", 4) : -1;
        if (KeepPending()) {
            Log("parity: snapshot arrival on %s: my own state is put back (ADAM %d, host %d)", h.map, g.adam, h.adam);
        } else {
            (void)off;  // a fresh arrival's ADAM is its own (12-27 decision): never raised to the host's
            Log("parity: snapshot arrival on %s: ADAM %d (host %d), kept", h.map, g.adam, h.adam);
        }
    }
    if (h.adam >= 0) lastHostAdam = h.adam;
    // Weapons the host has and this guest lacks are given here (GiveWeapon(class path)); never taken away.
    {
        const std::string mine = std::string(" ") + g.weapons + " ";
        LocalPlayer me = ReadLocalPlayer();
        char buf[sizeof(h.weapons)];
        strncpy_s(buf, h.weapons, _TRUNCATE);
        char* ctx = nullptr;
        static std::map<std::string, int> tries;
        std::vector<void*> freshHeld;  // one fresh walk for all the missing weapons (it was one per weapon)
        bool walked = false;
        for (char* tn = strtok_s(buf, " ", &ctx); tn && me.pawn; tn = strtok_s(nullptr, " ", &ctx)) {
            if (mine.find(std::string(" ") + tn + " ") != std::string::npos) continue;
            const std::string full = std::string("Weapons.") + tn;  // sent without the prefix
            const char* t = full.c_str();
            if (!walked) walked = true, freshHeld = FindObjectsOfClassFresh("Holdable", "", 400);
            // The list above came from the cached object index (up to 250 ms old): two parity messages in one burst
            // after a travel both gave every weapon, so the guest held 2 objects of each weapon class (2026-12-24).
            // Checked again on a fresh scan before giving.
            bool held = false;
            for (void* o : freshHeld)
                if (ActorLive(o) && GetObjectProp(o, "Holder") == me.pawn &&
                    ObjectPath(*reinterpret_cast<void**>(static_cast<uint8_t*>(o) + 0x30)) == t) held = true;
            if (held || ++tries[t] > 3) continue;
            static wchar_t wbuf[96];
            size_t k = 0;
            for (; t[k] && k < 95; ++k) wbuf[k] = static_cast<wchar_t>(t[k]);
            wbuf[k] = 0;
            struct { wchar_t* data; int32_t num, max; } str{wbuf, static_cast<int32_t>(k + 1), static_cast<int32_t>(k + 1)};
            uint8_t parms[24] = {};
            memcpy(parms, &str, sizeof(str));
            const int size = FunctionParmsSize(me.pawn, L"GiveWeapon");
            Log("parity: host has weapon %s, this guest not: GiveWeapon -> %d", t,
                size > 0 && size <= 24 && CallFunction(me.pawn, L"GiveWeapon", parms, static_cast<size_t>(size)));
            InvalidateScanIndex();
        }
    }
    // The host's harvest/rescue choice is its own (chooser only, 2026-12-24): it is not made again here (that gave this
    // player the host's ADAM and counts). Only her world state follows (hidden below once she is gone on the host) and
    // the level's sister quest (quest sync).
    if (h.rescued >= 0 && g.rescued >= 0 && h.harvested >= 0 && g.harvested >= 0) {
        static int lastSaid = -1;
        const int hostTotal = h.rescued + h.harvested;
        if (lastSaid >= 0 && hostTotal > lastSaid)
            Log("parity: host resolved a Little Sister (host %d rescued %d harvested, mine %d/%d): its own reward, not made here",
                h.rescued, h.harvested, g.rescued, g.harvested);
        lastSaid = hostTotal;
    }
    {
        if (g_sisterMap != h.map) g_sisterMap = h.map, g_goneSisters.clear(), g_seenOnHost.clear();
        std::set<std::string> now;
        const std::string hs = h.sister;
        for (size_t at = hs.find("; "); at != std::string::npos; at = hs.find("; ", at + 2)) {
            const size_t end = hs.find(' ', at + 2);
            if (end != std::string::npos) now.insert(hs.substr(at + 2, end - at - 2));
        }
        if (h.sisterName[0]) now.insert(std::string(h.sisterName, strnlen(h.sisterName, sizeof(h.sisterName))));
        // A full string may have been cut short (char[160]): then a missing name proves nothing.
        const bool complete = hs.size() < sizeof(h.sister) - 2;
        for (const std::string& name : g_seenOnHost) {
            if (!complete || now.count(name) || g_goneSisters.count(name) || SisterOwner(name) == LocalPlayerId()) continue;
            for (void* sg : {SisterHere(name)}) {
                if (!sg || !ActorLive(sg)) continue;
                SetBoolProp(sg, "bHidden", true);
                ActorSetCollision(sg, false, false);
                g_goneSisters.insert(name);
                Log("parity: little sister %s is gone on the host (rescued, harvested or in a vent): hidden here", name.c_str());
            }
        }
        // Back on the host (she came out of a vent: Abyss 12-27 04:12-04:16, SloPro1 gone and back on the host and
        // hidden here for good): shown again.
        for (const std::string& name : now) {
            if (!g_goneSisters.count(name)) continue;
            g_goneSisters.erase(name);
            void* sg = SisterHere(name);
            if (!sg || !ActorLive(sg) || SisterResolved(sg)) continue;
            SetBoolProp(sg, "bHidden", false);
            ActorSetCollision(sg, true, true);
            Log("parity: little sister %s is back on the host: shown here again", name.c_str());
        }
        for (const std::string& name : now) g_seenOnHost.insert(name);
    }
    // The Little Sister on this copy mirrors the host's: hidden while on the host's back (the host's body
    // does not carry her here), otherwise where she is on the host's copy (gathering at the same body).
    // A sister the host gave to this player (turns) is this copy's own: not mirrored.
    if (h.sisterName[0] && SisterOwner(h.sisterName) != LocalPlayerId()) {
        for (void* sg : ventUse ? std::vector<void*>{} : std::vector<void*>{SisterHere(h.sisterName)}) {
            if (!sg || !ActorLive(sg)) continue;
            static int lastHidden = -1;
            const int hide = h.sisterCarried ? 1 : 0;
            if (hide != lastHidden) {
                SetBoolProp(sg, "bHidden", hide != 0);
                Log("parity: little sister %s %s (host: carried %d gathering %d)", h.sisterName, hide ? "hidden (on the host's back)" : "shown",
                    h.sisterCarried, h.sisterGathering);
                lastHidden = hide;
            }
            const FVector l = ActorLocation(sg);
            const float dx = l.X - h.sisterLoc.X, dy = l.Y - h.sisterLoc.Y, dz = l.Z - h.sisterLoc.Z;
            if (!hide && dx * dx + dy * dy + dz * dz > 150.f * 150.f) {
                const bool ok = MoveActorTo(sg, h.sisterLoc, true);
                static int said = 0;
                if (said++ < 10) Log("parity: little sister moved to the host's (%.0f, %.0f, %.0f) -> %d", h.sisterLoc.X, h.sisterLoc.Y, h.sisterLoc.Z, ok);
            }
            // Her gather on the host: the same gather loop here (her AI here is idle; the host's runs the gather), from
            // the start of each gather until it ends.
            static int lastGather = -1;
            const int gathering = !hide && h.sisterGathering ? 1 : 0;
            if (gathering != lastGather) {
                lastGather = gathering;
                if (gathering) {
                    FNameValue clip{};
                    int ok = 0;
                    for (const char* cn : {"GA_S_LoopGatherGun", "GA_Gatherer_Gather"}) {
                        if (!LookupName(cn, clip)) continue;
                        struct { FNameValue anim; int32_t ret; } v{clip, 0};
                        if (!CallFunction(sg, L"IsAnimationValid", &v, sizeof(v)) || !v.ret) continue;
                        struct { int32_t channel; FNameValue anim; float easeIn; int32_t flags; int32_t ret; } pa{0, clip, 0.2f, 8, 0};
                        ok = CallFunction(sg, L"PlayAnimationOnChannelFlatEaseIn", &pa, sizeof(pa)) && pa.ret;
                        Log("parity: little sister %s gathers on the host: %s here -> %d", h.sisterName, cn, ok);
                        break;
                    }
                    if (!ok) Log("parity: little sister %s gathers on the host: no gather clip played here", h.sisterName);
                } else {
                    Log("parity: little sister %s stopped gathering on the host", h.sisterName);
                }
            }
        }
    }
    Compare("plasmids (shared part)", SharedPart(h.plasmids), SharedPart(g.plasmids), lPl);
    // Plasmid gains are shared: a plasmid the host has and this guest lacks (a story gift, a pickup the host
    // took, a purchase) is added here too. Never removed. TestAddAvailablePlasmid: the plain AddAvailablePlasmid
    // opens the gene bank screen, which then cannot be closed.
    // A plasmid or tonic the host gained while opening its Little Sister gift (msg 107) is the host's alone, for good.
    static std::set<std::string> giftOnly;
    static std::string lastHostPl;
    if (OtherPlayersGiftWindow()) {
        const std::string before = " " + lastHostPl + " ";
        char gb[sizeof(h.plasmids)];
        strncpy_s(gb, h.plasmids, _TRUNCATE);
        char* gc = nullptr;
        for (char* t = strtok_s(gb, " ", &gc); t; t = strtok_s(nullptr, " ", &gc))
            if (!lastHostPl.empty() && before.find(std::string(" ") + t + " ") == std::string::npos && giftOnly.insert(t).second)
                Log("parity: host's %s came from its Little Sister gift: not added here (chooser only)", t);
    }
    lastHostPl = h.plasmids;
    {
        const std::string mine = std::string(" ") + g.plasmids + " ";
        LocalPlayer p = ReadLocalPlayer();
        char buf[sizeof(h.plasmids)];
        strncpy_s(buf, h.plasmids, _TRUNCATE);
        char* ctx = nullptr;
        for (char* t = strtok_s(buf, " ", &ctx); t && p.pawn; t = strtok_s(nullptr, " ", &ctx)) {
            if (mine.find(std::string(" ") + t + " ") != std::string::npos || giftOnly.count(t)) continue;
            // Loot is picker only and vending personal (12-27): the host's tonics and its own picked-up or bought
            // plasmids are not copied; story grants come by msg 123. This copy still takes the host's other plasmids, so a
            // player who joins mid-campaign has the story's plasmids.
            if (strstr(t, "_Tonic") || g_personalElsewhere.count(t)) continue;
            // Research rewards are each player's own (per-player research), and a research tonic added this way was
            // broken here: IsPlasmidEquipped on it read null+0x548 (exe+0x8d0811) every 2 s and the gene bank screen
            // kept opening (2026-12-25 01:31, ResearchBonusIncrease_Tonic after Gallery -> Abyss).
            if (strstr(t, "Research")) {
                static std::set<std::string> said;
                if (said.insert(t).second) Log("parity: host's %s is a research reward: its own, not added here", t);
                continue;
            }
            AddPlasmidHere(t, "the host has it, this guest not");
        }
    }
    // Compared player-neutral: who adopted her is each player's own (she is the chooser's, 2026-12-24 decision), and a
    // gather is mirrored as a clip, not the flag; the world state is which sisters remain and who carries one. These
    // two fields made 37 "differs" per Gallery run that were the design, not a gap.
    Compare("little sister", SisterWorld(h.sister), SisterWorld(g.sister), lSis);
}

// Meltable ice (IceMeltable_*, IcicleMeltable*): when one goes on the host (Incinerate; Education's frozen-door ice
// wall IceMeltable_Bulge0 starts FrozenDoorGearSEQ), the guest's copy gets the same fire hit, so it melts there too.
constexpr uint8_t kMsgMelt = 122;
std::set<std::string> g_meltFromOthers;  // melted here because another player's did: not sent back
// The replayed fire hit melts the ice (Burning state, reactions run, scripts told), but the ice only finishes going
// (its melt mesh plays out and it is destroyed) while it counts as rendered: on a copy whose player was elsewhere it
// stayed until that player came to look (12-24 20:21: IceMeltable_Bulge5 went 0.3 s after LastRenderTime was set).
// LastRenderTime is kept at the level time for 10 s after the replay.
std::map<std::string, DWORD> g_meltPending;  // ice name -> until
void KeepIceRendered(void* ice) {
    void* lvl = GetObjectProp(ice, "Level");
    const int to = lvl ? FindPropertyOffset(lvl, "TimeSeconds") : -1;
    const int ro = CheckedPropOffset(ice, "LastRenderTime", "FloatProperty", 4);
    if (to >= 0 && ro >= 0) memcpy(static_cast<uint8_t*>(ice) + ro, static_cast<uint8_t*>(lvl) + to, 4);
}
void* FindIce(const std::string& name) {
    for (const char* cls : {"IceMeltable_Bulge", "IceMeltable_BulgeLarge", "IcicleMeltable"})
        for (void* a : FindObjectsOfClass(cls, name.c_str(), 8))
            if (ActorLive(a) && ObjectName(a) == name) return a;
    return nullptr;
}
void UpdateMeltSync() {
    static DWORD last = 0;
    const DWORD now = GetTickCount();
    if (now - last < 1000) return;
    last = now;
    for (auto it = g_meltPending.begin(); it != g_meltPending.end();) {
        void* ice = FindIce(it->first);
        if (!ice) { Log("melt: %s is gone here (replayed melt done)", it->first.c_str()); it = g_meltPending.erase(it); continue; }
        if (now > it->second) { Log("melt: %s still here 10 s after the replayed melt", it->first.c_str()); it = g_meltPending.erase(it); continue; }
        KeepIceRendered(ice);
        ++it;
    }
    static std::vector<std::string> prev;
    static std::string prevMap;
    static void* prevPawn = nullptr;
    static DWORD prevAt = 0;
    std::vector<std::string> cur;
    for (const char* cls : {"IceMeltable_Bulge", "IceMeltable_BulgeLarge", "IcicleMeltable"})
        for (void* a : FindObjectsOfClass(cls, "", 200))
            if (ActorLive(a)) cur.push_back(ObjectName(a));
    const LocalPlayer p = ReadLocalPlayer();
    const std::string map = p.pawn ? CurrentMapName() : "";
    // A new level, a load of the same level (a new pawn) or a pause of this poll (the map gate stops it during
    // travel) starts a new list: the old level's ice going then is no melt (12-26 Gulag: a reload of Gulag "melted"
    // IceMeltable_Bulge0/1 and IcicleMeltable0/1 for the others at the moment the new pawn came).
    if (map != prevMap || p.pawn != prevPawn || now - prevAt > 2500) prevMap = map, prevPawn = p.pawn, prev = cur;
    prevAt = now;
    for (const auto& n : prev) {
        if (std::find(cur.begin(), cur.end(), n) != cur.end()) continue;
        if (g_meltFromOthers.count(n)) continue;
        Log("melt: %s melted here: sent to the others", n.c_str());
        SendMsg(kMsgMelt, n.c_str(), n.size() + 1, kToAll);
    }
    prev = cur;
}
// The real fire hits on ice on this copy (ReactiveActor.TakeDamage, before and after), logged: what a melt replay
// must look like.
bool IsIce(void* a) { return a && (IsA(a, "IceMeltable_Bulge") || IsA(a, "IceMeltable_BulgeLarge") || IsA(a, "IcicleMeltable")); }
std::string StimuliName(void* st) {
    const int off = st ? FindPropertyOffset(st, "StimuliSetName") : -1;
    return off >= 0 ? NameEntryText(*reinterpret_cast<FNameValue*>(static_cast<uint8_t*>(st) + off)) : (st ? ObjectPath(st) : "none");
}
float FloatPropOf(void* a, const char* n) {
    const int off = FindPropertyOffset(a, n);
    float f = -1.f;
    if (off >= 0) memcpy(&f, static_cast<uint8_t*>(a) + off, 4);
    return f;
}
void IceHitBefore(void* obj, void* parms) {
    if (!IsIce(obj) || !parms) return;
    auto* p = static_cast<uint8_t*>(parms);
    void* st = *reinterpret_cast<void**>(p);
    const std::string sn = StimuliName(st);
    if (sn.find("Incin") == std::string::npos && sn.find("Fire") == std::string::npos && sn.find("Burn") == std::string::npos) return;
    void* dmg = *reinterpret_cast<void**>(p + 8);
    float crit, att;
    memcpy(&crit, p + 4, 4);
    memcpy(&att, p + 56, 4);
    Log("melt: hit on %s: stimuli %s, damager %s, crit %.2f, attenuation %.2f, melee %d, effect %s; health %.1f burning eff %.1f",
        ObjectName(obj).c_str(), sn.c_str(), dmg ? ObjectPath(dmg).c_str() : "none", crit, att, p[76],
        NameEntryText(*reinterpret_cast<FNameValue*>(p + 48)).c_str(), FloatPropOf(obj, "Health"), FloatPropOf(obj, "BurningEfficacy"));
}
void IceHitAfter(void* obj, void* parms) {
    if (!IsIce(obj) || !parms) return;
    const std::string sn = StimuliName(*static_cast<void**>(parms));
    if (sn.find("Incin") == std::string::npos && sn.find("Fire") == std::string::npos && sn.find("Burn") == std::string::npos) return;
    Log("melt: after the hit on %s: health %.1f burning eff %.1f bBurning %d", ObjectName(obj).c_str(), FloatPropOf(obj, "Health"),
        FloatPropOf(obj, "BurningEfficacy"), GetBoolProp(obj, "bBurning"));
}
void IceStateAcquired(void* obj, void* parms) {
    if (!IsIce(obj) || !parms) return;
    Log("melt: %s acquired state %s (instigator %s)", ObjectName(obj).c_str(), NameEntryText(*static_cast<FNameValue*>(parms)).c_str(),
        *reinterpret_cast<void**>(static_cast<uint8_t*>(parms) + 8) ? ObjectPath(*reinterpret_cast<void**>(static_cast<uint8_t*>(parms) + 8)).c_str() : "none");
}
// Ice the level keeps invulnerable until a script says otherwise: Education's TrainDoorIce is
// InvulnerableResistanceSet until Script700 (the Incinerate purchase) runs ActionChangeResistanceSet(TrainDoorIce,
// IceWallResistanceSet). That script runs on the buyer's copy only, so the replayed fire hit did nothing on the others
// (10:26: the host's door ice melted, the guest's 9 pieces took the hit with health 1.0, burning 0). The level's own
// ActionChangeResistanceSet for the ice's Label is run here first (once per ice).
FNameValue NameAt(const void* o, const char* prop) {
    FNameValue v{};
    const int off = o ? FindPropertyOffset(o, prop) : -1;
    if (off >= 0) Rd(reinterpret_cast<uintptr_t>(o) + off, v);
    return v;
}
void UnlockIceResistance(void* ice) {
    if (NameEntryText(NameAt(ice, "DamageResistanceSetName")) != "InvulnerableResistanceSet") return;
    const std::string label = NameEntryText(NameAt(ice, "Label"));
    if (label.empty() || label == "None") return;
    const std::string pre = CurrentMapName() + ".";
    for (void* a : FindObjectsOfClass("ActionChangeResistanceSet", "", 64)) {
        if (ObjectPath(a).compare(0, pre.size(), pre) != 0 || _stricmp(NameEntryText(NameAt(a, "Target")).c_str(), label.c_str()) != 0)
            continue;
        uint8_t parms[32] = {};
        const int size = FunctionParmsSize(a, L"latentExecute");
        const bool ok = size >= 0 && size <= 32 && CallFunction(a, L"latentExecute", parms, static_cast<size_t>(size));
        Log("melt: %s ('%s') is invulnerable here: ran the level's %s (-> %s) -> %d, now %s", ObjectName(ice).c_str(), label.c_str(),
            ObjectPath(a).c_str(), NameEntryText(NameAt(a, "ResistanceSetName")).c_str(), ok,
            NameEntryText(NameAt(ice, "DamageResistanceSetName")).c_str());
        return;
    }
}
// Any player's melt (guests too: a guest's Incinerate on ice is its own world change), relayed by the host to everyone.
void OnMeltMsg(uint8_t from, const uint8_t* d, size_t n) {
    if (!n || from == LocalPlayerId()) return;
    std::string name(reinterpret_cast<const char*>(d), strnlen(reinterpret_cast<const char*>(d), n));
    // Only ice that exists here by that exact name gets the hit (DebugHurt picks by name part: never a wire string
    // that could match another actor).
    void* ice = name.empty() ? nullptr : FindIce(name);
    if (!ice) {
        Log("melt: player %u melted %s: no such ice here", from, name.c_str());
        return;
    }
    if (from != 0) {  // a guest's melt: from where its fire could reach the ice
        bool inReach = false;
        const FVector at = ActorLocation(ice);
        for (const PlayerState& r : RemotePlayers())
            if (r.id == from) inReach = wire::BreakReachOk(r.location.X - at.X, r.location.Y - at.Y, r.location.Z - at.Z);
        if (!inReach) {
            static wire::RejectLog said;
            uint32_t k = 0;
            if (said.Note(from, GetTickCount(), k)) Log("melt: player %u melted %s: refused, that player is not near it (%u such)", from, name.c_str(), k);
            return;
        }
    }
    if (g_meltFromOthers.size() >= 512) g_meltFromOthers.clear();
    g_meltFromOthers.insert(name);
    Log("melt: player %u melted %s: same fire hit here", from, name.c_str());
    // The real Incinerate on ice: TakeDamage(IncinerationStimuliSet, damager = the player's pawn) -> Burning state ->
    // the ice's reactions (melt mesh, scripts). The same hit here, with this copy's pawn as the damager.
    KeepIceRendered(ice);
    UnlockIceResistance(ice);
    const std::string sub = "actor:" + name;
    DebugHurt(sub.c_str(), "IncinerationStimuliSet");
    g_meltPending[name] = GetTickCount() + 10000;
}
}  // namespace


// Own player state across a level change (after BioShock 1's KeepOwnPlayerState, 3851ef2). A guest that travels
// itself (`open`, TravelSync=snapshot) or loads the host's save again (save-based level change, host save reload)
// arrives with a fresh player, or the host's, and parity then added the host's plasmids, weapons and ADAM: its own
// tonics and their slots, its ADAM and EVE were gone (16:33 test: Armored Shell equipped on the guest only, ADAM
// 160 -> 0 after the guest's `open`). The guest's own state is recorded every 2 s and put back after the arrival.
// Only a first join starts from the host's state. [Coop] KeepOwnPlayerState=0 turns it off.
namespace {
struct OwnState {
    bool valid = false;
    std::string map;
    std::vector<std::string> available;
    std::vector<std::pair<std::string, int>> equipped;  // name, track (in slot order per track)
    int slots[4] = {};
    int adam = -1, credits = -1;  // Credits: BS2's money (ShockPlayer.Credits, MaxCredits 600)
    // Little Sisters this player rescued / harvested (chooser only: a host save gave the host's counts, and the levels'
    // gift checks, ActionGetRescueOrHarvestCount, read them).
    int rescued = -1, harvested = -1;
    float eve = -1.f;
    std::vector<std::string> weapons;
    // Loaded rounds per weapon class (Weapon.RoundsRemaining, the magazine of the current ammo) and per ammo type
    // (PlayerWeapon.AmmoRoundsRemaining, one int per AvailableAmmoTypes entry): a fresh weapon after the level change
    // came back with full or empty magazines (2026-12-24 task: magazine rounds kept across travel).
    struct Rounds {
        int current = -1;
        std::vector<int32_t> perAmmo;
        std::string ammo;  // CurrentAmmoSelection path
    };
    std::map<std::string, Rounds> rounds;
    std::vector<std::pair<std::string, int>> items;  // item class path, count (money, hypos, ammo); paths: a
                                                      // level's own classes go with its map
};
OwnState g_own, g_keep;
DWORD g_keepAt = 0;  // armed: restore when the new map's player has been there 3 s
void* g_keepPawn = nullptr;  // the player before the load; the arrival is a different (or a gone, then back) one
DWORD g_newPawnAt = 0;
bool KeepOwnEnabled() {
    static int v = -1;
    if (v < 0) v = GetPrivateProfileIntW(L"Coop", L"KeepOwnPlayerState", 1, ConfigPath().c_str()) ? 1 : 0;
    return v == 1;
}
bool PlasmidName(void* pawn, int i, std::string& out) {
    uint8_t parms[12] = {};
    memcpy(parms, &i, 4);
    if (!CallFunction(pawn, L"GetAvailablePlasmidNameByIndex", parms, sizeof(parms))) return false;
    FNameValue nv;
    memcpy(&nv, parms + 4, sizeof(nv));
    out = NameEntryText(nv);
    return !out.empty();
}
bool NameCall(void* pawn, const wchar_t* fn, const std::string& name, uint8_t* p, size_t n) {
    FNameValue nv;
    if (!LookupName(name.c_str(), nv)) return false;
    memcpy(p, &nv, sizeof(nv));
    return CallFunction(pawn, fn, p, n);
}

// Item classes the player can carry (money, hypos, ammo, quest items): every LootItemSpecification's ItemClass,
// collected once per map. GetNumberOfItems(class) gives the player's count.
std::vector<void*> ItemClasses() {
    static std::vector<void*> cls;
    static std::string map;
    static void* pawn = nullptr;  // a reload of the same map: new player, new class objects maybe
    static DWORD at = 0;
    const std::string m = CurrentMapName();
    void* pw = ReadLocalPlayer().pawn;
    if (m == map && pw == pawn && !cls.empty() && GetTickCount() - at < 60000) return cls;
    map = m, pawn = pw, at = GetTickCount();
    std::set<void*> seen;
    for (void* spec : FindObjectsOfClass("LootItemSpecification", "", 20000)) {
        void* c = GetObjectProp(spec, "ItemClass");
        if (c) seen.insert(c);
    }
    cls.assign(seen.begin(), seen.end());
    return cls;
}
int ItemCount(void* pawn, void* cls) {
    uint8_t p[8] = {};
    memcpy(p, &cls, 4);
    return CallFunction(pawn, L"GetNumberOfItems", p, sizeof(p)) ? *reinterpret_cast<int32_t*>(p + 4) : -1;
}
OwnState ReadOwn(void* pawn) {
    OwnState o;
    o.map = CurrentMapName();
    int n = 0;
    if (!CallFunction(pawn, L"GetNumAvailablePlasmids", &n, 4) || n <= 0 || n > 64) return o;
    for (int i = 0; i < n; ++i) {
        std::string nm;
        if (!PlasmidName(pawn, i, nm)) continue;
        // A plasmid whose IsPlasmidEquipped faults (null + 0x548 at exe+0x8d0811: Eden guest 04:16 after the Abyss ->
        // Eden travel, every 2 s) is asked once, then skipped for this pawn.
        static void* badPawn = nullptr;
        static std::set<std::string> bad;
        if (badPawn != pawn) badPawn = pawn, bad.clear();
        if (bad.count(nm)) continue;  // not kept either: the arrival restore would add the bare name again
        uint8_t q[12] = {};
        const bool asked = NameCall(pawn, L"IsPlasmidEquipped", nm, q, sizeof(q));
        if (!asked) {
            // Cause (exe+0x8d0811 disassembled): IsPlasmidEquipped looks the name up in the PlasmidManager and reads
            // +0x548 of what it finds; for this name it found nothing. The name was in the available list without
            // a plasmid definition behind it: an earlier parity copy put the host's research tonic there with
            // TestAddAvailablePlasmid (a name only; research loads the definition when it grants one), and it lived on in the
            // guest's own saved state. A load of a save builds the definitions (the same guest, loaded from the host's
            // QuickSave at 04:23, had the tonic and no fault), so a name kept across a travel by the arrival restore
            // (also TestAddAvailablePlasmid) can be bare too. First AddAvailablePlasmid, the game's own grant that loads
            // the definition; if the lookup still fails, the bare name is taken off the list.
            // (Was: AddAvailablePlasmid, else RemoveAvailablePlasmid.) Live check (Gulag arrival, 2026-12-25 05:47): AddAvailablePlasmid and RemoveAvailablePlasmid fault at the
            // same lookup (exe+0x8d0811), so neither can load or remove it. The name is taken off the
            // PlasmidManager's AvailablePlasmids array directly instead: when it is the last entry (it was: the
            // tonic came last), the array's count is lowered by one. No native call, nothing freed.
            bad.insert(nm);
            void* pm = GetObjectProp(pawn, "PlasmidManager");
            const int ao = pm ? CheckedPropOffset(pm, "AvailablePlasmids", "ArrayProperty", 12) : -1;
            int* num = ao >= 0 ? reinterpret_cast<int*>(static_cast<uint8_t*>(pm) + ao + 4) : nullptr;
            const bool last = num && *num == n && i == n - 1;
            if (last) --*num;
            Log("parity: IsPlasmidEquipped(%s) failed (no plasmid definition here): %s", nm.c_str(),
                last ? "the bare name was the last AvailablePlasmids entry: removed (count lowered)"
                     : num ? "not the last entry: left in the list, skipped" : "no AvailablePlasmids array: skipped");
            if (last) break;  // the list is one shorter now
            continue;
        }
        o.available.push_back(nm);
        if (q[8] & 1) {
            uint8_t t[12] = {};
            const int track = NameCall(pawn, L"GetTrackForPlasmid", nm, t, 9) ? t[8] : -1;
            o.equipped.push_back({nm, track});
        }
    }
    for (int t = 0; t < 4; ++t) {
        uint8_t p[8] = {};
        p[0] = static_cast<uint8_t>(t);
        o.slots[t] = CallFunction(pawn, L"GetNumTrackSlots", p, sizeof(p)) ? *reinterpret_cast<int32_t*>(p + 4) : 0;
    }
    o.adam = IntProp(pawn, "ADAM");
    o.credits = IntProp(pawn, "Credits");
    o.rescued = IntProp(pawn, "NumGatherersRescued");
    o.harvested = IntProp(pawn, "NumGatherersHarvested");
    CallFunction(pawn, L"GetBioAmmo", &o.eve, 4);
    for (void* h : FindObjectsOfClass("Holdable", "", 400)) {
        if (!ActorLive(h) || GetObjectProp(h, "Holder") != pawn) continue;
        void* cls = *reinterpret_cast<void**>(static_cast<uint8_t*>(h) + 0x30);
        const std::string cp = ObjectPath(cls);
        if (cp.compare(0, 8, "Weapons.") == 0 && std::find(o.weapons.begin(), o.weapons.end(), cp) == o.weapons.end()) {
            o.weapons.push_back(cp);
            OwnState::Rounds r;
            const int ro = CheckedPropOffset(h, "RoundsRemaining", "IntProperty", 4);
            if (ro >= 0) memcpy(&r.current, static_cast<uint8_t*>(h) + ro, 4);
            const int ao = CheckedPropOffset(h, "AmmoRoundsRemaining", "ArrayProperty", 12);
            if (ao >= 0) {
                struct { int32_t* data; int32_t num, max; } a{};
                memcpy(&a, static_cast<uint8_t*>(h) + ao, sizeof(a));
                if (a.data && a.num > 0 && a.num <= 8) r.perAmmo.assign(a.data, a.data + a.num);
            }
            if (void* am = GetObjectProp(h, "CurrentAmmoSelection")) r.ammo = ObjectPath(am);
            o.rounds[cp] = r;
        }
    }
    for (void* c : ItemClasses()) {
        const int k = ItemCount(pawn, c);
        if (k > 0) o.items.push_back({ObjectPath(c), k});
    }
    o.valid = true;
    return o;
}
std::string Describe(const OwnState& o) {
    std::string s = "ADAM " + std::to_string(o.adam) + ", money " + std::to_string(o.credits) + ", EVE " + std::to_string(static_cast<int>(o.eve)) + ", sisters " + std::to_string(o.rescued) + "/" + std::to_string(o.harvested) + ", equipped";
    for (auto& e : o.equipped) s += " " + e.first;
    s += ", slots " + std::to_string(o.slots[0]) + "/" + std::to_string(o.slots[1]) + "/" + std::to_string(o.slots[2]) + "/" +
         std::to_string(o.slots[3]) + ", " + std::to_string(o.available.size()) + " available, " + std::to_string(o.weapons.size()) +
         " weapons, rounds";
    for (auto& r : o.rounds) {
        const size_t dot = r.first.find_last_of('.');
        s += " " + r.first.substr(dot == std::string::npos ? 0 : dot + 1) + "=" + std::to_string(r.second.current);
        for (size_t i = 0; i < r.second.perAmmo.size(); ++i) s += (i ? "/" : "[") + std::to_string(r.second.perAmmo[i]);
        if (!r.second.perAmmo.empty()) s += "]";
    }
    s += ", items";
    for (auto& it : o.items) {
        const size_t dot = it.first.find_last_of('.');
        s += " " + it.first.substr(dot == std::string::npos ? 0 : dot + 1) + "=" + std::to_string(it.second);
    }
    return s;
}
// Every live Holdable whose Holder is this pawn: path, address, bDeleteMe, Owner (duplicate weapon check after travel).
// `all`: a Holdable list already walked (the arrival restore walks once and logs from it).
std::string HeldList(void* pawn, const std::vector<void*>* all = nullptr) {
    std::string s;
    int n = 0;
    const std::vector<void*> walked = all ? std::vector<void*>() : FindObjectsOfClassFresh("Holdable", "", 400);
    for (void* h : all ? *all : walked) {
        if (!ActorLive(h) || GetObjectProp(h, "Holder") != pawn) continue;
        char b[64];
        snprintf(b, sizeof(b), "@%p del%d own%s", h, GetBoolProp(h, "bDeleteMe"), GetObjectProp(h, "Owner") == pawn ? "=pawn" : "!=pawn");
        s += " [" + ObjectPath(h) + " " + b + "]";
        ++n;
    }
    return std::to_string(n) + ":" + s;
}
void RestoreOwn(void* pawn, const OwnState& k) {
    g_gainRebaseUntil = GetTickCount() + 10000;  // what is put back is this player's own, never a story grant
    {
        const std::vector<void*> cached = FindObjectsOfClass("Holdable", "", 400);  // a log line: the cached index will do
        Log("parity: arrival held objects before the restore: %s", HeldList(pawn, &cached).c_str());
    }
    InvalidateScanIndex();  // `before` must see weapons given moments ago (parity), or they are given twice
    const OwnState before = ReadOwn(pawn);
    for (auto& nm : k.available)
        if (std::find(before.available.begin(), before.available.end(), nm) == before.available.end()) {
            uint8_t a[12] = {};
            a[8] = 1;
            NameCall(pawn, L"TestAddAvailablePlasmid", nm, a, sizeof(a));
        }
    for (int t = 0; t < 4; ++t)
        for (int i = 0, have = before.slots[t]; i < 6 && have < k.slots[t]; ++i) {
            int32_t tt = t;
            CallFunction(pawn, L"TestUnlockTrackSlot", &tt, sizeof(tt));
            uint8_t p[8] = {};
            p[0] = static_cast<uint8_t>(t);
            have = CallFunction(pawn, L"GetNumTrackSlots", p, sizeof(p)) ? *reinterpret_cast<int32_t*>(p + 4) : k.slots[t];
        }
    // The same tonics in the same slots: everything off, then each track's own in its order.
    CallFunction(pawn, L"TestUnEquipAllPlasmids", nullptr, 0);
    int next[4] = {};
    for (auto& e : k.equipped) {
        const int t = e.second >= 0 && e.second < 4 ? e.second : 0;
        uint8_t p[12] = {};
        const int32_t slot = next[t]++;
        FNameValue nv;
        if (!LookupName(e.first.c_str(), nv)) continue;
        memcpy(p, &nv, sizeof(nv));
        memcpy(p + 8, &slot, 4);
        CallFunction(pawn, L"TestEquipPlasmid", p, sizeof(p));
    }
    const int off = CheckedPropOffset(pawn, "ADAM", "IntProperty", 4);
    if (off >= 0 && k.adam >= 0) *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(pawn) + off) = k.adam;
    const int coff = CheckedPropOffset(pawn, "Credits", "IntProperty", 4);
    if (coff >= 0 && k.credits >= 0) *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(pawn) + coff) = k.credits;
    for (auto [prop, v] : {std::pair<const char*, int>{"NumGatherersRescued", k.rescued}, {"NumGatherersHarvested", k.harvested}}) {
        const int so = CheckedPropOffset(pawn, prop, "IntProperty", 4);
        if (so >= 0 && v >= 0) *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(pawn) + so) = v;
    }
    float eve = 0.f;
    if (k.eve >= 0.f && CallFunction(pawn, L"GetBioAmmo", &eve, 4) && k.eve != eve) {
        float d = k.eve - eve;
        CallFunction(pawn, L"AddBioAmmo", &d, sizeof(d));
    }
    for (auto& w : k.weapons)
        if (std::find(before.weapons.begin(), before.weapons.end(), w) == before.weapons.end()) {
            static wchar_t wbuf[96];
            size_t j = 0;
            for (; j < w.size() && j < 95; ++j) wbuf[j] = static_cast<wchar_t>(w[j]);
            wbuf[j] = 0;
            struct { wchar_t* data; int32_t num, max; } str{wbuf, static_cast<int32_t>(j + 1), static_cast<int32_t>(j + 1)};
            uint8_t parms[24] = {};
            memcpy(parms, &str, sizeof(str));
            const int size = FunctionParmsSize(pawn, L"GiveWeapon");
            if (size > 0 && size <= 24) CallFunction(pawn, L"GiveWeapon", parms, static_cast<size_t>(size));
            InvalidateScanIndex();
        }
    // Loaded rounds per weapon (also for weapons the arrival already had: a host save load gives the host's).
    int roundsSet = 0;
    const std::vector<void*> heldNow = FindObjectsOfClassFresh("Holdable", "", 400);  // one fresh walk for both uses below
    for (void* h : heldNow) {
        if (!ActorLive(h) || GetObjectProp(h, "Holder") != pawn) continue;
        const std::string cp = ObjectPath(*reinterpret_cast<void**>(static_cast<uint8_t*>(h) + 0x30));
        auto it = k.rounds.find(cp);
        if (it == k.rounds.end()) continue;
        const OwnState::Rounds& r = it->second;
        const int ao = CheckedPropOffset(h, "AmmoRoundsRemaining", "ArrayProperty", 12);
        if (ao >= 0 && !r.perAmmo.empty()) {
            struct { int32_t* data; int32_t num, max; } a{};
            memcpy(&a, static_cast<uint8_t*>(h) + ao, sizeof(a));
            if (a.data && a.num == static_cast<int32_t>(r.perAmmo.size())) memcpy(a.data, r.perAmmo.data(), r.perAmmo.size() * 4);
        }
        // The magazine of the selected ammo: only when the same ammo is selected (a fresh weapon starts on its default).
        void* am = GetObjectProp(h, "CurrentAmmoSelection");
        const int ro = CheckedPropOffset(h, "RoundsRemaining", "IntProperty", 4);
        if (ro >= 0 && r.current >= 0 && am && ObjectPath(am) == r.ammo) memcpy(static_cast<uint8_t*>(h) + ro, &r.current, 4);
        ++roundsSet;
    }
    if (!k.rounds.empty()) Log("parity: own magazine rounds put back on %d held weapon objects (%u weapon classes kept); held now %s", roundsSet, static_cast<unsigned>(k.rounds.size()), HeldList(pawn, &heldNow).c_str());
    // Item counts (money, hypos, ammo) to what they were: GiveItemClass for the missing ones, UseUpItem for extra
    // (the host's counts after a load of its save; a fresh player's start items after `open`).
    {
        std::map<std::string, void*> byPath;
        for (void* c : ItemClasses()) byPath[ObjectPath(c)] = c;
        std::map<std::string, int> want;
        for (auto& it : k.items) want[it.first] = it.second;
        for (auto& it : before.items) want.emplace(it.first, 0);
        for (auto& wp : want) {
            auto f = byPath.find(wp.first);
            if (f == byPath.end()) { Log("parity: own item %s (%d) is not in this map's item list", wp.first.c_str(), wp.second); continue; }
            const std::pair<void*, int> w{f->second, wp.second};
            const int now = ItemCount(pawn, w.first);
            if (now < 0 || now == w.second) continue;
            if (w.second > now) {
                uint8_t p[12] = {};
                const int32_t amt = w.second - now;
                memcpy(p, &amt, 4);
                memcpy(p + 4, &w.first, 4);
                CallFunction(pawn, L"GiveItemClass", p, 8);
            } else {
                uint8_t p[8] = {};
                const int32_t amt = now - w.second;
                memcpy(p, &w.first, 4);
                memcpy(p + 4, &amt, 4);
                CallFunction(pawn, L"UseUpItem", p, sizeof(p));
            }
        }
    }
    Log("parity: own state kept across the level change: was [%s], arrived [%s], now [%s]", Describe(k).c_str(),
        Describe(before).c_str(), Describe(ReadOwn(pawn)).c_str());
}
}  // namespace

// ---- a fresh joiner's start (12-27 user decision, all games) ----------------------------------------------------
// A first join loads the host's save, so the guest arrived with everything the host had: its tonics, its bought or
// picked plasmids, its money and ADAM (against "loot only to the picker"). Now a fresh joiner keeps only the story kit:
// the host's weapons (and their ammo) and the story's plasmids. Its own tonics, other plasmids, money and ADAM come
// from its last session with this host (saved per host and profile, coop_saves\), else they start at 0. A guest dead
// at a level change keeps its last recorded state the same way (g_own is not overwritten while it has no pawn).
namespace {
bool g_freshJoinPending = false, g_ownSaveReady = false;
DWORD g_freshJoinAt = 0;
void* g_freshJoinPawn = nullptr;
std::string SafePart(std::string v) { return wire::SafeFilePart(std::move(v)); }
std::string HostNameNow() {
    for (const auto& r : RemotePlayers()) if (r.id == 0) return r.name;
    return "";
}
// Own-items files are keyed by the host's SteamID, or the address and port joined (wire::OwnSaveHostKey), and only
// while a host is connected (its display name is shown in the log, never used as the key).
std::string HostKeyNow() {
    if (HostNameNow().empty()) return "";
    const Config& c = Cfg();
    return wire::OwnSaveHostKey(c.transport == NetTransport::Steam, c.steamHost, c.address, c.port);
}
std::wstring OwnSaveDir() {
    std::wstring dir = ConfigPath();
    const size_t sl = dir.find_last_of(L"\\/");
    dir = (sl == std::wstring::npos ? L"." : dir.substr(0, sl)) + L"\\coop_saves";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}
std::wstring OwnSavePath(const std::string& hostKey) {
    const std::string f = "own_" + SafePart(hostKey) + "_" + SafePart(Cfg().playerName) + ".txt";
    return OwnSaveDir() + L"\\" + std::wstring(f.begin(), f.end());
}
// A file saved before the files were keyed by host was named after the host's display name: it is moved to the new
// key once, when there is none under the new key yet.
void MigrateNamedOwnSave(const std::string& hostKey) {
    const std::string name = HostNameNow();
    if (name.empty() || hostKey.empty()) return;
    const std::wstring now = OwnSavePath(hostKey);
    if (GetFileAttributesW(now.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    const std::wstring old = OwnSavePath(name);
    if (GetFileAttributesW(old.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    Log("parity: own items saved under the host's name moved to its new key -> %d", MoveFileW(old.c_str(), now.c_str()) ? 1 : 0);
}
// What is the player's own (saved; not the story kit): every tonic, plasmids that are not the story's, slots, ADAM, money.
void WriteOwnSave(const OwnState& o) {
    const std::string host = HostKeyNow();
    if (host.empty() || !o.valid) return;
    wire::OwnSave os;
    os.adam = o.adam, os.credits = o.credits;
    for (int i = 0; i < 4; ++i) os.slots[i] = o.slots[i];
    os.available = o.available;
    os.equipped = o.equipped;
    const std::string t = wire::FormatOwnSave(os);
    static std::string last;
    if (t == last) return;
    last = t;
    const std::wstring path = OwnSavePath(host);
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD w = 0;
    WriteFile(f, t.data(), static_cast<DWORD>(t.size()), &w, nullptr);
    CloseHandle(f);
}
bool ReadOwnSave(const std::string& host, OwnState& o) {
    MigrateNamedOwnSave(host);
    const std::wstring path = OwnSavePath(host);
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    std::string t(64 * 1024, '\0');
    DWORD r = 0;
    ReadFile(f, &t[0], static_cast<DWORD>(t.size()), &r, nullptr);
    CloseHandle(f);
    t.resize(r);
    const wire::OwnSave w = wire::ParseOwnSave(t);
    o.adam = w.adam, o.credits = w.credits;
    for (int i = 0; i < 4; ++i) o.slots[i] = w.slots[i];
    o.available.insert(o.available.end(), w.available.begin(), w.available.end());
    o.equipped.insert(o.equipped.end(), w.equipped.begin(), w.equipped.end());
    o.valid = true;
    return true;
}
bool IsOwnNotStory(const std::string& t) { return wire::IsOwnNotStory(t, g_personalElsewhere, g_myOwnGains); }
void ApplyFreshJoinKit(void* pawn) {
    const OwnState arrived = ReadOwn(pawn);
    int removed = 0;
    for (auto& nm : arrived.available) {
        if (!IsOwnNotStory(nm)) continue;
        uint8_t a[8] = {};
        removed += NameCall(pawn, L"TestRemoveAvailablePlasmid", nm, a, sizeof(a)) ? 1 : 0;
    }
    // The story's plasmids stay equipped where the host had them; the host's tonics are gone from the slots.
    CallFunction(pawn, L"TestUnEquipAllPlasmids", nullptr, 0);
    int next[4] = {};
    for (auto& e : arrived.equipped) {
        if (IsOwnNotStory(e.first)) continue;
        const int tr = e.second >= 0 && e.second < 4 ? e.second : 0;
        uint8_t p[12] = {};
        const int32_t slot = next[tr]++;
        FNameValue nv;
        if (!LookupName(e.first.c_str(), nv)) continue;
        memcpy(p, &nv, sizeof(nv));
        memcpy(p + 8, &slot, 4);
        CallFunction(pawn, L"TestEquipPlasmid", p, sizeof(p));
    }
    const int off = CheckedPropOffset(pawn, "ADAM", "IntProperty", 4);
    if (off >= 0) *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(pawn) + off) = 0;
    const int coff = CheckedPropOffset(pawn, "Credits", "IntProperty", 4);
    if (coff >= 0) *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(pawn) + coff) = 0;
    const std::string host = HostNameNow(), hostKey = HostKeyNow();
    OwnState saved;
    const bool have = !hostKey.empty() && ReadOwnSave(hostKey, saved);
    Log("parity: fresh join: the host's own items taken off (%d tonics or own plasmids removed, ADAM %d and money %d -> 0); "
        "story kit kept: %s; my last session with %s: %s",
        removed, arrived.adam, arrived.credits, Describe(ReadOwn(pawn)).c_str(), host.empty() ? "?" : host.c_str(),
        have ? "found, put back" : "none (own items start at 0)");
    if (have) {
        OwnState k = saved;
        const OwnState now = ReadOwn(pawn);
        for (auto& nm : now.available)  // the story kit stays available and equipped too
            if (std::find(k.available.begin(), k.available.end(), nm) == k.available.end()) k.available.push_back(nm);
        if (k.equipped.empty()) k.equipped = now.equipped;
        k.items = now.items;  // ammo and hypos: the kit's, not the save's
        k.eve = -1.f;
        k.rescued = k.harvested = -1;
        RestoreOwn(pawn, k);
    }
    g_ownSaveReady = true;
}
}  // namespace
void NoteTestKitGrant() { g_testKitUntil = GetTickCount() + 10000; }
void ExpectFreshJoin() {
    g_freshJoinPending = true;
    g_freshJoinAt = GetTickCount();
    g_freshJoinPawn = ReadLocalPlayer().pawn;
    g_ownSaveReady = false;
    Log("parity: fresh join: the story kit only, my own items from my last session with this host");
}

bool KeepPending() { return g_keep.valid; }
void DebugInventory() {
    LocalPlayer p = ReadLocalPlayer();
    if (p.pawn) Log("inv: %s", Describe(ReadOwn(p.pawn)).c_str());
    if (p.pawn) Log("inv: held objects: %s", HeldList(p.pawn).c_str());
}
bool KeepOwnStateAcross(const char* why) {
    if (IsHost() || !KeepOwnEnabled() || !g_own.valid) return false;
    g_keep = g_own;
    g_keepAt = GetTickCount();
    g_keepPawn = ReadLocalPlayer().pawn;
    g_newPawnAt = 0;
    Log("parity: keeping my own state across %s: %s", why, Describe(g_keep).c_str());
    return true;
}

void UpdateOwnState() {
    if (IsHost() || !IsNetActive() || ModesAny() || !KeepOwnEnabled()) return;
    static DWORD last = 0, mapSince = 0;
    static std::string lastMap;
    const DWORD now = GetTickCount();
    if (now - last < 2000) return;
    last = now;
    LocalPlayer p = ReadLocalPlayer();
    if (!p.pawn) { mapSince = 0; g_keepPawn = nullptr; return; }
    const std::string map = CurrentMapName();
    if (map != lastMap || !mapSince) lastMap = map, mapSince = now;
    if (g_freshJoinPending) {
        if (now - g_freshJoinAt > 180000) { g_freshJoinPending = false; Log("parity: fresh join: no arrival in 3 min"); return; }
        if (p.pawn == g_freshJoinPawn) return;
        if (!g_newPawnAt) g_newPawnAt = now;
        if (now - g_newPawnAt < 3000) return;
        g_freshJoinPending = false;
        g_newPawnAt = 0;
        ApplyFreshJoinKit(p.pawn);
        return;
    }
    if (g_keep.valid) {
        if (now - g_keepAt > 180000) { Log("parity: own state not put back (no arrival in 3 min)"); g_keep.valid = false; return; }
        // The same map name again (a reload of the map the guest was on) leaves the map check alone: the arrival is
        // the new player object, there 3 s.
        if (p.pawn == g_keepPawn) return;
        if (!g_newPawnAt) g_newPawnAt = now;
        if (now - g_newPawnAt < 3000) return;
        RestoreOwn(p.pawn, g_keep);
        g_keep.valid = false;
        return;
    }
    if (now - mapSince < 6000) return;  // not while the arrival settles
    g_own = ReadOwn(p.pawn);
    if (g_ownSaveReady) WriteOwnSave(g_own);  // never the host's items before a fresh join's kit is applied
}

void ExpectSnapshotArrival(const char* map) {
    g_arrivalMap = map ? map : "";
    Log("parity: expecting the host's snapshot on %s", g_arrivalMap.c_str());
}
void StartParity() {
    RegisterMsgHandler(kMsgParity, &OnParityMsg);
    RegisterMsgHandler(kMsgQuest, &OnQuestMsg);
    RegisterMsgHandler(kMsgMelt, &OnMeltMsg);
    RegisterMsgHandler(kMsgGrant, &OnGrantMsg);
    RegisterMsgHandler(kMsgPersonal, &OnPersonalMsg);
    RegisterEventHook("VengeanceShared.ReactiveActor.TakeDamage", &IceHitBefore, true);
    RegisterEventHook("VengeanceShared.ReactiveActor.TakeDamage", &IceHitAfter, false);
    RegisterEventHook("VengeanceShared.ReactiveActor.OnAcquiredState", &IceStateAcquired, true);
}

void UpdateParity() {
    if (IsNetActive() && !ModesAny()) UpdateMeltSync();  // every copy: guests melt ice too
    if (IsNetActive() && !ModesAny()) UpdateQuestSync();  // guests send their own progress to the host (OnGuestQuestMsg)
    if (IsNetActive() && !ModesAny()) GainTick(false);
    if (!IsNetActive() || !IsHost() || ModesAny()) return;
    static DWORD last = 0;
    const DWORD now = GetTickCount();
    if (now - last < 5000) return;
    last = now;
    GainTick(true);  // its own gains told before the list goes out
    const ParityMsg m = Collect();
    if (!m.map[0]) return;
    SendMsg(kMsgParity, &m, sizeof(m), kToAll);
    static std::string lastQuest;
    if (lastQuest != m.quest) Log("parity: host quest now %s (ADAM %d, plasmids %s)", m.quest, m.adam, m.plasmids), lastQuest = m.quest;
}
// A sister another player resolved (world.cpp sister turns): the host's active Little Sister quest is moved one
// objective on, as its own rescue or harvest would have (the guest's choice did not count here, 16:16).
bool CreditSisterObjective(const char* why) {
    LocalPlayer p = ReadLocalPlayer();
    void* qm = p.pawn ? GetObjectProp(p.pawn, "QuestManager") : nullptr;
    if (!qm) return false;
    for (void* q : FindObjectsOfClass("Quest", "", 400)) {
        const std::string name = ObjectName(q);
        if (name.find("Sister") == std::string::npos) continue;
        const QuestState st = ReadQuest(q);
        if (!st.active || st.completed || st.failed) continue;
        const bool ok = CallQuestFn(qm, L"OnCompletedQuestObjective", name.c_str(), st.done);  // the next objective's index
        Log("quests: %s: %s objective %d -> %d (OnCompletedQuestObjective %d)", why, name.c_str(), st.done, ReadQuest(q).done, ok);
        return ok;
    }
    Log("quests: %s: no active Little Sister quest here", why);
    return false;
}
}  // namespace coop
