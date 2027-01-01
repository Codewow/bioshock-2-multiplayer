// M6: doors open for remote players (BioShock 1 doors.cpp, mechanism 1 "proximity").
//
// BioShock doors open on Touch and stay open while a live pawn is in their PawnsInsideDoor list. A remote
// player's body is moved with FarMoveActor and never produces a real Touch, so every frame each body is
// tested against each door's collision cylinder: entering calls ShockDoor.Touch(body), leaving calls
// ShockDoor.PawnInDoorWasDestroyed(body) (which only removes it from the list). The door's own script
// does the rest: locked doors stay locked, unpowered doors stay shut, the door closes once nobody is in.
// Every copy does this for the bodies it shows, so each copy's doors follow every player.
// Door state changed by scripts (unlock, hacking, level scripts) is not sent yet: story sync covers it on
// the next level load.
#include "doors.h"

#include <windows.h>

#include <cmath>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "engine.h"
#include "log.h"
#include "net.h"
#include "puppets.h"

namespace coop {
namespace {
struct Door {
    void* actor;
    std::string path;
};
std::vector<Door> g_doors;
std::string g_doorMap;
std::map<std::pair<void*, void*>, float> g_inside;  // (door, body) -> Touch retry cooldown
bool g_layoutChecked = false, g_layoutOk = false;

float FloatProp(void* a, const char* name, float def) {
    const int off = FindPropertyOffset(a, name);
    return off >= 0 ? *reinterpret_cast<float*>(static_cast<uint8_t*>(a) + off) : def;
}

bool DoorHasPawn(void* door, void* pawn) {
    const int off = FindPropertyOffset(door, "PawnsInsideDoor");
    if (off < 0) return false;
    auto* base = static_cast<uint8_t*>(door) + off;
    void** data = *reinterpret_cast<void***>(base);
    const int32_t num = *reinterpret_cast<int32_t*>(base + 4);
    if (!data || num < 0 || num > 256) return false;
    for (int32_t i = 0; i < num; ++i)
        if (data[i] == pawn) return true;
    return false;
}

bool CallWithObject(void* obj, const wchar_t* fn, void* arg) {
    void* parms[1] = {arg};
    return CallFunction(obj, fn, parms, sizeof(parms));
}

void Rescan(const std::string& map) {
    g_doors.clear();
    g_inside.clear();
    g_doorMap = map;
    for (void* d : FindObjectsOfClass("ShockDoor", "", 2000)) {
        std::string p = ObjectPath(d);
        if (p.compare(0, map.size() + 1, map + ".") != 0 || !ActorLive(d)) continue;  // this level's doors only
        g_doors.push_back(Door{d, p});
    }
    if (!g_layoutChecked && !g_doors.empty()) {
        g_layoutChecked = true;
        void* d = g_doors[0].actor;
        const int touch = FunctionParmsSize(d, L"Touch"), gone = FunctionParmsSize(d, L"PawnInDoorWasDestroyed");
        const int list = FindPropertyOffset(d, "PawnsInsideDoor");
        g_layoutOk = touch == 4 && gone == 4 && list >= 0;
        Log("doors: Touch parms %d, PawnInDoorWasDestroyed parms %d, PawnsInsideDoor @%d -> %s", touch, gone, list,
            g_layoutOk ? "doors open for remote players" : "layout differs, door proximity off");
    }
    Log("doors: %u doors on %s", static_cast<unsigned>(g_doors.size()), map.c_str());
}
}  // namespace

void UpdateDoors(float dt) {
    LocalPlayer me = ReadLocalPlayer();
    if (!me.pawn || !IsNetActive()) return;
    const std::string key = LevelKey();
    if (key != g_doorMap) {
        Rescan(CurrentMapName());
        g_doorMap = key;
    }
    if (!g_layoutOk) return;

    std::set<void*> bodies;
    for (const PlayerState& r : RemotePlayers())
        if (void* b = PuppetActor(r.id)) bodies.insert(b);
    for (auto& kv : g_inside) kv.second -= dt;

    // Bodies that went away: take them out of the doors we put them in.
    for (auto it = g_inside.begin(); it != g_inside.end();) {
        if (!bodies.count(it->first.second)) {
            void* door = it->first.first;
            if (ActorLive(door) && DoorHasPawn(door, it->first.second))
                CallWithObject(door, L"PawnInDoorWasDestroyed", it->first.second);
            it = g_inside.erase(it);
        } else {
            ++it;
        }
    }

    for (void* body : bodies) {
        // A body being freed (2026-12-25 03:02:34: Touch on Abyss's door ran into it and executed a bad address, caught;
        // the puppet code found the body gone 8 ms later).
        if (!ActorLive(body) || !ObjectInGObjects(body)) continue;
        const FVector pl = ActorLocation(body);
        const float pr = FloatProp(body, "CollisionRadius", 34.f), ph = FloatProp(body, "CollisionHeight", 72.f);
        for (const Door& d : g_doors) {
            if (!ActorLive(d.actor)) continue;
            const FVector dl = ActorLocation(d.actor);
            const float dr = FloatProp(d.actor, "CollisionRadius", 0.f), dh = FloatProp(d.actor, "CollisionHeight", 0.f);
            if (dr <= 0.f || dh <= 0.f) continue;
            const float dx = pl.X - dl.X, dy = pl.Y - dl.Y, dz = fabsf(pl.Z - dl.Z);
            const auto key = std::make_pair(d.actor, body);
            auto it = g_inside.find(key);
            const bool tracked = it != g_inside.end();
            const float margin = tracked ? 16.f : 0.f;  // hysteresis
            const bool inside = sqrtf(dx * dx + dy * dy) <= dr + pr + margin && dz <= dh + ph + margin;
            if (inside) {
                float& cooldown = g_inside[key];
                if (cooldown <= 0.f && !DoorHasPawn(d.actor, body)) {
                    cooldown = 0.5f;
                    const bool ok = CallWithObject(d.actor, L"Touch", body);
                    if (!tracked) Log("doors: remote body entered %s -> Touch (%d)", d.path.c_str(), ok);
                }
            } else if (tracked) {
                if (DoorHasPawn(d.actor, body)) CallWithObject(d.actor, L"PawnInDoorWasDestroyed", body);
                Log("doors: remote body left %s", d.path.c_str());
                g_inside.erase(it);
            }
        }
    }
}
}  // namespace coop
