#include "wire_policy.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace wire {
bool PacketLenOk(size_t len) { return len >= 1 && len <= kMaxPacket; }

bool HostOnlyType(uint8_t t) {
    switch (t) {
        case 65: case 66: case 68:                                    // save begin / chunk, travel
        case 82:                                                      // PvP on/off
        case 90: case 91: case 92: case 94:                           // replication announce, snapshot, roster, fire
        case 112:                                                     // alarm state
        case 120:                                                     // parity snapshot
        case 130: case 131: case 133: case 134: case 135: case 136:  // round, table, feed, award, revive, bot paths
        case 137:                                                     // Horde last-enemy markers
        case 138: case 139: case 140:                                 // Hack and Hold, escort, roles (modewire.h)
            return true;
    }
    return false;
}
bool ToHostOnlyType(uint8_t t) {
    switch (t) {
        case 64: case 67: case 69:  // sync request, save done, travel request
        case 93: case 95:           // who-is, script spawn report
        case 99:                    // story script (the host shares it on)
        case 125:                   // destructible broken (the host breaks it and shares it on)
        case 105:                   // alarm raised
        case 111: case 121:         // trigger state, quest state
        case 132:                   // death report
        case 141: case 142:         // juggernaut damage report, Hack and Hold claim (modewire.h)
            return true;
    }
    return false;
}
bool SharedType(uint8_t t) {
    switch (t) {
        case 80: case 81: case 83:                    // damage, body hit, kill (combat.cpp)
        case 100: case 101: case 102: case 103: case 104:  // used, picked up, hacked, telekinesis, hack done (world.cpp)
        case 106: case 107: case 108: case 109:       // sister, gift, loot, trap
        case 110:                                     // trigger (triggers.cpp)
        case 114: case 115:                           // pickup held / undo
        case 122: case 123: case 124:                 // ice melt, story grant, own gain (parity.cpp)
            return true;
    }
    return false;
}
bool KnownType(uint8_t t) { return HostOnlyType(t) || ToHostOnlyType(t) || SharedType(t); }
bool RouteClientMessage(uint8_t type, uint8_t& to) {
    if (HostOnlyType(type) || !KnownType(type)) return false;
    if (ToHostOnlyType(type)) to = kToHost;
    return true;
}

bool HostSharesType(uint8_t t) {
    switch (t) {
        case 99:            // story script: a guest reports one; the host runs it and shares it on
        case 125:           // destructible broken: likewise
        case 111: case 121:  // trigger state, quest state: a guest reports its own; the host sends its own to all
            return true;
    }
    return false;
}
bool ClientAcceptMsg(uint8_t type, uint8_t from) {
    if (!KnownType(type)) return false;
    // Live 12-30 (Prelude-2): the host's quest state never ran on a guest (no "quests: host started"), so a guest
    // that loaded before the first quest never got it. These to-host types are also the host's own broadcast.
    if (HostSharesType(type)) return from == kToHost;
    if (ToHostOnlyType(type)) return false;
    if (HostOnlyType(type)) return from == kToHost;
    return from != kToAll;
}

Hello JudgeHello(bool alreadyHandshaken, uint16_t proto, uint16_t ours, size_t clientsNow, uint8_t nextId, size_t limit,
                 bool hostIsPlayer, bool passwordOk) {
    if (alreadyHandshaken) return Hello::Repeat;
    if (proto != ours) return Hello::BadProtocol;
    if (limit > kMaxPlayers) limit = kMaxPlayers;
    const size_t players = clientsNow + (hostIsPlayer ? 1 : 0);
    if (players >= kMaxPlayers || players >= limit || nextId == kToAll || nextId == kToHost)
        return Hello::Full;
    if (!passwordOk) return Hello::BadPassword;
    return Hello::Accept;
}
uint64_t JoinPasswordTag(const std::string& password) {
    if (password.empty()) return 0;
    uint64_t h = 1469598103934665603ull;  // FNV-1a over a salted string
    const std::string s = "BS2MP-join-v1:" + password;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h ? h : 1;
}
uint8_t NextFreeId(const std::vector<uint8_t>& used) {
    for (unsigned id = 1; id < 255; ++id) {
        bool taken = false;
        for (uint8_t u : used) taken |= u == id;
        if (!taken) return static_cast<uint8_t>(id);
    }
    return kToAll;
}
std::string CleanName(const char* raw, size_t n) {
    std::string s;
    for (size_t i = 0; i < n && raw[i]; ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        s += (c >= 0x20 && c < 0x7f && c != '%' && c != '<' && c != '>' && c != '&') ? static_cast<char>(c) : '_';
    }
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s.empty() ? "player" : s;
}

Budget ChargeBudget(PeerBudget& b, uint32_t nowMs, size_t len, uint32_t* droppedLastWindow) {
    if (droppedLastWindow) *droppedLastWindow = 0;
    if (nowMs - b.start >= 1000) {
        if (droppedLastWindow) *droppedLastWindow = b.dropped;
        const bool hard = b.msgs > kHardMsgsPerSec || b.bytes > kHardBytesPerSec;
        const uint32_t bad = hard ? b.badWindows + 1 : 0;
        b = PeerBudget{};
        b.start = nowMs;
        b.badWindows = bad;
    }
    ++b.msgs;
    b.bytes += static_cast<uint32_t>(len > 0xFFFFFFu ? 0xFFFFFFu : len);
    if (b.badWindows >= kHardWindows) return Budget::Kick;
    if (b.msgs <= kPeerMsgsPerSec && b.bytes <= kPeerBytesPerSec) return Budget::Ok;
    ++b.dropped;
    return Budget::Drop;
}
bool OverBudget(PeerBudget& b, uint32_t nowMs, size_t len, uint32_t* droppedLastWindow) {
    return ChargeBudget(b, nowMs, len, droppedLastWindow) != Budget::Ok;
}

bool SaneState(float x, float y, float z, float vx, float vy, float vz) {
    for (float p : {x, y, z})
        if (!std::isfinite(p) || std::fabs(p) > kMaxWorldCoord) return false;
    for (float v : {vx, vy, vz})
        if (!std::isfinite(v) || std::fabs(v) > kMaxSpeed) return false;
    return true;
}
namespace {
bool IdentChar(char c) { return isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_'; }
std::string LowerAscii(std::string s) {
    for (auto& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}
}  // namespace
bool SaneTravelUrl(const std::string& url) {
    if (url.empty() || url.size() > 200) return false;
    size_t i = 0;
    while (i < url.size() && IdentChar(url[i])) ++i;
    if (i == 0 || i > 48 || LowerAscii(url.substr(0, i)) == "none") return false;
    if (i < url.size() && url[i] == '#') {
        const size_t s = ++i;
        while (i < url.size() && IdentChar(url[i])) ++i;
        if (i == s) return false;
    }
    while (i < url.size()) {
        if (url[i] != '?') return false;
        const size_t s = ++i;
        while (i < url.size() && IdentChar(url[i])) ++i;
        const std::string opt = LowerAscii(url.substr(s, i - s));
        if (opt != "travel" && opt != "quiet") return false;
    }
    return true;
}
std::string CleanMapName(const std::string& s) {
    for (char c : s)
        if (!isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_' && c != '.') return "";
    return s;
}
std::string FieldText(const char* raw, size_t n) {
    size_t len = 0;
    while (len < n && raw[len]) ++len;
    return CleanMapName(std::string(raw, len));
}

bool FiniteVec(const float* v, int n) {
    for (int i = 0; i < n; ++i)
        if (!std::isfinite(v[i])) return false;
    return true;
}
bool ParseBodyHit(const uint8_t* p, size_t len, BodyHitWire& out) {
    if (!p || len < kBodyHitBytes) return false;
    float f[11];
    memcpy(&f[0], p + kBodyHitDelta, 4);
    memcpy(&f[1], p + kBodyHitVectors, 36);
    memcpy(&f[10], p + kBodyHitAtten, 4);
    out.delta = f[0];
    out.attenuation = f[10];
    out.finite = FiniteVec(f, 11);
    out.melee = p[kBodyHitMelee] != 0;
    out.pvp = p[kBodyHitPvp] != 0;
    return true;
}
const char* CheckPvpHit(const HitFacts& f) {
    if (!f.hit.finite) return "non-finite numbers";
    if (f.hit.delta < 0.f || f.hit.delta > kMaxPvpHit) return "damage over the cap";
    if (f.hit.attenuation < 0.f || f.hit.attenuation > 10.f) return "attenuation out of range";
    if (!f.positionsKnown) return nullptr;  // a player that just joined: no state yet
    if (!f.sameMap) return "attacker on another map";
    if (f.attackerDeadMs > kDeadGraceMs) return "attacker dead";
    if (!std::isfinite(f.distance) || f.distance > kMaxHitRange) return "out of range";
    if (f.hit.melee && f.distance > kMeleeReach) return "melee out of reach";
    return nullptr;
}
bool ChargeHitRate(HitRate& r, uint32_t nowMs, float delta) {
    if (nowMs - r.windowStart >= 1000) {
        r.windowStart = nowMs;
        r.hits = r.bigHits = 0;
    }
    ++r.hits;
    if (delta > kBigHit) ++r.bigHits;
    return r.hits <= kMaxHitsPerSec && r.bigHits <= kMaxBigHitsPerSec;
}
bool PlausibleCoopDamage(float delta, float healthAfter, float crit, float atten) {
    return std::isfinite(delta) && delta >= 0.f && delta <= kMaxCoopDelta && std::isfinite(healthAfter) &&
           healthAfter <= 1e7f && std::isfinite(crit) && crit >= 0.f && crit <= 100.f && std::isfinite(atten) &&
           atten >= 0.f && atten <= 10.f;
}
namespace {
std::string LowerStim(const std::string& s) {
    std::string l = s;
    for (auto& c : l) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return l;
}
}  // namespace
HitFamily ClassifyHit(const std::string& stimId, bool melee) {
    const std::string s = LowerStim(stimId);
    auto has = [&](const char* k) { return s.find(k) != std::string::npos; };
    // Order matters: RocketSpear is an explosive spear, TrapRivet a rivet, HumanAggressorPistolMelee a melee hit.
    if (has("melee") || has("wrench") || has("club") || has("baton")) return HitFamily::Melee;
    if (has("rocketspear") || has("rpg") || has("rocket") || has("grenade") || has("frag") || has("launcher") || has("explos") ||
        has("mine"))
        return HitFamily::Explosive;
    if (has("spear")) return HitFamily::Spear;
    if (has("rivet")) return HitFamily::Rivet;
    if (has("buck") || has("shotgun") || has("slug")) return HitFamily::Shotgun;
    if (has("machinegun") || has("bullet") || has("smg") || has("pistol") || has("tommy")) return HitFamily::Bullet;
    if (has("drill") || has("dash")) return HitFamily::Drill;
    if (has("electro") || has("shock") || has("tesla") || has("incinerat") || has("fire") || has("burn") || has("flame") ||
        has("winter") || has("ice") || has("freez") || has("cold") || has("insect") || has("swarm") || has("cyclone") ||
        has("springboard") || has("wind"))
        return HitFamily::Elemental;
    if (has("thrown") || has("telekin") || has("collision") || has("physic") || has("impact")) return HitFamily::Thrown;
    return melee ? HitFamily::Melee : HitFamily::Unknown;
}
float CoopHitCap(const std::string& stimId, bool melee) {
    switch (ClassifyHit(stimId, melee)) {
        case HitFamily::Bullet: return 500.f;
        case HitFamily::Rivet: return 700.f;
        case HitFamily::Shotgun: return 900.f;
        case HitFamily::Spear: return 1200.f;
        case HitFamily::Explosive: return kMaxCoopHitCap;
        case HitFamily::Drill: return 700.f;
        case HitFamily::Melee: return 700.f;
        case HitFamily::Elemental: return kMaxCoopHitCap;
        case HitFamily::Thrown: return 1200.f;
        case HitFamily::Unknown: break;
    }
    return kMaxCoopHitCap;
}
float CoopHitResult(float health, float delta, float healthAfter, float cap) {
    if (!(health > 0.f)) return health;
    if (!(delta > 0.f)) return health;  // effect-only: no health change
    float t = health - delta;
    if (healthAfter <= 0.f && healthAfter < t) t = healthAfter;  // a lethal claim
    if (!(cap >= 0.f)) cap = 0.f;
    if (t < health - cap) t = health - cap;
    return t > health ? health : t;
}
float ReplicaMaxHealth(float hostMax, float health, float localMax) {
    float m = std::isfinite(hostMax) && hostMax > 0.f ? hostMax : std::isfinite(localMax) && localMax > 0.f ? localMax : 0.f;
    if (std::isfinite(health) && health > m) m = health;
    return m;
}
ReplicaHit GuestReplicaHit(float before, float after, bool held, float dealt) {
    ReplicaHit r{0.f, after, false};
    if (!std::isfinite(dealt) || dealt < 0.f) dealt = 0.f;
    const float lost = before - after > 0.f ? before - after : 0.f;
    // Held at the floor: the game's hit would have killed it (a hit down to the floor from above it, or the game's own
    // number at least the health it had).
    r.lethal = held && before > 0.f &&
               ((before > kHeldDeathFloor + 0.01f && after <= kHeldDeathFloor + 0.01f) || (dealt > 0.f && dealt >= before));
    if (r.lethal) {
        r.delta = dealt > before ? dealt : before;
        r.healthAfter = 0.f;
    } else {
        r.delta = lost;
    }
    return r;
}
bool PeerHitsUncapped(bool iniAllows, bool ownTestFlag) { return iniAllows && ownTestFlag; }
bool PlasmidEffectStimuli(const std::string& stimId) {
    if (stimId.empty()) return false;
    const std::string s = LowerStim(stimId);
    for (const char* k : {"electro", "shock", "tesla", "incinerat", "fire", "burn", "winter", "ice", "freez", "insect", "swarm",
                          "cyclone", "springboard", "hypno", "berserk", "beacon", "hacking", "decoy"})
        if (s.find(k) != std::string::npos) return true;
    return false;
}
float DamageBudget::Charge(uint8_t peer, uint32_t nowMs, float amount) {
    if (!(amount > 0.f)) return 0.f;
    if (nowMs - windowStart[peer] >= 1000 || windowStart[peer] == 0) {
        windowStart[peer] = nowMs ? nowMs : 1;
        taken[peer] = 0.f;
    }
    const float left = kCoopDamagePerSec - taken[peer];
    const float ok = left <= 0.f ? 0.f : amount < left ? amount : left;
    taken[peer] += ok;
    return ok;
}
void ModeTableHit(const std::string& stimId, bool melee, float measured, float& body, float& head) {
    const std::string s = LowerStim(stimId);
    auto has = [&](const char* k) { return s.find(k) != std::string::npos; };
    body = head = -1.f;
    if (has("melee")) body = head = 40.f;  // before the weapon names: HumanAggressorPistolMeleeStimuliSet is a pistol-whip
    else if (has("rivet")) body = has("magnum") || has("highpower") ? 60.f : has("trap") ? 70.f : 45.f, head = 125.f;
    else if (has("pistol") || has("revolver")) body = 45.f, head = 125.f;
    else if (has("machinegun") || has("smg") || has("tommy") || has("bullet")) body = 16.f, head = 40.f;
    else if (has("buck") || has("shotgun") || has("slug")) body = 85.f, head = 140.f;
    else if (has("rocketspear")) body = head = 170.f;
    else if (has("spear")) body = 140.f, head = 260.f;
    else if (has("rpg") || has("rocket") || has("grenade") || has("frag") || has("launcher") || has("explos")) body = head = 150.f;
    else if (has("dash")) body = head = 70.f;
    else if (has("drill")) body = head = 25.f;
    else if (has("electro") || has("shock")) body = head = 15.f;
    else if (has("incinerat") || has("fire") || has("burn")) body = head = 25.f;
    else if (has("winter") || has("ice") || has("freez") || has("cold")) body = head = 15.f;
    else if (has("telekin") || has("thrown") || has("physic") || has("impact")) body = head = 60.f;
    else if (has("swarm") || has("insect") || has("bee")) body = head = 12.f;
    else if (has("cyclone") || has("wind")) body = head = 20.f;
    else if (melee || has("wrench") || has("club") || has("bat") || has("baton") || has("hook") || has("pipe"))
        body = head = 40.f;
    // Unknown: the game's number, capped (an AI club measured 10000 on the 10000-HP buffer: some AI damage is a share
    // of the target's health, so the buffer cannot measure it).
    if (body < 0.f) body = head = measured > 0.f ? (measured < 60.f ? measured : 60.f) : 20.f;
}
float ModeHitCap(const std::string& stimId, bool melee) {
    float body = 0.f, head = 0.f;
    ModeTableHit(stimId, melee, 60.f, body, head);
    float m = body > head ? body : head;
    m *= 1.25f;  // Headshot Damage Bonus (applied to head hits only, so this covers every hit)
    if (LowerStim(stimId).find("drill") != std::string::npos) m *= 1.4f;  // Sharpened Drill
    return m + 0.5f;
}
bool WithinReach(float dx, float dy, float dz, float reach) {
    if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(dz) || !(reach >= 0.f)) return false;
    return dx * dx + dy * dy + dz * dz <= reach * reach;
}
bool RateGate::Allow(uint8_t peer, uint32_t nowMs) {
    auto& w = w_[peer];
    if (w.second == 0 || nowMs - w.first >= windowMs_) w = {nowMs, 0};
    return ++w.second <= max_;
}
bool TakeKillCredit(std::map<uint16_t, uint32_t>& hitAt, uint16_t key, uint32_t nowMs, uint32_t withinMs) {
    auto it = hitAt.find(key);
    if (it == hitAt.end() || it->second == 0) return false;
    const bool ok = nowMs - it->second <= withinMs;
    hitAt.erase(it);
    return ok;
}
HitGate GateRemoteEnemyHit(const EnemyDamageFlags& f) {
    if (f.pawnVulnerable == 0 || f.controllerVulnerable == 0 || f.doNotTakeAnyDamage == 1 || f.godMode == 1)
        return HitGate::Refuse;
    return f.doNotDie == 1 ? HitGate::NoKill : HitGate::Apply;
}
float GatedHealth(HitGate g, float health, float target) {
    if (g == HitGate::Refuse) return health;
    if (g == HitGate::NoKill && target < 1.f) return health < 1.f ? health : 1.f;
    return target;
}
bool RejectLog::Note(uint8_t peer, uint32_t nowMs, uint32_t& pending, uint32_t everyMs) {
    ++count[peer];
    if (lastMs[peer] && nowMs - lastMs[peer] < everyMs) return false;
    lastMs[peer] = nowMs ? nowMs : 1;
    pending = count[peer];
    count[peer] = 0;
    return true;
}
bool MissCache::Recent(const std::string& name, uint32_t nowMs) const {
    for (const auto& e : v)
        if (e.first == name) return nowMs - e.second < ttlMs;
    return false;
}
void MissCache::Add(const std::string& name, uint32_t nowMs) {
    for (auto& e : v)
        if (e.first == name) {
            e.second = nowMs;
            return;
        }
    if (v.size() >= kMissCap) v.clear();
    v.push_back({name, nowMs});
}

bool WorldClassOk(const std::string& cls) {
    if (cls.empty() || cls.size() > 63) return false;
    for (char c : cls)
        if (!isalnum(static_cast<unsigned char>(c)) && c != '_') return false;
    static const char* const kBase[] = {
        "Object", "Actor", "Info", "Pawn", "Controller", "AIController", "PlayerController", "Pickup", "Inventory",
        "Weapon", "Projectile", "Decoration", "Keypoint", "NavigationPoint", "Brush", "Volume", "Triggers", "Trigger",
        "Light", "Emitter", "Component", "ActorComponent", "Field", "Struct", "State", "Class", "Function", "Property",
        "Const", "Enum", "Package", "Level", "LevelBase", "Model", "Material", "Texture", "Sound", "Mesh", "Primitive",
        "ReplicationInfo", "Action", "Script", "Statement", "Subsystem", "Commandlet", "Interaction", "Console",
    };
    for (const char* b : kBase)
        if (_stricmp(cls.c_str(), b) == 0) return false;
    return true;
}
uint8_t g_lookupPeer = 0xFF;
bool MissBudget::Over(uint8_t peer, uint32_t nowMs) const {
    if (peer == 0 || peer == 0xFF) return false;
    return nowMs - windowStart[peer] < 1000 && misses[peer] >= kLookupMissesPerSec;
}
void MissBudget::Charge(uint8_t peer, uint32_t nowMs) {
    if (peer == 0 || peer == 0xFF) return;
    if (nowMs - windowStart[peer] >= 1000) {
        windowStart[peer] = nowMs;
        misses[peer] = 0;
    }
    ++misses[peer];
}
MissBudget& LookupMissBudget() {
    static MissBudget b;
    return b;
}

bool GeneNameOk(const std::string& s) {
    if (s.empty() || s.size() > 64) return false;
    for (char c : s)
        if (!isalnum(static_cast<unsigned char>(c)) && c != '_') return false;
    auto ends = [&](const char* suf) {
        const size_t k = strlen(suf);
        return s.size() > k && s.compare(s.size() - k, k, suf) == 0;
    };
    return ends("Plasmid") || ends("_Tonic");
}

bool SaveSizeOk(uint32_t size) { return size >= kMinSaveBytes && size <= kMaxSaveBytes; }
SaveCheck CheckReceivedSave(uint8_t* data, size_t size, int* sanitized) {
    if (sanitized) *sanitized = 0;
    if (!data || size < kMinSaveBytes || size > kMaxSaveBytes) return SaveCheck::BadSize;
    const uint8_t n = data[0];  // characters incl. the NUL; 0x40 and up would be a longer (or signed) length form
    if (n < 2 || n > kMaxSlotNameChars + 1) return SaveCheck::BadName;
    uint8_t* name = data + 1;
    if (name[(n - 1) * 2] != 0 || name[(n - 1) * 2 + 1] != 0) return SaveCheck::BadName;  // not NUL-terminated
    for (size_t i = 0; i + 1 < n; ++i) {
        const unsigned c = name[i * 2] | name[i * 2 + 1] << 8;
        if (c == 0) return SaveCheck::BadName;  // a NUL inside the name
        const bool ok = (c < 0x80 && isalnum(static_cast<int>(c))) || c == ' ' || c == '_' || c == '-';
        if (!ok) {
            name[i * 2] = '_', name[i * 2 + 1] = 0;
            if (sanitized) ++*sanitized;
        }
    }
    return SaveCheck::Ok;
}
bool ChunkFits(uint32_t off, size_t len, size_t size) { return len <= size && off <= size - len; }

void StripControlChars(char* s) {
    for (; *s; ++s)
        if (static_cast<unsigned char>(*s) < 0x20 && *s != '\t') *s = ' ';
}

std::string FormatOwnSave(const OwnSave& o) {
    std::string t = "adam " + std::to_string(o.adam) + "\ncredits " + std::to_string(o.credits) + "\nslots";
    for (int i = 0; i < 4; ++i) t += " " + std::to_string(o.slots[i]);
    t += "\n";
    for (auto& a : o.available) t += "available " + a + "\n";
    for (auto& e : o.equipped) t += "equipped " + e.first + " " + std::to_string(e.second) + "\n";
    return t;
}
OwnSave ParseOwnSave(const std::string& t) {
    OwnSave o;
    size_t i = 0;
    while (i < t.size()) {
        size_t j = t.find('\n', i);
        if (j == std::string::npos) j = t.size();
        const std::string line = t.substr(i, j - i);
        i = j + 1;
        char a[128] = {};
        int n = 0, s0 = 0, s1 = 0, s2 = 0, s3 = 0;
        if (sscanf_s(line.c_str(), "adam %d", &n) == 1) o.adam = n;
        else if (sscanf_s(line.c_str(), "credits %d", &n) == 1) o.credits = n;
        else if (sscanf_s(line.c_str(), "slots %d %d %d %d", &s0, &s1, &s2, &s3) == 4) o.slots[0] = s0, o.slots[1] = s1, o.slots[2] = s2, o.slots[3] = s3;
        else if (sscanf_s(line.c_str(), "available %127s", a, 128u) == 1) o.available.push_back(a);
        else if (sscanf_s(line.c_str(), "equipped %127s %d", a, 128u, &n) == 2) o.equipped.push_back({a, n});
    }
    return o;
}
std::string SafeFilePart(std::string v) {
    for (char& c : v)
        if (!isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_') c = '_';
    return v.empty() ? "unnamed" : v;
}
std::string OwnSaveHostKey(bool steam, uint64_t steamHost, const std::string& address, int port) {
    if (steam && steamHost) return "steam-" + std::to_string(steamHost);
    if (steam || address.empty()) return "";
    return address + "-" + std::to_string(port);
}
bool IsOwnNotStory(const std::string& t, const std::set<std::string>& othersOwn, const std::set<std::string>& mine) {
    return t.find("_Tonic") != std::string::npos || t.find("Research") != std::string::npos || othersOwn.count(t) || mine.count(t);
}
PickupStep JudgeLocalPickup(bool provisionalSent, bool paused, uint32_t pausedSince, uint32_t used, bool gone, bool waitOver) {
    if (gone) return PickupStep::Final;
    if (!provisionalSent && paused && pausedSince >= used && pausedSince - used < 2000) return PickupStep::Provisional;
    if (waitOver && !paused) return provisionalSent ? PickupStep::Undo : PickupStep::Refused;
    return PickupStep::Wait;
}
uint32_t RiderRespawnHoldMs(uint32_t sinceSpawnMs, int& quickLosses) {
    quickLosses = sinceSpawnMs < 2000 ? quickLosses + 1 : 0;
    if (quickLosses == 0) return 0;
    return quickLosses >= 3 ? 30000u : 5000u;
}
uint32_t HelloCaps(const uint8_t* data, size_t len, size_t capsOffset) {
    if (!data || len < capsOffset + 4) return 0;
    uint32_t c = 0;
    memcpy(&c, data + capsOffset, 4);
    return c & kKnownCaps;
}

std::string MissingCapsText(uint32_t missing) {
    std::string names;
    auto add = [&](uint32_t bit, const char* n) {
        if (missing & bit) names += (names.empty() ? "" : ", ") + std::string(n);
    };
    add(kCapHackHold, "Hack and Hold");
    add(kCapEscort, "Little Sister Escort");
    add(kCapJuggernaut, "Big Daddy Juggernaut");
    add(kCapInfection, "Infection");
    if (names.empty()) names = "this mode";
    return "update the mod to play " + names;
}
// A keypad script runs once per code entered, not once per level: RedLight Script748 ran first with no code (wrong-code
// branch: RL_GetTheDoorCode) and, as "run already", its run with 1919 (doors, the ambush waves, the 600 s brute timer)
// never reached the host (12-30 17:43). Its key is "<path>#<code>#<door label>"; the code goes with it so the mirror
// takes the same branch. Returns the script path; code/door are "" unless both are well-formed.
std::string SplitKeypadKey(const std::string& key, std::string& code, std::string& door) {
    code.clear(), door.clear();
    const size_t a = key.find('#');
    if (a == std::string::npos) return key;
    const size_t b = key.find('#', a + 1);
    std::string c = key.substr(a + 1, b == std::string::npos ? std::string::npos : b - a - 1);
    std::string d = b == std::string::npos ? "" : key.substr(b + 1);
    const bool okc = !c.empty() && c.size() <= 16 && c.find_first_not_of("0123456789") == std::string::npos;
    const bool okd = d.size() <= 64 && d.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") == std::string::npos;
    if (okc && okd) code = c, door = d;
    return key.substr(0, a);
}

bool StoryLootClass(const std::string& c) {
    if (c.empty() || c.size() > 96) return false;
    std::string l;
    for (char ch : c) l += static_cast<char>(tolower(static_cast<unsigned char>(ch)));
    for (const char* k : {"ammo", "bullet", "cash", "money", "hypo", "food", "eve", "medkit"})
        if (l.find(k) != std::string::npos) return false;
    for (const char* k : {"key", "quest"})
        if (l.find(k) != std::string::npos) return true;
    return false;
}
bool StoryGiveAllowed(const std::string& cls, bool itemClass, bool givenBefore, int givenThisLevel) {
    return StoryLootClass(cls) && itemClass && !givenBefore && givenThisLevel >= 0 && givenThisLevel < 32;
}
bool BreakReachOk(float dx, float dy, float dz) {
    if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(dz)) return false;
    return dx * dx + dy * dy + dz * dz <= kBreakReach * kBreakReach;
}
bool SisterAskReachOk(float dx, float dy, float dz) {
    if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(dz)) return false;
    return dx * dx + dy * dy + dz * dz <= kSisterAskReach * kSisterAskReach;
}
bool SisterPlaceOk(const float her[3], const float owner[3], const SisterTrack& last) {
    auto dist2 = [](const float* a, const float* b) {
        const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
        return dx * dx + dy * dy + dz * dz;
    };
    for (int i = 0; i < 3; ++i)
        if (!std::isfinite(her[i]) || !std::isfinite(owner[i])) return false;
    if (!(dist2(her, owner) <= kSisterOwnerReach * kSisterOwnerReach)) return false;
    if (!last.have) return true;
    const float step = std::sqrt(dist2(her, last.her));
    if (!(step <= kSisterStepMax)) {
        const float moved = std::sqrt(dist2(owner, last.owner));
        if (!(moved >= step - kSisterOwnerReach)) return false;
    }
    return true;
}
bool SisterAskGate::AllowAsk(uint8_t peer, uint32_t nowMs) {
    auto& a = asks_[peer];
    if (a.second == 0 || nowMs - a.first >= kWindowMs) a = {nowMs, 0};
    return ++a.second <= kAsksPerWindow;
}
bool WithinTrigger(float dx, float dy, float dz, float radius, float halfHeight, float slack) {
    if (!(dx == dx) || !(dy == dy) || !(dz == dz) || slack < 0.f) return false;  // NaN never passes
    if (radius <= 0.f) return dx * dx + dy * dy + dz * dz <= slack * slack;
    const float r = radius + slack, h = (halfHeight > 0.f ? halfHeight : 0.f) + slack;
    return dx * dx + dy * dy <= r * r && (dz < 0.f ? -dz : dz) <= h;
}
bool KeypadRunGate::Allow(uint8_t peer, const std::string& script, bool correct, uint32_t nowMs) {
    if (correct) return ok_.size() < kMaxScripts && ok_.insert(script).second;
    auto& w = wrong_[peer];
    if (w.first >= kWrongPerPeer || (w.first > 0 && nowMs - w.second < kWrongGapMs)) return false;
    ++w.first, w.second = nowMs;
    return true;
}
void HeldById::Hold(uint16_t id, const uint8_t* data, size_t len, uint32_t nowMs) {
    if (!data || len == 0 || len > kMaxModPayload) return;
    auto it = held_.find(id);
    if (it == held_.end() && held_.size() >= kMaxIds) return;
    held_[id] = {nowMs, std::vector<uint8_t>(data, data + len)};
}
std::vector<std::vector<uint8_t>> HeldById::Take(uint32_t nowMs) {
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> fresh;
    for (auto& kv : held_)
        if (nowMs - kv.second.first <= kTtlMs) fresh.push_back(std::move(kv.second));
    held_.clear();
    std::stable_sort(fresh.begin(), fresh.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<std::vector<uint8_t>> out;
    out.reserve(fresh.size());
    for (auto& f : fresh) out.push_back(std::move(f.second));
    return out;
}
ReplicaLife ReplicaLifeStep(bool actorLiveHere, bool inThisLevel, bool killed, int remakes, uint32_t msSinceLastRemake) {
    if (killed || (actorLiveHere && inThisLevel)) return kReplicaKeep;
    if (remakes >= kMaxReplicaRemakes) return msSinceLastRemake >= kReplicaRetryMs ? kReplicaRetry : kReplicaGiveUp;
    if (remakes > 0 && msSinceLastRemake < kReplicaRemakeGapMs) return kReplicaKeep;
    return kReplicaRemake;
}
ReplicaPhysicsFix ReplicaPhysicsStep(bool awake, uint8_t physics) {
    if (physics != kPhysFalling) return kReplicaPhysOk;
    return awake ? kReplicaPhysStopFall : kReplicaPhysNone;
}
bool ReplicaTakesNewId(bool oldActorLive, bool oldKilled, bool sameClass) { return oldActorLive && !oldKilled && sameClass; }
bool RosterAskStep(bool haveReplica, int asksSoFar) { return !haveReplica && asksSoFar < kMaxRosterAsks; }
AiRemoveStep AiRemovalStep(bool inGameEvent, bool levelAi, uint8_t physics, uint32_t msSinceHealthChange, uint32_t msQueued) {
    if (inGameEvent) return kAiRemoveWait;
    if (!levelAi) return kAiRemoveNow;
    if (msQueued >= kAiRemoveMaxWaitMs) return kAiRemoveNow;
    return physics <= kAiQuietPhysicsMax && msSinceHealthChange >= kAiQuietMs ? kAiRemoveNow : kAiRemoveWait;
}
}  // namespace wire
