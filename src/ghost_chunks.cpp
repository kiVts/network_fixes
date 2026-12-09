#include "game.h"
#include "hooks.h"
#include "log.h"
#include "sdk.h"

#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

constexpr uint32_t kJoin = 7, kTick = 8, kTileAdd = 0x45, kTileRemove = 0x46;
constexpr unsigned kRetryTicks = 2;

constexpr uintptr_t kFlushHostNetwork = 0x14023e9c0; // (session): sends every connection's queued messages
constexpr uintptr_t kSendTileAdd = 0x14022bd00;      // (ring, tile, variant): appends a tile add event
constexpr uintptr_t kAllocateRing = 0x1409b2d6c;     // (bytes, alignment): ring storage
constexpr uintptr_t kClearRing = 0x1408cf580;        // (ring): frees the ring's events and storage

// Original-build offsets (game_field keys): the session's connection ring, and a connection's local flag (the host's
// own), peer id and outgoing tick message ring. 1.15.28 grew the player record; the running build's are set in install.
constexpr size_t kSessionConnections = 0x190, kConnectionLocal = 0xa0, kConnectionId = 0x80, kConnectionOutgoing = 0xd8;
size_t g_off_connections = kSessionConnections, g_off_local = kConnectionLocal, g_off_id = kConnectionId,
       g_off_outgoing = kConnectionOutgoing;

struct Ring {
    std::byte** data;
    uint32_t capacity, first, count;

    std::byte*& operator[](uint32_t index) const { return data[(first + index) % capacity]; }

    bool valid() const
    {
        return count <= capacity && (data != nullptr) == (capacity != 0) && (!count || first < capacity);
    }
};
static_assert(offsetof(Ring, count) == 0x10);

using Tile = uint64_t;
using Flush = void(__fastcall*)(std::byte*);
using SendTileAdd = void(__fastcall*)(Ring*, Tile, uint8_t);
using AllocateRing = std::byte**(__fastcall*)(size_t, size_t);
using ClearRing = void(__fastcall*)(Ring*);
Flush g_flush = nullptr;
SendTileAdd g_send_add = nullptr;
AllocateRing g_allocate_ring = nullptr;
ClearRing g_clear_ring = nullptr;

template<typename T>
T read(const std::byte* object, size_t offset)
{
    T value;
    std::memcpy(&value, object + offset, sizeof(value));
    return value;
}

Ring& ring_at(std::byte* object, size_t offset)
{
    return *reinterpret_cast<Ring*>(object + offset);
}

struct Retry {
    uint32_t added_on;
    uint8_t variant;
    unsigned remaining = kRetryTicks;
};

struct Peer {
    explicit Peer(uint16_t connection_id) : id(connection_id) {}

    uint16_t id;
    uint64_t last_flush = 0;
    uint32_t last_tick = 0;
    bool has_tick = false;
    std::unordered_set<Tile> removed;
    std::unordered_map<Tile, Retry> retries;

    void reset_tiles()
    {
        has_tick = false;
        removed.clear();
        retries.clear();
    }
};

// The game flushes these queues on the host update thread.
const std::byte* g_session = nullptr;
uint64_t g_flush_number = 0;
std::unordered_map<const std::byte*, Peer> g_peers;
bool g_retry_disabled = false;

struct PendingTick {
    explicit PendingTick(Ring& events) : original(&events) {}
    PendingTick(PendingTick&& other) noexcept
        : original(other.original), replacement(std::exchange(other.replacement, Ring{})) {}

    ~PendingTick()
    {
        if (replacement.data) g_clear_ring(&replacement);
    }

    void publish()
    {
        replacement.count += original->count;
        std::swap(*original, replacement);
        replacement.count = 0; // Release the old storage. Its events now belong to the new ring.
    }

    Ring* original;
    Ring replacement{};
};

const char* prepare_tick(Peer& peer, uint32_t tick, Ring& events, std::vector<PendingTick>& pending)
{
    if (!events.valid()) return "unexpected tick event queue layout";
    if (peer.has_tick && tick != peer.last_tick + 1) peer.reset_tiles();
    peer.has_tick = true;
    peer.last_tick = tick;

    for (uint32_t i = 0; i < events.count; ++i) {
        const auto* event = events[i];
        if (!event) return "missing tick event";
        const auto type = read<uint32_t>(event, 0x8);
        if (type == kTileRemove) {
            const auto tile = read<Tile>(event, 0x10);
            peer.retries.erase(tile);
            peer.removed.insert(tile);
        } else if (type == kTileAdd) {
            const auto tile = read<Tile>(event, 0x10);
            const auto variant = read<uint8_t>(event, 0x18);
            if (peer.removed.erase(tile)) {
                peer.retries.emplace(tile, Retry{tick, variant});
            } else if (auto retry = peer.retries.find(tile); retry != peer.retries.end()) {
                retry->second.variant = variant;
            }
        }
    }

    size_t retry_count = 0;
    for (const auto& entry : peer.retries) {
        if (entry.second.added_on != tick) ++retry_count;
    }
    if (!retry_count) return nullptr;
    if (retry_count > UINT32_MAX - events.count) return "tile retry queue size overflow";

    const auto capacity = static_cast<uint32_t>(retry_count + events.count);
    auto& replacement = pending.emplace_back(events).replacement;
    auto** storage = g_allocate_ring(sizeof(std::byte*) * capacity, 16);
    if (!storage) return "could not allocate a tile retry queue";
    replacement = Ring{storage, capacity, 0, 0};

    // A remove can consume the original add and cleanup can consume the next add.
    // Two later ticks give the client a fresh add after either transition.
    for (auto it = peer.retries.begin(); it != peer.retries.end();) {
        auto& retry = it->second;
        if (retry.added_on != tick) {
            std::byte* event = nullptr;
            Ring slot{&event, 1, 0, 0};
            g_send_add(&slot, it->first, retry.variant);
            if (!event) return "the game did not create a tile retry event";
            replacement.data[replacement.count++] = event;
            if (--retry.remaining == 0) {
                it = peer.retries.erase(it);
                continue;
            }
        }
        ++it;
    }

    // Keep retries ahead of snapshots. Until publish(), only the retries belong to this ring.
    for (uint32_t i = 0; i < events.count; ++i) {
        replacement.data[replacement.count + i] = events[i];
    }
    return nullptr;
}

const char* prepare_flush(std::byte* session)
{
    if (!session) return "missing host session";
    if (g_session != session) {
        g_session = session;
        g_peers.clear();
    }
    ++g_flush_number;

    const auto& connections = ring_at(session, g_off_connections);
    if (!connections.valid()) return "unexpected connection queue layout";
    std::vector<PendingTick> pending;
    for (uint32_t i = 0; i < connections.count; ++i) {
        auto* connection = connections[i];
        if (!connection) return "missing host connection";
        if (read<uint8_t>(connection, g_off_local)) continue;

        const auto id = read<uint16_t>(connection, g_off_id);
        auto& peer = g_peers.try_emplace(connection, id).first->second;
        if (peer.id != id) {
            peer.id = id;
            peer.reset_tiles();
        }
        peer.last_flush = g_flush_number;

        const auto& outgoing = ring_at(connection, g_off_outgoing);
        if (!outgoing.valid()) return "unexpected outgoing message queue layout";
        for (uint32_t j = 0; j < outgoing.count; ++j) {
            auto* message = outgoing[j];
            if (!message) return "missing outgoing message";
            const auto type = read<uint32_t>(message, 0x8);
            if (type == kJoin) peer.reset_tiles();
            if (type == kTick) {
                if (const auto* failure = prepare_tick(peer, read<uint32_t>(message, 0x10), ring_at(message, 0x18), pending)) {
                    return failure;
                }
            }
        }
    }

    std::erase_if(g_peers, [](const auto& entry) { return entry.second.last_flush != g_flush_number; });
    for (auto& tick : pending) tick.publish();
    return nullptr;
}

void disable_retry(const char* reason)
{
    g_retry_disabled = true;
    g_peers.clear();
    swlog("ghost chunks: disabled host tile retry (%s); continuing with normal multiplayer sends", reason);
}

void __fastcall flush_detour(std::byte* session)
{
    if (!g_retry_disabled) {
        try {
            if (const auto* failure = prepare_flush(session)) disable_retry(failure);
        } catch (const std::exception& error) {
            disable_retry(error.what());
        } catch (...) {
            disable_retry("unexpected error preparing a tile retry");
        }
    }
    g_flush(session);
}

bool install()
{
    if (!GetPrivateProfileIntW(L"net", L"ghost_chunk_retry", 1, settings_ini())) return true;

    g_off_connections = game_field("session", kSessionConnections);
    g_off_local = game_field("player", kConnectionLocal);
    g_off_id = game_field("player", kConnectionId);
    g_off_outgoing = game_field("player", kConnectionOutgoing);
    if (!g_off_connections || !g_off_local || !g_off_id || !g_off_outgoing) {
        swlog("ghost chunks: host tile retry off (the connections' layout isn't known on this build)");
        return false;
    }
    g_send_add = reinterpret_cast<SendTileAdd>(game_live(kSendTileAdd));
    g_allocate_ring = reinterpret_cast<AllocateRing>(game_live(kAllocateRing));
    g_clear_ring = reinterpret_cast<ClearRing>(game_live(kClearRing));
    if (!g_send_add || !g_allocate_ring || !g_clear_ring ||
        !hook_game(kFlushHostNetwork, reinterpret_cast<void*>(&flush_detour), reinterpret_cast<void**>(&g_flush))) {
        swlog("ghost chunks: host tile retry unavailable on this game build");
        return false;
    }
    swlog("ghost chunks: host tile retry enabled");
    return true;
}

HookRegistrar reg{{"host tile retry", /*needs_known_build=*/true, &install}};

} // namespace
