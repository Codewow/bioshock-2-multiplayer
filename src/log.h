#pragma once
#include <string>
#include <windows.h>

namespace coop {
// Privacy: every line goes through one sanitizer before it is written, so logs can be shared as they are
// (log_sanitize.cpp, BS1's). Folder roots (user profile, Documents, OneDrive, AppData, temp, the game folder) become
// <home>, <docs>, <onedrive>, <appdata>, <temp>, <game>; the Windows user and computer names (and the profile folder
// name) become <user> / <pc>; SteamIDs become <steamid> (SteamID64, [U:1:n], STEAM_0:x:n); IPv4 addresses become
// local / lan / x.x.x.x and IPv6 ones local / lan / x:x::x (ports kept); a typed join host name becomes lan / host
// (LogAddAddressSecret); control characters and bidi overrides become spaces, invalid UTF-8 bytes \xNN. In-mod
// display names ([Net] Name) are logged on purpose; the mod never reads Steam persona names.
std::string SanitizeLogText(const std::string& in);  // = LogSanitize (tools/logscrub)
std::string LogSanitize(const std::string& in);
// A sanitized line cut to at most maxBytes, never inside a UTF-8 sequence. Log() sanitizes the whole formatted line
// first and cuts after, so a cut never leaves part of a path, name, address or SteamID the sanitizer would miss.
constexpr size_t kLogLineMax = 1023;
std::string LogFitLine(std::string s, size_t maxBytes = kLogLineMax);
// Resolves the folders and names to hide from the environment (LogInit, under the loader lock: no shell calls).
void LogSanitizeInit();
// Adds the shell folders (SHGetFolderPathW: Documents, AppData, profile); game thread, StartSession.
void LogSanitizeShellFolders();
// Registers one more value to hide. Thread-safe.
void LogAddSecret(const char* value, const char* replacement);
// A network address for a log line: IPs as LogSanitize shows them, "localhost" as local, a host name as lan (no dots,
// .local/.lan/...) or host. 0.0.0.0 and :: are kept.
std::string LogAddress(const std::string& addr);
// Registers a typed host name (join address) as a secret shown as lan / host wherever it appears later.
void LogAddAddressSecret(const std::string& addr);
// Opens <game dir>\coop_logs\coop_<pid>.log. Safe to call once from DllMain.
void LogInit();
// Appends one line. Written straight to the OS (survives a game crash) but not forced to disk per
// line: a per-line FlushFileBuffers cost ~18 ms on a laptop disk and stalled the game thread.
void Log(const char* fmt, ...);
// Forces the log to disk (crash watch, rare events).
void LogFlush();
// Process exit (DLL_PROCESS_DETACH): flush without taking the log lock.
void LogShutdown();

// ---- Cost measurement and crash breadcrumbs ---------------------------------------------------------
// The mod section the game thread is in ("bots: hunt", "open-all", ...), for the crash watch.
extern const char* volatile g_modSection;
// A thread whose Log calls never wait more than 2 s for the log lock (the hang watch).
extern volatile unsigned long g_logNoWaitTid;
// Installs a vectored handler that logs (rate-limited, flushed) access violations and other fatal
// exceptions raised outside this DLL, with module+RVA and the current mod section. It only logs.
void InstallCrashWatch();
// Optional extra describer, called from the crash watch with the faulting context (engine.cpp).
extern void (*volatile g_crashDescribe)(PEXCEPTION_POINTERS ep);

struct PerfStat {
    double totalMs = 0, maxMs = 0;
    unsigned calls = 0;
    void Add(double ms) {
        totalMs += ms;
        if (ms > maxMs) maxMs = ms;
        ++calls;
    }
    void Reset() { *this = PerfStat{}; }
};
double PerfNowMs();
// Times a scope into `s` and names the mod section for the crash watch.
class PerfScope {
public:
    PerfScope(PerfStat& s, const char* section) : s_(s), prev_(g_modSection), t0_(PerfNowMs()) {
        g_modSection = section;
    }
    ~PerfScope() {
        s_.Add(PerfNowMs() - t0_);
        g_modSection = prev_;
    }
    PerfScope(const PerfScope&) = delete;
    PerfScope& operator=(const PerfScope&) = delete;

private:
    PerfStat& s_;
    const char* prev_;
    double t0_;
};
}  // namespace coop
