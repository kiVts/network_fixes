// Fast world download between players who both have this mod.
//
// A joining player's world comes as one channel-0 blob, cut into pieces with an 8-byte header {u32 piece index, u32
// total size}. The world compresses well (a piece to about a tenth of its size), but the game sends it as it is. So a
// joining client with this mod says so on channel 12 right after its connect message, and the host then sends each
// piece of its world compressed on channel 12 instead of channel 0. The client unpacks every piece into a channel-0
// message, byte for byte the one the host's game sent, and hands it to its game in the place it had in the stream:
// Steam numbers every message of a connection in the order it was sent, over all channels, and the reliable ones arrive
// in that order. The game (and the redundant copies, which count channel-0 messages) sees exactly what it would have,
// only sooner. The join metering on the host counts the compressed bytes, so the same share of the upload carries a
// world several times faster, and the players in the game feel no more of it than before.
//
// Players without this mod never say so and get their world as before. A host without it never reads channel 12 (the
// client's one message stays there unread) and sends the world as before; the client then gets it on channel 0.
//
// Game network thread only (sends, receives, the client's queues), except fw_log_status.

#include "game.h"
#include "log.h"
#include "net_shared.h"

#include "libdeflate.h"

#include <windows.h>
#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstring>
#include <deque>
#include <vector>

namespace {

constexpr int kChannel = 12;
constexpr uint32_t kMagic = 0x57465753; // "SWFW"
constexpr uint8_t kVersion = 1;
constexpr uint8_t kCap = 1, kPiece = 2;
constexpr uint8_t kCodecRaw = 0, kCodecZlib = 1;
constexpr uint8_t kCodecsWeRead = 1u << kCodecZlib;
constexpr int kSendReliable = 8;
// SteamNetworkingMessage_t
constexpr size_t kMsgData = 0x0, kMsgSize = 0x8, kMsgConn = 0xc, kMsgIdentity = 0x10, kIdentitySize = 136,
                 kMsgUserData = 0x98, kMsgTime = 0xa0, kMsgNumber = 0xa8, kMsgRelease = 0xb8, kMsgChannel = 0xc0,
                 kMsgFlags = 0xc4;
constexpr uint32_t kMaxRaw = 4u << 20; // a piece is 16 KB (netpath.cpp) or the game's 511 KB; anything bigger is wrong
constexpr size_t kMaxHeld = 16384;     // channel-0 messages held back while pieces are in flight

#pragma pack(push, 1)
struct Header {
    uint32_t magic;
    uint8_t version, type, codec, codecs; // codec: this piece's; codecs: kCap, what the sender reads
    uint32_t raw_size;                    // kPiece: the channel-0 message's size
};
#pragma pack(pop)
static_assert(sizeof(Header) == 12);

using Alloc_t = void*(__cdecl*)(void* utils, int size);
bool g_on = false;
void* g_utils = nullptr;
Alloc_t g_alloc = nullptr;
Receive_t g_recv = nullptr;
bool g_client = false; // this PC announced itself to a host (it may get pieces)
std::deque<void*> g_pieces, g_held; // client: unpacked pieces and channel-0 messages, each in message-number order
bool g_broken_logged = false;
// counters (network thread; the status line reads them racily, they only grow)
uint64_t g_pieces_in = 0, g_raw_in = 0, g_wire_in = 0, g_pieces_out = 0, g_raw_out = 0, g_wire_out = 0;

int64_t number_of(void* m) { return *reinterpret_cast<const int64_t*>(static_cast<const uint8_t*>(m) + kMsgNumber); }

void release(void* m)
{
    auto fn = *reinterpret_cast<void(__cdecl**)(void*)>(static_cast<uint8_t*>(m) + kMsgRelease);
    if (fn) fn(m);
}

void broken(const char* what)
{
    if (g_broken_logged) return;
    g_broken_logged = true;
    swlog("fast world: ERROR: %s; this join will not finish (reconnect, or set [net] fast_world=0)", what);
}

// A piece from the host: back into the channel-0 message its game sent, in the same place of the stream.
void unpack(const uint8_t* src)
{
    const uint8_t* data = *reinterpret_cast<const uint8_t* const*>(src + kMsgData);
    const int size = *reinterpret_cast<const int*>(src + kMsgSize);
    Header h{};
    if (!data || size < int(sizeof(h))) return broken("a piece without a header");
    memcpy(&h, data, sizeof(h));
    if (h.magic != kMagic || h.version != kVersion || h.raw_size == 0 || h.raw_size > kMaxRaw)
        return broken("a piece in a form this version doesn't know");
    void* m = g_alloc(g_utils, int(h.raw_size));
    if (!m) return broken("out of memory for a piece");
    uint8_t* mb = static_cast<uint8_t*>(m);
    uint8_t* out = *reinterpret_cast<uint8_t**>(mb + kMsgData);
    const uint8_t* in = data + sizeof(h);
    const size_t in_n = size_t(size) - sizeof(h);
    bool ok = false;
    if (h.codec == kCodecRaw) {
        ok = in_n == h.raw_size;
        if (ok) memcpy(out, in, in_n);
    } else if (h.codec == kCodecZlib) {
        thread_local libdeflate_decompressor* d = libdeflate_alloc_decompressor();
        size_t got = 0;
        ok = d && libdeflate_zlib_decompress(d, in, in_n, out, h.raw_size, &got) == LIBDEFLATE_SUCCESS && got == h.raw_size;
    }
    if (!ok) {
        release(m);
        return broken("a piece that doesn't unpack");
    }
    *reinterpret_cast<int*>(mb + kMsgSize) = int(h.raw_size);
    memcpy(mb + kMsgConn, src + kMsgConn, 4);
    memcpy(mb + kMsgIdentity, src + kMsgIdentity, kIdentitySize);
    memcpy(mb + kMsgUserData, src + kMsgUserData, 8);
    memcpy(mb + kMsgTime, src + kMsgTime, 8);
    memcpy(mb + kMsgNumber, src + kMsgNumber, 8);
    memcpy(mb + kMsgFlags, src + kMsgFlags, 4);
    *reinterpret_cast<int*>(mb + kMsgChannel) = 0;
    g_pieces.push_back(m);
    g_pieces_in++, g_raw_in += h.raw_size, g_wire_in += uint32_t(size);
}

// Everything waiting on channel 12: a client's announcement (host) or the host's pieces (client).
void drain(void* self)
{
    void* msgs[64];
    for (;;) {
        const int n = g_recv(self, kChannel, msgs, 64);
        for (int i = 0; i < n; i++) {
            const uint8_t* m = static_cast<const uint8_t*>(msgs[i]);
            const uint8_t* data = *reinterpret_cast<const uint8_t* const*>(m + kMsgData);
            const int size = *reinterpret_cast<const int*>(m + kMsgSize);
            Header h{};
            if (data && size >= int(sizeof(h))) memcpy(&h, data, sizeof(h));
            if (h.magic == kMagic && h.type == kPiece) {
                if (!env_hosting() && !dedicated_server()) unpack(m); // (nobody sends a host its world: they would only pile up there)
            } else if (h.magic == kMagic && h.type == kCap && h.version >= 1 && (h.codecs & kCodecsWeRead)) {
                net_on_fast_world_cap(m + kMsgIdentity); // a later version still reads version 1 pieces
            }
            release(msgs[i]);
        }
        if (n < 64) return;
    }
}

} // namespace

void fw_init(void* utils, void* alloc_fn, Receive_t recv, bool on)
{
    g_utils = utils;
    g_alloc = reinterpret_cast<Alloc_t>(alloc_fn);
    g_recv = recv;
    g_on = on && g_alloc && g_recv;
    swlog("fast world: %s", g_on ? "on (worlds go compressed to and from players who have it too)"
                                 : on ? "off (Steam AllocateMessage missing)" : "off ([net] fast_world=0)");
}

bool fw_on() { return g_on; }

void fw_on_connect(void* self, const void* identity, Send_t send)
{
    if (!g_on) return;
    const Header h{kMagic, kVersion, kCap, 0, kCodecsWeRead, 0};
    if (send(self, identity, &h, sizeof(h), kSendReliable, kChannel) == 1) g_client = true;
}

void fw_poll(void* self)
{
    if (g_on) drain(self);
}

bool fw_pack(const void* data, uint32_t size, std::vector<uint8_t>& out)
{
    if (!g_on || !data || size == 0 || size > kMaxRaw) return false;
    thread_local libdeflate_compressor* c = libdeflate_alloc_compressor(1); // as small as level 6 here, twice as fast
    if (!c) return false;
    out.resize(sizeof(Header) + libdeflate_zlib_compress_bound(c, size));
    size_t n = libdeflate_zlib_compress(c, data, size, out.data() + sizeof(Header), out.size() - sizeof(Header));
    uint8_t codec = kCodecZlib;
    if (n == 0 || n >= size) { // didn't get smaller: as it is
        codec = kCodecRaw;
        n = size;
        memcpy(out.data() + sizeof(Header), data, size);
    }
    const Header h{kMagic, kVersion, kPiece, codec, kCodecsWeRead, size};
    memcpy(out.data(), &h, sizeof(h));
    out.resize(sizeof(Header) + n);
    g_pieces_out++, g_raw_out += size, g_wire_out += out.size();
    return true;
}

int __fastcall fw_recv(void* self, int channel, void** out, int max)
{
    if (channel != 0 || !g_on || !g_client) return g_recv(self, channel, out, max);
    if (g_pieces.empty() && g_held.empty()) {
        const int n = g_recv(self, 0, out, max);
        // Every piece sent before these messages is already in channel 12's queue (reliable messages arrive in order).
        drain(self);
        if (g_pieces.empty()) return n;
        for (int i = 0; i < n; i++) g_held.push_back(out[i]);
    }
    // Pieces in flight: hold everything waiting on channel 0, then hand both over by message number.
    bool all_read = false;
    for (void* tmp[64]; g_held.size() < kMaxHeld;) {
        const int n = g_recv(self, 0, tmp, 64);
        for (int i = 0; i < n; i++) g_held.push_back(tmp[i]);
        if (n < 64) {
            all_read = true;
            break;
        }
    }
    drain(self);
    // Channel 0 not read to its end: a piece numbered past the last message held may belong after one still in Steam.
    const int64_t limit = all_read || g_held.empty() ? INT64_MAX : number_of(g_held.back());
    int k = 0;
    while (k < max) {
        const bool piece_ok = !g_pieces.empty() && number_of(g_pieces.front()) < limit;
        if (!piece_ok && g_held.empty()) break;
        std::deque<void*>& q = !piece_ok ? g_held
                               : g_held.empty() || number_of(g_pieces.front()) < number_of(g_held.front()) ? g_pieces
                                                                                                          : g_held;
        out[k++] = q.front();
        q.pop_front();
    }
    return k;
}

void fw_log_status()
{
    static uint64_t last_out = 0, last_in = 0;
    if (g_pieces_out != last_out) {
        swlog("fast world 5s: sent %llu pieces so far, %llu KB as %llu KB (%.0f%%)", (unsigned long long)g_pieces_out,
              (unsigned long long)(g_raw_out / 1024), (unsigned long long)(g_wire_out / 1024),
              g_raw_out ? 100.0 * double(g_wire_out) / double(g_raw_out) : 0.0);
        last_out = g_pieces_out;
    }
    if (g_pieces_in != last_in) {
        swlog("fast world 5s: received %llu pieces so far, %llu KB as %llu KB (%.0f%%)", (unsigned long long)g_pieces_in,
              (unsigned long long)(g_raw_in / 1024), (unsigned long long)(g_wire_in / 1024),
              g_raw_in ? 100.0 * double(g_wire_in) / double(g_raw_in) : 0.0);
        last_in = g_pieces_in;
    }
}
