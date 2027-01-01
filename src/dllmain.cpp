// BioShock2Coop proxy DLL entry point (loaded by Bioshock2HD.exe as dinput8.dll).
#include "achievements.h"
#include <windows.h>
#include "config.h"
#include "engine.h"
#include "input_isolation.h"
#include "instance.h"
#include "log.h"
#include "profile.h"
#include "session.h"

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        coop::LogInit();
        HMODULE exe = GetModuleHandleW(nullptr);
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        coop::Log("BioShock2Coop loaded. pid=%lu exe base=%p exe=%ls", GetCurrentProcessId(), exe, path);
        coop::InstallCrashWatch();
        coop::InstallSaveFaultDescriber();
        coop::LoadConfig();
        // The exe's imports are bound before our DllMain runs and before the exe's entry point,
        // so IAT patches here take effect before the game creates its single-instance mutex.
        coop::InstallMultiInstanceHooks();
        coop::InstallStartupDiagnostics();
        coop::InstallInputIsolation();
        coop::InstallAchievementGuard();
        coop::InstallProfileRedirect();
        coop::StartWindowTagger();
        coop::StartEngineBootstrap();
        coop::StartSession();
    }
    if (reason == DLL_PROCESS_DETACH) coop::LogShutdown();
    return TRUE;
}
