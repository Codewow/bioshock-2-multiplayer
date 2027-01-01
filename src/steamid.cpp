// Pure parts of the Steam transport (steamnet.h): SteamID text, the rich presence connect string and the host's
// accept rule. No Steam, engine or Windows calls, so the offline tests link this file alone.
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "steamnet.h"

namespace coop {
namespace steamnet {
std::string SteamIdString(uint64_t id) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(id));
    return buf;
}

bool ParseSteamId(const char* s, uint64_t& id) {
    if (!s) return false;
    while (*s == ' ') ++s;
    if (*s < '0' || *s > '9') return false;  // strtoull would take a sign or "0x"
    char* end = nullptr;
    const unsigned long long v = strtoull(s, &end, 10);
    if (end == s) return false;
    while (end && *end == ' ') ++end;
    if (end && *end) return false;
    // Public universe (1), individual account (type 1), desktop instance (1): 0x011000010xxxxxxx.
    if ((v >> 56) != 1 || ((v >> 52) & 0xF) != 1 || (v & 0xFFFFFFFFull) == 0) return false;
    id = v;
    return true;
}

std::string ConnectStringFor(uint64_t hostId) { return "-coopjoinsteam=" + SteamIdString(hostId); }

bool ParseConnectString(const char* s, uint64_t& hostId) {
    if (!s) return false;
    const char* k = strstr(s, "coopjoinsteam=");
    if (!k) return false;
    char num[32] = {};
    k += 14;
    size_t i = 0;
    for (; i + 1 < sizeof(num) && k[i] >= '0' && k[i] <= '9'; ++i) num[i] = k[i];
    if (k[i] >= '0' && k[i] <= '9') return false;  // longer than any SteamID
    return ParseSteamId(num, hostId);
}

AcceptVerdict DecideAccept(int incoming, int maxPeers, bool friendsOnly, uint64_t remoteId, bool isFriend) {
    if (incoming >= maxPeers) return AcceptVerdict::Full;
    if (friendsOnly && (!remoteId || !isFriend)) return AcceptVerdict::NotFriend;
    return AcceptVerdict::Accept;
}
}  // namespace steamnet
}  // namespace coop
