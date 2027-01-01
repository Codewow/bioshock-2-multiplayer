// Transport (ENet over UDP, or Steam networking through Steam's relay network) + minimal session:
// hello handshake and 20 Hz player-state exchange. The host relays every client's state to all other
// clients. The network thread never touches engine memory; the game thread publishes/reads plain
// structs under a lock. Both transports carry the same messages: "channel 0" = reliable + ordered,
// "channel 1" = unreliable (ENet channels; Steam reliable/unreliable send flags).
#include "net.h"
#include "wire_policy.h"
#include "modewire.h"

#include <winsock2.h>
#include <windows.h>
#include <enet/enet.h>
#include <cmath>
#include <cstring>
#include <deque>
#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include "config.h"
#include "log.h"
#include "perf.h"
#include "player_cap.h"
#include "statebatch.h"
#include "steamnet.h"
#include "scripthook.h"
#include "wire_str.h"

namespace coop {
namespace {
enum MsgType : uint8_t { kHello = 1, kWelcome = 2, kState = 3, kReject = 4, kLeave = 5, kWorld = 6 };
constexpr int kChanReliable = 0;
constexpr int kChanState = 1;
constexpr uint32_t kSendIntervalMs = 50;  // 20 Hz

#pragma pack(push, 1)
struct HelloMsg {
    uint8_t type = kHello;
    uint16_t proto = kProtocolVersion;
    char name[24] = {};
    uint64_t passwordTag = 0;  // wire::JoinPasswordTag (protocol 3)
    uint32_t caps = wire::OwnCaps(kClassicModesOnly);  // ModeCap set (new modes; older protocol-4 clients send the 35 bytes before it)
};
constexpr size_t kHelloProtoBytes = 3;  // type + proto: enough to tell an older client its protocol is wrong
constexpr size_t kHelloCapsOffset = 35;  // type + proto + name + password tag: a protocol-3/4 Hello without caps
struct WelcomeMsg {
    uint8_t type = kWelcome;
    uint8_t yourId = 0;
};
struct RejectMsg {
    uint8_t type = kReject;
    uint16_t hostProto = kProtocolVersion;
    uint8_t reason = 0;              // 0 protocol mismatch, 1 full, 2 join password, 3 mode caps (older clients read 3 bytes)
    uint8_t players = 0, limit = 0;  // reason 1
    uint32_t missingCaps = 0;        // reason 3: the host's mode needs these ModeCaps
};
constexpr size_t kRejectFullBytes = 6;  // the reject before missingCaps (a host without the new modes sends 6 bytes)
enum : uint8_t { kRejectProtocol = 0, kRejectFull = 1, kRejectPassword = 2, kRejectCaps = 3 };
static_assert(sizeof(HelloMsg) == kHelloCapsOffset + 4, "Hello layout: caps after the password tag");
static_assert(sizeof(RejectMsg) == kRejectFullBytes + 4, "Reject layout: missingCaps after the limit");
struct StateMsg {
    uint8_t type = kState;
    uint8_t id = 0;
    char name[24] = {};
    char map[32] = {};
    float x = 0, y = 0, z = 0;
    int32_t pitch = 0, yaw = 0, roll = 0;
    uint8_t physics = 0;
    float vx = 0, vy = 0, vz = 0;
    uint8_t flags = 0;
};
struct WorldMsg {
    uint8_t type = kWorld;
    uint8_t id = 0;    // player who caused it (set by the host)
    uint8_t kind = 0;  // WorldEventKind
    char path[128] = {};
};
struct LeaveMsg {
    uint8_t type = kLeave;
    uint8_t id = 0;
};
#pragma pack(pop)

struct Sample {
    double t = 0;  // local receive time, ms
    PlayerState s;
};
struct Remote {
    std::deque<Sample> history;  // oldest first, ~1 s
    DWORD lastTick = 0;
    uint32_t seq = 0;      // host: samples stored (a batch sends a player when it has a newer one)
    uint32_t infoVer = 0;  // host: bumped when the name or map changes
};

// ---- transport seam ----
// A peer is an ENetPeer* (ENet) or an HSteamNetConnection (Steam); 0 = none.
using PeerId = uintptr_t;
struct NetEvent {
    enum Kind { Connect, Receive, Disconnect } kind = Receive;
    PeerId peer = 0;
    const uint8_t* data = nullptr;  // Receive: valid until the next Service() call
    size_t len = 0;
};
class Transport {
public:
    virtual ~Transport() = default;
    // Host: listen. Client: get ready to connect. On failure, err says why.
    virtual bool Open(bool host, std::string& err) = 0;
    // Client: start connecting to the configured host; returns the peer (0 on failure).
    virtual PeerId Connect(std::string& describe) = 0;
    // Next event, waiting up to waitMs when there is none.
    virtual bool Service(NetEvent& ev, uint32_t waitMs) = 0;
    virtual void Send(PeerId peer, const void* data, size_t len, int chan, bool reliable) = 0;
    virtual bool Connected(PeerId peer) = 0;
    virtual uint32_t RttMs(PeerId peer) = 0;
    // Packet loss in percent, or -1 if the transport does not say (perf lines).
    virtual float LossPct(PeerId) { return -1.f; }
    // Flush what is queued for the peer, then disconnect it (no Disconnect event needed).
    virtual void DisconnectLater(PeerId peer) = 0;
    // Disconnect everyone and free everything (net thread exit).
    virtual void Close() = 0;
};

double NowMs() {
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

int32_t LerpYaw(int32_t a, int32_t b, float t) {
    int32_t d = ((b - a) & 0xFFFF);
    if (d > 32768) d -= 65536;  // shortest way round
    return (a + static_cast<int32_t>(d * t)) & 0xFFFF;
}

// State at render time rt (ms) from the history.
PlayerState Interpolate(const std::deque<Sample>& h, double rt) {
    if (h.size() == 1 || rt <= h.front().t) return h.front().s;
    const Sample& last = h.back();
    if (rt >= last.t) {
        // Late: extrapolate along the last velocity for at most 200 ms.
        const float dt = static_cast<float>((rt - last.t > 200.0 ? 200.0 : rt - last.t) / 1000.0);
        PlayerState s = last.s;
        s.location.X += s.velocity.X * dt;
        s.location.Y += s.velocity.Y * dt;
        if (s.physics != 4) s.location.Z += s.velocity.Z * dt;  // don't extrapolate falls into floors
        return s;
    }
    for (size_t i = 1; i < h.size(); ++i) {
        if (h[i].t < rt) continue;
        const Sample& a = h[i - 1];
        const Sample& b = h[i];
        const float t = b.t > a.t ? static_cast<float>((rt - a.t) / (b.t - a.t)) : 1.f;
        PlayerState s = b.s;
        auto lerp = [t](float x, float y) { return x + (y - x) * t; };
        s.location = {lerp(a.s.location.X, b.s.location.X), lerp(a.s.location.Y, b.s.location.Y),
                      lerp(a.s.location.Z, b.s.location.Z)};
        s.velocity = {lerp(a.s.velocity.X, b.s.velocity.X), lerp(a.s.velocity.Y, b.s.velocity.Y),
                      lerp(a.s.velocity.Z, b.s.velocity.Z)};
        s.rotation.Yaw = LerpYaw(a.s.rotation.Yaw, b.s.rotation.Yaw, t);
        s.rotation.Pitch = LerpYaw(a.s.rotation.Pitch, b.s.rotation.Pitch, t);
        return s;
    }
    return last.s;
}

CRITICAL_SECTION g_lock;
PlayerState g_local;
bool g_localValid = false;
std::map<uint8_t, Remote> g_remotes;
// Host, under g_lock: since when each player has been dead (0 = alive), and the last passed PvP hit per
// attacker -> victim pair (attacker << 8 | victim).
DWORD g_deadSince[256] = {};
uint32_t g_infoVer = 0;  // host: state batch name/map versions
uint32_t g_localSeq = 0, g_localInfoVer = 0;
std::string g_localInfoKey;
std::map<uint16_t, uint32_t> g_pvpHitAt;
std::map<uint16_t, wire::HitRate> g_pvpRate;
void NoteDead(uint8_t id, bool dead) {  // caller holds g_lock
    if (!dead) g_deadSince[id] = 0;
    else if (!g_deadSince[id]) g_deadSince[id] = GetTickCount() | 1;
}

// Module messages. Wire: [type][from][to][payload...]
constexpr size_t kModHeader = 3;
constexpr size_t kMaxModPayload = 1000;
constexpr uint8_t kBodyHitType = 81;  // combat.cpp kMsgBodyHit
struct ModMsg {
    std::vector<uint8_t> bytes;  // including header
    bool reliable = true;
};
std::vector<ModMsg> g_outMod;                   // any thread -> net thread
std::vector<std::vector<uint8_t>> g_inMod;      // net thread -> game thread
size_t g_inModBytes = 0;                        // bytes queued in g_inMod (wire::InboxHasRoom)
MsgHandler g_handlers[256] = {};
NetStatus g_status;

volatile LONG g_stopNet = 0;     // set by StopNet(); the net thread tears down and exits
HANDLE g_netThread = nullptr;    // running net thread (game thread owns the handle)
bool g_lockReady = false;
Transport* g_tr = nullptr;       // net thread only
PeerId g_server = 0;             // client: connection to host
std::map<PeerId, uint8_t> g_peerIds;  // host: peer -> player id
std::map<uint8_t, std::string> g_peerNames;  // host: player id -> the name it joined with (cleaned)
volatile LONG g_joinLimit = kDefaultCoopPlayers;  // host: set by modes.cpp for the current mode
volatile LONG g_joinCaps = 0;  // host: ModeCaps the current mode needs (SetJoinRequiredCaps)
std::mutex g_capsLock;
std::map<uint8_t, uint32_t> g_peerCaps;  // host: player id -> caps from its Hello (g_capsLock)
// Host, net thread: what each guest last got of each player in the state batches.
struct BatchSent {
    uint32_t seq = 0, infoVer = 0;
    DWORD at = 0, infoAt = 0;
    int infoRepeats = 0;
};
std::map<PeerId, std::map<uint8_t, BatchSent>> g_batchSent;
// Client, net thread: name and map per player id from the batches' info parts.
std::map<uint8_t, std::pair<std::string, std::string>> g_peerInfo;
std::atomic<bool> g_passwordRefused{false};  // client: the host refused our join password; stop retrying

// Bound wire strings (wire_str.h): never cut; a string that does not fit leaves the field empty (false).
bool CopyStr(char* dst, size_t n, const std::string& s) { return wire::Put(dst, n, s); }
// The local player name as every copy sees it: cleaned and at most 23 bytes (HelloMsg/StateMsg name[24], state
// batches), so the name on the wire, in this copy's status and in the batches is one string.
std::string WirePlayerName() {
    std::string n = wire::CleanName(Cfg().playerName.c_str(), Cfg().playerName.size());  // ASCII only
    if (n.size() > 23) n.resize(23);
    while (!n.empty() && n.back() == ' ') n.pop_back();
    return n.empty() ? "player" : n;
}

void SetState(const std::string& s) {
    EnterCriticalSection(&g_lock);
    g_status.state = s;
    LeaveCriticalSection(&g_lock);
    Log("net: %s", s.c_str());
}

// ---- ENet transport ----
class EnetTransport : public Transport {
    // Packet limits sized to our largest packet, a module message (3 + 1000 bytes).
    static void Harden(ENetHost* h) {
        h->maximumPacketSize = 4096;
        h->maximumWaitingData = 256 * 1024;
    }
public:
    bool Open(bool host, std::string& err) override {
        if (enet_initialize() != 0) {
            err = "enet_initialize failed";
            return false;
        }
        inited_ = true;
        if (host) {
            ENetAddress addr;
            addr.host = ENET_HOST_ANY;
            if (Cfg().bindAddress != "0.0.0.0") enet_address_set_host_ip(&addr, Cfg().bindAddress.c_str());
            addr.port = static_cast<enet_uint16>(Cfg().port);
            host_ = enet_host_create(&addr, kTransportSlots, 2, 0, 0);
            if (!host_) err = "could not listen on port " + std::to_string(Cfg().port) + " (in use?)";
            else Harden(host_);
        } else {
            host_ = enet_host_create(nullptr, 1, 2, 0, 0);
            if (!host_) err = "could not create client socket";
            else Harden(host_);
        }
        return host_ != nullptr;
    }
    PeerId Connect(std::string& describe) override {
        ENetAddress addr;
        enet_address_set_host(&addr, Cfg().address.c_str());
        addr.port = static_cast<enet_uint16>(Cfg().port);
        describe = Cfg().address + ":" + std::to_string(Cfg().port);
        return reinterpret_cast<PeerId>(enet_host_connect(host_, &addr, 2, 0));
    }
    bool Service(NetEvent& out, uint32_t waitMs) override {
        if (packet_) {
            enet_packet_destroy(packet_);
            packet_ = nullptr;
        }
        ENetEvent ev;
        if (enet_host_service(host_, &ev, waitMs) <= 0) return false;
        out.peer = reinterpret_cast<PeerId>(ev.peer);
        out.data = nullptr;
        out.len = 0;
        switch (ev.type) {
            case ENET_EVENT_TYPE_CONNECT: out.kind = NetEvent::Connect; return true;
            case ENET_EVENT_TYPE_DISCONNECT: out.kind = NetEvent::Disconnect; return true;
            case ENET_EVENT_TYPE_RECEIVE:
                out.kind = NetEvent::Receive;
                packet_ = ev.packet;
                out.data = ev.packet->data;
                out.len = ev.packet->dataLength;
                return true;
            default:
                return Service(out, 0);
        }
    }
    void Send(PeerId peer, const void* data, size_t len, int chan, bool reliable) override {
        ENetPacket* p = enet_packet_create(data, len, reliable ? ENET_PACKET_FLAG_RELIABLE : 0);
        enet_peer_send(reinterpret_cast<ENetPeer*>(peer), static_cast<enet_uint8>(chan), p);
    }
    bool Connected(PeerId peer) override {
        return peer && reinterpret_cast<ENetPeer*>(peer)->state == ENET_PEER_STATE_CONNECTED;
    }
    uint32_t RttMs(PeerId peer) override { return peer ? reinterpret_cast<ENetPeer*>(peer)->roundTripTime : 0; }
    float LossPct(PeerId peer) override {
        return peer ? reinterpret_cast<ENetPeer*>(peer)->packetLoss * 100.f / ENET_PEER_PACKET_LOSS_SCALE : -1.f;
    }
    void DisconnectLater(PeerId peer) override { enet_peer_disconnect_later(reinterpret_cast<ENetPeer*>(peer), 0); }
    // Tell peers we are leaving, then free ENet.
    void Close() override {
        if (packet_) enet_packet_destroy(packet_);
        packet_ = nullptr;
        if (host_) {
            for (size_t i = 0; i < host_->peerCount; ++i) {
                ENetPeer* p = &host_->peers[i];
                if (p->state == ENET_PEER_STATE_CONNECTED) enet_peer_disconnect_now(p, 0);
            }
            enet_host_flush(host_);
            enet_host_destroy(host_);
            host_ = nullptr;
        }
        if (inited_) enet_deinitialize();
        inited_ = false;
    }

private:
    ENetHost* host_ = nullptr;
    ENetPacket* packet_ = nullptr;  // last received packet (freed on the next Service)
    bool inited_ = false;
};

// ---- Steam transport (steamnet.cpp: ISteamNetworkingSockets P2P through the relay network) ----
class SteamTransport : public Transport {
public:
    bool Open(bool host, std::string& err) override {
        if (host) return steamnet::Listen(kTransportSlots, err, Cfg().friendsOnly);
        if (!Cfg().steamHost) {
            err = "no host SteamID to join";
            return false;
        }
        return true;
    }
    PeerId Connect(std::string& describe) override {
        describe = "Steam host (relay network)";
        std::string err;
        const steamnet::Conn c = steamnet::Connect(Cfg().steamHost, err);
        if (!c) describe += ": " + err;
        return c;
    }
    bool Service(NetEvent& out, uint32_t waitMs) override {
        if (!queue_.empty()) queue_.pop_front();  // the event returned last time
        if (queue_.empty()) {
            std::vector<steamnet::Event> got;
            steamnet::Poll(got);
            if (got.empty() && waitMs) {
                Sleep(waitMs);
                steamnet::Poll(got);
            }
            for (auto& e : got) queue_.push_back(std::move(e));
            if (queue_.empty()) return false;
        }
        const steamnet::Event& e = queue_.front();
        out.peer = e.conn;
        out.kind = e.kind == steamnet::Event::Connected      ? NetEvent::Connect
                   : e.kind == steamnet::Event::Disconnected ? NetEvent::Disconnect
                                                             : NetEvent::Receive;
        out.data = e.data.empty() ? nullptr : e.data.data();
        out.len = e.data.size();
        return true;
    }
    void Send(PeerId peer, const void* data, size_t len, int, bool reliable) override {
        steamnet::Send(static_cast<steamnet::Conn>(peer), data, len, reliable);
    }
    bool Connected(PeerId peer) override { return peer && steamnet::IsConnected(static_cast<steamnet::Conn>(peer)); }
    uint32_t RttMs(PeerId peer) override { return steamnet::PingMs(static_cast<steamnet::Conn>(peer)); }
    void DisconnectLater(PeerId peer) override { steamnet::Close(static_cast<steamnet::Conn>(peer), true); }
    void Close() override {
        queue_.clear();
        steamnet::Shutdown();
        steamnet::SetAdvertisedHost(0, false, 0);
    }

private:
    std::deque<steamnet::Event> queue_;  // front = event handed out by the last Service()
};

// Bandwidth per peer and per message type (stress test 2026-12-24): counted on the net thread under g_lock,
// logged by LogNetStats from the game thread. Bytes are payload bytes handed to ENet (no UDP/ENet headers).
struct NetCount {
    uint64_t outB = 0, inB = 0;
    uint32_t outP = 0, inP = 0;
    int player = -1;
};
std::map<PeerId, NetCount> g_netPeer;
uint64_t g_typeOut[256] = {}, g_typeIn[256] = {};
uint8_t TypeOf(const void* data, size_t len) {
    const uint8_t* b = static_cast<const uint8_t*>(data);
    return len ? b[0] : 0;
}
void CountNet(PeerId peer, const void* data, size_t len, bool out) {
    EnterCriticalSection(&g_lock);
    NetCount& c = g_netPeer[peer];
    auto it = g_peerIds.find(peer);
    if (it != g_peerIds.end()) c.player = it->second;
    else if (peer == g_server) c.player = 0;
    if (out) c.outB += len, ++c.outP, g_typeOut[TypeOf(data, len)] += len, ++g_status.packetsOut;
    else c.inB += len, ++c.inP, g_typeIn[TypeOf(data, len)] += len, ++g_status.packetsIn;
    LeaveCriticalSection(&g_lock);
}

void Send(PeerId peer, const void* data, size_t len, int chan, bool reliable) {
    g_tr->Send(peer, data, len, chan, reliable);
    CountNet(peer, data, len, true);
}

void Broadcast(const void* data, size_t len, int chan, bool reliable, PeerId except) {
    for (auto& kv : g_peerIds) {
        if (kv.first != except) Send(kv.first, data, len, chan, reliable);
    }
}

void StoreRemote(const StateMsg& m) {
    EnterCriticalSection(&g_lock);
    Remote& r = g_remotes[m.id];
    Sample smp;
    smp.t = NowMs();
    PlayerState& st = smp.s;
    st.id = m.id;
    st.name.assign(m.name, strnlen(m.name, sizeof(m.name)));
    st.map.assign(m.map, strnlen(m.map, sizeof(m.map)));
    st.location = {m.x, m.y, m.z};
    st.rotation = {m.pitch, m.yaw, m.roll};
    st.physics = m.physics;
    st.velocity = {m.vx, m.vy, m.vz};
    st.flags = m.flags;
    // A map change or a big jump (teleport, respawn) restarts the history instead of gliding.
    if (!r.history.empty()) {
        const PlayerState& prev = r.history.back().s;
        const float dx = st.location.X - prev.location.X, dy = st.location.Y - prev.location.Y,
                    dz = st.location.Z - prev.location.Z;
        if (prev.map != st.map || dx * dx + dy * dy + dz * dz > 600.f * 600.f) r.history.clear();
    }
    NoteDead(m.id, (m.flags & kPlayerDead) != 0);
    ++r.seq;
    if (r.history.empty() || r.history.back().s.name != st.name || r.history.back().s.map != st.map) r.infoVer = ++g_infoVer;
    r.history.push_back(smp);
    while (r.history.size() > 2 && smp.t - r.history.front().t > 1000.0) r.history.pop_front();
    r.lastTick = GetTickCount();
    LeaveCriticalSection(&g_lock);
}

void RemoveRemote(uint8_t id) {
    EnterCriticalSection(&g_lock);
    g_remotes.erase(id);
    LeaveCriticalSection(&g_lock);
}

uint8_t NextFreeId() {
    std::vector<uint8_t> used;
    for (auto& kv : g_peerIds) used.push_back(kv.second);
    return wire::NextFreeId(used);
}

// ---- receive-side limits (rules in wire_policy) -----------------------------------------------------------------
std::map<PeerId, DWORD> g_pendingSince;         // host: connected, no Hello yet
std::map<PeerId, wire::PeerBudget> g_budget;    // host: per peer, per second
using wire::kHandshakeMs;
// Returns true when the packet is dropped; a peer that stays far over the hard limit is disconnected.
bool OverBudget(PeerId from, size_t len) {
    uint32_t dropped = 0;
    const wire::Budget v = wire::ChargeBudget(g_budget[from], GetTickCount(), len, &dropped);
    if (dropped) Log("net: peer %p went over its budget: %u message(s) dropped in the last second", reinterpret_cast<void*>(from), dropped);
    if (v == wire::Budget::Kick) {
        auto it = g_peerIds.find(from);
        Log("net: player %d sent over %u msgs or %u KB a second for %u s: disconnected", it == g_peerIds.end() ? -1 : it->second,
            wire::kHardMsgsPerSec, wire::kHardBytesPerSec >> 10, wire::kHardWindows);
        g_budget.erase(from);
        g_tr->DisconnectLater(from);
    }
    return v != wire::Budget::Ok;
}

// Host, net thread: a PvP body hit (module message 81) a client sent. Checked against the states the host has for
// both players; a passed hit is remembered for kill credit (NetSawPvpHit).
const char* CheckClientBodyHit(uint8_t attacker, uint8_t victim, const uint8_t* payload, size_t len) {
    wire::HitFacts f;
    if (!wire::ParseBodyHit(payload, len, f.hit)) return "short message";
    if (!f.hit.pvp) return nullptr;  // an enemy's hit on a body: checked by the receiver (finite, capped)
    if (victim == kToAll || victim == attacker) return "bad victim";
    EnterCriticalSection(&g_lock);
    const PlayerState* a = nullptr;
    const PlayerState* v = nullptr;
    auto ia = g_remotes.find(attacker);
    if (ia != g_remotes.end() && !ia->second.history.empty()) a = &ia->second.history.back().s;
    if (victim == kToHost) v = g_localValid ? &g_local : nullptr;
    else {
        auto iv = g_remotes.find(victim);
        if (iv != g_remotes.end() && !iv->second.history.empty()) v = &iv->second.history.back().s;
    }
    const DWORD now = GetTickCount();
    if (a && v) {
        f.positionsKnown = true;
        f.sameMap = a->map == v->map;
        const float dx = a->location.X - v->location.X, dy = a->location.Y - v->location.Y, dz = a->location.Z - v->location.Z;
        f.distance = sqrtf(dx * dx + dy * dy + dz * dz);
        f.attackerDeadMs = g_deadSince[attacker] ? now - g_deadSince[attacker] : 0;
    }
    const uint16_t key = static_cast<uint16_t>(attacker << 8 | victim);
    const char* why = wire::CheckPvpHit(f);
    if (!why && !wire::ChargeHitRate(g_pvpRate[key], now, f.hit.delta)) why = "fire rate over the cap";
    if (!why) g_pvpHitAt[key] = now;
    LeaveCriticalSection(&g_lock);
    return why;
}

// Client: one state batch from the host. Entries of players whose name/map has not arrived yet are skipped (the
// host repeats the info every 2 s).
void HandleStateBatch(const uint8_t* data, size_t len, uint8_t me) {
    std::vector<CompactState> es;
    if (!DecodeStateBatch(data, len, es)) {
        static unsigned bad = 0;
        if (bad++ % 100 == 0) Log("net: dropped a malformed state batch (%u so far)", bad);
        return;
    }
    for (const CompactState& e : es) {
        if (e.id == me) continue;
        if (e.hasInfo) {
            if (g_peerInfo.size() >= 64 && !g_peerInfo.count(e.id)) continue;
            g_peerInfo[e.id] = {wire::CleanName(e.name.c_str(), e.name.size()), wire::CleanMapName(e.map)};
        }
        auto it = g_peerInfo.find(e.id);
        if (it == g_peerInfo.end()) continue;
        StateMsg m;
        m.id = e.id;
        CopyStr(m.name, sizeof(m.name), it->second.first);
        CopyStr(m.map, sizeof(m.map), it->second.second);
        m.x = e.x, m.y = e.y, m.z = e.z;
        m.pitch = e.pitch, m.yaw = e.yaw, m.roll = e.roll;
        m.physics = e.physics;
        m.vx = e.vx, m.vy = e.vy, m.vz = e.vz;
        m.flags = e.flags;
        StoreRemote(m);
    }
}

// Host, every kStateBatchTickMs: one batch per guest with the players that have a sample it has not had yet
// (rate-limited by distance and map, statebatch.h). Replaces the per-message relay of protocol 3.
void SendStateBatches() {
    struct Src {
        PlayerState s;
        uint32_t seq, infoVer;
    };
    std::vector<Src> src;
    EnterCriticalSection(&g_lock);
    src.reserve(g_remotes.size() + 1);
    if (g_localValid && !Cfg().server) {  // a server copy has no body: not a player
        PlayerState s = g_local;
        s.id = 0;
        s.name = WirePlayerName();
        const std::string key = s.name + '\n' + s.map;
        if (key != g_localInfoKey) g_localInfoKey = key, g_localInfoVer = ++g_infoVer;
        src.push_back(Src{std::move(s), g_localSeq, g_localInfoVer});
    }
    for (auto& kv : g_remotes)
        if (!kv.second.history.empty()) src.push_back(Src{kv.second.history.back().s, kv.second.seq, kv.second.infoVer});
    LeaveCriticalSection(&g_lock);
    if (src.empty()) return;
    const DWORD now = GetTickCount();
    std::vector<CompactState> out;
    std::vector<uint8_t> pkt;
    for (auto& peer : g_peerIds) {
        const uint8_t to = peer.second;
        const Src* self = nullptr;
        for (const Src& x : src)
            if (x.s.id == to) self = &x;
        std::map<uint8_t, BatchSent>& sent = g_batchSent[peer.first];
        out.clear();
        for (const Src& x : src) {
            if (x.s.id == to) continue;
            BatchSent& b = sent[x.s.id];
            const bool infoDue = b.infoVer != x.infoVer || b.infoRepeats > 0 || now - b.infoAt >= kInfoRefreshMs;
            if (b.seq == x.seq && !(infoDue && b.infoVer != x.infoVer)) continue;  // nothing new
            const bool sameMap = self && self->s.map == x.s.map;
            float d2 = 0.f;
            if (sameMap) {
                const float dx = self->s.location.X - x.s.location.X, dy = self->s.location.Y - x.s.location.Y,
                            dz = self->s.location.Z - x.s.location.Z;
                d2 = dx * dx + dy * dy + dz * dz;
            }
            if (b.at && now - b.at < StateMinIntervalMs(sameMap, d2)) continue;
            CompactState e;
            e.id = x.s.id;
            e.x = x.s.location.X, e.y = x.s.location.Y, e.z = x.s.location.Z;
            e.pitch = static_cast<uint16_t>(x.s.rotation.Pitch & 0xFFFF);
            e.yaw = static_cast<uint16_t>(x.s.rotation.Yaw & 0xFFFF);
            e.roll = static_cast<uint16_t>(x.s.rotation.Roll & 0xFFFF);
            e.physics = x.s.physics;
            e.vx = PackVelocity(x.s.velocity.X), e.vy = PackVelocity(x.s.velocity.Y), e.vz = PackVelocity(x.s.velocity.Z);
            e.flags = x.s.flags;
            if (infoDue) {
                e.hasInfo = true;
                e.name = x.s.name.substr(0, kStateNameMax);
                e.map = x.s.map.substr(0, kStateMapMax);
                if (b.infoVer != x.infoVer) b.infoRepeats = kInfoRepeat;
                else if (b.infoRepeats > 0) --b.infoRepeats;
                b.infoVer = x.infoVer;
                b.infoAt = now;
            }
            b.seq = x.seq;
            b.at = now;
            out.push_back(std::move(e));
        }
        size_t next = 0;
        while (next < out.size() && EncodeStateBatch(out, &next, pkt)) Send(peer.first, pkt.data(), pkt.size(), kChanState, false);
    }
}

void SendReject(PeerId to, uint8_t reason, size_t players = 0, size_t limit = 0, uint32_t missingCaps = 0) {
    RejectMsg r;
    r.reason = reason;
    r.missingCaps = missingCaps;
    r.players = static_cast<uint8_t>(players);
    r.limit = static_cast<uint8_t>(limit);
    Send(to, &r, sizeof(r), kChanReliable, true);
    g_tr->DisconnectLater(to);
    g_pendingSince.erase(to);
}

void HandlePacket(PeerId from, const uint8_t* data, size_t len) {
    if (!wire::PacketLenOk(len)) return;
    CountNet(from, data, len, false);
    const bool host = Cfg().netMode == NetMode::Host;
    if (host && OverBudget(from, len)) return;
    if (!host && from != g_server) return;  // a client talks to its host only
    switch (data[0]) {
        case kHello: {
            if (!host || len < kHelloProtoBytes) return;
            HelloMsg h;
            memcpy(&h, data, len < sizeof(h) ? len : sizeof(h));
            // A name field that is there but has no NUL is refused, never cut (no handshake: the connection times out).
            if (len >= kHelloProtoBytes + sizeof(h.name) && !wire::Terminated(h.name)) return;
            if (len < kHelloCapsOffset) h.passwordTag = 0, h.proto = h.proto == kProtocolVersion ? 0 : h.proto;  // short = older
            const uint32_t caps = wire::HelloCaps(data, len, kHelloCapsOffset);  // 35 bytes (no caps field) = none
            const std::string name = wire::CleanName(h.name, len >= kHelloProtoBytes + sizeof(h.name) ? sizeof(h.name) : 0);
            const uint8_t id = NextFreeId();
            const bool hostIsPlayer = !Cfg().server;
            const size_t limit = static_cast<size_t>(g_joinLimit);
            const bool passwordOk = Cfg().joinPassword.empty() || h.passwordTag == wire::JoinPasswordTag(Cfg().joinPassword);
            const wire::Hello verdict = wire::JudgeHello(g_peerIds.count(from) != 0, h.proto, kProtocolVersion, g_peerIds.size(), id,
                                                         limit, hostIsPlayer, passwordOk);
            if (verdict == wire::Hello::Repeat) {  // one Hello per connection: a repeat would hand out a second id
                static wire::RejectLog repeats;  // one line per player per 5 s, with the count
                uint32_t count = 0;
                if (repeats.Note(g_peerIds[from], GetTickCount(), count))
                    Log("net: a repeat hello from player %u ('%s') ignored (%u)", g_peerIds[from], name.c_str(), count);
                return;
            }
            if (verdict == wire::Hello::BadProtocol) {
                Log("net: rejecting '%s' (protocol %u, ours %u)", name.c_str(), h.proto, kProtocolVersion);
                SendReject(from, kRejectProtocol);
                return;
            }
            const uint32_t needCaps = static_cast<uint32_t>(g_joinCaps);
            if (verdict != wire::Hello::BadPassword && !wire::CapsSatisfy(caps, needCaps)) {
                Log("net: rejecting '%s': the current mode needs a newer mod (caps %08x, needs %08x)", name.c_str(), caps, needCaps);
                SendReject(from, kRejectCaps, 0, 0, needCaps & ~caps);
                return;
            }
            if (verdict == wire::Hello::Full) {
                const size_t players = g_peerIds.size() + (hostIsPlayer ? 1 : 0);
                Log("net: '%s' turned away: the game is full (%zu/%zu players)", name.c_str(), players, limit);
                SendReject(from, kRejectFull, players, limit);
                return;
            }
            if (verdict == wire::Hello::BadPassword) {
                Log("net: rejecting '%s': join password %s", name.c_str(), h.passwordTag ? "wrong" : "missing");
                SendReject(from, kRejectPassword);
                return;
            }
            g_pendingSince.erase(from);
            g_peerIds[from] = id;
            g_peerNames[id] = name;
            {
                std::lock_guard<std::mutex> lk(g_capsLock);
                g_peerCaps[id] = caps;
            }
            WelcomeMsg w;
            w.yourId = id;
            Send(from, &w, sizeof(w), kChanReliable, true);
            Log("net: '%s' joined as player %u", name.c_str(), id);
            break;
        }
        case kWelcome: {
            if (host || len < sizeof(WelcomeMsg) || data[1] == kToHost || data[1] == kToAll) return;
            EnterCriticalSection(&g_lock);
            g_status.localId = data[1];
            LeaveCriticalSection(&g_lock);
            SetState("connected as player " + std::to_string(data[1]));
            break;
        }
        case kReject: {
            if (host) return;
            uint16_t hp = 0;
            if (len >= 3) memcpy(&hp, data + 1, 2);
            const uint8_t reason = len >= 4 ? data[3] : kRejectProtocol;
            if (reason == kRejectPassword) {
                g_passwordRefused = true;  // retrying cannot help until the password changes
                SetState(Cfg().joinPassword.empty() ? "rejected by host: this game needs a join password ([Net] Password=)"
                                                    : "rejected by host: wrong join password");
            } else if (reason == kRejectCaps) {
                uint32_t miss = 0;
                if (len >= sizeof(RejectMsg)) memcpy(&miss, data + kRejectFullBytes, 4);
                SetState("rejected by host: " + wire::MissingCapsText(miss & wire::kKnownCaps));
            } else if (reason == kRejectFull) {
                SetState(len >= kRejectFullBytes && data[5] ? "rejected by host: server full (" + std::to_string(data[4]) + "/" +
                                                                   std::to_string(data[5]) + " players)"
                                                             : std::string("rejected by host: server full"));
            } else {
                SetState("rejected by host: protocol mismatch (host " + std::to_string(hp) + ", ours " +
                         std::to_string(kProtocolVersion) + ")");
            }
            break;
        }
        case kState: {
            if (len < sizeof(StateMsg)) return;
            StateMsg m;
            memcpy(&m, data, sizeof(m));
            if (!wire::SaneState(m.x, m.y, m.z, m.vx, m.vy, m.vz)) return;
            if (!wire::AllTerminated(m.name, m.map)) return;  // never a cut name or map
            if (host) {
                auto it = g_peerIds.find(from);
                if (it == g_peerIds.end()) return;  // not handshaken
                m.id = it->second;                  // never trust the client's id
                CopyStr(m.name, sizeof(m.name), g_peerNames[m.id]);  // the name it joined with, cleaned
                CopyStr(m.map, sizeof(m.map), wire::FieldText(m.map, sizeof(m.map)));
                StoreRemote(m);  // relayed in the next state batches (SendStateBatches)
            } else {
                EnterCriticalSection(&g_lock);
                uint8_t me = g_status.localId;
                LeaveCriticalSection(&g_lock);
                CopyStr(m.map, sizeof(m.map), wire::FieldText(m.map, sizeof(m.map)));
                if (m.id != me && m.id != kToAll) StoreRemote(m);
            }
            break;
        }
        case kStateBatchType: {
            if (host) return;  // only the host sends batches
            EnterCriticalSection(&g_lock);
            const uint8_t me = g_status.localId;
            LeaveCriticalSection(&g_lock);
            HandleStateBatch(data, len, me);
            break;
        }
        case kLeave: {
            if (!host && len >= sizeof(LeaveMsg)) RemoveRemote(data[1]), g_peerInfo.erase(data[1]);
            break;
        }
        default: {
            if (data[0] < kModuleMsgFirst || len < kModHeader) return;
            std::vector<uint8_t> m(data, data + len);
            if (host) {
                auto it = g_peerIds.find(from);
                if (it == g_peerIds.end()) return;
                m[1] = it->second;  // never trust the client's id
                if (!wire::RouteClientMessage(m[0], m[2])) {
                    static DWORD said = 0;
                    if (GetTickCount() - said > 5000) said = GetTickCount(), Log("net: player %u sent %s message %u: dropped", m[1], wire::KnownType(m[0]) ? "host-only" : "unknown", m[0]);
                    return;
                }
                const uint8_t to = m[2];
                const bool reliable = true;
                if (m[0] == kBodyHitType) {
                    if (const char* why = CheckClientBodyHit(m[1], to, m.data() + kModHeader, m.size() - kModHeader)) {
                        static wire::RejectLog rejects;
                        uint32_t count = 0;
                        if (rejects.Note(m[1], GetTickCount(), count))
                            Log("net: player %u's hit on player %u refused: %s (%u in the last 5 s)", m[1], to, why, count);
                        return;
                    }
                }
                if (to == kToAll) {
                    Broadcast(m.data(), m.size(), kChanReliable, reliable, from);
                } else if (to != kToHost) {
                    for (auto& kv : g_peerIds)
                        if (kv.second == to) Send(kv.first, m.data(), m.size(), kChanReliable, reliable);
                    return;  // not for the host
                }
            } else if (!wire::ClientAcceptMsg(m[0], m[1])) {
                return;  // a host-only type that the host did not send, or a to-host type
            }
            EnterCriticalSection(&g_lock);
            const bool room = wire::InboxHasRoom(g_inMod.size(), g_inModBytes, m.size());
            if (room) g_inModBytes += m.size(), g_inMod.push_back(std::move(m));
            LeaveCriticalSection(&g_lock);
            if (!room) {  // the game thread has not taken messages for a long while: bounded memory, one line per 5 s
                static wire::RejectLog full;
                uint32_t count = 0;
                if (full.Note(0, GetTickCount(), count)) Log("net: game-thread message queue full: %u message(s) dropped", count);
            }
            break;
        }
    }
}

void SendLocalState() {
    EnterCriticalSection(&g_lock);
    bool valid = g_localValid;
    PlayerState s = g_local;
    uint8_t id = g_status.localId;
    LeaveCriticalSection(&g_lock);
    if (!valid) return;
    StateMsg m;
    m.id = id;
    CopyStr(m.name, sizeof(m.name), WirePlayerName());  // fits: <= 23 bytes
    if (!CopyStr(m.map, sizeof(m.map), s.map)) {
        LogWireSkip("player state map", s.map);
        return;
    }
    m.x = s.location.X; m.y = s.location.Y; m.z = s.location.Z;
    m.pitch = s.rotation.Pitch; m.yaw = s.rotation.Yaw; m.roll = s.rotation.Roll;
    m.physics = s.physics;
    m.vx = s.velocity.X; m.vy = s.velocity.Y; m.vz = s.velocity.Z;
    m.flags = s.flags;
    if (Cfg().netMode == NetMode::Host) {
        return;  // the host's own state goes out in its state batches
    } else if (g_server && g_tr->Connected(g_server)) {
        Send(g_server, &m, sizeof(m), kChanState, false);
    }
}

void Connect() {
    std::string describe;
    g_server = g_tr->Connect(describe);
    SetState("connecting to " + describe);
}

// Net thread exit path: tell peers we are leaving, then free the transport. Only the net thread
// touches the transport.
void TeardownTransport() {
    if (g_tr) {
        g_tr->Close();
        delete g_tr;
        g_tr = nullptr;
    }
    g_server = 0;
    g_peerIds.clear();
    g_peerNames.clear();
    {
        std::lock_guard<std::mutex> lk(g_capsLock);
        g_peerCaps.clear();
    }
    g_batchSent.clear();
    g_peerInfo.clear();
    EnterCriticalSection(&g_lock);
    g_pvpHitAt.clear();
    g_pvpRate.clear();
    memset(g_deadSince, 0, sizeof(g_deadSince));
    LeaveCriticalSection(&g_lock);
    g_pendingSince.clear();
    g_budget.clear();
}

void SetTransportName(const std::string& s) {
    EnterCriticalSection(&g_lock);
    g_status.transport = s;
    LeaveCriticalSection(&g_lock);
}

// Rich presence (steamnet.cpp, game thread): what friends can join through Steam.
void Advertise(bool steam, bool host) {
    if (!steam) return;
    if (host) {
        steamnet::SetAdvertisedHost(steamnet::LocalSteamId(), true, static_cast<uint32_t>(g_peerIds.size()) + 1);
    } else {
        EnterCriticalSection(&g_lock);
        const bool joined = g_status.state.rfind("connected as", 0) == 0;
        const uint32_t players = static_cast<uint32_t>(g_remotes.size()) + 1;
        LeaveCriticalSection(&g_lock);
        steamnet::SetAdvertisedHost(joined ? Cfg().steamHost : 0, false, players);
    }
}

DWORD WINAPI NetThread(LPVOID) {
    const bool host = Cfg().netMode == NetMode::Host;
    bool steam = Cfg().transport == NetTransport::Steam;
    std::string err;
    if (steam) {
        SetState("waiting for Steam");
        std::string why;
        if (!steamnet::WaitReady(&g_stopNet, 60000, why)) {
            if (g_stopNet) return 0;
            Log("steamnet: unavailable (%s); falling back to ENet", why.c_str());
            SetTransportName("enet (Steam unavailable: " + why + ")");
            steam = false;
        } else {
            g_tr = new SteamTransport();
            if (!g_tr->Open(host, err)) {
                Log("steamnet: %s; falling back to ENet", err.c_str());
                SetTransportName("enet (Steam failed: " + err + ")");
                TeardownTransport();
                steam = false;
            } else {
                SetTransportName("steam");
            }
        }
    } else {
        SetTransportName("enet");
    }
    if (!steam) {
        g_tr = new EnetTransport();
        // The port may still be held by a copy that is shutting down (13:24: a second host held
        // 27960 for a few seconds; this host never listened and its guest could not join): retry
        // every 3 s for up to 5 minutes before giving up.
        int tries = 0;
        while (!g_tr->Open(host, err)) {
            if (!host || ++tries > 100) {
                SetState(err);
                TeardownTransport();
                return 0;
            }
            if (tries == 1) Log("net: %s; retrying every 3 s", err.c_str());
            SetState(err + " (retrying)");
            delete g_tr;
            Sleep(3000);
            g_tr = new EnetTransport();
        }
        if (tries) Log("net: listening after %d retries", tries);
    }
    if (host) {
        SetState(steam ? std::string("hosting via Steam (friends can join)")
                       : "hosting on " + Cfg().bindAddress + ":" + std::to_string(Cfg().port));
    } else {
        Connect();
    }

    DWORD lastSend = 0, lastBatch = 0, lastRetry = GetTickCount();
    while (!g_stopNet) {
        NetEvent ev;
        while (g_tr->Service(ev, 5)) {
            switch (ev.kind) {
                case NetEvent::Connect:
                    if (!host) {
                        HelloMsg h;
                        CopyStr(h.name, sizeof(h.name), WirePlayerName());  // fits: <= 23 bytes
                        h.passwordTag = wire::JoinPasswordTag(Cfg().joinPassword);
                        Send(ev.peer, &h, sizeof(h), kChanReliable, true);
                        SetState("connected, handshaking");
                    } else {
                        g_pendingSince[ev.peer] = GetTickCount();
                        Log("net: incoming connection");
                    }
                    break;
                case NetEvent::Receive:
                    if (ev.data) HandlePacket(ev.peer, ev.data, ev.len);
                    break;
                case NetEvent::Disconnect:
                    if (host) g_pendingSince.erase(ev.peer), g_budget.erase(ev.peer), g_batchSent.erase(ev.peer);
                    if (host) {
                        auto it = g_peerIds.find(ev.peer);
                        if (it != g_peerIds.end()) {
                            LeaveMsg l;
                            l.id = it->second;
                            Log("net: player %u left", l.id);
                            perf::NetPeerGone(static_cast<uintptr_t>(ev.peer));
                            RemoveRemote(l.id);
                            g_peerNames.erase(l.id);
                            {
                                std::lock_guard<std::mutex> lk(g_capsLock);
                                g_peerCaps.erase(l.id);
                            }
                            g_peerIds.erase(it);
                            Broadcast(&l, sizeof(l), kChanReliable, true, 0);
                        }
                    } else if (ev.peer == g_server) {
                        g_server = 0;
                        g_peerInfo.clear();
                        EnterCriticalSection(&g_lock);
                        g_remotes.clear();
                        LeaveCriticalSection(&g_lock);
                        if (!g_passwordRefused) SetState("disconnected; retrying");  // else keep the password message
                        lastRetry = GetTickCount();
                    }
                    break;
            }
        }
        DWORD now = GetTickCount();
        if (host)
            for (auto it = g_pendingSince.begin(); it != g_pendingSince.end();) {
                if (now - it->second < kHandshakeMs) { ++it; continue; }
                Log("net: a connection sent no hello in %u s: dropped", kHandshakeMs / 1000);
                g_tr->DisconnectLater(it->first);
                it = g_pendingSince.erase(it);
            }
        if (!host && !g_server && !g_passwordRefused && now - lastRetry > 3000) {
            lastRetry = now;
            Connect();
        }
        {
            std::vector<ModMsg> mods;
            EnterCriticalSection(&g_lock);
            mods.swap(g_outMod);
            LeaveCriticalSection(&g_lock);
            for (auto& m : mods) {
                const int chan = m.reliable ? kChanReliable : kChanState;
                if (host) {
                    const uint8_t to = m.bytes[2];
                    if (m.bytes[0] == kBodyHitType && to != kToAll) {  // the host's own PvP hits count for kill credit
                        wire::BodyHitWire bh;
                        if (wire::ParseBodyHit(m.bytes.data() + kModHeader, m.bytes.size() - kModHeader, bh) && bh.pvp) {
                            EnterCriticalSection(&g_lock);
                            g_pvpHitAt[static_cast<uint16_t>(to)] = GetTickCount();
                            LeaveCriticalSection(&g_lock);
                        }
                    }
                    for (auto& kv : g_peerIds)
                        if (to == kToAll || kv.second == to)
                            Send(kv.first, m.bytes.data(), m.bytes.size(), chan, m.reliable);
                } else if (g_server && g_tr->Connected(g_server)) {
                    Send(g_server, m.bytes.data(), m.bytes.size(), chan, m.reliable);
                }
            }
        }
        if (host && now - lastBatch >= kStateBatchTickMs) {
            lastBatch = now;
            SendStateBatches();
        }
        if (now - lastSend >= kSendIntervalMs) {
            lastSend = now;
            SendLocalState();
            const bool up = g_server && g_tr->Connected(g_server);
            const uint32_t rtt = (!host && g_server) ? g_tr->RttMs(g_server) : 0;
            EnterCriticalSection(&g_lock);
            g_status.peers = host ? static_cast<uint32_t>(g_peerIds.size()) : (up ? 1u : 0u);
            g_status.pingMs = rtt;
            LeaveCriticalSection(&g_lock);
            static DWORD lastAdvertise = 0;
            if (now - lastAdvertise >= 1000) {
                lastAdvertise = now;
                Advertise(steam, host);
            }
        }
    }
    TeardownTransport();
    Log("net: network thread stopped");
    return 0;
}
}  // namespace

void RegisterMsgHandler(uint8_t type, MsgHandler handler) {
    if (type >= kModuleMsgFirst) g_handlers[type] = handler;
    // Startup only: a handled type in no wire_policy list is dropped by every receiver (coop_tests catches it too).
    if (!wire::KnownType(type)) Log("net: BUG: message type %u has a handler but no route in wire_policy.cpp", type);
}

void LogWireSkip(const char* what, size_t bytes) {
    static unsigned n = 0;
    if (n++ % 50 == 0) {
        if (bytes) Log("net: %s (%u bytes) does not fit its wire field: not sent (%u so far)", what ? what : "string", static_cast<unsigned>(bytes), n);
        else Log("net: a string in %s does not fit its wire field: not sent (%u so far)", what ? what : "a message", n);
    }
}

void SendMsg(uint8_t type, const void* payload, size_t len, uint8_t to, bool reliable) {
    if (type < kModuleMsgFirst || Cfg().netMode == NetMode::Off) return;
    if (len > kMaxModPayload) {
        static unsigned n = 0;
        if (n++ % 50 == 0) Log("net: message type %u of %u bytes is over the payload limit: not sent (%u so far)", type, static_cast<unsigned>(len), n);
        return;
    }
    ModMsg m;
    m.reliable = reliable;
    m.bytes.resize(kModHeader + len);
    m.bytes[0] = type;
    m.bytes[2] = to;
    if (len) memcpy(m.bytes.data() + kModHeader, payload, len);
    EnterCriticalSection(&g_lock);
    m.bytes[1] = g_status.localId;
    g_outMod.push_back(std::move(m));
    LeaveCriticalSection(&g_lock);
}

// A module message handler, guarded: a fault in one message's handling is logged (once per type every 5 s, with a
// count) and that message is dropped; the game keeps running. No C++ objects here (__try).
static void CallHandlerGuarded(MsgHandler h, uint8_t type, uint8_t from, const uint8_t* d, size_t n) {
    const int depth = ScriptHookSuppressDepth();
    __try {
        h(from, d, n);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        RestoreScriptHookSuppress(depth);
        static wire::RejectLog faults;
        uint32_t k = 0;
        if (faults.Note(type, GetTickCount(), k)) Log("net: handler for message type %u from player %u faulted (%u); message dropped", type, from, k);
    }
}

void PumpNetMessages() {
    std::vector<std::vector<uint8_t>> in;
    EnterCriticalSection(&g_lock);
    in.swap(g_inMod);
    g_inModBytes = 0;
    LeaveCriticalSection(&g_lock);
    for (auto& m : in) {
        MsgHandler h = g_handlers[m[0]];
        if (h) {
            wire::g_lookupPeer = m[1];  // world lookups in the handler count against this sender (wire_policy.h)
            CallHandlerGuarded(h, m[0], m[1], m.data() + kModHeader, m.size() - kModHeader);
            wire::g_lookupPeer = 0xFF;
        } else {
            static wire::RejectLog unknown;  // keyed by type: one line per type per 5 s, with the count
            uint32_t count = 0;
            if (unknown.Note(m[0], GetTickCount(), count)) Log("net: no handler for message type %u (%u)", m[0], count);
        }
    }
}

void LogNetStats() {
    static DWORD t0 = GetTickCount();
    static std::map<PeerId, NetCount> last;
    static uint64_t lastOut[256] = {}, lastIn[256] = {};
    const DWORD now = GetTickCount();
    const double s = (now - t0) / 1000.0;
    if (s < 1.0 || !g_lockReady) return;
    t0 = now;
    EnterCriticalSection(&g_lock);
    std::map<PeerId, NetCount> cur = g_netPeer;
    uint64_t out[256], in[256];
    memcpy(out, g_typeOut, sizeof(out));
    memcpy(in, g_typeIn, sizeof(in));
    LeaveCriticalSection(&g_lock);
    double totO = 0, totI = 0;
    std::string per;
    for (auto& kv : cur) {
        const NetCount& p = last[kv.first];
        const double o = (kv.second.outB - p.outB) / 1024.0 / s, i = (kv.second.inB - p.inB) / 1024.0 / s;
        if (o <= 0.0 && i <= 0.0) continue;
        totO += o, totI += i;
        char b[96];
        snprintf(b, sizeof(b), " p%d out %.1f in %.1f (%.0f/%.0f pkt/s);", kv.second.player, o, i,
                 (kv.second.outP - p.outP) / s, (kv.second.inP - p.inP) / s);
        per += b;
    }
    // The three biggest message types each way.
    std::string top;
    for (int dir = 0; dir < 2; ++dir) {
        uint64_t* a = dir ? in : out;
        uint64_t* l = dir ? lastIn : lastOut;
        std::vector<std::pair<uint64_t, int>> v;
        for (int t = 0; t < 256; ++t)
            if (a[t] > l[t]) v.push_back({a[t] - l[t], t});
        std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.first > y.first; });
        top += dir ? " | in:" : " | out:";
        for (size_t k = 0; k < v.size() && k < 3; ++k) {
            char b[48];
            snprintf(b, sizeof(b), " %d=%.1f", v[k].second, v[k].first / 1024.0 / s);
            top += b;
        }
    }
    Log("net stats over %.0f s: total out %.1f kB/s in %.1f kB/s;%s%s", s, totO, totI, per.c_str(), top.c_str());
    last = cur;
    memcpy(lastOut, out, sizeof(out));
    memcpy(lastIn, in, sizeof(in));
}

void SetJoinLimit(int players) {
    if (players < 1) players = 1;
    if (players > kMaxSessionPlayers) players = kMaxSessionPlayers;
    InterlockedExchange(&g_joinLimit, players);
}
int JoinLimit() { return static_cast<int>(g_joinLimit); }
void SetJoinRequiredCaps(uint32_t caps) { InterlockedExchange(&g_joinCaps, static_cast<LONG>(caps & wire::kKnownCaps)); }
std::vector<uint8_t> PlayersLackingCaps(uint32_t need) {
    std::vector<uint8_t> out;
    std::lock_guard<std::mutex> lk(g_capsLock);
    for (auto& kv : g_peerCaps)
        if (!wire::CapsSatisfy(kv.second, need)) out.push_back(kv.first);
    return out;
}

bool NetSawPvpHit(uint8_t attacker, uint8_t victim, uint32_t withinMs) {
    if (!g_lockReady) return false;
    EnterCriticalSection(&g_lock);
    auto it = g_pvpHitAt.find(static_cast<uint16_t>(attacker << 8 | victim));
    const bool seen = it != g_pvpHitAt.end() && GetTickCount() - it->second <= withinMs;
    LeaveCriticalSection(&g_lock);
    return seen;
}
bool NetTakePvpHit(uint8_t attacker, uint8_t victim, uint32_t withinMs) {
    if (!g_lockReady) return false;
    EnterCriticalSection(&g_lock);
    const bool ok = wire::TakeKillCredit(g_pvpHitAt, static_cast<uint16_t>(attacker << 8 | victim), GetTickCount(), withinMs);
    LeaveCriticalSection(&g_lock);
    return ok;
}

bool IsHost() { return Cfg().netMode != NetMode::Join; }

bool IsNetActive() {
    if (Cfg().netMode == NetMode::Host) return true;
    if (Cfg().netMode == NetMode::Off) return false;
    EnterCriticalSection(&g_lock);
    bool c = g_status.state.rfind("connected as", 0) == 0;
    LeaveCriticalSection(&g_lock);
    return c;
}

uint8_t LocalPlayerId() {
    EnterCriticalSection(&g_lock);
    uint8_t id = g_status.localId;
    LeaveCriticalSection(&g_lock);
    return id;
}

void StartNet() {
    if (!g_lockReady) {
        InitializeCriticalSection(&g_lock);
        g_lockReady = true;
    }
    EnterCriticalSection(&g_lock);
    g_status.mode = Cfg().netMode == NetMode::Host ? "host" : Cfg().netMode == NetMode::Join ? "join" : "off";
    g_status.state = "off";
    g_status.name = WirePlayerName();
    g_status.transport = Cfg().transport == NetTransport::Steam ? "steam" : "enet";
    LeaveCriticalSection(&g_lock);
    if (Cfg().netMode == NetMode::Off) return;
    InterlockedExchange(&g_stopNet, 0);
    g_passwordRefused = false;
    if (Cfg().friendsOnly && Cfg().netMode == NetMode::Host && Cfg().transport != NetTransport::Steam)
        Log("net: FriendsOnly works with the Steam transport only ([Net] Transport=steam); direct (ENet) joins use [Net] Password");
    g_netThread = CreateThread(nullptr, 0, NetThread, nullptr, 0, nullptr);
}

bool StopNet() {
    if (!g_lockReady) return true;
    if (g_netThread) {
        InterlockedExchange(&g_stopNet, 1);
        // The loop services ENet in 5 ms slices, so it notices the flag quickly.
        if (WaitForSingleObject(g_netThread, 3000) != WAIT_OBJECT_0) {
            Log("net: network thread did not stop within 3 s; not restarting");
            return false;
        }
        CloseHandle(g_netThread);
        g_netThread = nullptr;
    }
    EnterCriticalSection(&g_lock);
    g_remotes.clear();
    g_outMod.clear();
    g_inMod.clear();
    g_inModBytes = 0;
    g_status.mode = "off";
    g_status.state = "off";
    g_status.localId = 0;
    g_status.peers = 0;
    g_status.pingMs = 0;
    LeaveCriticalSection(&g_lock);
    MutableCfg().netMode = NetMode::Off;
    Log("net: stopped (runtime)");
    return true;
}

namespace {
bool g_haveNextPassword = false;
std::string g_nextPassword;
}  // namespace
void SetNextNetPassword(const std::string& password) {
    g_nextPassword = password;
    g_haveNextPassword = true;
}

bool StartNetRuntime(NetMode mode, const std::string& address, int port, const std::string& name) {
    return StartNetRuntimeTransport(mode, Cfg().transport, 0, address, port, name);
}

bool StartNetRuntimeTransport(NetMode mode, NetTransport transport, uint64_t steamHost, const std::string& address,
                              int port, const std::string& name) {
    if (!StopNet()) return false;
    Config& c = MutableCfg();  // net thread is stopped: safe to change
    c.netMode = mode;
    c.transport = transport;
    if (steamHost) c.steamHost = steamHost;
    if (!address.empty()) c.address = address;
    if (port > 0 && port < 65536) c.port = port;
    if (!name.empty()) c.playerName = name;
    if (g_haveNextPassword) c.joinPassword = g_nextPassword, g_haveNextPassword = false;
    LogAddAddressSecret(c.address);  // log privacy: a typed host name shows as lan / host (log.h)
    Log("net: runtime start mode=%s transport=%s address=%s port=%d name=%s",
        mode == NetMode::Host ? "host" : mode == NetMode::Join ? "join" : "off",
        transport == NetTransport::Steam ? "steam" : "enet", LogAddress(c.address).c_str(), c.port, c.playerName.c_str());
    StartNet();
    return true;
}

void PublishLocalState(const PlayerState& s) {
    EnterCriticalSection(&g_lock);
    g_local = s;
    g_localValid = true;
    ++g_localSeq;
    NoteDead(0, (s.flags & kPlayerDead) != 0);
    LeaveCriticalSection(&g_lock);
}

std::vector<PlayerState> RemotePlayers() {
    std::vector<PlayerState> out;
    DWORD now = GetTickCount();
    const double rt = NowMs() - kInterpDelayMs;
    EnterCriticalSection(&g_lock);
    for (auto& kv : g_remotes) {
        if (kv.second.history.empty()) continue;
        PlayerState s = Interpolate(kv.second.history, rt);
        s.ageMs = now - kv.second.lastTick;
        out.push_back(s);
    }
    LeaveCriticalSection(&g_lock);
    return out;
}

NetStatus GetNetStatus() {
    EnterCriticalSection(&g_lock);
    NetStatus s = g_status;
    LeaveCriticalSection(&g_lock);
    return s;
}
}  // namespace coop
