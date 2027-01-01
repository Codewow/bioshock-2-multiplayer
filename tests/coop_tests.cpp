// Offline tests (no game process): the receive-side rules and pure helpers in src/wire_policy.
//   cmake --build build --target coop_tests && build\coop_tests.exe
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

#include "../src/log.h"
#include "../src/wire_policy.h"
#include "../src/player_cap.h"
#include "../src/statebatch.h"
#include "../src/serverlist.h"
#include "../src/steamnet.h"
#include "../src/modewire.h"
#include "../src/input_standin.h"
#include "../src/wire_str.h"
#include <initguid.h>  // this file only: defines the dinput.h IIDs to check ours against
#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>

namespace {
int g_fail = 0, g_pass = 0;
void Check(bool ok, const char* what) {
    if (ok) ++g_pass;
    else ++g_fail, printf("FAIL %s\n", what);
}
void Expect(const std::string& in, const std::string& want) {
    const std::string got = coop::LogSanitize(in);
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        printf("FAIL sanitize\n  in:   %s\n  want: %s\n  got:  %s\n", in.c_str(), want.c_str(), got.c_str());
    }
}
void ExpectAddr(const std::string& in, const std::string& want) {
    const std::string got = coop::LogAddress(in);
    if (got == want) {
        ++g_pass;
    } else {
        ++g_fail;
        printf("FAIL address '%s': want '%s' got '%s'\n", in.c_str(), want.c_str(), got.c_str());
    }
}

void SanitizeTests() {
    // A fake user environment first (the shell folders stay off in the tests: LogSanitizeShellFolders is not called),
    // so the results do not depend on the PC the tests run on.
    SetEnvironmentVariableW(L"USERNAME", L"Zorblaxq");
    SetEnvironmentVariableW(L"USERDOMAIN", L"QXDESK7");
    SetEnvironmentVariableW(L"USERPROFILE", L"C:\\Users\\Zorblaxq");
    SetEnvironmentVariableW(L"LOCALAPPDATA", L"C:\\Users\\Zorblaxq\\AppData\\Local");
    SetEnvironmentVariableW(L"APPDATA", L"C:\\Users\\Zorblaxq\\AppData\\Roaming");
    SetEnvironmentVariableW(L"OneDrive", L"C:\\Users\\Zorblaxq\\OneDrive");
    SetEnvironmentVariableW(L"TMP", L"C:\\Users\\Zorblaxq\\AppData\\Local\\Temp");
    SetEnvironmentVariableW(L"TEMP", L"C:\\Users\\Zorblaxq\\AppData\\Local\\Temp");
    coop::LogSanitizeInit();
    // BS2: folders, names, control characters
    Expect("save C:\\Users\\Zorblaxq\\OneDrive\\Documents\\x.sav", "save <onedrive>\\Documents\\x.sav");
    Expect("profile c:/users/zorblaxq/AppData/Local/BS2/coop", "profile <appdata>\\Local/BS2/coop");
    Expect("tmp C:\\Users\\Zorblaxq\\AppData\\Local\\Temp\\a.txt", "tmp <temp>\\a.txt");
    Expect("home C:\\Users\\Zorblaxq\\Desktop", "home <home>\\Desktop");
    Expect("user Zorblaxq joined, zorblaxq too", "user <user> joined, <user> too");
    Expect("Zorblaxqs is another word", "Zorblaxqs is another word");
    Expect("machine QXDESK7 up", "machine <pc> up");
    Expect("a\x1b[31mb\r\nc", "a [31mb  c");
    Expect("bad \xff byte", "bad \\xFF byte");
    {
        wchar_t pc[MAX_COMPUTERNAME_LENGTH + 1];
        DWORD n = MAX_COMPUTERNAME_LENGTH + 1;
        if (GetComputerNameW(pc, &n) && n >= 2) {
            std::string name;
            for (DWORD i = 0; i < n; ++i) name += static_cast<char>(pc[i] < 128 ? pc[i] : '?');
            Check(coop::LogSanitize("on " + name + " now").find(name) == std::string::npos, "this PC's name never reaches a log");
        }
    }
    // IPv4 (unchanged behaviour)
    Expect("connect 192.168.1.5:27960", "connect lan:27960");
    Expect("peer 203.0.113.7 port 1", "peer x.x.x.x port 1");
    Expect("bind 0.0.0.0 and 127.0.0.1", "bind 0.0.0.0 and local");
    Expect("version 1.2.3.4.5 build", "version 1.2.3.4.5 build");
    // IPv6
    Expect("listen [::1]:27960", "listen [local]:27960");
    Expect("peer fe80::1c2b:3cff:fe4d:5e6f%12 up", "peer lan%12 up");
    Expect("peer fd12:3456:789a::1 up", "peer lan up");
    Expect("relay 2001:db8::8a2e:370:7334, ok", "relay x:x::x, ok");
    Expect("full 2001:0db8:85a3:0000:0000:8a2e:0370:7334.", "full x:x::x.");
    Expect("mapped ::ffff:203.0.113.8 and ::ffff:192.168.123.45", "mapped x.x.x.x and lan");
    Expect("any :: here", "any :: here");
    Expect("ADDR=[2a02:8070:1234:5678::42]:27015", "ADDR=[x:x::x]:27015");
    // Not addresses
    Expect("coop::Foo::Bar() and std::string", "coop::Foo::Bar() and std::string");
    Expect("at 12:34:56.789 UTC, 10:30", "at 12:34:56.789 UTC, 10:30");
    Expect("Engine::Add(dead, beef) cafe:babe", "Engine::Add(dead, beef) cafe:babe");
    Expect("ratio 3:2 and 1:2:3", "ratio 3:2 and 1:2:3");
    // SteamIDs
    Expect("steamid 76561190000000001 left", "steamid <steamid> left");
    Expect("conn [U:1:51234567] closed", "conn <steamid> closed");
    Expect("[G:1:123] [A:1:4567:890] [U:1:]", "<steamid> <steamid> [U:1:]");
    Expect("legacy STEAM_0:1:2345678 x", "legacy <steamid> x");
    coop::LogAddSecret("51239999", "<steamid>");
    Expect("account 51239999 / 512399990 / x51239999", "account <steamid> / 512399990 / x51239999");
    // Host names typed as the join address
    ExpectAddr("localhost", "local");
    ExpectAddr("127.0.0.1", "local");
    ExpectAddr("192.168.123.46", "lan");
    ExpectAddr("203.0.113.7", "x.x.x.x");
    ExpectAddr("0.0.0.0", "0.0.0.0");
    ExpectAddr("[::1]", "local");
    ExpectAddr("2001:db8::1", "x:x::x");
    ExpectAddr("gamingrig", "lan");
    ExpectAddr("gamingrig.local", "lan");
    ExpectAddr("play.example-friend.net", "host");
    ExpectAddr("", "");
    coop::LogAddAddressSecret("play.example-friend.net");
    coop::LogAddAddressSecret("gamingrig");
    coop::LogAddAddressSecret("server");  // generic word: never registered
    Expect("enet: connecting to play.example-friend.net:27960 failed", "enet: connecting to host:27960 failed");
    Expect("join gamingrig, the server", "join lan, the server");
    // Long lines: the sanitizer itself has no length limit (log.cpp cuts after it).
    std::string longIn(1500, 'a');
    longIn += " 203.0.113.7";
    Check(coop::LogSanitize(longIn) == std::string(1500, 'a') + " x.x.x.x", "long line sanitized past 1024");
}


void PacketTests() {
    Check(!wire::PacketLenOk(0), "empty packet refused");
    Check(wire::PacketLenOk(1), "1-byte packet taken");
    Check(wire::PacketLenOk(wire::kMaxPacket), "largest module message taken");
    Check(!wire::PacketLenOk(wire::kMaxPacket + 1), "packet over the cap refused");
    Check(!wire::PacketLenOk(32u << 20), "32 MB packet refused");
}

// Route table guard (2026-12-29): every module message id the sources declare ("kMsg<Name> = N", constexpr or enum,
// comma lists included) is in a wire_policy list, every listed id is declared somewhere, no id is declared twice, and
// every RegisterMsgHandler argument is a declared id. A declared id in no list is dropped by every receiver.
std::string StripLineComments(const std::string& text) {
    std::string r;
    r.reserve(text.size());
    bool comment = false;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\n') comment = false;
        else if (!comment && text[i] == '/' && i + 1 < text.size() && text[i + 1] == '/') comment = true;
        if (!comment) r += text[i];
    }
    return r;
}
void RouteTableTests() {
    using namespace wire;
    namespace fs = std::filesystem;
    const std::regex decl(R"(\b(kMsg[A-Za-z0-9_]+)\s*=\s*([0-9]+)\b)");
    const std::regex reg(R"(RegisterMsgHandler\(\s*([A-Za-z0-9_]+)\s*,)");
    std::map<int, std::string> ids;                        // id -> "name (file)"
    std::map<std::string, std::map<std::string, int>> byFile;  // file -> name -> id
    std::vector<std::pair<std::string, std::string>> handlers;  // file, argument
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(COOP_SRC_DIR, ec)) {
        const std::string ext = e.path().extension().string(), file = e.path().filename().string();
        if (ext != ".cpp" && ext != ".h") continue;
        std::ifstream f(e.path(), std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        const std::string text = StripLineComments(ss.str());
        for (std::sregex_iterator it(text.begin(), text.end(), decl), end; it != end; ++it) {
            const int id = std::stoi((*it)[2].str());
            const std::string name = (*it)[1].str(), who = name + " (" + file + ")";
            byFile[file][name] = id;
            auto [pos, fresh] = ids.emplace(id, who);
            if (!fresh && pos->second != who) {
                printf("FAIL routes: message id %d declared twice: %s and %s\n", id, pos->second.c_str(), who.c_str());
                ++g_fail;
            }
        }
        if (file != "net.cpp" && file != "net.h")
            for (std::sregex_iterator it(text.begin(), text.end(), reg), end; it != end; ++it) handlers.emplace_back(file, (*it)[1].str());
    }
    Check(ids.size() >= 40, "routes: source scan found the module message ids (scan broken?)");
    for (const auto& [id, who] : ids) {
        if (id < 16 || id > 255 || !KnownType(static_cast<uint8_t>(id))) {
            printf("FAIL routes: message id %d (%s) is in no wire_policy.cpp list: every receiver drops it\n", id, who.c_str());
            ++g_fail;
        } else ++g_pass;
    }
    for (int t = 0; t < 256; ++t)
        if (KnownType(static_cast<uint8_t>(t)) && !ids.count(t)) {
            printf("FAIL routes: wire_policy.cpp lists message id %d, which no source declares\n", t);
            ++g_fail;
        }
    for (const auto& [file, arg] : handlers) {
        bool found = byFile[file].count(arg) != 0;
        for (const auto& [f, names] : byFile)
            if (!found && f.size() > 2 && f.compare(f.size() - 2, 2, ".h") == 0) found = names.count(arg) != 0;
        if (!found) {
            printf("FAIL routes: %s registers a handler for '%s', not a declared kMsg id\n", file.c_str(), arg.c_str());
            ++g_fail;
        } else ++g_pass;
    }
    Check(handlers.size() >= 40, "routes: handler registrations found (scan broken?)");
    // An id in no list is dropped both ways.
    uint8_t to = kToAll;
    Check(!KnownType(200) && !RouteClientMessage(200, to) && !ClientAcceptMsg(200, kToHost), "routes: unknown module id dropped");
    for (int t = 0; t < 256; ++t)
        if (SharedType(static_cast<uint8_t>(t)) && (HostOnlyType(static_cast<uint8_t>(t)) || ToHostOnlyType(static_cast<uint8_t>(t))))
            Check(false, "routes: a shared type is also host-only or to-host");
}
void RelayTests() {
    for (int t : {65, 66, 68, 82, 90, 91, 92, 94, 112, 120, 130, 131, 133, 134, 135, 136}) {
        uint8_t to = wire::kToAll;
        char what[64];
        snprintf(what, sizeof(what), "client's type %d dropped", t);
        Check(!wire::RouteClientMessage(static_cast<uint8_t>(t), to), what);
    }
    for (int t : {64, 67, 69, 93, 95, 99, 105, 111, 121, 132}) {
        uint8_t to = wire::kToAll;
        char what[64];
        snprintf(what, sizeof(what), "client's type %d goes to the host only", t);
        Check(wire::RouteClientMessage(static_cast<uint8_t>(t), to) && to == wire::kToHost, what);
        to = 3;
        Check(wire::RouteClientMessage(static_cast<uint8_t>(t), to) && to == wire::kToHost, "a directed to-host type is not forwarded");
    }
    for (int t : {80, 81, 83, 100, 101, 106, 110, 123, 124}) {  // shared both ways: relayed as addressed
        uint8_t to = wire::kToAll;
        Check(wire::RouteClientMessage(static_cast<uint8_t>(t), to) && to == wire::kToAll, "a shared type keeps its recipient");
        to = 2;
        Check(wire::RouteClientMessage(static_cast<uint8_t>(t), to) && to == 2, "a shared directed type keeps its recipient");
    }
    // the host's own send paths stay out of both lists' way: none is in both
    for (int t = 0; t < 256; ++t)
        if (wire::HostOnlyType(static_cast<uint8_t>(t)) && wire::ToHostOnlyType(static_cast<uint8_t>(t))) Check(false, "a type in both lists");
}

void HelloTests() {
    using wire::Hello;
    Check(wire::JudgeHello(false, 2, 2, 0, 1) == Hello::Accept, "first hello accepted");
    Check(wire::JudgeHello(true, 2, 2, 1, 2) == Hello::Repeat, "repeat hello on one connection ignored");
    Check(wire::JudgeHello(false, 1, 2, 0, 1) == Hello::BadProtocol, "other protocol rejected");
    Check(wire::JudgeHello(false, 2, 2, wire::kMaxPlayers - 1, 8) == Hello::Full, "player cap");
    Check(wire::JudgeHello(false, 2, 2, wire::kMaxPlayers - 2, 7) == Hello::Accept, "last seat taken");
    Check(wire::JudgeHello(false, 2, 2, 0, wire::kToAll) == Hello::Full, "id 255 never handed out");
    Check(wire::JudgeHello(false, 2, 2, 0, wire::kToHost) == Hello::Full, "id 0 never handed out");
    Check(wire::NextFreeId({}) == 1, "first id 1");
    Check(wire::NextFreeId({1, 2, 4}) == 3, "lowest free id");
    std::vector<uint8_t> all;
    for (int i = 1; i < 255; ++i) all.push_back(static_cast<uint8_t>(i));
    Check(wire::NextFreeId(all) == wire::kToAll, "no free id -> 255 (refused by JudgeHello)");
}

void NameTests() {
    const char a[24] = "BTGuest";
    Check(wire::CleanName(a, sizeof(a)) == "BTGuest", "plain name kept");
    const char b[24] = "evil\r\nname%s";
    Check(wire::CleanName(b, sizeof(b)) == "evil__name_s", "control chars and % replaced");
    const char c[24] = {};
    Check(wire::CleanName(c, sizeof(c)) == "player", "empty name");
    char d[24];
    memset(d, 'x', sizeof(d));  // no terminator: stops at the field's end
    Check(wire::CleanName(d, sizeof(d)) == std::string(24, 'x'), "unterminated field bounded");
    const char e[24] = "\xff\xfe" "abc  ";
    Check(wire::CleanName(e, sizeof(e)) == "__abc", "high bytes replaced, trailing spaces cut");
}

void JoinTests() {
    using wire::Hello;
    Check(wire::JoinPasswordTag("") == 0, "no password -> tag 0");
    Check(wire::JoinPasswordTag("rapture") != 0 && wire::JoinPasswordTag("rapture") == wire::JoinPasswordTag("rapture"), "password tag stable");
    Check(wire::JoinPasswordTag("rapture") != wire::JoinPasswordTag("Rapture"), "password tag differs per password");
    Check(wire::JudgeHello(false, 3, 3, 0, 1, 8, true, false) == Hello::BadPassword, "wrong password refused");
    Check(wire::JudgeHello(false, 2, 3, 0, 1, 8, true, false) == Hello::BadProtocol, "protocol checked before the password");
    Check(wire::JudgeHello(false, 3, 3, 3, 4, 4, true, true) == Hello::Full, "mode limit 4 with the host: 4th guest full");
    Check(wire::JudgeHello(false, 3, 3, 3, 4, 4, false, true) == Hello::Accept, "server copy: the host is not a player");
    Check(wire::JudgeHello(false, 3, 3, 4, 5, 4, false, true) == Hello::Full, "server copy: limit still holds");
    Check(wire::JudgeHello(false, 3, 3, 0, 1, 200, true, true) == Hello::Accept, "a limit over the cap is clamped");
    Check(wire::JudgeHello(false, 3, 3, wire::kMaxPlayers, 17, 200, false, true) == Hello::Full, "hard cap holds for any limit");
    Check(wire::JudgeHello(false, 3, 3, 15, 16, 16, false, true) == Hello::Accept, "server copy takes 16 guests");
    Check(wire::JudgeHello(false, 3, 3, 15, 16, 16, true, true) == Hello::Full, "host + 15 guests is 16: full");
    Check(wire::ClientAcceptMsg(65, 0), "client: host-only type from the host");
    Check(!wire::ClientAcceptMsg(65, 2), "client: host-only type from a guest refused");
    Check(!wire::ClientAcceptMsg(64, 0), "client: to-host type never runs on a client");
    for (int t : {99, 111, 121}) {
        uint8_t to = wire::kToAll;
        Check(wire::ClientAcceptMsg(static_cast<uint8_t>(t), 0) && !wire::ClientAcceptMsg(static_cast<uint8_t>(t), 2) &&
                  wire::RouteClientMessage(static_cast<uint8_t>(t), to) && to == wire::kToHost,
              "client: story script / trigger / quest state from the host runs; a guest's goes to the host only");
    }
    Check(wire::ClientAcceptMsg(100, 2), "client: shared type from a guest");
    Check(!wire::ClientAcceptMsg(100, wire::kToAll), "client: sender 255 refused");
}

void StateTests() {
    const float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
    Check(wire::SaneState(-12000.f, 3400.f, 250.f, 300.f, 0.f, -900.f), "normal state taken");
    Check(!wire::SaneState(nan, 0, 0, 0, 0, 0), "NaN position refused");
    Check(!wire::SaneState(0, inf, 0, 0, 0, 0), "infinite position refused");
    Check(!wire::SaneState(0, 0, 3e7f, 0, 0, 0), "position far outside any map refused");
    Check(!wire::SaneState(0, 0, 0, 0, -inf, 0), "infinite velocity refused");
    Check(!wire::SaneState(0, 0, 0, 1e6f, 0, 0), "absurd velocity refused");
    Check(wire::CleanMapName("Ryan_Amusements-P") == "Ryan_Amusements-P", "map name kept");
    Check(wire::CleanMapName("Map?Listen").empty(), "URL option in a map name refused");
    Check(wire::CleanMapName("x\\y").empty() && wire::CleanMapName("x:y").empty() && wire::CleanMapName("x y").empty(), "path characters refused");
    char f[32];
    memset(f, 'M', sizeof(f));
    Check(wire::FieldText(f, sizeof(f)) == std::string(32, 'M'), "unterminated map field bounded");
    const char g[32] = "Adonis_P\0junk";
    Check(wire::FieldText(g, sizeof(g)) == "Adonis_P", "map field stops at NUL");
    const char n[24] = "<b>Boss</b>&";
    Check(wire::CleanName(n, sizeof(n)) == "_b_Boss_/b__", "menu markup characters replaced in names");
}

void TravelTests() {
    Check(wire::SaneTravelUrl("Eden#EDN_FirstVisit?quiet?TRAVEL"), "travel: a real level exit URL");
    Check(wire::SaneTravelUrl("WelcomeBack#WEL_FirstVisit?TRAVEL"), "travel: label + TRAVEL");
    Check(wire::SaneTravelUrl("Prelude-2"), "travel: a bare map with '-'");
    Check(!wire::SaneTravelUrl(""), "travel: empty refused");
    Check(!wire::SaneTravelUrl("None"), "travel: None refused");
    Check(!wire::SaneTravelUrl("Eden?game=Other.Mode"), "travel: other URL options refused");
    Check(!wire::SaneTravelUrl("Eden?listen"), "travel: listen refused");
    Check(!wire::SaneTravelUrl("1.2.3.4"), "travel: an address refused");
    Check(!wire::SaneTravelUrl("..\\Eden"), "travel: path refused");
    Check(!wire::SaneTravelUrl("Eden#"), "travel: empty label refused");
    Check(!wire::SaneTravelUrl("Eden Gallery"), "travel: space refused");
    Check(!wire::SaneTravelUrl(std::string(49, 'a')), "travel: map over 48 refused");
}

void PvpTests() {
    uint8_t hit[wire::kBodyHitBytes] = {};
    const float delta = 35.f, atten = 1.f;
    memcpy(hit + wire::kBodyHitDelta, &delta, 4);
    memcpy(hit + wire::kBodyHitAtten, &atten, 4);
    hit[wire::kBodyHitPvp] = 1;
    wire::HitFacts f;
    Check(wire::ParseBodyHit(hit, sizeof(hit), f.hit) && f.hit.pvp && f.hit.delta == 35.f && f.hit.finite, "body hit parsed");
    Check(!wire::ParseBodyHit(hit, sizeof(hit) - 1, f.hit), "short body hit refused");
    Check(wire::CheckPvpHit(f) == nullptr, "hit with no positions yet passes");
    f.positionsKnown = true, f.distance = 1200.f;
    Check(wire::CheckPvpHit(f) == nullptr, "hit at 1200 uu passes");
    f.distance = 30000.f;
    Check(wire::CheckPvpHit(f) != nullptr, "hit from 30000 uu refused");
    f.distance = 1200.f, f.hit.melee = true;
    Check(wire::CheckPvpHit(f) != nullptr, "melee from 1200 uu refused");
    f.distance = 300.f;
    Check(wire::CheckPvpHit(f) == nullptr, "melee at 300 uu passes");
    f.sameMap = false;
    Check(wire::CheckPvpHit(f) != nullptr, "attacker on another map refused");
    f.sameMap = true, f.attackerDeadMs = 3000;
    Check(wire::CheckPvpHit(f) == nullptr, "a shot landing just after the shooter died passes");
    f.attackerDeadMs = 9000;
    Check(wire::CheckPvpHit(f) != nullptr, "attacker dead for 9 s refused");
    f.attackerDeadMs = 0, f.hit.delta = 1e9f;
    Check(wire::CheckPvpHit(f) != nullptr, "huge damage refused");
    f.hit.delta = -5.f;
    Check(wire::CheckPvpHit(f) != nullptr, "negative damage refused");
    const float nan = std::numeric_limits<float>::quiet_NaN();
    memcpy(hit + wire::kBodyHitDelta, &nan, 4);
    wire::ParseBodyHit(hit, sizeof(hit), f.hit);
    Check(!f.hit.finite && wire::CheckPvpHit(f) != nullptr, "NaN damage refused");
    memcpy(hit + wire::kBodyHitDelta, &delta, 4);
    const float inf = std::numeric_limits<float>::infinity();
    memcpy(hit + wire::kBodyHitVectors + 16, &inf, 4);
    wire::ParseBodyHit(hit, sizeof(hit), f.hit);
    Check(!f.hit.finite, "infinite hit vector refused");
    wire::HitRate r;
    bool ok = true;
    for (uint32_t i = 0; i < wire::kMaxHitsPerSec; ++i) ok &= wire::ChargeHitRate(r, 1000, 10.f);
    Check(ok, "hits within the rate pass");
    Check(!wire::ChargeHitRate(r, 1500, 10.f), "one hit over the rate refused");
    Check(wire::ChargeHitRate(r, 2000, 10.f), "rate window resets");
    wire::HitRate big;
    for (uint32_t i = 0; i < wire::kMaxBigHitsPerSec; ++i) wire::ChargeHitRate(big, 5000, 500.f);
    Check(!wire::ChargeHitRate(big, 5100, 500.f), "big hits capped per second");
    {
        using wire::HitGate;
        wire::EnemyDamageFlags ef;
        Check(wire::GateRemoteEnemyHit(ef) == HitGate::Apply, "remote hit: no flags known, applied");
        ef.pawnVulnerable = 1; ef.controllerVulnerable = 1; ef.doNotTakeAnyDamage = 0; ef.doNotDie = 0; ef.godMode = 0;
        Check(wire::GateRemoteEnemyHit(ef) == HitGate::Apply, "remote hit: vulnerable enemy, applied");
        wire::EnemyDamageFlags a = ef; a.pawnVulnerable = 0;
        Check(wire::GateRemoteEnemyHit(a) == HitGate::Refuse, "remote hit: bIsVulnerable 0 refused");
        a = ef; a.controllerVulnerable = 0;
        Check(wire::GateRemoteEnemyHit(a) == HitGate::Refuse, "remote hit: controller not vulnerable refused");
        a = ef; a.doNotTakeAnyDamage = 1;
        Check(wire::GateRemoteEnemyHit(a) == HitGate::Refuse, "remote hit: bDoNotTakeAnyDamage refused");
        a = ef; a.godMode = 1;
        Check(wire::GateRemoteEnemyHit(a) == HitGate::Refuse, "remote hit: god mode refused");
        a = ef; a.doNotDie = 1;
        Check(wire::GateRemoteEnemyHit(a) == HitGate::NoKill, "remote hit: bDoNotDieButTakeDamage no kill");
        a.pawnVulnerable = 0;
        Check(wire::GateRemoteEnemyHit(a) == HitGate::Refuse, "remote hit: refuse beats no-kill");
        Check(wire::GatedHealth(HitGate::Refuse, 2000.f, 147.5f) == 2000.f, "refused hit keeps health (Script915)");
        Check(wire::GatedHealth(HitGate::Apply, 2000.f, 147.5f) == 147.5f, "applied hit lowers health");
        Check(wire::GatedHealth(HitGate::Apply, 20.f, 0.f) == 0.f, "applied lethal hit kills");
        Check(wire::GatedHealth(HitGate::NoKill, 20.f, 0.f) == 1.f, "no-kill lethal hit stops at 1");
        Check(wire::GatedHealth(HitGate::NoKill, 20.f, 5.f) == 5.f, "no-kill non-lethal hit applied");
        Check(wire::GatedHealth(HitGate::NoKill, 0.5f, 0.f) == 0.5f, "no-kill never raises health");
    }
    Check(wire::PlausibleCoopDamage(120.f, 380.f, 0.f, 1.f), "co-op damage taken");
    Check(!wire::PlausibleCoopDamage(nan, 0.f, 0.f, 1.f), "co-op NaN damage refused");
    Check(!wire::PlausibleCoopDamage(10.f, nan, 0.f, 1.f), "co-op NaN health refused");
    Check(!wire::PlausibleCoopDamage(1e9f, 0.f, 0.f, 1.f), "co-op huge damage refused");
    Check(!wire::PlausibleCoopDamage(10.f, 0.f, 0.f, inf), "co-op infinite attenuation refused");
}

void MiscPolicyTests() {
    wire::RejectLog log;
    uint32_t n = 0;
    Check(log.Note(3, 1000, n) && n == 1, "first rejection logged");
    Check(!log.Note(3, 2000, n), "repeat within 5 s not logged");
    Check(!log.Note(3, 3000, n), "another repeat not logged");
    Check(log.Note(3, 6500, n) && n == 3, "next log line carries the count");
    Check(log.Note(4, 2000, n) && n == 1, "per peer");
    wire::MissCache mc;
    mc.Add("BogusClass", 1000);
    Check(mc.Recent("BogusClass", 2000), "a miss is remembered");
    Check(!mc.Recent("BogusClass", 1000 + wire::kMissTtlMs), "a miss expires");
    Check(!mc.Recent("Other", 2000), "other names are looked up");
    for (int i = 0; i < 600; ++i) mc.Add("n" + std::to_string(i), 3000);
    Check(mc.v.size() <= wire::kMissCap, "miss cache bounded");
    Check(wire::GeneNameOk("ElectroBoltBasicPlasmid") && wire::GeneNameOk("QuickFeet_Tonic"), "gene names taken");
    Check(!wire::GeneNameOk("Pawn") && !wire::GeneNameOk("") && !wire::GeneNameOk("a b_Tonic"), "other names refused");
    Check(!wire::GeneNameOk(std::string(70, 'a') + "Plasmid"), "long gene name refused");
}

void PlayerCapTests() {
    using namespace coop;
    const PlayerLimits d = MakePlayerLimits(0, 0, 0);
    Check(d.coop == 4 && d.pvp == 16 && d.horde == 8, "limits: defaults 4 / 16 / 8");
    const PlayerLimits c = MakePlayerLimits(99, 99, 99);
    Check(c.coop == 8 && c.pvp == 16 && c.horde == 8, "limits: clamped to the hard caps");
    Check(MakePlayerLimits(1, 1, 1).pvp == 2, "limits: at least 2");
    Check(PlayerLimitFor(SessionKind::Ffa, d) == 16 && PlayerLimitFor(SessionKind::Tdm, d) == 16, "limit: FFA/TDM 16");
    Check(PlayerLimitFor(SessionKind::Coop, d) == 4 && PlayerLimitFor(SessionKind::Horde, d) == 8, "limit: co-op 4, Horde 8");
    // Host + 15 guests = 16: the 16th guest is refused; a server copy (no player) takes 16 guests.
    Check(JoinAllowed(14, true, 16) && !JoinAllowed(15, true, 16), "join: host + 15 guests is full");
    Check(JoinAllowed(15, false, 16) && !JoinAllowed(16, false, 16), "join: server copy + 16 guests is full");
    Check(!JoinAllowed(3, true, 4) && JoinAllowed(2, true, 4), "join: co-op 4");
    Check(!JoinAllowed(7, true, 4), "join: over a lowered limit stays refused (no kick, no join)");
    Check(kTransportSlots >= kMaxSessionPlayers + 1, "transport: a slot left to tell a joiner 'full'");
    Check(BotsAllowed(4, 2, 16) == 4 && BotsAllowed(8, 12, 16) == 4 && BotsAllowed(8, 16, 16) == 0 && BotsAllowed(-1, 0, 16) == 0,
          "bots: players + bots within the limit");
    BoardLayout b = ScoreboardLayout(10, 10);
    Check(b.columns == 1 && b.rowsPerColumn == 10, "board: 10 rows, one column");
    b = ScoreboardLayout(11, 10);
    Check(b.columns == 2 && b.rowsPerColumn == 6, "board: 11 rows, 6 + 5");
    b = ScoreboardLayout(16, 10);
    Check(b.columns == 2 && b.rowsPerColumn == 8, "board: 16 rows, 8 + 8");
    b = ScoreboardLayout(24, 10);
    Check(b.columns == 3 && b.rowsPerColumn == 8, "board: 16 players + 8 bots, 3 x 8");
    Check(ScoreboardLayout(0, 10).rowsPerColumn == 0, "board: empty");
    Check(OrdinalText(1) == "1st" && OrdinalText(2) == "2nd" && OrdinalText(3) == "3rd" && OrdinalText(4) == "4th",
          "place: 1st-4th");
    Check(OrdinalText(11) == "11th" && OrdinalText(12) == "12th" && OrdinalText(13) == "13th" && OrdinalText(16) == "16th",
          "place: teens");
    Check(OrdinalText(21) == "21st" && OrdinalText(22) == "22nd" && OrdinalText(0) == "-", "place: 21st, 22nd, none");
    // Rings: slot 0 is the point; 16 players at one point all stand apart (>= 90 uu).
    float pts[16][2];
    for (int k = 0; k < 16; ++k) SpawnRingOffset(k, &pts[k][0], &pts[k][1]);
    Check(pts[0][0] == 0.f && pts[0][1] == 0.f, "ring: slot 0 is the point");
    float minD = 1e9f, maxR = 0.f;
    for (int i = 0; i < 16; ++i) {
        maxR = (std::max)(maxR, sqrtf(pts[i][0] * pts[i][0] + pts[i][1] * pts[i][1]));
        for (int j = i + 1; j < 16; ++j) {
            const float dx = pts[i][0] - pts[j][0], dy = pts[i][1] - pts[j][1];
            minD = (std::min)(minD, sqrtf(dx * dx + dy * dy));
        }
    }
    Check(minD >= 90.f, "ring: 16 players stand >= 90 uu apart");
    Check(maxR <= 301.f, "ring: 16 players within 300 uu of the point");
}

void StateBatchTests() {
    using namespace coop;
    std::vector<CompactState> in;
    for (int i = 0; i < 15; ++i) {
        CompactState e;
        e.id = static_cast<uint8_t>(i + 1);
        e.x = 100.5f * i, e.y = -3.25f * i, e.z = 7.f;
        e.yaw = static_cast<uint16_t>(1000 * i), e.pitch = 65000, e.roll = 1;
        e.physics = 1, e.flags = static_cast<uint8_t>(i & 3);
        e.vx = PackVelocity(250.6f), e.vy = PackVelocity(-99999.f), e.vz = PackVelocity(0.f);
        e.hasInfo = (i % 2) == 0;
        if (e.hasInfo) e.name = "Player " + std::to_string(i), e.map = "Ghetto";
        in.push_back(e);
    }
    Check(PackVelocity(250.6f) == 251 && PackVelocity(-99999.f) == -32767 && PackVelocity(NAN) == 0, "batch: velocity pack");
    size_t next = 0;
    std::vector<uint8_t> pkt;
    Check(EncodeStateBatch(in, &next, pkt) && next == in.size(), "batch: 15 players fit one batch");
    Check(pkt.size() <= kStateBatchMaxBytes, "batch: under the MTU budget");
    Check(pkt.size() < 15 * 96, "batch: smaller than 15 protocol-2 state messages");
    std::vector<CompactState> out;
    Check(DecodeStateBatch(pkt.data(), pkt.size(), out) && out.size() == 15, "batch: decodes 15");
    bool same = out.size() == 15;
    for (size_t i = 0; same && i < out.size(); ++i)
        same = out[i].id == in[i].id && out[i].x == in[i].x && out[i].y == in[i].y && out[i].yaw == in[i].yaw &&
               out[i].pitch == in[i].pitch && out[i].vx == in[i].vx && out[i].vy == in[i].vy && out[i].flags == in[i].flags &&
               out[i].hasInfo == in[i].hasInfo && out[i].name == in[i].name && out[i].map == in[i].map;
    Check(same, "batch: round trip");
    // All 15 with info (a new joiner): split into several batches, each under the budget, none lost.
    for (auto& e : in) e.hasInfo = true, e.name = std::string(23, 'N'), e.map = std::string(31, 'M');
    next = 0;
    size_t total = 0, batches = 0;
    bool under = true;
    while (next < in.size() && EncodeStateBatch(in, &next, pkt)) {
        ++batches;
        under &= pkt.size() <= kStateBatchMaxBytes;
        Check(DecodeStateBatch(pkt.data(), pkt.size(), out), "batch: split part decodes");
        total += out.size();
    }
    Check(total == 15 && batches >= 2 && under, "batch: full info splits under the budget");
    // Malformed input: truncated, trailing bytes, wrong type, bad bits, oversized string, NaN position, id 255.
    next = 0;
    in.resize(3);
    EncodeStateBatch(in, &next, pkt);
    Check(!DecodeStateBatch(pkt.data(), pkt.size() - 1, out) && out.empty(), "batch: truncated rejected");
    std::vector<uint8_t> extra = pkt;
    extra.push_back(0);
    Check(!DecodeStateBatch(extra.data(), extra.size(), out), "batch: trailing bytes rejected");
    std::vector<uint8_t> t = pkt;
    t[0] = 3;
    Check(!DecodeStateBatch(t.data(), t.size(), out), "batch: wrong type rejected");
    t = pkt;
    t[3] = 2;  // first entry's bits
    Check(!DecodeStateBatch(t.data(), t.size(), out), "batch: unknown bits rejected");
    t = pkt;
    t[1] = 200;  // count larger than the entries
    Check(!DecodeStateBatch(t.data(), t.size(), out), "batch: overstated count rejected");
    t = pkt;
    t[2 + kStateEntryBytes] = 40;  // name length 40 > 23
    Check(!DecodeStateBatch(t.data(), t.size(), out), "batch: overlong name rejected");
    t = pkt;
    const float nan = NAN;
    memcpy(&t[4], &nan, 4);
    Check(!DecodeStateBatch(t.data(), t.size(), out), "batch: NaN position rejected");
    t = pkt;
    t[2] = 255;
    Check(!DecodeStateBatch(t.data(), t.size(), out), "batch: id 255 rejected");
    Check(!DecodeStateBatch(nullptr, 0, out) && !DecodeStateBatch(pkt.data(), 1, out), "batch: empty rejected");
    // Fuzz: random bytes never crash and never decode garbage past the buffer.
    uint32_t r = 12345;
    int accepted = 0;
    for (int n = 0; n < 20000; ++n) {
        std::vector<uint8_t> f(1 + (r % 300));
        for (auto& x : f) r = r * 1664525u + 1013904223u, x = static_cast<uint8_t>(r >> 24);
        f[0] = kStateBatchType;
        accepted += DecodeStateBatch(f.data(), f.size(), out) ? 1 : 0;
    }
    Check(accepted < 20000, "batch: fuzz (no crash)");
    // Rates: near 20 Hz, far 10 Hz, another map 4 Hz.
    Check(StateMinIntervalMs(true, 100.f) < 50 && StateMinIntervalMs(true, 7000.f * 7000.f) >= 90 &&
              StateMinIntervalMs(false, 0.f) >= 240,
          "batch: relay rates by distance and map");
}

// BS1's server list core tests (serverlist.cpp is shared unchanged), plus the BS2 game tag.
void ServerListTests() {
    namespace sl = coop::serverlist;
    sl::Listing l;
    l.game = "bs1"; l.proto = 2; l.version = "0.1.0"; l.name = "Rapture  \"Night\"\n Club"; l.mode = "TDM";
    l.map = "4-Recreation"; l.players = 3; l.maxPlayers = 8; l.pvp = true; l.friendlyFire = true;
    l.killLimit = 15; l.timeLimitMin = 10; l.transport = "steam"; l.steamHost = 76561197960265729ull;
    l.instance = "00ab12cd34ef5678"; l.pingLocation = "fra=21+2,ams=29+2/27+2";
    sl::KeyValues kv = sl::EncodeListing(l);
    sl::Listing d;
    Check(sl::DecodeListing(kv, "bs1", d), "listing: steam round trip");
    Check(d.name == "Rapture Night Club", "listing: name cleaned (quotes, newline, spaces)");
    Check(d.mode == "tdm" && d.map == "4-Recreation" && d.players == 3 && d.maxPlayers == 8, "listing: mode/map/counts");
    Check(d.pvp && d.friendlyFire && d.killLimit == 15 && d.timeLimitMin == 10, "listing: pvp rules");
    Check(d.steamHost == l.steamHost && d.transport == "steam" && d.pingLocation == l.pingLocation, "listing: steam join + ping location");
    Check(d.instance == l.instance && d.proto == 2 && d.version == "0.1.0", "listing: instance/proto/version");
    Check(!sl::DecodeListing(kv, "bs2", d), "listing: other game refused");
    sl::KeyValues bad = kv;
    for (auto& p : bad) if (p.first == "sh") p.second = "12345";
    Check(!sl::DecodeListing(bad, "bs1", d), "listing: non-individual SteamID refused");
    sl::Listing e = l; e.transport = "enet"; e.port = 27960; e.steamHost = 0;
    kv = sl::EncodeListing(e);
    Check(!sl::FindKey(kv, "sh") && !sl::FindKey(kv, "ploc"), "listing: enet carries no SteamID or ping location");
    Check(sl::DecodeListing(kv, "bs1", d) && d.port == 27960 && d.transport == "enet", "listing: enet round trip");
    e.port = 0;
    Check(!sl::DecodeListing(sl::EncodeListing(e), "bs1", d), "listing: enet without port refused");
    // only listing keys ever written; never an address key
    for (const auto& p : sl::EncodeListing(l)) {
        bool known = false;
        for (const char* k : sl::ListingKeys()) known |= p.first == k;
        Check(known, "listing: key is in ListingKeys");
    }
    // privacy
    const std::vector<std::string> forbidden = {"sampleuser", "DESKTOP-AB12"};
    Check(sl::SafeServerName("SampleUser's game", forbidden, "BioShock game") == "BioShock game", "privacy: Windows user name");
    Check(sl::SafeServerName("on desktop-ab12", forbidden, "X") == "X", "privacy: PC name");
    Check(sl::SafeServerName("D:\\Games\\x\\game", {}, "X") == "X", "privacy: path");
    Check(sl::SafeServerName("join 192.168.1.20", {}, "X") == "X", "privacy: IPv4");
    Check(sl::SafeServerName("fe80::1c2b:3cff", {}, "X") == "X", "privacy: IPv6");
    Check(sl::SafeServerName("me@mail.com", {}, "X") == "X", "privacy: e-mail");
    Check(sl::SafeServerName("Host-1234's game", forbidden, "X") == "Host-1234's game", "privacy: normal name kept");
    Check(sl::SafeServerName("Big Daddy v1.2 game", {}, "X") == "Big Daddy v1.2 game", "privacy: version-like text kept");
    Check(sl::CleanText(std::string(60, 'a'), 40).size() == 40, "clean: cut to 40");
    Check(sl::CleanText("\xC3\xA9\xC3\xA9", 3) == "\xC3\xA9", "clean: UTF-8 boundary");
    // LAN packets
    const std::string q = sl::LanQuery("bs1", 4000000000u);
    std::string game; uint32_t nonce = 0;
    Check(sl::ParseLanQuery(q.data(), q.size(), game, nonce) && game == "bs1" && nonce == 4000000000u, "lan: query");
    Check(!sl::ParseLanQuery("BSMP?1 bs1\n", 11, game, nonce), "lan: bad query");
    e.port = 27960;
    const std::string r = sl::LanReply(77, e);
    Check(r.size() <= sl::kLanMaxPacket, "lan: reply size");
    Check(sl::ParseLanReply(r.data(), r.size(), "bs1", nonce, d) && nonce == 77 && d.port == 27960, "lan: reply");
    Check(!sl::ParseLanReply(r.data(), r.size(), "bsi", nonce, d), "lan: reply of another game");
    Check(sl::LanReply(1, l).find("ploc") == std::string::npos, "lan: no ping location in LAN reply");
    // filters and sorting
    auto entry = [](const char* name, const char* mode, int pl, int mx, int proto, int ping, bool pw) {
        sl::ServerEntry x; x.info.name = name; x.info.mode = mode; x.info.players = pl; x.info.maxPlayers = mx;
        x.info.proto = proto; x.pingMs = ping; x.info.password = pw; x.info.map = "1-Medical"; x.source = "lan";
        x.info.transport = "enet"; x.info.port = 27960; x.address = name; return x;
    };
    std::vector<sl::ServerEntry> v = {entry("b", "coop", 4, 4, 2, 80, false), entry("a", "ffa", 0, 8, 2, -1, false),
                                      entry("c", "coop", 2, 4, 1, 20, true)};
    sl::Filter f;
    int n = 0;
    for (auto& x : v) n += sl::PassesFilter(x, f, 2);
    Check(n == 2, "filter: version match hides old protocol");
    f.versionMatch = false; f.notFull = true; n = 0;
    for (auto& x : v) n += sl::PassesFilter(x, f, 2);
    Check(n == 2, "filter: not full");
    f.notFull = false; f.hasPlayers = true; f.hidePassword = true; n = 0;
    for (auto& x : v) n += sl::PassesFilter(x, f, 2);
    Check(n == 1, "filter: has players + no password");
    f = sl::Filter{}; f.versionMatch = false; f.mode = "coop"; n = 0;
    for (auto& x : v) n += sl::PassesFilter(x, f, 2);
    Check(n == 2, "filter: mode");
    f.mode.clear(); f.search = "MEDI"; n = 0;
    for (auto& x : v) n += sl::PassesFilter(x, f, 2);
    Check(n == 3, "filter: search map case-insensitive");
    sl::SortEntries(v, sl::SortKey::Ping, true);
    Check(v[0].info.name == "c" && v[2].info.name == "a", "sort: ping ascending, unknown last");
    sl::SortEntries(v, sl::SortKey::Ping, false);
    Check(v[0].info.name == "b" && v[2].info.name == "a", "sort: ping descending, unknown still last");
    sl::SortEntries(v, sl::SortKey::Name, true);
    Check(v[0].info.name == "a" && v[2].info.name == "c", "sort: name");
    sl::SortEntries(v, sl::SortKey::Players, false);
    Check(v[0].info.name == "b", "sort: players descending");
    // merge: one Steam host seen via the lobby list and via a friend's lobby / LAN
    sl::ServerEntry s1; s1.info = l; s1.source = "steam"; s1.pingMs = 60;
    sl::ServerEntry s2 = s1; s2.source = "lan"; s2.pingMs = 5;
    std::vector<sl::ServerEntry> m;
    sl::MergeEntries(m, {s1});
    sl::MergeEntries(m, {s2});
    Check(m.size() == 1 && m[0].pingMs == 5 && m[0].source == "lan", "merge: same host once, best ping");
    Check(m[0].via == "steam+lan", "merge: both sources kept in via");
    sl::MergeEntries(m, {s2});
    Check(m.size() == 1 && m[0].via == "steam+lan", "merge: a source is listed once");
    sl::ServerEntry s3 = s1; s3.info.steamHost = 76561197960265730ull;
    sl::MergeEntries(m, {s3});
    Check(m.size() == 2, "merge: other host added");
    // JSON
    sl::Json j;
    Check(sl::ParseJson("{\"a\":[1,2.5,-3e2],\"b\":\"x\\u00e9\\n\",\"c\":true,\"d\":null}", j), "json: parse");
    Check(j.Get("a") && j.Get("a")->arr.size() == 3 && j.Get("a")->arr[2].num == -300, "json: numbers");
    Check(j.Str("b") == "x\xC3\xA9\n" && j.Bool("c"), "json: string escapes + bool");
    Check(!sl::ParseJson("{\"a\":1,}", j) && !sl::ParseJson("[1 2]", j) && !sl::ParseJson("{\"a\":1} x", j), "json: refuses bad input");
    Check(!sl::ParseJson(std::string(40, '[') + std::string(40, ']'), j), "json: depth limit");
    Check(sl::JsonEscape("a\"b\\\x01") == "\"a\\\"b\\\\\\u0001\"", "json: escape");
    // master protocol
    Check(!sl::MasterUrlValid("") && !sl::MasterUrlValid("http://example.com") && !sl::MasterUrlValid("https://") &&
              !sl::MasterUrlValid("https://user@example.com") && sl::MasterUrlValid("https://list.example.com/bsmp"),
          "master: https URLs only");
    const std::string body = sl::MasterRegisterBody(l, "eu");
    Check(sl::ParseJson(body, j) && j.Str("game") == "bs1" && j.Num("proto") == 2 && j.Str("mode") == "tdm" &&
              j.Get("join") && j.Get("join")->Str("type") == "steam" && j.Get("join")->Str("steamid") == "76561197960265729" &&
              j.Str("region") == "eu",
          "master: register body");
    Check(body.find("ploc") == std::string::npos && body.find("address") == std::string::npos, "master: no address/ping data in register");
    const std::string eb = sl::MasterRegisterBody(e, "");
    Check(sl::ParseJson(eb, j) && j.Get("join")->Str("type") == "direct" && j.Get("join")->Num("port") == 27960, "master: direct join body");
    Check(sl::ParseJson(sl::MasterHeartbeatBody("id1", "tok", l), j) && j.Str("id") == "id1" && j.Str("token") == "tok" && j.Num("players") == 3,
          "master: heartbeat body");
    Check(sl::ParseJson(sl::MasterUnregisterBody("id1", "tok"), j) && j.Str("id") == "id1", "master: unregister body");
    Check(sl::MasterListPath("bs1&x", 2) == "/v1/list?game=bs1x&proto=2", "master: list path");
    sl::MasterRegistration reg;
    Check(sl::ParseMasterRegister("{\"id\":\"abc\",\"token\":\"t0k\",\"heartbeat\":5}", reg) && reg.id == "abc" && reg.heartbeatSec == 15,
          "master: register response (heartbeat clamped)");
    Check(!sl::ParseMasterRegister("{\"id\":\"abc\"}", reg), "master: register response without token");
    std::vector<sl::ServerEntry> list;
    const char* resp =
        "{\"servers\":[{\"id\":\"1\",\"game\":\"bs1\",\"proto\":2,\"version\":\"0.1.0\",\"name\":\"A\",\"mode\":\"horde\","
        "\"map\":\"6-Slums\",\"players\":2,\"max\":8,\"region\":\"eu\",\"join\":{\"type\":\"direct\",\"address\":\"203.0.113.5\",\"port\":27960}},"
        "{\"game\":\"bs1\",\"proto\":2,\"name\":\"B\",\"join\":{\"type\":\"steam\",\"steamid\":\"76561197960265729\"}},"
        "{\"game\":\"bs2\",\"name\":\"other\",\"join\":{\"type\":\"steam\",\"steamid\":\"76561197960265729\"}},"
        "{\"game\":\"bs1\",\"name\":\"badaddr\",\"join\":{\"type\":\"direct\",\"address\":\"x/../y\",\"port\":1}},"
        "{\"game\":\"bs1\",\"name\":\"noport\",\"join\":{\"type\":\"direct\",\"address\":\"203.0.113.6\"}}]}";
    Check(sl::ParseMasterList(resp, "bs1", list) && list.size() == 2, "master: list keeps valid bs1 entries only");
    Check(list.size() == 2 && list[0].address == "203.0.113.5" && list[0].info.port == 27960 && list[0].region == "eu" &&
              list[0].info.mode == "horde" && list[1].info.steamHost == 76561197960265729ull && list[1].source == "master",
          "master: list entry fields");
    Check(!sl::ParseMasterList("{\"servers\":3}", "bs1", list), "master: list refuses bad shape");
    // native menu rows: compact summary + paging
    sl::ServerEntry ce; ce.info = l; ce.info.mode = "coop"; ce.info.map = "3-Arcadia"; ce.info.players = 2; ce.info.maxPlayers = 4; ce.pingMs = 27;
    Check(sl::CompactSummary(ce, 2, 32) == "Co-op, 3-Arcadia, 2/4, 27 ms", "summary: full");
    ce.pingMs = -1; ce.info.proto = 1;
    Check(sl::CompactSummary(ce, 2, 64) == "Co-op, 3-Arcadia, 2/4, ? ms, other version", "summary: unknown ping, other version");
    ce.info.map = "4-Recreation-Extra-Long-Name"; ce.info.proto = 2; ce.pingMs = 120;
    const std::string cs = sl::CompactSummary(ce, 2, 32);
    Check(cs.size() <= 32 && cs.find("2/4, 120 ms") != std::string::npos, "summary: long map shortened, counts kept");
    Check(sl::PageCount(0, 2) == 1 && sl::PageCount(2, 2) == 1 && sl::PageCount(3, 2) == 2 && sl::PageCount(5, 2) == 3, "paging: pages");
    Check(sl::ClampPage(5, 3, 2) == 1 && sl::ClampPage(-1, 3, 2) == 0 && sl::ClampPage(1, 0, 2) == 0, "paging: clamp");
    sl::Visibility vis;
    Check(sl::ParseVisibility("Friends", vis) && vis == sl::Visibility::Friends && sl::ParseVisibility("off", vis) &&
              vis == sl::Visibility::Off && !sl::ParseVisibility("everyone", vis),
          "visibility parse");
    sl::Listing b2;
    b2.game = "bs2"; b2.proto = 4; b2.version = "0.1.0"; b2.name = "g"; b2.mode = "ffa"; b2.map = "Ghetto";
    b2.players = 9; b2.maxPlayers = 16; b2.transport = "enet"; b2.port = 27970;
    sl::Listing back;
    Check(sl::DecodeListing(sl::EncodeListing(b2), "bs2", back) && back.maxPlayers == 16 && back.port == 27970, "bs2 listing round trip");
    Check(!sl::DecodeListing(sl::EncodeListing(b2), "bs1", back), "a bs2 listing is not shown in BS1");
}

void BudgetTests() {
    wire::PeerBudget k;
    wire::Budget v = wire::Budget::Ok;
    for (uint32_t sec = 0; sec <= wire::kHardWindows; ++sec)
        for (uint32_t i = 0; i <= wire::kHardMsgsPerSec; ++i) v = wire::ChargeBudget(k, 1000 + sec * 1000, 4);
    Check(v == wire::Budget::Kick, "a peer far over the hard limit for 3 s is disconnected");
    wire::PeerBudget d;
    for (uint32_t sec = 0; sec < 10; ++sec)
        for (uint32_t i = 0; i < wire::kPeerMsgsPerSec + 100; ++i) v = wire::ChargeBudget(d, 1000 + sec * 1000, 4);
    Check(v == wire::Budget::Drop, "over the soft budget only: dropped, never disconnected");
    wire::PeerBudget r;
    for (uint32_t i = 0; i <= wire::kHardMsgsPerSec; ++i) wire::ChargeBudget(r, 1000, 4);
    for (uint32_t i = 0; i <= wire::kHardMsgsPerSec; ++i) wire::ChargeBudget(r, 2000, 4);
    wire::ChargeBudget(r, 3000, 4);  // a calm second resets the count
    for (uint32_t i = 0; i <= wire::kHardMsgsPerSec; ++i) v = wire::ChargeBudget(r, 4000, 4);
    Check(v != wire::Budget::Kick && wire::ChargeBudget(r, 5000, 4) != wire::Budget::Kick, "hard windows must be in a row");

    wire::PeerBudget b;
    int over = 0;
    for (uint32_t i = 0; i < wire::kPeerMsgsPerSec; ++i) over += wire::OverBudget(b, 5000, 10) ? 1 : 0;
    Check(over == 0, "messages within budget pass");
    Check(wire::OverBudget(b, 5100, 10), "one over the message budget dropped");
    uint32_t dropped = 0;
    Check(!wire::OverBudget(b, 6100, 10, &dropped) && dropped == 1, "new window resets and reports drops");
    wire::PeerBudget c;
    c.start = 100;
    Check(!wire::OverBudget(c, 100, wire::kPeerBytesPerSec), "byte budget reached exactly");
    Check(wire::OverBudget(c, 200, 1), "one byte over the byte budget dropped");
    wire::PeerBudget w;
    w.start = 0xFFFFFF00u;
    Check(!wire::OverBudget(w, 0x100, 10), "tick wrap starts a new window");
}

void WorldLookupTests() {
    Check(wire::WorldClassOk("Beer_Pickup"), "world class: a concrete pickup class");
    Check(wire::WorldClassOk("SecurityBot_RedLight"), "world class: a level bot class");
    Check(wire::WorldClassOk("ShockDoor"), "world class: a door class");
    Check(!wire::WorldClassOk(""), "world class: empty refused");
    Check(!wire::WorldClassOk("Object"), "world class: Object refused");
    Check(!wire::WorldClassOk("actor"), "world class: Actor refused, any case");
    Check(!wire::WorldClassOk("Pickup"), "world class: the Pickup base refused");
    Check(!wire::WorldClassOk("Class"), "world class: Class refused");
    Check(!wire::WorldClassOk("Core.Object"), "world class: a dotted name refused");
    Check(!wire::WorldClassOk("Shock Door"), "world class: a space refused");
    Check(!wire::WorldClassOk(std::string(64, 'A')), "world class: over 63 refused");
    Check(wire::WorldClassOk(std::string(63, 'A')), "world class: 63 taken");
    wire::MissBudget mb;
    for (uint32_t i = 0; i < wire::kLookupMissesPerSec + 10; ++i) mb.Charge(3, 10000), mb.Charge(0, 10000);
    Check(mb.Over(3, 10500), "lookup budget: a peer over its misses is skipped");
    Check(!mb.Over(0, 10500), "lookup budget: the host is never budgeted");
    Check(!mb.Over(0xFF, 10500), "lookup budget: no peer is never budgeted");
    Check(!mb.Over(4, 10500), "lookup budget: other peers unaffected");
    Check(!mb.Over(3, 11000), "lookup budget: the next second starts fresh");
    wire::MissBudget few;
    for (uint32_t i = 0; i + 1 < wire::kLookupMissesPerSec; ++i) few.Charge(5, 20000);
    Check(!few.Over(5, 20001), "lookup budget: under the cap still searches");
}

void SaveTests() {
    Check(!wire::SaveSizeOk(0), "empty save refused");
    Check(wire::SaveSizeOk(1824027), "a real save size taken");
    Check(wire::SaveSizeOk(wire::kMaxSaveBytes), "64 MB taken");
    Check(!wire::SaveSizeOk(wire::kMaxSaveBytes + 1), "over 64 MB refused");
    Check(!wire::SaveSizeOk(0xFFFFFFFFu), "4 GB refused");
    Check(!wire::SaveSizeOk(100), "a save under 1 KB refused");
    {
        auto bsb = [](const std::u16string& name, int lenByte = -1) {
            std::vector<uint8_t> d(4096, 0x5A);
            d[0] = static_cast<uint8_t>(lenByte >= 0 ? lenByte : static_cast<int>(name.size()) + 1);
            size_t p = 1;
            for (char16_t c : name) d[p++] = static_cast<uint8_t>(c & 0xFF), d[p++] = static_cast<uint8_t>(c >> 8);
            d[p++] = 0, d[p++] = 0;
            return d;
        };
        int fixed = -1;
        auto ok = bsb(u"QuickSave");
        Check(wire::CheckReceivedSave(ok.data(), ok.size(), &fixed) == wire::SaveCheck::Ok && fixed == 0, "save: a QuickSave header taken");
        auto dated = bsb(u"12_23_2026_12_37_14");
        Check(wire::CheckReceivedSave(dated.data(), dated.size()) == wire::SaveCheck::Ok, "save: a dated slot name taken");
        auto path = bsb(u"..\\..\\x:y/z");
        Check(wire::CheckReceivedSave(path.data(), path.size(), &fixed) == wire::SaveCheck::Ok && fixed == 8, "save: path characters replaced");
        bool clean = true;
        for (size_t i = 0; i < 11; ++i) {
            const char16_t c = static_cast<char16_t>(path[1 + i * 2] | path[2 + i * 2] << 8);
            if (c == '.' || c == '\\' || c == '/' || c == ':') clean = false;
        }
        Check(clean, "save: no path characters left in the slot name");
        auto wide = bsb(u"Qu\u00e9");
        Check(wire::CheckReceivedSave(wide.data(), wide.size(), &fixed) == wire::SaveCheck::Ok && fixed == 1, "save: non-ASCII replaced");
        auto empty = bsb(u"");
        Check(wire::CheckReceivedSave(empty.data(), empty.size()) == wire::SaveCheck::BadName, "save: an empty slot name refused");
        auto longName = bsb(std::u16string(63, u'A'));
        Check(wire::CheckReceivedSave(longName.data(), longName.size()) == wire::SaveCheck::BadName, "save: a 63-character slot name refused");
        auto maxName = bsb(std::u16string(62, u'A'));
        Check(wire::CheckReceivedSave(maxName.data(), maxName.size()) == wire::SaveCheck::Ok, "save: 62 characters taken");
        auto big = bsb(u"QuickSave", 0xFF);
        Check(wire::CheckReceivedSave(big.data(), big.size()) == wire::SaveCheck::BadName, "save: a huge length byte refused");
        auto unterminated = bsb(u"QuickSave", 5);
        Check(wire::CheckReceivedSave(unterminated.data(), unterminated.size()) == wire::SaveCheck::BadName, "save: no NUL at the length refused");
        auto inner = bsb(u"Quick");
        inner[0] = 10;
        inner[1 + 9 * 2] = 0, inner[2 + 9 * 2] = 0;
        Check(wire::CheckReceivedSave(inner.data(), inner.size()) == wire::SaveCheck::BadName, "save: a NUL inside the name refused");
        auto tiny = bsb(u"QuickSave");
        Check(wire::CheckReceivedSave(tiny.data(), 512) == wire::SaveCheck::BadSize, "save: a tiny file refused");
        Check(wire::CheckReceivedSave(nullptr, 4096) == wire::SaveCheck::BadSize, "save: no data refused");
    }
    Check(wire::ChunkFits(0, 960, 1000), "first chunk");
    Check(wire::ChunkFits(40, 960, 1000), "last chunk to the end");
    Check(!wire::ChunkFits(41, 960, 1000), "chunk past the end");
    Check(!wire::ChunkFits(0xFFFFFFF0u, 960, 1000), "offset wrap refused");
    Check(!wire::ChunkFits(0xFFFFFC40u, 960, 1000), "offset + len wrapping to 0 refused");
    Check(!wire::ChunkFits(0, 1001, 1000), "chunk longer than the save");
    Check(wire::ChunkFits(1000, 0, 1000), "empty chunk at the end");
}

void LogTests() {
    char s[] = "line one\r\nforged [12:00:00.000] line\x1b[31m\tTab";
    wire::StripControlChars(s);
    Check(strchr(s, '\r') == nullptr && strchr(s, '\n') == nullptr && strchr(s, '\x1b') == nullptr, "CR, LF, ESC gone");
    Check(strchr(s, '\t') != nullptr, "tab kept");
    Check(strlen(s) == strlen("line one\r\nforged [12:00:00.000] line\x1b[31m\tTab"), "length unchanged");
    // Sanitized first, cut after (log.cpp): a user folder that ends past the cut is still replaced.
    const std::string longPath = std::string(1010, 'a') + " C:\\Users\\Zorblaxq\\Desktop\\x.txt";
    const std::string fit = coop::LogFitLine(coop::LogSanitize(longPath));
    Check(fit.size() <= coop::kLogLineMax, "log line: cut to the limit");
    Check(fit.find("Zorb") == std::string::npos && fit.find("Users") == std::string::npos, "log line: no part of the user folder after the cut");
    Check(coop::LogFitLine("short") == "short", "log line: a short line is kept");
    Check(coop::LogFitLine(std::string(1022, 'a') + "\xc3\xa9") == std::string(1022, 'a'), "log line: never cut inside a UTF-8 sequence");
    Check(coop::LogFitLine(std::string(1021, 'a') + "\xc3\xa9") == std::string(1021, 'a') + "\xc3\xa9", "log line: a whole sequence at the end kept");
    Check(coop::LogFitLine(std::string(1020, 'a') + "\xe2\x82\xac\xe2\x82\xac") == std::string(1020, 'a') + "\xe2\x82\xac",
          "log line: a 3-byte sequence over the limit dropped whole");
    Check(coop::LogFitLine(std::string(3000, 'b')).size() == coop::kLogLineMax, "log line: long ASCII cut at the limit");
}

void InboxTests() {
    Check(wire::InboxHasRoom(0, 0, wire::kMaxPacket), "inbox: empty queue takes a message");
    Check(!wire::InboxHasRoom(wire::kMaxInboxMsgs, 0, 10), "inbox: message count capped");
    Check(!wire::InboxHasRoom(10, wire::kMaxInboxBytes - 5, 10), "inbox: queued bytes capped");
    Check(wire::InboxHasRoom(10, wire::kMaxInboxBytes - 10, 10), "inbox: exactly full fits");
    // A 30 s stalled load with 15 guests each at the full per-peer budget is the worst real case: the cap is for memory
    // only and holds far more than a few seconds of normal play (< 150 module messages a second per peer).
    Check(wire::kMaxInboxMsgs >= 150u * 15u * 20u, "inbox: room for 20 s of 15 busy guests");
}

void OwnTests() {
    wire::OwnSave o;
    o.adam = 1800, o.credits = 900;
    o.slots[0] = 1, o.slots[1] = 3, o.slots[2] = 4, o.slots[3] = 0;
    o.available = {"ElectroBoltBasicPlasmid", "Sports_Boost_Tonic"};
    o.equipped = {{"ElectroBoltBasicPlasmid", 1}, {"Sports_Boost_Tonic", 2}};
    const wire::OwnSave r = wire::ParseOwnSave(wire::FormatOwnSave(o));
    Check(r.adam == 1800 && r.credits == 900, "own save: ADAM and money round trip");
    Check(r.slots[1] == 3 && r.slots[2] == 4, "own save: slots round trip");
    Check(r.available == o.available && r.equipped == o.equipped, "own save: plasmids and tonics round trip");
    const wire::OwnSave junk = wire::ParseOwnSave("garbage\nadam x\navailable \n\n\nequipped A\n");
    Check(junk.adam == -1 && junk.available.empty() && junk.equipped.empty(), "own save: junk lines ignored");
    Check(wire::SafeFilePart("..\\host:1") == "___host_1", "file part: no path characters");
    Check(wire::SafeFilePart("") == "unnamed", "file part: empty");
    Check(wire::OwnSaveHostKey(true, 76561190000000001ull, "1.2.3.4", 27970) == "steam-76561190000000001", "own key: Steam host by SteamID");
    Check(wire::OwnSaveHostKey(false, 76561190000000001ull, "127.0.0.1", 27970) == "127.0.0.1-27970", "own key: ENet host by address and port");
    Check(wire::OwnSaveHostKey(false, 0, "127.0.0.1", 27971) != wire::OwnSaveHostKey(false, 0, "127.0.0.1", 27970), "own key: the port tells hosts apart");
    Check(wire::OwnSaveHostKey(true, 0, "127.0.0.1", 27970).empty(), "own key: Steam with no SteamID has none");
    Check(wire::OwnSaveHostKey(false, 0, "", 27970).empty(), "own key: no address has none");
    Check(wire::SafeFilePart(wire::OwnSaveHostKey(false, 0, "..\\x", 1)).find_first_of("\\/.:") == std::string::npos, "own key: a file part, never a path");
    const std::set<std::string> others = {"WinterBlastBasicPlasmid"}, mine = {"IncinerationBasicPlasmid"};
    Check(wire::IsOwnNotStory("Sports_Boost_Tonic", others, mine), "join kit: a tonic is own");
    Check(wire::IsOwnNotStory("ResearchCamera", others, mine), "join kit: research is own");
    Check(wire::IsOwnNotStory("WinterBlastBasicPlasmid", others, mine), "join kit: another player's pickup is not the kit");
    Check(wire::IsOwnNotStory("IncinerationBasicPlasmid", others, mine), "join kit: my own buy is own");
    Check(!wire::IsOwnNotStory("ElectroBoltBasicPlasmid", others, mine), "join kit: the story plasmid stays");
}
void RiderTests() {
    using wire::RiderRespawnHoldMs;
    int q = 0;
    Check(RiderRespawnHoldMs(180000, q) == 0 && q == 0, "rider: one that lived 3 min is made again at once");
    Check(RiderRespawnHoldMs(3, q) == 5000 && q == 1, "rider: freed 3 ms after its spawn -> 5 s wait");
    Check(RiderRespawnHoldMs(1999, q) == 5000 && q == 2, "rider: second quick loss -> 5 s");
    Check(RiderRespawnHoldMs(40, q) == 30000 && q == 3, "rider: third quick loss in a row -> 30 s");
    Check(RiderRespawnHoldMs(10, q) == 30000 && q == 4, "rider: later quick losses stay at 30 s");
    Check(RiderRespawnHoldMs(2000, q) == 0 && q == 0, "rider: one that lived 2 s resets the streak");
    int churn = 0, spawns = 0;  // 53 s of a rider freed the tick after each spawn: 1334 spawns before
    for (uint32_t t = 0; t < 53000;) { ++spawns; t += 37 + RiderRespawnHoldMs(3, churn); }
    Check(spawns <= 4, "rider: a rider freed at every spawn is made at most 4 times in 53 s");
}
void PickupTests() {
    using wire::PickupStep;
    using wire::JudgeLocalPickup;
    Check(JudgeLocalPickup(false, true, 1500, 1000, false, false) == PickupStep::Provisional, "pickup: its box paused the game -> told now");
    Check(JudgeLocalPickup(false, true, 4000, 1000, false, false) == PickupStep::Wait, "pickup: a pause 3 s later is not its box");
    Check(JudgeLocalPickup(false, true, 900, 1000, false, false) == PickupStep::Wait, "pickup: a pause from before the use is not its box");
    Check(JudgeLocalPickup(true, true, 1500, 1000, false, true) == PickupStep::Wait, "pickup: still paused -> no undo yet");
    Check(JudgeLocalPickup(true, false, 0, 1000, false, true) == PickupStep::Undo, "pickup: told early, still here after unpause -> restore");
    Check(JudgeLocalPickup(true, false, 0, 1000, false, false) == PickupStep::Wait, "pickup: told early, wait not over -> wait");
    Check(JudgeLocalPickup(true, false, 0, 1000, true, false) == PickupStep::Final, "pickup: told early, now gone -> final");
    Check(JudgeLocalPickup(false, false, 0, 1000, true, false) == PickupStep::Final, "pickup: gone -> final");
    Check(JudgeLocalPickup(false, false, 0, 1000, false, true) == PickupStep::Refused, "pickup: never told, still here -> refused, nothing sent");
}

void SteamTests() {
    namespace sn = coop::steamnet;
    uint64_t id = 0;
    Check(sn::ParseSteamId("76561197960265729", id) && id == 76561197960265729ull, "steamid: individual account parsed");
    Check(sn::ParseSteamId("  76561197960265729  ", id), "steamid: spaces around are fine");
    id = 7;
    Check(!sn::ParseSteamId("", id) && !sn::ParseSteamId(nullptr, id) && id == 7, "steamid: empty refused, id untouched");
    Check(!sn::ParseSteamId("76561197960265728", id), "steamid: account number 0 refused");
    Check(!sn::ParseSteamId("103582791429521408", id), "steamid: group (clan) id refused");
    Check(!sn::ParseSteamId("90071992547409920", id), "steamid: other universe refused");
    Check(!sn::ParseSteamId("7656119796026572x", id), "steamid: trailing garbage refused");
    Check(!sn::ParseSteamId("-76561197960265729", id) && !sn::ParseSteamId("+76561197960265729", id), "steamid: sign refused");
    Check(!sn::ParseSteamId("0x0110000100000001", id), "steamid: hex refused");
    Check(!sn::ParseSteamId("99999999999999999999999", id), "steamid: overflow refused");
    Check(sn::SteamIdString(76561197960265729ull) == "76561197960265729", "steamid: printed in decimal");
    const std::string cs = sn::ConnectStringFor(76561197960265729ull);
    Check(cs == "-coopjoinsteam=76561197960265729", "connect string: format");
    uint64_t host = 0;
    Check(sn::ParseConnectString(cs.c_str(), host) && host == 76561197960265729ull, "connect string: round trip");
    Check(sn::ParseConnectString("game.exe +coopjoinsteam=76561197960265729 -x", host), "connect string: inside a command line");
    Check(!sn::ParseConnectString("-coopjoin=127.0.0.1", host), "connect string: ENet join is not one");
    Check(!sn::ParseConnectString("-coopjoinsteam=", host) && !sn::ParseConnectString(nullptr, host), "connect string: empty refused");
    Check(!sn::ParseConnectString("-coopjoinsteam=765611979602657290000000000000000", host), "connect string: too long refused");
    Check(!sn::ParseConnectString("-coopjoinsteam=103582791429521408", host), "connect string: group id refused");
    using sn::AcceptVerdict;
    Check(sn::DecideAccept(0, 18, false, 0, false) == AcceptVerdict::Accept, "accept: open host takes anyone");
    Check(sn::DecideAccept(18, 18, false, 0, false) == AcceptVerdict::Full, "accept: full at the slot limit");
    Check(sn::DecideAccept(18, 18, true, 76561197960265729ull, true) == AcceptVerdict::Full, "accept: full wins over friends");
    Check(sn::DecideAccept(1, 18, true, 76561197960265729ull, true) == AcceptVerdict::Accept, "accept: FriendsOnly lets a friend in");
    Check(sn::DecideAccept(1, 18, true, 76561197960265729ull, false) == AcceptVerdict::NotFriend, "accept: FriendsOnly refuses a stranger");
    Check(sn::DecideAccept(1, 18, true, 0, true) == AcceptVerdict::NotFriend, "accept: FriendsOnly refuses an unknown SteamID");
}
// BS1's mode tests reuse short names in nested blocks (copied as they are).
#pragma warning(push)
#pragma warning(disable : 4456)
void NewModeTests() {
    using namespace coop;
    using namespace wire;
    // Mode caps in the Hello (BS1 0.1.4 bits): a 35-byte (protocol-4, pre-caps) Hello has none; unknown bits are masked.
    uint8_t hello[39] = {};
    Check(HelloCaps(hello, 35, 35) == 0, "caps: old Hello has no caps");
    const uint32_t all = 0xFFFFFFFFu;
    memcpy(hello + 35, &all, 4);
    Check(HelloCaps(hello, 39, 35) == kKnownCaps, "caps: unknown bits masked");
    Check(HelloCaps(hello, 38, 35) == 0, "caps: a cut caps field reads as none");
    Check(CapsSatisfy(0, 0) && !CapsSatisfy(0, kCapHackHold) && CapsSatisfy(kCapHackHold | kCapEscort, kCapHackHold),
          "caps: subset rule");
    Check(CapsSatisfy(0xFFFFFFF0u & ~kKnownCaps, 0) && !CapsSatisfy(0xFFFFFFF0u & ~kKnownCaps, kCapHackHold),
          "caps: unknown bits never satisfy a known need");
    Check(MissingCapsText(kCapHackHold).find("Hack and Hold") != std::string::npos, "caps: refusal names the mode");
    Check(MissingCapsText(kCapEscort).find("Little Sister Escort") != std::string::npos &&
              MissingCapsText(kCapJuggernaut | kCapInfection).find("Infection") != std::string::npos,
          "caps: escort / juggernaut / infection refusals name the mode");
    // Modes: the classic ones need nothing (old clients keep joining them), each new one its own bit.
    Check(ModeNeedsCaps(kWmOff) == 0 && ModeNeedsCaps(kWmFfa) == 0 && ModeNeedsCaps(kWmTdm) == 0 && ModeNeedsCaps(kWmHorde) == 0,
          "modes: classic modes need no caps");
    Check(ModeNeedsCaps(kWmHackHold) == kCapHackHold && ModeNeedsCaps(kWmEscort) == kCapEscort && ModeNeedsCaps(kWmTug) == kCapEscort &&
              ModeNeedsCaps(kWmJugg) == kCapJuggernaut && ModeNeedsCaps(kWmInfect) == kCapInfection,
          "modes: each new mode needs its BS1 cap bit");
    Check(ModeBase(kWmHackHold) == kWmTdm && ModeBase(kWmTug) == kWmTdm && ModeBase(kWmEscort) == kWmHorde &&
              ModeBase(kWmJugg) == kWmFfa && ModeBase(kWmInfect) == kWmFfa && ModeBase(kWmTdm) == kWmTdm && ModeBase(200) == kWmOff,
          "modes: base modes");
    // A classic-modes-only build (the public release): off / FFA / TDM / Horde only, and its Hello lists no new-mode caps.
    {
        bool classic = true, newer = true, all = true;
        for (uint8_t m : {kWmOff, kWmFfa, kWmTdm, kWmHorde}) classic = classic && ModeOffered(m, true);
        for (uint8_t m : {kWmHackHold, kWmEscort, kWmTug, kWmJugg, kWmInfect}) newer = newer && !ModeOffered(m, true);
        for (uint8_t m = kWmOff; m < kWmModes; ++m) all = all && ModeOffered(m, false);
        Check(classic && newer, "modes: a classic-only build offers off / FFA / TDM / Horde only");
        Check(all && !ModeOffered(kWmModes, false) && !ModeOffered(200, true), "modes: a full build offers every mode, no unknown one");
        Check(OwnCaps(true) == 0 && OwnCaps(false) == kKnownCaps && !CapsSatisfy(OwnCaps(true), ModeNeedsCaps(kWmHackHold)) &&
                  CapsSatisfy(OwnCaps(true), ModeNeedsCaps(kWmHorde)),
              "modes: a classic-only build's Hello lacks the newer modes' caps");
    }
    // Message routing: 138-140 host-only, 141/142 to the host only (never relayed).
    for (int t : {138, 139, 140}) {
        uint8_t to = kToAll;
        Check(!RouteClientMessage(static_cast<uint8_t>(t), to) && !ClientAcceptMsg(static_cast<uint8_t>(t), 2) &&
                  ClientAcceptMsg(static_cast<uint8_t>(t), kToHost),
              "modes: state messages 138-140 are host-only");
    }
    for (int t : {141, 142}) {
        uint8_t to = 3;
        Check(RouteClientMessage(static_cast<uint8_t>(t), to) && to == kToHost && !ClientAcceptMsg(static_cast<uint8_t>(t), kToHost),
              "modes: reports 141/142 go to the host only");
    }
    {
        HhClaim c;
        c.roundId = 9, c.index = 5;
        uint8_t b[8];
        HhClaim r;
        const size_t n = HackHoldWriteClaim(c, b, sizeof(b));
        Check(n == 4 && HackHoldParseClaim(b, n, &r) && r.roundId == 9 && r.index == 5, "hackhold: claim round trip");
        Check(!HackHoldParseClaim(b, n - 1, &r) && !HackHoldParseClaim(b, n + 1, &r), "hackhold: claim of the wrong size refused");
        b[3] = kHhMaxMachines;
        Check(!HackHoldParseClaim(b, n, &r), "hackhold: claim past the machine list refused");
        c.index = kHhMaxMachines;
        Check(HackHoldWriteClaim(c, b, sizeof(b)) == 0, "hackhold: writer refuses an index past the list");
        Check(HackHoldMayHeal(0xFF, 0) && HackHoldMayHeal(0, 0) && !HackHoldMayHeal(1, 0) && !HackHoldMayHeal(0, 0xFF),
              "hackhold: a held station heals only its team, a neutral one anyone");
    }
    {
        RoWire w;
        w.mode = kRoInfect;
        w.roundId = 7;
        w.n = 3;
        w.ids[0] = 2, w.ids[1] = 0, w.ids[2] = 231;
        uint8_t b[64];
        const size_t n = RolesWrite(w, b, sizeof(b));
        RoWire r;
        Check(n == 8 && RolesParse(b, n, &r) && r.n == 3 && r.ids[2] == 231 && r.roundId == 7, "roles: round trip");
        b[6] = 2;  // duplicate id
        Check(!RolesParse(b, n, &r), "roles: duplicate id refused");
        Check(!RolesParse(b, n - 1, &r), "roles: wrong size refused");
        w.mode = kRoJugg;
        const size_t n2 = RolesWrite(w, b, sizeof(b));
        Check(n2 && !RolesParse(b, n2, &r), "roles: two juggernauts refused");
        RoDamage d;
        d.roundId = 3, d.attacker = 4, d.amount = 120;
        const size_t dn = RolesWriteDamage(d, b, sizeof(b));
        RoDamage e;
        Check(dn == 6 && RolesParseDamage(b, dn, &e) && e.attacker == 4 && e.amount == 120, "roles: damage report round trip");
        d.amount = 5000;
        Check(!RolesParseDamage(b, RolesWriteDamage(d, b, sizeof(b)), &e), "roles: oversized damage refused");
        Check(JuggDamagePlausible(100, 0, 1000) && !JuggDamagePlausible(200, 1000, 1000) && !JuggDamagePlausible(0, 0, 1000),
              "roles: damage beyond the juggernaut's health in one life refused");
        Check(InfectionOutcome(1, 4) == 1 && InfectionOutcome(0, 4) == 2 && InfectionOutcome(1, 2) == 0 && InfectionOutcome(2, 4) == 0 &&
                  InfectionOutcome(0, 1) == 0,
              "infection: last survivor / everyone infected (2+ players) / going on");
    }
    // State round trip and refusals (BS1 tests).
    HhWireEntry e[3] = {{kHhTurret, 0, 0, 1.f, 2.f, 3.f}, {kHhCamera, 0xFF, kHhFlagCapturing, -5.f, 6.f, 7.f},
                        {kHhHealth, 1, 0, 100.f, 200.f, -300.f}};
    uint8_t buf[600];
    const size_t n = HackHoldWriteState(42, e, 3, buf, sizeof(buf));
    HhWireEntry r[8];
    uint16_t round = 0;
    Check(n == 5 + 3 * 15 && HackHoldParseState(buf, n, &round, r, 8) == 3 && round == 42 && r[1].owner == 0xFF &&
              r[2].kind == kHhHealth && r[2].z == -300.f && r[1].flags == kHhFlagCapturing,
          "hackhold: state round trip");
    Check(HackHoldParseState(buf, n - 1, &round, r, 8) < 0 && HackHoldParseState(buf, n + 1, &round, r, 8) < 0,
          "hackhold: state with a wrong size refused");
    uint8_t bad[600];
    memcpy(bad, buf, n);
    bad[5 + 1] = 2;  // owner 2
    Check(HackHoldParseState(bad, n, &round, r, 8) < 0, "hackhold: owner other than red/blue/none refused");
    memcpy(bad, buf, n);
    bad[5] = kHhKinds;
    Check(HackHoldParseState(bad, n, &round, r, 8) < 0, "hackhold: unknown machine kind refused");
    memcpy(bad, buf, n);
    const float nan = std::numeric_limits<float>::quiet_NaN();
    memcpy(bad + 5 + 3, &nan, 4);
    Check(HackHoldParseState(bad, n, &round, r, 8) < 0, "hackhold: NaN coordinate refused");
    memcpy(bad, buf, n);
    bad[4] = 200;
    Check(HackHoldParseState(bad, n, &round, r, 8) < 0, "hackhold: too many machines refused");
    Check(HackHoldWriteState(1, e, kHhMaxMachines + 1, buf, sizeof(buf)) == 0, "hackhold: writer caps machines");
    // Paths: round trip, chunking under 1000 bytes, bad characters refused.
    std::vector<std::string> paths;
    for (int i = 0; i < kHhMaxMachines; ++i) paths.push_back("4-Recreation.Turret_" + std::string(90, 'a') + std::to_string(i));
    std::vector<const char*> pp;
    for (auto& x : paths) pp.push_back(x.c_str());
    int first = 0, chunks = 0, got = 0;
    struct Ctx { std::vector<std::string>* p; int ok; };
    std::vector<std::string> seen(kHhMaxMachines);
    Ctx ctx{&seen, 0};
    while (first < kHhMaxMachines) {
        uint8_t pb[1000];
        int wrote = 0;
        const size_t len = HackHoldWritePaths(7, pp.data(), first, kHhMaxMachines - first, pb, sizeof(pb), &wrote);
        if (!len || !wrote) break;
        ++chunks;
        got += HackHoldParsePaths(pb, len, &round, [](void* c, int i, const char* t, size_t l) {
            (*static_cast<Ctx*>(c)->p)[i] = std::string(t, l);
        }, &ctx);
        first += wrote;
    }
    Check(got == kHhMaxMachines && chunks > 1 && seen[31] == paths[31], "hackhold: paths chunked and read back");
    uint8_t pb[64];
    const char* evil[] = {"Map.Turret\n"};
    int w = 0;
    const size_t pl = HackHoldWritePaths(1, evil, 0, 1, pb, sizeof(pb), &w);
    Check(HackHoldParsePaths(pb, pl, &round, nullptr, nullptr) < 0, "hackhold: path with a control character refused");
    pb[4] = 5;  // claims 5 paths, has 1
    Check(HackHoldParsePaths(pb, pl, &round, nullptr, nullptr) < 0, "hackhold: path count past the data refused");
    // Host checks of a hack claim and the target rule.
    Check(HackHoldPlausibleHack(300.f, false, 0xFFFFFFFFu), "hackhold: hack in reach accepted");
    Check(!HackHoldPlausibleHack(kHhHackReach + 1.f, false, 0xFFFFFFFFu), "hackhold: hack from far away refused");
    Check(!HackHoldPlausibleHack(100.f, true, 0xFFFFFFFFu), "hackhold: hack by a dead player refused");
    Check(!HackHoldPlausibleHack(100.f, false, 500), "hackhold: hacks too fast refused");
    Check(!HackHoldPlausibleHack(nan, false, 0xFFFFFFFFu), "hackhold: NaN distance refused");
    Check(HackHoldMayAttack(0, 1) && HackHoldMayAttack(1, 0) && !HackHoldMayAttack(0, 0) && !HackHoldMayAttack(0xFF, 1) &&
              !HackHoldMayAttack(1, 0xFF),
          "hackhold: machines attack the other team only");
    const uint8_t owners[5] = {0, 1, 1, 0xFF, 1};
    int pts[2];
    HackHoldPoints(owners, 5, 2, pts);
    Check(pts[0] == 2 && pts[1] == 6, "hackhold: points per held machine");
    // Server list: the new mode string.
    Check(serverlist::NormalizeMode("HackHold") == "hackhold" && std::string(serverlist::ModeDisplay("hackhold")) == "Hack and Hold" &&
              serverlist::ModeIsPvp("hackhold") && serverlist::ModeHasTeams("hackhold") && !serverlist::ModeHasTeams("ffa"),
          "serverlist: hackhold mode");
    Check(serverlist::NormalizeMode("Tug") == "tug" && serverlist::NormalizeMode("escort") == "escort" &&
              serverlist::NormalizeMode("JUGG") == "juggernaut" && serverlist::NormalizeMode("infect") == "infection" &&
              serverlist::ModeHasTeams("tug") && !serverlist::ModeIsPvp("escort") && serverlist::ModeIsPvp("infection") &&
              !serverlist::ModeHasTeams("juggernaut"),
          "serverlist: new mode tags (escort co-op, tug teams, juggernaut and infection PvP)");
    // Escort wire (message 96): round trip, refusals, tug rules, stop picking.
    {
        EsWire w;
        w.mode = kEsModeTug;
        w.roundId = 7;
        w.phase = kEsWalking;
        w.hpPct = 80;
        w.stops = 0;
        w.pushTeam = 1;
        w.progress = -0.25f;
        w.sx = 100.f, w.sy = -200.f, w.sz = 30.f, w.gx = 5.f;
        strcpy_s(w.path, "4-Recreation.Gatherer12");
        uint8_t buf[200];
        const size_t n = EscortWrite(w, buf, sizeof(buf));
        EsWire r;
        Check(n == kEsFixed + strlen(w.path) && EscortParse(buf, n, &r) && r.mode == kEsModeTug && r.roundId == 7 &&
                  r.pushTeam == 1 && r.progress == -0.25f && r.sy == -200.f && !strcmp(r.path, w.path),
              "escort: round trip");
        Check(!EscortParse(buf, n - 1, &r), "escort: wrong size refused");
        uint8_t bad[200];
        memcpy(bad, buf, n);
        bad[8] = 2;
        Check(!EscortParse(bad, n, &r), "escort: push team 2 refused");
        memcpy(bad, buf, n);
        const float big = 2.f;
        memcpy(bad + 9, &big, 4);
        Check(!EscortParse(bad, n, &r), "escort: progress out of range refused");
        memcpy(bad, buf, n);
        const float nan = std::nanf("");
        memcpy(bad + 13, &nan, 4);
        Check(!EscortParse(bad, n, &r), "escort: NaN position refused");
        memcpy(bad, buf, n);
        bad[38] = '/';
        Check(!EscortParse(bad, n, &r), "escort: bad path char refused");
        memcpy(bad, buf, n);
        bad[6] = 3;  // stop 3 of 0
        Check(!EscortParse(bad, n, &r), "escort: stop past the stop count refused");
        Check(TugPushTeam(2, 1) == 0 && TugPushTeam(1, 3) == 1 && TugPushTeam(2, 2) == 0xFF && TugPushTeam(0, 0) == 0xFF,
              "escort: tug push team = more players, tie stops");
        Check(TugStep(0.f, 0, 1.f, 0.1f) > 0.09f && TugStep(0.f, 1, 1.f, 0.1f) < -0.09f && TugStep(0.95f, 0, 1.f, 0.1f) == 1.f &&
                  TugStep(0.3f, 0xFF, 5.f, 0.1f) == 0.3f,
              "escort: tug step direction, clamp, tie");
        const float pts[] = {0, 0, 0, 1000, 0, 0, 3000, 0, 0, 3000, 2500, 0, 50000, 0, 0};
        const float start[3] = {10, 10, 0};
        int out[8];
        const int got = EscortPickStops(pts, 5, start, 4, 800.f, 4000.f, out);
        Check(got == 4 && out[0] == 0 && out[1] == 3 && out[2] == 1 && out[3] == 2, "escort: stops start nearest, far legs, no unreachable");
        Check(IsSisterMeshPath("GathererGirl.GathererGirl") && !IsSisterMeshPath("HA_Anim.LS_Mesh") && !IsSisterMeshPath("") &&
                  !IsSisterMeshPath(nullptr) && !IsSisterMeshPath("GathererGirl.GathererGirl2"),
              "escort: the Little Sister mesh path is exact");
        Check(ReplicaNeedsSisterMesh("GathererGirl.GathererGirl", "HA_Anim.LS_Mesh") && ReplicaNeedsSisterMesh("GathererGirl.GathererGirl", "") &&
                  !ReplicaNeedsSisterMesh("GathererGirl.GathererGirl", "GathererGirl.GathererGirl") &&
                  !ReplicaNeedsSisterMesh("HA_Anim.LS_Mesh", "HA_Anim.BJ_Mesh") && !ReplicaNeedsSisterMesh("", "HA_Anim.LS_Mesh"),
              "escort: a guest replica takes her mesh only when the host's body wears it and the replica does not");
        Check(ParsePvpArg("") == kPvpArgStatus && ParsePvpArg("status") == kPvpArgStatus && ParsePvpArg("on") == kPvpArgOn &&
                  ParsePvpArg("1") == kPvpArgOn && ParsePvpArg("off") == kPvpArgOff && ParsePvpArg("0") == kPvpArgOff,
              "pvp arg: status and on/off");
        Check(ParsePvpArg("scores") == kPvpArgScores && ParsePvpArg("reset") == kPvpArgReset &&
                  ParsePvpArg("score") == kPvpArgUnknown && ParsePvpArg("onn") == kPvpArgUnknown,
              "pvp arg: scores/reset report only, typos change nothing");
        {
            // 0-1-2-3 in a line, 1-4 a branch, 5 alone; a link to a bad index is ignored.
            const std::vector<std::vector<int>> links = {{1}, {0, 2, 4}, {1, 3, 99}, {2}, {1}, {}};
            const std::vector<int> p = LinkPath(links, 0, 3);
            Check(p == std::vector<int>({0, 1, 2, 3}), "escort: walk path over the node links");
            Check(LinkPath(links, 4, 3) == std::vector<int>({4, 1, 2, 3}) && LinkPath(links, 2, 2) == std::vector<int>({2}),
                  "escort: branch path and a path to itself");
            Check(LinkPath(links, 0, 5).empty() && LinkPath(links, -1, 2).empty() && LinkPath(links, 0, 6).empty(),
                  "escort: no path to an unlinked node or a bad index");
        }
        Check(RoleHitCounts(true, false) && RoleHitCounts(false, true) && !RoleHitCounts(false, false) && !RoleHitCounts(true, true),
              "roles: only hits across the role line count");
        {
            const int ids[3] = {1, 2, 3}, dealt[3] = {50, 300, 300};
            Check(NextJuggernaut(0, 2, ids, dealt, 3, 9) == 2, "roles: the juggernaut's killer is next");
            Check(NextJuggernaut(0, -2, ids, dealt, 3, 9) == 2 && NextJuggernaut(0, 0, ids, dealt, 3, 9) == 2,
                  "roles: no player killer (world / himself): most damage this life is next");
            const int none[3] = {0, 0, 0};
            Check(NextJuggernaut(0, 205, ids, none, 3, 9) == 9 && NextJuggernaut(0, -1, ids, none, 0, -1) == -1,
                  "roles: nobody hurt him: the random pick (or none)");
        }
        Check(MatchAllArrived(0, 0, true) && MatchAllArrived(0, 0, false), "match start: solo never waits");
        Check(!MatchAllArrived(1, 1, true), "match start: guest already on the map waits for the host's level sync");
        Check(MatchAllArrived(1, 1, false) && MatchAllArrived(3, 2, false), "match start: everyone on the map, sync done");
        Check(!MatchAllArrived(1, 2, false), "match start: a player still travelling");
    }
}
#pragma warning(pop)
void StandInTests() {
    using namespace coop;
    Check(IsEqualGUID(kIID_IDirectInput8A, IID_IDirectInput8A) && IsEqualGUID(kIID_IDirectInput8W, IID_IDirectInput8W) &&
              IsEqualGUID(kIID_IDirectInputDevice8A, IID_IDirectInputDevice8A) &&
              IsEqualGUID(kIID_IDirectInputDevice8W, IID_IDirectInputDevice8W),
          "stand-in: IIDs match dinput.h");
    auto* m = static_cast<IDirectInputDevice8W*>(CreateStandInDevice(StandInKind::Mouse, true));
    Check(m && IsStandInDevice(m), "stand-in: mouse created and recognised");
    if (!m) return;
    // The game's startup sequence on the system mouse (formats by size only: no dinput8.lib here).
    const DIDATAFORMAT mouseFmt{sizeof(DIDATAFORMAT), sizeof(DIOBJECTDATAFORMAT), DIDF_RELAXIS, sizeof(DIMOUSESTATE2), 0, nullptr};
    const DIDATAFORMAT kbdFmt{sizeof(DIDATAFORMAT), sizeof(DIOBJECTDATAFORMAT), DIDF_RELAXIS, 256, 0, nullptr};
    Check(m->SetDataFormat(&mouseFmt) == DI_OK, "stand-in: SetDataFormat ok");
    Check(m->SetDataFormat(nullptr) == DIERR_INVALIDPARAM, "stand-in: SetDataFormat null refused");
    DIPROPDWORD p{};
    p.diph.dwSize = sizeof(p);
    p.diph.dwHeaderSize = sizeof(p.diph);
    p.diph.dwHow = DIPH_DEVICE;
    p.dwData = 1024;
    Check(m->SetProperty(DIPROP_BUFFERSIZE, &p.diph) == DI_OK, "stand-in: SetProperty buffer size ok");
    p.dwData = DIPROPAXISMODE_REL;
    Check(m->SetProperty(DIPROP_AXISMODE, &p.diph) == DI_OK, "stand-in: SetProperty axis mode ok");
    p.dwData = 0;
    Check(m->GetProperty(DIPROP_BUFFERSIZE, &p.diph) == DI_OK && p.dwData == 1024, "stand-in: GetProperty returns the buffer size set");
    Check(m->GetProperty(DIPROP_RANGE, &p.diph) == DIERR_UNSUPPORTED, "stand-in: unknown property unsupported");
    Check(m->SetCooperativeLevel(nullptr, DISCL_FOREGROUND | DISCL_EXCLUSIVE) == DI_OK, "stand-in: SetCooperativeLevel ok");
    Check(m->Acquire() == DI_OK && m->Acquire() == DI_NOEFFECT, "stand-in: Acquire ok, then no effect");
    Check(m->Poll() == DI_NOEFFECT, "stand-in: Poll has nothing to do");
    DIMOUSESTATE2 st;
    memset(&st, 0xCD, sizeof(st));
    Check(m->GetDeviceState(sizeof(st), &st) == DI_OK && st.lX == 0 && st.lY == 0 && st.lZ == 0 && st.rgbButtons[0] == 0 &&
              st.rgbButtons[7] == 0,
          "stand-in: GetDeviceState zero-fills");
    Check(m->GetDeviceState(sizeof(st), nullptr) == DIERR_INVALIDPARAM, "stand-in: GetDeviceState null refused");
    DIDEVICEOBJECTDATA ev[4];
    DWORD n = 4;
    Check(m->GetDeviceData(sizeof(ev[0]), ev, &n, 0) == DI_OK && n == 0, "stand-in: GetDeviceData has no events");
    n = INFINITE;
    Check(m->GetDeviceData(sizeof(ev[0]), nullptr, &n, DIGDD_PEEK) == DI_OK && n == 0, "stand-in: event count query is 0");
    Check(m->GetDeviceData(sizeof(ev[0]), ev, nullptr, 0) == DIERR_INVALIDPARAM, "stand-in: GetDeviceData null count refused");
    DIDEVICEINSTANCEW di{};
    di.dwSize = sizeof(di);
    Check(m->GetDeviceInfo(&di) == DI_OK && GET_DIDEVICE_TYPE(di.dwDevType) == DI8DEVTYPE_MOUSE &&
              IsEqualGUID(di.guidInstance, GUID_SysMouse),
          "stand-in: GetDeviceInfo says system mouse");
    DIDEVCAPS caps{};
    caps.dwSize = sizeof(caps);
    Check(m->GetCapabilities(&caps) == DI_OK && (caps.dwFlags & DIDC_ATTACHED) && GET_DIDEVICE_TYPE(caps.dwDevType) == DI8DEVTYPE_MOUSE,
          "stand-in: GetCapabilities mouse, attached");
    Check(m->Unacquire() == DI_OK && m->Unacquire() == DI_NOEFFECT, "stand-in: Unacquire ok, then no effect");
    void* q = nullptr;
    Check(m->QueryInterface(IID_IDirectInputDevice8W, &q) == S_OK && q == m, "stand-in: QueryInterface own IID");
    Check(m->QueryInterface(IID_IDirectInputDevice8A, &q) == E_NOINTERFACE && !q, "stand-in: QueryInterface other version refused");
    Check(m->AddRef() == 3 && m->Release() == 2 && m->Release() == 1, "stand-in: refcount");
    Check(m->Release() == 0, "stand-in: last Release frees");

    auto* k = static_cast<IDirectInputDevice8A*>(CreateStandInDevice(StandInKind::Keyboard, false));
    Check(k && IsStandInDevice(k), "stand-in: ANSI keyboard created and recognised");
    if (!k) return;
    BYTE keys[256];
    memset(keys, 0xCD, sizeof(keys));
    Check(k->SetDataFormat(&kbdFmt) == DI_OK && k->GetDeviceState(sizeof(keys), keys) == DI_OK && keys[0] == 0 && keys[255] == 0,
          "stand-in: keyboard state zero-filled");
    DIDEVICEINSTANCEA dia{};
    dia.dwSize = sizeof(dia);
    Check(k->GetDeviceInfo(&dia) == DI_OK && GET_DIDEVICE_TYPE(dia.dwDevType) == DI8DEVTYPE_KEYBOARD &&
              IsEqualGUID(dia.guidInstance, GUID_SysKeyboard),
          "stand-in: ANSI GetDeviceInfo says system keyboard");
    DIDEVICEINSTANCEW wrong{};
    wrong.dwSize = sizeof(wrong);  // the W size on the A interface
    Check(k->GetDeviceInfo(reinterpret_cast<DIDEVICEINSTANCEA*>(&wrong)) == DIERR_INVALIDPARAM, "stand-in: GetDeviceInfo checks dwSize");
    void* q2 = nullptr;
    Check(k->QueryInterface(IID_IDirectInputDevice8A, &q2) == S_OK && q2 == k, "stand-in: ANSI QueryInterface");
    k->Release();
    Check(k->Release() == 0, "stand-in: ANSI last Release frees");

    // Read hooks see each read with its result (input isolation filters stand-in reads too).
    static int states = 0, datas = 0;
    SetStandInReadHooks([](void*, DWORD, void*, HRESULT hr) { ++states; return hr; },
                        [](void*, DWORD, void*, DWORD* inOut, DWORD, DWORD cap, HRESULT hr) {
                            ++datas;
                            return inOut && cap == 4 && *inOut == 0 ? hr : E_FAIL;
                        });
    auto* h = static_cast<IDirectInputDevice8W*>(CreateStandInDevice(StandInKind::Mouse, true));
    n = 4;
    Check(h->GetDeviceState(sizeof(st), &st) == DI_OK && h->GetDeviceData(sizeof(ev[0]), ev, &n, 0) == DI_OK && states == 1 && datas == 1,
          "stand-in: read hooks run with the caller's capacity");
    SetStandInReadHooks(nullptr, nullptr);
    h->Release();
    int notStandIn = 0;
    void* fake = &notStandIn;
    Check(!IsStandInDevice(&fake) && !IsStandInDevice(nullptr), "stand-in: other objects not recognised");
}

// Bound wire strings (wire_str.h): fixed fields and length-prefixed strings are never cut, never read past.
void WireStrTests() {
    char f[8];
    Check(wire::Put(f, std::string("abcdefg")) && std::string(f) == "abcdefg", "wire: 7 chars fit a field of 8");
    Check(!wire::Put(f, std::string("abcdefgh")) && f[0] == 0, "wire: 8 chars do not fit (field left empty, not cut)");
    Check(!wire::Put(f, std::string("ab\0cd", 5)) && f[0] == 0, "wire: a string with a NUL inside is refused");
    Check(!wire::Put(f, static_cast<const char*>(nullptr)) && f[0] == 0, "wire: null source refused");
    Check(wire::Put(f, "") && f[0] == 0, "wire: empty string fits");
    char p160[160];
    const std::string path159(159, 'p');
    Check(wire::Put(p160, path159) && strlen(p160) == 159, "wire: 159-char path fits 160");
    Check(!wire::Put(p160, path159 + "q") && p160[0] == 0, "wire: 160-char path does not fit 160 (not cut to 159)");
    char full[4] = {'a', 'b', 'c', 'd'};
    Check(!wire::Terminated(full), "wire: unterminated field refused");
    std::string out = "x";
    Check(!wire::Get(full, out) && out.empty(), "wire: Get of an unterminated field gives nothing");
    char ok4[4] = {'a', 'b', 0, 'z'};
    Check(wire::Terminated(ok4) && wire::Get(ok4, out) && out == "ab", "wire: terminated field read up to its NUL");
    char a[4] = "ab", b[6] = {'1', '2', '3', '4', '5', '6'};
    Check(wire::AllTerminated(a, ok4) && !wire::AllTerminated(a, b) && !wire::AllTerminated(b, a), "wire: AllTerminated checks every field");
    const uint8_t pay[] = {'h', 'i', 0, 'x'};
    Check(wire::Get(pay, sizeof(pay), 10, out) && out == "hi", "wire: payload string read to its NUL");
    Check(!wire::Get(pay, 2, 10, out) && out.empty(), "wire: payload with no NUL inside refused");
    Check(!wire::Get(pay, sizeof(pay), 1, out), "wire: payload string over its cap refused");
    uint8_t map32[32];
    memset(map32, 'm', sizeof(map32));
    Check(!wire::Get(map32, 32, 31, out), "wire: a 32-byte map header with no NUL refused (never cut to 31)");
    Check(wire::Fits(std::string(255, 'a'), 255) && !wire::Fits(std::string(256, 'a'), 255) && !wire::Fits("abc", 2),
          "wire: Fits caps");
    const uint8_t nul[] = {'a', 0, 'b'};
    Check(wire::BodyOk(nul, 1, 5) && !wire::BodyOk(nul, 3, 5) && !wire::BodyOk(nul, 3, 2), "wire: BodyOk refuses NUL or oversize");

    // State batches: a name or map over its cap goes empty, never cut.
    using namespace coop;
    std::vector<CompactState> in(1);
    in[0].id = 1;
    in[0].hasInfo = true;
    in[0].name = "Somebody";
    in[0].map = std::string(40, 'm');
    size_t next = 0;
    std::vector<uint8_t> pkt;
    std::vector<CompactState> got;
    Check(EncodeStateBatch(in, &next, pkt) && DecodeStateBatch(pkt.data(), pkt.size(), got) && got.size() == 1 &&
              got[0].name == "Somebody" && got[0].map.empty(),
          "batch: overlong map sent empty, not cut");
    in[0].map = "Ryan_Amusements";
    in[0].name = std::string(30, 'n');
    next = 0;
    Check(EncodeStateBatch(in, &next, pkt) && DecodeStateBatch(pkt.data(), pkt.size(), got) && got.size() == 1 &&
              got[0].name.empty() && got[0].map == "Ryan_Amusements",
          "batch: overlong name sent empty, not cut");
    in[0].name = "ok";
    next = 0;
    EncodeStateBatch(in, &next, pkt);
    pkt[pkt.size() - 3] = 0;  // a NUL inside the map
    Check(!DecodeStateBatch(pkt.data(), pkt.size(), got), "batch: NUL inside a map refused");

    // Hack and Hold paths: one over kHhMaxPath goes empty, never cut.
    const std::string lp = "Fontaine.Turret_" + std::string(kHhMaxPath, 'a');
    const char* one[] = {lp.c_str()};
    uint8_t hb[400];
    int wrote = 0;
    const size_t hl = HackHoldWritePaths(1, one, 0, 1, hb, sizeof(hb), &wrote);
    uint16_t round = 0;
    std::string seen = "x";
    HackHoldParsePaths(hb, hl, &round, [](void* c, int, const char* t, size_t l) { *static_cast<std::string*>(c) = std::string(t, l); }, &seen);
    Check(wrote == 1 && seen.empty(), "hackhold: overlong path sent empty, not cut");
}
}  // namespace

void KeypadKeyTests() {
    std::string c, d;
    Check(wire::SplitKeypadKey("RedLight.Script_748", c, d) == "RedLight.Script_748" && c.empty() && d.empty(), "keypad key: plain path");
    Check(wire::SplitKeypadKey("RedLight.Script_748#1919#MaintDoorKeypad", c, d) == "RedLight.Script_748" && c == "1919" &&
              d == "MaintDoorKeypad", "keypad key: code and door");
    Check(wire::SplitKeypadKey("A.B#1919#", c, d) == "A.B" && c == "1919" && d.empty(), "keypad key: no door label");
    Check(wire::SplitKeypadKey("A.B#19x9#Door", c, d) == "A.B" && c.empty() && d.empty(), "keypad key: non-digit code refused");
    Check(wire::SplitKeypadKey("A.B#12345678901234567#Door", c, d) == "A.B" && c.empty(), "keypad key: long code refused");
    Check(wire::SplitKeypadKey("A.B#1919#Do or", c, d) == "A.B" && c.empty() && d.empty(), "keypad key: bad door refused");
    Check(wire::SplitKeypadKey("A.B##Door", c, d) == "A.B" && c.empty(), "keypad key: empty code refused");
    Check(wire::WithinTrigger(100, 100, 50, 256, 128, 300), "trigger enter: inside the cylinder");
    Check(wire::WithinTrigger(500, 0, 0, 256, 128, 300), "trigger enter: within the slack");
    Check(!wire::WithinTrigger(9000, 0, 0, 256, 128, 300), "trigger enter: across the map refused");
    Check(wire::StoryLootClass("GUL_KeyItem"), "story loot: a key is shared");
    Check(wire::StoryLootClass("QuestItem_Something"), "story loot: a quest item is shared");
    Check(!wire::StoryLootClass("MachineGun_Bullet"), "story loot: ammo is the picker's");
    Check(!wire::StoryLootClass("Monkey_Cash"), "story loot: cash is the picker's even with 'key' in the name");
    Check(!wire::StoryLootClass(std::string(200, 'k')), "story loot: an over-long name is refused");
    Check(wire::StoryGiveAllowed("GUL_KeyItem", true, false, 0), "story give: a named key item is given once");
    Check(!wire::StoryGiveAllowed("GUL_KeyItem", true, true, 0), "story give: never twice for one body");
    Check(!wire::StoryGiveAllowed("GUL_KeyItem", false, false, 0), "story give: a class that is not an item is refused");
    Check(!wire::StoryGiveAllowed("GUL_KeyItem", true, false, 32), "story give: at most 32 a level");
    Check(!wire::StoryGiveAllowed("Rivet_Ammo", true, false, 0), "story give: ammo named by a peer is refused");
    Check(!wire::WithinTrigger(0, 0, 900, 256, 128, 300), "trigger enter: far above refused");
    Check(wire::WithinTrigger(0, 1000, 0, 0, 0, 1500) && !wire::WithinTrigger(0, 2000, 0, 0, 0, 1500), "trigger enter: volume by distance");
    Check(!wire::WithinTrigger(std::numeric_limits<float>::quiet_NaN(), 0, 0, 256, 128, 300), "trigger enter: NaN refused");
    // Little Sister asks (msg 106 kind 2): the asker near her in the host's world; asks and grants budgeted per peer.
    {
        Check(wire::SisterAskReachOk(250, 0, 0) && wire::SisterAskReachOk(400, -300, 200) && !wire::SisterAskReachOk(500, 400, 0) &&
                  !wire::SisterAskReachOk(20000, 0, 0), "sister ask: asker within reach of her");
        Check(!wire::SisterAskReachOk(std::numeric_limits<float>::quiet_NaN(), 0, 0) &&
                  !wire::SisterAskReachOk(0, std::numeric_limits<float>::infinity(), 0), "sister ask: NaN / infinite place refused");
        {
            wire::SisterTrack t;
            const float o[3] = {1000, 1000, 0}, nearO[3] = {1300, 1100, 40}, farO[3] = {1800, 1000, 0};
            Check(wire::SisterPlaceOk(nearO, o, t) && !wire::SisterPlaceOk(farO, o, t), "sister place: within reach of her owner");
            const float nan[3] = {std::numeric_limits<float>::quiet_NaN(), 0, 0}, inf[3] = {0, std::numeric_limits<float>::infinity(), 0};
            Check(!wire::SisterPlaceOk(nan, o, t) && !wire::SisterPlaceOk(o, inf, t), "sister place: NaN / infinite refused");
            t.have = true;
            const float h0[3] = {500, 1000, 0}, o0[3] = {1000, 1000, 0};
            for (int i = 0; i < 3; ++i) t.her[i] = h0[i], t.owner[i] = o0[i];
            const float trail[3] = {1100, 1000, 0}, o1[3] = {1250, 1000, 0};
            Check(wire::SisterPlaceOk(trail, o1, t), "sister place: trailing a walking owner");
            const float swing[3] = {1550, 1000, 0};
            Check(!wire::SisterPlaceOk(swing, o0, t), "sister place: a teleport-sized step the owner did not make refused");
            const float oFar[3] = {20000, -5000, 300}, hFar[3] = {20100, -5000, 300};
            Check(wire::SisterPlaceOk(hFar, oFar, t), "sister place: a step taken when the owner jumped too (level start, respawn)");
            const float hOff[3] = {20100, -5000, 300}, oNear[3] = {1500, 1000, 0};
            Check(!wire::SisterPlaceOk(hOff, oNear, t), "sister place: a jump away from the owner refused");
        }
        wire::SisterAskGate gate;
        bool all = true;
        for (int i = 0; i < wire::SisterAskGate::kAsksPerWindow; ++i) all = all && gate.AllowAsk(1, 1000 + i);
        Check(all && !gate.AllowAsk(1, 1100), "sister ask: asks capped per window");
        Check(gate.AllowAsk(2, 1100), "sister ask: the cap is per peer");
        Check(gate.AllowAsk(1, 1000 + wire::SisterAskGate::kWindowMs), "sister ask: a new window allows asks again");
        all = true;
        for (int i = 0; i < wire::SisterAskGate::kClaimsPerLevel; ++i) all = all && gate.AllowClaim(1);
        Check(all && !gate.AllowClaim(1) && gate.AllowClaim(2), "sister ask: grants capped per peer a level");
        gate.Reset();
        Check(gate.AllowClaim(1) && gate.AllowAsk(1, 1100), "sister ask: budgets reset at a level change");
    }
    // Story destructible breaks (msg 125): a guest's report goes to the host only; the host's share is accepted from
    // the host only; the claimant within reach; each actor once per level.
    {
        uint8_t to = 3;
        Check(wire::RouteClientMessage(125, to) && to == wire::kToHost, "break: a guest's report goes to the host");
        Check(wire::ClientAcceptMsg(125, wire::kToHost) && !wire::ClientAcceptMsg(125, 2) && !wire::ClientAcceptMsg(125, wire::kToAll),
              "break: accepted from the host only");
        Check(wire::BreakReachOk(1000, -2000, 300) && !wire::BreakReachOk(9000, 0, 0), "break: claimant within reach");
        Check(!wire::BreakReachOk(std::numeric_limits<float>::quiet_NaN(), 0, 0) &&
                  !wire::BreakReachOk(std::numeric_limits<float>::infinity(), 0, 0), "break: NaN / infinite place refused");
        wire::OnceGate once;
        Check(once.First("Gulag.NonPhysicalReactiveActor94") && !once.First("Gulag.NonPhysicalReactiveActor94") &&
                  once.Seen("Gulag.NonPhysicalReactiveActor94"), "break: once per actor");
        for (int i = 0; i < 600; ++i) once.First("L.A" + std::to_string(i));
        Check(!once.First("L.Extra"), "break: bounded per level");
        once.Reset();
        Check(once.First("Gulag.NonPhysicalReactiveActor94"), "break: reset per level");
    }
    wire::EnterBudget pb(3);
    Check(pb.Allow(1) && pb.Allow(1) && pb.Allow(1) && !pb.Allow(1), "trigger enter: per-peer budget");
    Check(pb.Allow(2), "trigger enter: budget per peer");
    pb.Reset();
    Check(pb.Allow(1), "trigger enter: budget reset per level");
    wire::KeypadRunGate g;
    Check(g.Allow(1, "L.Script_748", true, 0), "keypad gate: right code runs");
    Check(!g.Allow(1, "L.Script_748", true, 5000), "keypad gate: right code once per level");
    Check(!g.Allow(2, "L.Script_748", true, 9000), "keypad gate: right code once for every peer");
    Check(g.Allow(1, "L.Script_9", true, 9000), "keypad gate: another script's right code runs");
    Check(g.Allow(1, "L.Script_748", false, 10000), "keypad gate: first wrong code runs");
    Check(!g.Allow(1, "L.Script_748", false, 10500), "keypad gate: wrong codes rate-limited");
    uint32_t t = 10000;
    int ran = 1;
    for (int i = 0; i < 20; ++i) ran += g.Allow(1, "L.Script_748", false, t += 2000) ? 1 : 0;
    Check(ran == wire::KeypadRunGate::kWrongPerPeer, "keypad gate: wrong codes capped per peer");
    Check(g.Allow(2, "L.Script_748", false, t), "keypad gate: the cap is per peer");
    g.Reset();
    Check(g.Allow(1, "L.Script_748", true, t) && g.Allow(1, "L.Script_748", false, t), "keypad gate: reset per level");
}

void RepLifeTests() {
    // Announces held while the level loads: latest per id, oldest first, stale ones dropped, the store emptied.
    wire::HeldById h;
    const uint8_t a1[] = {1, 0, 'a'}, a1b[] = {1, 0, 'b'}, a2[] = {2, 0, 'c'}, a3[] = {3, 0, 'd'};
    h.Hold(1, a1, sizeof(a1), 1000);
    h.Hold(2, a2, sizeof(a2), 1100);
    h.Hold(1, a1b, sizeof(a1b), 1200);  // a newer announce of id 1 replaces the older
    h.Hold(3, a3, sizeof(a3), 100);     // will be stale
    h.Hold(4, nullptr, 3, 1300);
    h.Hold(5, a3, 0, 1300);
    Check(h.Size() == 3, "rep hold: latest per id, empty or null messages not kept");
    auto got = h.Take(100 + wire::HeldById::kTtlMs + 1);
    Check(got.size() == 2 && got[0] == std::vector<uint8_t>(a2, a2 + 3) && got[1] == std::vector<uint8_t>(a1b, a1b + 3),
          "rep hold: oldest first, the newer of id 1, the stale one dropped");
    Check(h.Size() == 0 && h.Take(5000).empty(), "rep hold: taken once");
    wire::HeldById cap;
    for (uint32_t i = 0; i < wire::HeldById::kMaxIds + 10; ++i) cap.Hold(static_cast<uint16_t>(i), a1, sizeof(a1), 10);
    cap.Hold(0, a1b, sizeof(a1b), 20);  // a known id is still replaced at the cap
    Check(cap.Size() == wire::HeldById::kMaxIds, "rep hold: at most kMaxIds ids");
    const auto capped = cap.Take(30);
    Check(!capped.empty() && capped.back() == std::vector<uint8_t>(a1b, a1b + 3), "rep hold: a held id updates at the cap");
    std::vector<uint8_t> big(wire::kMaxModPayload + 1, 7);
    cap.Hold(9, big.data(), big.size(), 40);
    Check(cap.Size() == 0, "rep hold: an oversized message is not kept");

    // Replica life: a live replica in this level stays; a dead-on-host one is left to its death; a gone one is made again,
    // spaced, and given up after kMaxReplicaRemakes.
    using wire::ReplicaLifeStep;
    Check(ReplicaLifeStep(true, true, false, 0, 0) == wire::kReplicaKeep, "rep life: live here = kept");
    Check(ReplicaLifeStep(false, false, true, 0, 99999) == wire::kReplicaKeep && ReplicaLifeStep(true, false, true, 0, 99999) == wire::kReplicaKeep,
          "rep life: killed (dead on the host) = left alone");
    Check(ReplicaLifeStep(false, false, false, 0, 0) == wire::kReplicaRemake, "rep life: actor gone, alive on the host = made again");
    Check(ReplicaLifeStep(true, false, false, 0, 0) == wire::kReplicaRemake, "rep life: actor in a replaced level = made again");
    Check(ReplicaLifeStep(false, false, false, 1, wire::kReplicaRemakeGapMs - 1) == wire::kReplicaKeep &&
              ReplicaLifeStep(false, false, false, 1, wire::kReplicaRemakeGapMs) == wire::kReplicaRemake,
          "rep life: remakes spaced");
    Check(ReplicaLifeStep(false, false, false, wire::kMaxReplicaRemakes, wire::kReplicaRemakeGapMs) == wire::kReplicaGiveUp &&
              ReplicaLifeStep(true, true, false, wire::kMaxReplicaRemakes, 0) == wire::kReplicaKeep,
          "rep life: given up after the last remake (a live one is still kept)");
    Check(ReplicaLifeStep(false, false, false, wire::kMaxReplicaRemakes, wire::kReplicaRetryMs - 1) == wire::kReplicaGiveUp &&
              ReplicaLifeStep(false, false, false, wire::kMaxReplicaRemakes, wire::kReplicaRetryMs) == wire::kReplicaRetry &&
              ReplicaLifeStep(false, false, false, wire::kMaxReplicaRemakes + 3, wire::kReplicaRetryMs) == wire::kReplicaRetry,
          "rep life: a given-up replica gets a fresh round of remakes kReplicaRetryMs after its last one");
    Check(ReplicaLifeStep(false, false, true, wire::kMaxReplicaRemakes, wire::kReplicaRetryMs) == wire::kReplicaKeep &&
              ReplicaLifeStep(true, true, false, wire::kMaxReplicaRemakes, wire::kReplicaRetryMs) == wire::kReplicaKeep,
          "rep life: no retry for a replica dead on the host or live here");

    // Replica physics: a falling frozen replica goes back to PHYS_None, a falling awake one has its fall speed cleared;
    // walking or none is left.
    using wire::ReplicaPhysicsStep;
    Check(ReplicaPhysicsStep(false, 0) == wire::kReplicaPhysOk && ReplicaPhysicsStep(false, 2) == wire::kReplicaPhysOk,
          "rep physics: frozen at none or walking is left");
    Check(ReplicaPhysicsStep(false, wire::kPhysFalling) == wire::kReplicaPhysNone, "rep physics: frozen and falling = back to PHYS_None");
    Check(ReplicaPhysicsStep(true, 2) == wire::kReplicaPhysOk && ReplicaPhysicsStep(true, 0) == wire::kReplicaPhysOk,
          "rep physics: awake and walking (or none) is left");
    Check(ReplicaPhysicsStep(true, wire::kPhysFalling) == wire::kReplicaPhysStopFall, "rep physics: awake and falling = its fall speed cleared");

    // A host path announced under a new id (the host's level reset): the replica keeps its actor only if it is live,
    // not dead on the host and of the announced class.
    Check(wire::ReplicaTakesNewId(true, false, true), "rep new id: a live replica of that path and class takes the new id");
    Check(!wire::ReplicaTakesNewId(false, false, true) && !wire::ReplicaTakesNewId(true, true, true) && !wire::ReplicaTakesNewId(true, false, false),
          "rep new id: a gone, dead-on-host or other-class replica does not (the announce makes its own)");

    // Roster ids with no replica here: asked for, at most kMaxRosterAsks times; never one that has a replica.
    Check(wire::RosterAskStep(false, 0) && wire::RosterAskStep(false, wire::kMaxRosterAsks - 1), "roster ask: no replica here = asked for");
    Check(!wire::RosterAskStep(false, wire::kMaxRosterAsks) && !wire::RosterAskStep(true, 0), "roster ask: not after the last try, never with a replica");

    // AI removal: never inside a game event; the mod's own spawns at once; level AI once quiet, or after the longest wait.
    using wire::AiRemovalStep;
    Check(AiRemovalStep(true, false, 1, 99999, 99999) == wire::kAiRemoveWait && AiRemovalStep(true, true, 1, 99999, 99999) == wire::kAiRemoveWait,
          "ai removal: inside a game event or callback it waits (even past the longest wait)");
    Check(AiRemovalStep(false, false, 2, 0, 0) == wire::kAiRemoveNow, "ai removal: the mod's own spawn goes at the frame start");
    Check(AiRemovalStep(false, true, 1, 0, 0) == wire::kAiRemoveWait && AiRemovalStep(false, true, 1, wire::kAiQuietMs - 1, 100) == wire::kAiRemoveWait,
          "ai removal: a level AI just hit waits");
    Check(AiRemovalStep(false, true, 4, 99999, 100) == wire::kAiRemoveWait && AiRemovalStep(false, true, 9, 99999, 100) == wire::kAiRemoveWait,
          "ai removal: a level AI falling / knocked back / in another physics waits");
    Check(AiRemovalStep(false, true, 2, wire::kAiQuietMs, 100) == wire::kAiRemoveNow && AiRemovalStep(false, true, 0, wire::kAiQuietMs, 100) == wire::kAiRemoveNow,
          "ai removal: a quiet level AI (walking (2 here) or no physics, no hit for kAiQuietMs) goes");
    Check(AiRemovalStep(false, true, 4, 0, wire::kAiRemoveMaxWaitMs) == wire::kAiRemoveNow, "ai removal: after the longest wait it goes anyway");
}
// Guest reports that change the host's world or score: damage caps by weapon family, the shooter's result never
// taking more than the cap, the plasmid families whose TakeDamage runs for real, budgets, reach and kill credit.
void ReportCheckTests() {
    using wire::ClassifyHit;
    using wire::HitFamily;
    Check(ClassifyHit("MachineGunStandardBulletStimuliSet", false) == HitFamily::Bullet &&
              ClassifyHit("MachineGunArmorPiercingBulletStimuliSet", false) == HitFamily::Bullet,
          "damage family: machine gun bullets");
    Check(ClassifyHit("StandardRivet_StimuliSet", false) == HitFamily::Rivet && ClassifyHit("TrapRivet_TrapSprung_StimuliSet", false) == HitFamily::Rivet &&
              ClassifyHit("MagnumRivet_StimuliSet", false) == HitFamily::Rivet,
          "damage family: rivets (trap rivets too)");
    Check(ClassifyHit("Buck00StimuliSet", false) == HitFamily::Shotgun && ClassifyHit("SolidSlugStimuliSet", false) == HitFamily::Shotgun,
          "damage family: shotgun");
    Check(ClassifyHit("StandardSpear_StimuliSet", false) == HitFamily::Spear && ClassifyHit("TrapSpearWire_StimuliSet", false) == HitFamily::Spear &&
              ClassifyHit("RocketSpear_StimuliSet", false) == HitFamily::Explosive &&
              ClassifyHit("RocketSpearExplosion_StimuliSet", false) == HitFamily::Explosive,
          "damage family: spears; the rocket spear is an explosive");
    Check(ClassifyHit("RPGStimuliSet", false) == HitFamily::Explosive && ClassifyHit("FragGrenadeStimuliSet", false) == HitFamily::Explosive,
          "damage family: launcher");
    Check(ClassifyHit("DrillSpin_StimuliSet", false) == HitFamily::Drill && ClassifyHit("DrillSwing_StimuliSet", false) == HitFamily::Drill,
          "damage family: drill");
    Check(ClassifyHit("HumanAggressorPistolMeleeStimuliSet", false) == HitFamily::Melee && ClassifyHit("", true) == HitFamily::Melee,
          "damage family: melee (a pistol-whip, any hit flagged melee)");
    Check(ClassifyHit("FireStimuliSet", false) == HitFamily::Elemental && ClassifyHit("ElectroBoltBasicStimuliSet", false) == HitFamily::Elemental &&
              ClassifyHit("InsectSwarmStimuliSet", false) == HitFamily::Elemental && ClassifyHit("BurningOilStimuliSet", false) == HitFamily::Elemental,
          "damage family: plasmids and burning");
    Check(ClassifyHit("ThrownObjectStimuliSet", false) == HitFamily::Thrown && ClassifyHit("GenericCollisionStimuliSet", false) == HitFamily::Thrown,
          "damage family: thrown objects");
    Check(ClassifyHit("", false) == HitFamily::Unknown && wire::CoopHitCap("", false) == wire::kMaxCoopHitCap, "damage family: unknown takes the largest cap");
    // The game's largest numbers seen in play pass with room to spare.
    const struct { const char* stim; float seen; } kSeen[] = {
        {"MachineGunArmorPiercingBulletStimuliSet", 109.f}, {"StandardRivet_StimuliSet", 75.f}, {"TrapRivet_TrapSprung_StimuliSet", 150.f},
        {"Buck00StimuliSet", 168.8f}, {"SolidSlugStimuliSet", 155.f}, {"StandardSpear_StimuliSet", 150.f}, {"TrapSpearWire_StimuliSet", 200.f},
        {"RPGStimuliSet", 240.f}, {"FragGrenadeStimuliSet", 356.2f}, {"RocketSpearExplosion_StimuliSet", 115.9f}, {"DrillSwing_StimuliSet", 40.f},
        {"FireStimuliSet", 534.1f}, {"BurningOilStimuliSet", 129.8f}, {"GenericCollisionStimuliSet", 103.6f}, {"ThrownObjectStimuliSet", 50.f},
    };
    bool roomy = true;
    for (const auto& e : kSeen) roomy = roomy && wire::CoopHitCap(e.stim, false) >= 2.f * e.seen;
    Check(roomy, "damage cap: at least twice the game's largest number seen for each family");
    Check(wire::CoopHitCap("MachineGunStandardBulletStimuliSet", false) < 1000.f && wire::CoopHitCap("DrillSpin_StimuliSet", false) < 1000.f,
          "damage cap: a bullet or a drill hit can never take a Big Daddy's health at once");

    using wire::CoopHitResult;
    Check(CoopHitResult(300.f, 40.f, 260.f, 500.f) == 260.f, "hit result: a plain hit");
    Check(CoopHitResult(300.f, 40.f, 250.f, 500.f) == 260.f, "hit result: the shooter's damage number, not its own health after");
    Check(CoopHitResult(2200.f, 9.3f, 400.f, 500.f) > 2190.f && CoopHitResult(2200.f, 9.3f, 400.f, 500.f) < 2191.f,
          "hit result: a replica clamped to another max (2200 -> 400) takes only the bullet's 9.3");
    Check(CoopHitResult(120.f, 100.f, 0.f, 500.f) == 0.f, "hit result: a held lethal claim kills an enemy a little above the hit (lag)");
    Check(CoopHitResult(300.f, 400.f, -100.f, 500.f) <= 0.f, "hit result: a lethal hit within the cap kills");
    Check(CoopHitResult(2200.f, 1.f, 0.f, 500.f) == 1700.f, "hit result: a lethal result claimed for a small hit takes the cap only");
    Check(CoopHitResult(3500.f, 20000.f, 0.f, 1500.f) == 2000.f, "hit result: a huge claim takes the cap only");
    Check(CoopHitResult(300.f, 0.f, 0.f, 500.f) == 300.f && CoopHitResult(300.f, -5.f, 0.f, 500.f) == 300.f,
          "hit result: an effect-only hit changes no health");
    Check(CoopHitResult(300.f, 40.f, 900.f, 500.f) == 260.f, "hit result: never heals");
    Check(CoopHitResult(0.f, 40.f, 0.f, 500.f) == 0.f, "hit result: a dead enemy stays as it is");

    using wire::ReplicaMaxHealth;
    Check(ReplicaMaxHealth(2200.f, 2200.f, 400.f) == 2200.f, "replica max: the host's max replaces the class default");
    Check(ReplicaMaxHealth(1800.f, 2000.f, 400.f) == 2000.f, "replica max: never below the health it is given");
    Check(ReplicaMaxHealth(0.f, 1500.f, 400.f) == 1500.f && ReplicaMaxHealth(0.f, 300.f, 400.f) == 400.f,
          "replica max: no host number yet: its own max, raised to its health");
    Check(ReplicaMaxHealth(std::numeric_limits<float>::quiet_NaN(), 100.f, 400.f) == 400.f && ReplicaMaxHealth(-5.f, 0.f, 0.f) == 0.f,
          "replica max: a bad host number is not used");
    Check(ReplicaMaxHealth(1200.f, 600.f, 2200.f) == 1200.f, "replica max: a larger local max comes down to the host's");

    using wire::GuestReplicaHit;
    wire::ReplicaHit rh = GuestReplicaHit(2200.f, 2190.7f, true, 9.3f);
    Check(!rh.lethal && rh.delta > 9.29f && rh.delta < 9.31f && rh.healthAfter == 2190.7f, "replica hit: a plain bullet sends its damage");
    rh = GuestReplicaHit(30.f, wire::kHeldDeathFloor, true, 0.f);
    Check(rh.lethal && rh.delta == 30.f && rh.healthAfter == 0.f, "replica hit: held at the floor = a lethal claim for its health");
    rh = GuestReplicaHit(30.f, wire::kHeldDeathFloor, true, 75.f);
    Check(rh.lethal && rh.delta == 75.f, "replica hit: a lethal claim carries the game's own number when it is larger");
    rh = GuestReplicaHit(wire::kHeldDeathFloor, wire::kHeldDeathFloor, true, 9.3f);
    Check(rh.lethal && rh.healthAfter == 0.f, "replica hit: a hit while held at the floor claims again (the game's number)");
    rh = GuestReplicaHit(wire::kHeldDeathFloor, wire::kHeldDeathFloor, true, 0.f);
    Check(!rh.lethal && rh.delta == 0.f, "replica hit: no damage at the floor claims nothing");
    rh = GuestReplicaHit(30.f, 0.f, false, 0.f);
    Check(!rh.lethal && rh.delta == 30.f && rh.healthAfter == 0.f, "replica hit: not held (a turret): its own numbers");
    rh = GuestReplicaHit(500.f, 400.f, true, std::numeric_limits<float>::quiet_NaN());
    Check(!rh.lethal && rh.delta == 100.f, "replica hit: a bad game number is not used");
    // The host then applies the claim within the family's cap: a bullet claim never kills a Big Daddy at full health.
    rh = GuestReplicaHit(2200.f, wire::kHeldDeathFloor, true, 0.f);
    Check(CoopHitResult(2200.f, rh.delta, rh.healthAfter, wire::CoopHitCap("MachineGunStandardBulletStimuliSet", false)) == 1700.f,
          "replica hit: a full-health lethal claim from a bullet takes the bullet cap only");

    Check(!wire::PeerHitsUncapped(false, true) && !wire::PeerHitsUncapped(true, false) && !wire::PeerHitsUncapped(false, false),
          "uncapped peer hits: off unless this copy's own ini and its own test switch both say so");
    Check(wire::PeerHitsUncapped(true, true), "uncapped peer hits: a test host with UncappedPeerHits=1");

    Check(wire::PlasmidEffectStimuli("ElectroBoltBasicStimuliSet") && wire::PlasmidEffectStimuli("IncinerationStimuliSet") &&
              wire::PlasmidEffectStimuli("WinterBlastBasicStimuliSet") && wire::PlasmidEffectStimuli("InsectSwarmStimuliSet") &&
              wire::PlasmidEffectStimuli("SpringBoardTrapStimuliSet") && wire::PlasmidEffectStimuli("DistanceHackingStimuliSet") &&
              wire::PlasmidEffectStimuli("SecurityBeaconStimuliSet") && wire::PlasmidEffectStimuli("TeslaUpgradeStimuliSet"),
          "plasmid effect: the plasmid families run their own TakeDamage");
    Check(!wire::PlasmidEffectStimuli("MagnumRivet_StimuliSet") && !wire::PlasmidEffectStimuli("RPGStimuliSet") &&
              !wire::PlasmidEffectStimuli("") && !wire::PlasmidEffectStimuli("DrillSpin_StimuliSet"),
          "plasmid effect: a weapon's stimuli does not (it is replayed as a weapon hit)");

    wire::DamageBudget budget;
    Check(budget.Charge(1, 1000, 500.f) == 500.f, "damage budget: a hit within it is taken whole");
    float total = 500.f;
    for (int i = 0; i < 40; ++i) total += budget.Charge(1, 1000 + i, 500.f);
    Check(total == wire::kCoopDamagePerSec, "damage budget: at most kCoopDamagePerSec a second");
    Check(budget.Charge(2, 1100, 300.f) == 300.f, "damage budget: per player");
    Check(budget.Charge(1, 2000, 300.f) == 300.f, "damage budget: a new second");
    Check(budget.Charge(1, 2001, -5.f) == 0.f, "damage budget: nothing for no damage");

    // Match modes: the table's most for a stimuli (head number with the attacker's tonics).
    float body = 0.f, head = 0.f;
    wire::ModeTableHit("StandardSpear_StimuliSet", false, 0.f, body, head);
    Check(body == 140.f && head == 260.f, "mode table: spear numbers");
    wire::ModeTableHit("HumanAggressorPistolMeleeStimuliSet", false, 0.f, body, head);
    Check(body == 40.f && head == 40.f, "mode table: a pistol-whip is melee");
    wire::ModeTableHit("SomethingNew", false, 9999.f, body, head);
    Check(body == 60.f, "mode table: an unknown stimuli takes the game's number, capped at 60");
    wire::ModeTableHit("SomethingNew", false, 0.f, body, head);
    Check(body == 20.f, "mode table: unknown with no number = 20");
    Check(wire::ModeHitCap("StandardSpear_StimuliSet", false) >= 260.f * 1.25f && wire::ModeHitCap("StandardSpear_StimuliSet", false) < 400.f,
          "mode cap: a spear headshot with the headshot tonic, no more");
    Check(wire::ModeHitCap("DrillSpin_StimuliSet", false) >= 25.f * 1.25f * 1.4f && wire::ModeHitCap("DrillSpin_StimuliSet", false) < 60.f,
          "mode cap: the drill with Sharpened Drill");
    Check(wire::ModeHitCap("MachineGunStandardBulletStimuliSet", false) < 60.f && wire::ModeHitCap("", false) >= 60.f,
          "mode cap: a bullet stays small; an unknown stimuli up to the game's capped number");

    Check(wire::WithinReach(100, 200, 300, 500) && !wire::WithinReach(400, 400, 400, 500), "reach: a plain distance");
    Check(!wire::WithinReach(std::numeric_limits<float>::quiet_NaN(), 0, 0, 1e9f) && !wire::WithinReach(0, 0, 0, -1.f),
          "reach: NaN and a negative reach refused");
    Check(wire::kUseReach < wire::kPickupReach && wire::kPickupReach <= wire::kHackReach && wire::kHackReach < wire::kTkReach,
          "reach: a use is nearest, a hack dart or a thrown object farthest");

    wire::RateGate rate(3, 1000);
    Check(rate.Allow(1, 100) && rate.Allow(1, 200) && rate.Allow(1, 300) && !rate.Allow(1, 400), "rate gate: at most max a window");
    Check(rate.Allow(2, 400), "rate gate: per player");
    Check(rate.Allow(1, 1100), "rate gate: a new window");

    std::map<uint16_t, uint32_t> hits;
    const uint16_t key = 2 << 8 | 3;
    hits[key] = 5000;
    Check(wire::TakeKillCredit(hits, key, 8000, wire::kKillCreditMs), "kill credit: a recent hit counts");
    Check(!wire::TakeKillCredit(hits, key, 8100, wire::kKillCreditMs), "kill credit: once per hit (a second death needs a new hit)");
    hits[key] = 5000;
    Check(!wire::TakeKillCredit(hits, key, 5000 + wire::kKillCreditMs + 1, wire::kKillCreditMs), "kill credit: an old hit does not");
    Check(!wire::TakeKillCredit(hits, static_cast<uint16_t>(4 << 8 | 3), 6000, wire::kKillCreditMs), "kill credit: no hit, no credit");
}
int main() {
    ReportCheckTests();
    KeypadKeyTests();
    SanitizeTests();
    PacketTests();
    RelayTests();
    RouteTableTests();
    HelloTests();
    NameTests();
    JoinTests();
    StateTests();
    TravelTests();
    PvpTests();
    MiscPolicyTests();
    PlayerCapTests();
    StateBatchTests();
    ServerListTests();
    BudgetTests();
    SaveTests();
    WorldLookupTests();
    LogTests();
    InboxTests();
    OwnTests();
    PickupTests();
    RiderTests();
    SteamTests();
    NewModeTests();
    StandInTests();
    WireStrTests();
    RepLifeTests();
    printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
