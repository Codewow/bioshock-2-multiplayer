#pragma once
// Engine access for Bioshock2HD.exe (ChangeNumber 29853). Same API shape as the BioShock 1 mod's
// engine.h so its modules can be ported; every address and offset here was found again for BS2
// (re/engine_core.md) and is checked at runtime (identify: lines in the log).
#include <cstdint>
#include <string>
#include <vector>

namespace coop {
struct FVector { float X, Y, Z; };
struct FRotator { int32_t Pitch, Yaw, Roll; };  // 65536 units = 360 degrees

struct LocalPlayer {
    bool valid = false;
    void* controller = nullptr;
    void* pawn = nullptr;
    FVector location{};
    FRotator rotation{};
    FVector velocity{};
    uint8_t physics = 0;
    float health = 0.f;
};

// Background thread: resolve signatures, wait for GEngine, hook UGameEngine::Tick (vtable slot).
void StartEngineBootstrap();
bool EngineReady();

using FrameCallback = void (*)(float dt);
void AddFrameCallback(FrameCallback cb);
// Lines of coop_cmd_<pid>.txt / coop_cmd.txt starting with '!' go to this handler, others to the console.
using CommandHandler = void (*)(const char* line);
void SetCommandHandler(CommandHandler h);

// --- Game thread only ---------------------------------------------------------------------------
bool ExecConsole(const wchar_t* cmd);
LocalPlayer ReadLocalPlayer();
std::string CurrentMapName();
// Map name plus the identity of the loaded level object: changes on every load, also when the same map is
// loaded again (a guest's join sync reloads the map it is already on). "" if there is no local pawn.
std::string LevelKey();  // package of the local pawn's level, e.g. "1-Atlantic"; "" if none
uintptr_t ExeBase();

std::string ObjectName(const void* obj);
std::string ClassName(const void* obj);
std::string ObjectPath(const void* obj);
bool IsA(const void* obj, const char* className);
// A class (from FindLoadedClass) that is className or a subclass of it: classes named by network messages are
// checked against the base the message is for before anything is spawned from them.
bool ClassIsChildOf(const void* cls, const char* className);
bool ObjectInGObjects(const void* obj);
void NoteModDestroy(void* a, const char* how);  // the freed-actor guard names actors the mod destroyed
int ObjectCount();
void InstallSaveFaultDescriber();
// Null-this guards on engine natives that script can reach with a None actor (first frame, game thread).
void InstallNullActorGuards();
// Clears script references (fields, object-array entries) to dead in its package; only = filter on the holder.
int ScrubObjectRefs(const void* dead, bool (*only)(void* obj, const void* dead) = nullptr);
int SanitizeDanglingRefs(const char* mapName);  // before saves: clear refs to freed objects  // clear refs in the map to an actor destroyed natively  // crash watch: name the holder of a dangling ref the save meets
int FindPropertyOffset(const void* obj, const char* propertyName);
// Raw writes into engine objects go through these (2026-12-24: a hardcoded +0xc0 wrote past the end of a 0xb0-byte
// object). The offset comes from reflection; the property's class must be one of `types` ('|'-separated, e.g.
// "FloatProperty", "ObjectProperty|ClassProperty") and off + bytes must fit the object's class PropertiesSize.
// -1 (logged once per class and name) on any mismatch: the caller skips the write.
int CheckedPropOffset(const void* obj, const char* name, const char* types, int bytes);
// A native (non-property) offset: must fit the object's class PropertiesSize. Logged once per class and what.
bool CheckedNativeRange(const void* obj, int off, int bytes, const char* what);
int ObjectPropertiesSize(const void* obj);  // UStruct::PropertiesSize of the object's class; -1 unknown
void* FindPropertyObject(const void* obj, const char* propertyName);
void* GetObjectProp(const void* obj, const char* name);
int GetBoolProp(const void* obj, const char* name);
bool SetBoolProp(void* obj, const char* name, bool v);
void* FindFunctionObject(void* obj, const wchar_t* name);
int FunctionParmsSize(void* obj, const wchar_t* name);
int FunctionParamOffset(void* obj, const wchar_t* fn, const char* param);
std::string DescribeParams(void* obj, const wchar_t* fn);
// Raw parameters from another copy: object, class, interface, string, array, delegate and map parameters (pointers into
// that copy's memory) are zeroed in place, so only plain values (bools, ints, floats, names, bytes) are used.
void ZeroPointerParams(void* obj, const wchar_t* fn, uint8_t* parms, size_t size);
std::string DescribeFunctionParams(void* func);  // a UFunction object's parameters
std::string DescribeFunctionRefs(void* obj, const wchar_t* fn);  // !fnrefs: objects its bytecode refers to
bool CallFunction(void* obj, const wchar_t* name, void* parms = nullptr, size_t parmsSize = 0);
// A UFunction object found by path (e.g. a super class's function FindFunctionObject misses), called on obj.
bool CallFunctionObject(void* obj, void* func, void* parms = nullptr, size_t parmsSize = 0);
int FunctionObjectParmsSize(void* func);
void* FindLoadedClass(const char* name);
void* ClassDefaultObject(void* cls);  // UClass::Defaults as an object (static calls run on it); nullptr if not found
void LogScanStats();
// Uncached scan (sees objects made this frame): destroy paths that must find a just-spawned actor's weapons.
std::vector<void*> FindObjectsOfClassFresh(const char* className, const char* nameSubstr, size_t max);
void InvalidateScanIndex();
void NoteNewObject(void* obj);  // a new object goes into the scan index (no full rebuild)
std::vector<void*> FindObjectsWhoseClassHas(const char* className, const char* classSubstr, size_t max);  // by class-name part, from the index
void ForgetEngineCaches();
unsigned EngineCacheGen();  // bumped at every map change / load  // map change / load: class-chain answers and the scan index are rebuilt
void SetScanCache(bool on);  // !scancache on|off  // object scan cost per class (game thread, every 30 s)
std::vector<void*> FindObjectsOfClass(const char* className, const char* nameSubstr, size_t max);
std::vector<std::string> DescribeProperties(const void* obj, const char* filter);
std::vector<std::string> DescribeFunctions(const void* obj, const char* filter);
bool ActorLive(const void* actor);
// An AI whose brain the mod turned off (ShockAI.DisableAI: a frozen guest replica, a put-away pawn). Its squad
// commander's action tree is no longer whole: DestroyCommander over it faulted (exe+0xa3dcf8, guest Horde 12-31 09:40).
void NoteAiDisabled(const void* actor);
bool AiWasDisabled(const void* actor);
FVector ActorLocation(const void* actor);

// Actor helpers (script natives through ProcessEvent; see engine.cpp).
void* SpawnActorOfClass(void* cls, const FVector& loc, const FRotator& rot);
bool MoveActorTo(void* actor, const FVector& loc, bool noCheck = true);
bool SetActorRotation(void* actor, const FRotator& rot);
bool ActorSetPhysics(void* actor, uint8_t physics);
uint8_t ActorPhysics(const void* actor);  // its Physics byte (0 if unreadable)
void ActorStopMotion(void* actor);        // Velocity and Acceleration to zero
bool ActorSetCollision(void* actor, bool collideActors, bool blockActors);
bool DestroyActor(void* actor);
int DestroyActorClean(void* actor);  // weapons then the actor, script Destroy first; returns weapons removed
// True on the game thread while a game event or script runs (ProcessEvent), or a mod event / script-hook callback: an
// actor removed now could be the one whose tick, damage or commander code is on the stack (modes.cpp defers it).
bool InGameEventOrCallback();
// The level actor this actor belongs to (Actor.XLevel), or null.
void* ActorXLevel(void* actor);
std::vector<void*> HeldBy(void* actor);  // Holdables it holds or owns (cached index + its weapon references; no fresh walk)
// Actor.LinkMesh without a script frame (sets Mesh and resets animation/render state).
bool LinkActorMesh(void* actor, void* mesh);
// Name table. FName as stored in parameters (index, number).
struct FNameValue { int32_t index = 0, number = 0; };
bool LookupName(const char* text, FNameValue& out);
std::string NameEntryText(const FNameValue& n);  // "" for None
// Logs every distinct function that goes through ProcessEvent for `seconds` (debug).
void StartEventTrace(unsigned seconds);
// Recent events on a watched object (player bodies): WatchEvents starts it, UnwatchEvents returns the list and ends it.
void WatchEvents(void* obj);
std::string UnwatchEvents(void* obj);
// The object's FellOutOfWorld event is dropped (player bodies: a zone's KillZ destroyed them).
void SetNoFall(void* obj, bool on);
// Also dropped for any object the filter keeps (game thread, called only for FellOutOfWorld events): rep's host-owned
// replicas on a guest, which this copy must never destroy for its own KillZ.
void SetNoFallFilter(bool (*keep)(void* obj));
void ClearWatchesAndNoFall();  // level change: no slot keeps an old level's address
// Calls cb(obj, parms) on the game thread after (or before) every ProcessEvent of the function with
// this path (e.g. "ShockGame.ShockHUD.PostRender"). Not re-entered from inside a callback. A hook
// registered for a base class function (ShockPawn.TakeDamage) does not see subclass overrides.
void RegisterEventHook(const char* functionPath, void (*cb)(void* obj, void* parms), bool before = false);
// LookupName: exact, case-insensitive; never adds.
std::vector<std::pair<int, std::string>> FindNames(const char* sub, size_t max);
std::string NameAt(int32_t idx);  // the FName table entry text
int NameTableCount();
void StepNameIndex(double budgetMs);
bool NameIndexCurrent();  // the index holds every name in the table now
const std::vector<std::pair<int, std::string>>& MotionNames();  // indexed names with idle / walk / run (lowercased)  // builds the name lookup index a slice per frame (game thread)
}  // namespace coop
