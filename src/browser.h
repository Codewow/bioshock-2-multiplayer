#pragma once
// In-game server list, BioShock 2 glue around the game-agnostic serverlist core and backends (ported from the
// BioShock 1 mod, docs/server-list.md there; BS2 notes in docs/port-from-bs1.md).
//
// Host side: while this copy hosts, its match is listed at the chosen visibility ([Browser] Listing):
//   off      nothing is listed anywhere
//   friends  (default) a friends-only Steam lobby (Steam-hosted games, [Net] Transport=steam) + LAN discovery
//   public   public Steam lobby + LAN + the master server when [Browser] MasterUrl is set (https)
// Client side: the "Server list" page of the F10 menu queries every backend, merges, filters and sorts the rows and
// joins through the normal join path (direct ENet address:port from LAN/master, or the host's SteamID over the Steam
// relay for a Steam-hosted game).
// Settings: coop.ini [Browser] Listing, ServerName, MaxPlayers, Lan, LanPort, MasterUrl, Region. Game tag "bs2".
#include <cstdint>
#include <string>
#include <vector>

#include "serverlist.h"

namespace coop {
// Game thread (StartSession): reads [Browser] and creates the backends.
void StartBrowser();
// Game thread, every frame (UpdateMenu): listing, queries, backend ticks.
void BrowserFrame();
// "!browser status|refresh|list|listing off|friends|public" (testing aid). False if not ours.
bool BrowserCommand(const char* line);

struct BrowserJoin {
    bool steam = false;      // Steam-hosted: join steamHost through the relay (address unused)
    uint64_t steamHost = 0;
    std::string address;  // direct join (from the LAN reply or the master list)
    int port = 0;
    bool password = false;  // the host asks for a join password (the menu asks for it first)
};
// ---- render thread (inside the F10 menu window) ----
// The Server list page. True when the player pressed Join on a row (out filled).
bool DrawServerListPage(BrowserJoin* out);
// Host block: "List this match: Off / Friends + LAN / Public" + backend states.
void DrawListingOptions();
// ---- any thread ----
std::vector<serverlist::ServerEntry> BrowserRowsSnapshot(bool* running);
void BrowserRequestRefresh();
}  // namespace coop
