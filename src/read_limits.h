#pragma once
#include <cstdint>
#include <cstring>

namespace read_limits {

// Messages in one received blob on a host, and requests in one request message: an unmodified client sends a few.
constexpr uint32_t kMaxMessages = 4096, kMaxRequests = 4096;

inline uint32_t u32_at(const uint8_t* p)
{
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

// A vehicle's fire list (one 0x28-byte record allocated per declared entry, whether or not any data follows): each
// entry reads at least 12 bytes (its voxel), so the count fits the bytes left; and at most kMaxFires.
constexpr uint32_t kFireEntryBytes = 12, kMaxFires = 1000000;
inline bool fire_count_ok(const uint8_t* cursor, uint32_t left)
{
    if (left < 4 || !cursor) return true;
    const uint32_t n = u32_at(cursor);
    return n <= kMaxFires && uint64_t(n) * kFireEntryBytes <= uint64_t(left - 4);
}

// A list's declared count.
inline bool count_ok(const uint8_t* cursor, uint32_t left, uint32_t max)
{
    if (left < 4 || !cursor) return true;
    return u32_at(cursor) <= max;
}

// A file a server sends with its mods (path relative to its mods_temp folder) that players don't take:
// - shaders (.glslv / .glslf / .glslh): a server's mods override the game's own assets for the session, so its shaders
//   would be compiled by the player's graphics driver (arbitrary code for the driver's compiler);
// - a reserved Windows device name as the file name (CON, PRN, AUX, NUL, COM1-9, LPT1-9, also with superscript 1-3 and
//   with any extension): the file is opened as the device, not written to the folder.
inline bool server_file_refused(const char* p, uint32_t n)
{
    if (!p) return true;
    auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; };
    // extension: from the last '.'
    uint32_t dot = n;
    for (uint32_t i = n; i-- > 0;)
        if (p[i] == '.') {
            dot = i;
            break;
        }
    if (dot < n) {
        char ext[8] = {};
        const uint32_t len = n - dot;
        if (len < sizeof ext) {
            for (uint32_t i = 0; i < len; ++i) ext[i] = lower(p[dot + i]);
            if (!strcmp(ext, ".glslv") || !strcmp(ext, ".glslf") || !strcmp(ext, ".glslh")) return true;
        }
    }
    // file name: after the last separator, up to its first '.'
    uint32_t start = 0;
    for (uint32_t i = 0; i < n; ++i)
        if (p[i] == '/' || p[i] == '\\') start = i + 1;
    uint32_t end = start;
    while (end < n && p[end] != '.') ++end;
    char stem[8] = {};
    const uint32_t len = end - start;
    if (len < 3 || len >= sizeof stem) return false;
    for (uint32_t i = 0; i < len; ++i) stem[i] = lower(p[start + i]);
    if (!strcmp(stem, "con") || !strcmp(stem, "prn") || !strcmp(stem, "aux") || !strcmp(stem, "nul") ||
        !strcmp(stem, "conin$") || !strcmp(stem, "conout$"))
        return true;
    if ((!strncmp(stem, "com", 3) || !strncmp(stem, "lpt", 3))) {
        if (len == 4 && stem[3] >= '1' && stem[3] <= '9') return true;
        // superscript one, two, three in UTF-8 (C2 B9, C2 B2, C2 B3)
        if (len == 5 && uint8_t(stem[3]) == 0xc2 &&
            (uint8_t(stem[4]) == 0xb9 || uint8_t(stem[4]) == 0xb2 || uint8_t(stem[4]) == 0xb3))
            return true;
    }
    return false;
}

// How much of a Lua HTTP request path to send: up to the first CR or LF, at most max bytes. Equal to its length when
// the path is fine as it is.
inline size_t http_path_keep(const char* p, size_t max)
{
    size_t n = 0;
    while (n < max && p[n] && p[n] != '\r' && p[n] != '\n') ++n;
    return n;
}

} // namespace read_limits
