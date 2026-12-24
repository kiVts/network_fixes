#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace join_buffer {

constexpr uint32_t kSize = 0xf00000;  // the game's stream buffer size
constexpr uint32_t kMinSize = 0x100000; // the game halves down to this when an allocation fails
constexpr uint32_t kVersion = 5;      // the object writer's version argument

#pragma pack(push, 1)
struct Holder; // forward
struct Stream { // 0x18, sized new
    Holder* holder;
    uint8_t* pos;
    uint32_t left;
    uint8_t write, pad[3];
};
struct Holder {
    uint8_t* buf;
    uint32_t n, pad0;
    Stream* stream;
    void* doc;
    uint32_t x;
    uint8_t flag, pad1[3];
};
struct Buf { // the game's byte buffer {ptr, u32 size}: _aligned_malloc'd, owned
    uint8_t* ptr;
    uint32_t size, pad;
};
#pragma pack(pop)
static_assert(sizeof(Stream) == 0x18 && offsetof(Stream, pos) == 8 && offsetof(Stream, left) == 0x10 && offsetof(Stream, write) == 0x14);
static_assert(sizeof(Holder) == 0x28 && offsetof(Holder, stream) == 0x10 && offsetof(Holder, doc) == 0x18 && offsetof(Holder, x) == 0x20 &&
              offsetof(Holder, flag) == 0x24);

// The game's functions (or a test's).
struct Ops {
    void* (*amalloc)(size_t size, size_t align) = nullptr;
    void (*afree)(void* p) = nullptr;
    void* (*sized_new)(size_t size) = nullptr;
    void (*sized_delete)(void* p, size_t size) = nullptr;
    void (*write)(Holder* h, const uint32_t* version, void* doc, uint64_t unused, uint64_t object) = nullptr;
    void (*text)(Holder* h, Buf* out) = nullptr;
    void (*doc_reset)(void** doc, uint64_t zero) = nullptr;
};

inline bool all_zero(const uint8_t* p, size_t n)
{
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        memcpy(&v, p + i, 8);
        if (v) return false;
    }
    for (; i < n; i++)
        if (p[i]) return false;
    return true;
}

inline bool same(const Buf& a, const Buf& b)
{
    return a.size == b.size && (a.size == 0 || (a.ptr && b.ptr && memcmp(a.ptr, b.ptr, a.size) == 0));
}

// Is the k-th object write (0-based, per session) one the game also writes itself for a comparison?
inline bool check_this(uint64_t k, uint64_t first, uint64_t every)
{
    return k < first || (every && (k - first) % every == every - 1);
}

// One snapshot's buffer, on the thread that writes the snapshot.
struct Reuse {
    const Ops* ops = nullptr;
    uint8_t* buf = nullptr;
    uint32_t size = 0;
    bool broken = false;   // a writer replaced or dropped the holder's buffer: never reuse in this session again
    uint32_t last_used = 0; // the last object's bytes (for the tests / logs)

    bool ensure()
    {
        if (buf) return true;
        if (broken || !ops || !ops->amalloc) return false;
        for (uint32_t s = kSize; s >= kMinSize; s >>= 1)
            if ((buf = static_cast<uint8_t*>(ops->amalloc(s, 0x10)))) {
                size = s; // >= 1 MB: the process heap gives blocks this big as fresh (zero) pages, as it did the game
                return true;
            }
        return false;
    }

    // The object writer's steps over the kept buffer. false: not written (no buffer); the caller runs the game's own.
    bool write(uint64_t object, Buf* out)
    {
        if (!ensure()) return false;
        Holder h{};
        h.buf = buf;
        h.n = size;
        h.x = 1;
        h.flag = 1;
        auto* s = static_cast<Stream*>(ops->sized_new(sizeof(Stream)));
        s->holder = &h;
        s->pos = buf;
        s->left = size;
        s->write = h.flag;
        s->pad[0] = s->pad[1] = s->pad[2] = 0;
        h.stream = s;
        const uint32_t version = kVersion;
        ops->write(&h, &version, nullptr, 0, object); // x = 1: the game passes no document
        ops->text(&h, out);
        uint64_t used = 0;
        if (h.stream && h.stream->pos >= buf && h.stream->pos <= buf + size) used = uint64_t(h.stream->pos - buf);
        else used = size; // unknown: zero it all
        ops->doc_reset(&h.doc, 0);
        if (h.stream) ops->sized_delete(h.stream, sizeof(Stream));
        h.stream = nullptr;
        if (h.buf != buf || h.n != size) {
            // Not the game's own flow any more: free what the holder now owns as the game would, leave ours alone
            // (it may be gone) and stop reusing.
            if (h.n && h.buf && h.buf != buf) ops->afree(h.buf);
            buf = nullptr;
            size = 0;
            broken = true;
            return true;
        }
        last_used = uint32_t(used);
        memset(buf, 0, size_t(used)); // back to what a fresh block reads
        return true;
    }

    // End of the snapshot: the buffer goes back to the heap.
    void release()
    {
        if (buf && ops && ops->afree) ops->afree(buf);
        buf = nullptr;
        size = 0;
    }
};

} // namespace join_buffer
