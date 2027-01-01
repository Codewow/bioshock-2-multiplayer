#include "modewire.h"

#include <cmath>
#include <algorithm>
#include <cstring>
#include <deque>

namespace coop {
namespace {
bool SaneCoord(float v) { return std::isfinite(v) && std::fabs(v) < 1e6f; }
}  // namespace

size_t HackHoldWriteState(uint16_t roundId, const HhWireEntry* e, int n, uint8_t* out, size_t cap) {
    if (n < 0 || n > kHhMaxMachines) return 0;
    const size_t need = 5 + static_cast<size_t>(n) * 15;
    if (!out || cap < need) return 0;
    out[0] = kHhWire;
    out[1] = kHhKindState;
    memcpy(out + 2, &roundId, 2);
    out[4] = static_cast<uint8_t>(n);
    uint8_t* p = out + 5;
    for (int i = 0; i < n; ++i) {
        p[0] = e[i].kind;
        p[1] = e[i].owner;
        p[2] = e[i].flags;
        memcpy(p + 3, &e[i].x, 4);
        memcpy(p + 7, &e[i].y, 4);
        memcpy(p + 11, &e[i].z, 4);
        p += 15;
    }
    return need;
}

int HackHoldParseState(const uint8_t* data, size_t len, uint16_t* roundId, HhWireEntry* out, int max) {
    if (!data || len < 5 || data[0] != kHhWire || data[1] != kHhKindState) return -1;
    const int n = data[4];
    if (n > kHhMaxMachines || len != 5 + static_cast<size_t>(n) * 15) return -1;
    if (roundId) memcpy(roundId, data + 2, 2);
    const uint8_t* p = data + 5;
    int got = 0;
    for (int i = 0; i < n; ++i, p += 15) {
        HhWireEntry e{};
        e.kind = p[0];
        e.owner = p[1];
        e.flags = p[2];
        memcpy(&e.x, p + 3, 4);
        memcpy(&e.y, p + 7, 4);
        memcpy(&e.z, p + 11, 4);
        if (e.kind >= kHhKinds || (e.owner > 1 && e.owner != 0xFF) || (e.flags & ~kHhFlagCapturing) || !SaneCoord(e.x) ||
            !SaneCoord(e.y) || !SaneCoord(e.z))
            return -1;
        if (got < max && out) out[got] = e;
        ++got;
    }
    return got < max ? got : max;
}

size_t HackHoldWritePaths(uint16_t roundId, const char* const* paths, int first, int count, uint8_t* out, size_t cap,
                          int* written) {
    if (written) *written = 0;
    if (!out || cap < 6 || first < 0 || count < 0 || first + count > kHhMaxMachines) return 0;
    out[0] = kHhWire;
    out[1] = kHhKindPaths;
    memcpy(out + 2, &roundId, 2);
    out[5] = static_cast<uint8_t>(first);
    size_t at = 6;
    int n = 0;
    for (int i = 0; i < count; ++i) {
        const char* s = paths[first + i] ? paths[first + i] : "";
        size_t l = strlen(s);
        if (l > kHhMaxPath) l = 0;  // never a cut path: one that does not fit goes empty
        if (at + 1 + l > cap) break;
        out[at] = static_cast<uint8_t>(l);
        memcpy(out + at + 1, s, l);
        at += 1 + l;
        ++n;
    }
    out[4] = static_cast<uint8_t>(n);
    if (written) *written = n;
    return at;
}

int HackHoldParsePaths(const uint8_t* data, size_t len, uint16_t* roundId, HhPathFn cb, void* ctx) {
    if (!data || len < 6 || data[0] != kHhWire || data[1] != kHhKindPaths) return -1;
    const int n = data[4], first = data[5];
    if (first + n > kHhMaxMachines) return -1;
    if (roundId) memcpy(roundId, data + 2, 2);
    size_t at = 6;
    for (int i = 0; i < n; ++i) {
        if (at >= len) return -1;
        const size_t l = data[at];
        if (l > kHhMaxPath || at + 1 + l > len) return -1;
        for (size_t k = 0; k < l; ++k) {  // object paths: letters, digits, . _ -
            const unsigned char c = data[at + 1 + k];
            if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '.' || c == '_' ||
                  c == '-'))
                return -1;
        }
        at += 1 + l;
    }
    if (at != len) return -1;
    at = 6;
    for (int i = 0; i < n; ++i) {
        const size_t l = data[at];
        if (cb) cb(ctx, first + i, reinterpret_cast<const char*>(data + at + 1), l);
        at += 1 + l;
    }
    return n;
}

bool HackHoldPlausibleHack(float distance, bool hackerDead, uint32_t msSinceLastHack) {
    if (hackerDead) return false;
    if (!std::isfinite(distance) || distance < 0.f || distance > kHhHackReach) return false;
    return msSinceLastHack >= kHhMinHackGapMs;
}

void HackHoldPoints(const uint8_t* owners, int n, int perMachine, int points[2]) {
    points[0] = points[1] = 0;
    for (int i = 0; i < n; ++i)
        if (owners[i] <= 1) points[owners[i]] += perMachine;
}

size_t HackHoldWriteClaim(const HhClaim& c, uint8_t* out, size_t cap) {
    if (!out || cap < 4 || c.index >= kHhMaxMachines) return 0;
    out[0] = kHhWire;
    memcpy(out + 1, &c.roundId, 2);
    out[3] = c.index;
    return 4;
}
bool HackHoldParseClaim(const uint8_t* data, size_t len, HhClaim* out) {
    if (!data || !out || len != 4 || data[0] != kHhWire || data[3] >= kHhMaxMachines) return false;
    HhClaim c;
    memcpy(&c.roundId, data + 1, 2);
    c.index = data[3];
    *out = c;
    return true;
}

namespace {
bool PathCharOk(char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' ||
           ch == '-';
}
}  // namespace

size_t EscortWrite(const EsWire& w, uint8_t* out, size_t cap) {
    size_t pl = strnlen(w.path, kEsMaxPath + 1);
    if (pl > kEsMaxPath) pl = kEsMaxPath;
    const size_t need = kEsFixed + pl;
    if (!out || cap < need) return 0;
    out[0] = kEsWire;
    out[1] = w.mode;
    memcpy(out + 2, &w.roundId, 2);
    out[4] = w.phase;
    out[5] = w.hpPct;
    out[6] = w.stop;
    out[7] = w.stops;
    out[8] = w.pushTeam;
    memcpy(out + 9, &w.progress, 4);
    const float v[6] = {w.sx, w.sy, w.sz, w.gx, w.gy, w.gz};
    memcpy(out + 13, v, 24);
    out[37] = static_cast<uint8_t>(pl);
    memcpy(out + 38, w.path, pl);
    return need;
}

bool EscortParse(const uint8_t* d, size_t len, EsWire* out) {
    if (!d || !out || len < kEsFixed || d[0] != kEsWire) return false;
    const size_t pl = d[37];
    if (pl > kEsMaxPath || len != kEsFixed + pl) return false;
    EsWire w;
    w.mode = d[1];
    memcpy(&w.roundId, d + 2, 2);
    w.phase = d[4];
    w.hpPct = d[5];
    w.stop = d[6];
    w.stops = d[7];
    w.pushTeam = d[8];
    memcpy(&w.progress, d + 9, 4);
    float v[6];
    memcpy(v, d + 13, 24);
    if (w.mode > kEsModeTug || w.phase >= kEsPhases || w.hpPct > 100 || w.stops > kEsMaxStops || w.stop > w.stops ||
        (w.pushTeam > 1 && w.pushTeam != 0xFF) || !std::isfinite(w.progress) || w.progress < -1.f || w.progress > 1.f)
        return false;
    for (float f : v)
        if (!SaneCoord(f)) return false;
    for (size_t i = 0; i < pl; ++i)
        if (!PathCharOk(static_cast<char>(d[38 + i]))) return false;
    w.sx = v[0], w.sy = v[1], w.sz = v[2], w.gx = v[3], w.gy = v[4], w.gz = v[5];
    memcpy(w.path, d + 38, pl);
    w.path[pl] = 0;
    *out = w;
    return true;
}

float TugStep(float progress, uint8_t team, float dt, float rate) {
    if (!std::isfinite(progress)) progress = 0.f;
    if (team <= 1 && dt > 0.f && rate > 0.f) progress += (team == 0 ? 1.f : -1.f) * rate * dt;
    return progress < -1.f ? -1.f : progress > 1.f ? 1.f : progress;
}

int EscortPickStops(const float* pts, int n, const float start[3], int want, float minGap, float maxGap, int* out) {
    if (!pts || !out || n <= 0 || want <= 0) return 0;
    if (want > kEsMaxStops) want = kEsMaxStops;
    auto d2 = [&](int i, const float* p) {
        const float dx = pts[i * 3] - p[0], dy = pts[i * 3 + 1] - p[1], dz = pts[i * 3 + 2] - p[2];
        return dx * dx + dy * dy + dz * dz;
    };
    int cur = 0;
    for (int i = 1; i < n; ++i)
        if (d2(i, start) < d2(cur, start)) cur = i;
    int got = 0;
    out[got++] = cur;
    while (got < want) {
        int best = -1;
        float bestD = -1.f;
        for (int i = 0; i < n; ++i) {
            bool used = false;
            for (int k = 0; k < got; ++k) used |= out[k] == i;
            if (used) continue;
            const float d = d2(i, pts + cur * 3);
            if (d < minGap * minGap || d > maxGap * maxGap || d <= bestD) continue;
            bestD = d;
            best = i;
        }
        if (best < 0) break;
        out[got++] = best;
        cur = best;
    }
    return got;
}
std::vector<int> LinkPath(const std::vector<std::vector<int>>& links, int from, int to) {
    std::vector<int> out;
    const int n = static_cast<int>(links.size());
    if (from < 0 || to < 0 || from >= n || to >= n) return out;
    std::vector<int> prev(links.size(), -2);
    std::deque<int> q{from};
    prev[from] = -1;
    while (!q.empty() && prev[to] == -2) {
        const int v = q.front();
        q.pop_front();
        for (int w : links[v])
            if (w >= 0 && w < n && prev[w] == -2) prev[w] = v, q.push_back(w);
    }
    if (prev[to] == -2) return out;
    for (int v = to; v >= 0; v = prev[v]) out.push_back(v);
    std::reverse(out.begin(), out.end());
    return out;
}
size_t RolesWrite(const RoWire& w, uint8_t* out, size_t cap) {
    const size_t len = 5u + w.n;
    if (!out || w.n > kRoMaxIds || cap < len || w.mode > kRoInfect) return 0;
    out[0] = kRoWire;
    out[1] = w.mode;
    memcpy(out + 2, &w.roundId, 2);
    out[4] = w.n;
    memcpy(out + 5, w.ids, w.n);
    return len;
}
bool RolesParse(const uint8_t* data, size_t len, RoWire* out) {
    if (!data || !out || len < 5 || data[0] != kRoWire || data[1] > kRoInfect) return false;
    const uint8_t n = data[4];
    if (n > kRoMaxIds || len != 5u + n || (data[1] == kRoJugg && n > 1)) return false;
    RoWire w;
    w.mode = data[1];
    memcpy(&w.roundId, data + 2, 2);
    w.n = n;
    for (uint8_t i = 0; i < n; ++i) {
        for (uint8_t j = 0; j < i; ++j)
            if (data[5 + j] == data[5 + i]) return false;  // duplicate id
        w.ids[i] = data[5 + i];
    }
    *out = w;
    return true;
}
size_t RolesWriteDamage(const RoDamage& d, uint8_t* out, size_t cap) {
    if (!out || cap < 6) return 0;
    out[0] = kRoWire;
    memcpy(out + 1, &d.roundId, 2);
    out[3] = d.attacker;
    memcpy(out + 4, &d.amount, 2);
    return 6;
}
bool RolesParseDamage(const uint8_t* data, size_t len, RoDamage* out) {
    if (!data || !out || len != 6 || data[0] != kRoWire) return false;
    RoDamage d;
    memcpy(&d.roundId, data + 1, 2);
    d.attacker = data[3];
    memcpy(&d.amount, data + 4, 2);
    if (d.amount == 0 || d.amount > 400) return false;
    *out = d;
    return true;
}
}  // namespace coop
