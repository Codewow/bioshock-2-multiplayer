#include "log.h"
#include "wire_policy.h"

#include <windows.h>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include <algorithm>



namespace coop {
namespace {
HANDLE g_file = INVALID_HANDLE_VALUE;
CRITICAL_SECTION g_lock;
}  // namespace
volatile DWORD g_logNoWaitTid = 0;
namespace {
bool g_ready = false;
// Disk flushes happen on a background thread (once a second when something was written, at once on
// warnings/errors), never on the game thread: FlushFileBuffers can take ~18 ms on a laptop disk.
// WriteFile alone already hands each line to the OS, so a game crash loses nothing; the flush only
// matters for a system crash or power loss. The crash watch and shutdown flush synchronously.
HANDLE g_flushEvent = nullptr;
volatile LONG g_dirty = 0;

DWORD WINAPI FlushThread(LPVOID) {
    for (;;) {
        WaitForSingleObject(g_flushEvent, 1000);
        if (InterlockedExchange(&g_dirty, 0) && g_file != INVALID_HANDLE_VALUE) FlushFileBuffers(g_file);
    }
}

// Lines worth having on disk at once.
bool Urgent(const char* msg) {
    return strstr(msg, "WARNING") || strstr(msg, "exception") || strstr(msg, "error") || strstr(msg, "ERROR") ||
           strstr(msg, "crash") || strstr(msg, "hang:") || strstr(msg, "HITCH");
}

}  // namespace

// The privacy filter (log_sanitize.cpp, shared with the BioShock 1 mod).
std::string SanitizeLogText(const std::string& in) { return LogSanitize(in); }

void LogInit() {
    InitializeCriticalSection(&g_lock);
    LogSanitizeInit();  // environment and kernel32 only here (DllMain); shell folders: LogSanitizeShellFolders
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir(exe);
    dir = dir.substr(0, dir.find_last_of(L"\\/")) + L"\\coop_logs";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring path = dir + L"\\coop_" + std::to_wstring(GetCurrentProcessId()) + L".log";
    g_file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
    g_flushEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (g_flushEvent)
        if (HANDLE t = CreateThread(nullptr, 0, FlushThread, nullptr, 0, nullptr)) CloseHandle(t);
    g_ready = true;
}

void Log(const char* fmt, ...) {
    if (!g_ready) return;

    // Format the whole line first: it is sanitized before it is cut, so a cut never leaves part of a path, name,
    // address or SteamID that the sanitizer would no longer recognise.
    char head[1024];
    std::string msg;
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    const int need = vsnprintf(head, sizeof(head), fmt, ap);
    va_end(ap);
    if (need >= static_cast<int>(sizeof(head))) {
        msg.resize(static_cast<size_t>(need < (64 << 10) ? need : (64 << 10)) + 1);
        vsnprintf(&msg[0], msg.size(), fmt, ap2);
        msg.resize(strlen(msg.c_str()));
    } else {
        msg = need > 0 ? head : "";
    }
    va_end(ap2);

    // One line per entry: control characters (CR/LF included) become spaces.
    wire::StripControlChars(&msg[0]);
    const std::string clean = LogFitLine(SanitizeLogText(msg.c_str()));
    SYSTEMTIME t;
    GetLocalTime(&t);
    char line[1200];
    int n = snprintf(line, sizeof(line), "[%02d:%02d:%02d.%03d][tid %lu] %s\r\n", t.wHour, t.wMinute,
                     t.wSecond, t.wMilliseconds, GetCurrentThreadId(), clean.c_str());
    if (n < 0) return;
    if (n > static_cast<int>(sizeof(line)) - 1) n = sizeof(line) - 1;

    // The hang watch thread never waits long for the lock (2026-12-24 15:13 and 16:10: two copies went silent at
    // startup and the hang sampler logged nothing, as if every Log call was stuck): after 2 s it writes unlocked.
    bool locked = true;
    if (GetCurrentThreadId() == g_logNoWaitTid) {
        locked = false;
        for (int i = 0; i < 200 && !(locked = TryEnterCriticalSection(&g_lock) != 0); ++i) Sleep(10);
    } else {
        EnterCriticalSection(&g_lock);
    }
    if (g_file != INVALID_HANDLE_VALUE) {
        DWORD w;
        WriteFile(g_file, line, static_cast<DWORD>(n), &w, nullptr);
    }
    if (locked) LeaveCriticalSection(&g_lock);
    // Only with a debugger attached, and outside the lock: OutputDebugString blocks while a system-wide debug
    // listener is slow, and it used to run under the log lock on every line.
    if (IsDebuggerPresent()) OutputDebugStringA(line);
    InterlockedExchange(&g_dirty, 1);
    if (g_flushEvent && Urgent(clean.c_str())) SetEvent(g_flushEvent);
}

void LogFlush() {
    if (!g_ready) return;
    EnterCriticalSection(&g_lock);
    if (g_file != INVALID_HANDLE_VALUE) FlushFileBuffers(g_file);
    LeaveCriticalSection(&g_lock);
}

// Process exit: other threads are already gone and may have died holding g_lock, so no lock here.
void LogShutdown() {
    if (g_ready && g_file != INVALID_HANDLE_VALUE) FlushFileBuffers(g_file);
}

const char* volatile g_modSection = nullptr;

double PerfNowMs() {
    static LARGE_INTEGER freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

namespace {
volatile LONG g_crashLogs = 0;
HMODULE g_self = nullptr;

void ModuleOf(void* addr, char* out, size_t n, uintptr_t& rva) {
    HMODULE m = nullptr;
    rva = reinterpret_cast<uintptr_t>(addr);
    out[0] = 0;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCSTR>(addr), &m) ||
        !m) {
        snprintf(out, n, "?");
        return;
    }
    char path[MAX_PATH];
    const DWORD len = GetModuleFileNameA(m, path, MAX_PATH);
    const char* base = path;
    for (DWORD i = 0; i < len; ++i)
        if (path[i] == '\\' || path[i] == '/') base = path + i + 1;
    snprintf(out, n, "%s", len ? base : "?");
    rva -= reinterpret_cast<uintptr_t>(m);
}

}  // namespace
void (*volatile g_crashDescribe)(PEXCEPTION_POINTERS ep) = nullptr;
namespace {
LONG CALLBACK CrashWatch(PEXCEPTION_POINTERS ep) {
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_STACK_OVERFLOW && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_PRIV_INSTRUCTION && code != 0xC0000374 /*heap*/)
        return EXCEPTION_CONTINUE_SEARCH;
    void* at = ep->ExceptionRecord->ExceptionAddress;
    HMODULE m = nullptr;
    // Our own guarded reads (SafeRead/Rd) fault on purpose: not interesting.
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCSTR>(at), &m) &&
        m == g_self)
        return EXCEPTION_CONTINUE_SEARCH;
    if (InterlockedIncrement(&g_crashLogs) > 25) return EXCEPTION_CONTINUE_SEARCH;
    char mod[MAX_PATH];
    uintptr_t rva = 0;
    ModuleOf(at, mod, sizeof(mod), rva);
    const ULONG_PTR* info = ep->ExceptionRecord->ExceptionInformation;
    const char* section = g_modSection;
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2)
        Log("crash-watch: exception %08lx at %p (%s+0x%x) %s %p, mod section '%s' (may be caught later)", code, at,
            mod, static_cast<unsigned>(rva), info[0] == 0 ? "reading" : info[0] == 1 ? "writing" : "executing",
            reinterpret_cast<void*>(info[1]), section ? section : "-");
    else
        Log("crash-watch: exception %08lx at %p (%s+0x%x), mod section '%s' (may be caught later)", code, at, mod,
            static_cast<unsigned>(rva), section ? section : "-");
    // The engine's fatal error (appErrorf at exe+0xac54f0 formats into [ebp-0x2000], then writes to address 0 at
    // exe+0xac5559; 02:43 a QuickSave died there): log its message.
    if (rva == 0xac5559 && _stricmp(mod, "Bioshock2HD.exe") == 0) {
        const wchar_t* msg = reinterpret_cast<const wchar_t*>(ep->ContextRecord->Ebp - 0x2000);
        char text[600] = {};
        __try {
            for (int i = 0; i < 590 && msg[i]; ++i) text[i] = msg[i] >= 32 && msg[i] < 127 ? static_cast<char>(msg[i]) : '?';
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        Log("crash-watch: engine fatal error: %s", text);
    }
    // Stack scan: dwords that point into the exe image (likely return addresses), for locating the caller.
    {
        const uintptr_t exe = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(exe + reinterpret_cast<IMAGE_DOS_HEADER*>(exe)->e_lfanew);
        const uintptr_t end = exe + nt->OptionalHeader.SizeOfImage;
        char line[700];
        const uintptr_t* sp = reinterpret_cast<const uintptr_t*>(ep->ContextRecord->Esp);
        uintptr_t top = 0;
        __try {
            top = sp[0];
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        // [esp] as module+offset: tells a jump to 0 from the game's own call from one out of a mod hook.
        HMODULE tm = nullptr;
        char tmn[64] = "?";
        if (top && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                      reinterpret_cast<LPCWSTR>(top), &tm) && tm) {
            char full[MAX_PATH] = {};
            GetModuleFileNameA(tm, full, MAX_PATH);
            const char* b = strrchr(full, '\\');
            snprintf(tmn, sizeof(tmn), "%s", b ? b + 1 : full);
        }
        Log("crash-watch: [esp] %s+0x%x", tmn, static_cast<unsigned>(top - reinterpret_cast<uintptr_t>(tm)));
        int n = snprintf(line, sizeof(line), "crash-watch: stack exe+");
        int found = 0;
        for (int i = 0; i < 256 && found < 24; ++i) {
            uintptr_t v = 0;
            __try {
                v = sp[i];
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                break;
            }
            if (v > exe + 0x1000 && v < end) {
                n += snprintf(line + n, sizeof(line) - n, " %x", static_cast<unsigned>(v - exe));
                ++found;
            }
        }
        Log("%s", line);
    }
    if (g_crashDescribe) g_crashDescribe(ep);
    LogFlush();
    return EXCEPTION_CONTINUE_SEARCH;
}
}  // namespace

void InstallCrashWatch() {
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCSTR>(&InstallCrashWatch), &g_self);
    if (AddVectoredExceptionHandler(0, &CrashWatch)) Log("crash-watch: on (fatal exceptions outside the mod are logged)");
}
}  // namespace coop
