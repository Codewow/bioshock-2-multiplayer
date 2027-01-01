// Pure receive-side rules and small helpers (no game, no network): used by net.cpp, gamesync.cpp, log.cpp and
// parity.cpp, and checked offline by tests/coop_tests.cpp.
#pragma once
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace wire {
constexpr size_t kModHeader = 3;          // type, sender, recipient
constexpr size_t kMaxModPayload = 1000;
constexpr size_t kMaxPacket = kModHeader + kMaxModPayload;
constexpr size_t kMaxPlayers = 16;        // any mode (player_cap.h kMaxSessionPlayers); per-mode limits are lower
constexpr uint8_t kToHost = 0, kToAll = 255;
constexpr uint32_t kHandshakeMs = 10000;
constexpr uint32_t kPeerMsgsPerSec = 600, kPeerBytesPerSec = 256 * 1024;
constexpr uint32_t kMaxSaveBytes = 64u << 20;

bool PacketLenOk(size_t len);
// Module message types only the host sends (a client's copy is dropped).
bool HostOnlyType(uint8_t t);
// Module message types a client sends only to the host (never relayed).
bool ToHostOnlyType(uint8_t t);
// The to-host types the host also sends to all of its own (story script, trigger state, quest state): a client
// takes them from the host only.
bool HostSharesType(uint8_t t);
// Module message types any player sends to any player (the host relays them as addressed).
bool SharedType(uint8_t t);
// In one of the three lists. Every module message id the sources declare ("kMsg<Name> = N") is; any other id is
// dropped by host and clients. coop_tests scans src/ and fails on a declared id in no list, a listed id no source
// declares, or an id declared twice; RegisterMsgHandler logs a "net: BUG" line for a handled id in no list.
bool KnownType(uint8_t t);
// The recipient the host uses for a client's module message; returns false when it is dropped.
bool RouteClientMessage(uint8_t type, uint8_t& to);
// Client: a module message from the host connection with the sender id the host stamped into it.
bool ClientAcceptMsg(uint8_t type, uint8_t from);

enum class Hello { Accept, Repeat, BadProtocol, Full, BadPassword };
// limit: players the host's current mode allows (host included when hostIsPlayer); passwordOk: the Hello's join
// password tag matches the host's (or the host has none).
Hello JudgeHello(bool alreadyHandshaken, uint16_t proto, uint16_t ours, size_t clientsNow, uint8_t nextId,
                 size_t limit = kMaxPlayers, bool hostIsPlayer = true, bool passwordOk = true);
// Join password: the Hello carries this tag, never the text (0 = no password). It keeps strangers out of a listed
// game; it is not a strong secret.
uint64_t JoinPasswordTag(const std::string& password);
// The lowest free player id (1..254); 255 (kToAll) when none is free.
uint8_t NextFreeId(const std::vector<uint8_t>& used);
std::string CleanName(const char* raw, size_t n);

struct PeerBudget { uint32_t start = 0, msgs = 0, bytes = 0, dropped = 0, badWindows = 0; };
// Over this for kHardWindows one-second windows in a row: the host disconnects the peer.
constexpr uint32_t kHardMsgsPerSec = 2400, kHardBytesPerSec = 1024 * 1024, kHardWindows = 3;
enum class Budget { Ok, Drop, Kick };
// Counts one message against the peer's per-second budget (two compares and two adds).
Budget ChargeBudget(PeerBudget& b, uint32_t nowMs, size_t len, uint32_t* droppedLastWindow = nullptr);
// True when the message is dropped (ChargeBudget is not Ok).
bool OverBudget(PeerBudget& b, uint32_t nowMs, size_t len, uint32_t* droppedLastWindow = nullptr);

// A player state from the wire: positions and velocities finite and inside the world's range.
constexpr float kMaxWorldCoord = 1048576.f, kMaxSpeed = 65536.f;
bool SaneState(float x, float y, float z, float vx, float vy, float vz);
// A fixed char field from the wire as text: up to the first NUL or the field's end, CleanMapName rules.
std::string FieldText(const char* raw, size_t n);
// A level change URL from the wire: "Map[#Label][?TRAVEL][?quiet]" only (map and label: letters, digits, '-', '_';
// map <= 48), never None or an empty map. Other URL options are refused.
bool SaneTravelUrl(const std::string& url);
// A map name from the wire (state messages, travel): letters, digits, '-', '_' and '.' only, else "".
std::string CleanMapName(const std::string& s);

// A save a host may send: kMinSaveBytes .. kMaxSaveBytes (a real BS2 save is about 1 MB).
constexpr uint32_t kMinSaveBytes = 1024;
bool SaveSizeOk(uint32_t size);
// A received BS2 save (.bsb) starts with the slot name: one length byte (the UTF-16 characters that follow, its NUL
// included), then the name in UTF-16LE. The guest writes the save under its own fixed name (BSCoopSync), never the
// name inside it; that name is still bounded (1..62 characters, NUL-terminated, the length byte under 0x40) and
// sanitized in place (characters other than letters, digits, ' ', '_' and '-' become '_', so it can never form a
// path). Only this header is checked; the rest of the save is the game's own format.
enum class SaveCheck { Ok, BadSize, BadName };
constexpr size_t kMaxSlotNameChars = 62;
SaveCheck CheckReceivedSave(uint8_t* data, size_t size, int* sanitized = nullptr);

// Module messages the network thread queued for the game thread (net.cpp g_inMod). The host's per-peer budget bounds
// the rate; this bounds the memory when the game thread takes none for a long while (a stalled load). Far above what
// a long level load with every player connected queues.
constexpr size_t kMaxInboxMsgs = 65536;
constexpr size_t kMaxInboxBytes = 32u << 20;
inline bool InboxHasRoom(size_t queuedMsgs, size_t queuedBytes, size_t len) {
    return queuedMsgs < kMaxInboxMsgs && queuedBytes + len <= kMaxInboxBytes;
}
bool ChunkFits(uint32_t off, size_t len, size_t size);

// ---- PvP hits (host, before a hit reaches its victim) and co-op damage claims ----
// Module message 81 (combat.cpp BodyHitMsg): stimuli[64] attacker[160] delta hitLocation hitNormal impulse
// attenuation melee pvp head. combat.cpp static_asserts its struct against these offsets.
constexpr size_t kBodyHitBytes = 271, kBodyHitDelta = 224, kBodyHitVectors = 228, kBodyHitAtten = 264, kBodyHitMelee = 268,
                 kBodyHitPvp = 269;
struct BodyHitWire {
    float delta = 0.f, attenuation = 1.f;
    bool finite = true;  // every float in the message is finite
    bool melee = false, pvp = false;
};
bool ParseBodyHit(const uint8_t* payload, size_t len, BodyHitWire& out);
constexpr float kMaxPvpHit = 2000.f;      // health one hit may take (players have a few hundred at most)
constexpr float kMeleeReach = 700.f;      // attacker to victim (uu), with lag and lunges
constexpr float kMaxHitRange = 25000.f;   // any hit (uu)
constexpr uint32_t kDeadGraceMs = 5000;   // projectiles still landing after the shooter died
constexpr uint32_t kMaxHitsPerSec = 40;   // one attacker on one victim (pellets, burn and shock ticks)
constexpr uint32_t kMaxBigHitsPerSec = 4; // hits over kBigHit
constexpr float kBigHit = 150.f;
constexpr uint32_t kKillCreditMs = 10000; // a reported PvP kill counts when the killer hit the victim this recently
struct HitFacts {
    BodyHitWire hit;
    bool positionsKnown = false;  // the host has a recent state for both players
    bool sameMap = true;
    float distance = 0.f;
    uint32_t attackerDeadMs = 0;  // how long the attacker has been dead (0 = alive)
};
// nullptr = plausible, else why not.
const char* CheckPvpHit(const HitFacts& f);
struct HitRate { uint32_t windowStart = 0, hits = 0, bigHits = 0; };
bool ChargeHitRate(HitRate& r, uint32_t nowMs, float delta);  // false = over the cap
// Co-op damage on an enemy (message 80): only impossible numbers go (co-op trust is accepted).
constexpr float kMaxCoopDelta = 20000.f;    // health one message may take (bosses have a few thousand)
constexpr float kCoopClaimRange = 30000.f;  // claimant to the enemy (uu)
bool PlausibleCoopDamage(float delta, float healthAfter, float crit, float atten);
bool FiniteVec(const float* v, int n);
// The most health one co-op damage message may take from an enemy, by the stimuli's weapon or plasmid family. The
// game's own numbers seen in play (2,100 logs, upgraded weapons, Big Daddies and Big Sisters) were at most: machine
// gun 110, rivets 150, shotgun 170, spears 200, explosives 360, drill 40, fire 535, thrown objects 120. Each cap is
// a few times that; an unknown family takes the largest.
enum class HitFamily : uint8_t { Bullet, Rivet, Shotgun, Spear, Explosive, Drill, Melee, Elemental, Thrown, Unknown };
HitFamily ClassifyHit(const std::string& stimId, bool melee);
float CoopHitCap(const std::string& stimId, bool melee);
constexpr float kMaxCoopHitCap = 1500.f;
// Co-op: an enemy's hit on a player's body that another player's copy measured (message 81, not PvP), health-only form.
constexpr float kMaxEnemyBodyHit = 500.f;
// A melee or drill hit: the claimant within this of the enemy (uu; big enemies, lunges, drill dash and lag).
constexpr float kCoopMeleeReach = 1500.f;
// The enemy's health after a guest's hit on the authoritative copy: health - delta (the shooter's own damage number),
// never more than `cap` below `health`. A shooter's health after of 0 or less is a lethal claim (its replica's death
// is held for the host): the result is then at most that. Any other health after is not used (a replica's own number
// once differed from the host's: a replica with its class's default MaxHealth clamped a Bouncer's 2200 to 400).
// A lethal claim on an enemy with more than `cap` health takes `cap` and leaves it alive.
float CoopHitResult(float health, float delta, float healthAfter, float cap);
// Guest replicas (rep.cpp) mirror the host's health and max health. The max a replica keeps: the host's (from the
// snapshots), never below the health it is given (the game's TakeDamage clamps Health to MaxHealth). No host number
// yet (0): the replica's own max, raised to its health if lower.
float ReplicaMaxHealth(float hostMax, float health, float localMax);
// A guest's own hit on a host enemy's replica. The replica's death is held for the host (bDoNotDieButTakeDamage keeps
// a lethal hit at kHeldDeathFloor): the host's copy decides, and the replica dies when the host's does. `dealt` = the
// game's own damage number for the hit (ShockAI.OnDamaged's TotalDamageDealt; 0 if none was seen).
constexpr float kHeldDeathFloor = 1.f;
struct ReplicaHit {
    float delta;        // the damage the message carries
    float healthAfter;  // 0 for a lethal hit (the claim), else the replica's health after it
    bool lethal;
};
ReplicaHit GuestReplicaHit(float before, float after, bool held, float dealt);
// Uncapped hits from other players (CoopHitCap, the damage budget, the match table caps): only when this copy's own
// coop.ini says so ([Testing] UncappedPeerHits=1) and this copy runs as a background test copy itself (-coopap /
// -coopnofocus). Nothing another player sends changes it. The release coop.ini has it off.
bool PeerHitsUncapped(bool iniAllows, bool ownTestFlag);
// A plasmid hit whose stimuli runs the enemy's own TakeDamage for real on the authoritative copy (so its effect
// starts there: shock, fire, ice, swarm, cyclone, hypnosis, hack darts). Any other stimuli is replayed like a weapon
// hit (no damage from the game's code, the health set from the message).
bool PlasmidEffectStimuli(const std::string& stimId);
// Health taken from enemies by one peer's damage messages: at most kCoopDamagePerSec a second (all enemies; a grenade
// on a crowd, an upgraded launcher volley and a burning room stay well under it).
constexpr float kCoopDamagePerSec = 12000.f;
struct DamageBudget {
    uint32_t windowStart[256] = {};
    float taken[256] = {};
    // The part of `amount` this peer may still take in the current second (0 when spent); charges it.
    float Charge(uint8_t peer, uint32_t nowMs, float amount);
};
// The match modes' damage table (modes.cpp ModesDamage): one hit's body and head numbers for a stimuli, before the
// tonics. `measured` = the game's number (an unknown stimuli takes it, capped at 60; 20 when there is none).
void ModeTableHit(const std::string& stimId, bool melee, float measured, float& body, float& head);
// The most a match-mode hit with this stimuli may take (the table's head number with the attacker's damage tonics:
// Headshot Damage Bonus x1.25, Sharpened Drill x1.4).
float ModeHitCap(const std::string& stimId, bool melee);
// A plain distance check: (dx, dy, dz) within `reach`; NaN or infinite offsets are refused.
bool WithinReach(float dx, float dy, float dz, float reach);
// Reach of a peer's reported world action from its replicated place (uu, lag to spare): a use (buttons, levers,
// machines, a bot), a pickup it took or holds (Telekinesis pulls items from afar), a hack or hack result (the Hack Tool's
// darts fly far), a trap it placed and a Telekinesis move.
constexpr float kUseReach = 4000.f, kPickupReach = 6000.f, kHackReach = 8000.f, kTrapReach = 8000.f, kTkReach = 12000.f;
// At most `max` events per peer in a window of `windowMs` (uses, hacks, pickups).
class RateGate {
public:
    RateGate(int max, uint32_t windowMs) : max_(max), windowMs_(windowMs) {}
    bool Allow(uint8_t peer, uint32_t nowMs);
private:
    int max_;
    uint32_t windowMs_;
    std::map<uint8_t, std::pair<uint32_t, int>> w_;  // window start, events in it
};
// A PvP kill credit: the killer's last passed hit on the victim (0 = none) counts once, within kKillCreditMs; once
// counted it is spent, so a second death needs a new hit.
bool TakeKillCredit(std::map<uint16_t, uint32_t>& hitAt, uint16_t key, uint32_t nowMs, uint32_t withinMs);
// Another player's hit on an enemy of the authoritative copy (the host) honours the flags the game's own TakeDamage
// and scripts use: bIsVulnerable 0 (SetAIVulnerability false, on the pawn or its controller), bDoNotTakeAnyDamage,
// controller god mode refuse the hit; bDoNotDieButTakeDamage keeps a lethal hit at 1 health. -1 = no such property.
struct EnemyDamageFlags {
    int pawnVulnerable = -1, controllerVulnerable = -1, doNotTakeAnyDamage = -1, doNotDie = -1, godMode = -1;
};
enum class HitGate { Apply, Refuse, NoKill };
HitGate GateRemoteEnemyHit(const EnemyDamageFlags& f);
// The health a gated hit leaves (`target` = the shooter's result): NoKill keeps at least 1, Refuse keeps `health`.
float GatedHealth(HitGate g, float health, float target);

// Rejected claims are logged once per peer every few seconds with a count, never per message.
struct RejectLog {
    uint32_t lastMs[256] = {};
    uint32_t count[256] = {};
    // True when this rejection should be logged now; `pending` = rejections since the last logged one (incl. this).
    bool Note(uint8_t peer, uint32_t nowMs, uint32_t& pending, uint32_t everyMs = 5000);
};
// Names a peer sent that were looked up and not found: the next lookup of the same name within kMissTtlMs is
// skipped (a miss scans every object). Bounded: past kMissCap names the cache is emptied.
constexpr uint32_t kMissTtlMs = 5000;
constexpr size_t kMissCap = 512;
struct MissCache {
    uint32_t ttlMs = kMissTtlMs;
    std::vector<std::pair<std::string, uint32_t>> v;
    bool Recent(const std::string& name, uint32_t nowMs) const;
    void Add(const std::string& name, uint32_t nowMs);
};

// A world object a peer names by class and path (world.cpp FindWorldObject). The class must be a plain class name
// (letters, digits, '_', <= 63) and not an engine base class: a base class spans most of the level's objects, and the
// senders always name the object's own class.
bool WorldClassOk(const std::string& cls);
// World object lookups by a peer that find nothing (each one searches that class's objects): a budget per peer.
// net.cpp sets g_lookupPeer while a message handler runs (0xFF = none, 0 = the host, which is not budgeted); over the
// budget, that peer's further lookups in the same second return nothing without a search.
extern uint8_t g_lookupPeer;
constexpr uint32_t kLookupMissesPerSec = 400;  // a level change burst is < 100
struct MissBudget {
    uint32_t windowStart[256] = {};
    uint32_t misses[256] = {};
    bool Over(uint8_t peer, uint32_t nowMs) const;  // this peer's lookups are skipped now
    void Charge(uint8_t peer, uint32_t nowMs);      // a lookup for this peer found nothing
};
MissBudget& LookupMissBudget();

// A plasmid or tonic name from the wire (story grants, own-gain notes): letters, digits and '_' only, <= 64
// bytes, ending in "Plasmid" or "_Tonic".
bool GeneNameOk(const std::string& s);

// Control characters (CR/LF included, tab kept) become spaces, in place.
void StripControlChars(char* s);

// A player's own items, saved per host (coop_saves\own_<host>_<player>.txt).
struct OwnSave {
    int adam = -1, credits = -1;
    int slots[4] = {};
    std::vector<std::string> available;
    std::vector<std::pair<std::string, int>> equipped;
};
std::string FormatOwnSave(const OwnSave& o);
OwnSave ParseOwnSave(const std::string& text);
std::string SafeFilePart(std::string v);
// The host an own-items file belongs to: "steam-<SteamID>" (Steam transport with a host SteamID), else
// "<address>-<port>" as joined; "" when neither is known. Never the host's display name, which any host can choose.
std::string OwnSaveHostKey(bool steam, uint64_t steamHost, const std::string& address, int port);
// A fresh joiner keeps the story kit: true for what is the player's own, not the story's (tonics, research, gains
// that were someone's own pickup or buy).
bool IsOwnNotStory(const std::string& name, const std::set<std::string>& othersOwn, const std::set<std::string>& mine);
// A local pickup waiting to be confirmed (world.cpp). Provisional: the game paused within 2 s of the use (the
// pickup's own box), so the others hide it now, restorable. Final: the actor is gone, the others remove it. Undo: it
// was announced provisionally but is still here once the game runs again and the wait is over (the pick failed): the
// others show it again. BS2 pickups are taken whole or refused (no partial stacks), so there is no count to send.
enum class PickupStep { Wait, Provisional, Final, Undo, Refused };
PickupStep JudgeLocalPickup(bool provisionalSent, bool paused, uint32_t pausedSince, uint32_t used, bool gone, bool waitOver);
// A player body's Little Sister rider (puppets.cpp) was lost sinceSpawnMs after its spawn: the streak of quick
// losses (within 2 s of the spawn) is updated and the wait before the next spawn returned. A rider that lived is
// spawned again at once; quick losses wait 5 s, and 30 s from the third in a row (RedLight 12-28: a rider freed in
// the tick after each spawn was re-made 1334 times in 53 s, each with a 25 ms sanitize pass).
uint32_t RiderRespawnHoldMs(uint32_t sinceSpawnMs, int& quickLosses);

// ---- Mode capabilities (the Hello's feature set; the protocol stays 4) ----
// BS1 0.1.4's bits (BioShockCoop wire_policy.h ModeCap). A client lists the game modes it can play beyond co-op /
// FFA / TDM / Horde (which every protocol-4 client has). An older client sends no caps (0). The host refuses a join
// while its current mode needs a cap the joiner lacks, and refuses to start such a mode while a connected client
// lacks it. Unknown bits are ignored (masked).
enum ModeCap : uint32_t {
    kCapHackHold = 1u << 0,
    kCapEscort = 1u << 1,  // escort and tug of war
    kCapJuggernaut = 1u << 2,
    kCapInfection = 1u << 3,
};
constexpr uint32_t kKnownCaps = kCapHackHold | kCapEscort | kCapJuggernaut | kCapInfection;
// The caps this build's Hello lists: none of the newer modes in a classic-modes-only build (modewire.h ModeOffered).
constexpr uint32_t OwnCaps(bool classicOnly) { return classicOnly ? 0u : kKnownCaps; }
// Caps carried by a Hello packet of `len` bytes (`capsOffset` = where the field starts; shorter = an older client).
uint32_t HelloCaps(const uint8_t* data, size_t len, size_t capsOffset);
// True if a peer with `have` may play a mode that needs `need`.
inline bool CapsSatisfy(uint32_t have, uint32_t need) { return (need & ~(have & kKnownCaps)) == 0; }
// Reject reason 3 (the host's mode needs a newer mod): the text the client shows for the missing caps.
std::string MissingCapsText(uint32_t missing);
// A relayed trigger enter (a guest's run-once trigger-enter script, triggers.cpp): the player at offset (dx, dy, dz)
// from the trigger is in a radius trigger's cylinder (radius, half height) with `slack` uu to spare. A volume (no
// cylinder: radius 0) only by distance <= slack.
bool WithinTrigger(float dx, float dy, float dz, float radius, float halfHeight, float slack);
// A container item every player gets (a key or quest item found on a body or in a container), by its item class name.
bool StoryLootClass(const std::string& itemClass);
// A story item named by another player's loot take may be given here: a key or quest item class, an item (Inventory)
// class, not given before for that body, and at most 32 a level.
bool StoryGiveAllowed(const std::string& cls, bool itemClass, bool givenBefore, int givenThisLevel);
// A player's break of a labeled level destructible (combat.cpp message 125) or a reaction script its use or break
// started (triggers.cpp): the player at offset (dx, dy, dz) from the actor is within kBreakReach (a thrown grenade, a
// rifle shot across a room). NaN or infinite offsets are refused.
constexpr float kBreakReach = 8000.f;
bool BreakReachOk(float dx, float dy, float dz);
// A guest's ask for an unclaimed Little Sister (world.cpp message 106, kind 2): the asker's replicated place at offset
// (dx, dy, dz) from her is within kSisterAskReach (her ADOPT / HARVEST prompt range, with lag to spare). NaN or
// infinite offsets are refused.
constexpr float kSisterAskReach = 600.f;
bool SisterAskReachOk(float dx, float dy, float dz);
// Host: a sister owner's status place for her (world.cpp message 106, kind 1). The place is within kSisterOwnerReach
// of the owner's replicated place (she trails the owner, rides on its back or is set down by it), and a step of more
// than kSisterStepMax from her last accepted place is taken only when the owner moved about as far since then (a level
// start, a respawn). NaN or infinite places are refused.
constexpr float kSisterOwnerReach = 600.f;
constexpr float kSisterStepMax = 1000.f;
struct SisterTrack {
    bool have = false;
    float her[3] = {}, owner[3] = {};  // at the last accepted status
};
bool SisterPlaceOk(const float her[3], const float owner[3], const SisterTrack& last);
// Host: a peer's sister asks. At most kAsksPerWindow asks per kWindowMs (a guest asks each sister near it every 3 s at
// most), and at most kClaimsPerLevel sisters granted to one peer a level. Reset at each level.
class SisterAskGate {
public:
    static constexpr int kAsksPerWindow = 6;
    static constexpr uint32_t kWindowMs = 3000;
    static constexpr int kClaimsPerLevel = 16;
    bool AllowAsk(uint8_t peer, uint32_t nowMs);
    bool AllowClaim(uint8_t peer) { return ++claims_[peer] <= kClaimsPerLevel; }
    void Reset() { asks_.clear(), claims_.clear(); }
private:
    std::map<uint8_t, std::pair<uint32_t, int>> asks_;  // window start, asks in it
    std::map<uint8_t, int> claims_;
};
// Host: each destructible (by path) is broken once per level, whoever claims it; at most kMaxPerLevel paths.
class OnceGate {
public:
    static constexpr size_t kMaxPerLevel = 512;
    bool First(const std::string& key) { return seen_.size() < kMaxPerLevel && seen_.insert(key).second; }
    bool Seen(const std::string& key) const { return seen_.count(key) != 0; }
    void Reset() { seen_.clear(); }
private:
    std::set<std::string> seen_;
};
// At most `max` per peer between Reset()s (one level), the host's budget for a peer's relayed trigger enters.
class EnterBudget {
public:
    explicit EnterBudget(int max) : max_(max) {}
    bool Allow(uint8_t peer) { return ++used_[peer] <= max_; }
    void Reset() { used_.clear(); }
private:
    int max_;
    std::map<uint8_t, int> used_;
};
// A keypad story script's key "<path>#<code>#<door label>" (triggers.cpp): the script path; code (digits, at most 16)
// and door (a name: letters, digits, _; at most 64) are both "" unless both are well-formed.
std::string SplitKeypadKey(const std::string& key, std::string& code, std::string& door);
// Host: which of a peer's keypad script runs are mirrored. The right code's outcome (doors, waves, timers) runs once per
// level per script, whoever enters it and with whatever door label; wrong codes are per peer: at most kWrongPerPeer a
// level, kWrongGapMs apart. Reset at each level.
class KeypadRunGate {
public:
    static constexpr int kWrongPerPeer = 6;
    static constexpr uint32_t kWrongGapMs = 2000;
    static constexpr size_t kMaxScripts = 512;
    bool Allow(uint8_t peer, const std::string& script, bool correct, uint32_t nowMs);
    void Reset() { ok_.clear(), wrong_.clear(); }
private:
    std::set<std::string> ok_;
    std::map<uint8_t, std::pair<int, uint32_t>> wrong_;  // count, last ms
};
// Guest (rep.cpp): host enemy announces that arrive while this copy's level is loading (map gate closed: the frames of
// an "open", a round restart's reopen of the same map, a co-op travel). A replica made then was spawned into a world
// that was not ready and stayed dead or frozen for the round (Ghetto tug 12-31). The latest announce per id is kept
// and applied once the level is ready; older than kTtlMs or past kMaxIds ids: dropped (the guest asks again).
class HeldById {
public:
    static constexpr size_t kMaxIds = 512;
    static constexpr uint32_t kTtlMs = 30000;
    void Hold(uint16_t id, const uint8_t* data, size_t len, uint32_t nowMs);
    // The kept messages still fresh at nowMs, oldest first; empties the store.
    std::vector<std::vector<uint8_t>> Take(uint32_t nowMs);
    size_t Size() const { return held_.size(); }
    void Clear() { held_.clear(); }
private:
    std::map<uint16_t, std::pair<uint32_t, std::vector<uint8_t>>> held_;  // id -> (ms, bytes)
};
// Guest (rep.cpp): a replica the host still has, whose actor here is gone (freed, deleted, or left in a world that was
// replaced by a reload of the same map). Not dead on the host: made again (dropped and asked for again), at most
// kMaxRemakes times per id and level, kRemakeGapMs apart. A replica dead on the host (killed) is left to its death.
// After the last remake it waits (kReplicaGiveUp) and, kReplicaRetryMs after that remake, gets a fresh round
// (kReplicaRetry: the count starts again). Before, a given-up replica was marked dead for the round (TDM 12-31 09:08:
// a bot destroyed here 5 times in 10 s stayed missing on that guest until the round ended).
enum ReplicaLife : uint8_t { kReplicaKeep = 0, kReplicaRemake = 1, kReplicaGiveUp = 2, kReplicaRetry = 3 };
constexpr int kMaxReplicaRemakes = 5;
constexpr uint32_t kReplicaRemakeGapMs = 2000;
constexpr uint32_t kReplicaRetryMs = 30000;
ReplicaLife ReplicaLifeStep(bool actorLiveHere, bool inThisLevel, bool killed, int remakes, uint32_t msSinceLastRemake);
// Guest: what a host-driven replica's own physics may do between the host's placements. The game's pawn code puts
// spawned replicas back to walking or falling after the announce's PHYS_None (seen: physics 2 and 4 on frozen replicas, a
// Scout falling at -400 uu/s), and as each placement reset only the place, a falling one's speed grew until it went
// through the floor and the zone's KillZ destroyed it (TDM 12-31: bots moved closer onto a ledge). A falling frozen one
// goes back to PHYS_None (its place is the host's); a falling awake one (its AI runs) keeps its physics, the speed
// cleared. Walking is left as it was (the co-op campaign was checked so).
enum ReplicaPhysicsFix : uint8_t { kReplicaPhysOk = 0, kReplicaPhysNone = 1, kReplicaPhysStopFall = 2 };
constexpr uint8_t kPhysNone = 0, kPhysFalling = 4;  // this game's EPhysics values seen on pawns (walking is 2)
ReplicaPhysicsFix ReplicaPhysicsStep(bool awake, uint8_t physics);
// Guest: an announce of a host path that a replica under another id holds (the host re-ided its enemies: its level
// instance was reset by a save load this copy did not follow). The replica takes the new id, keeping its actor, if
// that actor is live, not dead on the host, and of the announced class; else the announce makes its own replica.
bool ReplicaTakesNewId(bool oldActorLive, bool oldKilled, bool sameClass);
// Guest: an id in the host's roster that this copy has no replica of is asked for (WhoIs) at most kMaxRosterAsks times
// per level (one roster apart, 2 s): an announce this copy cannot use (another map's, a class not loaded) is not asked
// for for ever.
constexpr int kMaxRosterAsks = 3;
bool RosterAskStep(bool haveReplica, int asksSoFar);
// Removing an AI pawn (modes.cpp RemoveActor / the level-AI sweep): never inside a game event or a mod callback (its
// own tick, TakeDamage, a commander callback: the removal waits for the next frame's start), and a level AI (not the
// mod's own spawn, may be mid-reaction) only once it is quiet: physics at most kAiQuietPhysicsMax (none, or walking: 2 in
// this game, the player walks at 2 and Pawn script makes 2 -> 4 falling; not falling, knocked back or ragdoll) and no
// health change for kAiQuietMs, or after kAiRemoveMaxWaitMs anyway. Host crash 12-31 08:11
// (Ghetto escort): a level Brute put away 280 ms after a plasmid knockback hit, then ShockAI.DestroyCommander faulted.
enum AiRemoveStep : uint8_t { kAiRemoveWait = 0, kAiRemoveNow = 1 };
constexpr uint32_t kAiQuietMs = 1000;
constexpr uint8_t kAiQuietPhysicsMax = 2;
constexpr uint32_t kAiRemoveMaxWaitMs = 5000;
AiRemoveStep AiRemovalStep(bool inGameEvent, bool levelAi, uint8_t physics, uint32_t msSinceHealthChange, uint32_t msQueued);
}  // namespace wire
