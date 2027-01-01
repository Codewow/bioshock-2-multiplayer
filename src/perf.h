#pragma once
// Frame-cost scopes (round 9): PERF_SCOPE("name") times the rest of the block; the session logs the slowest scopes
// of each 30 s (worst single call and total) when one call took more than 3 ms. The net hooks stay no-ops.
#include <cstddef>
#include <cstdint>
#include <windows.h>
namespace coop::perf {
inline void NetSent(uintptr_t, uint8_t, size_t) {}
inline void NetRecv(uintptr_t, uint8_t, size_t) {}
inline void NetPeer(uintptr_t, int, uint32_t, float) {}
inline void NetPeerGone(uintptr_t) {}
void Record(const char* name, double ms);
void LogSlowScopes();  // and resets
struct Scope {
    const char* name;
    LARGE_INTEGER a;
    explicit Scope(const char* n) : name(n) { QueryPerformanceCounter(&a); }
    ~Scope() {
        static LARGE_INTEGER f{};
        if (!f.QuadPart) QueryPerformanceFrequency(&f);
        LARGE_INTEGER b;
        QueryPerformanceCounter(&b);
        Record(name, (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart);
    }
};
}  // namespace coop::perf
#define PERF_CAT2(a, b) a##b
#define PERF_CAT(a, b) PERF_CAT2(a, b)
#define PERF_SCOPE(name) ::coop::perf::Scope PERF_CAT(perfScope_, __LINE__)(name)
