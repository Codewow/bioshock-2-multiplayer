// Bound wire strings: fixed-size char fields and length-prefixed strings in network messages (paths, names, map
// names, URLs). Pure, unit-tested (tests/coop_tests.cpp WireStrTests).
// A string that does not fit is never sent cut (a cut path or name matches nothing on the other side): Put gives
// false and leaves the field empty, and the sender skips the message or the field (and logs it). Readers take a
// fixed field only with its NUL inside the field, and a length-prefixed string only within the payload, its cap and
// with no NUL inside: anything else is refused, never cut or read past.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace wire {
// Copies s[0..n) and a NUL into dst[cap]. False if it does not fit or s holds a NUL (dst becomes "").
inline bool Put(char* dst, size_t cap, const char* s, size_t n) {
    if (!dst || cap == 0) return false;
    if (!s || n + 1 > cap || memchr(s, 0, n)) {
        dst[0] = 0;
        return false;
    }
    memcpy(dst, s, n);
    dst[n] = 0;
    return true;
}
inline bool Put(char* dst, size_t cap, const std::string& s) { return Put(dst, cap, s.data(), s.size()); }
inline bool Put(char* dst, size_t cap, const char* s) { return Put(dst, cap, s, s ? strlen(s) : 0); }
template <size_t N>
bool Put(char (&dst)[N], const std::string& s) { return Put(dst, N, s); }
template <size_t N>
bool Put(char (&dst)[N], const char* s) { return Put(dst, N, s); }

// A received fixed field: true if its NUL is inside it.
inline bool Terminated(const char* f, size_t cap) { return f && cap && memchr(f, 0, cap) != nullptr; }
template <size_t N>
bool Terminated(const char (&f)[N]) { return Terminated(f, N); }
// All the given fields of a received message are terminated.
template <size_t N>
bool AllTerminated(const char (&f)[N]) { return Terminated(f); }
template <size_t N, typename... Rest>
bool AllTerminated(const char (&f)[N], const Rest&... rest) { return Terminated(f) && AllTerminated(rest...); }
// The string in a received fixed field ("" and false if it is not terminated).
template <size_t N>
bool Get(const char (&f)[N], std::string& out) {
    const void* z = memchr(f, 0, N);
    if (!z) {
        out.clear();
        return false;
    }
    out.assign(f, static_cast<const char*>(z) - f);
    return true;
}

// Reads the NUL-terminated string at p[0..len) of at most maxLen chars. False (out "") if there is no NUL within
// min(len, maxLen + 1) bytes.
inline bool Get(const uint8_t* p, size_t len, size_t maxLen, std::string& out) {
    out.clear();
    if (!p || len == 0) return false;
    const size_t lim = len < maxLen + 1 ? len : maxLen + 1;
    const void* z = memchr(p, 0, lim);
    if (!z) return false;
    out.assign(reinterpret_cast<const char*>(p), static_cast<const uint8_t*>(z) - p);
    return true;
}

// Length-prefixed strings ([u8 len][bytes], no NUL): s fits a field of at most maxLen bytes.
inline bool Fits(const std::string& s, size_t maxLen) { return s.size() <= maxLen && s.size() <= 255 && !memchr(s.data(), 0, s.size()); }
// A received length-prefixed string body p[0..n): within maxLen and no NUL inside.
inline bool BodyOk(const uint8_t* p, size_t n, size_t maxLen) { return n <= maxLen && (n == 0 || (p && !memchr(p, 0, n))); }
}  // namespace wire
