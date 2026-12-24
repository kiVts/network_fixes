
#include "game.h"
#include "hooks.h"
#include "log.h"
#include "mod_cache.h"
#include "mod_reads.h"
#include "mod_watch.h"
#include "net_shared.h"
#include "resolve.h"
#include "sdk.h"

#include "libdeflate.h"

#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "bcrypt.lib")

using namespace mod_cache;

namespace {

// --- game ------------------------------------------------------------------------------------------------------
constexpr uintptr_t kHostSend = 0x14023e9c0;      // host: per tick, every player's queued messages -> network (tick_bytes.cpp)
constexpr uintptr_t kModFileSerializer = 0x14023a5d0;
constexpr uintptr_t kCompress = 0x14017da20; // miniz compress(dst, u32* dst_len in/out, src, src_len), into the caller's buffer
constexpr uintptr_t kReadFile = 0x1401ed8a0; // (file system, path string, byte buffer, 1) -> the whole file read
constexpr uintptr_t kAlignedMalloc = 0x1409b2d6c, kAlignedFree = 0x1409b2d50;
constexpr uintptr_t kJoins = 0x14084d610;    // host: connection messages (case 0xf reads and compresses every mod file)
constexpr uintptr_t kVehicleData = 0x140784820;
constexpr uintptr_t kModRoots = 0x140182aa0; // the mod folders in use: a ring {u64 data, u32 capacity, first, count} of strings
                                             // {char*, u32 length, u32 capacity}; case 0xf's folder "<i>" is its i-th
constexpr size_t kPlayers = 0x190, kPlayerLocal = 0xa0, kRingEvents = 0xf0, kPlayerSteamId = 0x140; // game_field keys
constexpr size_t kMsgType = 0x8, kMsgData = 0x30, kMsgDataSize = 0x38;
constexpr uint32_t kTypeModFile = 0x10, kTypeComplete = 0x11;
// SteamNetworkingMessage_t / identity
constexpr size_t kSmData = 0x0, kSmSize = 0x8, kSmIdentity = 0x10, kSmRelease = 0xb8, kIdentitySize = 136;
constexpr int kSendReliable = 8;

struct Stream {
    const void* buffer;
    uint8_t* cursor;
    uint32_t left;
    uint8_t mode, pad[3]; // 1 = write
};
using Serializer_t = void(__fastcall*)(void* message, void* stream);
using HostSend_t = void(__fastcall*)(void* session);

bool g_on = false;        // [net] mod_cache
bool g_scan_only = false; // the cache is off, but the host still tells steamnet who is in its mod download
bool g_workshop = true;   // [net] mod_workshop: the server's Workshop mods from Steam
bool g_lanes_wanted = true; // [net] mod_lanes: missing mod files over extra connections
Receive_t g_recv = nullptr;
Send_t g_send = nullptr;
size_t g_players_off = 0, g_local_off = 0, g_ring_off = 0, g_steam_off = 0;
uintptr_t g_mod_vtable = 0;
HostSend_t g_orig_host_send = nullptr;
Serializer_t g_orig_ser = nullptr;
std::atomic<bool> g_host_ready{false}, g_client_ready{false};

template <class T> T at(const void* p, size_t off) { return *reinterpret_cast<const T*>(static_cast<const uint8_t*>(p) + off); }

uint64_t steam_of(const void* identity)
{
    int32_t type = 0;
    uint64_t id = 0;
    memcpy(&type, identity, 4);
    memcpy(&id, static_cast<const uint8_t*>(identity) + 8, 8);
    return type == 16 ? id : 0;
}

// --- hashing (SHA-256, first 16 bytes) ---------------------------------------------------------------------------
BCRYPT_ALG_HANDLE g_sha = nullptr;

bool hash_of(const void* data, size_t n, Hash& out)
{
    uint8_t full[32];
    if (!g_sha || BCryptHash(g_sha, nullptr, 0, static_cast<PUCHAR>(const_cast<void*>(data)), ULONG(n), full, 32) != 0) return false;
    memcpy(out.data(), full, kHashSize);
    return true;
}

// A mod file's identity is its content: the hash of the file itself, not of its compressed form (the host's compressor
// is the game's miniz or Physics Fixes' libdeflate at the host's level; a client can't make the same bytes). data: the
// game's {u32 raw size, zlib}.
bool raw_hash(const uint8_t* data, uint32_t size, Hash& h, uint32_t& raw_n)
{
    if (!data || size < 4) return false;
    memcpy(&raw_n, data, 4);
    if (raw_n == 0 || raw_n > kMaxFile) return false;
    thread_local libdeflate_decompressor* d = libdeflate_alloc_decompressor();
    thread_local std::vector<uint8_t> out;
    out.resize(raw_n);
    size_t got = 0;
    if (!d || libdeflate_zlib_decompress(d, data + 4, size - 4, out.data(), raw_n, &got) != LIBDEFLATE_SUCCESS || got != raw_n)
        return false;
    return hash_of(out.data(), raw_n, h);
}

// A file in the game's form {u32 raw size, zlib} (libdeflate level 6: any zlib stream reads back the same file).
bool pack(const uint8_t* raw, uint32_t n, std::vector<uint8_t>& out)
{
    thread_local libdeflate_compressor* c = libdeflate_alloc_compressor(6);
    if (!c) return false;
    out.resize(4 + libdeflate_zlib_compress_bound(c, n));
    const size_t k = libdeflate_zlib_compress(c, raw, n, out.data() + 4, out.size() - 4);
    if (!k) return false;
    memcpy(out.data(), &n, 4);
    out.resize(4 + k);
    return true;
}

// --- host ------------------------------------------------------------------------------------------------------------
Key g_key{};
struct HostPeer {
    uint64_t steam = 0;
    std::vector<Hash> hashes; // sorted
    ULONGLONG at = 0;
};
std::mutex g_host_mu;
std::vector<HostPeer> g_host_peers;
std::map<uint64_t, ULONGLONG> g_hello_from; // steam id -> last hello (g_host_mu)
std::atomic<int> g_host_n{0};
constexpr ULONGLONG kManifestMs = 10 * 60 * 1000;
// Update thread only: what each player's mod download had queued so far (logged at its downloads_complete).
struct HostJoin {
    uint64_t steam = 0;
    uint32_t files = 0, left_out = 0;
    uint64_t bytes = 0, left_out_bytes = 0;
    double hash_ms = 0;
};
std::vector<HostJoin> g_host_joins;

void load_key()
{
    const std::wstring ini = std::wstring(mod_dir()) + L"\\status.ini";
    wchar_t text[64] = {};
    GetPrivateProfileStringW(L"mod_cache", L"server_key", L"", text, 64, ini.c_str());
    std::string s;
    for (const wchar_t* p = text; *p; ++p) s += char(*p);
    if (unhex(s, g_key.data(), g_key.size())) return;
    if (BCryptGenRandom(nullptr, g_key.data(), ULONG(g_key.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        LARGE_INTEGER c;
        QueryPerformanceCounter(&c);
        for (size_t i = 0; i < g_key.size(); i++) g_key[i] = uint8_t((c.QuadPart >> (i % 8 * 8)) ^ (GetCurrentProcessId() >> (i % 4)) ^ (i * 151));
    }
    const std::string h = hex(g_key.data(), g_key.size());
    WritePrivateProfileStringW(L"mod_cache", L"server_key", std::wstring(h.begin(), h.end()).c_str(), ini.c_str());
}

// Host: the Workshop item ids among the mod folders in use (SEH: the ring is the game's).
int mod_roots(char (*out)[512], int max)
{
    __try {
        using Roots_t = const uint8_t*(__fastcall*)();
        const uintptr_t fn = game_live_if_mapped(kModRoots);
        const uint8_t* ring = fn ? reinterpret_cast<Roots_t>(fn)() : nullptr;
        if (!ring) return 0;
        const uint8_t* data = at<const uint8_t*>(ring, 0);
        const uint32_t cap = at<uint32_t>(ring, 8), first = at<uint32_t>(ring, 0xc), n = at<uint32_t>(ring, 0x10);
        if (!data || !cap || n > 4096) return 0;
        int k = 0;
        for (uint32_t i = 0; i < n && k < max; i++) {
            const uint8_t* e = data + size_t((first + i) % cap) * 0x10;
            const char* str = at<const char*>(e, 0);
            const uint32_t len = at<uint32_t>(e, 8);
            out[k][0] = 0;
            if (str && len < 511) memcpy(out[k], str, len), out[k][len] = 0;
            k++;
        }
        return k;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

std::vector<uint64_t> workshop_items()
{
    static char roots[256][512];
    const int n = mod_roots(roots, 256);
    std::vector<uint64_t> ids;
    for (int i = 0; i < n; i++)
        if (const uint64_t id = workshop_id(roots[i])) ids.push_back(id);
    return ids;
}

void host_on_manifest(const void* identity, const uint8_t* data, size_t size)
{
    Key key{};
    std::vector<Hash> hashes;
    const uint64_t steam = steam_of(identity);
    if (!steam || !read_manifest(data, size, key, hashes) || key != g_key) return;
    std::sort(hashes.begin(), hashes.end());
    std::lock_guard lock(g_host_mu);
    const ULONGLONG now = GetTickCount64();
    std::erase_if(g_host_peers, [&](const HostPeer& p) { return p.steam == steam || now - p.at > kManifestMs; });
    g_host_peers.push_back({steam, std::move(hashes), now});
    g_host_n.store(int(g_host_peers.size()), std::memory_order_release);
    swlog("mod cache: player %llu keeps %zu of this server's mod files", static_cast<unsigned long long>(steam),
          g_host_peers.back().hashes.size());
}

struct Found {
    uint8_t* msg;
    uint32_t type;
};

// The ring's messages of the two download types (SEH: a ring read while the game reshapes it must not take the host down).
int scan_ring(const uint8_t* ring, Found* out, int max)
{
    __try {
        uint8_t* const* data = *reinterpret_cast<uint8_t* const* const*>(ring);
        const uint32_t cap = at<uint32_t>(ring, 8), first = at<uint32_t>(ring, 0xc), n = at<uint32_t>(ring, 0x10);
        if (!n || !data || !cap || n > 1000000) return 0;
        int k = 0;
        for (uint32_t i = 0; i < n && k < max; i++) {
            uint8_t* m = data[(first + i) % cap];
            if (!m) continue;
            const uint32_t type = at<uint32_t>(m, kMsgType);
            if (type == kTypeModFile && at<uintptr_t>(m, 0) == g_mod_vtable) out[k++] = {m, type};
            else if (type == kTypeComplete) out[k++] = {m, type};
        }
        return k;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

int players_of(const uint8_t* session, const uint8_t** out, int max)
{
    __try {
        const uint8_t* const* data = *reinterpret_cast<const uint8_t* const* const*>(session + g_players_off);
        const uint32_t cap = at<uint32_t>(session, g_players_off + 8), first = at<uint32_t>(session, g_players_off + 0xc),
                       n = at<uint32_t>(session, g_players_off + 0x10);
        if (!data || !cap || n > 256) return 0;
        int k = 0;
        for (uint32_t i = 0; i < n && k < max; i++) {
            const uint8_t* p = data[(first + i) % cap];
            if (p && !p[g_local_off]) out[k++] = p;
        }
        return k;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// The host's index of its mod files (build_index, below): by content and by path.
std::mutex g_idx_mu;
std::map<std::wstring, std::pair<Hash, uint32_t>> g_idx_by_path; // normalised path -> (hash, raw size)

std::wstring norm_path(const std::wstring& in)
{
    std::wstring out;
    out.reserve(in.size());
    for (wchar_t c : in) {
        if (c == L'/') c = L'\\';
        if (c >= L'A' && c <= L'Z') c = wchar_t(c - L'A' + L'a');
        if (c == L'\\' && !out.empty() && out.back() == L'\\') continue;
        out += c;
    }
    return out;
}

// host_scan: the mod folders in use, read once per scan (the folder string of a mod file message is its index here).
char g_scan_roots[256][512];
int g_scan_nroots = -1;

std::wstring widen(const char* s, size_t n)
{
    const int wn = MultiByteToWideChar(CP_UTF8, 0, s, int(n), nullptr, 0);
    std::wstring w(size_t(std::max(0, wn)), L'\0');
    if (wn > 0) MultiByteToWideChar(CP_UTF8, 0, s, int(n), w.data(), wn);
    return w;
}

// The message's folder index and relative path, copied out (SEH: the message is the game's).
bool message_strings(const uint8_t* m, int& idx, char* rel_out, uint32_t& rlen)
{
    __try {
        const char* folder = at<const char*>(m, 0x10);
        const uint32_t flen = at<uint32_t>(m, 0x18);
        const char* rel = at<const char*>(m, 0x20);
        rlen = at<uint32_t>(m, 0x28);
        if (!folder || !rel || flen == 0 || flen > 4 || rlen == 0 || rlen > 400) return false;
        idx = 0;
        for (uint32_t i = 0; i < flen; i++) {
            if (folder[i] < '0' || folder[i] > '9') return false;
            idx = idx * 10 + (folder[i] - '0');
        }
        memcpy(rel_out, rel, rlen);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool message_path(const uint8_t* m, std::wstring& out)
{
    int idx = 0;
    uint32_t rlen = 0;
    char rel[512];
    if (!message_strings(m, idx, rel, rlen)) return false;
    if (g_scan_nroots < 0) g_scan_nroots = mod_roots(g_scan_roots, 256);
    if (idx >= g_scan_nroots) return false;
    std::string full = std::string(g_scan_roots[idx]) + "/" + std::string(rel, rlen);
    out = norm_path(widen(full.data(), full.size()));
    return true;
}

void install_memo(); // below: at the first hello or the first mod download seen

HostJoin& host_join(uint64_t steam)
{
    for (HostJoin& j : g_host_joins)
        if (j.steam == steam) return j;
    g_host_joins.push_back({steam});
    return g_host_joins.back();
}

constexpr ULONGLONG kListWaitMs = 3000;
struct Held {
    uint8_t* ring;
    uint32_t first, count;
};
std::vector<Held> g_held_rings;          // this tick's, restored after the game's send
struct ListWait {
    ULONGLONG since = 0;
    bool released = false; // waited kListWaitMs in vain: its files go as they are
};
std::map<uint64_t, ListWait> g_list_wait; // steam id -> its hold

bool waiting_for_list(uint64_t steam)
{
    ULONGLONG hello = 0, list = 0;
    {
        std::lock_guard lock(g_host_mu);
        if (auto it = g_hello_from.find(steam); it != g_hello_from.end()) hello = it->second;
        for (const HostPeer& p : g_host_peers)
            if (p.steam == steam) list = std::max(list, p.at);
    }
    const ULONGLONG now = GetTickCount64();
    if (!hello || now - hello > 120000 || list >= hello) {
        if (auto it = g_list_wait.find(steam); it != g_list_wait.end()) {
            if (!it->second.released)
                swlog("mod cache: player %llu's mod files held %llu ms for its list of kept files (%s)",
                      static_cast<unsigned long long>(steam), static_cast<unsigned long long>(now - it->second.since),
                      hello && list >= hello ? "it came" : "no hello");
            g_list_wait.erase(it);
        }
        return false;
    }
    ListWait& w = g_list_wait[steam];
    if (!w.since) w.since = now;
    if (w.released) return false;
    if (now - w.since <= kListWaitMs) return true;
    w.released = true;
    swlog("mod cache: player %llu's list of kept files didn't come within %llu ms: its mod files go as they are",
          static_cast<unsigned long long>(steam), static_cast<unsigned long long>(kListWaitMs));
    return false;
}

void host_scan(const uint8_t* session)
{
    g_scan_nroots = -1;
    g_held_rings.clear();
    const uint8_t* players[256];
    const int np = players_of(session, players, 256);
    static std::vector<Found> found(4096);
    for (int i = 0; i < np; i++) {
        const int nf = scan_ring(players[i] + g_ring_off, found.data(), int(found.size()));
        if (!nf) continue;
        const uint64_t steam = at<uint64_t>(players[i], g_steam_off);
        bool files = false, complete = false;
        for (int k = 0; k < nf; k++) (found[k].type == kTypeModFile ? files : complete) = true;
        if (files) net_mod_files_queued(steam), install_memo();
        if (files && !g_scan_only && waiting_for_list(steam)) {
            uint8_t* ring = const_cast<uint8_t*>(players[i]) + g_ring_off;
            g_held_rings.push_back({ring, at<uint32_t>(ring, 0xc), at<uint32_t>(ring, 0x10)});
            *reinterpret_cast<uint32_t*>(ring + 0x10) = 0; // the game's send sees nothing for this player this tick
            continue;
        }
        // That player's manifest, if it sent one (copied: the network thread may replace it meanwhile).
        std::vector<Hash> have;
        if (files && !g_scan_only && g_host_n.load(std::memory_order_acquire) > 0) {
            std::lock_guard lock(g_host_mu);
            for (const HostPeer& p : g_host_peers)
                if (p.steam == steam && GetTickCount64() - p.at < kManifestMs) have = p.hashes;
        }
        HostJoin& j = host_join(steam);
        LARGE_INTEGER f, t0, t1;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t0);
        for (int k = 0; k < nf; k++) {
            uint8_t* m = found[k].msg;
            if (found[k].type != kTypeModFile) continue;
            uint8_t* data = at<uint8_t*>(m, kMsgData);
            const uint32_t size = at<uint32_t>(m, kMsgDataSize);
            j.files++, j.bytes += size;
            if (have.empty() || !data || size < kMinReplaced || size > kMaxFile) continue;
            Hash h;
            uint32_t raw_n = 0;
            bool by_path = false;
            if (size >= 4) {
                memcpy(&raw_n, data, 4);
                std::wstring key;
                if (message_path(m, key)) {
                    std::lock_guard lock(g_idx_mu);
                    if (auto it = g_idx_by_path.find(key); it != g_idx_by_path.end() && it->second.second == raw_n) h = it->second.first, by_path = true;
                }
            }
            if (!by_path && !raw_hash(data, size, h, raw_n)) continue;
            if (raw_n < kMinReplaced || !std::binary_search(have.begin(), have.end(), h)) continue;
            const Marker mk = make_marker(h, raw_n);
            memcpy(data, &mk, sizeof mk); // the game's buffer, at least kMinReplaced bytes
            *reinterpret_cast<uint32_t*>(m + kMsgDataSize) = uint32_t(sizeof mk);
            j.left_out++, j.left_out_bytes += size;
        }
        QueryPerformanceCounter(&t1);
        if (!have.empty()) j.hash_ms += double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(f.QuadPart);
        if (complete) {
            swlog("mod cache: player %llu's mod download queued: %u files, %.1f MB; %u files (%.1f MB) left out, the player has "
                  "them (hashing %.1f ms)",
                  static_cast<unsigned long long>(steam), j.files, j.bytes / 1048576.0, j.left_out, j.left_out_bytes / 1048576.0,
                  j.hash_ms);
            std::erase_if(g_host_joins, [&](const HostJoin& x) { return x.steam == steam; });
        }
    }
}

void __fastcall host_send_detour(void* session)
{
    if (session && g_host_ready.load(std::memory_order_relaxed)) host_scan(static_cast<const uint8_t*>(session));
    g_orig_host_send(session);
    for (const Held& h : g_held_rings) { // back as they were: the messages go with a later tick
        *reinterpret_cast<uint32_t*>(h.ring + 0xc) = h.first;
        *reinterpret_cast<uint32_t*>(h.ring + 0x10) = h.count;
    }
    g_held_rings.clear();
}

// --- host: the compressor's output, remembered (the game recompresses every mod file for every join) --------------------
// Only inside the connection handler (case 0xf: the mod files) and for inputs of 4 KB or more; keyed by the input's hash and
// size. compress() is a pure function of its input: a hit writes what the game's own compressor wrote for the same bytes.
using Compress_t = int(__fastcall*)(uint8_t* dst, uint32_t* dst_len, const uint8_t* src, uint32_t src_len);
using U = uint64_t;
using Joins_t = void(__fastcall*)(U, U, U, U, U, U, U, U);
Compress_t g_orig_compress = nullptr;
Joins_t g_orig_joins = nullptr;
thread_local int t_in_joins = 0;
struct Memo {
    std::vector<uint8_t> out;
    int ret = 0;
    uint32_t in_size = 0;
    std::list<Hash>::iterator lru;
    bool ahead = false; // made by the prewarm worker (below), not by the game's own call
};
// Prewarmed entries the game's own call still runs for and is compared with ([net] mod_compress_prewarm_check: that many
// of them, every 4th hit): the game's bytes go out, a difference drops every prewarmed entry and the prewarm.
std::atomic<int> g_ahead_checks{32};
std::atomic<uint32_t> g_ahead_hits{0}, g_ahead_checked{0}, g_ahead_bad{0};
bool g_ahead_off = false; // under g_memo_mu
std::mutex g_memo_mu;
std::map<Hash, Memo> g_memo;
std::list<Hash> g_memo_lru; // front: most recent
uint64_t g_memo_bytes = 0, g_memo_cap = 256ull << 20;
// this connection-handler call (update thread)
uint32_t t_hits = 0, t_misses = 0;
uint64_t t_hit_bytes = 0;
double t_compress_ms = 0;

// --- host: the mod files kept in memory (mod_reads.h; [net] mod_read_cache, 1 on, 0 off) -------------------------------
// The game's read inside a player's mod download is answered from here while the file on disk is the one kept. The first
// mod_read_check (16) answers, then one in 256, read the file as well and are compared; a difference switches this off.
struct GameBytes { // the game's byte buffer and its string: pointer, length
    uint8_t* ptr;
    uint32_t size, cap;
};
using ReadFile_t = bool(__fastcall*)(void* files, const GameBytes* path, GameBytes* out, char flag);
using AlignedMalloc_t = void*(__cdecl*)(size_t, size_t);
using AlignedFree_t = void(__cdecl*)(void*);
ReadFile_t g_orig_read = nullptr;
AlignedMalloc_t g_game_alloc = nullptr;
AlignedFree_t g_game_free = nullptr;
std::atomic<bool> g_reads_on{false};
int g_read_checks = 16;
mod_reads::Store g_reads{128ull << 20}; // [net] mod_read_cache_mb
// this mod download (update thread)
uint32_t t_served = 0, t_read = 0;
uint64_t t_served_bytes = 0, t_uses = 0;
double t_read_ms = 0;
mod_reads::HandedOut t_handed; // the file answered last: its hash is known to the memo below

// The folders themselves (mod_watch.h; [net] mod_folder_watch, 1 on, 0 off): the game's listing of them and each file's size and time are
// answered from memory too while Windows reports no change. Only inside a player's mod download, on its thread.
mod_watch::Folders g_watch;
std::atomic<bool> g_watch_on{false}, g_watch_running{false};
std::atomic<ULONGLONG> g_watch_used{0}; // the last mod download
thread_local mod_watch::Find t_find;
uint32_t t_listed = 0, t_asked = 0; // this mod download: folders from memory, files whose state the disk was asked for
using FindFirst_t = HANDLE(WINAPI*)(LPCWSTR, WIN32_FIND_DATAW*);
using FindNext_t = BOOL(WINAPI*)(HANDLE, WIN32_FIND_DATAW*);
using FindClose_t = BOOL(WINAPI*)(HANDLE);
FindFirst_t g_orig_find_first = nullptr;
FindNext_t g_orig_find_next = nullptr;
FindClose_t g_orig_find_close = nullptr;

HANDLE WINAPI find_first_detour(LPCWSTR pattern, WIN32_FIND_DATAW* out)
{
    if (t_in_joins > 0 && pattern && out && g_watch_on.load(std::memory_order_relaxed) && g_reads_on.load(std::memory_order_relaxed)) {
        std::wstring key = mod_reads::key_of(pattern);
        if (key.size() > 2 && key.compare(key.size() - 2, 2, L"/*") == 0) {
            key.resize(key.size() - 2);
            if (auto list = g_watch.folder(key)) {
                const HANDLE h = t_find.open(std::move(list), out);
                if (h != INVALID_HANDLE_VALUE) {
                    t_listed++;
                    return h;
                }
            }
        }
    }
    return g_orig_find_first(pattern, out);
}
BOOL WINAPI find_next_detour(HANDLE h, WIN32_FIND_DATAW* out)
{
    return t_find.count() && t_find.ours(h) ? t_find.next(h, out) : g_orig_find_next(h, out);
}
BOOL WINAPI find_close_detour(HANDLE h)
{
    if (!t_find.count() || !t_find.ours(h)) return g_orig_find_close(h);
    t_find.close(h);
    return TRUE;
}

void watch_worker()
{
    size_t held = SIZE_MAX;
    uint64_t changes = 0;
    for (uint32_t n = 0;; n++) {
        // A player's own game may host now and play alone for the rest of the day: nothing is held then.
        if (!dedicated_server() && GetTickCount64() - g_watch_used.load() > 600000) g_watch.want({});
        const size_t now = g_watch.round(n % 600 == 599);
        if (now != held || g_watch.changes() != changes)
            swlog("mod cache: %zu mod folders are answered from memory while nothing changes in them (%llu changes seen)", now,
                  static_cast<unsigned long long>(g_watch.changes()));
        held = now, changes = g_watch.changes();
        Sleep(1000);
    }
}

int mod_roots(char (*out)[512], int max);
// The folders in use. After a mod download, and once a dedicated server knows them.
void watch_roots()
{
    if (!g_watch_on.load()) return;
    static std::mutex mu;
    static char roots[256][512];
    std::lock_guard l(mu);
    const int n = mod_roots(roots, 256);
    std::vector<std::wstring> all;
    std::wstring w;
    for (int i = 0; i < n; i++)
        if (mod_reads::widen(roots[i], w)) all.push_back(w);
    g_watch_used.store(GetTickCount64());
    g_watch.want(std::move(all));
    if (!g_watch_running.exchange(true)) std::thread(watch_worker).detach();
}
// A file's size and time as they are now. watched: from memory.
bool stamp_now(const std::wstring& name, const std::wstring& key, mod_reads::Stamp& now, bool& watched)
{
    watched = g_watch_on.load(std::memory_order_relaxed) && g_watch.file(key, now);
    if (watched) return true;
    t_asked++;
    return mod_reads::stamp_of(name.c_str(), now);
}

void reads_off(const char* what)
{
    g_reads_on.store(false);
    g_reads.clear();
    t_handed.forget();
    swlog("mod cache: %s; mod files are read from disk for every join again", what);
}

bool __fastcall read_file_detour(void* files, const GameBytes* path, GameBytes* out, char flag)
{
    if (t_in_joins <= 0) return g_orig_read(files, path, out, flag); // any thread, any other read
    t_handed.forget(); // before every way out of here
    std::wstring name;
    std::wstring key;
    mod_reads::Stamp now;
    bool watched = false;
    if (!flag || !g_reads_on.load(std::memory_order_relaxed) || !path || !path->ptr || !out ||
        !mod_reads::widen(reinterpret_cast<const char*>(path->ptr), name) || (key = mod_reads::key_of(name.c_str())).empty() ||
        !stamp_now(name, key, now, watched) || !now.size || now.size > kMaxFile)
        return g_orig_read(files, path, out, flag);
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    if (const auto kept = g_reads.find(key, now)) {
        const uint64_t use = t_uses++;
        if (use < uint64_t(g_read_checks) || (!watched && use % 256 == 0)) {
            const bool ok = g_orig_read(files, path, out, flag);
            if (!ok || out->size != kept->bytes.size() || memcmp(out->ptr, kept->bytes.data(), kept->bytes.size()) != 0)
                reads_off("a mod file kept in memory differs from the file on disk");
            return ok;
        }
        if (out->size != kept->bytes.size()) { // in the game's own order: free, allocate
            if (out->ptr) g_game_free(out->ptr);
            out->size = 0;
            out->ptr = static_cast<uint8_t*>(g_game_alloc(kept->bytes.size(), 16));
            if (!out->ptr) return g_orig_read(files, path, out, flag);
            out->size = uint32_t(kept->bytes.size());
        }
        memcpy(out->ptr, kept->bytes.data(), kept->bytes.size());
        t_served++, t_served_bytes += now.size;
        t_handed.gave(out->ptr, out->size, kept->hash);
        return true;
    }
    QueryPerformanceCounter(&t0);
    const bool ok = g_orig_read(files, path, out, flag);
    QueryPerformanceCounter(&t1);
    t_read++, t_read_ms += double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(f.QuadPart);
    mod_reads::Stamp after;
    mod_reads::File file;
    if (ok && out->ptr && out->size == now.size && mod_reads::stamp_of(name.c_str(), after) && after == now &&
        hash_of(out->ptr, out->size, file.hash)) {
        file.stamp = now;
        file.bytes.assign(out->ptr, out->ptr + out->size);
        g_reads.put(key, std::move(file));
    }
    return ok;
}

// The hash of what the game is about to compress: kept with the file if this is the buffer answered last (one in 64 is
// taken anyway and compared), else computed.
bool hash_for_memo(const uint8_t* src, uint32_t n, Hash& h)
{
    Hash known;
    if (!t_handed.take(src, n, known)) return hash_of(src, n, h);
    static uint32_t s_uses = 0;
    if (s_uses++ % 64 == 0) {
        if (!hash_of(src, n, h)) return false;
        if (h != known) reads_off("a mod file kept in memory changed on its way to the game's packing");
        return true;
    }
    h = known;
    return true;
}

int __fastcall compress_detour(uint8_t* dst, uint32_t* dst_len, const uint8_t* src, uint32_t n)
{
    if (t_in_joins <= 0 || !dst || !dst_len || !src || n < 4096) return g_orig_compress(dst, dst_len, src, n);
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    Hash h;
    const bool keyed = hash_for_memo(src, n, h);
    if (keyed) {
        std::lock_guard lock(g_memo_mu);
        auto it = g_memo.find(h);
        if (it != g_memo.end() && it->second.ahead && it->second.in_size == n && g_ahead_checks.load(std::memory_order_relaxed) > 0 &&
            g_ahead_hits.fetch_add(1, std::memory_order_relaxed) % 4 == 0) {
            // a prewarmed entry: the game's own call this time, compared with it
            g_ahead_checks.fetch_sub(1, std::memory_order_relaxed);
            const uint32_t cap = *dst_len;
            const int ret = g_orig_compress(dst, dst_len, src, n);
            g_ahead_checked.fetch_add(1, std::memory_order_relaxed);
            const Memo& m = it->second;
            const uint32_t ahead_size = uint32_t(m.out.size());
            if (ret != m.ret || *dst_len != m.out.size() || *dst_len > cap || memcmp(dst, m.out.data(), m.out.size()) != 0) {
                g_ahead_bad.fetch_add(1, std::memory_order_relaxed);
                g_ahead_off = true;
                for (auto e = g_memo.begin(); e != g_memo.end();) {
                    if (e->second.ahead) {
                        g_memo_bytes -= e->second.out.size();
                        g_memo_lru.erase(e->second.lru);
                        e = g_memo.erase(e);
                    } else
                        ++e;
                }
                swlog("mod cache: a mod file compressed ahead differs from the game's own compression (%u bytes, game %u); the "
                      "files compressed ahead are dropped and the prewarm is off", ahead_size, *dst_len);
            } else
                it->second.ahead = false; // checked: a plain entry now (the next checks go to other files)
            t_misses++;
            QueryPerformanceCounter(&t1);
            t_compress_ms += double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(f.QuadPart);
            return ret;
        }
        if (it != g_memo.end() && it->second.in_size == n && it->second.out.size() <= *dst_len) {
            memcpy(dst, it->second.out.data(), it->second.out.size());
            *dst_len = uint32_t(it->second.out.size());
            g_memo_lru.splice(g_memo_lru.begin(), g_memo_lru, it->second.lru);
            t_hits++, t_hit_bytes += n;
            QueryPerformanceCounter(&t1);
            t_compress_ms += double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(f.QuadPart);
            return it->second.ret;
        }
    }
    const uint32_t cap = *dst_len;
    const int ret = g_orig_compress(dst, dst_len, src, n);
    t_misses++;
    if (keyed && *dst_len <= cap && *dst_len > 0) {
        std::lock_guard lock(g_memo_mu);
        if (!g_memo.count(h) && *dst_len < g_memo_cap / 4) {
            g_memo_lru.push_front(h);
            Memo& m = g_memo[h];
            m.out.assign(dst, dst + *dst_len);
            m.ret = ret;
            m.in_size = n;
            m.lru = g_memo_lru.begin();
            g_memo_bytes += m.out.size();
            while (g_memo_bytes > g_memo_cap && !g_memo_lru.empty()) {
                auto old = g_memo.find(g_memo_lru.back());
                g_memo_bytes -= old->second.out.size();
                g_memo.erase(old);
                g_memo_lru.pop_back();
            }
        }
    }
    QueryPerformanceCounter(&t1);
    t_compress_ms += double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(f.QuadPart);
    return ret;
}

void vehicle_data_memo_log(); // below
using VehicleData_t = void(__fastcall*)(U, U, U, U, U, U, U, U);
VehicleData_t g_orig_vehicle_data = nullptr;
int g_vdm_mode = 0;
uint64_t g_vdm_period_ms = 60000;
std::atomic<uint64_t> g_vdm_calls{0}, g_vdm_hits{0}, g_vdm_misses{0}, g_vdm_us{0}, g_vdm_on_us{0}, g_vdm_on_calls{0};
thread_local uint32_t t_hits_before = 0, t_misses_before = 0;
void __fastcall vehicle_data_detour(U a1, U a2, U a3, U a4, U a5, U a6, U a7, U a8)
{
    const bool on = g_vdm_mode == 1 || (g_vdm_mode == 2 && (GetTickCount64() / g_vdm_period_ms) % 2 == 0);
    LARGE_INTEGER t0, t1, f;
    QueryPerformanceCounter(&t0);
    if (on) t_in_joins++, t_hits_before = t_hits, t_misses_before = t_misses;
    g_orig_vehicle_data(a1, a2, a3, a4, a5, a6, a7, a8);
    if (on) {
        t_in_joins--;
        g_vdm_hits.fetch_add(t_hits - t_hits_before, std::memory_order_relaxed);
        g_vdm_misses.fetch_add(t_misses - t_misses_before, std::memory_order_relaxed);
    }
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&f);
    const uint64_t us = uint64_t((t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart);
    g_vdm_calls.fetch_add(1, std::memory_order_relaxed), g_vdm_us.fetch_add(us, std::memory_order_relaxed);
    if (on) g_vdm_on_calls.fetch_add(1, std::memory_order_relaxed), g_vdm_on_us.fetch_add(us, std::memory_order_relaxed);
    static std::atomic<uint64_t> last{0};
    const uint64_t now = GetTickCount64();
    uint64_t was = last.load(std::memory_order_relaxed);
    if (now - was >= 30000 && last.compare_exchange_strong(was, now)) vehicle_data_memo_log();
}

void __fastcall joins_detour(U a1, U a2, U a3, U a4, U a5, U a6, U a7, U a8)
{
    t_in_joins++;
    t_hits = t_misses = 0, t_hit_bytes = 0, t_compress_ms = 0;
    t_served = t_read = 0, t_served_bytes = 0, t_read_ms = 0;
    t_listed = t_asked = 0;
    LARGE_INTEGER t0, t1, f;
    QueryPerformanceCounter(&t0);
    g_orig_joins(a1, a2, a3, a4, a5, a6, a7, a8);
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&f);
    t_in_joins--;
    t_handed.forget();
    if (t_hits + t_misses >= 8) {
        const double held = double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(f.QuadPart);
        if (g_reads_on.load())
            swlog("mod cache: that mod download held the server for %.0f ms: %u files from memory (%.1f MB), %u read from disk in "
                  "%.0f ms; %u folders from memory, the disk asked for %u files", held, t_served, t_served_bytes / 1048576.0, t_read, t_read_ms, t_listed, t_asked);
        else
            swlog("mod cache: that mod download held the server for %.0f ms (every file read from disk)", held);
    }
    if (t_hits + t_misses >= 8) watch_roots();
    if (t_hits + t_misses >= 8)
        swlog("mod cache: the game compressed a player's mod files: %u remembered (%.1f MB), %u compressed, %.0f ms in all%s",
              t_hits, t_hit_bytes / 1048576.0, t_misses, t_compress_ms,
              g_ahead_checked.load() ? (" (compressed-ahead checks: " + std::to_string(g_ahead_checked.load()) + " compared, " +
                                        std::to_string(g_ahead_bad.load()) + " different)").c_str() : "");
}

// --- client ----------------------------------------------------------------------------------------------------------
std::wstring g_root; // <swml>/cache/network_fixes/server_mods
struct Session {
    bool active = false, have_key = false, manifest_sent = false, files_before_key = false, finalized = false;
    uint8_t identity[kIdentitySize] = {};
    ULONGLONG last_call = 0, last_hello = 0, started = 0;
    Key key{};
    std::wstring dir;
    std::set<Hash> present, seen;
    uint32_t hits = 0, downloaded = 0, failed = 0, stored = 0;
    bool manifest_pending = false; // the Workshop prefetch added files: list them again (mc_poll)
    std::vector<uint32_t> lanes;   // lane connections opened with the first hello (Steam's route finding takes ~5 s)
    uint32_t prefetched = 0;
    uint64_t prefetched_bytes = 0;
    double prefetch_s = 0;
    uint64_t hit_bytes = 0, downloaded_bytes = 0;
    double restore_ms = 0;
};
std::mutex g_cmu;
Session g_s;
constexpr uint64_t kPreloadBytes = 512ull << 20;
std::mutex g_pmu;
std::map<Hash, std::vector<uint8_t>> g_preload;
uint64_t g_preload_gen = 0; // a new join drops what an older one read

std::wstring blob_path(const std::wstring& dir, const Hash& h)
{
    const std::string x = hex(h.data(), h.size());
    return dir + L"\\" + std::wstring(x.begin(), x.end()) + L".bin";
}

// Writer thread: keeps received files (temp name, then renamed: a half-written file is never listed).
struct Job {
    std::wstring dir;
    Hash hash;
    std::vector<uint8_t> bytes;
};
std::mutex g_wmu;
std::condition_variable g_wcv;
std::deque<Job> g_jobs;
bool g_writer_started = false;

bool write_file(const std::wstring& path, const uint8_t* p, size_t n)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    const bool ok = WriteFile(f, p, DWORD(n), &w, nullptr) && w == n;
    CloseHandle(f);
    return ok;
}

void writer()
{
    for (;;) {
        Job j;
        {
            std::unique_lock lock(g_wmu);
            g_wcv.wait(lock, [] { return !g_jobs.empty(); });
            j = std::move(g_jobs.front());
            g_jobs.pop_front();
        }
        CreateDirectoryW(j.dir.c_str(), nullptr);
        const std::wstring final_path = blob_path(j.dir, j.hash), tmp = final_path + L".tmp";
        if (!write_file(tmp, j.bytes.data(), j.bytes.size()) || !MoveFileExW(tmp.c_str(), final_path.c_str(), MOVEFILE_REPLACE_EXISTING))
            DeleteFileW(tmp.c_str());
    }
}

void queue_write(const std::wstring& dir, const Hash& h, const uint8_t* p, size_t n)
{
    std::lock_guard lock(g_wmu);
    if (!g_writer_started) {
        std::thread(writer).detach();
        g_writer_started = true;
    }
    g_jobs.push_back({dir, h, std::vector<uint8_t>(p, p + n)});
    g_wcv.notify_one();
}

std::vector<Hash> list_dir(const std::wstring& dir)
{
    std::vector<Hash> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*.bin").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        std::wstring n = fd.cFileName;
        if (n.size() != kHashSize * 2 + 4) continue;
        std::string s;
        for (size_t i = 0; i < kHashSize * 2; i++) s += n[i] < 128 ? char(n[i]) : '?';
        Hash x;
        if (unhex(s, x.data(), x.size())) out.push_back(x);
    } while (FindNextFileW(h, &fd) && out.size() < kMaxManifest);
    FindClose(h);
    return out;
}

bool read_file(const std::wstring& path, std::vector<uint8_t>& out)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    bool ok = GetFileSizeEx(f, &sz) && sz.QuadPart >= 0 && sz.QuadPart <= kMaxFile;
    if (ok) {
        out.resize(size_t(sz.QuadPart));
        DWORD r = 0;
        ok = out.empty() || (ReadFile(f, out.data(), DWORD(out.size()), &r, nullptr) && r == out.size());
    }
    CloseHandle(f);
    return ok;
}

using UgcGet_t = void*(__cdecl*)();
using UgcState_t = uint32_t(__cdecl*)(void*, uint64_t);
using UgcDownload_t = bool(__cdecl*)(void*, uint64_t, bool);
using UgcInstall_t = bool(__cdecl*)(void*, uint64_t, uint64_t*, char*, uint32_t, uint32_t*);
constexpr uint32_t kItemInstalled = 4, kItemNeedsUpdate = 8, kItemDownloading = 16, kItemDownloadPending = 32;
constexpr ULONGLONG kHoldMs = 45000;
std::atomic<bool> g_hold{false};
std::atomic<ULONGLONG> g_hold_since{0};
std::atomic<int> g_held_sends{0};
std::atomic<int> g_ch0_seen{0};

void list_files(const std::wstring& dir, std::vector<std::wstring>& out)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const std::wstring n = fd.cFileName;
        if (n == L"." || n == L"..") continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) list_files(dir + L"\\" + n, out);
        else if (out.size() < 100000) out.push_back(dir + L"\\" + n);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

#pragma pack(push, 8)
struct ConfigValue {
    int32_t id, type;
    union {
        int32_t i32;
        int64_t i64;
        void* ptr;
    };
};
#pragma pack(pop)
static_assert(sizeof(ConfigValue) == 16);
constexpr int kCfgIceEnable = 104, kCfgTypeInt32 = 1;
constexpr int kCfgCallbackStatus = 201, kCfgTypePtr = 5, kCfgSendRateMin = 10, kCfgSendRateMax = 11, kCfgSendBuffer = 9;
constexpr int kStateConnecting = 1, kStateConnected = 3, kStateClosedByPeer = 4, kStateProblem = 5;
constexpr size_t kInfoListen = 144, kInfoState = 176, kInfoEndReason = 180, kInfoEndDebug = 184, kInfoDesc = 312,
                 kCbInfo = 8; // SteamNetConnectionStatusChangedCallback_t / Info_t
struct LaneStatus {
    int state, ping;
    float quality_local, quality_remote, out_packets, out_bytes, in_packets, in_bytes;
    int send_rate, pending_unreliable, pending_reliable, sent_unacked_reliable;
    long long queue_time_usec;
    uint32_t reserved[16];
};
using Listen_t = uint32_t(__cdecl*)(void*, int, int, const ConfigValue*);
using Connect_t = uint32_t(__cdecl*)(void*, const void*, int, int, const ConfigValue*);
using Accept_t = int(__cdecl*)(void*, uint32_t);
using Close_t = bool(__cdecl*)(void*, uint32_t, int, const char*, bool);
using SendConn_t = int(__cdecl*)(void*, uint32_t, const void*, uint32_t, int, int64_t*);
using RecvConn_t = int(__cdecl*)(void*, uint32_t, void**, int);
using Info_t = bool(__cdecl*)(void*, uint32_t, void*);
using Status_t = int(__cdecl*)(void*, uint32_t, LaneStatus*, int, void*);
using RunCb_t = void(__cdecl*)(void*);
struct SocketsApi {
    void* self = nullptr;
    Listen_t listen = nullptr;
    Connect_t connect = nullptr;
    Accept_t accept = nullptr;
    Close_t close = nullptr;
    SendConn_t send = nullptr;
    RecvConn_t recv = nullptr;
    Info_t info = nullptr;
    Status_t status = nullptr;
    RunCb_t run = nullptr;
    bool ok() const { return self && listen && connect && accept && close && send && recv && info && status && run; }
};
SocketsApi sockets_api()
{
    SocketsApi a;
    HMODULE api = GetModuleHandleW(L"steam_api64.dll");
    if (!api) return a;
    a.self = net_sockets();
    a.listen = reinterpret_cast<Listen_t>(GetProcAddress(api, "SteamAPI_ISteamNetworkingSockets_CreateListenSocketP2P"));
    a.connect = reinterpret_cast<Connect_t>(GetProcAddress(api, "SteamAPI_ISteamNetworkingSockets_ConnectP2P"));
    a.accept = reinterpret_cast<Accept_t>(GetProcAddress(api, "SteamAPI_ISteamNetworkingSockets_AcceptConnection"));
    a.close = reinterpret_cast<Close_t>(GetProcAddress(api, "SteamAPI_ISteamNetworkingSockets_CloseConnection"));
    a.send = reinterpret_cast<SendConn_t>(GetProcAddress(api, "SteamAPI_ISteamNetworkingSockets_SendMessageToConnection"));
    a.recv = reinterpret_cast<RecvConn_t>(GetProcAddress(api, "SteamAPI_ISteamNetworkingSockets_ReceiveMessagesOnConnection"));
    a.info = reinterpret_cast<Info_t>(GetProcAddress(api, "SteamAPI_ISteamNetworkingSockets_GetConnectionInfo"));
    a.status = reinterpret_cast<Status_t>(GetProcAddress(api, "SteamAPI_ISteamNetworkingSockets_GetConnectionRealTimeStatus"));
    a.run = reinterpret_cast<RunCb_t>(GetProcAddress(api, "SteamAPI_ISteamNetworkingSockets_RunCallbacks"));
    return a;
}

void release_msg(void* m)
{
    auto fn = at<void(__cdecl*)(void*)>(m, kSmRelease);
    if (fn) fn(m);
}

int g_lane_count = 6;                 // [net] mod_lanes_count
int g_lane_start_kb = 700;            // [net] mod_lane_start_kb: a lane's first send rate
constexpr uint32_t kLaneChunkBytes = 64 * 1024;
std::atomic<uint32_t> g_host_listen{0};

// Host: its mod files by content (worker-built; a file is hashed again only when its size or time changed).
struct HostFile {
    Hash hash;
    uint32_t raw;
    std::wstring path;
};
std::vector<HostFile> g_idx;
ULONGLONG g_idx_at = 0;
bool g_idx_building = false;
std::map<std::wstring, std::pair<uint64_t, Hash>> g_idx_seen; // path -> (size ^ time, hash)

void build_index(std::vector<std::string> roots)
{
    std::vector<HostFile> out;
    std::vector<uint8_t> raw;
    for (const std::string& r : roots) {
        const int wn = MultiByteToWideChar(CP_UTF8, 0, r.c_str(), -1, nullptr, 0);
        if (wn <= 1) continue;
        std::wstring w(size_t(wn), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, r.c_str(), -1, w.data(), wn);
        w.resize(wcslen(w.c_str()));
        for (wchar_t& c : w) if (c == L'/') c = L'\\';
        std::vector<std::wstring> paths;
        list_files(w, paths);
        for (const std::wstring& path : paths) {
            std::string name;
            for (wchar_t c : path.substr(path.find_last_of(L'\\') + 1)) name += c < 128 ? char(c) : '?';
            WIN32_FILE_ATTRIBUTE_DATA a;
            if (!sent_extension(name) || !GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) continue;
            const uint64_t size = (uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
            if (size < kMinReplaced || size > kMaxFile) continue;
            const uint64_t stamp = size ^ ((uint64_t(a.ftLastWriteTime.dwHighDateTime) << 32) | a.ftLastWriteTime.dwLowDateTime);
            Hash h{};
            bool known = false;
            {
                std::lock_guard lock(g_idx_mu);
                if (auto it = g_idx_seen.find(path); it != g_idx_seen.end() && it->second.first == stamp) h = it->second.second, known = true;
            }
            if (!known) {
                if (!read_file(path, raw) || raw.size() != size || !hash_of(raw.data(), raw.size(), h)) continue;
                std::lock_guard lock(g_idx_mu);
                g_idx_seen[path] = {stamp, h};
            }
            out.push_back({h, uint32_t(size), path});
        }
    }
    std::lock_guard lock(g_idx_mu);
    g_idx_by_path.clear();
    for (const HostFile& f : out) g_idx_by_path[norm_path(f.path)] = {f.hash, f.raw};
    g_idx = std::move(out);
    g_idx_at = GetTickCount64();
    g_idx_building = false;
}

bool g_prewarm_wanted = true;
std::atomic<bool> g_prewarm_started{false};
ULONGLONG g_prewarm_looked = 0;

void prewarm_memo(std::vector<std::string> roots)
{
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    uint32_t files = 0, added = 0, known = 0, failed = 0;
    uint64_t in_bytes = 0, out_bytes = 0;
    std::vector<uint8_t> raw, dst;
    for (const std::string& r : roots) {
        const int wn = MultiByteToWideChar(CP_UTF8, 0, r.c_str(), -1, nullptr, 0);
        if (wn <= 1) continue;
        std::wstring w(size_t(wn), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, r.c_str(), -1, w.data(), wn);
        w.resize(wcslen(w.c_str()));
        for (wchar_t& c : w) if (c == L'/') c = L'\\';
        std::vector<std::wstring> paths;
        list_files(w, paths);
        for (const std::wstring& path : paths) {
            std::string name;
            for (wchar_t c : path.substr(path.find_last_of(L'\\') + 1)) name += c < 128 ? char(c) : '?';
            if (!sent_extension(name)) continue;
            mod_reads::Stamp before, after;
            const bool stamped = g_reads_on.load() && mod_reads::stamp_of(path.c_str(), before);
            if (!read_file(path, raw) || raw.empty() || raw.size() > kMaxFile) continue;
            Hash h;
            if (!hash_of(raw.data(), raw.size(), h)) continue;
            if (stamped && mod_reads::stamp_of(path.c_str(), after) && after == before) {
                mod_reads::File kept;
                kept.stamp = before, kept.bytes = raw, kept.hash = h;
                g_reads.put(mod_reads::key_of(path.c_str()), std::move(kept));
            }
            if (raw.size() < 4096) continue; // the memo leaves small files to the game
            files++;
            const uint32_t n = uint32_t(raw.size());
            {
                std::lock_guard lock(g_memo_mu);
                if (g_memo.count(h)) { known++; continue; }
            }
            const uint32_t cap = pack_capacity(n); // the game's pack step gives its compressor this much room
            dst.resize(cap);
            uint32_t len = cap;
            const int ret = g_orig_compress(dst.data(), &len, raw.data(), n);
            if (ret != 0 || !len || len > cap) { failed++; continue; }
            std::lock_guard lock(g_memo_mu);
            if (g_ahead_off) break;
            if (g_memo.count(h) || len >= g_memo_cap / 4) continue;
            if (g_memo_bytes + len > g_memo_cap) break; // full: the rest as before (a download fills what it uses)
            g_memo_lru.push_front(h);
            Memo& m = g_memo[h];
            m.out.assign(dst.data(), dst.data() + len);
            m.ret = ret;
            m.in_size = n;
            m.lru = g_memo_lru.begin();
            m.ahead = true;
            g_memo_bytes += len;
            added++, in_bytes += n, out_bytes += len;
        }
    }
    QueryPerformanceCounter(&t1);
    swlog("mod cache: %u of the server's %u mod files compressed ahead for players' mod downloads (%.1f MB -> %.1f MB, "
          "%.0f ms on a worker%s%s)",
          added, files, in_bytes / 1048576.0, out_bytes / 1048576.0, double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(f.QuadPart),
          known ? ", some already remembered" : "", failed ? ", some not compressible: left to the game" : "");
}

// Dedicated server, game network thread (mc_poll): once the server has its mod folders, the memo's hook goes in and the
// worker starts.
void maybe_prewarm()
{
    if (!g_prewarm_wanted || !g_memo_cap || g_prewarm_started.load(std::memory_order_relaxed) || !g_host_ready.load()) return;
    // Dedicated servers only: a listen host's game also runs single player, where the files would be read and kept for
    // nothing (its memo starts at the first mod download, as before).
    if (!dedicated_server()) return;
    const ULONGLONG now = GetTickCount64();
    if (now - g_prewarm_looked < 2000) return;
    g_prewarm_looked = now;
    static char roots[256][512];
    const int n = mod_roots(roots, 256);
    if (n <= 0) return;
    g_prewarm_started.store(true);
    install_memo();
    if (!g_orig_compress) return; // the memo's hooks aren't in: nothing to fill
    std::thread(prewarm_memo, std::vector<std::string>(roots, roots + n)).detach();
    watch_roots();
}

// Host, network thread: hellos waiting for the index (answered by mc_poll once it's ready, or after 5 s without lanes).
struct PendingHello {
    uint8_t identity[kIdentitySize];
    ULONGLONG at;
};
std::vector<PendingHello> g_hellos;
std::map<Key, std::pair<uint64_t, ULONGLONG>> g_tokens;
std::atomic<uint64_t> g_job_ids{1};

// Host lanes: accepted connections and what each player asked for.
struct HostLane {
    uint32_t conn = 0;
    uint64_t steam = 0; // the job (token) it showed; 0 until it did
    ULONGLONG accepted = 0;
    double rate = 700 * 1024.0;
    int min_ping = 0;
    ULONGLONG adjusted = 0;
};
struct HostJob {
    uint64_t steam = 0;
    std::deque<Hash> queue;
    std::set<Hash> cancelled;
    Hash cur{};
    std::vector<uint8_t> packed;
    uint32_t offset = 0;
    bool has_cur = false;
    uint64_t sent = 0;
    uint32_t files = 0;
    ULONGLONG started = 0;
    std::set<Hash> asked;  // every file this job asked for: each is sent once
    bool listed = false;   // its one request with a list came
};
std::vector<HostLane> g_hlanes;
std::vector<HostJob> g_hjobs;
SocketsApi g_hapi;
std::atomic<bool> g_host_lanes_on{false};

void __cdecl lane_status_cb(void* cb)
{
    const uint8_t* c = static_cast<const uint8_t*>(cb);
    const uint32_t conn = at<uint32_t>(c, 0);
    const uint8_t* info = c + kCbInfo;
    const int state = at<int>(info, kInfoState);
    const uint32_t listen = at<uint32_t>(info, kInfoListen);
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 40) {
        char dbg[129] = {}, desc[129] = {};
        memcpy(dbg, info + kInfoEndDebug, 128), memcpy(desc, info + kInfoDesc, 128);
        swlog("mod cache: lanes: connection %u (listen %u) state %d -> %d, end %d \"%s\" (%s)", conn, listen, at<int>(c, kCbInfo + 696),
              state, at<int>(info, kInfoEndReason), dbg, desc);
    }
    if (listen && listen == g_host_listen.load()) { // host side
        if (state == kStateConnecting) {
            // Taken before the player has its token (it opens its lanes with its hello, and the host's SWML only lets the
            // hello through once the player is accepted); a lane that shows no token within 2 minutes is closed.
            if (g_hlanes.size() < 32 && g_hapi.accept(g_hapi.self, conn) == 1) {
                g_hlanes.push_back({conn, 0, GetTickCount64(), g_lane_start_kb * 1024.0});
                net_set_conn_int(conn, kCfgSendBuffer, 4 << 20);
            } else {
                g_hapi.close(g_hapi.self, conn, 0, "not now", false);
            }
        } else if (state == kStateClosedByPeer || state == kStateProblem) {
            g_hapi.close(g_hapi.self, conn, 0, nullptr, false);
            std::erase_if(g_hlanes, [&](const HostLane& l) { return l.conn == conn; });
        }
    }
    // client-side connections: their state is read with GetConnectionInfo (client_fetch)
}

// Steam calls lane_status_cb itself, from its RunCallbacks. Under Wine/Proton that Steam is the Linux steamclient, which
// can't call a Windows function, so no lane passes it there.
bool lane_callback_ok()
{
    static const bool ok = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") == nullptr;
    return ok;
}

HostJob& host_job(uint64_t steam)
{
    for (HostJob& j : g_hjobs)
        if (j.steam == steam) return j;
    g_hjobs.push_back({});
    g_hjobs.back().steam = steam;
    g_hjobs.back().started = GetTickCount64();
    return g_hjobs.back();
}

void set_rate(uint32_t conn, double from, double to)
{
    const int32_t v = int32_t(std::clamp(to, 32.0 * 1024, 8.0 * 1024 * 1024));
    if (to < from) net_set_conn_int(conn, kCfgSendRateMin, v), net_set_conn_int(conn, kCfgSendRateMax, v);
    else net_set_conn_int(conn, kCfgSendRateMax, v), net_set_conn_int(conn, kCfgSendRateMin, v);
}

// Host lane thread: callbacks, requests, sending, rates.
void host_lanes()
{
    std::vector<uint8_t> raw;
    double ease = 0; // the lanes' total while anyone plays (bytes/s)
    ULONGLONG last_ease = 0;
    for (;;) {
        g_hapi.run(g_hapi.self);
        void* msgs[16];
        for (HostLane& l : g_hlanes) {
            const int n = g_hapi.recv(g_hapi.self, l.conn, msgs, 16);
            for (int i = 0; i < n; i++) {
                const uint8_t* d = at<const uint8_t*>(msgs[i], kSmData);
                const size_t sz = size_t(std::max(0, at<int>(msgs[i], kSmSize)));
                Key token{};
                std::vector<Hash> hs;
                const bool req = read_hash_list(kLaneRequest, d, sz, token, hs), cancel = !req && read_hash_list(kLaneCancel, d, sz, token, hs);
                uint64_t job = 0;
                if (req || cancel) {
                    std::lock_guard lock(g_host_mu);
                    if (auto it = g_tokens.find(token); it != g_tokens.end()) job = it->second.first;
                }
                if (job && (!l.steam || l.steam == job)) {
                    l.steam = job;
                    HostJob& j = host_job(job);
                    if (req && !hs.empty() && !j.listed) {
                        // One list per token, each file once and only files of the index: a client can't make the host send a
                        // file twice or anything it doesn't serve.
                        j.listed = true;
                        std::set<Hash> served;
                        {
                            std::lock_guard lock(g_idx_mu);
                            for (const HostFile& f : g_idx) served.insert(f.hash);
                        }
                        for (const Hash& h : hs)
                            if (served.count(h) && j.asked.insert(h).second) j.queue.push_back(h);
                        swlog("mod cache: lanes: job %llu asks for %zu files (%zu served)", static_cast<unsigned long long>(job), hs.size(),
                              j.queue.size());
                    } else if (cancel) {
                        j.cancelled.insert(hs.begin(), hs.end());
                    }
                }
                release_msg(msgs[i]);
            }
        }
        const ULONGLONG now = GetTickCount64();
        for (HostLane& l : g_hlanes)
            if (!l.steam && now - l.accepted > 120000) g_hapi.close(g_hapi.self, l.conn, 0, "no token", false), l.conn = 0;
        std::erase_if(g_hlanes, [](const HostLane& l) { return l.conn == 0; });
        {
            std::lock_guard lock(g_host_mu);
            std::erase_if(g_tokens, [&](const auto& t) { return now - t.second.second > 120000; });
        }
        // rates, once a second
        if (now - last_ease >= 1000) {
            last_ease = now;
            const LaneBudget b = net_lane_budget();
            double total = 1e18;
            if (b.playing > 0) {
                const double base = b.room_bps > 0 ? b.room_bps : 1024.0 * 1024;
                if (ease < base) ease = base;
                if (b.play_over_ms > 25) ease *= 0.7;
                else if (b.play_over_ms >= 0 && b.play_over_ms <= 10 && !g_hjobs.empty()) ease *= 1.15;
                const double ceiling = b.total_cap > 0 ? b.total_cap * 0.85 : 4.0 * 1024 * 1024;
                ease = std::clamp(ease, 256.0 * 1024, std::max(256.0 * 1024, ceiling));
                total = ease;
            } else {
                ease = 0;
            }
            const double per = g_hlanes.empty() ? 0 : total / double(g_hlanes.size());
            for (HostLane& l : g_hlanes) {
                LaneStatus st{};
                if (g_hapi.status(g_hapi.self, l.conn, &st, 0, nullptr) != 1) continue;
                if (st.ping > 0 && (l.min_ping == 0 || st.ping < l.min_ping)) l.min_ping = st.ping;
                const double before = l.rate;
                const bool lossy = st.quality_remote >= 0 && st.quality_remote < 0.93;
                const bool queued = l.min_ping > 0 && st.ping > l.min_ping + std::max(30, l.min_ping / 2);
                if (lossy || queued) l.rate *= 0.75;
                else if (st.pending_reliable > 0) l.rate = std::min(l.rate * 1.2, 1.6 * 1024 * 1024);
                l.rate = std::min(l.rate, per);
                if (l.rate != before || !l.adjusted) set_rate(l.conn, before, l.rate), l.adjusted = now;
            }
        }
        // sending: each job's files over its player's lanes, each lane up to ~60 ms of its rate queued
        for (HostJob& j : g_hjobs) {
            for (HostLane& l : g_hlanes) {
                if (l.steam != j.steam) continue;
                LaneStatus st{};
                if (g_hapi.status(g_hapi.self, l.conn, &st, 0, nullptr) != 1 || st.state != kStateConnected) continue;
                while (st.pending_reliable < int(l.rate * 0.06) + int(kLaneChunkBytes)) {
                    if (!j.has_cur) {
                        if (j.queue.empty()) break;
                        const Hash h = j.queue.front();
                        j.queue.pop_front();
                        if (j.cancelled.count(h)) continue;
                        std::wstring path;
                        {
                            std::lock_guard lock(g_idx_mu);
                            for (const HostFile& f : g_idx)
                                if (f.hash == h) path = f.path;
                        }
                        Hash check{};
                        if (path.empty() || !read_file(path, raw) || !hash_of(raw.data(), raw.size(), check) || check != h ||
                            !pack(raw.data(), uint32_t(raw.size()), j.packed)) {
                            Header miss{kMagic, kVersion, kLaneMissing, 0};
                            std::vector<uint8_t> m(sizeof miss + kHashSize);
                            memcpy(m.data(), &miss, sizeof miss), memcpy(m.data() + sizeof miss, h.data(), kHashSize);
                            g_hapi.send(g_hapi.self, l.conn, m.data(), uint32_t(m.size()), kSendReliable, nullptr);
                            continue;
                        }
                        j.cur = h, j.offset = 0, j.has_cur = true, j.files++;
                    }
                    const uint32_t n = std::min<uint32_t>(kLaneChunkBytes, uint32_t(j.packed.size()) - j.offset);
                    const auto m = chunk_message(j.cur, uint32_t(j.packed.size()), j.offset, j.packed.data() + j.offset, n);
                    if (g_hapi.send(g_hapi.self, l.conn, m.data(), uint32_t(m.size()), kSendReliable, nullptr) != 1) break;
                    j.offset += n, j.sent += n;
                    st.pending_reliable += int(m.size());
                    if (j.offset >= j.packed.size()) j.has_cur = false;
                }
            }
            if (!j.has_cur && j.queue.empty() && j.files) {
                char rates[256] = {};
                int used = 0;
                for (const HostLane& l : g_hlanes)
                    if (l.steam == j.steam && used < 200) used += snprintf(rates + used, sizeof rates - used, " %.0f", l.rate / 1024);
                swlog("mod cache: lanes: job %llu got %u files, %.1f MB in %.1f s (lane rates KB/s:%s)", static_cast<unsigned long long>(j.steam),
                      j.files, j.sent / 1048576.0, (now - j.started) / 1000.0, rates);
                j.files = 0;
            }
        }
        std::erase_if(g_hjobs, [&](const HostJob& j) {
            return j.queue.empty() && !j.has_cur && std::none_of(g_hlanes.begin(), g_hlanes.end(), [&](const HostLane& l) { return l.steam == j.steam; });
        });
        Sleep(g_hjobs.empty() ? 20 : 1);
    }
}

// Host, network thread: answer a hello (the index ready) with the key, the Workshop items and the lane offer.
void host_answer(void* self, const void* identity)
{
    std::vector<uint8_t> reply = key_message(g_key, workshop_items());
    std::vector<FileEntry> files;
    {
        std::lock_guard lock(g_idx_mu);
        for (const HostFile& f : g_idx) files.push_back({f.hash, f.raw});
    }
    if (g_host_lanes_on.load() && !files.empty()) {
        Key token{};
        if (BCryptGenRandom(nullptr, token.data(), ULONG(token.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0) {
            {
                std::lock_guard lock(g_host_mu);
                g_tokens[token] = {g_job_ids.fetch_add(1), GetTickCount64()};
            }
            append_offer(reply, uint16_t(kLanePort), uint8_t(g_lane_count), token, files);
        }
    }
    g_send(self, identity, reply.data(), uint32_t(reply.size()), kSendReliable, kChannel);
}

void install_memo()
{
    static std::atomic<bool> done{false};
    if (done.exchange(true)) return;
    if (g_memo_cap && game_live(kCompress) && game_live_wrap(kJoins) &&
        hook_game(kCompress, reinterpret_cast<void*>(&compress_detour), reinterpret_cast<void**>(&g_orig_compress)) &&
        hook_game_wrap(kJoins, reinterpret_cast<void*>(&joins_detour), reinterpret_cast<void**>(&g_orig_joins)))
        swlog("mod cache: the compressed mod files are remembered (up to %llu MB): a join no longer recompresses them",
              static_cast<unsigned long long>(g_memo_cap >> 20));
    if (g_orig_joins && GetPrivateProfileIntW(L"net", L"mod_read_cache", 1, settings_ini()) != 0) {
        g_read_checks = int(GetPrivateProfileIntW(L"net", L"mod_read_check", 16, settings_ini()));
        g_reads.set_cap(uint64_t(std::clamp(int(GetPrivateProfileIntW(L"net", L"mod_read_cache_mb", 128, settings_ini())), 1, 1024)) << 20);
        g_game_alloc = reinterpret_cast<AlignedMalloc_t>(game_live_if_mapped(kAlignedMalloc));
        g_game_free = reinterpret_cast<AlignedFree_t>(game_live_if_mapped(kAlignedFree));
        const bool on = g_game_alloc && g_game_free && game_live_if_mapped(kReadFile) &&
                        hook_game(kReadFile, reinterpret_cast<void*>(&read_file_detour), reinterpret_cast<void**>(&g_orig_read));
        g_reads_on.store(on);
        // (all three or none: a handle of ours must never reach Windows)
        if (on && GetPrivateProfileIntW(L"net", L"mod_folder_watch", 1, settings_ini()) != 0 &&
            hook_api(L"kernel32.dll", "FindClose", reinterpret_cast<void*>(&find_close_detour), reinterpret_cast<void**>(&g_orig_find_close)) &&
            hook_api(L"kernel32.dll", "FindNextFileW", reinterpret_cast<void*>(&find_next_detour), reinterpret_cast<void**>(&g_orig_find_next)) &&
            hook_api(L"kernel32.dll", "FindFirstFileW", reinterpret_cast<void*>(&find_first_detour), reinterpret_cast<void**>(&g_orig_find_first)))
            g_watch_on.store(true);
        swlog("mod cache: %s", on ? "the server's mod files are kept in memory: a join no longer reads them from disk" :
                                    "the game's file read wasn't found on this build: every join reads the mod files from disk");
    }
    g_vdm_mode = int(GetPrivateProfileIntW(L"net", L"vehicle_data_memo", 0, settings_ini()));
    g_vdm_period_ms = 1000ull * std::max(10u, GetPrivateProfileIntW(L"net", L"vehicle_data_memo_period_s", 60, settings_ini()));
    if (g_vdm_mode > 0 && g_orig_compress && game_live(kVehicleData) &&
        hook_game(kVehicleData, reinterpret_cast<void*>(&vehicle_data_detour), reinterpret_cast<void**>(&g_orig_vehicle_data)))
        swlog("vehicle data memo: %s (a vehicle's data compressed once for every player asking for it)",
              g_vdm_mode == 2 ? "A/B" : "on");
}

// "vehicle data memo 30s": requests answered, their time, and how many compressions the memo served
void vehicle_data_memo_log()
{
    const uint64_t n = g_vdm_calls.exchange(0), us = g_vdm_us.exchange(0), on_n = g_vdm_on_calls.exchange(0), on_us = g_vdm_on_us.exchange(0);
    const uint64_t hits = g_vdm_hits.exchange(0), misses = g_vdm_misses.exchange(0);
    if (!n) return;
    swlog("vehicle data memo 30s: %llu requests, %.1f ms in all (%.2f ms each); memo on for %llu of them (%.2f ms each): %llu"
          " compressions remembered, %llu made", static_cast<unsigned long long>(n), us / 1000.0, us / 1000.0 / n,
          static_cast<unsigned long long>(on_n), on_n ? on_us / 1000.0 / on_n : 0.0, static_cast<unsigned long long>(hits),
          static_cast<unsigned long long>(misses));
}

void host_on_hello(void* self, const void* identity)
{
    install_memo();
    const uint64_t steam = steam_of(identity);
    {
        std::lock_guard lock(g_host_mu);
        uint64_t& last = g_hello_from[steam];
        const uint64_t now = GetTickCount64();
        if (last && now - last < 1000) return; // each one is answered with the whole list of files: once a second is plenty
        last = now;
    }
    // lanes: the listen socket and its thread, once
    if (!g_host_lanes_on.load() && g_lanes_wanted && !lane_callback_ok()) {
        // A host only learns of a lane through the status callback (to accept it): on Wine no lanes are offered, and
        // joining players get the mod files from the server as without lanes.
        static std::atomic<bool> told{false};
        if (!told.exchange(true)) swlog("mod cache: lanes off on this host (Wine/Proton: Steam can't call the lane callback); the server sends the files");
    } else if (!g_host_lanes_on.load() && g_lanes_wanted) {
        g_hapi = sockets_api();
        if (g_hapi.ok()) {
            ConfigValue cfg[2] = {{kCfgCallbackStatus, kCfgTypePtr, {}}, {kCfgIceEnable, kCfgTypeInt32, {}}};
            cfg[0].ptr = reinterpret_cast<void*>(&lane_status_cb);
            cfg[1].i64 = 0;
            const uint32_t ls = g_hapi.listen(g_hapi.self, kLanePort, 2, cfg);
            if (ls) {
                g_host_listen.store(ls);
                swlog("mod cache: lanes: listening (socket %u, port %d)", ls, kLanePort);
                g_host_lanes_on.store(true);
                std::thread(host_lanes).detach();
                swlog("mod cache: lanes on (joining players with this mod get missing mod files over %d extra connections)", g_lane_count);
            }
        }
        if (!g_host_lanes_on.load()) {
            g_lanes_wanted = false;
            swlog("mod cache: lanes off (Steam's P2P listen socket isn't available)");
        }
    }
    bool ready;
    {
        std::lock_guard lock(g_idx_mu);
        ready = g_idx_at != 0;
        if ((!ready || GetTickCount64() - g_idx_at > 30000) && !g_idx_building) {
            g_idx_building = true;
            static char roots[256][512];
            const int n = mod_roots(roots, 256);
            std::vector<std::string> rs(roots, roots + n);
            std::thread(build_index, std::move(rs)).detach();
        }
    }
    if (ready) return host_answer(self, identity);
    PendingHello p{};
    memcpy(p.identity, identity, kIdentitySize);
    p.at = GetTickCount64();
    g_hellos.push_back(p);
}

void host_poll_hellos(void* self)
{
    if (g_hellos.empty()) return;
    bool ready;
    {
        std::lock_guard lock(g_idx_mu);
        ready = g_idx_at && !g_idx_building;
    }
    const ULONGLONG now = GetTickCount64();
    std::erase_if(g_hellos, [&](const PendingHello& p) {
        if (!ready && now - p.at < 5000) return false;
        host_answer(self, p.identity);
        return true;
    });
}

// --- client: the server's Workshop mods from Steam, and the rest over lanes -------------------------------------------
struct Fetch {
    std::vector<uint64_t> ids;
    std::vector<FileEntry> offer;
    Key token{};
    uint8_t lanes = 0;
    uint16_t port = 0;
    uint8_t identity[kIdentitySize];
    Key key;
    std::wstring dir;
};

bool store_blob(const std::wstring& dir, const Hash& h, const std::vector<uint8_t>& packed, uint64_t gen, uint64_t& preloaded)
{
    {
        std::lock_guard plock(g_pmu);
        if (g_preload_gen == gen && preloaded < kPreloadBytes && !g_preload.count(h)) preloaded += packed.size(), g_preload[h] = packed;
    }
    const std::wstring target = blob_path(dir, h), tmp = target + L".tmp";
    if (write_file(tmp, packed.data(), packed.size()) && MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
    DeleteFileW(tmp.c_str());
    return false;
}

// Client: lanes to the host, opened with the first hello (the host's offer says later whether it takes them).
std::atomic<ULONGLONG> g_s_started_for_lanes{0};
void open_lanes(const void* identity, std::vector<uint32_t>& out)
{
    if (!g_lanes_wanted) return;
    const SocketsApi a = sockets_api();
    if (!a.ok()) return;
    ConfigValue cfg[2] = {{kCfgCallbackStatus, kCfgTypePtr, {}}, {kCfgIceEnable, kCfgTypeInt32, {}}};
    cfg[0].ptr = reinterpret_cast<void*>(&lane_status_cb);
    cfg[1].i64 = 0;
    // Wine: no status callback (see lane_callback_ok); client_fetch reads each lane's state with GetConnectionInfo anyway.
    const bool with_cb = lane_callback_ok();
    for (int i = 0; i < g_lane_count; i++)
        if (const uint32_t c = a.connect(a.self, identity, kLanePort, with_cb ? 2 : 1, with_cb ? cfg : cfg + 1)) out.push_back(c);
    g_s_started_for_lanes.store(GetTickCount64());
    if (!out.empty()) swlog("mod cache: lanes: %zu connection(s) started to the host with the hello", out.size());
}

void close_lanes(const std::vector<uint32_t>& conns, bool linger)
{
    if (conns.empty()) return;
    const SocketsApi a = sockets_api();
    if (a.ok())
        for (uint32_t c : conns) a.close(a.self, c, 0, nullptr, linger);
}

void client_fetch(Fetch f)
{
    const ULONGLONG t0 = GetTickCount64();
    uint64_t gen, preloaded = 0;
    {
        std::lock_guard plock(g_pmu);
        gen = g_preload_gen;
    }
    std::set<Hash> have;
    {
        std::lock_guard lock(g_cmu);
        have = g_s.present;
    }
    HMODULE api = GetModuleHandleW(L"steam_api64.dll");
    auto get = api ? reinterpret_cast<UgcGet_t>(GetProcAddress(api, "SteamAPI_SteamUGC_v017")) : nullptr;
    auto state = api ? reinterpret_cast<UgcState_t>(GetProcAddress(api, "SteamAPI_ISteamUGC_GetItemState")) : nullptr;
    auto download = api ? reinterpret_cast<UgcDownload_t>(GetProcAddress(api, "SteamAPI_ISteamUGC_DownloadItem")) : nullptr;
    auto install = api ? reinterpret_cast<UgcInstall_t>(GetProcAddress(api, "SteamAPI_ISteamUGC_GetItemInstallInfo")) : nullptr;
    void* ugc = get && g_workshop ? get() : nullptr;
    const bool steam_ok = ugc && state && download && install;
    uint32_t files = 0, fresh = 0, asked = 0, lane_files = 0;
    uint64_t bytes = 0, lane_bytes = 0;
    std::vector<Hash> added;
    std::vector<bool> done(f.ids.size(), !steam_ok);
    size_t left = steam_ok ? f.ids.size() : 0;
    if (steam_ok)
        for (uint64_t id : f.ids) {
            const uint32_t st = state(ugc, id);
            if (!(st & kItemInstalled) || (st & (kItemNeedsUpdate | kItemDownloading | kItemDownloadPending))) download(ugc, id, true), asked++;
        }
    // what the lanes are for: the host's files not here (Workshop items not installed yet may still bring some: cancelled
    // as they do)
    std::set<Hash> wanted;
    std::map<Hash, uint32_t> raw_of;
    for (const FileEntry& e : f.offer) raw_of[e.hash] = e.raw_size;
    SocketsApi a;
    std::vector<uint32_t> conns;
    struct Part {
        std::vector<uint8_t> data;
        uint32_t got = 0;
    };
    std::map<Hash, Part> parts;
    bool requested = false;
    ULONGLONG lane_t0 = 0;
    std::vector<uint8_t> raw, packed;
    auto process_item = [&](size_t i) {
        char folder[1024] = {};
        uint64_t size_on_disk = 0;
        uint32_t stamp = 0;
        if (!install(ugc, f.ids[i], &size_on_disk, folder, sizeof folder, &stamp)) return;
        const int wn = MultiByteToWideChar(CP_UTF8, 0, folder, -1, nullptr, 0);
        std::wstring w(size_t(std::max(1, wn)), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, folder, -1, w.data(), wn);
        w.resize(wcslen(w.c_str()));
        std::vector<std::wstring> paths;
        list_files(w, paths);
        std::vector<Hash> got_here;
        for (const std::wstring& path : paths) {
            std::string narrow;
            for (wchar_t c : path.substr(path.find_last_of(L'\\') + 1)) narrow += c < 128 ? char(c) : '?';
            if (!sent_extension(narrow) || !read_file(path, raw) || raw.size() < kMinReplaced || raw.size() > kMaxFile) continue;
            files++;
            Hash h;
            if (!hash_of(raw.data(), raw.size(), h)) continue;
            added.push_back(h), got_here.push_back(h);
            if (have.count(h)) continue;
            if (!pack(raw.data(), uint32_t(raw.size()), packed)) continue;
            if (store_blob(f.dir, h, packed, gen, preloaded)) fresh++, bytes += packed.size(), have.insert(h);
        }
        // the lanes needn't send these any more
        std::vector<Hash> cancel;
        for (const Hash& h : got_here)
            if (wanted.erase(h) && requested) cancel.push_back(h);
        if (!cancel.empty() && !conns.empty()) {
            const auto m = hash_list_message(kLaneCancel, f.token, cancel);
            a.send(a.self, conns[0], m.data(), uint32_t(m.size()), kSendReliable, nullptr);
        }
    };
    // installed items first: nothing to wait for
    for (size_t i = 0; i < f.ids.size() && steam_ok; i++) {
        const uint32_t st = state(ugc, f.ids[i]);
        if ((st & kItemInstalled) && !(st & (kItemNeedsUpdate | kItemDownloading | kItemDownloadPending))) process_item(i), done[i] = true, left--;
    }
    for (const FileEntry& e : f.offer)
        if (!have.count(e.hash)) wanted.insert(e.hash);
    {
        std::lock_guard lock(g_cmu);
        conns.swap(g_s.lanes); // opened with the first hello
    }
    a = sockets_api();
    if (wanted.empty() || !f.lanes || f.port != kLanePort || !a.ok()) {
        close_lanes(conns, false);
        conns.clear(); // closed: nothing below waits on them (left in, a lane clock of 0 logged "no connection after 8 s")
    } else {
        while (int(conns.size()) > f.lanes) close_lanes(std::vector<uint32_t>{conns.back()}, false), conns.pop_back();
        lane_t0 = GetTickCount64();
    }
    const size_t wanted_at_start = wanted.size();
    std::vector<bool> shown(conns.size(), false);
    while (GetTickCount64() - t0 < kHoldMs - 3000) {
        bool busy = false;
        // Workshop items being downloaded
        for (size_t i = 0; i < f.ids.size() && steam_ok; i++) {
            if (done[i]) continue;
            const uint32_t st = state(ugc, f.ids[i]);
            if ((st & kItemInstalled) && !(st & (kItemNeedsUpdate | kItemDownloading | kItemDownloadPending))) process_item(i), done[i] = true, left--, busy = true;
        }
        if (!conns.empty()) {
            a.run(a.self);
            // each lane shows the token once it is up (an empty request); the first one carries the list
            for (size_t i = 1; i < conns.size(); i++) {
                if (shown[i]) continue;
                uint8_t li[700] = {};
                if (a.info(a.self, conns[i], li) && at<int>(li, kInfoState) == kStateConnected) {
                    const auto m = hash_list_message(kLaneRequest, f.token, {});
                    shown[i] = a.send(a.self, conns[i], m.data(), uint32_t(m.size()), kSendReliable, nullptr) == 1;
                }
            }
            if (!requested) {
                uint8_t info[700] = {};
                if (a.info(a.self, conns[0], info) && at<int>(info, kInfoState) == kStateConnected) {
                    const auto m = hash_list_message(kLaneRequest, f.token, std::vector<Hash>(wanted.begin(), wanted.end()));
                    requested = a.send(a.self, conns[0], m.data(), uint32_t(m.size()), kSendReliable, nullptr) == 1;
                    if (requested)
                        swlog("mod cache: lanes: %zu connections up after %.1f s, asked for %zu files", conns.size(),
                              (GetTickCount64() - lane_t0) / 1000.0, wanted.size());
                } else if (GetTickCount64() - lane_t0 > 8000) {
                    char dbg[129] = {};
                    memcpy(dbg, info + kInfoEndDebug, 128);
                    swlog("mod cache: lanes: no connection to the host after 8 s (state %d, end %d \"%s\"); the server sends the files",
                          at<int>(info, kInfoState), at<int>(info, kInfoEndReason), dbg);
                    for (uint32_t c : conns) a.close(a.self, c, 0, nullptr, false);
                    conns.clear();
                }
            }
            void* msgs[32];
            for (uint32_t c : conns) {
                int n;
                while ((n = a.recv(a.self, c, msgs, 32)) > 0) {
                    busy = true;
                    for (int i = 0; i < n; i++) {
                        const uint8_t* d = at<const uint8_t*>(msgs[i], kSmData);
                        const size_t sz = size_t(std::max(0, at<int>(msgs[i], kSmSize)));
                        Hash h{};
                        uint32_t total = 0, off = 0, len = 0;
                        const uint8_t* bytes_in = nullptr;
                        if (read_chunk(d, sz, h, total, off, bytes_in, len) && wanted.count(h) && raw_of.count(h) &&
                            total <= raw_of[h] + raw_of[h] / 8 + 4096) {
                            Part& p = parts[h];
                            if (p.data.size() != total) p.data.assign(total, 0), p.got = 0;
                            memcpy(p.data.data() + off, bytes_in, len);
                            p.got += len;
                            if (p.got >= total) {
                                Hash check{};
                                uint32_t raw_n = 0;
                                if (raw_hash(p.data.data(), total, check, raw_n) && check == h && store_blob(f.dir, h, p.data, gen, preloaded))
                                    added.push_back(h), lane_files++, lane_bytes += total;
                                wanted.erase(h);
                                parts.erase(h);
                            }
                        } else if (message_type(d, sz) == kLaneMissing && sz >= sizeof(Header) + kHashSize) {
                            memcpy(h.data(), d + sizeof(Header), kHashSize);
                            wanted.erase(h); // the server sends that one itself
                        }
                        release_msg(msgs[i]);
                    }
                }
            }
        }
        // lanes the host or Steam closed: gone; with none left the server sends the rest itself
        static thread_local ULONGLONG last_check = 0;
        if (!conns.empty() && requested && GetTickCount64() - last_check > 500) {
            last_check = GetTickCount64();
            std::erase_if(conns, [&](uint32_t c) {
                uint8_t li[700] = {};
                const bool dead = !a.info(a.self, c, li) || at<int>(li, kInfoState) == kStateClosedByPeer || at<int>(li, kInfoState) == kStateProblem;
                if (dead) a.close(a.self, c, 0, nullptr, false);
                return dead;
            });
            if (conns.empty()) swlog("mod cache: lanes: all lanes closed with %zu files to go; the server sends those", wanted.size());
        }
        const bool lanes_done = conns.empty() || wanted.empty();
        if (left == 0 && lanes_done) break;
        if (!busy) Sleep(2);
    }
    for (uint32_t c : conns) a.close(a.self, c, 0, nullptr, true);
    {
        std::lock_guard lock(g_cmu);
        if (g_s.dir == f.dir) { // (the player may have cancelled and joined another server since: that one's files are others)
            g_s.present.insert(added.begin(), added.end());
            g_s.manifest_pending = true;
        }
    }
    if (!f.ids.empty())
        swlog("mod cache: the server's %zu Workshop item(s) from Steam: %u files, %u new here (%.1f MB), %u asked for a download, "
              "%zu not ready", f.ids.size(), files, fresh, bytes / 1048576.0, asked, left);
    if (wanted_at_start)
        swlog("mod cache: lanes: %u of %zu files (%.1f MB) in %.1f s, %zu left for the server", lane_files, wanted_at_start,
              lane_bytes / 1048576.0, lane_t0 ? (GetTickCount64() - lane_t0) / 1000.0 : 0.0, wanted.size());
    swlog("mod cache: ready after %.1f s", (GetTickCount64() - t0) / 1000.0);
}

void preload(std::vector<Hash> hashes, std::wstring dir, uint64_t gen)
{
    uint64_t bytes = 0;
    std::vector<uint8_t> b;
    for (const Hash& h : hashes) {
        if (bytes > kPreloadBytes || !read_file(blob_path(dir, h), b)) continue;
        bytes += b.size();
        std::lock_guard lock(g_pmu);
        if (g_preload_gen != gen) return;
        g_preload[h] = std::move(b);
    }
}

void start_preload(const std::vector<Hash>& hashes, const std::wstring& dir)
{
    uint64_t gen;
    {
        std::lock_guard lock(g_pmu);
        gen = ++g_preload_gen;
        g_preload.clear();
    }
    if (!hashes.empty()) std::thread(preload, hashes, dir, gen).detach();
}

void client_on_key(void* self, const void* identity, const uint8_t* data, size_t size)
{
    Key key{};
    if (!read_key(data, size, key)) return;
    std::vector<uint8_t> msg;
    {
        std::lock_guard lock(g_cmu);
        if (!g_s.active || g_s.have_key || memcmp(g_s.identity, identity, kIdentitySize) != 0) return;
        g_s.have_key = true;
        g_s.key = key;
        const std::string k = hex(key.data(), key.size());
        g_s.dir = g_root + L"\\" + std::wstring(k.begin(), k.end());
        const std::vector<Hash> have = list_dir(g_s.dir);
        g_s.present.insert(have.begin(), have.end());
        msg = manifest_message(key, have);
        start_preload(have, g_s.dir);
        CreateDirectoryW(g_s.dir.c_str(), nullptr);
        write_file(g_s.dir + L"\\last_join", nullptr, 0); // its time says when this server was last joined
        Fetch f;
        read_workshop(data, size, f.ids);
        read_offer(data, size, f.port, f.lanes, f.token, f.offer);
        if (!g_workshop) f.ids.clear();
        if (!g_lanes_wanted) f.lanes = 0;
        size_t missing = 0;
        for (const FileEntry& e : f.offer) missing += !g_s.present.count(e.hash);
        swlog("mod cache: server %s: %zu of its mod files kept here, listed to it; %zu of its mods are Workshop items; it offers "
              "%u lanes for %zu files, %zu of them not here", k.substr(0, 8).c_str(), have.size(), f.ids.size(), unsigned(f.lanes),
              f.offer.size(), missing);
        js_mod_files_listed(uint32_t(f.offer.size()));
        if (!f.ids.empty() || (missing && f.lanes)) {
            memcpy(f.identity, identity, kIdentitySize);
            f.key = key;
            f.dir = g_s.dir;
            g_hold_since.store(GetTickCount64());
            g_hold.store(true);
            std::thread(client_fetch, std::move(f)).detach();
        } else {
            close_lanes(g_s.lanes, false); // nothing for them to carry
            g_s.lanes.clear();
        }
    }
    if (g_send(self, identity, msg.data(), uint32_t(msg.size()), kSendReliable, kChannel) == 1) {
        std::lock_guard lock(g_cmu);
        g_s.manifest_sent = true;
    }
}

// After the serializer read a mod file message (client).
void client_read(uint8_t* msg)
{
    uint8_t* data = at<uint8_t*>(msg, kMsgData);
    const uint32_t size = at<uint32_t>(msg, kMsgDataSize);
    Hash h;
    uint32_t want = 0;
    js_mod_file();
    std::lock_guard lock(g_cmu);
    if (!g_s.active) return;
    if (read_marker(data, size, h, want)) {
        LARGE_INTEGER f, t0, t1;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t0);
        std::vector<uint8_t> blob, ser(64 * 1024), out;
        Hash check;
        bool got = false;
        {
            std::lock_guard plock(g_pmu);
            if (auto it = g_preload.find(h); it != g_preload.end()) blob = std::move(it->second), g_preload.erase(it), got = true;
        }
        uint32_t raw_n = 0;
        bool ok = g_s.have_key && (got || read_file(blob_path(g_s.dir, h), blob)) && blob.size() <= kMaxFile &&
                  raw_hash(blob.data(), uint32_t(blob.size()), check, raw_n) && check == h && raw_n == want;
        if (ok) {
            Stream w{ser.data(), ser.data(), uint32_t(ser.size()), 1, {}};
            g_orig_ser(msg, &w);
            const size_t len = size_t(w.cursor - ser.data());
            ok = w.left > 0 && splice(ser.data(), len, data, size, blob.data(), uint32_t(blob.size()), out);
            if (ok) {
                Stream r{out.data(), out.data(), uint32_t(out.size()), 0, {}};
                g_orig_ser(msg, &r);
                ok = r.left == 0 && at<uint32_t>(msg, kMsgDataSize) == blob.size();
            }
        }
        QueryPerformanceCounter(&t1);
        g_s.restore_ms += double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(f.QuadPart);
        if (ok) {
            g_s.hits++, g_s.hit_bytes += blob.size();
            g_s.seen.insert(h);
        } else if (g_s.failed++ < 5) {
            swlog("mod cache: ERROR: a cached mod file (%s) can't be read back; it stays empty in this join (the next join "
                  "downloads everything)", hex(h.data(), 8).c_str());
        }
        return;
    }
    uint32_t raw_n = 0;
    if (!data || size < kMinReplaced || size > kMaxFile || !raw_hash(data, size, h, raw_n) || raw_n < kMinReplaced) return;
    g_s.downloaded++, g_s.downloaded_bytes += size;
    g_s.seen.insert(h);
    if (!g_s.have_key) {
        g_s.files_before_key = true; // the host never answered, or answered late: nothing kept, nothing removed
        return;
    }
    if (!g_s.present.count(h)) {
        queue_write(g_s.dir, h, data, size);
        g_s.present.insert(h);
        g_s.stored++;
    }
}

void __fastcall ser_detour(void* msg, void* stream)
{
    g_orig_ser(msg, stream);
    if (msg && stream && static_cast<const Stream*>(stream)->mode == 0 && g_client_ready.load(std::memory_order_relaxed))
        client_read(static_cast<uint8_t*>(msg));
}

void delete_tree(const std::wstring& dir)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW((dir + L"\\" + fd.cFileName).c_str());
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

// Startup (client): servers not joined for 60 days go, then the oldest until the cache is under [net] mod_cache_mb.
void cleanup(uint64_t cap_bytes)
{
    struct Dir {
        std::wstring path;
        FILETIME last;
        uint64_t bytes;
    };
    std::vector<Dir> dirs;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g_root + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue; // never follow a link out of the cache
        Dir d{g_root + L"\\" + fd.cFileName, fd.ftLastWriteTime, 0};
        WIN32_FILE_ATTRIBUTE_DATA a;
        if (GetFileAttributesExW((d.path + L"\\last_join").c_str(), GetFileExInfoStandard, &a)) d.last = a.ftLastWriteTime;
        WIN32_FIND_DATAW f2;
        HANDLE h2 = FindFirstFileW((d.path + L"\\*").c_str(), &f2);
        if (h2 != INVALID_HANDLE_VALUE) {
            do d.bytes += (uint64_t(f2.nFileSizeHigh) << 32) | f2.nFileSizeLow;
            while (FindNextFileW(h2, &f2));
            FindClose(h2);
        }
        dirs.push_back(d);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    auto ticks = [](const FILETIME& t) { return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
    std::sort(dirs.begin(), dirs.end(), [&](const Dir& a, const Dir& b) { return ticks(a.last) > ticks(b.last); });
    FILETIME now_ft;
    GetSystemTimeAsFileTime(&now_ft);
    const uint64_t now = ticks(now_ft), age = 60ull * 24 * 3600 * 10000000ull;
    uint64_t total = 0;
    int removed = 0;
    for (const Dir& d : dirs) {
        total += d.bytes;
        if (now - std::min(now, ticks(d.last)) > age || total > cap_bytes) delete_tree(d.path), removed++;
    }
    if (removed) swlog("mod cache: removed %d server(s) not joined for 60 days or over the cache size", removed);
}

} // namespace

// --- steamnet.cpp ----------------------------------------------------------------------------------------------------
void mc_init(Receive_t recv, Send_t send)
{
    g_recv = recv;
    g_send = send;
}

bool mc_on() { return g_on && !g_scan_only && g_recv && g_send; }

// Client send, game network thread: the game's mod request (a channel-0 blob whose first message is type 0xf) waits while
// the Workshop prefetch runs (at most kHoldMs).
bool mc_hold_send(int channel, const void* data, uint32_t size)
{
    if (channel != 0 || !data || size < 16 || !g_client_ready.load(std::memory_order_relaxed)) return false;
    const uint8_t* d = static_cast<const uint8_t*>(data);
    uint32_t piece = 0, total = 0, count = 0, type = 0;
    memcpy(&piece, d, 4), memcpy(&total, d + 4, 4), memcpy(&count, d + 8, 4), memcpy(&type, d + 12, 4);
    if (g_ch0_seen.load(std::memory_order_relaxed) < 12 && !env_hosting()) {
        g_ch0_seen.fetch_add(1);
        swlog("mod cache: (lab) channel-0 send %u bytes: piece %u of %u, %u message(s), first type 0x%x", size, piece, total, count, type);
    }
    if (!g_hold.load(std::memory_order_relaxed) || piece != 0 || count == 0 || count > 64 || type != 0xf) return false;
    if (GetTickCount64() - g_hold_since.load() > kHoldMs) {
        g_hold.store(false);
        swlog("mod cache: the Workshop prefetch took too long; the game's mod request goes now");
        return false;
    }
    g_held_sends.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// Game network thread: what waits on channel 13.
void mc_poll(void* self)
{
    maybe_prewarm();
    if (!mc_on()) return;
    if (g_host_ready.load(std::memory_order_relaxed)) host_poll_hellos(self);
    if (g_client_ready.load(std::memory_order_relaxed)) {
        std::vector<uint8_t> msg;
        uint8_t identity[kIdentitySize];
        {
            std::lock_guard lock(g_cmu);
            if (g_s.active && g_s.manifest_pending) {
                g_s.manifest_pending = false;
                msg = manifest_message(g_s.key, std::vector<Hash>(g_s.present.begin(), g_s.present.end()));
                memcpy(identity, g_s.identity, kIdentitySize);
            }
        }
        if (!msg.empty()) {
            g_send(self, identity, msg.data(), uint32_t(msg.size()), kSendReliable, kChannel);
            g_hold.store(false); // the request may go now: Steam delivers it after this list
            swlog("mod cache: the game's mod request was held %.1f s (%d tries)",
                  double(GetTickCount64() - g_hold_since.load()) / 1000.0, g_held_sends.exchange(0));
        }
    }
    void* msgs[32];
    for (;;) {
        const int n = g_recv(self, kChannel, msgs, 32);
        for (int i = 0; i < n; i++) {
            const uint8_t* m = static_cast<const uint8_t*>(msgs[i]);
            const uint8_t* data = at<const uint8_t*>(m, kSmData);
            const size_t size = size_t(std::max(0, at<int>(m, kSmSize)));
            const void* identity = m + kSmIdentity;
            const uint8_t type = message_type(data, size);
            const bool hosting = env_hosting() || dedicated_server();
            if (type == kHello && hosting && g_host_ready.load()) {
                host_on_hello(self, identity);
            } else if (type == kKey && !hosting && g_client_ready.load()) {
                client_on_key(self, identity, data, size);
            } else if (type == kManifest && hosting && g_host_ready.load()) {
                host_on_manifest(identity, data, size);
            }
            auto release = at<void(__cdecl*)(void*)>(m, kSmRelease);
            if (release) release(msgs[i]);
        }
        if (n < 32) return;
    }
}

// Game network thread, the first 30 s of a connection (every 2 s): a client says hello until it has the server's key.
void mc_on_connect(void* self, const void* identity, Send_t send)
{
    if (!mc_on() || !g_client_ready.load() || env_hosting() || dedicated_server()) return;
    bool due = false;
    {
        std::lock_guard lock(g_cmu);
        const ULONGLONG now = GetTickCount64();
        if (!g_s.active || memcmp(g_s.identity, identity, kIdentitySize) != 0 || now - g_s.last_call > 35000) {
            close_lanes(g_s.lanes, false);
            g_s = Session{};
            g_s.active = true;
            g_s.started = now;
            memcpy(g_s.identity, identity, kIdentitySize);
            open_lanes(identity, g_s.lanes);
        }
        g_s.last_call = now;
        due = !g_s.have_key && now - g_s.last_hello >= 2000;
        if (due) g_s.last_hello = now;
    }
    if (due) {
        const std::vector<uint8_t> h = hello();
        send(self, identity, h.data(), uint32_t(h.size()), kSendReliable, kChannel);
    }
}

// steamnet.cpp, stats thread: a peer's connection (re)started: the next hello starts a new join.
void mc_new_connection(const uint8_t* identity)
{
    std::lock_guard lock(g_cmu);
    // A session this connection's first sends just started (the stats thread sees it live up to 200 ms late) stays.
    if (g_s.active && memcmp(g_s.identity, identity, kIdentitySize) == 0 && GetTickCount64() - g_s.started > 3000) g_s.active = false;
}

// mp_watch.cpp: this client reported itself loaded; steamnet.cpp: its world's first piece arrived (either: its mod download
// is over). The first one finishes the join; the session is new again at the next connection.
void mod_cache_on_loaded()
{
    if (!g_client_ready.load() || env_hosting()) return;
    std::lock_guard lock(g_cmu);
    if (!g_s.active || g_s.finalized) return;
    g_s.finalized = true;
    close_lanes(g_s.lanes, false);
    g_s.lanes.clear();
    {
        std::lock_guard plock(g_pmu);
        g_preload_gen++;
        g_preload.clear();
    }
    if (!g_s.have_key) {
        if (g_s.downloaded) swlog("mod cache: %u mod files downloaded (%.1f MB); this server has no mod cache", g_s.downloaded,
                                  g_s.downloaded_bytes / 1048576.0);
        return;
    }
    int removed = 0;
    if (g_s.failed) {
        delete_tree(g_s.dir); // something in it didn't read back: start this server over
    } else if (!g_s.files_before_key) {
        for (const Hash& h : list_dir(g_s.dir))
            if (!g_s.seen.count(h)) DeleteFileW(blob_path(g_s.dir, h).c_str()), removed++;
    }
    swlog("mod cache: join done: %u mod files from the cache (%.1f MB, %.0f ms to read back), %u downloaded (%.1f MB, %u kept), "
          "%d no longer on the server removed%s",
          g_s.hits, g_s.hit_bytes / 1048576.0, g_s.restore_ms, g_s.downloaded, g_s.downloaded_bytes / 1048576.0, g_s.stored, removed,
          g_s.failed ? "; ERRORS: this server's cache was cleared" : "");
}

namespace {

bool install_common()
{
    g_on = GetPrivateProfileIntW(L"net", L"mod_cache", 1, settings_ini()) != 0;
    const bool joins = GetPrivateProfileIntW(L"net", L"mod_download_join", 1, settings_ini()) != 0;
    if (!g_on && !joins) return false;
    g_scan_only = !g_on;
    g_on = true; // the hooks below; g_scan_only keeps the cache itself off
    if (!g_sha && BCryptOpenAlgorithmProvider(&g_sha, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) {
        g_sha = nullptr;
        swlog("mod cache: off (no SHA-256 from Windows)");
        g_on = false;
        return false;
    }
    g_mod_vtable = native_find_vtable("c_network_message_server_to_client_mod_file_download");
    if (!g_mod_vtable) {
        swlog("mod cache: off (the game's mod file message isn't found on this build)");
        g_on = false;
        return false;
    }
    return true;
}

bool serializer_shape(uintptr_t fn)
{
    static const int16_t kShape[] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xfa, 0x48, 0x8b, 0xd9,
                                     0x48, 0x8d, 0x51, 0x10, 0x48, 0x8b, 0xcf, 0xe8, -1, -1, -1, -1, 0x48, 0x8d, 0x53, 0x20, 0x48,
                                     0x8b, 0xcf, 0xe8, -1, -1, -1, -1, 0x48, 0x8d, 0x53, 0x30, 0x48, 0x8b, 0xcf};
    const uint8_t* p = reinterpret_cast<const uint8_t*>(fn);
    for (size_t i = 0; i < sizeof kShape / sizeof kShape[0]; i++)
        if (kShape[i] >= 0 && p[i] != uint8_t(kShape[i])) return false;
    return true;
}

bool install_host()
{
    if (!install_common()) {
        if (!g_on) swlog("mod cache: off ([net] mod_cache=0, mod_download_join=0)");
        return true;
    }
    g_players_off = game_field("session", kPlayers);
    g_local_off = game_field("player", kPlayerLocal);
    g_ring_off = game_field("player", kRingEvents);
    g_steam_off = game_field("player", kPlayerSteamId);
    const uintptr_t slot0 = *reinterpret_cast<const uintptr_t*>(g_mod_vtable);
    if (!g_players_off || !g_local_off || !g_ring_off || !g_steam_off || !game_live(kHostSend) || !serializer_shape(slot0)) {
        swlog("mod cache: host part off (the players' message rings or the mod file message aren't the known layout here)");
        return true;
    }
    if (!g_scan_only) load_key();
    g_lanes_wanted = GetPrivateProfileIntW(L"net", L"mod_lanes", 1, settings_ini()) != 0;
    g_lane_count = std::clamp(int(GetPrivateProfileIntW(L"net", L"mod_lanes_count", 6, settings_ini())), 1, 8);
    g_lane_start_kb = std::clamp(int(GetPrivateProfileIntW(L"net", L"mod_lane_start_kb", 700, settings_ini())), 64, 4096);
    if (!hook_game(kHostSend, reinterpret_cast<void*>(&host_send_detour), reinterpret_cast<void**>(&g_orig_host_send))) return false;
    g_host_ready.store(true);
    // The memo's hooks go in at the first hello (install_memo): hooked now, Physics Fixes' compressor (installed after this
    // mod) would run first and replace the game's without calling down, and the memo would never see a call.
    g_memo_cap = uint64_t(GetPrivateProfileIntW(L"net", L"mod_compress_memo_mb", 256, settings_ini())) << 20;
    g_prewarm_wanted = GetPrivateProfileIntW(L"net", L"mod_compress_prewarm", 1, settings_ini()) != 0;
    g_ahead_checks = int(GetPrivateProfileIntW(L"net", L"mod_compress_prewarm_check", 32, settings_ini()));
    if (g_scan_only) {
        swlog("mod cache: off ([net] mod_cache=0); players in their mod download still count as joining");
        return true;
    }
    swlog("mod cache: host part on (players with this mod get only the mod files they don't have yet; server key %s...)",
          hex(g_key.data(), 4).c_str());
    return true;
}

bool install_client()
{
    if (!g_on || g_scan_only) return true;
    const uintptr_t live = game_live(kModFileSerializer);
    if (!live || *reinterpret_cast<const uintptr_t*>(g_mod_vtable) != live || !serializer_shape(live)) {
        swlog("mod cache: client part off (the mod file message's serializer isn't the known one on this build)");
        return true;
    }
    wchar_t full[MAX_PATH * 2];
    const std::wstring want = std::wstring(mod_dir()) + L"\\..\\..\\cache\\network_fixes\\server_mods";
    if (!GetFullPathNameW(want.c_str(), MAX_PATH * 2, full, nullptr)) return true;
    g_root = full;
    g_workshop = GetPrivateProfileIntW(L"net", L"mod_workshop", 1, settings_ini()) != 0;
    g_lanes_wanted = GetPrivateProfileIntW(L"net", L"mod_lanes", 1, settings_ini()) != 0;
    g_lane_count = std::clamp(int(GetPrivateProfileIntW(L"net", L"mod_lanes_count", 6, settings_ini())), 1, 8);
    g_lane_start_kb = std::clamp(int(GetPrivateProfileIntW(L"net", L"mod_lane_start_kb", 700, settings_ini())), 64, 4096);
    for (const wchar_t* sub : {L"\\..\\..", L"\\.."}) CreateDirectoryW((g_root + sub).c_str(), nullptr);
    CreateDirectoryW(g_root.c_str(), nullptr);
    const uint64_t cap = uint64_t(std::max(64, int(GetPrivateProfileIntW(L"net", L"mod_cache_mb", 2048, settings_ini())))) << 20;
    std::thread([cap] { cleanup(cap); }).detach();
    if (!hook_game(kModFileSerializer, reinterpret_cast<void*>(&ser_detour), reinterpret_cast<void**>(&g_orig_ser))) return false;
    g_client_ready.store(true);
    swlog("mod cache: client part on (a server's mod files are kept in %ls and not downloaded again while unchanged)", g_root.c_str());
    return true;
}

HookRegistrar reg_host{{"mod cache (host)", /*needs_known_build=*/true, &install_host}};
HookRegistrar reg_client{{"mod cache (client)", /*needs_known_build=*/true, &install_client, HookSide::client}};

} // namespace
