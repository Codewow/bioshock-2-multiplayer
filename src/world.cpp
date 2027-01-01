// In-level progression sync (BS1 world.cpp, phase 1). Messages 100-101.
//
// Every player "use" goes through ShockPlayerController.DispatchOnUsedEvents(UsableObject) (same name and
// layout as BS1: the used object at +0). It is watched with a ProcessEvent before-hook. The used object
// is identified by its object path, the same on every copy that loaded the same save.
//   - buttons, switches, levers, story panels, audio diaries (ReactiveActors): the other copies replay
//     the same use on their own player (DispatchOnUsedEvents with the same object);
//   - pickups: the user keeps it; once it is really gone here (a refused pickup stays) it is removed
//     (Destroy, else hidden + no collision) on every other copy. Shared loot, like BS1's default;
//   - machines, keypads, vending, hacking, containers and anything with a menu: the use itself is local
//     (menus and purchases are per player); their shared results (hacks, a keypad opened with the right
//     code, door lock state) are synced below (message 102).
// Scripted events that follow from these uses (doors unlocked by a button, Kismet-style triggers on a
// pickup) then run on every copy by themselves. Doors that open on touch: doors.cpp.
#include "perf.h"
#include "world.h"
#include "wire_policy.h"
#include "nametags.h"
#include "input_isolation.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cctype>
#include <map>
#include <set>
#include <cstring>
#include <string>
#include <vector>

#include "combat.h"
#include "engine.h"
#include "log.h"
#include "net.h"
#include "puppets.h"
#include "parity.h"
#include "rep.h"
#include "scripthook.h"
#include "triggers.h"
#include "modes.h"
#include "wire_str.h"

namespace coop {
namespace {
enum : uint8_t { kMsgUsed = 100, kMsgPickedUp = 101, kMsgHacked = 102, kMsgTk = 103, kMsgHackDone = 104, kMsgAlarm = 105, kMsgSister = 106, kMsgGift = 107, kMsgLoot = 108, kMsgTrap = 109, kMsgPickupHeld = 114, kMsgPickupUndo = 115 };
#pragma pack(push, 1)
struct WorldMsg {
    char cls[64];
    char path[160];
};
#pragma pack(pop)
// Bound wire strings (wire_str.h): a class or path that does not fit is never sent cut (it would name nothing): false
// (logged), and the caller skips the message.
bool PutObj(WorldMsg& m, const std::string& cls, const std::string& path) {
    if (wire::Put(m.cls, cls) && wire::Put(m.path, path)) return true;
    LogWireSkip("world object class / path", path);
    return false;
}
bool g_replaying = false;  // our own replay: not sent again

bool NameHas(const std::string& s, const char* part) {
    std::string a = s, b = part;
    for (auto& c : a) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    for (auto& c : b) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return a.find(b) != std::string::npos;
}

// The Little Sister vent (put her in: harvest/rescue): replayed so the guest sees her climb in too.
bool IsSisterVent(void* obj) { return NameHas(ClassName(obj), "GathererVent"); }
DWORD g_ventReplayAt = 0;

bool ReplayableUse(void* obj) {
    if (IsSisterVent(obj)) return true;
    if (!IsA(obj, "ReactiveActor") || IsA(obj, "Pickup")) return false;
    if (IsA(obj, "StaticMeshContainer") || IsA(obj, "AnimatedContainer") || IsA(obj, "KeypadContainer")) return false;
    const std::string cls = ClassName(obj);
    // "Gene" (gene machines) is not "Generic": Gulag's GenericSwitch2/3 (BroRoom1Prep / BroRoom2Prep buttons) were
    // local only, so their reaction scripts ran on the user's copy alone (12-31 04:00, Script33 'MedPedButtonScript').
    if (NameHas(cls, "Generic") && !NameHas(cls, "Container") && !GetObjectProp(obj, "Container")) return true;
    for (const char* menu : {"Keypad", "Vend", "Machine", "Gatherer", "Station", "Bank", "Circus", "Inventor",
                             "Upgrade", "Hack", "Camera", "Turret", "Booty", "Corpse", "Container", "Gene",
                             "Bathysphere", "Train", "Little", "Sister", "Research", "Bot"}) {
        if (NameHas(cls, menu)) return false;
    }
    if (GetObjectProp(obj, "Container")) return false;
    return true;
}

DWORD g_testPauseUntil = 0;  // !pickfail: when its test pause ends
struct LocalPickup {
    void* obj;
    std::string cls, path;
    DWORD at;
    DWORD used = 0;     // when it was used (at is moved on while the game is paused)
    bool sent = false;  // the others were told already (the pickup's own box paused the game)
};
std::vector<LocalPickup> g_pickups;  // local pickups waiting to be confirmed
// How long a used pickup may stay before it counts as refused. A gene tonic opens the tonic screen (EQUIP / STORE IN GENE
// BANK), and the actor goes only when the player chooses (12-27 09:11, Ghetto: still there 4 s after the use, gone after
// EQUIP); a player may read the choices for a while, so tonics get 2 minutes of unpaused time.
// A plasmid pickup opens the plasmid screen the same way (09:27 Hypno_Plasmid_Pickup0), a lore item the LORE ITEMS reader.
DWORD WaitMs(const std::string& cls) {
    return cls.find("_Tonic") != std::string::npos || cls.find("_Plasmid") != std::string::npos ||
                   cls.find("NarrativeCollectible") != std::string::npos
               ? 120000u
               : 4000u;
}

bool Gone(void* obj, const std::string& path) {
    if (!ObjectInGObjects(obj) || ObjectPath(obj) != path) return true;
    return GetBoolProp(obj, "bDeleteMe") == 1 || GetBoolProp(obj, "bPendingDelete") == 1 || GetBoolProp(obj, "bHidden") == 1 ||
           GetBoolProp(obj, "bCollideActors") == 0;
}

void Send(uint8_t type, void* obj, const std::string& path) {
    WorldMsg m{};
    if (!PutObj(m, ClassName(obj), path)) return;
    SendMsg(type, &m, sizeof(m), kToAll);
}

// Little Sister gifts (Tenenbaum's / the sisters' "save reward": a container a level script reveals after this player's
// rescues, e.g. Gallery Script129 CheckPlayerEarnedSaveReward -> RevealSaveReward1 -> SaveReward1_ContainerA). Chooser
// only (2026-12-25): the script runs on the rescuer's copy only (its MessagePlayerSavedGatherer), and the container is a
// local use, but parity copied the host's ADAM and plasmid/tonic gains to guests. A use of one is sent (msg 107) so the
// others do not copy what comes out of it.
std::string LabelText(void* a) {
    const int off = a ? FindPropertyOffset(a, "Label") : -1;
    return off >= 0 ? NameEntryText(*reinterpret_cast<FNameValue*>(static_cast<uint8_t*>(a) + off)) : "";
}
bool IsSisterGift(void* obj) {
    return obj && (NameHas(ClassName(obj), "SaveReward") || NameHas(LabelText(obj), "SaveReward")) && IsA(obj, "Actor");
}
DWORD g_giftUntil = 0;
void* g_myGift = nullptr;  // the gift this player opened last, and when
DWORD g_myGiftAt = 0;
// Pickups this player used, by item name ("HackersDelight_Tonic_Pickup" -> "HackersDelight_Tonic") -> when: a tonic gained
// right after is this player's own pickup (picker only), not a story grant (parity GainTick).
std::map<std::string, DWORD> g_myPickupUses;
bool GiftNear(const FVector& a, const FVector& b) {
    const float dx = a.X - b.X, dy = a.Y - b.Y, dz = a.Z - b.Z;
    return dx * dx + dy * dy + dz * dz < 300.f * 300.f;
}

// Bodies whose loot container came from this copy's hidden twin (container -> the replica body).
std::map<void*, void*> g_lootBody;
// A replica body with no LootContainer takes its hidden local twin's (same class; same label, or none on the replica).
bool BorrowTwinLoot(void* body) {
    const std::string cls = ClassName(body);
    const int off = CheckedPropOffset(body, "LootContainer", "ObjectProperty", 4);
    if (off < 0) return false;
    if (GetObjectProp(body, "LootContainer")) return true;
    const std::string bl = LabelText(body);
    for (void* o : FindObjectsOfClass(cls.c_str(), "", 64)) {
        if (o == body || ClassName(o) != cls || !RepIsHiddenLocal(o) || !GetObjectProp(o, "LootContainer")) continue;
        // A spawned replica keeps the default label, its own name (Gulag's Sinclair0 replica vs its twin's
        // GUL_Boiler3HuntArrow, 12-31 01:07: "refused: no loot here" and the GetKey2 key was out of g1's reach).
        if (!(LabelText(o) == bl || bl.empty() || bl == "None" || bl == ObjectName(body))) continue;
        const int toff = CheckedPropOffset(o, "LootContainer", "ObjectProperty", 4);
        if (toff < 0) continue;
        void* c = GetObjectProp(o, "LootContainer");
        *reinterpret_cast<void**>(static_cast<uint8_t*>(body) + off) = c;
        *reinterpret_cast<void**>(static_cast<uint8_t*>(o) + toff) = nullptr;
        if (g_lootBody.size() < 256) g_lootBody[c] = body;
        Log("world: the host enemy body %s had no loot here: it takes %s from my own %s", ObjectPath(body).c_str(),
            ObjectPath(c).c_str(), ObjectPath(o).c_str());
        return true;
    }
    return false;
}

bool StoryPickup(void* obj);
bool OnDispatchUse(void* /*controller*/, void* /*func*/, void* parms) {
    if (g_replaying || !IsNetActive() || !parms) return false;
    void* obj = *static_cast<void**>(parms);
    if (!obj) return false;
    const std::string path = ObjectPath(obj), cls = ClassName(obj);
    if (IsSisterGift(obj)) {
        Send(kMsgGift, obj, path);
        g_myGift = obj, g_myGiftAt = GetTickCount();
        Log("gift: I opened my Little Sister gift %s (%s) -> told the others (chooser only)", path.c_str(), cls.c_str());
    }
    // A guest's use of a host enemy's body: a replica the guest spawned for the host's enemy has no LootContainer, and
    // the game's search read it (Gulag 12-30 22:58: Sinclair0's body, exception at exe+0x8a7322 reading 0x5c). When this
    // copy's own twin of that enemy (same class and label, hidden as not in the host's game: Sinclair1, with the key for
    // GUL_GetKey2) has one, the body takes it, so the guest searches its own copy of the loot (picker only; a key or
    // quest item in it reaches every player, OnLootMsg); else the use is refused.
    // A Little Sister is never a searched body: a guest's use of its own stunned sister (her adopt / harvest prompt) was
    // refused here (RedLight 12-31 05:08, after LastChanceHarvestGatherer at the vent).
    if (!IsHost() && RepIsReplica(obj) && IsA(obj, "ShockAI") && !IsA(obj, "Gatherer") && FindPropertyOffset(obj, "LootContainer") >= 0 &&
        !GetObjectProp(obj, "LootContainer") && !BorrowTwinLoot(obj)) {
        Log("world: use of %s refused: a host enemy's body with no loot here", path.c_str());
        return true;
    }
    // Any body this player searches: its container goes out by the body's path (SendLoot). The host's own body search
    // was named by its container, which has a different name on each copy, so the guest's copy stayed full.
    if (IsA(obj, "ShockAI")) {
        void* lc = GetObjectProp(obj, "LootContainer");
        if (lc && g_lootBody.size() < 256) g_lootBody[lc] = obj;
    }
    if (!IsHost() && IsA(obj, "SecurityBot")) {
        // A Security Bot's use (Activate a dormant pre-hacked bot, Deactivate a friendly one: RedLight
        // SecurityBot_RedLight0, StartDormant + StartPreHacked) runs on the host, which owns the bots. The guest's own copy
        // is a frozen replica and stayed dormant everywhere (2026-12-26: g1 used it -> local only, MotorsEnabled 0).
        WorldMsg m{};
        if (!PutObj(m, cls, path)) return false;
        SendMsg(kMsgUsed, &m, sizeof(m), kToHost);
        Log("world: used %s (%s) -> the host does it (its bot)", path.c_str(), cls.c_str());
        return false;
    }
    // A lore item (NarrativeCollectibleItem_*) is the picker's, like a pickup: it was replayed as a use, which collected it
    // for every player and opened the LORE ITEMS reader on each copy at once (12-27 09:21, Ghetto LambsSheep0: both copies
    // stuck in the reader). Now it goes for the others once it is gone here.
    // Another player's loot, put away here (its Destroy was refused: hidden, no collision) is gone for this player too.
    // Round 20, RedLight: a direct use of the hidden Beer_Pickup1 after g1 took it gave the host a second beer.
    if (IsA(obj, "Pickup") && GetBoolProp(obj, "bHidden") == 1 && GetBoolProp(obj, "bCollideActors") == 0 && !StoryPickup(obj)) {
        Log("world: use of %s refused: another player took it (loot is the picker's)", path.c_str());
        return true;
    }
    if (IsA(obj, "Pickup") || NameHas(cls, "NarrativeCollectible")) {
        g_pickups.push_back({obj, cls, path, GetTickCount(), GetTickCount()});
        if (cls.size() > 7 && cls.compare(cls.size() - 7, 7, "_Pickup") == 0) g_myPickupUses[cls.substr(0, cls.size() - 7)] = GetTickCount();
        Log("world: using pickup %s (%s)", path.c_str(), cls.c_str());
    } else if (ReplayableUse(obj)) {
        NoteReactSource(LocalPlayerId(), obj);  // its reaction scripts may go to the host (triggers.cpp)
        Send(kMsgUsed, obj, path);
        Log("world: used %s (%s) -> replay for others", path.c_str(), cls.c_str());
    } else {
        NoteReactSource(LocalPlayerId(), obj);  // a local-only use's reaction scripts may go to the host (triggers.cpp)
        Log("world: used %s (%s) -> local only", path.c_str(), cls.c_str());
    }
    return false;
}

// Bound world lookups: a plain, specific class only (wire_policy.h WorldClassOk), and a per-peer budget of lookups that
// find nothing (wire::g_lookupPeer is the sender of the message being handled).
void* FindWorldObject(const WorldMsg& m) {
    const std::string path = m.path;
    const size_t dot = path.find_last_of('.');
    const std::string name = dot == std::string::npos ? path : path.substr(dot + 1);
    const uint8_t peer = wire::g_lookupPeer;
    const uint32_t now = GetTickCount();
    if (name.empty() || !wire::WorldClassOk(m.cls)) {
        static wire::RejectLog said;
        uint32_t k = 0;
        if (said.Note(peer, now, k)) Log("world: player %u: %u lookups refused (class '%s' too general or not a class name)", peer, k, m.cls);
        return nullptr;
    }
    if (wire::LookupMissBudget().Over(peer, now)) {
        static wire::RejectLog said;
        uint32_t k = 0;
        if (said.Note(peer, now, k)) Log("world: player %u: %u object lookups skipped (too many unknown objects this second)", peer, k);
        return nullptr;
    }
    for (void* o : FindObjectsOfClass(m.cls, name.c_str(), 16))
        if (ObjectPath(o) == path) return o;
    wire::LookupMissBudget().Charge(peer, now);
    return nullptr;
}
// An alarm's source: a level script can be one (Abyss Script628, the speakers' bots, 12-30 20:42); "Script" is too
// general for FindWorldObject, so a script is found by its exact path among the scripts of that name only.
void* AlarmSource(const WorldMsg& w) {
    if (!w.path[0]) return nullptr;
    if (strcmp(w.cls, "Script") != 0) return FindWorldObject(w);
    const std::string sp = w.path;
    const size_t dot = sp.find_last_of('.');
    if (dot == std::string::npos || dot + 1 >= sp.size()) return nullptr;
    for (void* o : FindObjectsOfClass("Script", sp.c_str() + dot + 1, 4))
        if (ObjectPath(o) == sp) return o;
    return nullptr;
}
// A world pickup (loot, lore item): the only actors the pickup messages may hide or remove.
bool PickupActor(void* obj) { return obj && (IsA(obj, "Pickup") || NameHas(ClassName(obj), "NarrativeCollectible")); }

bool ReadMsg(const uint8_t* d, size_t n, WorldMsg& m) {
    if (n < sizeof(WorldMsg)) return false;
    memcpy(&m, d, sizeof(m));
    return wire::AllTerminated(m.cls, m.path);  // never a cut class or path
}
// Another player's reported action at `at` (its use, pickup, hack, trap, Telekinesis move): that player's replicated
// place is within `reach`. The host's own reports are trusted (its copy is the authority); a player with no place known
// here is refused. Refusals are logged once per player every few seconds, with a count.
bool PeerInReach(uint8_t from, const FVector& at, float reach, const char* what, const char* path) {
    if (from == 0 || from == LocalPlayerId()) return true;
    bool known = false, ok = false;
    for (const PlayerState& r : RemotePlayers())
        if (r.id == from) known = true, ok = wire::WithinReach(r.location.X - at.X, r.location.Y - at.Y, r.location.Z - at.Z, reach);
    if (ok) return true;
    static wire::RejectLog said;
    uint32_t k = 0;
    if (said.Note(from, GetTickCount(), k))
        Log("world: player %u's %s of %s refused: %s (%u such)", from, what, path, known ? "that player is not near it" : "no place known for that player", k);
    return false;
}
bool PeerInReach(uint8_t from, void* obj, float reach, const char* what, const char* path) {
    return obj && PeerInReach(from, ActorLocation(obj), reach, what, path);
}
// Per-player rates of reported world actions (any copy: the host relays them as sent).
bool PeerRateOk(wire::RateGate& gate, uint8_t from, const char* what) {
    if (from == 0 || from == LocalPlayerId() || gate.Allow(from, GetTickCount())) return true;
    static wire::RejectLog said;
    uint32_t k = 0;
    if (said.Note(from, GetTickCount(), k)) Log("world: player %u's %s refused: over its rate (%u such)", from, what, k);
    return false;
}

void OnGiftMsg(uint8_t from, const uint8_t* d, size_t n) {
    WorldMsg m;
    if (!ReadMsg(d, n, m)) return;
    const bool was = g_giftUntil && static_cast<int>(g_giftUntil - GetTickCount()) > 0;
    g_giftUntil = GetTickCount() + 60000;
    if (!was) Log("gift: player %u opened its Little Sister gift %s: its contents are its own (not copied here for 60 s)", from, m.path);
}
void OnUsed(uint8_t from, const uint8_t* d, size_t n) {
    WorldMsg m;
    if (!ReadMsg(d, n, m)) return;
    LocalPlayer me = ReadLocalPlayer();
    void* obj = FindWorldObject(m);
    if (!obj || !me.controller) {
        static wire::RejectLog missed;  // once per player every 5 s, with the count
        uint32_t k = 0;
        if (missed.Note(from, GetTickCount(), k)) Log("world: player %u used %s, but it is not in this world (%u such)", from, m.path, k);
        return;
    }
    if (IsSisterVent(obj)) {
        // Not replayed (chooser only, 2026-12-24): the use here would be this player's own vent use, so it deployed
        // this copy's own adopted sister or answered the choice prompt with this player's reward. The user's sister is
        // hidden here by the sister mirror once she is gone on the user's copy; the quest follows by quest sync. The
        // time is kept: the host's ADAM gain from it is not added (parity).
        g_ventReplayAt = GetTickCount();
        Log("world: player %u used sister vent %s: not replayed (the chooser's own result)", from, m.path);
        return;
    }
    const bool bot = IsA(obj, "SecurityBot");
    if (bot && !IsHost()) return;
    if (!bot && !ReplayableUse(obj)) {  // the same rule the sender's copy used to share it
        Log("world: player %u used %s (%s): not a shared use, ignored", from, m.path, ClassName(obj).c_str());
        return;
    }
    {
        static wire::RateGate uses(24, 2000);  // a player's uses: a few a second at most
        if (!PeerInReach(from, obj, wire::kUseReach, "use", m.path) || !PeerRateOk(uses, from, "use")) return;
    }
    if (IsHost() && !bot) NoteReactSource(from, obj);  // that guest's reaction scripts may be mirrored here (triggers.cpp)
    g_replaying = true;
    bool ok;
    {
        ScopedNoScriptHooks quiet;
        ok = CallFunction(me.controller, L"DispatchOnUsedEvents", &obj, sizeof(obj));
    }
    g_replaying = false;
    if (bot) {
        Log("world: player %u used Security Bot %s -> done here for it (%d), motors %d", from, m.path, ok, GetBoolProp(obj, "MotorsEnabled"));
        return;
    }
    Log("world: player %u used %s -> replayed (%d)", from, m.path, ok);
}

bool StoryPickup(void* obj) {
    const std::string c = ClassName(obj);
    // Audio diaries are shared too: some carry the quest (Ghetto 20:54, gate test: BTGuest took Log_Pickup7, the clinic
    // code log; its Script942 ran on the guest only, the host's copy was removed, and GTO_GetCamera1 could never end).
    if (NameHas(c, "Log_Pickup")) return true;
    if (NameHas(c, "Ammo") || NameHas(c, "Cash") || NameHas(c, "Money") || NameHas(c, "Hypo") || NameHas(c, "Food"))
        return false;
    // The Research Camera's pickup class is ResearchVideoCamera_Pickup (Ghetto GTO_GetCamera3/4, label
    // ResearchCameraQuestPickup): "ResearchCamera" never matched it, so it went to the picker only (round 22).
    for (const char* k : {"Weapon", "Plasmid", "Quest", "Key", "ResearchCamera", "ResearchVideoCamera", "HackTool", "HackingTool", "Ingredient"})
        if (NameHas(c, k)) return true;
    return false;
}
// Another player's pickup whose box paused their game (msg 114): put away here, restorable; msg 101 (gone there) then
// removes it, msg 115 (the pick failed there) shows it again. Story pickups are left to msg 101 (it replays the use).
std::map<std::string, std::pair<int, int>> g_heldForOthers;  // path -> its bCollideActors, bBlockActors before
void OnPickupHeld(uint8_t from, const uint8_t* d, size_t n) {
    WorldMsg m;
    if (!ReadMsg(d, n, m)) return;
    void* obj = FindWorldObject(m);
    if (!PickupActor(obj) || StoryPickup(obj)) {
        Log("world: player %u is taking %s (its box is up there): %s", from, m.path, obj ? "story pickup or not a pickup, wait" : "not here");
        return;
    }
    if (!PeerInReach(from, obj, wire::kPickupReach, "pickup", m.path)) return;
    if (g_heldForOthers.size() >= 256) g_heldForOthers.clear();
    g_heldForOthers[m.path] = {GetBoolProp(obj, "bCollideActors"), GetBoolProp(obj, "bBlockActors")};
    const bool hid = SetBoolProp(obj, "bHidden", true);
    const bool col = ActorSetCollision(obj, false, false);
    Log("world: player %u is taking %s (its box is up there) -> put away here: hidden %d, collision off %d", from, m.path, hid, col);
}
void OnPickupUndo(uint8_t from, const uint8_t* d, size_t n) {
    WorldMsg m;
    if (!ReadMsg(d, n, m)) return;
    auto h = g_heldForOthers.find(m.path);
    void* obj = FindWorldObject(m);
    if (h == g_heldForOthers.end() || !obj) {
        Log("world: player %u did not take %s after all: %s", from, m.path, obj ? "not put away here" : "gone here");
        if (h != g_heldForOthers.end()) g_heldForOthers.erase(h);
        return;
    }
    const bool shown = SetBoolProp(obj, "bHidden", false);
    const bool col = ActorSetCollision(obj, h->second.first == 1, h->second.second == 1);
    g_heldForOthers.erase(h);
    Log("world: player %u did not take %s after all -> back here: shown %d, collision %d", from, m.path, shown, col);
}
void OnPickedUp(uint8_t from, const uint8_t* d, size_t n) {
    WorldMsg m;
    if (!ReadMsg(d, n, m)) return;
    g_heldForOthers.erase(m.path);
    void* obj = FindWorldObject(m);
    if (!obj) {
        Log("world: player %u picked up %s; already gone here", from, m.path);
        return;
    }
    if (!PickupActor(obj)) {
        Log("world: player %u picked up %s (%s): not a pickup, ignored", from, m.path, ClassName(obj).c_str());
        return;
    }
    {
        static wire::RateGate picks(40, 2000);  // a player's pickups (a room swept quickly stays under it)
        if (!PeerInReach(from, obj, wire::kPickupReach, "pickup", m.path) || !PeerRateOk(picks, from, "pickup")) return;
    }
    // Loot is the picker's only (user decision 2026-12-25), but story-critical pickups stay shared: keys, quest parts,
    // story weapons and plasmids (and tools such as the Research Camera). The others take the same pickup themselves
    // (the use replayed on their own player), so the game gives the item and runs its quest messages here too.
    if (StoryPickup(obj)) {
        LocalPlayer me = ReadLocalPlayer();
        if (me.controller && me.pawn && me.health > 0.f && FunctionParmsSize(me.controller, L"DispatchOnUsedEvents") == 4) {
            g_replaying = true;
            const bool took = CallFunction(me.controller, L"DispatchOnUsedEvents", &obj, sizeof(obj));
            g_replaying = false;
            Log("world: player %u picked up %s (%s): story-critical, taken here too -> %d", from, m.path, ClassName(obj).c_str(), took);
            if (NameHas(ClassName(obj), "Plasmid")) return;  // its injection plays first; it goes by itself
            if (!ObjectInGObjects(obj) || GetBoolProp(obj, "bDeleteMe") == 1 || GetBoolProp(obj, "bHidden") == 1) return;
        }
    }
    uint8_t parms[16] = {};
    const bool ok = CallFunction(obj, L"Destroy", parms, sizeof(parms));
    if (!(GetBoolProp(obj, "bDeleteMe") == 1 || GetBoolProp(obj, "bPendingDelete") == 1)) {
        const bool hid = SetBoolProp(obj, "bHidden", true);
        const bool col = ActorSetCollision(obj, false, false);
        Log("world: player %u picked up %s -> Destroy refused (%d); hidden %d, collision off %d", from, m.path, ok, hid, col);
    } else {
        Log("world: player %u picked up %s -> removed here", from, m.path);
    }
}
// ---- shared machine state (msg 102). A state change done on any copy is replayed on every other copy with
// the same function. Each entry is a script function of a class; subclasses that override it (e.g.
// airlock_door.Lock) are found per instance and hooked too.
//   - hacks (BS1 world.cpp): Turret.SetHacked(Player), SecurityCamera.SetHacked(Player),
//     SecurityBot.Hack(Hacker): the receiver passes its own local player as the hacker;
//   - vending machines (Circus of Values, Gatherer's Garden, El Ammo Bandito): SetHacked(bool). The hacked
//     discount is the shared machine state; what a player buys is that player's own (purchases, ADAM and
//     money are not synced, the menus stay local);
//   - keypads: DoorKeypadControl.KeypadUsed(success) with success: the right code on one copy opens the
//     keypad and its door on every copy (wrong codes stay local);
//   - doors: ShockDoor.Unlock / Lock, sent only when the door's bLocked really changes here, so a door
//     unlocked by a button, a keypad, a hack or a script on one copy is unlocked on all of them.
//   - hack results that are not a SetHacked: a safe (SecurityCrate.OnHackSucceeded opens it) and a failed hack
//     (OnHackFailed: the alarm) on any hackable. Sent only when the local player is the hacker (Player param); the
//     receiver passes its own player. The minigame and the Hack Tool darts both end in these functions.
enum ParmKind : uint8_t { kPawnFirst, kRaw, kRawIfTrue, kIfLocked, kIfUnlocked, kMyHack };
struct SyncFn {
    const char* cls;
    const wchar_t* fn;
    ParmKind kind;
};
const SyncFn kSyncFns[] = {
    {"Turret", L"SetHacked", kPawnFirst},          {"SecurityCamera", L"SetHacked", kPawnFirst},
    {"SecurityBot", L"Hack", kPawnFirst},          {"ShockMachine", L"SetHacked", kRawIfTrue},  // vending, health stations
    {"SecurityCrate", L"OnHackSucceeded", kMyHack},  // safes
    // Vending machines and health stations: their OnHackSucceeded sets the hacked state natively, with no SetHacked call
    // (09:26: a guest hack of Vending_Ammo_Ghetto0 and Health_Station0 sent nothing).
    {"ShockMachine", L"OnHackSucceeded", kMyHack},
    {"ShockMachine", L"OnHackFailed", kMyHack},    {"SecurityCrate", L"OnHackFailed", kMyHack},
    {"Turret", L"OnHackFailed", kMyHack},          {"SecurityCamera", L"OnHackFailed", kMyHack},
    {"SecurityBot", L"OnHackFailed", kMyHack},
    {"DoorKeypadControl", L"KeypadUsed", kRawIfTrue}, {"ShockDoor", L"Unlock", kIfLocked},
    {"ShockDoor", L"Lock", kIfUnlocked},
};
constexpr size_t kNumSync = sizeof(kSyncFns) / sizeof(kSyncFns[0]);
#pragma pack(push, 1)
struct StateMsg {
    WorldMsg obj;
    uint8_t fn;  // index into kSyncFns
    uint8_t size;
    uint8_t parms[16];
};
#pragma pack(pop)
int IsHackedNow(void* obj);
struct LateState {
    uint8_t from;
    StateMsg m;
    DWORD at;
};
std::vector<LateState> g_lateState;  // states whose actor is not here yet (latest per actor and function, 30 s)
bool g_retryingState = false;
void OnStateMsg(uint8_t from, const uint8_t* d, size_t n);
std::vector<std::pair<void*, DWORD>> g_hackWatch;  // a local SetHacked: its IsHacked logged on each change for 2 s
std::map<void*, uint8_t> g_syncByFunc;  // hooked UFunction -> kSyncFns index
bool g_applyingState = false;
unsigned g_stateSent = 0, g_stateApplied = 0;

bool OnLocalState(void* self, void* func, void* parms) {
    if (!self || g_applyingState || !IsNetActive()) return false;
    if (ModesHackHoldRunning() && IsA(self, "SecurityElement")) return false;  // Hack and Hold: owners are the mode's (msg 138)
    auto it = g_syncByFunc.find(func);
    if (it == g_syncByFunc.end()) return false;
    const SyncFn& e = kSyncFns[it->second];
    const int size = FunctionParmsSize(self, e.fn);
    if (size < 0) return false;
    StateMsg m{};
    switch (e.kind) {
    case kRawIfTrue:
        if (size < 4 || !parms || !*static_cast<const uint32_t*>(parms)) return false;
        break;
    case kIfLocked:
        if (GetBoolProp(self, "bLocked") != 1) return false;
        break;
    case kIfUnlocked:
        if (GetBoolProp(self, "bLocked") != 0) return false;
        break;
    case kMyHack:
        if (size < 4 || !parms || *static_cast<void* const*>(parms) != ReadLocalPlayer().pawn) return false;
        break;
    default:
        break;
    }
    if (e.kind != kPawnFirst && e.kind != kMyHack && parms && size > 0) {
        if (size > static_cast<int>(sizeof(m.parms))) return false;
        memcpy(m.parms, parms, static_cast<size_t>(size));
    }
    // A subclass override that calls its parent (VendingStation.OnHackSucceeded -> ShockMachine.OnHackSucceeded) runs
    // two hooked functions for one hack (09:33: health station hacks applied twice on the host): once per object, entry
    // and 250 ms.
    {
        static void* lastSelf = nullptr;
        static uint8_t lastFn = 0xFF;
        static DWORD lastAt = 0;
        const DWORD t = GetTickCount();
        if (self == lastSelf && lastFn == it->second && t - lastAt < 250) return false;
        lastSelf = self, lastFn = it->second, lastAt = t;
    }
    // This copy's own enemy that rep hid as not in the host's game (Abyss 12-30 20:54: the DestroySpeakers mass hack
    // reached the hidden RPGTurret_Abyss1, and the host dropped the SetHacked after 30 s): nothing to share.
    if (!IsHost() && RepIsHiddenLocal(self)) {
        Log("state: %s.%ls here on my hidden local enemy (not in the host's game): not sent", ObjectPath(self).c_str(), e.fn);
        return false;
    }
    if (!PutObj(m.obj, ClassName(self), RepWirePath(self))) return false;
    m.fn = it->second;
    // kMyHack carries no parameters (Player + an FString + the return: 20 bytes, more than parms holds; the receiver
    // fills in its own player). 09:26: the safe hacks were dropped on the host for m.size > sizeof(parms).
    m.size = e.kind == kMyHack ? 0 : static_cast<uint8_t>(size);
    SendMsg(kMsgHacked, &m, sizeof(m), kToAll);
    ++g_stateSent;
    Log("state: %s.%ls here -> sent to the others", m.obj.path, e.fn);
    if (wcscmp(e.fn, L"SetHacked") == 0 && parms && size >= 4) {
        void* who = *static_cast<void* const*>(parms);
        Log("state: %s.SetHacked(%s%s), IsHacked %d before", m.obj.path, who && ObjectInGObjects(who) ? ObjectPath(who).c_str() : "None",
            who == ReadLocalPlayer().pawn ? ", my pawn" : "", IsHackedNow(self));
        if (g_hackWatch.size() < 8) g_hackWatch.push_back({self, GetTickCount()});
    }
    return false;
}

// ShockPlayer.OnFinishedHacking(HackedObject, string HackResult): the end of every hack minigame, the real one included
// (a Hack Tool dart opens it remotely). Results: Success, Failure, Alarm, Neutral. The minigame applies them natively:
// no OnHackSucceeded / OnHackFailed / SetHacked goes through ProcessEvent (12-24 13:23, a guest dart hack of
// GallerySecurityCameraCeiling1 ended 'Alarm' and the state hooks sent nothing). So the result itself is shared (msg
// 104): the host replays OnFinishedHacking with its own player on its copy (the hack, or the alarm and its bots, happen
// in the host's world); the other copies replay only a Success (the hacked look; bots come from the host).
#pragma pack(push, 1)
struct HackDoneMsg {
    WorldMsg obj;
    char result[16];
};
#pragma pack(pop)
bool g_replayingHack = false;
void OwnBotHere(void* obj, const char* why);
std::vector<std::pair<void*, DWORD>> g_hackFlagNext;  // my Success on a security element: its flag checked next frame
std::vector<std::pair<void*, DWORD>> g_botOwnChecks;  // a local Success on a bot: its owner checked 300 ms later (AlarmTick)
struct FStr { const wchar_t* d; int n, m; };
int IsHackedNow(void* obj) {
    uint8_t r[4] = {};
    return FunctionParmsSize(obj, L"IsHacked") == 4 && CallFunction(obj, L"IsHacked", r, 4) ? (r[0] & 1) : -1;
}
// A hack target has OnHackSucceeded: ShockPlayer.OnFinishedHacking calls it on the target. SecurityBotSpawners have
// GetHackInfo (SecurityElement) but no OnHackSucceeded: a hack of one was an engine fatal error on every copy ("Failed
// to find function OnHackSucceeded in SecurityBotSpawner", the test bot's dart and !hackdone, 12-26) and changed nothing.
bool IsHackableTarget(void* obj) {
    return obj && FindFunctionObject(obj, L"GetHackInfo") && FindFunctionObject(obj, L"OnHackSucceeded");
}
bool OnFinishedHackingLog(void* self, void*, void* parms) {
    if (!parms) return false;
    void* obj = *static_cast<void**>(parms);
    const FStr* str = reinterpret_cast<const FStr*>(static_cast<uint8_t*>(parms) + 4);
    std::string res;
    if (str->d && str->n > 0 && str->n < 128)
        for (int i = 0; i < str->n && str->d[i]; ++i) res += static_cast<char>(str->d[i] < 128 ? str->d[i] : '?');
    Log("hack: %s finished hacking %s: result '%s'%s", ObjectName(self).c_str(), obj ? ObjectPath(obj).c_str() : "None",
        res.c_str(), g_replayingHack ? " (replayed)" : "");
    // Hack and Hold: a Success on a machine is a claim to the host; nothing is shared as a co-op hack.
    if (!g_replayingHack && obj && self == ReadLocalPlayer().pawn && !res.empty() && ModesHackHoldHack(obj, res.c_str())) return false;
    if (g_replayingHack || !obj || !IsNetActive() || self != ReadLocalPlayer().pawn || res.empty() || res == "Neutral")
        return false;
    if (!IsHackableTarget(obj)) {
        Log("hack: %s is not a hack target (no OnHackSucceeded): not sent", ObjectPath(obj).c_str());
        return false;
    }
    HackDoneMsg m{};
    if (!PutObj(m.obj, ClassName(obj), RepWirePath(obj)) || !wire::Put(m.result, res)) {
        LogWireSkip("hack result", res);
        return false;
    }
    SendMsg(kMsgHackDone, &m, sizeof(m), kToAll);
    Log("hack: result '%s' on %s sent to the others", m.result, m.obj.path);
    if (res == "Success" && IsA(obj, "SecurityBot") && g_botOwnChecks.size() < 16) g_botOwnChecks.push_back({obj, GetTickCount()});
    // A guest's own hack of a replica of the host's turret (or camera, bot) does not set its hacked flag: the game's
    // SetHacked(my pawn) leaves bIsHacked 0, and so does every later SetHacked or OnHackSucceeded(me) on it (RedLight
    // 12-27 16:2x: three !hackas 2 s apart, all IsHacked 0; waking its AI first changed nothing). The host's own copy
    // takes it. The flag is set directly on the next frame (as the state apply does for a camera replica), so it
    // shows as hacked and spares this player at once; the 300 ms backstop stays and logs if it ever fires.
    if (res == "Success" && IsA(obj, "SecurityElement") && g_hackFlagNext.size() < 8) g_hackFlagNext.push_back({obj, GetTickCount()});
    if (res == "Success" && IsA(obj, "Turret") && g_botOwnChecks.size() < 16) g_botOwnChecks.push_back({obj, GetTickCount()});
    return false;
}
void OnHackDoneMsg(uint8_t from, const uint8_t* d, size_t n) {
    if (n < sizeof(HackDoneMsg)) return;
    HackDoneMsg m;
    memcpy(&m, d, sizeof(m));
    if (!wire::AllTerminated(m.obj.cls, m.obj.path, m.result)) return;
    if (ModesHackHoldRunning()) {  // owners come from the mode (msg 138), not from replayed hacks
        Log("hack: player %u hacked %s: '%s' (Hack and Hold runs: not replayed)", from, m.obj.path, m.result);
        return;
    }
    void* obj = FindWorldObject(m.obj);
    LocalPlayer me = ReadLocalPlayer();
    if (obj && !PeerInReach(from, obj, wire::kHackReach, "hack result", m.obj.path)) return;
    // 'Bonus' (a timed hit on blue: the hacker's own reward item, HackInfo.BonusClass) is the hacker's alone: a host
    // replay gave the host the guest's bonus (12-24 20:28). The Success that follows it is replayed as usual.
    const bool bonus = strcmp(m.result, "Bonus") == 0;
    const bool apply = !bonus && (IsHost() || strcmp(m.result, "Success") == 0);
    if (obj && !IsHackableTarget(obj)) {
        Log("hack: player %u hacked %s: '%s', not a hack target here (no OnHackSucceeded): not replayed", from, m.obj.path, m.result);
        return;
    }
    if (!obj || !me.pawn || !apply) {
        Log("hack: player %u hacked %s: '%s'%s", from, m.obj.path, m.result,
            !obj ? ", not in this world" : bonus ? " (the hacker's own reward: not replayed)" : !apply ? " (the host's world runs it)" : "");
        return;
    }
    static wchar_t buf[16];
    for (size_t i = 0; i < 16; ++i) buf[i] = static_cast<wchar_t>(static_cast<unsigned char>(m.result[i]));
    uint8_t parms[64] = {};
    memcpy(parms, &obj, 4);
    FStr f{buf, static_cast<int>(wcslen(buf)) + 1, static_cast<int>(wcslen(buf)) + 1};
    memcpy(parms + 4, &f, sizeof(f));
    const int size = FunctionParmsSize(me.pawn, L"OnFinishedHacking");
    const int before = IsHackedNow(obj);
    g_replayingHack = true;
    // the state hooks stay quiet: the replay's own OnHackSucceeded went back to the others as this copy's (round 9)
    const bool wasApplying = g_applyingState;
    g_applyingState = true;
    const bool ok = size >= 16 && size <= 64 && CallFunction(me.pawn, L"OnFinishedHacking", parms, static_cast<size_t>(size));
    g_applyingState = wasApplying;
    g_replayingHack = false;
    Log("hack: player %u hacked %s: '%s' -> replayed here %d (IsHacked %d -> %d)", from, m.obj.path, m.result, ok, before,
        IsHackedNow(obj));
    if (strcmp(m.result, "Success") == 0) OwnBotHere(obj, "hack");
}

// Security alarms (msg 105). A failed hack ('Alarm') or a camera that spots a player starts the alarm natively
// (SecurityManager.StartAlarm is not a ProcessEvent call; its event OnAlarmStarted is). On a guest that alarm's bots
// are local and hidden (rep: "not in the host's game", 12-24 13:31), so the alarm did nothing for anyone. A guest whose
// own pawn is the alarm target now sends it; the host starts the same alarm on its copy of the source, aimed at that
// guest's body, and the bots it spawns are host enemies the guest sees as replicas.
#pragma pack(push, 1)
struct AlarmMsg {
    WorldMsg source;
    char botClass[64];
    int32_t bots;
};
#pragma pack(pop)
bool g_startingAlarm = false;
// HOST: every Security Bot hacked here (a hack, a pre-hacked or scripted friendly bot such as RedLight's SecurityBot_RedLight0,
// StartPreHacked) is sent to the guests every 4 s as SecurityBot.Hack (msg 102). A guest that joined later, or whose replica
// never ran the hack (frozen), gets it hacked and owned there too (OwnBotHere); one already hacked there skips it quietly.
void HostBotHackPoll() {
    static uint8_t fnIdx = 0xFF;
    if (fnIdx == 0xFF)
        for (size_t i = 0; i < kNumSync; ++i)
            if (strcmp(kSyncFns[i].cls, "SecurityBot") == 0 && wcscmp(kSyncFns[i].fn, L"Hack") == 0) fnIdx = static_cast<uint8_t>(i);
    if (fnIdx == 0xFF) return;
    static std::set<std::string> logged;
    for (void* b : FindObjectsOfClass("SecurityBot", "", 64)) {
        if (!ActorLive(b) || GetBoolProp(b, "bDeleteMe") == 1 || EnemyHealth(b) <= 0.f || IsHackedNow(b) != 1) continue;
        StateMsg m{};
        if (!PutObj(m.obj, ClassName(b), RepWirePath(b))) continue;
        m.fn = fnIdx;
        m.size = 0;
        SendMsg(kMsgHacked, &m, sizeof(m), kToAll);
        if (logged.insert(m.obj.path).second) Log("state: %s is hacked here: sent to the guests (every 4 s)", m.obj.path);
    }
}
// The host's alarm state (msg 112, round 9). Guests showed nothing of an alarm the host's world ran (a camera spotting
// the host or a guest's body, a failed hack, a script): only its bots, as host enemies. The host polls its manager and
// sends start / stop with the source and the target player; a guest starts the same alarm on its own manager with no
// bots of its own (NumDesiredBots 0: the bots are the host's replicas), aimed at that player's body there (or its own
// pawn), so its HUD timer, sirens and cameras run; and stops it with the host.
constexpr uint8_t kMsgAlarmState = 112;
#pragma pack(push, 1)
struct AlarmStateMsg {
    uint8_t on;
    uint8_t target;  // player id, 0xFF: not a player
    WorldMsg source;
    char botClass[64];
};
#pragma pack(pop)
void* SecurityMgr() {
    for (void* o : FindObjectsOfClass("SecurityManager", "", 4))
        if (IsA(o, "SecurityManager") && FunctionParmsSize(o, L"StartAlarm") >= 16 && ObjectPath(o).find("Default__") == std::string::npos) return o;
    return nullptr;
}
bool g_guestAlarmFromHost = false;
void HostAlarmPoll() {
    static bool wasOn = false;
    static std::string level;
    if (level != LevelKey()) level = LevelKey(), wasOn = false;
    void* mgr = SecurityMgr();
    if (!mgr || FindPropertyOffset(mgr, "bIsAlarmOn") < 0) return;
    const bool on = GetBoolProp(mgr, "bIsAlarmOn") == 1;
    if (on == wasOn) return;
    wasOn = on;
    AlarmStateMsg m{};
    m.on = on;
    m.target = 0xFF;
    if (on) {
        void* target = GetObjectProp(mgr, "AlarmTarget");
        LocalPlayer me = ReadLocalPlayer();
        if (target && target == me.pawn) m.target = 0;
        for (uint8_t id = 1; id < 8 && m.target == 0xFF; ++id)
            if (target && PuppetActor(id) == target) m.target = id;
        if (void* bc = GetObjectProp(mgr, "AlarmBotClass")) wire::Put(m.botClass, ObjectName(bc));  // no fit: default bots
        if (void* src = GetObjectProp(mgr, "CurrentAlarmSource"))
            if (!PutObj(m.source, ClassName(src), RepWirePath(src))) m.source = WorldMsg{};  // no fit: no source
    }
    SendMsg(kMsgAlarmState, &m, sizeof(m), kToAll);
    Log("alarm: %s here (target player %d, source %s): sent to the guests", on ? "on" : "off", m.target == 0xFF ? -1 : m.target,
        m.source.path[0] ? m.source.path : "None");
}
void OnAlarmStateMsg(uint8_t from, const uint8_t* d, size_t n) {
    if (IsHost() || from != 0 || n < sizeof(AlarmStateMsg)) return;
    AlarmStateMsg m;
    memcpy(&m, d, sizeof(m));
    if (!wire::AllTerminated(m.source.cls, m.source.path, m.botClass)) return;
    void* mgr = SecurityMgr();
    if (!mgr) return Log("alarm: the host's alarm %s: no security manager here", m.on ? "on" : "off");
    const bool here = GetBoolProp(mgr, "bIsAlarmOn") == 1;
    if (!m.on) {
        if (!here) return Log("alarm: the host's alarm is off (off here already)");
        uint8_t parms[16] = {};
        const int size = FunctionParmsSize(mgr, L"StopAlarm");
        const bool ok = size >= 0 && size <= 16 && CallFunction(mgr, L"StopAlarm", parms, static_cast<size_t>(size));
        Log("alarm: the host's alarm is off -> stopped here %d (alarm on %d)", ok, GetBoolProp(mgr, "bIsAlarmOn"));
        return;
    }
    LocalPlayer me = ReadLocalPlayer();
    const uint8_t mine = LocalPlayerId();
    if (here) return Log("alarm: the host's alarm (target player %d): on here already", m.target);
    void* target = m.target == mine ? me.pawn : m.target < 8 ? PuppetActor(m.target) : nullptr;
    void* src = AlarmSource(m.source);
    uint8_t parms[64] = {};
    memcpy(parms, &src, 4);
    memcpy(parms + 4, &target, 4);
    // a bot class is needed (StartAlarm without one leaves the alarm off, 12-27 03:05); none of them is spawned here
    void* cls = m.botClass[0] ? FindLoadedClass(m.botClass) : nullptr;
    if (cls && !ClassIsChildOf(cls, "Pawn")) cls = nullptr;  // a bot class from the wire: a pawn class or none
    if (!cls) cls = FindLoadedClass(("SecurityBot_" + CurrentMapName()).c_str());
    memcpy(parms + 8, &cls, 4);
    const int size = FunctionParmsSize(mgr, L"StartAlarm");
    g_guestAlarmFromHost = true;
    // one bot asked for (0 was refused, 12-27 03:08); a bot this copy spawns is a local enemy, hidden and frozen by rep
    const int32_t one = 1;
    memcpy(parms + 12, &one, 4);
    bool ok = target && size >= 16 && size <= 64 && CallFunction(mgr, L"StartAlarm", parms, static_cast<size_t>(size)) &&
              GetBoolProp(mgr, "bIsAlarmOn") == 1;
    const char* how = "on that player's body";
    if (!ok && me.pawn && target != me.pawn && size >= 16 && size <= 64) {
        // the manager did not take a player body as the target: aimed at this pawn (only the HUD, sirens and cameras
        // run here; the bots are the host's)
        memcpy(parms + 4, &me.pawn, 4);
        ok = CallFunction(mgr, L"StartAlarm", parms, static_cast<size_t>(size)) && GetBoolProp(mgr, "bIsAlarmOn") == 1;
        how = "on my pawn";
    }
    g_guestAlarmFromHost = ok;  // until it goes off here: the guest poll does not send it back
    Log("alarm: started here %s -> %d", how, ok);
    Log("alarm: the host's alarm (target player %d, source %s) -> shown here %d (alarm on %d, no bots of mine)", m.target,
        src ? ObjectPath(src).c_str() : "None", ok, GetBoolProp(mgr, "bIsAlarmOn"));
}
// SecurityManager is not an Actor, so its OnAlarmStarted event never reaches the script hook (ProcessRemoteFunction is
// an Actor function): the guest's manager is polled instead, twice a second, for an alarm that starts on this pawn.
void AlarmTick() {
    static DWORD last = 0;
    static bool wasOn = false;
    static std::string level;
    const DWORD now = GetTickCount();
    for (size_t i = 0; i < g_hackWatch.size();) {
        static std::map<void*, int> last;
        void* o = g_hackWatch[i].first;
        const int v = ObjectInGObjects(o) ? IsHackedNow(o) : -1;
        auto lt = last.find(o);
        if (lt == last.end() || lt->second != v) last[o] = v, Log("state: %s IsHacked %d, %u ms after SetHacked", ObjectPath(o).c_str(), v, now - g_hackWatch[i].second);
        if (now - g_hackWatch[i].second > 2000) last.erase(o), g_hackWatch.erase(g_hackWatch.begin() + static_cast<long>(i));
        else ++i;
    }
    {
        static DWORD lastTry = 0;
        if (!g_lateState.empty() && now - lastTry >= 1000) {
            lastTry = now;
            for (size_t i = 0; i < g_lateState.size();) {
                LateState q = g_lateState[i];
                void* o = RepFindByHostPath(q.m.obj.path);
                if (!o) o = FindWorldObject(q.m.obj);
                if (o && IsA(o, kSyncFns[q.m.fn].cls)) {
                    g_lateState.erase(g_lateState.begin() + static_cast<long>(i));
                    Log("state: player %u: %s.%ls arrived here %u ms after its message: applied now", q.from, q.m.obj.path,
                        kSyncFns[q.m.fn].fn, now - q.at);
                    g_retryingState = true;
                    OnStateMsg(q.from, reinterpret_cast<const uint8_t*>(&q.m), sizeof(q.m));
                    g_retryingState = false;
                    continue;
                }
                if (now - q.at > 30000) {
                    Log("state: player %u: %s.%ls still not in this world after 30 s: dropped", q.from, q.m.obj.path, kSyncFns[q.m.fn].fn);
                    g_lateState.erase(g_lateState.begin() + static_cast<long>(i));
                    continue;
                }
                ++i;
            }
        }
    }
    for (size_t i = 0; i < g_hackFlagNext.size();) {
        void* o = g_hackFlagNext[i].first;
        const DWORD at = g_hackFlagNext[i].second;
        if (now == at) { ++i; continue; }  // queued this frame (the game's own hack is still running)
        g_hackFlagNext.erase(g_hackFlagNext.begin() + static_cast<long>(i));
        if (!ObjectInGObjects(o) || !ActorLive(o) || IsHackedNow(o) != 0) continue;
        const bool set = SetBoolProp(o, "bIsHacked", true);
        Log("hack: my hack of %s%s did not set its hacked flag: set directly (%d), IsHacked now %d", ObjectPath(o).c_str(),
            RepIsReplica(o) ? " (a replica of the host's)" : "", set, IsHackedNow(o));
    }
    for (size_t i = 0; i < g_botOwnChecks.size();) {
        if (now - g_botOwnChecks[i].second < 300) { ++i; continue; }
        void* bot = g_botOwnChecks[i].first;
        g_botOwnChecks.erase(g_botOwnChecks.begin() + static_cast<long>(i));
        if (!ObjectInGObjects(bot) || !ActorLive(bot)) continue;
        if (IsA(bot, "Turret")) {
            if (IsHackedNow(bot) != 0) continue;
            void* pawn = ReadLocalPlayer().pawn;
            const bool called = pawn && FunctionParmsSize(bot, L"SetHacked") == 4 && CallFunction(bot, L"SetHacked", &pawn, 4);
            if (IsHackedNow(bot) == 0) {
                static std::map<void*, int> tries;
                if (++tries[bot] < 3 && g_botOwnChecks.size() < 16) {  // again 300 ms later (at most 3 tries)
                    g_botOwnChecks.push_back({bot, now});
                    continue;
                }
                tries.erase(bot);
                SetBoolProp(bot, "bIsHacked", true);
            }
            Log("hack: BACKSTOP: my turret %s was still not hacked 300 ms after my Success: SetHacked(me) %d, IsHacked now %d", ObjectPath(bot).c_str(),
                called, IsHackedNow(bot));
            continue;
        }
        OwnBotHere(bot, "hack (mine)");
    }
    static DWORD lastBots = 0;
    if (IsHost() && IsNetActive() && now - lastBots > 4000) lastBots = now, HostBotHackPoll();
    if (now - last < 500) return;
    last = now;
    if (IsHost() && IsNetActive()) return HostAlarmPoll();
    if (IsHost() || !IsNetActive()) return;
    if (level != LevelKey()) level = LevelKey(), wasOn = false;
    void* self = nullptr;
    for (void* o : FindObjectsOfClass("SecurityManager", "", 4))
        if (IsA(o, "SecurityManager") && FindPropertyOffset(o, "bIsAlarmOn") >= 0 && ObjectPath(o).find("Default__") == std::string::npos) self = o;
    const bool on = self && GetBoolProp(self, "bIsAlarmOn") == 1;
    const bool started = on && !wasOn;
    wasOn = on;
    if (!on) g_guestAlarmFromHost = false;
    if (!started) return;
    if (g_guestAlarmFromHost) return;  // the host's alarm shown here: nothing to send back
    LocalPlayer me = ReadLocalPlayer();
    void* target = GetObjectProp(self, "AlarmTarget");
    if (!me.pawn || target != me.pawn) {
        Log("alarm: started here on %s, not me: left to its own copy", target ? ObjectPath(target).c_str() : "None");
        return;
    }
    void* src = GetObjectProp(self, "CurrentAlarmSource");
    void* cls = GetObjectProp(self, "AlarmBotClass");
    int32_t bots = 0;
    if (const int ob = CheckedPropOffset(self, "NumDesiredBotsForAlarm", "IntProperty", 4); ob >= 0)
        memcpy(&bots, static_cast<uint8_t*>(self) + ob, 4);
    AlarmMsg m{};
    if (src && !PutObj(m.source, ClassName(src), RepWirePath(src))) m.source = WorldMsg{};  // no fit: no source, never cut
    wire::Put(m.botClass, cls ? ObjectName(cls) : std::string());  // no fit: default bots
    m.bots = bots;
    SendMsg(kMsgAlarm, &m, sizeof(m), kToHost);
    Log("alarm: on me here (source %s, %d x %s): sent to the host", src ? m.source.path : "None", bots, m.botClass);
}
void OnAlarmMsg(uint8_t from, const uint8_t* d, size_t n) {
    if (!IsHost() || n < sizeof(AlarmMsg)) return;
    AlarmMsg m;
    memcpy(&m, d, sizeof(m));
    if (!wire::AllTerminated(m.source.cls, m.source.path, m.botClass)) return;
    {
        static std::map<uint8_t, DWORD> lastAt;  // one alarm per player every 3 s
        const DWORD now = GetTickCount();
        auto it = lastAt.find(from);
        if (it != lastAt.end() && now - it->second < 3000) return;
        lastAt[from] = now;
    }
    if (m.botClass[0] && !NameHas(m.botClass, "SecurityBot")) m.botClass[0] = 0;  // the level's own bots, else default
    void* src = AlarmSource(m.source);
    void* body = PuppetActor(from);
    void* cls = m.botClass[0] ? FindLoadedClass(m.botClass) : nullptr;
    if (cls && !ClassIsChildOf(cls, "Pawn")) cls = nullptr;  // a bot class from the wire: a pawn class or none
    void* mgr = nullptr;
    for (void* o : FindObjectsOfClass("SecurityManager", "", 4))
        if (IsA(o, "SecurityManager") && FunctionParmsSize(o, L"StartAlarm") >= 16) mgr = o;
    if (!mgr || !body) {
        Log("alarm: player %u's alarm (%s): no %s here", from, m.source.path, !mgr ? "security manager" : "body");
        return;
    }
    uint8_t parms[64] = {};
    memcpy(parms, &src, 4);
    memcpy(parms + 4, &body, 4);
    memcpy(parms + 8, &cls, 4);
    const int32_t bots = m.bots > 0 && m.bots < 8 ? m.bots : 2;
    memcpy(parms + 12, &bots, 4);
    const int size = FunctionParmsSize(mgr, L"StartAlarm");
    g_startingAlarm = true;
    const bool ok = size <= 64 && CallFunction(mgr, L"StartAlarm", parms, static_cast<size_t>(size));
    g_startingAlarm = false;
    Log("alarm: player %u's alarm (source %s, %d x %s) -> started here on its body %d (alarm on %d)", from,
        src ? ObjectPath(src).c_str() : "None", bots, cls ? ObjectName(cls).c_str() : "default", ok,
        GetBoolProp(mgr, "bIsAlarmOn"));
}

void HookStateFunctions() {
    static DWORD last = 0;
    static std::string level;
    const DWORD now = GetTickCount();
    // One class of the list per call, the whole list every 5 s: all of them in one frame was 4-7 ms every 5 s (round 10)
    static uint8_t next = 0;
    const bool fresh = level != LevelKey();
    if (!fresh && next == 0 && now - last < 5000) return;
    if (fresh) {
        level = LevelKey();
        g_syncByFunc.clear();  // level classes (Vending_Ammo_Redlight...) go away with their level
        next = 0;
    }
    if (next == 0) last = now;
    {
        static void* hookedFinish = nullptr;
        LocalPlayer me = ReadLocalPlayer();
        void* f = me.pawn ? FindFunctionObject(me.pawn, L"OnFinishedHacking") : nullptr;
        if (f && f != hookedFinish) hookedFinish = f, HookScriptFunction(f, &OnFinishedHackingLog);
    }
    for (uint8_t i = next, once = 1; once; once = 0) {
        next = static_cast<uint8_t>((next + 1) % kNumSync);
        std::set<void*> classesSeen;  // by class pointer (ClassName per actor was most of the 6 ms every 5 s)
        for (void* a : FindObjectsOfClass(kSyncFns[i].cls, "", 600)) {
            void* ac = nullptr;
            memcpy(&ac, static_cast<uint8_t*>(a) + 0x30, 4);  // UObject.Class
            if (!classesSeen.insert(ac).second) continue;
            void* f = FindFunctionObject(a, kSyncFns[i].fn);
            if (!f || g_syncByFunc.count(f)) continue;
            g_syncByFunc[f] = i;
            HookScriptFunction(f, &OnLocalState);
            Log("state: watching %s.%ls %p", ClassName(a).c_str(), kSyncFns[i].fn, f);
        }
    }
}

bool CallSync(void* obj, const SyncFn& e, const uint8_t* raw, int rawSize) {
    const int size = FunctionParmsSize(obj, e.fn);
    if (size < 0 || size > 248) return false;
    uint8_t parms[256] = {};
    if (e.kind == kPawnFirst || e.kind == kMyHack) {  // kMyHack: the string after Player stays empty
        LocalPlayer me = ReadLocalPlayer();
        if (size < 4 || !me.pawn) return false;
        void* pawn = me.pawn;
        memcpy(parms, &pawn, 4);
    } else if (raw && rawSize > 0) {
        memcpy(parms, raw, static_cast<size_t>((std::min)(rawSize, size)));
        ZeroPointerParams(obj, e.fn, parms, static_cast<size_t>(size));  // the sender's pointers mean nothing here
    }
    g_applyingState = true;
    bool ok;
    {
        ScopedNoScriptHooks quiet;
        ok = CallFunction(obj, e.fn, parms, static_cast<size_t>(size));
    }
    g_applyingState = false;
    return ok;
}

// A Security Bot's IsHacked is IsHackedByPlayer: CurrentOwner is this copy's own player pawn. Hack(Hacker) sets CurrentOwner
// through the bot's commander action, which a guest's frozen replica never runs (12-26 04:55 RedLight: CurrentOwner empty on
// both guests after Hack(me), bIsHacked 1, IsHacked 0). On a copy where the bot is hacked but owned by no one here, its
// owner is this copy's player: the bot reads hacked (friendly) here like on the host. The host's bot (the one that moves
// and fights) is owned by the host's player; hacked security never hurts a player (combat.cpp), and its fire and hits
// reach every copy as a host enemy's.
void OwnBotHere(void* obj, const char* why) {
    if (!obj || !IsA(obj, "SecurityBot") || IsHackedNow(obj) == 1) return;
    LocalPlayer me = ReadLocalPlayer();
    const int off = CheckedPropOffset(obj, "CurrentOwner", "ObjectProperty", 4);
    if (!me.pawn || off < 0) return;
    void* was = *reinterpret_cast<void**>(static_cast<uint8_t*>(obj) + off);
    if (was && was != me.pawn && ObjectInGObjects(was)) return;  // owned by someone here already: left as it is
    *reinterpret_cast<void**>(static_cast<uint8_t*>(obj) + off) = me.pawn;
    SetBoolProp(obj, "bIsHacked", true);
    Log("%s: %s hacked but no owner here: CurrentOwner set to my player, IsHacked now %d", why, ObjectPath(obj).c_str(), IsHackedNow(obj));
}

void OnStateMsg(uint8_t from, const uint8_t* d, size_t n) {
    if (n < sizeof(StateMsg)) return;
    StateMsg m;
    memcpy(&m, d, sizeof(m));
    if (!wire::AllTerminated(m.obj.cls, m.obj.path)) return;
    if (m.fn >= kNumSync || m.size > sizeof(m.parms)) return;
    const SyncFn& e = kSyncFns[m.fn];
    void* obj = RepFindByHostPath(m.obj.path);
    if (!obj) obj = FindWorldObject(m.obj);
    if (!obj || !IsA(obj, e.cls)) {
        // A state for an actor that is not here yet is kept and tried again for 30 s, the latest per actor and function:
        // a host enemy whose replica comes later (Abyss 12-26: the host's friendly SecOffice bot came 10 s after its
        // Hack, so this guest's autopilot fought it unhacked), and door unlocks sent while this copy was still loading
        // the level (Gulag 12-27 18:32: ScienceDoors0 and GUL_Vault256Door8, 9 s before the level was up here).
        if (!g_retryingState) {
            bool queued = false;
            for (auto& q : g_lateState)
                if (q.m.fn == m.fn && strcmp(q.m.obj.path, m.obj.path) == 0) q = {from, m, GetTickCount()}, queued = true;
            if (!queued && g_lateState.size() < 64) g_lateState.push_back({from, m, GetTickCount()});
        }
        if (!g_retryingState) Log("state: player %u: %s.%ls, but it is not in this world", from, m.obj.path, e.fn);
        return;
    }
    if (wcscmp(e.fn, L"Hack") == 0 && IsA(obj, "SecurityBot") && IsHackedNow(obj) == 1) return;  // already hacked here (the 4 s poll)
    // A hack, a hack result or a keypad code is the player's own action at the machine (or a Hack Tool dart's flight
    // from it): that player within reach, at a player's rate. Door locks and unlocks come from any copy's scripts too.
    if (e.kind != kIfLocked && e.kind != kIfUnlocked && !g_retryingState) {
        static wire::RateGate hacks(24, 2000);
        if (!PeerInReach(from, obj, wire::kHackReach, "hack", m.obj.path) || !PeerRateOk(hacks, from, "hack")) return;
    }
    if (e.kind == kIfLocked && GetBoolProp(obj, "bLocked") == 0) {
        Log("state: player %u unlocked %s; already unlocked here", from, m.obj.path);
        return;
    }
    if (e.kind == kIfUnlocked && GetBoolProp(obj, "bLocked") == 1) {
        Log("state: player %u locked %s; already locked here", from, m.obj.path);
        return;
    }
    const bool ok = CallSync(obj, e, m.parms, m.size);
    ++g_stateApplied;
    Log("state: player %u: %s.%ls -> applied here (%d)", from, ObjectPath(obj).c_str(), e.fn, ok);
    // A frozen camera replica on a guest kept IsHacked 0 after SetHacked(me) (12-25 23:49, GhettoSecurityCameraWall3 hacked by
    // the other guest: host 1, hacker 1, this guest 0, three applies). Its hacked flag is then set directly, so it spares this
    // player and shows as hacked like on the others.
    if ((wcscmp(e.fn, L"SetHacked") == 0 || wcscmp(e.fn, L"Hack") == 0) && IsA(obj, "SecurityElement") && HackedState(obj) == 0) {
        const bool set = SetBoolProp(obj, "bIsHacked", true);
        Log("state: %s still not hacked after %ls: bIsHacked set directly (%d), IsHacked now %d", ObjectPath(obj).c_str(), e.fn, set,
            HackedState(obj));
        OwnBotHere(obj, "state");
    }
}
}  // namespace

// !hack <object name substring>: hack it as the local player through its own function (test copies).
void DebugHack(const char* name) {
    auto v = FindObjectsOfClass("Actor", name, 1);
    if (v.empty()) {
        Log("hack: no actor '%s'", name);
        return;
    }
    for (const SyncFn& e : kSyncFns) {
        if (!IsA(v[0], e.cls) || (e.kind != kPawnFirst && e.kind != kRawIfTrue) || wcscmp(e.fn, L"KeypadUsed") == 0) continue;
        const uint8_t yes[4] = {1, 0, 0, 0};
        bool ok;
        {
            const int size = FunctionParmsSize(v[0], e.fn);
            uint8_t parms[256] = {};
            LocalPlayer me = ReadLocalPlayer();
            if (e.kind == kPawnFirst) memcpy(parms, &me.pawn, 4);
            else memcpy(parms, yes, 4);
            ok = size >= 0 && size <= 248 && CallFunction(v[0], e.fn, parms, static_cast<size_t>(size));
        }
        Log("hack: !hack %s.%ls -> %d", ObjectPath(v[0]).c_str(), e.fn, ok);
        return;
    }
    Log("hack: %s is not hackable here", ObjectPath(v[0]).c_str());
}

// !hackas <object> [fail]: end a hack on it as the minigame does (OnHackSucceeded / OnHackFailed with the local player),
// a stand-in for the minigame itself, which only a real key press plays (test copies; logged as TEST).
void DebugHackAs(const char* args) {
    char name[96] = {};
    int fail = 0;
    sscanf_s(args, "%95s %d", name, 96u, &fail);
    auto v = FindObjectsOfClass("Actor", name, 1);
    LocalPlayer me = ReadLocalPlayer();
    if (v.empty() || !me.pawn) return Log("hackas: no actor '%s'", name);
    const wchar_t* fn = fail ? L"OnHackFailed" : L"OnHackSucceeded";
    const int size = FunctionParmsSize(v[0], fn);
    uint8_t parms[64] = {};
    memcpy(parms, &me.pawn, 4);
    const bool ok = size >= 4 && size <= 64 && CallFunction(v[0], fn, parms, static_cast<size_t>(size));
    Log("hackas: TEST %s.%ls(me) -> %d (IsHacked now %d)", ObjectPath(v[0]).c_str(), fn, ok, GetBoolProp(v[0], "bIsHacked"));
}
// !hackdone <object> <result>: end a hack minigame on it with that result, as the game does (local player's
// ShockPlayer.OnFinishedHacking); the hook shares it like a real one. Test copies.
void DebugHackDone(const char* args) {
    char name[96] = {}, res[16] = {};
    sscanf_s(args, "%95s %15s", name, 96u, res, 16u);
    auto v = FindObjectsOfClass("Actor", name, 1);
    LocalPlayer me = ReadLocalPlayer();
    if (v.empty() || !me.pawn) return Log("hackdone: no actor '%s'", name);
    if (!IsHackableTarget(v[0])) return Log("hackdone: TEST %s is not a hack target (no OnHackSucceeded): not hacked", ObjectPath(v[0]).c_str());
    static wchar_t buf[16];
    for (size_t i = 0; i < 16; ++i) buf[i] = static_cast<wchar_t>(static_cast<unsigned char>(res[i]));
    uint8_t parms[64] = {};
    memcpy(parms, &v[0], 4);
    FStr f{buf, static_cast<int>(wcslen(buf)) + 1, static_cast<int>(wcslen(buf)) + 1};
    memcpy(parms + 4, &f, sizeof(f));
    const int size = FunctionParmsSize(me.pawn, L"OnFinishedHacking");
    const int before = IsHackedNow(v[0]);
    const bool ok = size >= 16 && size <= 64 && CallFunction(me.pawn, L"OnFinishedHacking", parms, static_cast<size_t>(size));
    Log("hackdone: TEST %s '%s' -> %d (IsHacked %d -> %d)", ObjectPath(v[0]).c_str(), res, ok, before, IsHackedNow(v[0]));
}
// !hackui <object>: open the game's own hacking minigame on it (ShockPlayer.LaunchHackingScreen(GetHackInfo(), obj)).
void DebugHackUi(const char* name) {
    auto v = FindObjectsOfClass("Actor", name, 1);
    LocalPlayer me = ReadLocalPlayer();
    if (v.empty() || !me.pawn) return Log("hackui: no actor '%s'", name);
    void* info = nullptr;
    const bool gi = CallFunction(v[0], L"GetHackInfo", &info, 4);
    void* parms[2] = {info, v[0]};
    const bool ok = info && CallFunction(me.pawn, L"LaunchHackingScreen", parms, sizeof(parms));
    Log("hackui: %s GetHackInfo %d -> %s, LaunchHackingScreen -> %d", ObjectPath(v[0]).c_str(), gi, info ? ObjectPath(info).c_str() : "none", ok);
}

// The stages of the open minigame (Transient HackingGame objects): CursorSpeed, StartingCursorPosition, MaxNeedleBounce
// and the GolfMeter zones as raw dwords (the needle itself is native/Flash state).
void DebugHackGames() {
    for (void* g : FindObjectsOfClass("HackingGame", "", 16)) {
        float speed = 0.f, start = 0.f;
        int bounce = 0;
        const int so = CheckedPropOffset(g, "CursorSpeed", "FloatProperty", 4), st = CheckedPropOffset(g, "StartingCursorPosition", "FloatProperty|IntProperty", 4),
                  bo = CheckedPropOffset(g, "MaxNeedleBounce", "IntProperty|FloatProperty", 4), mo = CheckedPropOffset(g, "GolfMeter", "ArrayProperty", 12);
        if (so >= 0) memcpy(&speed, static_cast<uint8_t*>(g) + so, 4);
        if (st >= 0) memcpy(&start, static_cast<uint8_t*>(g) + st, 4);
        if (bo >= 0) memcpy(&bounce, static_cast<uint8_t*>(g) + bo, 4);
        std::string meter;
        if (mo >= 0) {
            struct { uint32_t* data; int32_t num, max; } a{};
            memcpy(&a, static_cast<uint8_t*>(g) + mo, sizeof(a));
            for (int i = 0; a.data && i < a.num * 4 && i < 64; ++i) {
                uint32_t d = 0;
                if (IsBadReadPtr(a.data + i, 4)) break;
                d = a.data[i];
                char b[16];
                snprintf(b, sizeof(b), " %08x", d);
                meter += b;
                if (i % 4 == 3) meter += " |";
            }
            meter = "num " + std::to_string(a.num) + ":" + meter;
        }
        Log("hackgame: %s speed %g start %08x bounce %d meter %s", ObjectPath(g).c_str(), speed, *reinterpret_cast<uint32_t*>(&start), bounce,
            meter.c_str());
    }
}

void DebugHackStart(const char* name) {
    auto v = FindObjectsOfClass("Actor", name, 1);
    LocalPlayer me = ReadLocalPlayer();
    if (v.empty() || !me.pawn) return Log("hackstart: no actor '%s'", name);
    void* info = nullptr;
    CallFunction(v[0], L"GetHackInfo", &info, 4);
    uint8_t parms[16] = {};
    memcpy(parms, &info, 4);
    memcpy(parms + 4, &v[0], 4);
    const int size = FunctionParmsSize(me.pawn, L"OnStartHacking");
    const bool ok = info && size >= 12 && size <= 16 && CallFunction(me.pawn, L"OnStartHacking", parms, static_cast<size_t>(size));
    Log("hackstart: %s info %s, OnStartHacking -> %d", ObjectPath(v[0]).c_str(), info ? ObjectPath(info).c_str() : "none", ok);
}
namespace {
std::vector<std::pair<DWORD, bool>> g_presses;  // time, is a screenshot (else a HACK press)
LARGE_INTEGER g_pressT0{};
std::wstring g_pressFn = L"HackThroughUI";  // the minigame's HACK button (pc.Hack is the use-key hack start)
DWORD PressMs() {
    LARGE_INTEGER q, f;
    QueryPerformanceCounter(&q);
    QueryPerformanceFrequency(&f);
    return static_cast<DWORD>((q.QuadPart - g_pressT0.QuadPart) * 1000 / f.QuadPart);
}
void BuildHackPlanTick();
void HackPressTick() {
    BuildHackPlanTick();
    while (!g_presses.empty()) {
        const DWORD t = PressMs();
        if (t < g_presses.front().first) return;
        const bool shot = g_presses.front().second;
        g_presses.erase(g_presses.begin());
        if (shot) {
            char tag[32];
            snprintf(tag, sizeof(tag), "b%04u", t);
            RequestFrameShot(tag);
            continue;
        }
        if (g_pressFn == L"flash") {  // the minigame's HACK button: the HUD movie's A press (F on PC, A on a pad)
            ExecConsole(L"TopMovieFunction APressed");
            Log("hackpress: HUD APressed at %u ms", t);
            continue;
        }
        if (g_pressFn == L"pad") {  // pad A (the HACK button on a pad), synthetic XInput state
            InputInjectCommand("pad 1000 80");
            Log("hackpress: pad A at %u ms", t);
            continue;
        }
        if (g_pressFn == L"key") {  // the F key (HACK) as an in-process DirectInput event, like a player's press
            InputInjectCommand("key 21 60");
            Log("hackpress: F key at %u ms", t);
            continue;
        }
        LocalPlayer me = ReadLocalPlayer();
        const size_t dot = g_pressFn.find(L'.');
        if (dot != std::wstring::npos) {  // f<Class>.<Function>: e.g. ShockFlashGUIController.AcceptOrSelect (the F key here)
            const std::string cls(g_pressFn.begin(), g_pressFn.begin() + static_cast<std::ptrdiff_t>(dot));
            const std::wstring fn = g_pressFn.substr(dot + 1);
            auto v = FindObjectsOfClass(cls.c_str(), "", 1);
            const int size = v.empty() ? -1 : FunctionParmsSize(v[0], fn.c_str());
            uint8_t parms[64] = {};
            const bool ok = size >= 0 && size <= 64 && CallFunction(v[0], fn.c_str(), parms, static_cast<size_t>(size));
            Log("hackpress: %s.%ls at %u ms -> %d", cls.c_str(), fn.c_str(), t, ok);
            continue;
        }
        const bool ok = me.controller && CallFunction(me.controller, g_pressFn.c_str(), nullptr, 0);
        Log("hackpress: pc.%ls at %u ms -> %d", g_pressFn.c_str(), t, ok);
    }
}
}  // namespace
void DebugHackPress(const char* args) {
    g_presses.clear();
    QueryPerformanceCounter(&g_pressT0);
    const char* s = args;
    if (*s == 'f') {  // f<Function> first: the pc function a press calls
        std::string fn;
        for (++s; *s && *s != ' '; ++s) fn += *s;
        g_pressFn.assign(fn.begin(), fn.end());
        while (*s == ' ') ++s;
    }
    while (*s) {
        const bool shot = *s == 's';
        if (shot) ++s;
        char* e = nullptr;
        const unsigned long v = strtoul(s, &e, 10);
        if (e == s) break;
        g_presses.emplace_back(static_cast<DWORD>(v), shot);
        s = e;
        while (*s == ' ') ++s;
    }
    std::sort(g_presses.begin(), g_presses.end());
    Log("hackpress: %u presses scheduled", static_cast<unsigned>(g_presses.size()));
}

// !hackauto <target> [offset ms] [stage gap ms]: a timed HACK press on the real minigame (the one a Hack Tool dart or the
// use key opens). The minigame's open is the first ShockPlayerController.GetCurrentHackTarget after arming (the Flash
// movie asks for it). Each stage of the target's HackInfo.HackingGames is read: GolfMeter entries are (type, start,
// width) with 0 white, 1 green, 2 blue, 3 red; the needle starts at StartingCursorPosition and moves CursorSpeed cells
// a second. The press for a stage is at the middle of its first green zone (else blue); the next stage is timed
// from that press plus the gap. Screenshots every 250 ms for the first 3 s calibrate the open (tests).
namespace {
struct HackAuto {
    bool armed = false, started = false;
    std::string target;
    int offsetMs = 0, gapMs = 0;
    float speed = 0.f;  // cells a second; 0: the stage's CursorSpeed
    bool quiet = false;  // the autopilot's own hacks: no calibration screenshots (disk)
} g_ha;
struct Stage { float startCell = 0.f, speed = 20.f, zoneMid = -1.f; int zoneType = -1; std::string name; };
std::vector<Stage> HackStages(void* target) {
    std::vector<Stage> out;
    void* info = nullptr;
    uint8_t ip[16] = {};
    const bool called = target && CallFunction(target, L"GetHackInfo", ip, 4);
    memcpy(&info, ip, 4);
    if (!info) return Log("hackauto: %s: no HackInfo (call %d)", target ? ObjectPath(target).c_str() : "no target", called), out;
    const int go = CheckedPropOffset(info, "HackingGames", "ArrayProperty", 12);
    if (go < 0) return Log("hackauto: %s has no HackingGames", ObjectPath(info).c_str()), out;
    // An array of names (8 bytes each), e.g. HackingGame_GAL_M_E: the Transient HackingGame object of that name.
    struct { FNameValue* data; int32_t num, max; } games{};
    memcpy(&games, static_cast<uint8_t*>(info) + go, sizeof(games));
    for (int i = 0; games.data && i < games.num && i < 8 && !IsBadReadPtr(games.data + i, 8); ++i) {
        const std::string want = NameEntryText(games.data[i]);
        void* g = nullptr;
        for (void* o : FindObjectsOfClass("HackingGame", want.c_str(), 8))
            if (ObjectName(o) == want) g = o;
        if (!g) { Log("hackauto: no %s", want.c_str()); continue; }
        Stage st;
        st.name = ObjectPath(g);
        const int so = CheckedPropOffset(g, "CursorSpeed", "FloatProperty", 4), sc = CheckedPropOffset(g, "StartingCursorPosition", "FloatProperty", 4),
                  mo = CheckedPropOffset(g, "GolfMeter", "ArrayProperty", 12);
        if (so >= 0) memcpy(&st.speed, static_cast<uint8_t*>(g) + so, 4);
        if (sc >= 0) memcpy(&st.startCell, static_cast<uint8_t*>(g) + sc, 4);
        if (mo >= 0) {
            struct { int32_t* data; int32_t num, max; } m{};
            memcpy(&m, static_cast<uint8_t*>(g) + mo, sizeof(m));
            for (int z = 0; m.data && z < m.num && z < 32 && !IsBadReadPtr(m.data + z * 3, 12); ++z) {
                const int type = m.data[z * 3], start = m.data[z * 3 + 1], width = m.data[z * 3 + 2];
                // Green (wider) beats blue (bonus, 2 cells); the first of each.
                if ((type == 1 && st.zoneType != 1) || (type == 2 && st.zoneType < 0)) st.zoneType = type, st.zoneMid = start + width * 0.5f;
            }
        }
        if (st.speed <= 0.f) st.speed = 20.f;
        out.push_back(st);
    }
    return out;
}
// The stage objects are made when the minigame opens (not there before the first one): the plan is built on the
// following frames, timed from the open.
void BuildHackPlan();
void OnHackTargetAsked(void*, void*) {
    if (!g_ha.armed || g_ha.started) return;
    g_ha.started = true;
    g_presses.clear();
    QueryPerformanceCounter(&g_pressT0);
    g_pressFn = L"HackAction";
    if (!g_ha.quiet)
        for (DWORD ms = 0; ms <= 3000; ms += 250) g_presses.emplace_back(ms, true);
    BuildHackPlan();
}
void BuildHackPlan() {
    auto v = FindObjectsOfClass("Object", g_ha.target.c_str(), 1);
    InvalidateScanIndex();
    auto stages = HackStages(v.empty() ? nullptr : v[0]);
    if (stages.empty() && PressMs() < 1000) return;  // again next frame
    g_ha.armed = false;
    double t = g_ha.offsetMs;
    std::string plan;
    for (auto& st : stages) {
        if (st.zoneMid < 0.f) break;
        t += (st.zoneMid - st.startCell) / (g_ha.speed > 0.f ? g_ha.speed : st.speed) * 1000.0;
        g_presses.emplace_back(static_cast<DWORD>(t), false);
        char b[160];
        snprintf(b, sizeof(b), " [%s %s mid %.1f -> %.0f ms]", st.name.c_str(), st.zoneType == 2 ? "blue" : "green", st.zoneMid, t);
        plan += b;
        t += g_ha.gapMs;
    }
    std::sort(g_presses.begin(), g_presses.end());
    Log("hackauto: %s minigame open on %s, plan at %u ms (%u stages): presses%s", g_ha.quiet ? "bot" : "TEST",
        g_ha.target.c_str(), PressMs(), static_cast<unsigned>(stages.size()), plan.c_str());
}
}  // namespace
// The autopilot's real hack (2026-12-25, pass 2 Gulag: GUL_AccessHolding ends on MessagePlayerFinishedHacking from
// HackableDoorControl0; pass 1 and the first pass-2 run cheat-completed it): armed right before the bot's Use opens the
// minigame, with the same timing as !hackauto (3 of 3 stages on Gallery's camera), no screenshots.
bool ArmBotHack(void* target) {
    if (!target) return false;
    static bool hooked = false;
    if (!hooked) hooked = true, RegisterEventHook("ShockGame.ShockPlayerController.GetCurrentHackTarget", &OnHackTargetAsked, true);
    // The stage objects only exist once the minigame is open (06:00: "no HackingGame_GTO_M_A"): the plan is built then.
    // pc.Use() on the door control did not open it (10 uses, the input context never changed): it is opened the way the
    // interaction does, ShockPlayer.LaunchHackingScreen(GetHackInfo(), target) (as !hackui).
    LocalPlayer me = ReadLocalPlayer();
    void* info = nullptr;
    if (IsHackedNow(target) == 1) return false;  // done: a plain use from now on
    if (!me.pawn || !CallFunction(target, L"GetHackInfo", &info, 4) || !info) return false;
    // The needle starts when the movie is up, some time after the launch (06:16: presses at 688/1041/1429 ms from the
    // launch shocked the hand, a red zone). Offsets are tried in turn, one per attempt; the one that works is logged by
    // the "finished hacking" line that follows.
    static const int kOffsets[] = {250, 500, 125, 375, 625, 0, 750};
    static int attempt = 0;
    g_ha = HackAuto{};
    g_ha.armed = true, g_ha.quiet = true, g_ha.target = ObjectName(target);
    g_ha.offsetMs = kOffsets[attempt++ % (sizeof(kOffsets) / sizeof(kOffsets[0]))];
    void* parms[2] = {info, target};
    const bool ok = CallFunction(me.pawn, L"LaunchHackingScreen", parms, sizeof(parms));
    Log("hackauto: bot hack of %s: armed (offset %d ms), LaunchHackingScreen -> %d", ObjectPath(target).c_str(), g_ha.offsetMs, ok);
    // Timed from the launch itself: a direct (non-dart) hack never asks GetCurrentHackTarget (06:08-06:09: the
    // minigame was up, screenshot 106568_060938_gul_hack, and no plan was built).
    if (ok) OnHackTargetAsked(nullptr, nullptr);
    else g_ha.armed = false;
    return ok;
}
// The dart way (what worked on Gallery, 3 of 3 stages): armed now, timed from the minigame's own first
// GetCurrentHackTarget after the bot's Hack Tool dart lands. No screenshots.
bool ArmDartHack(void* target) {
    if (!IsHackableTarget(target) || IsHackedNow(target) == 1) return false;
    static bool hooked = false;
    if (!hooked) hooked = true, RegisterEventHook("ShockGame.ShockPlayerController.GetCurrentHackTarget", &OnHackTargetAsked, true);
    g_ha = HackAuto{};
    g_ha.armed = true, g_ha.quiet = true, g_ha.target = ObjectName(target);
    Log("hackauto: bot dart hack armed for %s", ObjectPath(target).c_str());
    return true;
}
int HackedState(void* obj) { return IsHackedNow(obj); }
bool IsHackable(void* obj) { return IsHackableTarget(obj); }
void DebugHackAuto(const char* args) {
    char name[96] = {};
    int off = 0, gap = 0;
    float speed = 0.f;
    sscanf_s(args, "%95s %d %d %f", name, 96u, &off, &gap, &speed);
    static bool hooked = false;
    if (!hooked) hooked = true, RegisterEventHook("ShockGame.ShockPlayerController.GetCurrentHackTarget", &OnHackTargetAsked, true);
    g_ha = HackAuto{};
    g_ha.armed = true, g_ha.target = name, g_ha.offsetMs = off, g_ha.gapMs = gap, g_ha.speed = speed;
    auto v = FindObjectsOfClass("Object", name, 1);
    std::string desc;
    for (auto& st : HackStages(v.empty() ? nullptr : v[0])) {
        char b[160];
        snprintf(b, sizeof(b), " [%s start %.0f speed %.0f zone %d mid %.1f]", st.name.c_str(), st.startCell, st.speed, st.zoneType, st.zoneMid);
        desc += b;
    }
    Log("hackauto: armed for %s (offset %d ms, gap %d ms, speed %.1f); stages%s", name, off, gap, speed, desc.c_str());
}

namespace {
void BuildHackPlanTick() {
    if (g_ha.armed && g_ha.started) BuildHackPlan();
}
}  // namespace
// !memwatch: samples an object's memory on the game thread and logs the dwords that changed (finding native state
// with no property, e.g. the hacking needle). "pawn@5a0" follows the pointer at pawn+0x5a0 first.
namespace {
bool MwRead(uintptr_t a, uintptr_t& out) {
    __try {
        out = *reinterpret_cast<const uintptr_t*>(a);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
struct MemWatch {
    void* base = nullptr;
    std::string who;
    unsigned bytes = 0, samples = 0, ms = 0;
    DWORD next = 0, t0 = 0;
    std::vector<std::vector<uint32_t>> s;
    std::vector<DWORD> at;
} g_mw;
void MemWatchTick() {
    if (!g_mw.base || GetTickCount() < g_mw.next) return;
    std::vector<uint32_t> cur(g_mw.bytes / 4);
    for (size_t i = 0; i < cur.size(); ++i) {
        uintptr_t d = 0;
        cur[i] = MwRead(reinterpret_cast<uintptr_t>(g_mw.base) + 4 * i, d) ? static_cast<uint32_t>(d) : 0xDEADDEAD;
    }
    g_mw.s.push_back(std::move(cur));
    g_mw.at.push_back(GetTickCount() - g_mw.t0);
    g_mw.next = GetTickCount() + g_mw.ms;
    if (g_mw.s.size() < g_mw.samples) return;
    std::string times;
    for (DWORD t : g_mw.at) times += " " + std::to_string(t);
    Log("memwatch: %s %u bytes, %u samples at ms%s", g_mw.who.c_str(), g_mw.bytes, g_mw.samples, times.c_str());
    int lines = 0;
    for (size_t i = 0; i < g_mw.s[0].size() && lines < 80; ++i) {
        bool changed = false;
        for (auto& v : g_mw.s) changed |= v[i] != g_mw.s[0][i];
        if (!changed) continue;
        std::string out;
        for (auto& v : g_mw.s) {
            float f;
            memcpy(&f, &v[i], 4);
            char b[32];
            if (f == f && fabsf(f) > 1e-4f && fabsf(f) < 1e6f) snprintf(b, sizeof(b), " %.3f", f);
            else snprintf(b, sizeof(b), " #%x", v[i]);
            out += b;
        }
        Log("memwatch: +%zx:%s", 4 * i, out.c_str());
        ++lines;
    }
    g_mw = MemWatch{};
}
}  // namespace
// !peek <object>[@hexoff] [dwords]: dwords at the object (or at the pointer read at +off), each with a name if it
// is an object.
void DebugPeek(const char* args) {
    char who[96] = {};
    unsigned n = 16;
    sscanf_s(args, "%95s %u", who, 96u, &n);
    std::string w(who);
    long off = -1;
    const size_t at = w.find('@');
    if (at != std::string::npos) off = strtol(w.c_str() + at + 1, nullptr, 16), w.resize(at);
    uintptr_t base = 0;
    if (w.size() > 2 && w[0] == '0' && w[1] == 'x') base = strtoul(w.c_str(), nullptr, 16);
    else {
        auto v = FindObjectsOfClass("Object", w.c_str(), 1);
        if (!v.empty()) base = reinterpret_cast<uintptr_t>(v[0]);
    }
    if (base && off >= 0) {
        uintptr_t d = 0;
        base = MwRead(base + static_cast<uintptr_t>(off), d) ? d : 0;
    }
    if (!base) return Log("peek: nothing at %s", who);
    if (n > 64) n = 64;
    for (unsigned i = 0; i < n; ++i) {
        uintptr_t d = 0;
        if (!MwRead(base + 4 * i, d)) { Log("peek: +%x unreadable", 4 * i); break; }
        void* o = reinterpret_cast<void*>(d);
        Log("peek: %p +%02x = %08x%s%s", reinterpret_cast<void*>(base), 4 * i, static_cast<unsigned>(d), ObjectInGObjects(o) ? " " : "",
            ObjectInGObjects(o) ? ObjectPath(o).c_str() : "");
    }
}
void DebugMemWatch(const char* args) {
    char who[96] = {};
    unsigned bytes = 0x1000, samples = 8, ms = 100;
    sscanf_s(args, "%95s %x %u %u", who, 96u, &bytes, &samples, &ms);
    std::string w(who);
    unsigned follow = 0;
    bool doFollow = false;
    const size_t at = w.find('@');
    if (at != std::string::npos) doFollow = true, follow = strtoul(w.c_str() + at + 1, nullptr, 16), w.resize(at);
    LocalPlayer me = ReadLocalPlayer();
    void* o = w == "pawn" ? me.pawn : w == "pc" ? me.controller : nullptr;
    if (!o) {
        auto v = FindObjectsOfClass("Object", w.c_str(), 1);
        if (!v.empty()) o = v[0];
    }
    if (o && doFollow) {
        uintptr_t d = 0;
        o = MwRead(reinterpret_cast<uintptr_t>(o) + follow, d) ? reinterpret_cast<void*>(d) : nullptr;
    }
    if (!o) return Log("memwatch: no object %s", who);
    if (bytes > 0x10000) bytes = 0x10000;
    if (samples < 2) samples = 2;
    if (samples > 24) samples = 24;
    g_mw = MemWatch{};
    g_mw.base = o, g_mw.who = who, g_mw.bytes = bytes & ~3u, g_mw.samples = samples, g_mw.ms = ms;
    g_mw.t0 = GetTickCount();
    Log("memwatch: %s at %p (%s), %u samples every %u ms", who, o, ObjectInGObjects(o) ? ObjectPath(o).c_str() : "not a UObject", samples, ms);
}

// ---- Telekinesis (msg 103). The object a player holds with TK (TelekinesisAbility.Target) and its flight after the
// throw exist on every copy, but only the thrower's physics moves it. While held and for 4 s after the release the
// thrower streams its place and rotation (20 a second, unreliable); the others put their copy there, with a last
// reliable update where it came to rest.
#pragma pack(push, 1)
struct TkMsg {
    WorldMsg obj;
    FVector loc;
    FRotator rot;
    uint8_t held, last;
};
#pragma pack(pop)
// The object this copy's player holds with Telekinesis, or threw in the last 5 s (combat.cpp: its hits, and hits on it
// when it is an enemy, are this player's; rep.cpp: a replica held here is not put back at the host's place meanwhile).
static void* g_myTkObj = nullptr;
static DWORD g_myTkUntil = 0;
bool IsMyTkObject(void* a) { return a && a == g_myTkObj && static_cast<int>(g_myTkUntil - GetTickCount()) > 0; }
static void* g_remoteTkObj = nullptr;  // the object another player's Telekinesis moves here, until 3 s after its last update
static DWORD g_remoteTkUntil = 0;
bool IsRemoteTkObject(void* a) { return a && a == g_remoteTkObj && static_cast<int>(g_remoteTkUntil - GetTickCount()) > 0; }
void TkTick() {
    static void* ability = nullptr;
    static std::string level;
    static DWORD scanAt = 0, sendAt = 0, releasedAt = 0;
    static void* obj = nullptr;
    static std::string objPath, objCls;
    const DWORD now = GetTickCount();
    LocalPlayer me = ReadLocalPlayer();
    if (!me.pawn) return;
    if (level != LevelKey()) level = LevelKey(), ability = nullptr, obj = nullptr;
    // Every 2 s, also while there is none: a player without Telekinesis made this a full object scan every frame
    // (12-24 09:30-13:38: "world" 16-20 s of every 30 s on hosts without the plasmid, ~12 ms a frame).
    if (now - scanAt > 2000) {
        scanAt = now;
        ability = nullptr;
        for (void* a : FindObjectsOfClass("TelekinesisAbility", "", 8))
            if (GetObjectProp(a, "Player") == me.pawn) ability = a;
    }
    void* target = ability ? GetObjectProp(ability, "Target") : nullptr;
    if (target && !ActorLive(target)) target = nullptr;
    if (target && target != obj) {
        obj = target;
        // A replica (a host enemy grabbed on a guest) goes out under the host's path: the host moves its enemy, the
        // other guests their replica of it (2026-12-25: a guest's TK of a splicer was sent under the guest's own name).
        objPath = RepWirePath(obj);
        objCls = ClassName(obj);
        Log("tk: holding %s (%s) -> shown to the others", objPath.c_str(), objCls.c_str());
    }
    if (!obj) return;
    if (!target && !releasedAt) releasedAt = now, Log("tk: released %s", objPath.c_str());
    if (target) releasedAt = 0;
    g_myTkObj = obj, g_myTkUntil = now + 5000;
    const bool done = releasedAt && now - releasedAt > 4000;
    if (!ActorLive(obj) || RepWirePath(obj) != objPath) {
        obj = nullptr, releasedAt = 0;
        return;
    }
    if (!done && now - sendAt < 50) return;
    sendAt = now;
    if (IsNetActive()) {
        TkMsg m{};
        if (!PutObj(m.obj, objCls, objPath)) return;
        m.loc = ActorLocation(obj);
        if (const int ro = CheckedPropOffset(obj, "Rotation", "StructProperty", sizeof(FRotator)); ro >= 0)
            memcpy(&m.rot, static_cast<uint8_t*>(obj) + ro, sizeof(FRotator));
        m.held = target != nullptr;
        m.last = done;
        SendMsg(kMsgTk, &m, sizeof(m), kToAll, done);
    }
    if (done) Log("tk: %s at rest at (%.0f, %.0f, %.0f)", objPath.c_str(), ActorLocation(obj).X, ActorLocation(obj).Y, ActorLocation(obj).Z), obj = nullptr, releasedAt = 0;
}
void OnTkMsg(uint8_t from, const uint8_t* d, size_t n) {
    if (n < sizeof(TkMsg)) return;
    TkMsg m;
    memcpy(&m, d, sizeof(m));
    if (!wire::AllTerminated(m.obj.cls, m.obj.path)) return;
    if (!wire::FiniteVec(&m.loc.X, 3) || !wire::SaneState(m.loc.X, m.loc.Y, m.loc.Z, 0, 0, 0)) return;
    if (!PeerInReach(from, m.loc, wire::kTkReach, "telekinesis move", m.obj.path)) return;  // held or thrown by that player
    static std::string lastPath;
    static void* lastObj = nullptr;
    void* o = lastPath == m.obj.path && ActorLive(lastObj) ? lastObj : nullptr;
    if (!o && !IsHost()) o = RepFindByHostPath(m.obj.path);  // a host enemy: this guest's replica of it
    if (!o) o = FindWorldObject(m.obj);
    if (lastPath != m.obj.path) {
        lastPath = m.obj.path;
        Log("tk: player %u moves %s by telekinesis: %s", from, m.obj.path, o ? "following it here" : "not in this world");
    }
    if (o && IsA(o, "Pawn") && (o == ReadLocalPlayer().pawn || PuppetOwnerOf(o) >= 0)) o = nullptr;  // never a player
    lastObj = o;
    if (!o) return;
    g_remoteTkObj = o, g_remoteTkUntil = GetTickCount() + 3000;
    MoveActorTo(o, m.loc, true);
    SetActorRotation(o, m.rot);
    if (m.last) Log("tk: %s put at rest at (%.0f, %.0f, %.0f) here", m.obj.path, m.loc.X, m.loc.Y, m.loc.Z);
}

// ---- Little Sister turns (msg 106). The host hands every other orphaned sister (her Big Daddy dead) to a guest: that
// guest adopts, carries, gathers with and rescues or harvests her on its own copy, and nobody else may claim her. The
// owner streams her state (carried, where she is, done, its rescue/harvest totals); the host's copy follows it (hidden
// while on the guest's back, at her place otherwise) and the host makes the same vent choice, so the level's sister
// quest moves on and the host's world stays the authority. The owner's own copy is left alone by the host mirror.
#pragma pack(push, 1)
struct SisterMsg {
    char name[48];
    uint8_t owner;  // claim: the new owner; status: the sender
    uint8_t kind;   // 0 claim (host -> all), 1 status (owner -> host), 2 request (guest -> host: may I have her?)
    uint8_t carried, done;
    FVector loc;
    int32_t rescued, harvested;
    uint8_t gathering;  // status: the owner's sister is gathering (the host plays the gather loop on its copy)
};
#pragma pack(pop)
std::map<std::string, uint8_t> g_sisterOwner;
std::string g_sisterOwnerLevel;
void SisterLevelCheck() {
    if (g_sisterOwnerLevel != LevelKey()) g_sisterOwnerLevel = LevelKey(), g_sisterOwner.clear();
}
int32_t PawnCount(void* pawn, const wchar_t* fn) {
    int32_t v = -1;
    if (pawn) CallFunction(pawn, fn, &v, 4);
    return v;
}
std::set<void*> g_hadController;  // host: sisters seen with their AI controller (not bare test spawns); per level
// Which code takes a sister's controller away (12-27 round 13): logged with her state when it happens.
static void SisterUnPossessed(void* obj, void*) {
    if (!obj || !IsA(obj, "Gatherer")) return;
    const FVector l = ActorLocation(obj);
    Log("sister: %s UnPossessed (hidden %d, rescued %d, carried %d, at %.0f %.0f %.0f)", ObjectPath(obj).c_str(),
        GetBoolProp(obj, "bHidden"), GetBoolProp(obj, "bIsRescued"), GetBoolProp(obj, "bIsBeingCarried"), l.X, l.Y, l.Z);
}
void OnSisterMsg(uint8_t from, const uint8_t* d, size_t n) {
    {
        static std::string lvl;
        if (lvl != LevelKey()) lvl = LevelKey(), g_hadController.clear();
    }
    if (n < sizeof(SisterMsg)) return;
    SisterLevelCheck();
    SisterMsg m;
    memcpy(&m, d, sizeof(m));
    if (!wire::Terminated(m.name)) return;
    if (m.kind == 2) {
        // A guest at an unclaimed sister asks for her (first come). Only the host's bot handed sisters out (autopilot
        // ClaimSister), so with a person as host a guest could never adopt one: an unclaimed sister counted as the
        // host's, the guest's adoption was cleared, and her copy there was never stunned (2026-12-26). The host
        // gives her if nobody has her, the host has not adopted her, and her Big Daddy is down in the host's game.
        // The asker must be near her in the host's world (its replicated place within wire::kSisterAskReach), and its
        // asks and grants are budgeted (wire::SisterAskGate, per level).
        if (!IsHost() || from == 0 || g_sisterOwner.count(m.name)) return;
        static wire::SisterAskGate gate;
        static std::string gateLvl;
        if (gateLvl != LevelKey()) gateLvl = LevelKey(), gate.Reset();
        static wire::RejectLog refused;
        if (!gate.AllowAsk(from, GetTickCount())) return;
        void* g = nullptr;
        for (void* o : FindObjectsOfClass("Gatherer", m.name, 4))
            if (ObjectName(o) == m.name && !IsA(o, "GathererController")) g = o;
        LocalPlayer me = ReadLocalPlayer();
        if (!g || !ActorLive(g) || SisterResolved(g) || (me.pawn && GetObjectProp(me.pawn, "AdoptedGatherer") == g)) return;
        {
            bool inReach = false;
            const FVector at = ActorLocation(g);
            for (const PlayerState& r : RemotePlayers())
                if (r.id == from) inReach = wire::SisterAskReachOk(r.location.X - at.X, r.location.Y - at.Y, r.location.Z - at.Z);
            if (!inReach) {
                uint32_t k = 0;
                if (refused.Note(from, GetTickCount(), k)) Log("sister: player %u asked for %s: not near her here (refused, %u)", from, m.name, k);
                return;
            }
        }
        void* bd = GetObjectProp(g, "ProtectorEscort");
        float h = 0.f;
        const int ho = bd ? CheckedPropOffset(bd, "Health", "FloatProperty", 4) : -1;
        if (ho >= 0) memcpy(&h, static_cast<uint8_t*>(bd) + ho, 4);
        if (bd && ActorLive(bd) && h > 0.f) {
            static DWORD said = 0;
            if (GetTickCount() - said > 10000) said = GetTickCount(), Log("sister: player %u asked for %s: her Big Daddy still lives here", from, m.name);
            return;
        }
        if (!gate.AllowClaim(from)) {
            uint32_t k = 0;
            if (refused.Note(from, GetTickCount(), k)) Log("sister: player %u asked for %s: over its sister budget for this level (refused, %u)", from, m.name, k);
            return;
        }
        ClaimSister(m.name, from);
        Log("sister: player %u asked for %s first: hers to save (claimed for it)", from, m.name);
        return;
    }
    if (m.kind == 0) {
        if (from != 0) return;
        if (g_sisterOwner[m.name] != m.owner) Log("sister: the host gives %s to player %u", m.name, m.owner);
        g_sisterOwner[m.name] = m.owner;
        return;
    }
    if (!IsHost()) return;
    {
        auto own = g_sisterOwner.find(m.name);  // find: a status for an unknown name never makes an entry
        if (own == g_sisterOwner.end() || own->second != from || !wire::FiniteVec(&m.loc.X, 3)) return;
    }
    LocalPlayer me = ReadLocalPlayer();
    // Her place from the owner is taken only near the owner's replicated place here and without a teleport-sized step
    // the owner did not make too (wire::SisterPlaceOk); a refused place leaves her copy here where it is.
    static std::map<std::string, wire::SisterTrack> track;
    static std::string trackLvl;
    if (trackLvl != LevelKey()) trackLvl = LevelKey(), track.clear();
    static wire::RejectLog placeRefused;
    bool placeOk = false;
    float ownerAt[3] = {0, 0, 0};
    if (!m.done) {
        bool haveOwner = false;
        for (const PlayerState& r : RemotePlayers())
            if (r.id == from) haveOwner = true, ownerAt[0] = r.location.X, ownerAt[1] = r.location.Y, ownerAt[2] = r.location.Z;
        const float her[3] = {m.loc.X, m.loc.Y, m.loc.Z};
        wire::SisterTrack& t = track[m.name];
        placeOk = haveOwner && wire::SisterPlaceOk(her, ownerAt, t);
        if (placeOk) {
            t.have = true;
            for (int i = 0; i < 3; ++i) t.her[i] = her[i], t.owner[i] = ownerAt[i];
        }
    }
    for (void* g : FindObjectsOfClass("Gatherer", m.name, 4)) {
        if (ObjectName(g) != m.name || IsA(g, "GathererController")) continue;
        // Her AI here is left running (turning it down with setAILOD 0 mid-action crashed the host at exe+0xa3dcf8,
        // 2026-12-24 16:06:48, like waking frozen sisters did on guests): she is only kept at the owner's place.
        // A sister with no AI controller (a bare test spawn: SpawnActorOfClass, no linked pair) crashed the host 50 ms
        // after she was shown and moved here, in native code reading null+0x4bc (exe+0x9fb203, Gallery 12-26 08:10:27).
        // Such a sister is only hidden or left alone; the level's own pairs always have their controller.
        if (!m.done && GetObjectProp(g, "Controller")) g_hadController.insert(g);
        if (!m.done && !GetObjectProp(g, "Controller") && g_hadController.count(g)) {
            // A level sister given to a guest lost her AI controller here (12-27, RedLight/Gallery/Education/Ghetto: 1-30 s
            // after she was set down; the host then stopped showing her gather). She gets a new one of her own class.
            static std::map<void*, DWORD> lastTry;
            if (GetTickCount() - lastTry[g] > 5000) {
                lastTry[g] = GetTickCount();
                void* cls = GetObjectProp(g, "ControllerClass");
                void* c = cls ? SpawnActorOfClass(cls, ActorLocation(g), FRotator{0, 0, 0}) : nullptr;
                bool ok = false;
                if (c) {
                    void* pawn = g;
                    ok = CallFunction(c, L"Possess", &pawn, sizeof(pawn));
                }
                Log("sister: player %u's %s lost her AI controller here: a new %s -> %s (possess %d, controller now %s)", from, m.name,
                    cls ? ObjectName(cls).c_str() : "?", c ? ObjectPath(c).c_str() : "failed", ok,
                    GetObjectProp(g, "Controller") ? ObjectPath(GetObjectProp(g, "Controller")).c_str() : "None");
            }
        }
        if (!m.done && !GetObjectProp(g, "Controller")) {
            static std::map<std::string, bool> said;
            if (!said[m.name]) said[m.name] = true, Log("sister: player %u's %s has no AI controller here: not shown or moved", from, m.name);
            continue;
        }
        static std::map<std::string, int> shown;
        const int hide = m.carried || m.done ? 1 : 0;
        if (!shown.count(m.name) || shown[m.name] != hide) {
            shown[m.name] = hide;
            SetBoolProp(g, "bHidden", hide != 0);
            if (m.done) ActorSetCollision(g, false, false);
            Log("sister: player %u's %s %s here", from, m.name, m.done ? "is done (rescued or harvested): hidden" : hide ? "is on its back: hidden" : "is set down: shown");
        }
        if (!hide && ActorLive(g)) {
            const FVector l = ActorLocation(g);
            const float dx = l.X - m.loc.X, dy = l.Y - m.loc.Y, dz = l.Z - m.loc.Z;
            if (dx * dx + dy * dy + dz * dz > 150.f * 150.f) {
                uint32_t k = 0;
                if (placeOk) MoveActorTo(g, m.loc, true);
                else if (placeRefused.Note(from, GetTickCount(), k))
                    Log("sister: player %u's %s place (%.0f, %.0f, %.0f) is not by it here (%.0f, %.0f, %.0f): position refused (%u)", from,
                        m.name, m.loc.X, m.loc.Y, m.loc.Z, ownerAt[0], ownerAt[1], ownerAt[2], k);
            }
        } else if (hide && !m.done && !placeOk) {
            uint32_t k = 0;
            if (placeRefused.Note(from, GetTickCount(), k))
                Log("sister: player %u's %s on its back at (%.0f, %.0f, %.0f), not by it here: position refused (%u)", from, m.name,
                    m.loc.X, m.loc.Y, m.loc.Z, k);
        }
        // The owner's gather, shown here too: the gather loop on the host's copy from its start to its end (her AI
        // here never gathers for a guest; before, the host showed her standing at the body).
        static std::map<std::string, int> lastGather;
        const int gathering = !hide && n >= sizeof(SisterMsg) && m.gathering ? 1 : 0;
        auto lg = lastGather.find(m.name);
        if (lg == lastGather.end() || lg->second != gathering) {
            lastGather[m.name] = gathering;
            if (gathering) {
                FNameValue clip{};
                int ok = 0;
                for (const char* cn : {"GA_S_LoopGatherGun", "GA_Gatherer_Gather"}) {
                    if (!LookupName(cn, clip)) continue;
                    struct { FNameValue anim; int32_t ret; } v{clip, 0};
                    if (!CallFunction(g, L"IsAnimationValid", &v, sizeof(v)) || !v.ret) continue;
                    struct { int32_t channel; FNameValue anim; float easeIn; int32_t flags; int32_t ret; } pa{0, clip, 0.2f, 8, 0};
                    ok = CallFunction(g, L"PlayAnimationOnChannelFlatEaseIn", &pa, sizeof(pa)) && pa.ret;
                    Log("sister: player %u's %s gathers: %s here -> %d", from, m.name, cn, ok);
                    break;
                }
                if (!ok) Log("sister: player %u's %s gathers: no gather clip played here", from, m.name);
            } else if (lg != lastGather.end()) {
                Log("sister: player %u's %s stopped gathering", from, m.name);
            }
        }
    }
    // The owner's vent choice, made here too (the quest's per-sister objective, the host's world): a count the owner
    // has above the host's is answered once at the host's nearest vent (rescue) or with Harvest.
    // The owner's own counts when she became its turn are the baseline: one that goes up after that is her choice
    // (the owner's earlier history, which may differ from the host's, does not count).
    static std::map<std::string, std::pair<int, int>> base;
    const int hr = PawnCount(me.pawn, L"GetNumRescuedGatherers"), hh = PawnCount(me.pawn, L"GetNumHarvestedGatherers");
    if (!base.count(m.name)) base[m.name] = {m.rescued, m.harvested};
    auto& b0 = base[m.name];
    if (me.pawn && b0.first >= 0 && (m.rescued > b0.first || m.harvested > b0.second)) {
        const bool rescue = m.rescued > b0.first;
        b0 = {1 << 20, 1 << 20};  // answered once per sister
        // Not replayed with the host's own Harvest/RescueGatherer: that would be the host's reward (ADAM, the host's
        // counts) for the guest's choice. Her copy here is hidden for good and the sister quest moves on.
        char why[96];
        snprintf(why, sizeof(why), "player %u chose to %s %s", from, rescue ? "rescue" : "harvest", m.name);
        const bool ok = CreditSisterObjective(why);
        Log("sister: player %u chose to %s %s (its %d/%d, mine %d/%d): same here -> %d", from, rescue ? "rescue" : "harvest",
            m.name, m.rescued, m.harvested, hr, hh, ok);
    }
}
std::map<std::string, DWORD> g_sisterAskedAt;  // a guest's asks for unclaimed sisters (host name -> when)
static void ClearForeignAdoption(void* pawn) {
    void* ad = GetObjectProp(pawn, "AdoptedGatherer");
    if (ad && ActorLive(ad) && SisterOwner(HostSisterName(ad)) != LocalPlayerId()) {
        // An unclaimed sister this player adopted at her own prompt: asked for just now, the host's answer is awaited
        // (5 s) before the adoption counts as the host's.
        const std::string hn = HostSisterName(ad);
        auto asked = g_sisterAskedAt.find(hn);
        if (!g_sisterOwner.count(hn) && asked != g_sisterAskedAt.end() && GetTickCount() - asked->second < 5000) return;
        const int off = CheckedPropOffset(pawn, "AdoptedGatherer", "ObjectProperty", 4);
        if (off >= 0) *reinterpret_cast<void**>(static_cast<uint8_t*>(pawn) + off) = nullptr;
        Log("sister: %s is adopted here but is player %u's: adoption cleared (%d)", HostSisterName(ad).c_str(),
            SisterOwner(HostSisterName(ad)), off >= 0);
    }
}
// A sister the mod hid (the host's copy of one on a guest's back, or one gone on another copy) was saved hidden in the
// host's QuickSave, and both copies loaded her hidden: the guest's bot never went for her own sister (2026-12-24 23:21,
// Bouncer1 bHidden 1). Once per level, a few seconds after it loads: every live sister not rescued and not carried is
// shown again; the hide paths apply again where they still hold.
void UnhideSavedSisters(DWORD now) {
    static std::string level;
    static DWORD since = 0;
    if (level != LevelKey()) level = LevelKey(), since = now;
    if (!since || now - since < 4000) return;
    since = 0;
    for (void* g : FindObjectsOfClass("Gatherer", "", 32)) {
        if (IsA(g, "GathererController") || SisterResolved(g) || GetBoolProp(g, "bIsBeingCarried") == 1) continue;
        if (GetBoolProp(g, "bHidden") != 1) continue;
        SetBoolProp(g, "bHidden", false);
        ActorSetCollision(g, true, true);
        Log("sister: %s was loaded hidden (a mod hide kept in the save): shown again", ObjectName(g).c_str());
    }
}
// A guest arrives with the host's save: a gift the host earned and has not opened yet is in that save, shown, and the
// level-start check (Gallery Script131 LevelStartCheckSaveRewards) counts the host's rescues. Once per level, a few
// seconds after it loads, every shown gift container here is the host's: hidden (chooser only). Gifts this guest earns
// afterwards are revealed by its own rescues' scripts.
void HideHostsSavedGifts(DWORD now) {
    static std::string level;
    static DWORD since = 0;
    if (level != LevelKey()) level = LevelKey(), since = now;
    if (!since || now - since < 5000) return;
    since = 0;
    int n = 0;
    for (void* a : FindObjectsWhoseClassHas("Actor", "Container", 4000)) {
        if (!IsSisterGift(a) || !NameHas(ClassName(a), "Container") || GetBoolProp(a, "bHidden") == 1 || !ActorLive(a)) continue;
        SetBoolProp(a, "bHidden", true);
        if (GetBoolProp(a, "bCollideActors") == 1) ActorSetCollision(a, false, false);
        Log("gift: %s ('%s') came shown with the host's save: the host's gift, hidden here", ObjectPath(a).c_str(), LabelText(a).c_str());
        ++n;
    }
    if (n) Log("gift: %d of the host's gift containers hidden here", n);
}
// An FString's text (ASCII) into buf; SEH-guarded, no C++ objects here.
bool ReadGoalFStr(const void* at, char* buf, int cap) {
    buf[0] = 0;
    __try {
        struct FStr { const wchar_t* d; int n, m; };
        const FStr* f = static_cast<const FStr*>(at);
        if (!f->d || f->n <= 0 || f->n >= 256) return false;
        int i = 0;
        for (; i < f->n && i < cap - 1 && f->d[i]; ++i) buf[i] = static_cast<char>(f->d[i] < 128 ? f->d[i] : '?');
        buf[i] = 0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        buf[0] = 0;
        return false;
    }
}
// The open gather bug (a sister's gather paused at the deploy, then she walks into a vent), from the game's script code
// (ShockAI.U and Gallery.bsm, read offline):
// 1. Gallery Script514 (TurnOnBigDaddyScenes) spawns the three pairs and posts on each sister a CharacterMoveToGoal
//    named "StayPut" (priority 100, bShouldNeverSucceed, destination: herself). Only the pair's scene script takes it
//    off (ParkSister = Bouncer2: Script510, ActionRemoveGoal "StayPut", run by ExecParkDaddySceneTR). The test saves
//    reach her Big Daddy without that trigger, so StayPut stays on her for good and beats every gather (50). That is
//    why Bouncer2 fails on the host too (QuickSave runs 12-24 22:56, 23:24, 23:33, 23:47) while Bouncer1 passes.
// 2. GathererCommanderAction's Running state loops GatherResource() while her Big Daddy lives; when its goal goes, the
//    loop ends with ReturnToVent() (a vent goal, priority 70). On the host her Big Daddy's death ran
//    HandleProtectorEscortDied, which ends that loop then, and the later adoption (BecomeAdopted) takes the vent goal
//    off. On a guest that death is the replica's and never reaches her AI (the mod only calls BecomeStunned), so the
//    loop still waits; the adoption's ForgetAboutGathering ends it, and the state code posts ReturnToVent() just after
//    the adoption. Her panic goal from the Big Daddy's fight (75) is left too. Both beat the gather.
// So while this player carries or deploys its adopted sister, on any copy: named goals a level script posted on her
// (no parent action) are taken off the way ActionRemoveGoal does (unPostGoal(None)), and the commander's vent goal and
// a panic goal whose Big Daddy is dead are taken off the way BecomeAdopted / HandleProtectorEscortDied do (unPostGoal,
// Release, None). The gather that follows is the game's own.
void CleanAdoptedSister() {
    static std::string level;
    static std::set<void*> done;  // goals taken off (an unposted goal can stay in memory a while)
    if (level != LevelKey()) level = LevelKey(), done.clear();
    LocalPlayer me = ReadLocalPlayer();
    void* sis = me.pawn ? GetObjectProp(me.pawn, "AdoptedGatherer") : nullptr;
    if (!sis || !ActorLive(sis) || IsA(sis, "GathererController") || SisterResolved(sis) || GetBoolProp(sis, "bHasBeenAdopted") != 1) return;
    if (!IsHost() && SisterOwner(HostSisterName(sis)) != LocalPlayerId()) return;  // ClearForeignAdoption's case
    const std::string who = ObjectName(sis);
    if (void* res = GetObjectProp(sis, "CharacterAI")) {
        // Only a goal that pins her: a level script's named move goal that never succeeds and whose destination is
        // herself (StayPut). Other script goals (a later level may move a sister on purpose) are left alone.
        void* ctrl = GetObjectProp(sis, "Controller");
        {
            for (void* goal : FindObjectsOfClass("CharacterMoveToGoal", "", 512)) {
                if (done.count(goal) || GetObjectProp(goal, "resource") != res || GetObjectProp(goal, "parentAction")) continue;
                if (GetBoolProp(goal, "bShouldNeverSucceed") != 1) continue;
                const int no = CheckedPropOffset(goal, "goalName", "StrProperty", 12);
                char nm[64];
                if (no < 0 || !ReadGoalFStr(static_cast<uint8_t*>(goal) + no, nm, sizeof(nm)) || !nm[0] || !strcmp(nm, "<unnamed goal>")) continue;
                bool atHer = false;  // an object property of the goal (its destination) that is her pawn or her controller
                for (const std::string& d : DescribeProperties(goal, "")) {
                    char full[96] = {}, type[48] = {};
                    unsigned off = 0;
                    if (sscanf_s(d.c_str(), "%95s %47s @%x", full, 96u, type, 48u, &off) != 3 || off < 0x28 || strcmp(type, "ObjectProperty")) continue;
                    if (strstr(full, ".resource") || strstr(full, ".parentAction")) continue;
                    void* v = nullptr;
                    memcpy(&v, static_cast<uint8_t*>(goal) + off, 4);
                    if (v && (v == sis || v == ctrl)) atHer = true;
                }
                if (!atHer) {  // logged once per goal, so a pinning goal whose destination is not an object shows here
                    static std::set<void*> told;
                    if (told.insert(goal).second) {
                        std::string props;
                        for (const std::string& d : DescribeProperties(goal, "")) props += " | " + d;
                        Log("sister: my %s has the level script's never-succeeding goal '%s' not aimed at her: kept;%s", who.c_str(), nm,
                            props.substr(0, 700).c_str());
                    }
                    continue;
                }
                done.insert(goal);
                void* none = nullptr;
                const bool ok = FunctionParmsSize(goal, L"unPostGoal") == 4 && CallFunction(goal, L"unPostGoal", &none, 4);
                Log("sister: my %s had the level script's goal '%s' (%s, from her life before the adoption): taken off -> %d",
                    who.c_str(), nm, ObjectPath(goal).c_str(), ok);
            }
        }
    }
    void* c = nullptr;
    if (FunctionParmsSize(sis, L"GetGathererCommanderAction") != 4 || !CallFunction(sis, L"GetGathererCommanderAction", &c, 4) || !c) return;
    void* bd = GetObjectProp(sis, "ProtectorEscort");
    float h = 0.f;
    const int ho = bd ? CheckedPropOffset(bd, "Health", "FloatProperty", 4) : -1;
    if (ho >= 0) memcpy(&h, static_cast<uint8_t*>(bd) + ho, 4);
    const bool bdAlive = bd && ActorLive(bd) && h > 0.f;
    for (const char* prop : {"CurrentReturnToVentGoal", "CurrentPanicGoal"}) {
        const bool panic = prop[7] == 'P';
        if (panic && bdAlive) continue;
        const int off = CheckedPropOffset(c, prop, "ObjectProperty", 4);
        if (off < 0) continue;
        void*& slot = *reinterpret_cast<void**>(static_cast<uint8_t*>(c) + off);
        // Goals come from a pool (Allocate), so a slot is judged by what it holds now, not by the pointer.
        void* goal = slot;
        if (!goal) continue;
        const bool ok = FunctionParmsSize(goal, L"unPostGoal") == 4 && CallFunction(goal, L"unPostGoal", &c, 4);
        if (ok) CallFunction(goal, L"Release");
        if (ok) slot = nullptr;
        static int said = 0;
        if (said++ < 20)
            Log("sister: my adopted %s still had %s %s (%s): taken off -> %d", who.c_str(), prop, ObjectName(goal).c_str(),
                panic ? "her dead Big Daddy's panic" : "posted after the adoption by her commander's old gather loop", ok);
    }
}
// A sister of this player deployed on a corpse whose gather a level script's move goal keeps paused. gatherdiag,
// Gallery 18:09:59 (g1, Bouncer2 from PTGAL2): GatherResourceAction0 bPausedDueToExclusivity 1, then 1 too, while
// CharacterMoveToAction2 (exclusive) achieves Gallery.Script514.CharacterMoveToGoal2 through MoveToGoal81 (priority
// 100, against the gather's 50), never achieved: she stands and the gather never starts ("did not finish in 90 s").
// That move goal belongs to her life before the adoption. Once her current gather is paused, it and her vent goal
// are kept under the gather's priority (logged), so the next deploy's gather runs.
void UnblockMyGather(DWORD now) {
    static DWORD last = 0;
    if (now - last < 1500) return;
    last = now;
    for (void* ga : FindObjectsOfClass("GatherResourceAction", "", 64)) {
        if (GetBoolProp(ga, "bPausedDueToExclusivity") != 1 || GetBoolProp(ga, "bGatherSuccessful") == 1) continue;
        void* booty = GetObjectProp(ga, "Booty");
        if (!booty) continue;
        // her: the sister deployed on that corpse, and she is this player's
        void* sis = nullptr;
        for (void* g : FindObjectsOfClass("Gatherer", "", 32))
            if (!IsA(g, "GathererController") && GetObjectProp(g, "AdoptionDeployedBooty") == booty) sis = g;
        if (!sis) continue;
        auto ow = g_sisterOwner.find(HostSisterName(sis));
        if (ow == g_sisterOwner.end() || ow->second != LocalPlayerId()) continue;
        const std::string path = ObjectPath(ga);
        const size_t dot = path.rfind('.');
        if (dot == std::string::npos) continue;
        const std::string outer = path.substr(0, dot + 1);
        // Cause found offline and handled in CleanAdoptedSister (Script514's "StayPut" goal, and the vent goal her
        // commander posts after a guest's adoption). This stays as the log of what still holds a paused gather.
        // Was (Gallery PTGAL2, g1 owns Bouncer2, 12-26 20:25-21:07, 4 live runs): her gather is paused at the deploy
        // by the level script's CharacterMoveToAction2 (Script514, MoveToGoal81 at 100). Ending it (instantSucceed,
        // c19b07e), keeping it and her ReturnToVentGoal under the gather (7da7ca1) or failing her ReturnToVentAction
        // (she fell through the floor) did not resume the gather; ReturnToVentAction0 then ran (its goal 70 -> 100) and
        // she went into a vent. Only the log line below is kept.
        // Raising the gather's own goal (150) does not resume a paused gather either (21:06:29), but it is harmless and
        // the line says which action holds her.
        // Priority is a FloatProperty or an IntProperty (BS2's AI goals): both are read and written.
        void* gg = GetObjectProp(ga, "achievingGoal");
        const int gpf = gg ? CheckedPropOffset(gg, "Priority", "FloatProperty", 4) : -1;
        const int gpi = gg && gpf < 0 ? CheckedPropOffset(gg, "Priority", "IntProperty", 4) : -1;
        uint8_t* gb = static_cast<uint8_t*>(gg);
        const float gp = gpf >= 0 ? *reinterpret_cast<float*>(gb + gpf) : gpi >= 0 ? static_cast<float>(*reinterpret_cast<int*>(gb + gpi)) : 999.f;
        if (gp < 150.f) {
            if (gpf >= 0) *reinterpret_cast<float*>(gb + gpf) = 150.f;
            else *reinterpret_cast<int*>(gb + gpi) = 150;
            std::string blockers;
            for (void* x : FindObjectsOfClass("ReturnToVentAction", "", 64))
                if (ObjectPath(x).compare(0, outer.size(), outer) == 0 && GetBoolProp(x, "bPausedDueToExclusivity") != 1 && GetObjectProp(x, "achievingGoal"))
                    blockers += " " + ObjectName(x);
            for (void* x : FindObjectsOfClass("CharacterMoveToAction", "", 64))
                if (ObjectPath(x).compare(0, outer.size(), outer) == 0 && GetBoolProp(x, "bPausedDueToExclusivity") != 1 && GetObjectProp(x, "achievingGoal"))
                    blockers += " " + ObjectName(x);
            Log("sister: my %s's gather at %s is paused (running:%s): %s priority %.0f -> 150", ObjectName(sis).c_str(),
                ObjectName(booty).c_str(), blockers.empty() ? " none" : blockers.c_str(), ObjectName(gg).c_str(), gp);
        }
    }
}
void SisterTick() {
    static DWORD last = 0;
    const DWORD now = GetTickCount();
    if (now - last < 500 || !IsNetActive()) return;
    last = now;
    if (!ModesAny()) UnhideSavedSisters(now);
    if (!ModesAny()) CleanAdoptedSister();
    if (!ModesAny()) UnblockMyGather(now);
    // While this player stands at the gift it opened (its items are taken one by one, or later), the others keep
    // their window open: told again every 5 s.
    {
        static DWORD resent = 0;
        LocalPlayer me = ReadLocalPlayer();
        void* used = g_myGift && now - g_myGiftAt < 300000 ? g_myGift : nullptr;
        if (used && now - resent > 5000 && ActorLive(used) && IsSisterGift(used) && GiftNear(ActorLocation(used), me.location)) {
            resent = now;
            Send(kMsgGift, used, ObjectPath(used));
        }
    }
    if (!ModesAny() && !IsHost()) HideHostsSavedGifts(now);
    if (IsHost()) {
        // The host too: a sister handed to a guest while the host's own prompt for her was open got adopted here
        // (21:31:10, Bouncer0: given away, Adopt answered 0.5 s later). Her copy here follows the guest's.
        LocalPlayer me = ReadLocalPlayer();
        if (me.pawn && !ModesAny()) {
            ClearForeignAdoption(me.pawn);
            // The host adopted an unclaimed sister itself: hers is the host's (a guest's later request is refused).
            void* ad = GetObjectProp(me.pawn, "AdoptedGatherer");
            if (ad && ActorLive(ad) && !g_sisterOwner.count(ObjectName(ad))) ClaimSister(ObjectName(ad), 0);
        }
        return;
    }
    SisterLevelCheck();
    LocalPlayer me = ReadLocalPlayer();
    if (!me.pawn) return;
    // A sister given to this player: on the host's copy her Big Daddy's death stunned her (Gatherer.BecomeStunned, the
    // crying state; CanBeUsedNow = CanSaveOrPacify needs IsStunned, IsAbandoned or ForceAllowPickup). That death here
    // is the replica's and never stuns her, so the Adopt did nothing (2026-12-24 14:10-15:40). Stunned here once her
    // escort is dead on this copy too; again every 20 s while she is not adopted and not stunned.
    {
        static std::map<std::string, DWORD> stunAt;
        for (auto& [name, owner] : g_sisterOwner) {
            if (owner != LocalPlayerId()) continue;
            for (void* g : {SisterHere(name)}) {
                if (!g || !ActorLive(g)) continue;
                if (GetObjectProp(me.pawn, "AdoptedGatherer") == g) continue;
                // Afraid of this player on this copy: another player's hits on her (or her Big Daddy) replayed here can
                // name this copy's own pawn as PanicInducer (Gallery 17:53, the host's dart and drill: g1's copy had
                // PanicInducer = its own ShockPlayer0, and 20 Adopt() tries opened no prompt while IsStunned and
                // CanBeUsedNow were 1). She was given to this player, so that fear is not this player's: cleared.
                if (GetObjectProp(g, "PanicInducer") == me.pawn) {
                    const int po = CheckedPropOffset(g, "PanicInducer", "ObjectProperty", 4);
                    if (po >= 0) *reinterpret_cast<void**>(static_cast<uint8_t*>(g) + po) = nullptr;
                    Log("sister: %s is mine and was afraid of me here (PanicInducer): cleared %d", name.c_str(), po >= 0);
                }
                void* bd = GetObjectProp(g, "ProtectorEscort");
                float h = 0.f;
                const int ho = bd ? CheckedPropOffset(bd, "Health", "FloatProperty", 4) : -1;
                if (ho >= 0) memcpy(&h, static_cast<uint8_t*>(bd) + ho, 4);
                // The host gives her out once her Big Daddy is down there. This copy's escort can be another, live one
                // (21:41 Gallery: SpawnedBouncer_Gallery3 here, Gallery0 on the host): waiting for it left her unstunned
                // and 10 Adopt() tries did nothing. The host's word counts.
                const bool escortHere = bd && ActorLive(bd) && h > 0.f;
                int32_t st = 0;
                CallFunction(g, L"IsStunned", &st, 4);
                if (st & 1) continue;
                auto it = stunAt.find(name);
                if (it != stunAt.end() && now - it->second < 20000) continue;
                stunAt[name] = now;
                const bool ok = CallFunction(g, L"BecomeStunned");
                int32_t use = 0;
                CallFunction(g, L"CanBeUsedNow", &use, 4);
                Log("sister: %s is mine and orphaned here: BecomeStunned -> %d (usable now %d%s)", name.c_str(), ok, use & 1,
                    escortHere ? ", her escort still lives on this copy" : "");
            }
        }
    }
    // An unclaimed sister within reach: asked for (the host decides; every 3 s at most per sister).
    if (!ModesAny()) {
        std::map<std::string, DWORD>& askedAt = g_sisterAskedAt;
        // Her choice prompt in focus counts as within reach: the real ADOPT / HARVEST prompt opens from further than
        // 220 uu (live 12-31 RedLight: g1 adopted her through the prompt from ~250 uu, never asked, and the adoption was
        // cleared as the host's).
        void* focus = me.controller ? GetObjectProp(me.controller, "CurrentUseFocus") : nullptr;
        void* adopted = GetObjectProp(me.pawn, "AdoptedGatherer");
        for (void* g : FindObjectsOfClass("Gatherer", "", 32)) {
            if (IsA(g, "GathererController") || SisterResolved(g) || GetBoolProp(g, "bHidden") == 1) continue;
            const std::string hn = HostSisterName(g);
            if (hn.empty() || g_sisterOwner.count(hn)) continue;
            const FVector l = ActorLocation(g);
            const float dx = l.X - me.location.X, dy = l.Y - me.location.Y, dz = l.Z - me.location.Z;
            if (dx * dx + dy * dy + dz * dz > 220.f * 220.f && g != focus && g != adopted) continue;
            DWORD& at = askedAt[hn];
            if (at && now - at < 3000) continue;
            at = now;
            SisterMsg q{};
            if (!wire::Put(q.name, hn)) {  // never a cut sister name
                LogWireSkip("sister name", hn);
                continue;
            }
            q.owner = LocalPlayerId();
            q.kind = 2;
            SendMsg(kMsgSister, &q, sizeof(q), kToHost);
            static DWORD said = 0;
            if (now - said > 10000) said = now, Log("sister: at unclaimed %s: asked the host for her", hn.c_str());
        }
    }
    // A sister adopted on this copy that is not this player's: a guest that loads the host's save gets the host's
    // adoption with it (12-24 20:28, Gallery QuickSave: the guest's AdoptedGatherer was the host's Bouncer1). Its bot
    // then tried Adopt() on her every 6 s while the host carried her, and the guest could deploy the host's sister.
    // UnadoptGatherer (native) left it set (20:41, every 5 s), so ShockPlayer.AdoptedGatherer is cleared here; her copy
    // keeps following the owner's.
    if (!ModesAny()) ClearForeignAdoption(me.pawn);
    // This player's own vent choice: the host's matching gain is not added here (parity's vent window).
    static int lastTotal = -1;
    const int total = PawnCount(me.pawn, L"GetNumRescuedGatherers") + PawnCount(me.pawn, L"GetNumHarvestedGatherers");
    if (lastTotal >= 0 && total > lastTotal) {
        bool ownedOne = false;
        for (auto& kv : g_sisterOwner) ownedOne |= kv.second == LocalPlayerId();
        if (ownedOne) g_ventReplayAt = now, Log("sister: my own rescue/harvest (total %d -> %d)", lastTotal, total);
    }
    lastTotal = total;
    for (auto& [name, owner] : g_sisterOwner) {
        if (owner != LocalPlayerId()) continue;
        void* sis = SisterHere(name);
        SisterMsg m{};
        if (!wire::Put(m.name, name)) {  // never a cut sister name
            LogWireSkip("sister name", name);
            continue;
        }
        m.owner = LocalPlayerId();
        m.kind = 1;
        const bool mine = sis && GetObjectProp(me.pawn, "AdoptedGatherer") == sis;
        m.carried = mine && GetBoolProp(sis, "bIsBeingCarried") == 1;
        m.gathering = mine && GetBoolProp(sis, "bIsGathering") == 1 ? 1 : 0;
        // Not found here is not "done": SisterResolved(null) is true, and a guest whose copy of her was not found for
        // a moment (Abyss 12-27 04:16:29, SloPro1 11000 uu away, never adopted) told the host she was rescued, and
        // the host hid her. With no actor here she is done only once this player's rescue + harvest count went up
        // after she became theirs.
        static std::map<std::string, int> totalAtTurn;
        auto at = totalAtTurn.find(name);
        if (at == totalAtTurn.end()) at = totalAtTurn.emplace(name, total).first;
        m.done = sis ? SisterResolved(sis) : total > at->second;
        if (!sis && !m.done) continue;  // nothing to say about her
        if (m.done) {
            static std::set<std::string> said;
            if (said.insert(LevelKey() + "|" + name).second)
                Log("sister: my %s counts as done here (actor %s, live %d, rescued %d, rescues+harvests %d, at the turn %d)", name.c_str(),
                    sis ? ObjectPath(sis).c_str() : "none", sis ? ActorLive(sis) : -1, sis ? GetBoolProp(sis, "bIsRescued") : -1,
                    total, at->second);
        }
        m.loc = sis ? ActorLocation(sis) : me.location;
        if (m.carried) m.loc = me.location;
        m.rescued = PawnCount(me.pawn, L"GetNumRescuedGatherers");
        m.harvested = PawnCount(me.pawn, L"GetNumHarvestedGatherers");
        SendMsg(kMsgSister, &m, sizeof(m), kToHost);
    }
}

// Guest: the host's name of this copy's sister. A script pair made here (rep.cpp SpawnLinkedPairFor) can be named
// differently from the host's; the turns, the mirror and the status messages go by the host's names.
std::string HostSisterName(void* sis) {
    if (!sis) return "";
    if (IsHost()) return ObjectName(sis);
    const std::string p = RepWirePath(sis);
    const size_t dot = p.find_last_of('.');
    return dot == std::string::npos ? p : p.substr(dot + 1);
}
void* SisterHere(const std::string& hostName) {
    if (!IsHost()) {
        if (void* r = RepFindByHostPath(CurrentMapName() + "." + hostName))
            if (IsA(r, "Gatherer") && !IsA(r, "GathererController") && ActorLive(r)) return r;
    }
    // Live actors only: a deleted object of her name (a replica the guest's game took away, 12-27 Ghetto) made a
    // guest's orphan count as done at the hand-over, and the host then hid her for everyone.
    for (void* g : FindObjectsOfClass("Gatherer", hostName.c_str(), 4))
        if (ObjectName(g) == hostName && !IsA(g, "GathererController") && ActorLive(g) && (IsHost() || HostSisterName(g) == hostName)) return g;
    return nullptr;
}
// A sister already rescued stays as an actor on the rescuer's copy (2026-12-24 22:49: Bouncer0 with bIsRescued 1 after
// the host's rescue): she was still listed for the others, so their copy never hid her, and the autopilot tried to
// adopt her again for minutes.
bool SisterResolved(void* g) { return !g || !ActorLive(g) || GetBoolProp(g, "bIsRescued") == 1; }
uint8_t SisterOwner(const std::string& name) {
    SisterLevelCheck();
    auto it = g_sisterOwner.find(name);
    if (it == g_sisterOwner.end() && !IsHost() && !g_sisterOwner.empty()) {
        // A local sister's own name: the host's name for her (kept 2 s; this is asked many times a frame).
        static std::map<std::string, std::pair<DWORD, std::string>> hostNameOf;
        auto& c = hostNameOf[name];
        if (!c.first || GetTickCount() - c.first > 2000) {
            c = {GetTickCount(), name};
            for (void* g : FindObjectsOfClass("Gatherer", name.c_str(), 4))
                if (ObjectName(g) == name && !IsA(g, "GathererController")) c.second = HostSisterName(g);
        }
        if (c.second != name) it = g_sisterOwner.find(c.second);
    }
    return it == g_sisterOwner.end() ? 0 : it->second;
}
bool SisterClaimed(const std::string& hostName) {
    SisterLevelCheck();
    return g_sisterOwner.count(hostName) != 0;
}
void ClaimSister(const std::string& name, uint8_t owner) {
    SisterLevelCheck();
    if (!IsHost() || g_sisterOwner.count(name)) return;
    g_sisterOwner[name] = owner;
    SisterMsg m{};
    if (!wire::Put(m.name, name)) {  // never a cut sister name
        LogWireSkip("sister name", name);
        return;
    }
    m.owner = owner;
    m.kind = 0;
    SendMsg(kMsgSister, &m, sizeof(m), kToAll);
    Log("sister: %s goes to player %u (turns)", name.c_str(), owner);
}


// ---- Container loot: picker only (user decision 2026-12-25) -------------------------------------------------------
// Bodies, lockers and desks are local menus: every copy rolled and kept its own contents, so each player could empty
// the same container (shared loot). Now the item taken goes to the taker only and the slot is emptied on every other
// copy: ShockPlayerController.CollectContainerItemInSlot(slot) / CollectAllContainerItems are watched; the others set
// that LootSlot's Loot to None, mark the container rolled (NumTimesRolled >= 1, so opening it does not roll it again),
// interacted and searched. The Container object is the placed actor's subobject (same path on every copy).
namespace {
#pragma pack(push, 1)
struct LootMsg {
    char path[160];
    int32_t slot;      // -1: all
    char story[64];    // a key or quest item class taken (wire::StoryLootClass), for copies whose container is not rolled
};
#pragma pack(pop)
void* CurrentContainer(void* pawn) {
    if (!pawn || FunctionParmsSize(pawn, L"GetCurrentContainer") != 4) return nullptr;
    void* c = nullptr;
    CallFunction(pawn, L"GetCurrentContainer", &c, 4);
    if (c && !IsA(c, "Container")) {  // an actor: its Container subobject
        void* sub = GetObjectProp(c, "Container");
        if (sub) c = sub;
    }
    return c;
}
// Container.LootSlots: a dynamic array of LootSlot objects, or (some classes) a single LootSlot object. The type is
// read from the property itself (19:37: reading a lone object as an array faulted in OnFrame on every receiver).
int LootSlotsKind(void* cont) {  // 2 array, 1 single object, 0 unknown
    void* prop = cont ? FindPropertyObject(cont, "LootSlots") : nullptr;
    const std::string k = prop ? ClassName(prop) : "";
    static std::set<std::string> said;
    if (said.insert(k).second) Log("loot: Container.LootSlots is a %s", k.empty() ? "(missing)" : k.c_str());
    return k == "ArrayProperty" ? 2 : k == "ObjectProperty" ? 1 : 0;
}
int LootSlotCount(void* cont) {
    const int kind = LootSlotsKind(cont);
    const int off = kind ? FindPropertyOffset(cont, "LootSlots") : -1;
    if (off < 0) return 0;
    if (kind == 1) return *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(cont) + off) ? 1 : 0;
    const int n = *reinterpret_cast<const int32_t*>(static_cast<const uint8_t*>(cont) + off + 4);
    return n >= 0 && n <= 64 ? n : 0;
}
void* LootSlotAt(void* cont, int i) {
    const int kind = LootSlotsKind(cont);
    const int off = kind ? FindPropertyOffset(cont, "LootSlots") : -1;
    if (off < 0 || i < 0 || i >= LootSlotCount(cont)) return nullptr;
    void* const* p = reinterpret_cast<void* const*>(static_cast<const uint8_t*>(cont) + off);
    void* o = kind == 1 ? *p : (*reinterpret_cast<void** const*>(p))[i];
    return o && ObjectInGObjects(o) && IsA(o, "LootSlot") ? o : nullptr;
}
// The key or quest item class in slot (or any slot for -1), read before the take empties it.
std::string StoryLootIn(void* cont, int slot) {
    const int n = LootSlotCount(cont);
    for (int i = 0; i < n; ++i) {
        if (slot >= 0 && i != slot) continue;
        void* ls = LootSlotAt(cont, i);
        void* loot = ls ? GetObjectProp(ls, "Loot") : nullptr;
        void* ic = loot ? GetObjectProp(loot, "ItemClass") : nullptr;
        if (ic && wire::StoryLootClass(ObjectName(ic))) return ObjectName(ic);
    }
    return "";
}
void SendLoot(void* cont, int slot, const char* how, std::string story = std::string()) {
    if (!cont || !IsNetActive() || g_replaying) return;
    LootMsg m{};
    if (story.empty()) story = StoryLootIn(cont, slot);
    if (!story.empty()) wire::Put(m.story, story);
    // A body's loot goes by the body (its host path): the container objects are spawned per copy and their names differ
    // (Gulag Sinclair: Container89 on the host, Container359 on the guest).
    void* body = nullptr;
    auto lb = g_lootBody.find(cont);
    if (lb != g_lootBody.end() && ObjectInGObjects(lb->second)) body = lb->second;
    if (!body)
        for (void* a : FindObjectsOfClass("ShockAI", "", 400))
            if (GetObjectProp(a, "LootContainer") == cont) body = a;
    const std::string wpath = body ? RepWirePath(body) : ObjectPath(cont);
    if (!wire::Put(m.path, wpath)) {  // never a cut container path
        LogWireSkip("loot container path", wpath);
        return;
    }
    m.slot = slot;
    SendMsg(kMsgLoot, &m, sizeof(m), kToAll);
    std::string held;  // what this copy's slots hold (a hooked take runs before the items move)
    for (int i = 0, n = LootSlotCount(cont); i < n; ++i) {
        if (slot >= 0 && i != slot) continue;
        void* ls = LootSlotAt(cont, i);
        void* loot = ls ? GetObjectProp(ls, "Loot") : nullptr;
        if (loot) held += " " + ClassName(loot);
    }
    Log("loot: I took %s of %s (%s; held:%s%s%s) -> emptied for the others (picker only)", slot < 0 ? "everything" : ("slot " + std::to_string(slot)).c_str(),
        m.path, how, held.empty() ? " nothing" : held.c_str(), m.story[0] ? ", story item " : "", m.story);
}
bool OnCollectSlot(void* /*pc*/, void* /*func*/, void* parms) {
    LocalPlayer me = ReadLocalPlayer();
    SendLoot(CurrentContainer(me.pawn), parms ? *static_cast<int32_t*>(parms) : -1, "CollectContainerItemInSlot");
    return false;
}
bool OnCollectAll(void* /*pc*/, void* /*func*/, void* /*parms*/) {
    LocalPlayer me = ReadLocalPlayer();
    SendLoot(CurrentContainer(me.pawn), -1, "CollectAllContainerItems");
    return false;
}
// Polled as well (the Flash menu's take may not pass the script hook): while a container is open here, a slot whose
// Loot goes from an item to None was taken by this player.
void LootPollTick() {
    static DWORD last = 0;
    static void* cont = nullptr;
    static std::vector<void*> had;
    static std::vector<std::string> hadStory;
    static std::set<int> sent;
    if (GetTickCount() - last < 100) return;
    last = GetTickCount();
    LocalPlayer me = ReadLocalPlayer();
    void* c = CurrentContainer(me.pawn);
    if (c != cont) cont = c, had.clear(), sent.clear();
    if (!c || !ObjectInGObjects(c)) return;
    const int n = LootSlotCount(c);
    if (static_cast<int>(had.size()) != n) had.assign(n, nullptr), hadStory.assign(n, std::string());
    for (int i = 0; i < n; ++i) {
        void* ls = LootSlotAt(c, i);
        void* loot = ls ? GetObjectProp(ls, "Loot") : nullptr;
        if (had[i] && !loot && !sent.count(i)) sent.insert(i), SendLoot(c, i, "slot emptied while open", hadStory[i]);
        if (loot != had[i]) hadStory[i] = loot ? StoryLootIn(c, i) : std::string();
        had[i] = loot;
    }
}
void OnLootMsg(uint8_t from, const uint8_t* d, size_t n) {
    if (n < sizeof(LootMsg)) return Log("loot: short message from player %u (%u bytes)", from, static_cast<unsigned>(n));
    LootMsg m;
    memcpy(&m, d, sizeof(m));
    if (!wire::Terminated(m.path)) return;
    const std::string path = m.path, name = path.substr(path.find_last_of('.') + 1);
    void* cont = nullptr;
    for (void* o : FindObjectsOfClass("Container", name.c_str(), 64))
        if (ObjectPath(o) == path) cont = o;
    if (!cont) {  // a body's loot, named by the body's host path (SendLoot)
        void* body = IsHost() ? nullptr : RepFindByHostPath(path);
        if (!body)
            for (void* o : FindObjectsOfClass("ShockAI", name.c_str(), 64))
                if (ObjectPath(o) == path) body = o;
        if (body && IsHost() && from != 0) {  // only from beside it (its replicated place, 1200 uu)
            bool byBody = false;
            const FVector bl = ActorLocation(body);
            for (const PlayerState& r : RemotePlayers())
                if (r.id == from) {
                    const float dx = r.location.X - bl.X, dy = r.location.Y - bl.Y, dz = r.location.Z - bl.Z;
                    byBody = dx * dx + dy * dy + dz * dz < 1200.f * 1200.f;
                }
            if (!byBody) return Log("loot: player %u took the loot of %s: refused (that player is not near the body)", from, m.path);
        }
        if (body && !IsHost() && !GetObjectProp(body, "LootContainer")) BorrowTwinLoot(body);
        cont = body ? GetObjectProp(body, "LootContainer") : nullptr;
    }
    Log("loot: player %u took slot %d of %s: %s here", from, m.slot, m.path, cont ? "found" : "not found");
    if (!cont) return;
    const int count = LootSlotCount(cont);
    int cleared = 0;
    std::string had;
    // A key or quest item is a story item: every player gets it (GUL_GetKey2's key on Sinclair's body), and its own
    // MessageReceivedInventory runs the quest here. Once per body and item class, at most 32 a level.
    static std::string lvl;
    static int given = 0;
    static std::set<std::string> givenFor;
    if (lvl != LevelKey()) lvl = LevelKey(), given = 0, givenFor.clear();
    auto giveStory = [&](void* ic, int32_t k, bool ownLoot) {  // ownLoot: this copy's own rolled slot
        const std::string key = path + "|" + ObjectName(ic);
        if (!wire::StoryGiveAllowed(ObjectName(ic), ownLoot || ClassIsChildOf(ic, "Inventory"), givenFor.count(key) > 0, given))
            return Log("loot: player %u took the story item %s: not given here (given before, not an item, or over budget)", from, ObjectName(ic).c_str());
        if (k < 1 || k > 8) k = 1;
        LocalPlayer me = ReadLocalPlayer();
        uint8_t gp[12] = {};
        memcpy(gp, &k, 4);
        memcpy(gp + 4, &ic, 4);
        const bool ok = me.pawn && me.health > 0.f && FunctionParmsSize(me.pawn, L"GiveItemClass") == 8 &&
                        CallFunction(me.pawn, L"GiveItemClass", gp, 8);
        if (ok) ++given, givenFor.insert(key);
        Log("loot: player %u took the story item %s x%d: given here too -> %d", from, ObjectName(ic).c_str(), k, ok);
    };
    for (int i = 0; i < count; ++i) {
        if (m.slot >= 0 && i != m.slot) continue;
        void* ls = LootSlotAt(cont, i);
        if (!ls) continue;
        void* loot = GetObjectProp(ls, "Loot");
        if (loot) had += " " + ClassName(loot);
        void* ic = loot ? GetObjectProp(loot, "ItemClass") : nullptr;
        if (ic && wire::StoryLootClass(ObjectName(ic))) {
            const int so = CheckedPropOffset(loot, "StackSize", "IntProperty", 4);
            giveStory(ic, so >= 0 ? *reinterpret_cast<const int32_t*>(static_cast<const uint8_t*>(loot) + so) : 1, true);
        }
        const int off = FindPropertyOffset(ls, "Loot");
        if (off >= 0) *reinterpret_cast<void**>(static_cast<uint8_t*>(ls) + off) = nullptr, ++cleared;
    }
    // Not rolled here (no one opened it on this copy): the item the taker named (a key or quest item class only).
    m.story[sizeof(m.story) - 1] = 0;
    if (m.story[0] && wire::StoryLootClass(m.story) && !givenFor.count(path + "|" + m.story)) {
        void* ic = nullptr;
        for (void* c : FindObjectsOfClass("Class", m.story, 8))
            if (ObjectName(c) == m.story) ic = c;
        if (ic) giveStory(ic, 1, false);
        else Log("loot: player %u took the story item %s: no such class here", from, m.story);
    }
    const int roff = CheckedPropOffset(cont, "NumTimesRolled", "IntProperty", 4);
    if (roff >= 0 && *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(cont) + roff) < 1) *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(cont) + roff) = 1;
    SetBoolProp(cont, "EverInteracted", true);
    if (m.slot < 0) SetBoolProp(cont, "PlayerSearched", true);
    Log("loot: player %u took %s of %s -> %d of %d slots emptied here (had:%s)", from,
        m.slot < 0 ? "everything" : ("slot " + std::to_string(m.slot)).c_str(), m.path, cleared, count, had.empty() ? " nothing rolled" : had.c_str());
}
}  // namespace

// ---- Cyclone Trap (msg 109). A Cyclone Trap is a SpringBoardTrapMarker actor the caster's copy spawns where it aims;
// an AI that walks onto it is thrown up (SpringBoardTrapStimuliSet). It existed only on the caster's copy, so a guest's
// trap never touched the host's enemies (2026-12-25 coverage: guest Cyclone "no damage, not lifted" on every copy). The
// placing copy sends class, place and facing; every other copy spawns the same trap there:
//   - on the host it is the host player's (Instigator = its pawn): the host's enemies walk into it and the hit is
//     shared like any host hit;
//   - on a guest it is a look-alike with no owner: its hits on replicas are not sent (the host's copy is the authority),
//     and a guest's own trap is not sent as that guest's hit either (combat.cpp: IsTrapActor), or a replica thrown on
//     the guest and the host's real enemy thrown by the mirror would count twice.
#pragma pack(push, 1)
struct TrapMsg {
    char cls[64];
    FVector loc;
    FRotator rot;
};
#pragma pack(pop)
static bool g_spawningTrap = false;
struct PendingTrap { void* obj; std::string path; DWORD at; };
static std::vector<PendingTrap> g_trapPending;
static void OnTrapBegin(void* obj, void*) {
    if (g_spawningTrap || !IsNetActive() || !obj) return;
    LocalPlayer me = ReadLocalPlayer();
    if (!me.pawn) return;
    void* inst = GetObjectProp(obj, "Instigator");
    void* own = GetObjectProp(obj, "Owner");
    // The game spawns the marker with no Instigator or Owner (12-25 22:53). AI do not cast Cyclone Trap, and a mirrored one
    // is spawned under g_spawningTrap, so an unowned one here is this player's own cast.
    if ((inst || own) && inst != me.pawn && own != me.pawn) {
        Log("trap: %s placed here (Instigator %s, Owner %s): not mine, not sent", ObjectPath(obj).c_str(),
            inst ? ObjectName(inst).c_str() : "-", own ? ObjectName(own).c_str() : "-");
        return;
    }
    // Sent 0.6 s later, if it is still set: a trap cast straight onto an AI springs at once, and that hit already goes to the
    // host as this player's plasmid hit (a mirror there would throw the enemy a second time).
    g_trapPending.push_back({obj, ObjectPath(obj), GetTickCount()});
}
void TrapTick() {
    for (size_t i = 0; i < g_trapPending.size();) {
        auto& t = g_trapPending[i];
        if (GetTickCount() - t.at < 600) { ++i; continue; }
        void* obj = t.obj;
        if (!ActorLive(obj) || ObjectPath(obj) != t.path || GetBoolProp(obj, "bHidden") == 1) {
            Log("trap: %s sprang at once (a direct cast): its hit was sent, no mirror", t.path.c_str());
        } else {
            TrapMsg m{};
            if (!wire::Put(m.cls, ClassName(obj))) LogWireSkip("trap class", ClassName(obj));
            m.loc = ActorLocation(obj);
            if (const int ro = CheckedPropOffset(obj, "Rotation", "StructProperty", sizeof(FRotator)); ro >= 0)
                memcpy(&m.rot, static_cast<uint8_t*>(obj) + ro, sizeof(FRotator));
            if (m.cls[0]) SendMsg(kMsgTrap, &m, sizeof(m), kToAll);
            Log("trap: I placed %s (%s) at (%.0f, %.0f, %.0f) -> sent to the others", t.path.c_str(), m.cls, m.loc.X, m.loc.Y, m.loc.Z);
        }
        g_trapPending.erase(g_trapPending.begin() + static_cast<long>(i));
    }
}
static void OnTrapMsg(uint8_t from, const uint8_t* d, size_t n) {
    if (n < sizeof(TrapMsg)) return;
    TrapMsg m;
    memcpy(&m, d, sizeof(m));
    if (!wire::Terminated(m.cls)) return;
    if (!wire::SaneState(m.loc.X, m.loc.Y, m.loc.Z, 0, 0, 0)) return;
    if (!PeerInReach(from, m.loc, wire::kTrapReach, "trap", m.cls)) return;  // placed where that player could cast it
    {
        static std::map<uint8_t, std::pair<DWORD, int>> rate;  // at most 5 traps a second per player
        auto& r = rate[from];
        const DWORD now = GetTickCount();
        if (now - r.first >= 1000) r = {now, 0};
        if (++r.second > 5) return;
    }
    void* cls = FindLoadedClass(m.cls);
    if (cls && !ClassIsChildOf(cls, "SpringBoardTrapMarker")) {
        Log("trap: player %u sent class %s, not a trap: not spawned", from, m.cls);
        return;
    }
    LocalPlayer me = ReadLocalPlayer();
    if (!cls || !me.pawn) {
        Log("trap: player %u placed %s at (%.0f, %.0f, %.0f): %s here", from, m.cls, m.loc.X, m.loc.Y, m.loc.Z, cls ? "no pawn" : "class not loaded");
        return;
    }
    g_spawningTrap = true;
    void* t = SpawnActorOfClass(cls, m.loc, m.rot);
    g_spawningTrap = false;
    bool owned = false;
    if (t && IsHost()) {
        if (const int io = CheckedPropOffset(t, "Instigator", "ObjectProperty", 4); io >= 0)
            *reinterpret_cast<void**>(static_cast<uint8_t*>(t) + io) = me.pawn, owned = true;
    }
    Log("trap: player %u placed %s at (%.0f, %.0f, %.0f) -> mirrored here as %s (%s)", from, m.cls, m.loc.X, m.loc.Y, m.loc.Z,
        t ? ObjectName(t).c_str() : "spawn failed", !t ? "-" : owned ? "the host's, live" : "a look-alike; its hits are not sent");
}
bool IsTrapActor(void* a) { return a && IsA(a, "SpringBoardTrapMarker"); }


// Diagnostic for the open sister-gather bug (12-26 coop_22320: GatherResourceAction3.initAction, then
// AI_RunnableAction.pauseExclusiveAction on it 17 ms later; she then turns forever and never gathers). Every pause of a
// GatherResourceAction logs the state of each action under the same AI_CharacterResource (class, and its bool / byte /
// int / object / name properties whose names speak of state, priority, goals or pausing), at most once per 5 s, so a
// passing and a failing gather can be compared. Read-only.
std::string PropValue(void* o, const std::string& name, const std::string& type, unsigned off) {
    auto* b = static_cast<uint8_t*>(o);
    char buf[160];
    if (type == "ObjectProperty" || type == "ClassProperty") return ObjectPath(*reinterpret_cast<void**>(b + off));
    if (type == "FloatProperty") return snprintf(buf, sizeof(buf), "%g", *reinterpret_cast<float*>(b + off)), buf;
    if (type == "BoolProperty") return snprintf(buf, sizeof(buf), "%d", GetBoolProp(o, name.c_str())), buf;
    if (type == "IntProperty") return snprintf(buf, sizeof(buf), "%d", *reinterpret_cast<int*>(b + off)), buf;
    if (type == "ByteProperty") return snprintf(buf, sizeof(buf), "%u", b[off]), buf;
    if (type == "NameProperty") return NameEntryText(*reinterpret_cast<FNameValue*>(b + off));
    return "";
}
void LogActionState(void* o) {
    std::string out;
    for (const std::string& d : DescribeProperties(o, "")) {
        char full[96] = {}, type[48] = {};
        unsigned off = 0;
        if (sscanf_s(d.c_str(), "%95s %47s @%x", full, 96u, type, 48u, &off) != 3 || off < 0x28) continue;
        std::string name = full;
        if (const size_t dot = name.rfind('.'); dot != std::string::npos) name = name.substr(dot + 1);
        static const char* const keys[] = {"Pause", "Paus", "Running", "Active", "Priority", "Interrupt", "Started", "Done", "Finished",
                                           "Goal", "State", "Exclusive", "Turning", "Target", "Resource", "Booty", "Gather", "Escort"};
        bool want = false;
        for (const char* k : keys) want |= name.find(k) != std::string::npos;
        if (!want) continue;
        const std::string v = PropValue(o, name, type, off);
        if (v.empty() || v == "None" || v == "0" && type != std::string("BoolProperty")) continue;
        out += " " + name + "=" + v;
        if (out.size() > 900) break;
    }
    Log("gatherdiag:   %s (%s):%s", ObjectName(o).c_str(), ClassName(o).c_str(), out.c_str());
}
void OnActionPaused(void* obj, void*) {
    // test copies only (-coopap / -coopnofocus): the scan below walks every object
    static const bool test = wcsstr(GetCommandLineW(), L"-coopap") || wcsstr(GetCommandLineW(), L"-coopnofocus");
    if (!test || !obj || ObjectName(obj).find("GatherResource") == std::string::npos) return;
    static DWORD last = 0;
    if (GetTickCount() - last < 5000) return;
    last = GetTickCount();
    const std::string path = ObjectPath(obj);
    const size_t dot = path.rfind('.');
    const std::string outer = dot == std::string::npos ? path : path.substr(0, dot + 1);
    Log("gatherdiag: pauseExclusiveAction on %s; actions under %s:", path.c_str(), outer.c_str());
    int n = 0;
    for (void* a : FindObjectsOfClassFresh("Object", "", 400000)) {
        if (n >= 24) break;
        if (ObjectPath(a).compare(0, outer.size(), outer) != 0) continue;
        LogActionState(a), ++n;
    }
}
void StartWorldSync() {
    RegisterMsgHandler(kMsgTrap, &OnTrapMsg);
    RegisterEventHook("ShockGame.SpringBoardTrapMarker.PostBeginPlay", &OnTrapBegin, false);
    RegisterEventHook("VengeanceShared.AI_RunnableAction.pauseExclusiveAction", &OnActionPaused, true);
    RegisterMsgHandler(kMsgTk, &OnTkMsg);
    RegisterMsgHandler(kMsgHackDone, &OnHackDoneMsg);
    RegisterMsgHandler(kMsgAlarm, &OnAlarmMsg);
    RegisterMsgHandler(kMsgAlarmState, &OnAlarmStateMsg);
    RegisterMsgHandler(kMsgSister, &OnSisterMsg);
    RegisterEventHook("Engine.Pawn.UnPossessed", &SisterUnPossessed, true);
    RegisterMsgHandler(kMsgGift, &OnGiftMsg);
    RegisterMsgHandler(kMsgHacked, &OnStateMsg);
    RegisterMsgHandler(kMsgUsed, &OnUsed);
    RegisterMsgHandler(kMsgPickedUp, &OnPickedUp);
    RegisterMsgHandler(kMsgPickupHeld, &OnPickupHeld);
    RegisterMsgHandler(kMsgPickupUndo, &OnPickupUndo);
    RegisterMsgHandler(kMsgLoot, &OnLootMsg);
}

void UpdateWorld() {
    static void* fnUse = nullptr;
    if (!fnUse) {
        LocalPlayer me = ReadLocalPlayer();
        if (me.controller && EnsureScriptHook()) {
            fnUse = FindFunctionObject(me.controller, L"DispatchOnUsedEvents");
            HookScriptFunction(fnUse, &OnDispatchUse);
            Log("world: watching DispatchOnUsedEvents %p", fnUse);
            void* f1 = FindFunctionObject(me.controller, L"CollectContainerItemInSlot");
            void* f2 = FindFunctionObject(me.controller, L"CollectAllContainerItems");
            if (f1) HookScriptFunction(f1, &OnCollectSlot);
            if (f2) HookScriptFunction(f2, &OnCollectAll);
            Log("world: watching container loot %p %p (picker only)", f1, f2);
        }
    }
    if (EnsureScriptHook()) { PERF_SCOPE("world.hookstate"); HookStateFunctions(); }
    { PERF_SCOPE("world.tk"); TkTick(); }
    { PERF_SCOPE("world.trap"); TrapTick(); }
    { PERF_SCOPE("world.alarm"); AlarmTick(); }
    MemWatchTick();
    HackPressTick();
    { PERF_SCOPE("world.sister"); SisterTick(); }
    { PERF_SCOPE("world.loot"); LootPollTick(); }
    static DWORD last = 0;
    const DWORD now = GetTickCount();
    if (now - last < 100) return;
    // The pause onset is followed with no pickup waiting too: a pause from before the use (another box, a menu) is
    // not that pickup's box (round 21: the !ap use cheat ran during an earlier popup and read as "0 ms after the use").
    static DWORD pausedSince = 0;
    {
        LocalPlayer me = ReadLocalPlayer();
        void* li = me.pawn ? GetObjectProp(me.pawn, "Level") : nullptr;
        const bool p = li && GetObjectProp(li, "Pauser") != nullptr;
        if (!p) pausedSince = 0;
        else if (!pausedSince) pausedSince = now;
    }
    if (g_pickups.empty()) {
        last = now;
        return;
    }
    // A tonic pickup opens the "first GENE TONIC" training box, which pauses the game; the pickup actor goes only once the
    // player has read it and pressed Space (12-27 09:02, Ghetto), which can take longer than 4 s. The wait is counted in
    // unpaused time only: this tick does not run while the game is paused (a gap over 300 ms is held off the clock), and a
    // tick that sees the pause holds the clock too. A player reading the box still has the pickup removed for the others.
    const DWORD gap = now - last;
    last = now;
    bool paused = false;
    {
        LocalPlayer me = ReadLocalPlayer();
        void* li = me.pawn ? GetObjectProp(me.pawn, "Level") : nullptr;
        paused = li && GetObjectProp(li, "Pauser") != nullptr;
    }
    const DWORD hold = paused ? gap : (gap > 300 ? gap - 100 : 0);
    if (!paused) pausedSince = 0;
    else if (!pausedSince) pausedSince = now;
    const bool endTestPause = g_testPauseUntil && now >= g_testPauseUntil && (pausedSince || now >= g_testPauseUntil + 3000);
    for (auto it = g_pickups.begin(); it != g_pickups.end();) {
        if (hold && it->at < now) it->at = it->at + hold > now ? now : it->at + hold;
        // The game paused within 2 s of the use: that is the pickup's own box (first-pickup training, the tonic screen),
        // which the game shows only for a pickup it gave. The actor stays until the box is closed (round 21: 34 s), and in
        // that window another player could take the same item, so the others put it away now (restorable: msg 114). If
        // it is still here once the game runs again and the wait is over, they get it back (msg 115).
        const bool gone = Gone(it->obj, it->path);
        const wire::PickupStep step = wire::JudgeLocalPickup(it->sent, paused, pausedSince, it->used, gone,
                                                             now - it->at >= WaitMs(it->cls));
        if (step == wire::PickupStep::Wait) {
            ++it;
            continue;
        }
        WorldMsg m{};
        if (!PutObj(m, it->cls, it->path)) {  // never a cut pickup path: dropped from the list
            it = g_pickups.erase(it);
            continue;
        }
        if (step == wire::PickupStep::Provisional) {
            if (IsNetActive()) SendMsg(kMsgPickupHeld, &m, sizeof(m), kToAll);
            it->sent = true;
            Log("world: picked up %s (its box paused the game %u ms after the use) -> put away for others now", it->path.c_str(),
                pausedSince - it->used);
            ++it;
            continue;
        }
        if (step == wire::PickupStep::Final) {
            if (IsNetActive()) SendMsg(kMsgPickedUp, &m, sizeof(m), kToAll);
            Log("world: picked up %s -> removed for others", it->path.c_str());
        } else if (step == wire::PickupStep::Undo) {
            if (IsNetActive()) SendMsg(kMsgPickupUndo, &m, sizeof(m), kToAll);
            Log("world: pickup of %s did not happen after its box (still there after %u s) -> the others get it back", it->path.c_str(),
                WaitMs(it->cls) / 1000);
        } else {
            Log("world: pickup of %s did not happen (still there after %u s); others keep theirs", it->path.c_str(), WaitMs(it->cls) / 1000);
        }
        it = g_pickups.erase(it);
    }
    if (endTestPause) {  // after the judge above saw the pause (round 22: unpausing first hid it from the judge)  // !pickfail's pause is over: unpaused the way it was paused
        g_testPauseUntil = 0;
        LocalPlayer me = ReadLocalPlayer();
        void* li = me.pawn ? GetObjectProp(me.pawn, "Level") : nullptr;
        const int off = li ? CheckedPropOffset(li, "Pauser", "ObjectProperty", 4) : -1;
        if (off >= 0) *reinterpret_cast<void**>(static_cast<uint8_t*>(li) + off) = nullptr;
        Log("pickfail: TEST pause over -> %d", off >= 0);
    }
}
// !pickfail <pickup>: TEST of the restore path (msg 115). A use of the pickup is recorded as the use hook does, but the
// item is not taken; the game is paused at once for 2.5 s (Level.Pauser = my PlayerReplicationInfo, as a box's pause),
// so the judge sends msg 114 (the others put it away). Once the game runs again and the wait is over the item is still
// here: msg 115, and the others get it back.
void DebugPickupFail(const char* name) {
    char nm[96] = {};
    sscanf_s(name, "%95s", nm, 96u);
    auto v = FindObjectsOfClass("Pickup", nm, 1);
    LocalPlayer me = ReadLocalPlayer();
    if (v.empty() || !me.pawn || !me.controller) return Log("pickfail: no pickup '%s'", nm);
    void* li = GetObjectProp(me.pawn, "Level");
    void* pri = GetObjectProp(me.controller, "PlayerReplicationInfo");
    const int off = li ? CheckedPropOffset(li, "Pauser", "ObjectProperty", 4) : -1;
    if (off < 0 || !pri) return Log("pickfail: no Level.Pauser / PlayerReplicationInfo");
    // A pause from before the use is not the pickup's box (the judge then sends nothing): refused, retry when it runs.
    if (*reinterpret_cast<void**>(static_cast<uint8_t*>(li) + off)) return Log("pickfail: the game is paused already (a box up): not started");
    const DWORD now = GetTickCount();
    g_pickups.push_back({v[0], ClassName(v[0]), ObjectPath(v[0]), now, now});
    *reinterpret_cast<void**>(static_cast<uint8_t*>(li) + off) = pri;
    g_testPauseUntil = now + 2500;
    Log("pickfail: TEST use of %s recorded, not taken; game paused 2.5 s", ObjectPath(v[0]).c_str());
}
unsigned long VentReplayTick() { return g_ventReplayAt; }
bool MyPickupRecent(const std::string& item, unsigned ms) {
    auto it = g_myPickupUses.find(item);
    return it != g_myPickupUses.end() && GetTickCount() - it->second < ms;
}
bool MyGiftRecent(unsigned ms) { return g_myGiftAt && GetTickCount() - g_myGiftAt < ms; }
bool OtherPlayersGiftWindow() { return g_giftUntil && static_cast<int>(g_giftUntil - GetTickCount()) > 0; }
}  // namespace coop
