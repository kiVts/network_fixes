
#include "read_limits.h"

#include "game.h"
#include "hooks.h"
#include "log.h"
#include "resolve.h"
#include "sdk.h"

#include <windows.h>
#include <array>
#include <cmath>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>

namespace {

using namespace read_limits;
using U = uint64_t;

constexpr uintptr_t kMessages = 0x14023ab00;  // (message ring, stream, ...): a received blob's messages
constexpr uintptr_t kRequestMessage = 0x14023a420; // (request message, stream): u16 sender, then the request list
constexpr uintptr_t kIsHost = 0x140ceb6ff;    // byte: 1 host / single player, 0 client
constexpr uintptr_t kFireList = 0x140490370;  // (owner, ?, serializer, ?) -> 1: a vehicle's active fires
constexpr uint32_t kSerStream = 0x10, kSerMode = 0x20, kSerWriting = 0x24;
constexpr uintptr_t kGenerateFish = 0x1407894e0; // event applier: (.., 10th: fish type int)
constexpr uintptr_t kLoadFish = 0x140789140;     // loops the same per-type array to kFishTypes
constexpr uint32_t kFishTypes = 0x43;
constexpr uintptr_t kVehicleInventoryEvent = 0x1407782b0; // (.., 8th: character slot); not paired on 1.15.28
constexpr uintptr_t kSetInventoryItem = 0x140780260;      // (.., 7th: slot, 8th: item record, type at +0)
constexpr uintptr_t kSpawnFish = 0x14058d540;             // (fish manager, type, ...)
constexpr uintptr_t kOffsetVehicle = 0x14077fc50, kOffsetObject = 0x14077fef0; // (.., 5th: 4x4 doubles)
constexpr uintptr_t kXmlElement = 0x140948100;            // (document, char** text)
constexpr uint32_t kSlots = 11;
constexpr uint32_t kItemTypeMax = 0x1ff;                  // as host_guard: well above the game's item types
constexpr size_t kXmlStackLeft = 128 * 1024;              // ~600 nesting levels before a 1 MiB stack runs out
constexpr uintptr_t kClientMessages = 0x1408421f0; // the client's handler of its host's messages (4 arguments)
constexpr uintptr_t kModFileTypes = 0x14020fbc0;   // (path {char*, u32 length}) -> whether the extension is allowed
constexpr uintptr_t kHttpRequest = 0x14018ec30;           // (request context, ?, path char*): "GET %s HTTP/1.1"
constexpr size_t kMaxHttpPath = 2048;                     // the line must fit its 4096-byte buffer
constexpr uintptr_t kReassemble = 0x140189ac0;            // (channel state, piece {u32 index, u32 total, data}, u32 len, out)
constexpr uintptr_t kHostPiece = 0x14018b620;             // (listener, peer, u32 channel, piece, len, ?)
constexpr uint32_t kChannels = 8, kChannelState = 0x18;
constexpr uint64_t kPeerHeld = 64ull << 20;               // two largest messages the game accepts
constexpr uint32_t kCursor = 0x8, kLeft = 0x10, kWriting = 0x14;
constexpr uintptr_t kSpawnMessage = 0x140239f30; // request_spawn_vehicle's serializer (message, stream)
// Player record (host_guard.cpp): the received queue the factory parses into, the connection state (0: no handshake yet).
// Original-build offsets (game_field "player" keys); the running build's are resolved in install() (1.15.28 grew it).
constexpr uint32_t kRecordQueue = 0xc0, kRecordState = 0x118;
uint32_t g_record_queue = 0, g_record_state = 0;

using Two_t = void(__fastcall*)(U, U);
using Four_t = void(__fastcall*)(U, U, U, U);
Two_t o_requests = nullptr;
Four_t o_messages = nullptr;
using FourR_t = U(__fastcall*)(U, U, U, U);
FourR_t o_fires = nullptr;
using TenR_t = U(__fastcall*)(U, U, U, U, U, U, U, U, U, U);
TenR_t o_generate_fish = nullptr;
const volatile uint8_t* g_is_host = nullptr;

enum Kind { kMessageCount, kRequestCount, kFireCount, kFishType, kForeign, kEarly, kSlot, kItem, kSpawnFishType, kOffset,
            kXmlDepth, kPeerMemory, kHttpPath, kServerFile, kKinds };
const char* const kWhat[kKinds] = {"more messages in one blob than any client sends",
                                   "more requests in one message than any client sends",
                                   "vehicle fire list longer than its data",
                                   "fish event with a fish type past the game's table (from the host)",
                                   "server-to-client message sent by a client",
                                   "request or spawn before the handshake",
                                   "inventory event with a slot past the character's (from the host)",
                                   "item with a type past the game's items (from the host)",
                                   "fish spawn with a type past the game's table (from the host)",
                                   "vehicle or object offset that isn't a finite position (from the host)",
                                   "XML nested deeper than the stack holds",
                                   "message piece while the peer already holds the most a peer may",
                                   "Lua HTTP request path too long or with a line break (cut)",
                                   "server mod file the player doesn't take (a shader or a device name)"};
std::atomic<uint64_t> g_count[kKinds];
std::atomic<DWORD> g_last_log{0};

void note(Kind k)
{
    const uint64_t n = g_count[k].fetch_add(1, std::memory_order_relaxed) + 1;
    const DWORD now = GetTickCount(), last = g_last_log.load(std::memory_order_relaxed);
    // at most one line a second for all kinds together, with the running count
    if (n == 1 || now - last >= 1000) {
        g_last_log.store(now, std::memory_order_relaxed);
        swlog("read limits: refused a %s (%llu so far)", kWhat[k], static_cast<unsigned long long>(n));
    }
}

bool reading(const uint8_t* s) { return s && s[kWriting] == 0; }
const uint8_t* cursor(const uint8_t* s)
{
    const uint8_t* c;
    memcpy(&c, s + kCursor, sizeof c);
    return c;
}
uint32_t left(const uint8_t* s) { return u32_at(s + kLeft); }
void empty(uint8_t* s)
{
    const uint32_t none = 0;
    memcpy(s + kLeft, &none, sizeof none);
}

bool hosting() { return dedicated_server() || (g_is_host && *g_is_host); }

thread_local const uint8_t* tl_client_record = nullptr;
bool before_handshake()
{
    return tl_client_record && u32_at(tl_client_record + g_record_state) == 0;
}

void __fastcall messages_detour(U ring, U stream, U a3, U a4)
{
    uint8_t* s = reinterpret_cast<uint8_t*>(stream);
    const bool from_client = reading(s) && hosting() && ring;
    if (from_client && !count_ok(cursor(s), left(s), kMaxMessages)) {
        empty(s);
        note(kMessageCount);
    }
    const uint8_t* outer = tl_client_record;
    if (from_client) tl_client_record = reinterpret_cast<const uint8_t*>(ring) - g_record_queue;
    o_messages(ring, stream, a3, a4);
    tl_client_record = outer;
}

struct ServerMessage {
    const char* name;
    uint32_t since;
};
constexpr ServerMessage kServerMessages[] = {{"update", 0}, {"connected_players", 0}, {"set_vehicle_data", 0},
                                             {"use_workbench", 0}, {"mod_file_download", 0}, {"handshake", 0},
                                             {"fail_handshake", 0}, {"transform_stream", kGameBuild_1_15_28}};
constexpr size_t kServerMessageCount = sizeof(kServerMessages) / sizeof(kServerMessages[0]);
Two_t o_server_message[kServerMessageCount] = {};
template <size_t I> void __fastcall server_message_detour(U message, U stream)
{
    uint8_t* s = reinterpret_cast<uint8_t*>(stream);
    if (tl_client_record && reading(s)) {
        empty(s);
        note(kForeign);
        return;
    }
    o_server_message[I](message, stream);
}
template <size_t... I> constexpr std::array<void*, sizeof...(I)> server_message_detours(std::index_sequence<I...>)
{
    return {reinterpret_cast<void*>(&server_message_detour<I>)...};
}

Two_t o_spawn_message = nullptr;
void __fastcall spawn_message_detour(U message, U stream)
{
    uint8_t* s = reinterpret_cast<uint8_t*>(stream);
    if (reading(s) && before_handshake()) {
        empty(s);
        note(kEarly);
        return;
    }
    o_spawn_message(message, stream);
}

void __fastcall request_message_detour(U message, U stream)
{
    uint8_t* s = reinterpret_cast<uint8_t*>(stream);
    if (reading(s) && before_handshake()) {
        empty(s);
        note(kEarly);
        return;
    }
    if (reading(s) && left(s) >= 6 && !count_ok(cursor(s) + 2, left(s) - 2, kMaxRequests)) {
        empty(s);
        note(kRequestCount);
    }
    o_requests(message, stream);
}

U __fastcall fires_detour(U owner, U a2, U serializer, U a4)
{
    const uint8_t* ser = reinterpret_cast<const uint8_t*>(serializer);
    if (ser && u32_at(ser + kSerMode) == 1 && ser[kSerWriting] == 0) {
        uint8_t* s;
        memcpy(&s, ser + kSerStream, sizeof s);
        if (reading(s) && !fire_count_ok(cursor(s), left(s))) {
            empty(s);
            note(kFireCount);
        }
    }
    return o_fires(owner, a2, serializer, a4);
}

U __fastcall generate_fish_detour(U a1, U a2, U a3, U a4, U a5, U a6, U a7, U a8, U a9, U type)
{
    if (uint32_t(type) >= kFishTypes) {
        note(kFishType);
        return 0;
    }
    return o_generate_fish(a1, a2, a3, a4, a5, a6, a7, a8, a9, type);
}

using TwelveV_t = void(__fastcall*)(U, U, U, U, U, U, U, U, U, U, U, U);
TwelveV_t o_vehicle_inventory = nullptr;
void __fastcall vehicle_inventory_detour(U a1, U a2, U a3, U a4, U a5, U a6, U a7, U slot, U a9, U a10, U a11, U a12)
{
    if (uint32_t(slot) >= kSlots) {
        note(kSlot);
        return;
    }
    o_vehicle_inventory(a1, a2, a3, a4, a5, a6, a7, slot, a9, a10, a11, a12);
}

using NineR_t = U(__fastcall*)(U, U, U, U, U, U, U, U, U);
NineR_t o_set_item = nullptr;
U __fastcall set_item_detour(U a1, U a2, U a3, U a4, U a5, U a6, U slot, U item, U a9)
{
    if (item && u32_at(reinterpret_cast<const uint8_t*>(item)) > kItemTypeMax) {
        const uint32_t none = 0; // an empty item, as the slot holds after a discard
        memcpy(reinterpret_cast<uint8_t*>(item), &none, sizeof none);
        note(kItem);
    }
    return o_set_item(a1, a2, a3, a4, a5, a6, slot, item, a9);
}

using SixV_t = void(__fastcall*)(U, U, U, U, U, U);
SixV_t o_spawn_fish = nullptr;
void __fastcall spawn_fish_detour(U fish, U type, U a3, U a4, U a5, U a6)
{
    if (uint32_t(type) >= kFishTypes) {
        note(kSpawnFishType);
        return;
    }
    o_spawn_fish(fish, type, a3, a4, a5, a6);
}

bool offset_ok(U matrix)
{
    if (!matrix) return false;
    const uint8_t* m = reinterpret_cast<const uint8_t*>(matrix);
    for (int i = 0; i < 16; ++i) {
        double v;
        memcpy(&v, m + 8 * i, sizeof v);
        if (!std::isfinite(v) || (i >= 12 && i < 15 && std::fabs(v) > 1e8)) return false;
    }
    return true;
}
using FiveV_t = void(__fastcall*)(U, U, U, U, U);
FiveV_t o_offset_vehicle = nullptr, o_offset_object = nullptr;
void __fastcall offset_vehicle_detour(U a1, U a2, U a3, U a4, U matrix)
{
    if (!offset_ok(matrix)) {
        note(kOffset);
        return;
    }
    o_offset_vehicle(a1, a2, a3, a4, matrix);
}
void __fastcall offset_object_detour(U a1, U a2, U a3, U a4, U matrix)
{
    if (!offset_ok(matrix)) {
        note(kOffset);
        return;
    }
    o_offset_object(a1, a2, a3, a4, matrix);
}

// Not noexcept: rapidxml's parse error is thrown through this frame to the game's catch.
using XmlR_t = U(__fastcall*)(U, U);
XmlR_t o_xml_element = nullptr;
U __fastcall xml_element_detour(U document, U text)
{
    ULONG_PTR low = 0, high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    const uintptr_t sp = reinterpret_cast<uintptr_t>(&low);
    if (text && low && sp > low && sp - low < kXmlStackLeft) {
        char** cursor = reinterpret_cast<char**>(text);
        if (char* p = *cursor) {
            while (*p) ++p; // the text's end: the parser's own "expected element name" follows
            *cursor = p;
            note(kXmlDepth);
        }
    }
    return o_xml_element(document, text);
}

// While the client handles its host's messages (main thread), the mod file whitelist also refuses shaders and device names.
thread_local bool tl_host_messages = false;
using FourV_t = void(__fastcall*)(U, U, U, U);
FourV_t o_client_messages = nullptr;
void __fastcall client_messages_detour(U a1, U a2, U a3, U a4)
{
    const bool outer = tl_host_messages;
    tl_host_messages = true;
    o_client_messages(a1, a2, a3, a4);
    tl_host_messages = outer;
}

using OneR_t = U(__fastcall*)(U);
OneR_t o_mod_file_types = nullptr;
U __fastcall mod_file_types_detour(U path)
{
    if (tl_host_messages && path) {
        const uint8_t* s = reinterpret_cast<const uint8_t*>(path);
        const char* data;
        memcpy(&data, s, sizeof data);
        if (server_file_refused(data, u32_at(s + 8))) {
            note(kServerFile);
            return 0;
        }
    }
    return o_mod_file_types(path);
}

bool install_server_files()
{
    if (GetPrivateProfileIntW(L"guard", L"limits", 1, settings_ini()) == 0) return true;
    const bool ok = hook_game(kModFileTypes, reinterpret_cast<void*>(&mod_file_types_detour), reinterpret_cast<void**>(&o_mod_file_types)) &&
                    hook_game(kClientMessages, reinterpret_cast<void*>(&client_messages_detour), reinterpret_cast<void**>(&o_client_messages));
    swlog("read limits: server mod files (no shaders, no device names) %s", ok ? "on" : "OFF");
    return ok;
}

// The request line's path from a Lua script: cut at the first CR / LF and at kMaxHttpPath (HTTP worker thread).
using HttpR_t = U(__fastcall*)(U, U, U, U);
HttpR_t o_http_request = nullptr;
U __fastcall http_request_detour(U context, U a2, U path, U a4)
{
    if (const char* p = reinterpret_cast<const char*>(path)) {
        const size_t n = http_path_keep(p, kMaxHttpPath);
        if (p[n]) {
            thread_local std::string cut;
            cut.assign(p, n);
            note(kHttpPath);
            return o_http_request(context, a2, reinterpret_cast<U>(cut.c_str()), a4);
        }
    }
    return o_http_request(context, a2, path, a4);
}

bool install_http()
{
    if (GetPrivateProfileIntW(L"guard", L"limits", 1, settings_ini()) == 0) return true;
    const bool ok = hook_game(kHttpRequest, reinterpret_cast<void*>(&http_request_detour), reinterpret_cast<void**>(&o_http_request));
    swlog("read limits: Lua HTTP request paths %s", ok ? "on" : "OFF");
    return ok;
}

// The channel the host's piece handler is reassembling (network thread; -1 otherwise).
thread_local int tl_channel = -1;
using SixR_t = U(__fastcall*)(U, U, U, U, U, U);
SixR_t o_host_piece = nullptr;
U __fastcall host_piece_detour(U a1, U a2, U channel, U piece, U len, U a6)
{
    const int outer = tl_channel;
    tl_channel = uint32_t(channel) < kChannels ? int(channel) : -1;
    const U r = o_host_piece(a1, a2, channel, piece, len, a6);
    tl_channel = outer;
    return r;
}

using FourRet_t = U(__fastcall*)(U, U, U, U);
FourRet_t o_reassemble = nullptr;
U __fastcall reassemble_detour(U state, U piece, U len, U out)
{
    if (tl_channel >= 0 && state && piece && uint32_t(len) >= 8) {
        const uint8_t* s = reinterpret_cast<const uint8_t*>(state);
        const uint8_t* pc = reinterpret_cast<const uint8_t*>(piece);
        const uint32_t index = u32_at(pc), total = u32_at(pc + 4);
        // a piece that starts a buffer: the first, or the next one expected with nothing received yet
        if (index == 0 || (index == u32_at(s + 0x14) && u32_at(s + 0x10) == 0)) {
            const uint8_t* states = s - size_t(tl_channel) * kChannelState;
            uint64_t held = 0;
            for (uint32_t c = 0; c < kChannels; ++c) {
                if (int(c) == tl_channel) continue;
                const uint8_t* other = states + size_t(c) * kChannelState;
                const void* buffer;
                memcpy(&buffer, other, sizeof buffer);
                if (buffer) held += u32_at(other + 8);
            }
            if (held + total > kPeerHeld) {
                note(kPeerMemory);
                return o_reassemble(state, piece, 0, out); // the game's short piece: reset, message dropped
            }
        }
    }
    return o_reassemble(state, piece, len, out);
}

bool install_reassembly()
{
    if (GetPrivateProfileIntW(L"guard", L"limits", 1, settings_ini()) == 0) return true;
    const bool ok = hook_game(kHostPiece, reinterpret_cast<void*>(&host_piece_detour), reinterpret_cast<void**>(&o_host_piece)) &&
                    hook_game(kReassemble, reinterpret_cast<void*>(&reassemble_detour), reinterpret_cast<void**>(&o_reassemble));
    swlog("read limits: message memory per peer %s", ok ? "on" : "OFF");
    return ok;
}

bool install_xml()
{
    if (GetPrivateProfileIntW(L"guard", L"limits", 1, settings_ini()) == 0) return true;
    const bool ok = hook_game(kXmlElement, reinterpret_cast<void*>(&xml_element_detour), reinterpret_cast<void**>(&o_xml_element));
    swlog("read limits: XML depth %s", ok ? "on" : "OFF");
    return ok;
}

bool install_events()
{
    if (GetPrivateProfileIntW(L"guard", L"limits", 1, settings_ini()) == 0) return true;
    const uintptr_t fn = game_live(kGenerateFish);
    const bool bound_known = game_live_if_mapped(kLoadFish) != 0; // its signature covers the 0x43 immediate
    const bool ok = fn && bound_known &&
                    hook_address(fn, reinterpret_cast<void*>(&generate_fish_detour), reinterpret_cast<void**>(&o_generate_fish));
    swlog("read limits: host fish events %s", ok ? "on" : "OFF (the fish table's size isn't the known one)");
    const bool fish = bound_known && hook_game(kSpawnFish, reinterpret_cast<void*>(&spawn_fish_detour), reinterpret_cast<void**>(&o_spawn_fish));
    // The vehicle inventory applier: 1.15.28's port data doesn't pair it (0 there, off without a fault).
    const uintptr_t inventory = game_live_if_mapped(kVehicleInventoryEvent);
    const bool slots = inventory && hook_address(inventory, reinterpret_cast<void*>(&vehicle_inventory_detour),
                                                 reinterpret_cast<void**>(&o_vehicle_inventory));
    const bool items = hook_game(kSetInventoryItem, reinterpret_cast<void*>(&set_item_detour), reinterpret_cast<void**>(&o_set_item));
    const bool offsets = hook_game(kOffsetVehicle, reinterpret_cast<void*>(&offset_vehicle_detour), reinterpret_cast<void**>(&o_offset_vehicle)) &&
                         hook_game(kOffsetObject, reinterpret_cast<void*>(&offset_object_detour), reinterpret_cast<void**>(&o_offset_object));
    swlog("read limits: host events: fish spawns %s, inventory slots %s, item types %s, offsets %s", fish ? "on" : "OFF",
          slots ? "on" : inventory ? "OFF" : "off (the applier isn't known on this build)", items ? "on" : "OFF",
          offsets ? "on" : "OFF");
    return ok && fish && (slots || !inventory) && items && offsets;
}

bool install()
{
    if (GetPrivateProfileIntW(L"guard", L"limits", 1, settings_ini()) == 0) {
        swlog("read limits: off ([guard] limits=0)");
        return true;
    }
    g_is_host = reinterpret_cast<const volatile uint8_t*>(game_live_if_mapped(kIsHost));
    // The player record's received queue and state: which client's blob is being parsed (the message count wrap below).
    g_record_queue = uint32_t(game_field("player", kRecordQueue));
    g_record_state = uint32_t(game_field("player", kRecordState));
    const bool records = g_record_queue && g_record_state;
    if (!records) swlog("read limits: the player records' layout isn't known on this build; message counts off");
    const bool counts = records && (dedicated_server() || g_is_host) &&
                        hook_game_wrap(kMessages, reinterpret_cast<void*>(&messages_detour), reinterpret_cast<void**>(&o_messages));
    const bool requests = hook_game(kRequestMessage, reinterpret_cast<void*>(&request_message_detour), reinterpret_cast<void**>(&o_requests));
    // The dedicated server's own compile (its name formatting is inlined differently; arguments, serializer fields and
    // the per-entry allocation checked the same in its code).
    const uintptr_t fire_list = dedicated_server() ? game_live_server_native(0x6afb8253, 0x1403a1940) : game_live(kFireList);
    const bool fires = fire_list && hook_address(fire_list, reinterpret_cast<void*>(&fires_detour), reinterpret_cast<void**>(&o_fires));
    // Hosts: what a client's blob may make the host parse (needs the factory wrap above, which marks a client's blob).
    bool foreign = false, early = false;
    if (counts) {
        static const std::array<void*, kServerMessageCount> detours =
            server_message_detours(std::make_index_sequence<kServerMessageCount>{});
        int hooked = 0;
        for (size_t i = 0; i < kServerMessageCount; ++i) {
            const ServerMessage& m = kServerMessages[i];
            const uintptr_t vt = native_find_vtable((std::string("c_network_message_server_to_client_") + m.name).c_str());
            const uintptr_t fn = vt ? *reinterpret_cast<const uintptr_t*>(vt) : 0;
            if (fn && hook_address(fn, detours[i], reinterpret_cast<void**>(&o_server_message[i])))
                ++hooked;
            else if (!vt && game_build() < m.since)
                ++hooked; // a class this build doesn't have yet
            else
                swlog("read limits: server-to-client message %s not found; a client can still make the host parse it",
                      m.name);
        }
        foreign = hooked == int(kServerMessageCount);
        early = requests && hook_game(kSpawnMessage, reinterpret_cast<void*>(&spawn_message_detour),
                                      reinterpret_cast<void**>(&o_spawn_message));
    }
    swlog("read limits: message counts %s, request counts %s, vehicle fires %s, server-only messages from clients %s, "
          "early requests and spawns %s",
          counts ? "on" : "OFF", requests ? "on" : "OFF", fires ? "on" : "OFF", foreign ? "on" : "OFF", early ? "on" : "OFF");
    return counts && requests && fires && foreign && early;
}

HookRegistrar reg{{"read limits (received messages)", /*needs_known_build=*/true, &install}};
HookRegistrar reg_events{{"read limits (host events)", /*needs_known_build=*/true, &install_events, HookSide::client}};
HookRegistrar reg_xml{{"read limits (XML depth)", /*needs_known_build=*/true, &install_xml}};
HookRegistrar reg_reassembly{{"read limits (message memory per peer)", /*needs_known_build=*/true, &install_reassembly}};
HookRegistrar reg_http{{"read limits (Lua HTTP requests)", /*needs_known_build=*/true, &install_http}};
HookRegistrar reg_server_files{{"read limits (server mod files)", /*needs_known_build=*/true, &install_server_files, HookSide::client}};

} // namespace
