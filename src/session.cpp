// Per-frame glue on the game thread: publishes the local player to the network layer, logs the
// other players' positions, and handles '!' debug commands from coop_cmd_<pid>.txt.
#include "perf.h"
#include "session.h"
#include "achievements.h"

#include <windows.h>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>

#include "config.h"
#include "engine.h"
#include "log.h"
#include "autopilot.h"
#include "menu.h"
#include "modes.h"
#include "net.h"
#include "puppets.h"
#include "gamesync.h"
#include "loadscreen.h"
#include "nametags.h"
#include "combat.h"
#include "doors.h"
#include "rep.h"
#include "parity.h"
#include "triggers.h"
#include "world.h"
#include "instance.h"
#include "input_isolation.h"
#include "scripthook.h"
#include "browser.h"
#include "steamnet.h"

namespace coop {
void DebugTravelMyself(const char* map);  // gamesync.cpp
void DebugInventory();                     // parity.cpp
namespace {
DWORD g_yawLogUntil = 0;
void HandleCommand(const char* line) {
    if (AutopilotCommand(line)) return;
    if (ModesCommand(line)) return;
    if (BrowserCommand(line)) return;
    if (MenuCommand(line)) return;
    if (steamnet::HandleCommand(line)) return;
    if (strcmp(line, "netstop") == 0) {  // !netstop: stop hosting/joining (tests, e.g. before !steamnet p2pself)
        Log("net: stop requested by command -> %d", StopNet() ? 1 : 0);
        return;
    }
    if (strncmp(line, "props ", 6) == 0) {  // !props <pawn|pc> [filter]
        char who[16] = {}, filt[64] = {};
        sscanf_s(line + 6, "%15s %63s", who, 16u, filt, 64u);
        LocalPlayer p = ReadLocalPlayer();
        void* o = strcmp(who, "pc") == 0 ? p.controller : p.pawn;
        for (auto& s : DescribeProperties(o, filt)) Log("props: %s", s.c_str());
    } else if (strncmp(line, "funcs ", 6) == 0) {  // !funcs <pawn|pc|cm|Class#n> [filter]
        char who[64] = {}, filt[64] = {};
        sscanf_s(line + 6, "%63s %63s", who, 64u, filt, 64u);
        LocalPlayer p = ReadLocalPlayer();
        if (strcmp(who, "cm") == 0 || strchr(who, '#')) {
            void* o = nullptr;
            if (strcmp(who, "cm") == 0) {
                o = GetObjectProp(p.controller, "CheatManager");
            } else {
                *strchr(who, '#') = 0;
                const int n = atoi(who + strlen(who) + 1);
                auto v = FindObjectsOfClass(who, "", static_cast<size_t>(n) + 1);
                if (static_cast<int>(v.size()) > n) o = v[n];
            }
            Log("funcs: object %s", ObjectPath(o).c_str());
            for (auto& s2 : DescribeFunctions(o, filt)) Log("funcs: %s", s2.c_str());
            return;
        }
        void* o = strcmp(who, "pc") == 0 ? p.controller : p.pawn;
        for (auto& s : DescribeFunctions(o, filt)) Log("funcs: %s", s.c_str());
    } else if (strncmp(line, "params ", 7) == 0) {  // !params <pawn|pc> <Function>
        char who[64] = {}, fn[64] = {};
        sscanf_s(line + 7, "%63s %63s", who, 64u, fn, 64u);
        LocalPlayer p = ReadLocalPlayer();
        void* o = strcmp(who, "pc") == 0 ? p.controller : p.pawn;
        if (strchr(who, '#')) {  // Class#n
            *strchr(who, '#') = 0;
            const int n = atoi(who + strlen(who) + 1);
            auto v = FindObjectsOfClass(who, "", static_cast<size_t>(n) + 1);
            o = static_cast<int>(v.size()) > n ? v[n] : nullptr;
        }
        std::wstring w(fn, fn + strlen(fn));
        if (strcmp(who, "fn") == 0) {  // !params fn <Class.Function>: a function object's parameters, no instance needed
            const std::string want = fn, leaf = want.substr(want.find_last_of('.') + 1);
            for (void* f : FindObjectsOfClass("Function", leaf.c_str(), 32))
                if (ObjectPath(f).size() >= want.size() && ObjectPath(f).compare(ObjectPath(f).size() - want.size(), want.size(), want) == 0)
                    Log("params: %s: %s", ObjectPath(f).c_str(), DescribeFunctionParams(f).c_str());
        } else
        Log("params: %s.%s: %s", ClassName(o).c_str(), fn, DescribeParams(o, w.c_str()).c_str());
    } else if (strncmp(line, "classes ", 8) == 0) {  // !classes <substring>
        auto v = FindObjectsOfClass("Class", line + 8, 200);
        for (void* c : v) Log("classes: %s", ObjectPath(c).c_str());
        Log("classes: %u", static_cast<unsigned>(v.size()));
    } else if (strncmp(line, "shot", 4) == 0 && (line[4] == 0 || line[4] == ' ')) {  // !shot [tag]
        RequestFrameShot(line[4] ? line + 5 : "shot");
    } else if (strcmp(line, "achtest") == 0) {  // !achtest: guard self-test (fake achievement name)
        AchievementSelfTest();
    } else if (strncmp(line, "objects ", 8) == 0) {  // !objects <Class> [substring]
        char cls[64] = {}, sub[64] = {};
        sscanf_s(line + 8, "%63s %63s", cls, 64u, sub, 64u);
        auto v = FindObjectsOfClass(cls, sub, 5000);
        for (size_t i = 0; i < v.size() && i < 100; ++i) Log("objects: %s (%s)", ObjectPath(v[i]).c_str(), ClassName(v[i]).c_str());
        Log("objects: %u (of %d objects in all)", static_cast<unsigned>(v.size()), ObjectCount());
    } else if (strcmp(line, "scancache on") == 0 || strcmp(line, "scancache off") == 0) {
        SetScanCache(line[11] == 'n');
    } else if (strncmp(line, "goto ", 5) == 0) {
        FVector to{};
        LocalPlayer p = ReadLocalPlayer();
        if (p.pawn && sscanf_s(line + 5, "%f %f %f", &to.X, &to.Y, &to.Z) == 3)
            Log("goto (%.0f, %.0f, %.0f) -> %d", to.X, to.Y, to.Z, MoveActorTo(p.pawn, to));
    } else if (strncmp(line, "spawn ", 6) == 0) {  // !spawn <Class>: test spawn 200 uu in front
        LocalPlayer p = ReadLocalPlayer();
        void* cls = FindLoadedClass(line + 6);
        const float yaw = p.rotation.Yaw * 3.14159265f / 32768.f;
        FVector at{p.location.X + 200.f * cosf(yaw), p.location.Y + 200.f * sinf(yaw), p.location.Z};
        void* a = cls ? SpawnActorOfClass(cls, at, FRotator{0, p.rotation.Yaw, 0}) : nullptr;
        Log("spawn: %s (class %p) -> %p %s", line + 6, cls, a, a ? ObjectPath(a).c_str() : "");
        if (a && IsA(a, "Pawn") && !GetObjectProp(a, "Mesh")) {  // a direct spawn is not dressed
            void* m = FallbackSplicerMesh();
            Log("spawn: no mesh -> %s (%d)", m ? ObjectPath(m).c_str() : "(none)", m ? SetPuppetMesh(a, m) : 0);
        }
    } else if (strncmp(line, "scripts ", 8) == 0) {  // !scripts <label substring> [run]: Scripts by Label (+ message class)
        char sub[64] = {}, run[8] = {};
        sscanf_s(line + 8, "%63s %7s", sub, 64u, run, 8u);
        std::string lsub = sub;
        for (auto& ch : lsub) ch = static_cast<char>(tolower(ch));
        unsigned n = 0;
        for (void* o : FindObjectsOfClass("Script", "", 20000)) {
            const int ol = FindPropertyOffset(o, "Label");
            if (ol < 0) continue;
            const std::string label = NameEntryText(*reinterpret_cast<FNameValue*>(static_cast<uint8_t*>(o) + ol));  // a NameProperty
            std::string low = label;
            for (auto& ch : low) ch = static_cast<char>(tolower(ch));
            if (low.find(lsub) == std::string::npos) continue;
            const FVector l = ActorLocation(o);
            const int om = FindPropertyOffset(o, "scriptMessageClass");
            Log("scripts: %s '%s' msg %s at (%.0f, %.0f, %.0f)", ObjectPath(o).c_str(), label.c_str(),
                om >= 0 ? ObjectPath(*reinterpret_cast<void**>(static_cast<uint8_t*>(o) + om)).c_str() : "-", l.X, l.Y, l.Z);
            {
                const int otb = FindPropertyOffset(o, "TriggeredBy");  // array<name>: the tags that start it
                std::string tb;
                if (otb >= 0) {
                    struct Arr { void** data; int num, max; };  // array<Actor>
                    const Arr* a = reinterpret_cast<const Arr*>(static_cast<uint8_t*>(o) + otb);
                    for (int i = 0; a->data && i < a->num && i < 12; ++i) {
                        void* t = a->data[i];
                        if (!t) continue;
                        const FVector tl = ActorLocation(t);
                        char b[64];
                        snprintf(b, sizeof(b), " (%.0f, %.0f, %.0f)", tl.X, tl.Y, tl.Z);
                        tb += ObjectPath(t) + b + " ";
                    }
                }
                Log("scripts:   triggered by: %s", tb.empty() ? "-" : tb.c_str());
            }
            // run: in the script's own state code (executeFromExec, no message), as a mirror with no message runs it.
            // execute(Message) with no parameters read a null message and faulted (12-31 Gulag Script298, Script107).
            if (!strcmp(run, "count"))  // Script.execute calls seen here since the level loaded (own dispatch only)
                Log("scripts: %s executed %u times here, enabled %d", ObjectPath(o).c_str(), ScriptExecuteCount(o), GetBoolProp(o, "enabled"));
            if (!strcmp(run, "run"))
                Log("scripts: %s.executeFromExec -> %d", ObjectPath(o).c_str(),
                    FunctionParmsSize(o, L"executeFromExec") == 0 && GetBoolProp(o, "bIsExecuting") != 1 ? CallFunction(o, L"executeFromExec", nullptr, 0) : 0);
            // runmsg: as the game starts it, execute(its own message filter); disabled actions stay skipped (tests)
            if (!strcmp(run, "runmsg")) {
                void* f = GetObjectProp(o, "messageFilter");
                Log("scripts: %s.execute(%s) -> %d", ObjectPath(o).c_str(), f ? ObjectPath(f).c_str() : "none",
                    f && FunctionParmsSize(o, L"execute") == 4 ? CallFunction(o, L"execute", &f, sizeof(f)) : 0);
            }
            if (++n >= 60) break;
        }
        Log("scripts: %u", n);
    } else if (strncmp(line, "label ", 6) == 0) {  // !label <substring>: actors by Label (class, place, hidden, collision)
        char sub[64] = {};
        sscanf_s(line + 6, "%63s", sub, 64u);
        std::string lsub = sub;
        for (auto& ch : lsub) ch = static_cast<char>(tolower(ch));
        unsigned n = 0;
        for (void* o : FindObjectsOfClass("Actor", "", 200000)) {
            if (IsA(o, "Script")) continue;
            const int ol = FindPropertyOffset(o, "Label");
            if (ol < 0) continue;
            std::string low = NameEntryText(*reinterpret_cast<FNameValue*>(static_cast<uint8_t*>(o) + ol));
            const std::string label = low;
            for (auto& ch : low) ch = static_cast<char>(tolower(ch));
            if (lsub.empty() || low.find(lsub) == std::string::npos) continue;
            const FVector l = ActorLocation(o);
            Log("label: %s (%s) '%s' at (%.0f, %.0f, %.0f) hidden %d collide %d", ObjectPath(o).c_str(), ClassName(o).c_str(),
                label.c_str(), l.X, l.Y, l.Z, GetBoolProp(o, "bHidden"), GetBoolProp(o, "bCollideActors"));
            if (++n >= 60) break;
        }
        Log("label: %u", n);
    } else if (strncmp(line, "nearat ", 7) == 0) {  // !nearat <x> <y> <z> <r> [class]: actors in range, with Tag/Event
        float x = 0, y = 0, z = 0, r = 0;
        char cls[64] = "Actor";
        sscanf_s(line + 7, "%f %f %f %f %63s", &x, &y, &z, &r, cls, 64u);
        unsigned n = 0;
        for (void* o : FindObjectsOfClass(cls, "", 60000)) {
            const FVector l = ActorLocation(o);
            const float dx = l.X - x, dy = l.Y - y, dz = l.Z - z, d = sqrtf(dx * dx + dy * dy + dz * dz);
            if (d > r) continue;
            const int ot = FindPropertyOffset(o, "Tag"), oe = FindPropertyOffset(o, "Event");
            const std::string tag = ot >= 0 ? NameEntryText(*reinterpret_cast<FNameValue*>(static_cast<uint8_t*>(o) + ot)) : "";
            const std::string ev = oe >= 0 ? NameEntryText(*reinterpret_cast<FNameValue*>(static_cast<uint8_t*>(o) + oe)) : "";
            Log("nearat: %s (%s) d %.0f at (%.0f, %.0f, %.0f) tag %s event %s", ObjectPath(o).c_str(), ClassName(o).c_str(), d,
                l.X, l.Y, l.Z, tag.c_str(), ev.c_str());
            if (++n >= 150) break;
        }
        Log("nearat: %u", n);
    } else if (strncmp(line, "near ", 5) == 0) {  // !near <Class>: the 15 nearest objects of a class
        LocalPlayer p = ReadLocalPlayer();
        std::vector<std::pair<float, void*>> v;
        for (void* o : FindObjectsOfClass(line + 5, "", 20000)) {
            const FVector l = ActorLocation(o);
            const float dx = l.X - p.location.X, dy = l.Y - p.location.Y, dz = l.Z - p.location.Z;
            v.push_back({sqrtf(dx * dx + dy * dy + dz * dz), o});
        }
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (size_t i = 0; i < v.size() && i < 15; ++i) {
            const FVector l = ActorLocation(v[i].second);
            Log("near: %s (%s) dist %.0f at (%.0f, %.0f, %.0f)", ObjectPath(v[i].second).c_str(), ClassName(v[i].second).c_str(),
                v[i].first, l.X, l.Y, l.Z);
        }
        Log("near: %u %s", static_cast<unsigned>(v.size()), line + 5);
    } else if (strncmp(line, "hackas ", 7) == 0) {
        DebugHackAs(line + 7);
    } else if (strncmp(line, "hackstart ", 10) == 0) {
        DebugHackStart(line + 10);
    } else if (strncmp(line, "hackpress ", 10) == 0) {
        DebugHackPress(line + 10);
    } else if (strncmp(line, "setf ", 5) == 0) {  // !setf <object> <FloatProp> <value|now>: set a float (now = Level.TimeSeconds)
        char name[96] = {}, prop[64] = {}, val[32] = {};
        sscanf_s(line + 5, "%95s %63s %31s", name, 96u, prop, 64u, val, 32u);
        auto v = FindObjectsOfClass("Object", name, 1);
        void* o = v.empty() ? nullptr : v[0];
        float f = static_cast<float>(atof(val));
        if (o && strcmp(val, "now") == 0) {
            void* lvl = GetObjectProp(o, "Level");
            const int to = lvl ? FindPropertyOffset(lvl, "TimeSeconds") : -1;
            if (to >= 0) memcpy(&f, static_cast<uint8_t*>(lvl) + to, 4);
        }
        const int off = o ? CheckedPropOffset(o, prop, "FloatProperty", 4) : -1;
        if (off >= 0) memcpy(static_cast<uint8_t*>(o) + off, &f, 4);
        Log("setf: %s.%s = %g (%d)", o ? ObjectPath(o).c_str() : name, prop, f, off >= 0);
    } else if (strncmp(line, "dbgdirect ", 10) == 0) {  // !dbgdirect <s>: native callers of PlayerDirectHit / OnDamaged
        DebugDirectHits(static_cast<unsigned>(atoi(line + 10)));
    } else if (strncmp(line, "oval ", 5) == 0) {  // !oval <object> <ObjectProp>: its value; a DamageResistanceSet with its name
        char name[96] = {}, prop[64] = {};
        sscanf_s(line + 5, "%95s %63s", name, 96u, prop, 64u);
        auto v = FindObjectsOfClass("Object", name, 1);
        void* o = v.empty() ? nullptr : v[0];
        const int off = o ? CheckedPropOffset(o, prop, "ObjectProperty", 4) : -1;
        void* x = off >= 0 ? *reinterpret_cast<void**>(static_cast<uint8_t*>(o) + off) : nullptr;
        std::string extra;
        if (x && IsA(x, "DamageResistanceSet")) {
            const int no = FindPropertyOffset(x, "ResistanceSetName");
            if (no >= 0) extra = " set " + NameEntryText(*reinterpret_cast<FNameValue*>(static_cast<uint8_t*>(x) + no));
            extra += " invulnerable " + std::to_string(GetBoolProp(x, "DefaultToInvulnerable"));
        }
        Log("oval: %s.%s = %p %s%s", o ? ObjectPath(o).c_str() : name, prop, x, x ? ObjectPath(x).c_str() : "null", extra.c_str());
    } else if (strncmp(line, "olink ", 6) == 0) {  // !olink <actor> <SkeletalMesh path>: link that mesh (test copies)
        char name[96] = {}, mesh[96] = {};
        sscanf_s(line + 6, "%95s %95s", name, 96u, mesh, 96u);
        auto v = FindObjectsOfClass("Actor", name, 1);
        void* m = nullptr;
        const char* dot = strchr(mesh, '.');
        for (void* o : FindObjectsOfClass("SkeletalMesh", dot ? dot + 1 : mesh, 8))
            if (ObjectPath(o) == mesh || !dot) m = o;
        Log("olink: %s -> %s: %d", v.empty() ? name : ObjectPath(v[0]).c_str(), m ? ObjectPath(m).c_str() : "(no mesh)",
            !v.empty() && m ? LinkActorMesh(v[0], m) : -1);
    } else if (strncmp(line, "seto ", 5) == 0) {  // !seto <object> <ObjectProp> <object name|null>: set an object property (test copies)
        char name[96] = {}, prop[64] = {}, val[96] = {};
        sscanf_s(line + 5, "%95s %63s %95s", name, 96u, prop, 64u, val, 96u);
        auto v = FindObjectsOfClass("Object", name, 1);
        void* o = v.empty() ? nullptr : v[0];
        void* nv = nullptr;
        if (strcmp(val, "null") != 0) {
            auto w = FindObjectsOfClass("Object", val, 1);
            nv = w.empty() ? nullptr : w[0];
        }
        const int off = o ? CheckedPropOffset(o, prop, "ObjectProperty", 4) : -1;
        void* was = off >= 0 ? *reinterpret_cast<void**>(static_cast<uint8_t*>(o) + off) : nullptr;
        if (off >= 0 && (nv || strcmp(val, "null") == 0)) memcpy(static_cast<uint8_t*>(o) + off, &nv, 4);
        Log("seto: %s.%s %s -> %s (%d)", o ? ObjectPath(o).c_str() : name, prop, was ? ObjectPath(was).c_str() : "null",
            nv ? ObjectPath(nv).c_str() : "null", off >= 0);
    } else if (strncmp(line, "sistergive ", 11) == 0) {  // !sistergive <sister name> <player>: host hands her out (test)
        char nm[64] = {};
        int who = 1;
        sscanf_s(line + 11, "%63s %d", nm, 64u, &who);
        ClaimSister(nm, static_cast<uint8_t>(who));
        Log("sistergive: TEST %s -> player %d (owner now %u)", nm, who, SisterOwner(nm));
    } else if (strncmp(line, "peek ", 5) == 0) {
        DebugPeek(line + 5);
    } else if (strncmp(line, "hackauto ", 9) == 0) {
        DebugHackAuto(line + 9);
    } else if (strncmp(line, "memwatch ", 9) == 0) {
        DebugMemWatch(line + 9);
    } else if (strcmp(line, "hackgame") == 0) {
        DebugHackGames();
    } else if (strncmp(line, "hackui ", 7) == 0) {
        DebugHackUi(line + 7);
    } else if (strncmp(line, "pickfail ", 9) == 0) {  // !pickfail <pickup>: TEST of the pickup restore path (msg 115)
        DebugPickupFail(line + 9);
    } else if (strncmp(line, "hackdone ", 9) == 0) {  // !hackdone <object> <Success|Failure|Alarm>: a minigame's end (test)
        DebugHackDone(line + 9);
    } else if (strncmp(line, "hack ", 5) == 0) {
        DebugHack(line + 5);
    } else if (strncmp(line, "pvp", 3) == 0 && (line[3] == ' ' || !line[3])) {  // !pvp on|off|scores|reset|status
        PvpCommand(line[3] ? line + 4 : "");
    } else if (strncmp(line, "ocallc ", 7) == 0) {  // !ocallc <object|pawn|pc> <Function> <Class> [int]: class at 0, int at 4
        char name[96] = {}, fn[64] = {}, cn[64] = {};
        int arg = 0;
        sscanf_s(line + 7, "%95s %63s %63s %d", name, 96u, fn, 64u, cn, 64u, &arg);
        LocalPlayer lp = ReadLocalPlayer();
        void* o = strcmp(name, "pawn") == 0 ? lp.pawn : strcmp(name, "pc") == 0 ? lp.controller : nullptr;
        if (!o) {
            auto v = FindObjectsOfClass("Object", name, 1);
            if (!v.empty()) o = v[0];
        }
        void* cls = FindLoadedClass(cn);
        if (!cls) {  // not a class: an object of that name (e.g. UISelectWeapon PlayerDistanceHackingTool0)
            for (void* x : FindObjectsOfClass("Object", cn, 8))
                if (ObjectName(x) == cn) cls = x;
        }
        std::wstring wfn(fn, fn + strlen(fn));
        const int size = o ? FunctionParmsSize(o, wfn.c_str()) : -1;
        uint8_t parms[256] = {};
        memcpy(parms, &cls, 4);
        memcpy(parms + 4, &arg, 4);
        const bool ok = cls && size >= 4 && size <= 248 && CallFunction(o, wfn.c_str(), parms, static_cast<size_t>(size));
        Log("ocallc: %s.%s(%s %p, %d) size %d -> %d", o ? ObjectPath(o).c_str() : name, fn, cn, cls, arg, size, ok);
    } else if (strncmp(line, "ocalln ", 7) == 0) {  // !ocalln <object|pawn|pc> <Function> <Name> [int]: FName at 0, int at 8
        char name[96] = {}, fn[64] = {}, nm[64] = {};
        int arg = 0;
        sscanf_s(line + 7, "%95s %63s %63s %d", name, 96u, fn, 64u, nm, 64u, &arg);
        LocalPlayer lp = ReadLocalPlayer();
        void* o = strcmp(name, "pawn") == 0 ? lp.pawn : strcmp(name, "pc") == 0 ? lp.controller : nullptr;
        if (!o) {
            auto v = FindObjectsOfClass("Object", name, 1);
            if (!v.empty()) o = v[0];
        }
        std::wstring wfn(fn, fn + strlen(fn));
        const int size = o ? FunctionParmsSize(o, wfn.c_str()) : -1;
        uint8_t parms[256] = {};
        FNameValue n{};
        const bool named = LookupName(nm, n);
        memcpy(parms, &n, 8);
        memcpy(parms + 8, &arg, 4);
        const bool ok = named && size >= 8 && size <= 248 && CallFunction(o, wfn.c_str(), parms, static_cast<size_t>(size));
        Log("ocalln: %s.%s(%s%s, %d) size %d -> %d ret@12 %u", o ? ObjectPath(o).c_str() : name, fn, nm, named ? "" : " ?", arg, size, ok,
            static_cast<unsigned>(parms[12]));
    } else if (strncmp(line, "ocallo ", 7) == 0) {  // !ocallo <object> <Function> <object arg> [int]: object at 0, int at 4 (test copies)
        char name[96] = {}, fn[64] = {}, arg[96] = {};
        int iv = 0;
        sscanf_s(line + 7, "%95s %63s %95s %d", name, 96u, fn, 64u, arg, 96u, &iv);
        LocalPlayer me = ReadLocalPlayer();
        auto pick = [&](const char* n) -> void* {
            if (strcmp(n, "pawn") == 0) return me.pawn;
            if (strcmp(n, "pc") == 0) return me.controller;
            if (const char* h = strchr(n, '#')) {  // Class#n
                const std::string cls(n, h);
                const int k = atoi(h + 1);
                auto v = FindObjectsOfClass(cls.c_str(), "", static_cast<size_t>(k) + 1);
                return static_cast<int>(v.size()) > k ? v[k] : nullptr;
            }
            auto v = FindObjectsOfClass("Object", n, 1);
            return v.empty() ? nullptr : v[0];
        };
        void* o = pick(name);
        void* a = strcmp(arg, "none") == 0 ? nullptr : pick(arg);
        const bool noArg = strcmp(arg, "none") == 0;
        std::wstring wfn(fn, fn + strlen(fn));
        const int size = o ? FunctionParmsSize(o, wfn.c_str()) : -1;
        uint8_t parms[256] = {};
        memcpy(parms, &a, 4);
        memcpy(parms + 4, &iv, 4);
        const bool ok = o && (a || noArg) && size >= 0 && size <= 248 && CallFunction(o, wfn.c_str(), parms, static_cast<size_t>(size));
        Log("ocallo: %s.%s(%s, %d) size %d -> %d (bytes 0-3 after: %d, 4-7: %d)", o ? ObjectPath(o).c_str() : name, fn, a ? ObjectPath(a).c_str() : arg,
            iv, size, ok, *reinterpret_cast<int32_t*>(parms), *reinterpret_cast<int32_t*>(parms + 4));
    } else if (strncmp(line, "fnrefs ", 7) == 0) {  // !fnrefs <object|pawn|pc> <Function>: objects its bytecode refers to
        char name[96] = {}, fn[64] = {};
        sscanf_s(line + 7, "%95s %63s", name, 96u, fn, 64u);
        LocalPlayer me = ReadLocalPlayer();
        void* o = strcmp(name, "pawn") == 0 ? me.pawn : strcmp(name, "pc") == 0 ? me.controller : nullptr;
        if (!o) { auto v = FindObjectsOfClass("Object", name, 1); if (!v.empty()) o = v[0]; }
        std::wstring wfn(fn, fn + strlen(fn));
        const std::string refs = o ? DescribeFunctionRefs(o, wfn.c_str()) : "(no object)";
        for (size_t at = 0; at < refs.size() || at == 0; at += 800)
            Log("fnrefs: %s.%s [%u]: %s", o ? ObjectPath(o).c_str() : name, fn, static_cast<unsigned>(at / 800), refs.substr(at, 800).c_str());
    } else if (strncmp(line, "ocall ", 6) == 0) {  // !ocall <object name> <Function> [int]: call it (test copies)
        char name[96] = {}, fn[64] = {};
        int arg = 0;
        sscanf_s(line + 6, "%95s %63s %d", name, 96u, fn, 64u, &arg);
        auto v = FindObjectsOfClass("Object", name, 1);
        std::wstring wfn(fn, fn + strlen(fn));
        const int size = v.empty() ? -1 : FunctionParmsSize(v[0], wfn.c_str());
        uint8_t parms[256] = {};
        memcpy(parms, &arg, 4);
        const bool ok = size >= 0 && size <= 248 && CallFunction(v[0], wfn.c_str(), parms, static_cast<size_t>(size));
        int32_t first = 0;
        memcpy(&first, parms, 4);
        Log("ocall: %s.%s(%d) size %d -> %d (first 4 bytes after: %d)", v.empty() ? name : ObjectPath(v[0]).c_str(), fn, arg, size, ok, first);
    } else if (strncmp(line, "list ", 5) == 0) {  // !list <Class> [name substring]: up to 80 object paths
        char cls[64] = {}, sub[64] = {};
        sscanf_s(line + 5, "%63s %63s", cls, 64u, sub, 64u);
        auto v = FindObjectsOfClass(cls, sub, 80);
        std::string all;
        for (void* o : v) all += ObjectPath(o) + " | ";
        Log("list: %u %s: %s", static_cast<unsigned>(v.size()), cls, all.c_str());
    } else if (strncmp(line, "pbool ", 6) == 0) {  // !pbool <player id> <BoolProp> <0|1>: set on that body
        int id = -1, v = 0;
        char prop[64] = {};
        sscanf_s(line + 6, "%d %63s %d", &id, prop, 64u, &v);
        void* a = id >= 0 ? PuppetActor(static_cast<uint8_t>(id)) : nullptr;
        Log("pbool: body %d %s = %d -> %d", id, prop, v, a ? SetBoolProp(a, prop, v != 0) : false);
    } else if (strncmp(line, "pfloat ", 7) == 0) {  // !pfloat <player id> <FloatProp> <value>: set on that body
        int id = -1;
        char prop[64] = {};
        float val = 0.f;
        sscanf_s(line + 7, "%d %63s %f", &id, prop, 64u, &val);
        void* a = id >= 0 ? PuppetActor(static_cast<uint8_t>(id)) : nullptr;
        const int off = a ? CheckedPropOffset(a, prop, "FloatProperty", 4) : -1;
        if (off >= 0) *reinterpret_cast<float*>(static_cast<uint8_t*>(a) + off) = val;
        Log("pfloat: body %d %s @%d = %g", id, prop, off, val);
    } else if (strncmp(line, "enemies", 7) == 0) {  // !enemies [class substring]: live AIs with health and distance
        LocalPlayer p = ReadLocalPlayer();
        int n = 0;
        for (void* e : FindObjectsOfClass("BaseShockAI", "", 4000)) {
            if (line[7] == ' ' && ClassName(e).find(line + 8) == std::string::npos) continue;
            const int off = FindPropertyOffset(e, "Health");
            const float hp = off >= 0 ? *reinterpret_cast<float*>(static_cast<uint8_t*>(e) + off) : -1.f;
            const FVector l = ActorLocation(e);
            const float dx = l.X - p.location.X, dy = l.Y - p.location.Y, dz = l.Z - p.location.Z;
            if (n++ < 60)
                Log("enemies: %s (%s) hp %.0f dist %.0f at (%.0f, %.0f, %.0f) ctrl %s", ObjectPath(e).c_str(), ClassName(e).c_str(),
                    hp, sqrtf(dx * dx + dy * dy + dz * dz), l.X, l.Y, l.Z,
                    GetObjectProp(e, "Controller") ? ClassName(GetObjectProp(e, "Controller")).c_str() : "-");
        }
        Log("enemies: %d", n);
    } else if (strncmp(line, "spawnai ", 8) == 0) {  // !spawnai <Class>: SpawningManager.SpawnScriptedAI near me
        auto mgrs = FindObjectsOfClass("SpawningManager", "", 16);
        {  // this map's manager (the Entry level has one too)
            const std::string pre = CurrentMapName() + ".";
            for (size_t i = 0; i < mgrs.size(); ++i)
                if (ObjectPath(mgrs[i]).compare(0, pre.size(), pre) == 0) { std::swap(mgrs[0], mgrs[i]); break; }
        }
        void* cls = FindLoadedClass(line + 8);
        uint8_t parms[84] = {};
        memcpy(parms + 0, &cls, 4);                       // AIClass; labels None (0)
        const float minR = 300.f, maxR = 900.f;
        memcpy(parms + 40, &minR, 4);
        memcpy(parms + 44, &maxR, 4);
        *reinterpret_cast<uint32_t*>(parms + 72) = 1;     // bForceSpawn
        *reinterpret_cast<uint32_t*>(parms + 76) = 1;     // bAllowOnScreenSpawn
        bool ok = false;
        void* got = nullptr;
        if (!mgrs.empty() && cls && FunctionParmsSize(mgrs[0], L"SpawnScriptedAI") == 84) {
            ok = CallFunction(mgrs[0], L"SpawnScriptedAI", parms, sizeof(parms));
            memcpy(&got, parms + 80, 4);
        }
        Log("spawnai: %s (%p) via %s -> call %d, %s ctrl %s", line + 8, cls,
            mgrs.empty() ? "-" : ObjectPath(mgrs[0]).c_str(), ok, got ? ObjectPath(got).c_str() : "(none)",
            got && GetObjectProp(got, "Controller") ? ClassName(GetObjectProp(got, "Controller")).c_str() : "-");
    } else if (strncmp(line, "panims ", 7) == 0) {  // !panims <player id> <name substring>: valid clips on that body
        int id = -1;
        char filt[64] = {};
        sscanf_s(line + 7, "%d %63s", &id, filt, 64u);
        LogValidAnims(id >= 0 ? PuppetActor(static_cast<uint8_t>(id)) : nullptr, filt);
    } else if (strncmp(line, "pprops ", 7) == 0) {  // !pprops <player id> [filter]: puppet properties
        int id = -1;
        char filt[64] = {};
        sscanf_s(line + 7, "%d %63s", &id, filt, 64u);
        void* a = id >= 0 ? PuppetActor(static_cast<uint8_t>(id)) : nullptr;
        for (auto& d : DescribeProperties(a, filt)) Log("pprops: %s", d.c_str());
    } else if (strncmp(line, "pval ", 5) == 0) {  // !pval <pawn|pc|0-3> <Prop>: object path or raw dword
        char who[16] = {}, prop[64] = {};
        sscanf_s(line + 5, "%15s %63s", who, 16u, prop, 64u);
        LocalPlayer p = ReadLocalPlayer();
        void* o = strcmp(who, "pc") == 0 ? p.controller : strcmp(who, "pawn") == 0 ? p.pawn
                                                         : PuppetActor(static_cast<uint8_t>(atoi(who)));
        const int off = o ? FindPropertyOffset(o, prop) : -1;
        if (off < 0) {
            Log("pval: %s.%s not found", who, prop);
        } else {
            const uint32_t v = *reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(o) + off);
            void* asObj = reinterpret_cast<void*>(static_cast<uintptr_t>(v));
            Log("pval: %s.%s @%#x = %#x %s", who, prop, off, v, ObjectInGObjects(asObj) ? ObjectPath(asObj).c_str() : "");
        }
    } else if (strncmp(line, "pmesh ", 6) == 0) {  // !pmesh <player id> <SkeletalMesh name substring>
        int id = -1;
        char name[64] = {};
        sscanf_s(line + 6, "%d %63s", &id, name, 64u);
        void* a = id >= 0 ? PuppetActor(static_cast<uint8_t>(id)) : nullptr;
        auto v = FindObjectsOfClass("SkeletalMesh", name, 1);
        Log("pmesh: %s -> %d", v.empty() ? "(no mesh)" : ObjectPath(v[0]).c_str(), a && !v.empty() ? SetPuppetMesh(a, v[0]) : 0);
    } else if (strncmp(line, "lookat ", 7) == 0) {  // !lookat <player id>: face that player's body
        LocalPlayer p = ReadLocalPlayer();
        void* a = PuppetActor(static_cast<uint8_t>(atoi(line + 7)));
        if (a && p.controller) {
            FVector t = ActorLocation(a);
            const float yaw = atan2f(t.Y - p.location.Y, t.X - p.location.X) * 32768.f / 3.14159265f;
            FRotator r{0, static_cast<int>(yaw) & 0xFFFF, 0};
            Log("lookat: yaw %d -> %d", r.Yaw, SetActorRotation(p.controller, r));
        }
    } else if (strncmp(line, "ccall ", 6) == 0) {  // !ccall <pc|pawn> <Function>: call with no parameters
        char who[16] = {}, fn[64] = {};
        sscanf_s(line + 6, "%15s %63s", who, 16u, fn, 64u);
        LocalPlayer p = ReadLocalPlayer();
        void* o = strcmp(who, "pc") == 0 ? p.controller : p.pawn;
        std::wstring w(fn, fn + strlen(fn));
        const int size = FunctionParmsSize(o, w.c_str());
        Log("ccall: %s.%s (parms %d) -> %d", who, fn, size, size == 0 ? CallFunction(o, w.c_str()) : -1);
    } else if (strncmp(line, "aim ", 4) == 0) {  // !aim <object name substring>: look at that actor (chest)
        LocalPlayer p = ReadLocalPlayer();
        char an[96] = {};
        float az = 20.f;  // !aim <name> [z offset]
        sscanf_s(line + 4, "%95s %f", an, 96u, &az);
        auto objs = FindObjectsOfClass("Actor", an, 1);
        if (!objs.empty() && p.controller) {
            FVector t = ActorLocation(objs[0]);
            const float dx = t.X - p.location.X, dy = t.Y - p.location.Y, dz = t.Z + az - (p.location.Z + 64.f);
            const float yaw = atan2f(dy, dx) * 32768.f / 3.14159265f;
            const float pitch = atan2f(dz, sqrtf(dx * dx + dy * dy)) * 32768.f / 3.14159265f;
            FRotator r{static_cast<int>(pitch) & 0xFFFF, static_cast<int>(yaw) & 0xFFFF, 0};
            Log("aim: %s at (%.0f, %.0f, %.0f), dist %.0f -> pitch %d yaw %d (%d)", ObjectPath(objs[0]).c_str(), t.X, t.Y,
                t.Z, sqrtf(dx * dx + dy * dy + dz * dz), r.Pitch, r.Yaw, SetActorRotation(p.controller, r));
        } else {
            Log("aim: no actor '%s'", line + 4);
        }
    } else if (strncmp(line, "hack ", 5) == 0) {
        DebugHack(line + 5);
    } else if (strncmp(line, "pvp", 3) == 0 && (line[3] == ' ' || !line[3])) {  // !pvp on|off|scores|reset|status
        PvpCommand(line[3] ? line + 4 : "");
    } else if (strncmp(line, "ocallc ", 7) == 0) {  // !ocallc <object|pawn|pc> <Function> <Class> [int]: class at 0, int at 4
        char name[96] = {}, fn[64] = {}, cn[64] = {};
        int arg = 0;
        sscanf_s(line + 7, "%95s %63s %63s %d", name, 96u, fn, 64u, cn, 64u, &arg);
        LocalPlayer lp = ReadLocalPlayer();
        void* o = strcmp(name, "pawn") == 0 ? lp.pawn : strcmp(name, "pc") == 0 ? lp.controller : nullptr;
        if (!o) {
            auto v = FindObjectsOfClass("Object", name, 1);
            if (!v.empty()) o = v[0];
        }
        void* cls = FindLoadedClass(cn);
        if (!cls) {  // not a class: an object of that name (e.g. UISelectWeapon PlayerDistanceHackingTool0)
            for (void* x : FindObjectsOfClass("Object", cn, 8))
                if (ObjectName(x) == cn) cls = x;
        }
        std::wstring wfn(fn, fn + strlen(fn));
        const int size = o ? FunctionParmsSize(o, wfn.c_str()) : -1;
        uint8_t parms[256] = {};
        memcpy(parms, &cls, 4);
        memcpy(parms + 4, &arg, 4);
        const bool ok = cls && size >= 4 && size <= 248 && CallFunction(o, wfn.c_str(), parms, static_cast<size_t>(size));
        Log("ocallc: %s.%s(%s %p, %d) size %d -> %d", o ? ObjectPath(o).c_str() : name, fn, cn, cls, arg, size, ok);
    } else if (strncmp(line, "ocalln ", 7) == 0) {  // !ocalln <object|pawn|pc> <Function> <Name> [int]: FName at 0, int at 8
        char name[96] = {}, fn[64] = {}, nm[64] = {};
        int arg = 0;
        sscanf_s(line + 7, "%95s %63s %63s %d", name, 96u, fn, 64u, nm, 64u, &arg);
        LocalPlayer lp = ReadLocalPlayer();
        void* o = strcmp(name, "pawn") == 0 ? lp.pawn : strcmp(name, "pc") == 0 ? lp.controller : nullptr;
        if (!o) {
            auto v = FindObjectsOfClass("Object", name, 1);
            if (!v.empty()) o = v[0];
        }
        std::wstring wfn(fn, fn + strlen(fn));
        const int size = o ? FunctionParmsSize(o, wfn.c_str()) : -1;
        uint8_t parms[256] = {};
        FNameValue n{};
        const bool named = LookupName(nm, n);
        memcpy(parms, &n, 8);
        memcpy(parms + 8, &arg, 4);
        const bool ok = named && size >= 8 && size <= 248 && CallFunction(o, wfn.c_str(), parms, static_cast<size_t>(size));
        Log("ocalln: %s.%s(%s%s, %d) size %d -> %d ret@12 %u", o ? ObjectPath(o).c_str() : name, fn, nm, named ? "" : " ?", arg, size, ok,
            static_cast<unsigned>(parms[12]));
    } else if (strncmp(line, "ocall ", 6) == 0) {  // !ocall <object name> <Function> [int]: call it (test copies)
        char name[96] = {}, fn[64] = {};
        int arg = 0;
        sscanf_s(line + 6, "%95s %63s %d", name, 96u, fn, 64u, &arg);
        auto v = FindObjectsOfClass("Object", name, 1);
        std::wstring wfn(fn, fn + strlen(fn));
        const int size = v.empty() ? -1 : FunctionParmsSize(v[0], wfn.c_str());
        uint8_t parms[256] = {};
        memcpy(parms, &arg, 4);
        const bool ok = size >= 0 && size <= 248 && CallFunction(v[0], wfn.c_str(), parms, static_cast<size_t>(size));
        int32_t first = 0;
        memcpy(&first, parms, 4);
        Log("ocall: %s.%s(%d) size %d -> %d (first 4 bytes after: %d)", v.empty() ? name : ObjectPath(v[0]).c_str(), fn, arg, size, ok, first);
    } else if (strncmp(line, "list ", 5) == 0) {  // !list <Class> [name substring]: up to 80 object paths
        char cls[64] = {}, sub[64] = {};
        sscanf_s(line + 5, "%63s %63s", cls, 64u, sub, 64u);
        auto v = FindObjectsOfClass(cls, sub, 80);
        std::string all;
        for (void* o : v) all += ObjectPath(o) + " | ";
        Log("list: %u %s: %s", static_cast<unsigned>(v.size()), cls, all.c_str());
    } else if (strncmp(line, "obool ", 6) == 0) {  // !obool <pawn|pc|0-3> <BoolProp> [0|1] (was a 2nd !pbool)
        char who[16] = {}, prop[64] = {};
        int v = -1;
        sscanf_s(line + 6, "%15s %63s %d", who, 16u, prop, 64u, &v);
        LocalPlayer p = ReadLocalPlayer();
        void* o = strcmp(who, "pc") == 0 ? p.controller : strcmp(who, "pawn") == 0 ? p.pawn
                                                         : PuppetActor(static_cast<uint8_t>(atoi(who)));
        if (o && v >= 0) SetBoolProp(o, prop, v != 0);
        Log("pbool: %s.%s = %d", who, prop, o ? GetBoolProp(o, prop) : -2);
    } else if (strncmp(line, "popt ", 5) == 0) {  // !popt <name> <0|1>
        char name[32] = {};
        int v = 0;
        sscanf_s(line + 5, "%31s %d", name, 32u, &v);
        SetPuppetOption(name, v);
    } else if (strncmp(line, "pcall ", 6) == 0) {  // !pcall <player id> <Function> (no parameters)
        int id = -1;
        char fn[64] = {};
        sscanf_s(line + 6, "%d %63s", &id, fn, 64u);
        void* a = id >= 0 ? PuppetActor(static_cast<uint8_t>(id)) : nullptr;
        std::wstring w(fn, fn + strlen(fn));
        uint8_t parms[64] = {};
        Log("pcall: %s -> %d", fn, a ? CallFunction(a, w.c_str(), parms, sizeof(parms)) : -1);
    } else if (strncmp(line, "nativefn ", 9) == 0) {  // !nativefn <exe rva hex>: UFunctions whose native pointer is it
        const uintptr_t want = ExeBase() + strtoul(line + 9, nullptr, 16);
        int found = 0;
        for (void* f : FindObjectsOfClass("Function", "", 200000)) {
            const uint8_t* fb = static_cast<const uint8_t*>(f);
            for (int off = 0x20; off < 0x140; off += 4) {
                uintptr_t v = 0;
                if (IsBadReadPtr(fb + off, 4)) break;
                memcpy(&v, fb + off, 4);
                if (v == want) {
                    Log("nativefn: %s (at +0x%x)", ObjectPath(f).c_str(), off);
                    ++found;
                    break;
                }
            }
            if (found > 10) break;
        }
        Log("nativefn: %d found for %p", found, reinterpret_cast<void*>(want));
    } else if (strncmp(line, "fncallers ", 10) == 0) {  // !fncallers <FunctionName>: functions whose script calls it (final call)
        char fn[64] = {};
        sscanf_s(line + 10, "%63s", fn, 64u);
        std::set<uintptr_t> target;
        for (void* f : FindObjectsOfClass("Function", fn, 64))
            if (ObjectName(f) == fn) target.insert(reinterpret_cast<uintptr_t>(f)), Log("fncallers: target %s", ObjectPath(f).c_str());
        int found = 0;
        for (const char* c : {"Function", "State"})
            for (void* f : FindObjectsOfClass(c, "", 200000)) {
                const uint8_t* fb = static_cast<const uint8_t*>(f);
                for (int off = 0x20; off < 0x100 && found < 60; off += 4) {
                    if (IsBadReadPtr(fb + off, 12)) break;
                    const uint8_t* data = *reinterpret_cast<const uint8_t* const*>(fb + off);
                    const int num = *reinterpret_cast<const int*>(fb + off + 4), mx = *reinterpret_cast<const int*>(fb + off + 8);
                    if (!data || num < 4 || num > 20000 || mx < num || mx > 40000 || IsBadReadPtr(data, num)) continue;
                    bool hit = false;
                    for (int i = 0; i + 4 <= num && !hit; ++i) {
                        uintptr_t q;
                        memcpy(&q, data + i, 4);
                        hit = target.count(q) && reinterpret_cast<uintptr_t>(f) != q;
                    }
                    if (hit) {
                        ++found, Log("fncallers: %s (%s) calls %s", ObjectPath(f).c_str(), c, fn);
                        break;
                    }
                }
            }
        Log("fncallers: %d found", found);
    } else if (strncmp(line, "bytecode ", 9) == 0) {  // !bytecode <object> <Function>: objects its script refers to
        char name[96] = {}, fn[64] = {};
        sscanf_s(line + 9, "%95s %63s", name, 96u, fn, 64u);
        auto v = FindObjectsOfClass("Object", name, 1);
        std::wstring wfn(fn, fn + strlen(fn));
        void* f = v.empty() ? nullptr : FindFunctionObject(v[0], wfn.c_str());
        if (!f) {
            Log("bytecode: no %s.%s", name, fn);
        } else {
            std::set<uintptr_t> known;
            for (const char* c : {"Property", "Function", "Class", "Const", "Enum"})
                for (void* o : FindObjectsOfClass(c, "", 200000)) known.insert(reinterpret_cast<uintptr_t>(o));
            const uint8_t* fb = static_cast<const uint8_t*>(f);
            Log("bytecode: function %s at %p, %u known objects", ObjectPath(f).c_str(), f, static_cast<unsigned>(known.size()));
            for (int off = 0x20; off < 0x100; off += 4) {
                const uint8_t* data = *reinterpret_cast<const uint8_t* const*>(fb + off);
                const int num = *reinterpret_cast<const int*>(fb + off + 4), mx = *reinterpret_cast<const int*>(fb + off + 8);
                if (!data || num < 4 || num > 20000 || mx < num || mx > 40000 || IsBadReadPtr(data, num)) continue;
                std::string refs;
                int hits = 0;
                for (int i = 0; i + 4 <= num; ++i) {
                    uintptr_t q;
                    memcpy(&q, data + i, 4);
                    if (known.count(q)) {
                        ++hits;
                        char b[16];
                        snprintf(b, sizeof(b), "@%d(%02x) ", i, i ? data[i - 1] : 0);
                        refs += b + ObjectPath(reinterpret_cast<void*>(q)) + " | ";
                        if (refs.size() > 900) Log("bytecode: refs %s", refs.c_str()), refs.clear();
                    }
                }
                std::string hex;
                for (int i = 0; i < num && i < 2400; ++i) {
                    if (hex.size() >= 800) Log("bytecode: hex %s", hex.c_str()), hex.clear();
                    char b[4];
                    snprintf(b, sizeof(b), "%02x", data[i]);
                    hex += b;
                }
                std::string names;
                for (int i = 0; i + 1 + static_cast<int>(sizeof(FNameValue)) <= num; ++i)
                    if (data[i] == 0x1B) {  // EX_VirtualFunction <FName>
                        FNameValue nv{};
                        memcpy(&nv, data + i + 1, sizeof(nv));
                        names += "@" + std::to_string(i) + " " + NameEntryText(nv) + " ";
                        if (names.size() > 600) Log("bytecode: calls %s", names.c_str()), names.clear();
                    }
                Log("bytecode: calls %s", names.c_str());
                Log("bytecode: %s off 0x%x: %d bytes, %d refs: %s", ObjectPath(f).c_str(), off, num, hits, refs.c_str());
                Log("bytecode: hex %s", hex.c_str());
            }
        }
    } else if (strncmp(line, "adam ", 5) == 0) {  // !adam <n>: set this player's ADAM (tests, logged)
        LocalPlayer p = ReadLocalPlayer();
        const int off = p.pawn ? CheckedPropOffset(p.pawn, "ADAM", "IntProperty", 4) : -1;
        if (off >= 0) *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(p.pawn) + off) = atoi(line + 5);
        Log("adam: set to %d (%d)", atoi(line + 5), off >= 0);
    } else if (strncmp(line, "input inject ", 13) == 0) {  // !input inject ...: queued DirectInput test events
        InputInjectCommand(line + 13);
    } else if (strncmp(line, "heal", 4) == 0 && (line[4] == 0 || line[4] == ' ')) {  // !heal [hp]: this player's health (tests)
        LocalPlayer p = ReadLocalPlayer();
        const float hp = line[4] ? static_cast<float>(atof(line + 5)) : 200.f;
        // Not while dead: health back on a dead player left it on the death popup with the bot's death handling
        // skipped (17:24, mortal test).
        if (p.pawn && EnemyHealth(p.pawn) > 0.f) SetEnemyHealth(p.pawn, hp);
        Log("heal: health -> %.1f", p.pawn ? EnemyHealth(p.pawn) : -1.f);
    } else if (strncmp(line, "money ", 6) == 0) {  // !money <n>: set this player's Credits (tests, logged)
        LocalPlayer p = ReadLocalPlayer();
        const int off = p.pawn ? CheckedPropOffset(p.pawn, "Credits", "IntProperty", 4) : -1;
        if (off >= 0) *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(p.pawn) + off) = atoi(line + 6);
        Log("money: set to %d (%d)", atoi(line + 6), off >= 0);
    } else if (strcmp(line, "inv") == 0) {  // !inv: this player's own state (tonics, ADAM, EVE, item counts)
        DebugInventory();
    } else if (strncmp(line, "travelme ", 9) == 0) {  // !travelme <map>: the guest's own snapshot travel (tests)
        DebugTravelMyself(line + 9);
    } else if (strncmp(line, "tonic ", 6) == 0) {  // !tonic <Name_Tonic>: equip it on this player (tests, logged)
        Log("tonic: equip %s -> %d", line + 6, DebugEquipTonic(line + 6));
    } else if (strcmp(line, "tonics") == 0) {  // !tonics: this player's equipped tonics and plasmids
        LocalPlayer p = ReadLocalPlayer();
        std::string out;
        int n = 0;
        if (p.pawn && CallFunction(p.pawn, L"GetNumAvailablePlasmids", &n, 4))
            for (int i = 0; i < n && i < 64; ++i) {
                uint8_t parms[12] = {};
                memcpy(parms, &i, 4);
                if (!CallFunction(p.pawn, L"GetAvailablePlasmidNameByIndex", parms, sizeof(parms))) continue;
                FNameValue nv;
                memcpy(&nv, parms + 4, sizeof(nv));
                uint8_t q[12] = {};
                memcpy(q, &nv, sizeof(nv));
                const bool eq = CallFunction(p.pawn, L"IsPlasmidEquipped", q, sizeof(q)) && (q[8] & 1);
                out += NameEntryText(nv) + (eq ? "[E] " : " ");
            }
        Log("tonics: %d available: %s", n, out.c_str());
    } else if (strncmp(line, "nameidx ", 8) == 0) {  // !nameidx <n> [n...]: name text of FName indices
        std::string out;
        for (const char* q = line + 8; *q;) {
            char* e = nullptr;
            const long v = strtol(q, &e, 10);
            if (e == q) break;
            FNameValue nv{static_cast<int32_t>(v), 0};
            out += std::to_string(v) + "=" + NameEntryText(nv) + " ";
            q = e;
        }
        Log("nameidx: %s", out.c_str());
    } else if (strncmp(line, "names ", 6) == 0) {  // !names <substring>
        auto v = FindNames(line + 6, 80);
        for (auto& n : v) Log("names: %d %s", n.first, n.second.c_str());
        Log("names: %u", static_cast<unsigned>(v.size()));
    } else if (strncmp(line, "trace ", 6) == 0) {  // !trace <seconds>
        StartEventTrace(static_cast<unsigned>(atoi(line + 6)));
    } else if (strncmp(line, "oprops ", 7) == 0) {  // !oprops <Class> <index> [filter]: property values
        char cls[64] = {}, filt[64] = {};
        int idx = 0;
        sscanf_s(line + 7, "%63s %d %63s", cls, 64u, &idx, filt, 64u);
        // Class:substring picks by object name (e.g. Quest:EDU_ThawFrozenDoor 0)
        char* colon = strchr(cls, ':');
        const char* osub = "";
        if (colon) *colon = 0, osub = colon + 1;
        auto objs = FindObjectsOfClass(cls, osub, static_cast<size_t>(idx) + 1);
        if (static_cast<int>(objs.size()) <= idx) {
            Log("oprops: no %s #%d", cls, idx);
        } else {
            auto* o = static_cast<uint8_t*>(objs[idx]);
            Log("oprops: %s class %s archetype %s", ObjectPath(o).c_str(), ClassName(o).c_str(),
                ObjectPath(*reinterpret_cast<void**>(o + 0x34)).c_str());
            for (auto& d : DescribeProperties(o, filt)) {
                char name[96] = {}, type[48] = {};
                unsigned off = 0;
                if (sscanf_s(d.c_str(), "%95s %47s @%x", name, 96u, type, 48u, &off) != 3 || off < 0x40) continue;
                std::string v;
                char buf[200];
                if (!strcmp(type, "ObjectProperty") || !strcmp(type, "ClassProperty")) {
                    v = ObjectPath(*reinterpret_cast<void**>(o + off));
                } else if (!strcmp(type, "FloatProperty")) {
                    snprintf(buf, sizeof(buf), "%g", *reinterpret_cast<float*>(o + off)); v = buf;
                } else if (!strcmp(type, "BoolProperty")) {
                    const size_t dot = std::string(name).rfind('.');
                    snprintf(buf, sizeof(buf), "%d", GetBoolProp(o, dot == std::string::npos ? name : name + dot + 1)); v = buf;
                } else if (!strcmp(type, "IntProperty")) {
                    snprintf(buf, sizeof(buf), "%d (0x%x)", *reinterpret_cast<int*>(o + off), *reinterpret_cast<int*>(o + off)); v = buf;
                } else if (!strcmp(type, "ByteProperty")) {
                    snprintf(buf, sizeof(buf), "%u", o[off]); v = buf;
                } else if (!strcmp(type, "NameProperty")) {
                    v = NameEntryText(*reinterpret_cast<FNameValue*>(o + off));
                } else {
                    snprintf(buf, sizeof(buf), "[%08x]", *reinterpret_cast<unsigned*>(o + off)); v = buf;
                }
                Log("oprops: %s = %s", name, v.c_str());
            }
        }
    } else if (strcmp(line, "rep dump") == 0) {
        DebugRepState();
    } else if (strncmp(line, "saves ", 6) == 0) {  // !saves off|on
        SetSavesOff(strcmp(line + 6, "off") == 0);
    } else if (strncmp(line, "rep fires ", 10) == 0) {  // !rep fires on|off
        SetRepFireHooks(strcmp(line + 10, "on") == 0);
    } else if (strncmp(line, "rep ", 4) == 0) {  // !rep on|off
        SetRepEnabled(strcmp(line + 4, "on") == 0);
    } else if (strcmp(line, "ammo") == 0 || strncmp(line, "ammo ", 5) == 0) {
        DebugAmmo(line[4] ? atoi(line + 5) : -1);
    } else if (strncmp(line, "hurt ", 5) == 0) {  // !hurt <enemy substring> <stimuli substring>
        char e[64] = {}, st[64] = {};
        sscanf_s(line + 5, "%63s %63s", e, 64u, st, 64u);
        DebugHurt(e, st);
    } else if (strcmp(line, "sync") == 0) {  // !sync: guest asks the host for its save
        RequestGameSync();
    } else if (strncmp(line, "iso ", 4) == 0) {  // !iso <mask>
        SetIsolationOffMask(static_cast<int>(strtol(line + 4, nullptr, 0)));
    } else if (strncmp(line, "yawlog ", 7) == 0) {  // !yawlog <seconds>
        g_yawLogUntil = GetTickCount() + 1000u * static_cast<unsigned>(atoi(line + 7));
    } else if (strncmp(line, "puppets ", 8) == 0) {  // !puppets on|off
        SetPuppetsEnabled(strcmp(line + 8, "off") != 0);
        Log("puppets %s", line + 8);
    } else if (strcmp(line, "status") == 0) {
        NetStatus s = GetNetStatus();
        LocalPlayer p = ReadLocalPlayer();
        Log("status: net %s '%s' id %u peers %u ping %u; map %s pawn %s", s.mode.c_str(), s.state.c_str(), s.localId,
            s.peers, s.pingMs, CurrentMapName().c_str(), ClassName(p.pawn).c_str());
        for (const auto& r : RemotePlayers())
            if (void* a = PuppetActor(r.id)) {
                FVector l = ActorLocation(a);
                Log("status: puppet %u %s at (%.1f, %.1f, %.1f), player at (%.1f, %.1f, %.1f)", r.id, ClassName(a).c_str(), l.X,
                    l.Y, l.Z, r.location.X, r.location.Y, r.location.Z);
            }
    } else {
        Log("unknown command '!%s'", line);
    }
}

// A line in the game's message area (PlayerController.ClientMessage(string S, name Type)). The FString
// points at our buffer; ProcessEvent does not free parameters (BS1 gamesync does the same).
void ShowMessage(void* pc, const std::string& text) {
    if (!pc) return;
    const int size = FunctionParmsSize(pc, L"ClientMessage");
    const int offS = FunctionParamOffset(pc, L"ClientMessage", "S");
    if (size <= 0 || size > 64 || offS < 0) return;
    static wchar_t buf[256];
    std::wstring w(text.begin(), text.end());
    wcsncpy_s(buf, w.c_str(), _TRUNCATE);
    uint8_t parms[64] = {};
    struct FStr { wchar_t* data; int num, max; } f{buf, static_cast<int>(wcslen(buf)) + 1, static_cast<int>(wcslen(buf)) + 1};
    memcpy(parms + offS, &f, sizeof(f));
    Log("message '%s' -> %d", text.c_str(), CallFunction(pc, L"ClientMessage", parms, size));
}

// Connection state in the window title and, when it changes, as an in-game message.
void UpdateStatus(const LocalPlayer& p) {
    static DWORD last = 0;
    const DWORD now = GetTickCount();
    if (now - last < 500) return;
    last = now;
    NetStatus ns = GetNetStatus();
    std::string text;
    auto remotes = RemotePlayers();
    std::string names;
    for (const auto& r : remotes) names += (names.empty() ? "" : ", ") + r.name;
    if (ns.mode == "host")
        text = "co-op host: " + (remotes.empty() ? std::string("waiting for players") :
                                                   std::to_string(remotes.size()) + " connected (" + names + ")");
    else if (ns.mode == "join")
        text = remotes.empty() ? "co-op: " + ns.state : "co-op: connected to " + names;
    SetWindowStatus(text);
    static std::string shown;
    static void* shownPawn = nullptr;
    if (p.pawn && (text != shown || p.pawn != shownPawn)) {  // again after each load
        shown = text;
        shownPawn = p.pawn;
        ShowMessage(p.controller, text);
    }
}

// Joiners start where the host stands (same save): step aside so the bodies don't overlap. Each
// player tries its own directions first, 120 uu then 220 uu, with a collision test (BS1 gamesync).
void MoveAsideFromHost(const LocalPlayer& p, const std::string& map) {
    static std::string doneMap;
    static void* donePawn = nullptr;
    static DWORD seenMs = 0;
    const uint8_t id = GetNetStatus().localId;
    if (!p.pawn || id == 0 || (map == doneMap && p.pawn == donePawn) || ModesAny() || StressNoTeleport()) return;
    const PlayerState* host = nullptr;
    auto remotes = RemotePlayers();
    for (const auto& r : remotes)
        if (r.id == 0 && r.map == map) host = &r;
    if (!host) { seenMs = 0; return; }
    if (!seenMs) { seenMs = GetTickCount(); return; }
    if (GetTickCount() - seenMs < 2000) return;  // let the level settle
    doneMap = map;
    donePawn = p.pawn;
    seenMs = 0;
    const float dx = p.location.X - host->location.X, dy = p.location.Y - host->location.Y;
    if (dx * dx + dy * dy > 100.f * 100.f) {
        Log("session: %.0f uu from the host already; not moving aside", sqrtf(dx * dx + dy * dy));
        return;
    }
    static const float dirs[8][2] = {{1, 0}, {0.707f, 0.707f}, {0, 1}, {-0.707f, 0.707f},
                                     {-1, 0}, {-0.707f, -0.707f}, {0, -1}, {0.707f, -0.707f}};
    const int start = (id * 3) % 8;
    for (float dist : {120.f, 220.f})
        for (int k = 0; k < 8; ++k) {
            const float* d = dirs[(start + k) % 8];
            FVector to{host->location.X + d[0] * dist, host->location.Y + d[1] * dist, p.location.Z};
            if (MoveActorTo(p.pawn, to, false)) {
                Log("session: moved aside from the host's position by (%.0f, %.0f)", d[0] * dist, d[1] * dist);
                return;
            }
        }
    Log("session: could not move aside from the host (all spots blocked)");
}

// A joiner that fell far below the host (into a pit, under the tram) is put back at the host's
// position, offset 60 uu along the host's facing, once per 5 s at most.
void RescueIfFallen(const LocalPlayer& p, const std::string& map) {
    static DWORD lastMs = 0;
    if (!p.pawn || GetNetStatus().localId == 0 || ModesAny() || StressNoTeleport()) return;  // match modes: own spawns, any height
    for (const auto& r : RemotePlayers()) {
        if (r.id != 0 || r.map != map || (r.flags & kPlayerDead)) continue;
        // Only a real fall: still dropping (falling for 2 s, 200+ uu below the host; 0.5 s when far below). Standing on a
        // lower floor is not a fall (2026-12-24 14:13: the guest's own Little Sister turn at Gallery's lower garden,
        // 340 uu below the host, was put back at the host's every 5 s).
        static DWORD fallingSince = 0;
        const DWORD now = GetTickCount();
        const bool dropping = p.velocity.Z < -300.f;
        if (!dropping) fallingSince = 0;
        else if (!fallingSince) fallingSince = now;
        const float below = r.location.Z - p.location.Z;
        // Far below and standing is not a fall either: Prelude-2's airlock (airlock_door1) is 27,382 uu below the
        // place the host stands (a stacked level), and a guest sent there was put back the same frame (2026-12-26
        // 11:09: the host's copy of its body touched the door for 66 ms). Far below, half a second of dropping is enough.
        const DWORD need = below < 3000.f ? 2000 : 500;
        if (below < 200.f || !(fallingSince && now - fallingSince > need)) return;
        if (now - lastMs < 5000) return;
        lastMs = now;
        const float yaw = r.rotation.Yaw * 3.14159265f / 32768.f;
        FVector to{r.location.X + 60.f * cosf(yaw), r.location.Y + 60.f * sinf(yaw), r.location.Z + 10.f};
        bool ok = MoveActorTo(p.pawn, to, false) || MoveActorTo(p.pawn, r.location, true);
        Log("session: fell %.0f uu below the host; rescued to the host's position -> %d", r.location.Z - p.location.Z, ok);
        return;
    }
}

// Any player, the host too, that drops for 3 s and is 20,000+ uu below the last place it stood is put back there. In god
// mode FellOutOfWorld does not kill the pawn, and it falls for ever (WelcomeBack 18:47:41: a test teleport onto
// PathNode337 dropped the host through the floor; 20 minutes later its Z was -1.9e9, and every test spawn "in sight" of
// it was made down there). Without god mode the KillZ death comes first and this never runs.
void RescueEndlessFall(const LocalPlayer& p, const std::string& map) {
    static FVector stood{};
    static std::string stoodMap;
    static DWORD fallingSince = 0, lastMs = 0;
    if (!p.pawn || ModesAny()) return;
    const DWORD now = GetTickCount();
    const bool dropping = p.velocity.Z < -300.f;
    if (!dropping) {
        fallingSince = 0;
        if (fabsf(p.velocity.Z) < 50.f) stood = p.location, stoodMap = map;
        return;
    }
    if (!fallingSince) fallingSince = now;
    if (stoodMap != map || now - fallingSince < 3000 || stood.Z - p.location.Z < 20000.f || now - lastMs < 5000) return;
    lastMs = now;
    FVector to = stood;
    to.Z += 20.f;
    const bool ok = MoveActorTo(p.pawn, to, false) || MoveActorTo(p.pawn, stood, true);
    // and stopped: with the fall speed kept it went straight through again (19:05:21 and :26, 1.2 million uu down)
    if (const int vo = FindPropertyOffset(p.pawn, "Velocity"); vo >= 0) {
        const FVector zero{};
        memcpy(static_cast<uint8_t*>(p.pawn) + vo, &zero, sizeof(zero));
    }
    Log("session: fell %.0f uu below where I last stood; put back there and stopped -> %d", stood.Z - p.location.Z, ok);
}

// -coopfpscap=N: sleep at the end of each frame to hold N frames/s (test copies ran at 240-290 uncapped and
// shared the GPU with three other copies). Uses a high-resolution timer period of 1 ms while active.
void CapFrameRate() {
    static int cap = [] {
        const wchar_t* w = wcsstr(GetCommandLineW(), L"-coopfpscap=");
        int v = w ? _wtoi(w + 12) : 0;
        if (v > 0) {
            timeBeginPeriod(1);
            Log("fps cap %d", v);
        }
        return v;
    }();
    if (cap <= 0) return;
    static LARGE_INTEGER last{};
    LARGE_INTEGER f, now;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&now);
    const double frame = 1000.0 / cap;
    if (last.QuadPart) {
        const double el = (now.QuadPart - last.QuadPart) * 1000.0 / f.QuadPart;
        if (el < frame) Sleep(static_cast<DWORD>(frame - el));
    }
    QueryPerformanceCounter(&last);
}

// ---- map-change gate (BS1 203ad46: a guest travel crash came from a grenade mirror and other sync still running during
// ServerTravel). Every map change (the level's own travel, our "open" / LOADGAME, a save load from the menu) closes it:
// mirrors (remote bodies) are destroyed first when we see the change coming, and every sync module stops until the new
// map has had the same pawn for 1 s. Net messages are still pumped (the travel / save handshake runs through them).
bool g_gateOpen = false;
std::string g_gateMap;
void* g_gatePawn = nullptr;
DWORD g_gatePawnSince = 0;
unsigned g_gateGen = 0;
void CloseMapGate(const char* why, bool removeMirrors) {
    ForgetEngineCaches();  // name indices / class pointers are re-checked after a load (BS1 10b4969)
    const bool wasOpen = g_gateOpen;
    if (wasOpen) ++g_gateGen;
    g_gateOpen = false;
    g_gatePawn = nullptr;
    g_gatePawnSince = 0;
    const int bodies = removeMirrors ? RemoveAllPuppetsNow() : 0;
    if (wasOpen || bodies) Log("mapgate: closed (%s): %d remote bodies removed, mod sync frozen until the new map has a pawn for 1 s", why, bodies);
}
bool OnTravelEvent(void*, void* func, void* parms) {
    // A guest's own level exit is the host's travel (gamesync.cpp): blocked here, before the gate closes.
    if (GuestBlocksLevelTravel(func, parms)) return true;
    if (g_gateOpen) CloseMapGate(ObjectPath(func).c_str(), true);  // once: PreLevelTravel runs for many actors in a row
    return false;
}
void HookTravelEvents(const LocalPlayer& p) {
    static std::set<void*> hooked;
    if (!p.controller || !EnsureScriptHook()) return;
    auto hook = [&](void* obj, const wchar_t* fn) {
        void* f = obj ? FindFunctionObject(obj, fn) : nullptr;
        // Not Engine.Actor.PreLevelTravel (inherited by GameInfo, but it runs for every actor during the engine's own
        // actor walk): only functions of the controller or the GameInfo classes.
        if (f && !strstr(ObjectPath(f).c_str(), "Engine.Actor.") && hooked.insert(f).second) {
            HookScriptFunction(f, &OnTravelEvent);
            Log("mapgate: hooked %s", ObjectPath(f).c_str());
        }
    };
    hook(p.controller, L"PreClientTravel");
    hook(p.controller, L"ClientTravel");
    static DWORD gameAt = 0;
    if (GetTickCount() - gameAt > 5000) {
        gameAt = GetTickCount();
        for (void* g : FindObjectsOfClass("GameInfo", "", 2)) {
            hook(g, L"ProcessServerTravel");
            hook(g, L"PreLevelTravel");
        }
    }
}
// True when the mod's sync may run this frame.
bool MapGateTick(const LocalPlayer& p) {
    const std::string map = p.pawn ? CurrentMapName() : std::string();
    if (g_gateOpen && (!p.pawn || map != g_gateMap || p.pawn != g_gatePawn)) {
        CloseMapGate(!p.pawn ? "no pawn" : map != g_gateMap ? "map changed" : "new pawn", false);
        ForgetPuppets();  // the level that owned them is gone or going
    }
    if (g_gateOpen) return true;
    if (!p.pawn) return false;
    const DWORD now = GetTickCount();
    if (p.pawn != g_gatePawn || map != g_gateMap) g_gatePawn = p.pawn, g_gateMap = map, g_gatePawnSince = now;
    if (now - g_gatePawnSince < 1000) return false;
    g_gateOpen = true;
    Log("mapgate: open on %s (pawn for 1 s)", map.c_str());
    HookTravelEvents(p);
    return true;
}

void OnFrame(float dt) {
    struct AtEnd {
        ~AtEnd() { CapFrameRate(); }
    } atEnd;
    static bool xinput = false;
    if (!xinput) {  // not in DllMain: it may load xinput1_3.dll
        xinput = true;
        InstallXInputIsolation();
        InstallLoadScreenHook();
        InstallNameTags();
        InstallNullActorGuards();
        InstallPuppetAllyHook();
        InstallVitaNearHostHook();
    }
    PumpNetMessages();
    LocalPlayer p = ReadLocalPlayer();
    if (p.pawn) {
        PlayerState s;
        s.name = Cfg().playerName;
        s.map = CurrentMapName();
        s.location = p.location;
        s.rotation = p.rotation;
        s.velocity = p.velocity;
        s.physics = p.physics;
        s.flags = p.health <= 0.f || ModesLocalDown() || NoChamberWaiting() ? kPlayerDead : 0;
        if (GetBoolProp(p.pawn, "LittleSisterModeActive") == 1) s.flags |= kPlayerLittleSister;
        if (void* sis = GetObjectProp(p.pawn, "AdoptedGatherer"); sis && GetBoolProp(sis, "bIsBeingCarried") == 1)
            s.flags |= kPlayerCarrying;
        PublishLocalState(s);
    }
    if (g_yawLogUntil && p.controller) {
        static DWORD lastYaw = 0;
        const DWORD now = GetTickCount();
        if (now > g_yawLogUntil) g_yawLogUntil = 0;
        else if (now - lastYaw >= 1000) {
            lastYaw = now;
            HWND fg = GetForegroundWindow();
            DWORD fpid = 0;
            GetWindowThreadProcessId(fg, &fpid);
            Log("yaw: %d pitch %d (foreground %s)", p.rotation.Yaw, p.rotation.Pitch,
                fpid == GetCurrentProcessId() ? "us" : "other");
        }
    }
    // Per-subsystem cost (ms per 30 s), logged when the mod takes more than 2% of the time.
    static double cost[12] = {};
    static DWORD costT0 = GetTickCount();
    LARGE_INTEGER qf, q0, q1;
    QueryPerformanceFrequency(&qf);
    // Wall-clock frame time (stress test 2026-12-24): average, worst, and frames over 50 / 100 ms per 30 s.
    static LARGE_INTEGER frameLast{};
    static double frameSum = 0, frameMax = 0;
    static SYSTEMTIME frameMaxAt{};
    static unsigned frameN = 0, frameOver50 = 0, frameOver100 = 0;
    {
        LARGE_INTEGER fnow;
        QueryPerformanceCounter(&fnow);
        if (frameLast.QuadPart) {
            const double ms = (fnow.QuadPart - frameLast.QuadPart) * 1000.0 / qf.QuadPart;
            frameSum += ms, ++frameN;
            if (ms > frameMax) frameMax = ms, GetLocalTime(&frameMaxAt);
            if (ms > 50.0) ++frameOver50;
            if (ms > 100.0) ++frameOver100;
        }
        frameLast = fnow;
    }
    int slot = 0;
    // The mod's worst single frame per 30 s and the subsystem that took most of it (round 9: no frame of the mod's own
    // work should take more than a few ms; the Holdable scans of the test bot took 6 ms a call).
    static double worstMod = 0, worstPart = 0;
    static int worstSlot = -1;
    static SYSTEMTIME worstAt{};
    double frameMod = 0, framePart = 0;
    int frameSlot = -1;
    auto timed = [&](auto&& fn) {
        QueryPerformanceCounter(&q0);
        fn();
        QueryPerformanceCounter(&q1);
        const double ms = (q1.QuadPart - q0.QuadPart) * 1000.0 / qf.QuadPart;
        cost[slot] += ms;
        frameMod += ms;
        if (ms > framePart) framePart = ms, frameSlot = slot;
        ++slot;
        if (frameMod > worstMod) worstMod = frameMod, worstPart = framePart, worstSlot = frameSlot, GetLocalTime(&worstAt);
    };
    timed([&] { GameSyncTick(); });
    // The menu (Host / Join on the main menu, no pawn) and the bot (local input only) always run; the sync modules
    // only with the map-change gate open.
    const bool gate = MapGateTick(p);
    timed([&] { if (gate) UpdateNameTags(); });
    timed([&] { if (gate) UpdateDoors(dt); });
    timed([&] { if (gate) UpdateRep(dt); });
    timed([&] { if (gate) UpdateWorld(); });
    timed([&] { if (gate) UpdateTriggerSync(), UpdateParity(), UpdateOwnState(); });
    timed([&] { if (gate) UpdateCombat(), UpdateModes(dt); });
    timed([&] { UpdateMenu(); });
    timed([&] { UpdateAutopilot(dt); });
    if (GetTickCount() - costT0 >= 30000) {
        double total = 0;
        for (double c : cost) total += c;
        const double span = GetTickCount() - costT0;
        if (total > span * 0.02)
            Log("perf: mod %.0f ms of %.0f: sync %.0f tags %.0f doors %.0f rep %.0f world %.0f trig %.0f combat %.0f menu %.0f ap %.0f puppets %.0f",
                total, span, cost[0], cost[1], cost[2], cost[3], cost[4], cost[5], cost[6], cost[7], cost[8], cost[9]);
        for (double& c : cost) c = 0;
        costT0 = GetTickCount();
        if (frameN)
            Log("frame: avg %.1f ms (%.0f fps), worst %.0f ms (frame ending %02d:%02d:%02d.%03d), %u over 50 ms, %u over 100 ms, %u players here",
                frameSum / frameN, 1000.0 * frameN / span, frameMax, frameMaxAt.wHour, frameMaxAt.wMinute, frameMaxAt.wSecond,
                frameMaxAt.wMilliseconds, frameOver50, frameOver100, static_cast<unsigned>(PuppetCount()) + 1u);
        frameSum = frameMax = 0, frameN = frameOver50 = frameOver100 = 0;
        if (worstMod > 4.0) {
            static const char* const kParts[] = {"sync", "tags", "doors", "rep", "world", "trig", "combat", "menu", "ap", "puppets", "?", "?"};
            Log("perf: worst mod frame %.1f ms (%s %.1f ms) at %02d:%02d:%02d.%03d", worstMod,
                worstSlot >= 0 ? kParts[worstSlot] : "?", worstPart, worstAt.wHour, worstAt.wMinute, worstAt.wSecond, worstAt.wMilliseconds);
        }
        worstMod = worstPart = 0, worstSlot = -1;
        if (IsNetActive()) LogNetStats();
        LogScanStats();
        perf::LogSlowScopes();
    }
    StepNameIndex(1.0);
    if (!gate) return;
    if (IsNetActive()) {
        UpdateStatus(p);
        MoveAsideFromHost(p, CurrentMapName());
        RescueIfFallen(p, CurrentMapName());
        RescueEndlessFall(p, CurrentMapName());
    }
    slot = 9;
    timed([&] { if (IsNetActive()) UpdatePuppets(RemotePlayers(), p.pawn ? CurrentMapName() : std::string(), dt); });
    static float since = 0.f;
    since += dt;
    if (since >= 5.f && IsNetActive()) {
        since = 0.f;
        for (const auto& r : RemotePlayers())
            Log("remote: player %u '%s' map=%s loc=(%.1f, %.1f, %.1f) yaw=%d age=%ums", r.id, r.name.c_str(), r.map.c_str(),
                r.location.X, r.location.Y, r.location.Z, r.rotation.Yaw, r.ageMs);
    }
}
}  // namespace

void PrepareMapChange(const char* why) { CloseMapGate(why, true); }
bool MapGateOpen() { return g_gateOpen; }
unsigned MapGateGeneration() { return g_gateGen; }

void StartSession() {
    SetCommandHandler(&HandleCommand);
    AddFrameCallback(&OnFrame);
    StartGameSync();
    StartCombatSync();
    StartRep();
    StartWorldSync();
    StartTriggerSync();
    StartParity();
    StartAutopilot();
    LogSanitizeShellFolders();  // log privacy: Documents/AppData/profile from the shell, now that DllMain is done
    StartModes();
    steamnet::Start();  // before StartNet: a Steam session waits for it to initialise
    StartBrowser();
    StartNet();
}
}  // namespace coop
