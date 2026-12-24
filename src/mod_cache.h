// Server mod cache: the pure parts (wire format, markers, the stream splice). mod_cache.cpp does the rest.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace mod_cache {

constexpr int kChannel = 13;
constexpr uint32_t kMagic = 0x434d5753; // "SWMC"
constexpr uint8_t kVersion = 1;
constexpr uint8_t kHello = 1, kKey = 2, kManifest = 3;
// Lanes: extra Steam connections (virtual port kLanePort) that carry a joiner's missing mod files, several at once (one
// Steam relay connection delivers ~800 KB/s). Client -> host: request / cancel {header, key, u32 n, hashes}; host ->
// client: chunk {header, hash, u32 packed size, u32 offset, bytes} / missing {header, hash}.
constexpr uint8_t kLaneRequest = 4, kLaneCancel = 5, kLaneChunk = 6, kLaneMissing = 7;
constexpr int kLanePort = 7313;
constexpr uint32_t kChunk = 256 * 1024;
constexpr size_t kHashSize = 16;
constexpr uint32_t kMaxManifest = 32768;  // files one server's cache lists (a manifest of 512 KB)
constexpr uint32_t kMinReplaced = 256;    // a file's data smaller than this goes as it is
constexpr uint32_t kMaxFile = 512u << 20; // the game's own limit is far below this; anything bigger is wrong

using Hash = std::array<uint8_t, kHashSize>;
using Key = std::array<uint8_t, 16>;

#pragma pack(push, 1)
struct Header {
    uint32_t magic;
    uint8_t version, type;
    uint16_t reserved;
};
// What the host writes into a file's data in place of it: {u32 0 (the game's raw size: an empty file to a game that
// doesn't know this), magic, version, flags, size of the data it stands for, the data's hash}.
struct Marker {
    uint32_t zero;
    uint32_t magic;
    uint8_t version, flags;
    uint16_t reserved;
    uint32_t size;
    uint8_t hash[kHashSize];
};
#pragma pack(pop)
static_assert(sizeof(Header) == 8);
static_assert(sizeof(Marker) == 32);

inline std::string hex(const uint8_t* p, size_t n)
{
    static const char* d = "0123456789abcdef";
    std::string s(n * 2, '0');
    for (size_t i = 0; i < n; i++) s[2 * i] = d[p[i] >> 4], s[2 * i + 1] = d[p[i] & 15];
    return s;
}

inline bool unhex(const std::string& s, uint8_t* out, size_t n)
{
    if (s.size() != n * 2) return false;
    auto v = [](char c) -> int {
        return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    };
    for (size_t i = 0; i < n; i++) {
        const int a = v(s[2 * i]), b = v(s[2 * i + 1]);
        if (a < 0 || b < 0) return false;
        out[i] = uint8_t(a * 16 + b);
    }
    return true;
}

inline uint8_t message_type(const uint8_t* data, size_t size);
inline std::vector<uint8_t> manifest_message(const Key& key, const std::vector<Hash>& hashes);
inline bool read_manifest(const uint8_t* data, size_t size, Key& key, std::vector<Hash>& hashes);

inline std::vector<uint8_t> hello()
{
    const Header h{kMagic, kVersion, kHello, 0};
    return {reinterpret_cast<const uint8_t*>(&h), reinterpret_cast<const uint8_t*>(&h) + sizeof h};
}

// {header, key, u32 n, n Steam Workshop item ids}: the ids are the server's mods that are Workshop items (a client can get
// them from Steam instead of the host). A client of the first version reads the key and ignores the rest.
inline std::vector<uint8_t> key_message(const Key& key, const std::vector<uint64_t>& workshop = {})
{
    const uint32_t n = uint32_t(std::min<size_t>(workshop.size(), 4096));
    std::vector<uint8_t> out(sizeof(Header) + key.size() + 4 + size_t(n) * 8);
    const Header h{kMagic, kVersion, kKey, 0};
    memcpy(out.data(), &h, sizeof h);
    memcpy(out.data() + sizeof h, key.data(), key.size());
    memcpy(out.data() + sizeof h + key.size(), &n, 4);
    if (n) memcpy(out.data() + sizeof h + key.size() + 4, workshop.data(), size_t(n) * 8);
    return out;
}

struct FileEntry {
    Hash hash;
    uint32_t raw_size;
};

// The rest of a key message after the Workshop list: {u16 lane port, u8 lanes, u8 0, token[16], u32 n, n {hash, u32 raw
// size}}: the host's lanes, the token a lane shows in its requests (in the key's place), and every mod file it would send
// (a client asks for what it doesn't have). A key without it: no lanes.
inline void append_offer(std::vector<uint8_t>& key_msg, uint16_t port, uint8_t lanes, const Key& token, const std::vector<FileEntry>& files)
{
    const uint32_t n = uint32_t(std::min<size_t>(files.size(), kMaxManifest));
    const size_t at = key_msg.size();
    key_msg.resize(at + 24 + size_t(n) * (kHashSize + 4));
    uint8_t* p = key_msg.data() + at;
    memcpy(p, &port, 2), p[2] = lanes, p[3] = 0, memcpy(p + 4, token.data(), 16), memcpy(p + 20, &n, 4), p += 24;
    for (uint32_t i = 0; i < n; i++, p += kHashSize + 4) memcpy(p, files[i].hash.data(), kHashSize), memcpy(p + kHashSize, &files[i].raw_size, 4);
}

inline bool read_offer(const uint8_t* data, size_t size, uint16_t& port, uint8_t& lanes, Key& token, std::vector<FileEntry>& files)
{
    port = 0, lanes = 0;
    files.clear();
    size_t at = sizeof(Header) + sizeof(Key);
    if (message_type(data, size) != kKey || size < at + 4) return false;
    uint32_t nw = 0;
    memcpy(&nw, data + at, 4);
    if (nw > 4096 || size - at - 4 < size_t(nw) * 8) return false;
    at += 4 + size_t(nw) * 8;
    if (size == at) return true; // no offer
    if (size - at < 24) return false;
    uint32_t n = 0;
    memcpy(&port, data + at, 2), lanes = data[at + 2], memcpy(token.data(), data + at + 4, 16), memcpy(&n, data + at + 20, 4);
    at += 24;
    if (n > kMaxManifest || size - at < size_t(n) * (kHashSize + 4)) return false;
    files.resize(n);
    for (uint32_t i = 0; i < n; i++, at += kHashSize + 4) memcpy(files[i].hash.data(), data + at, kHashSize), memcpy(&files[i].raw_size, data + at + kHashSize, 4);
    return true;
}

// request / cancel: the manifest's layout under another type
inline std::vector<uint8_t> hash_list_message(uint8_t type, const Key& key, const std::vector<Hash>& hashes)
{
    std::vector<uint8_t> out = manifest_message(key, hashes);
    out[5] = type;
    return out;
}
inline bool read_hash_list(uint8_t type, const uint8_t* data, size_t size, Key& key, std::vector<Hash>& hashes)
{
    if (message_type(data, size) != type || size < 6) return false;
    std::vector<uint8_t> copy(data, data + size);
    copy[5] = kManifest;
    return read_manifest(copy.data(), copy.size(), key, hashes);
}

#pragma pack(push, 1)
struct ChunkHeader {
    Header h;
    uint8_t hash[kHashSize];
    uint32_t total, offset;
};
#pragma pack(pop)
static_assert(sizeof(ChunkHeader) == 32);

// A received chunk: where it goes. False for anything that isn't one or doesn't fit its total.
inline bool read_chunk(const uint8_t* data, size_t size, Hash& hash, uint32_t& total, uint32_t& offset, const uint8_t*& bytes, uint32_t& n)
{
    ChunkHeader c{};
    if (message_type(data, size) != kLaneChunk || size < sizeof c) return false;
    memcpy(&c, data, sizeof c);
    n = uint32_t(size - sizeof c);
    if (c.total == 0 || c.total > kMaxFile || c.offset > c.total || n > c.total - c.offset) return false;
    memcpy(hash.data(), c.hash, kHashSize);
    total = c.total, offset = c.offset, bytes = data + sizeof c;
    return true;
}

inline std::vector<uint8_t> chunk_message(const Hash& hash, uint32_t total, uint32_t offset, const uint8_t* bytes, uint32_t n)
{
    std::vector<uint8_t> out(sizeof(ChunkHeader) + n);
    ChunkHeader c{{kMagic, kVersion, kLaneChunk, 0}, {}, total, offset};
    memcpy(c.hash, hash.data(), kHashSize);
    memcpy(out.data(), &c, sizeof c);
    if (n) memcpy(out.data() + sizeof c, bytes, n);
    return out;
}

inline bool read_workshop(const uint8_t* data, size_t size, std::vector<uint64_t>& ids)
{
    ids.clear();
    const size_t at = sizeof(Header) + sizeof(Key);
    if (message_type(data, size) != kKey || size < at + 4) return size >= at; // the first version's key: no list
    uint32_t n = 0;
    memcpy(&n, data + at, 4);
    if (n > 4096 || size - at - 4 < size_t(n) * 8) return false;
    ids.resize(n);
    if (n) memcpy(ids.data(), data + at + 4, size_t(n) * 8);
    return true;
}

// A Steam Workshop item id from a mod's folder (".../workshop/content/573090/<id>"), or 0.
inline uint64_t workshop_id(const std::string& path)
{
    const std::string app = "573090";
    for (size_t at = path.find(app); at != std::string::npos; at = path.find(app, at + 1)) {
        size_t i = at + app.size();
        if (at == 0 || (path[at - 1] != '/' && path[at - 1] != '\\') || i >= path.size() || (path[i] != '/' && path[i] != '\\'))
            continue;
        uint64_t id = 0;
        size_t digits = 0;
        for (++i; i < path.size() && path[i] >= '0' && path[i] <= '9' && digits < 20; ++i, ++digits) id = id * 10 + uint64_t(path[i] - '0');
        if (digits && (i == path.size() || path[i] == '/' || path[i] == '\\')) return id;
    }
    return 0;
}

inline uint32_t pack_capacity(uint32_t n)
{
    const uint32_t a = n + (n / 0x7c00) * 5 + 0x85, b = uint32_t(n * 0x6e) / 100 + 0x80;
    return b <= a ? a : b;
}

inline bool sent_extension(const std::string& name)
{
    const size_t dot = name.rfind('.');
    if (dot == std::string::npos) return false;
    const std::string e = name.substr(dot);
    for (const char* x : {".xml", ".phys", ".mesh", ".png", ".txtr", ".txt", ".ogg", ".anim", ".bin", ".glslh", ".glslv", ".glslf"})
        if (e == x) return true;
    return false;
}

inline uint32_t compress_bound(uint32_t n)
{
    const uint32_t a = n + (n / 0x7c00) * 5 + 0x85, b = uint32_t(n * 0x6eu) / 100 + 0x80; // 32-bit, as the game
    return b <= a ? a : b;
}

// {header, key, u32 count, count hashes}: the files this PC keeps for the server with that key.
inline std::vector<uint8_t> manifest_message(const Key& key, const std::vector<Hash>& hashes)
{
    const uint32_t n = uint32_t(std::min<size_t>(hashes.size(), kMaxManifest));
    std::vector<uint8_t> out(sizeof(Header) + key.size() + 4 + size_t(n) * kHashSize);
    const Header h{kMagic, kVersion, kManifest, 0};
    uint8_t* p = out.data();
    memcpy(p, &h, sizeof h), p += sizeof h;
    memcpy(p, key.data(), key.size()), p += key.size();
    memcpy(p, &n, 4), p += 4;
    for (uint32_t i = 0; i < n; i++) memcpy(p + size_t(i) * kHashSize, hashes[i].data(), kHashSize);
    return out;
}

// A message on kChannel: its type (0 when it isn't one this version reads).
inline uint8_t message_type(const uint8_t* data, size_t size)
{
    Header h{};
    if (!data || size < sizeof h) return 0;
    memcpy(&h, data, sizeof h);
    if (h.magic != kMagic || h.version < 1) return 0; // a later version keeps version 1's messages readable
    return h.type;
}

inline bool read_key(const uint8_t* data, size_t size, Key& key)
{
    if (message_type(data, size) != kKey || size < sizeof(Header) + key.size()) return false;
    memcpy(key.data(), data + sizeof(Header), key.size());
    return true;
}

inline bool read_manifest(const uint8_t* data, size_t size, Key& key, std::vector<Hash>& hashes)
{
    if (message_type(data, size) != kManifest || size < sizeof(Header) + key.size() + 4) return false;
    const uint8_t* p = data + sizeof(Header);
    memcpy(key.data(), p, key.size()), p += key.size();
    uint32_t n = 0;
    memcpy(&n, p, 4), p += 4;
    if (n > kMaxManifest || size - size_t(p - data) < size_t(n) * kHashSize) return false;
    hashes.resize(n);
    for (uint32_t i = 0; i < n; i++) memcpy(hashes[i].data(), p + size_t(i) * kHashSize, kHashSize);
    return true;
}

inline Marker make_marker(const Hash& hash, uint32_t size)
{
    Marker m{};
    m.magic = kMagic;
    m.version = kVersion;
    m.size = size;
    memcpy(m.hash, hash.data(), kHashSize);
    return m;
}

// The data of a mod file message: a marker (the host left the file out: this PC has it), with what it stands for.
inline bool read_marker(const uint8_t* data, size_t size, Hash& hash, uint32_t& file_size)
{
    Marker m{};
    if (!data || size != sizeof m) return false;
    memcpy(&m, data, sizeof m);
    if (m.zero != 0 || m.magic != kMagic || m.version < 1 || m.size < kMinReplaced || m.size > kMaxFile) return false;
    memcpy(hash.data(), m.hash, kHashSize);
    file_size = m.size;
    return true;
}

// A mod file message as its serializer wrote it ends with its data: {u32 size, bytes}. The same message with other data:
// everything before that, then {u32 data size, data}. False when the serialized form doesn't end with `tail`.
inline bool splice(const uint8_t* ser, size_t ser_len, const uint8_t* tail, uint32_t tail_len, const uint8_t* data,
                   uint32_t data_len, std::vector<uint8_t>& out)
{
    if (!ser || ser_len < size_t(tail_len) + 4) return false;
    const size_t head = ser_len - tail_len - 4;
    uint32_t n = 0;
    memcpy(&n, ser + head, 4);
    if (n != tail_len || memcmp(ser + head + 4, tail, tail_len) != 0) return false;
    out.resize(head + 4 + data_len);
    memcpy(out.data(), ser, head);
    memcpy(out.data() + head, &data_len, 4);
    if (data_len) memcpy(out.data() + head + 4, data, data_len);
    return true;
}

} // namespace mod_cache
