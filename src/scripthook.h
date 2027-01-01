#pragma once

namespace coop {
// Script-function hook (BS1 scripthook.cpp): AActor::ProcessRemoteFunction (actor vtable slot 6) runs
// before script function bodies on actors, also for script-to-script calls that never reach
// ProcessEvent. Callbacks run on the game thread before the body; returning true skips the body.
using ScriptHookFn = bool (*)(void* self, void* func, void* parms);
bool EnsureScriptHook();  // game thread, needs the local pawn and controller; true once installed
void HookScriptFunction(void* ufunction, ScriptHookFn fn);
// Also called inside a ScopedNoScriptHooks (the callback reads ScriptHookSuppressDepth() to tell).
void HookScriptFunctionAlways(void* ufunction, ScriptHookFn fn);
struct ScopedNoScriptHooks {
    ScopedNoScriptHooks();
    ~ScopedNoScriptHooks();
};
// The ScopedNoScriptHooks depth: a caller that catches a fault saves it first and puts it back after (the fault skips
// the destructors, which would leave every script hook off).
int ScriptHookSuppressDepth();
// > 0 while a script-hook callback runs (the game's script is inside that function: removals wait, modes.cpp).
int ScriptHookCallbackDepth();
void RestoreScriptHookSuppress(int depth);
}  // namespace coop
