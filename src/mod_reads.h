#pragma once
#include "mod_cache.h"

#include <windows.h>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace mod_reads {

struct Stamp {
    uint64_t size = 0, written = 0;
    bool operator==(const Stamp& o) const { return size == o.size && written == o.written; }
};

inline bool stamp_of(const wchar_t* path, Stamp& out)
{
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &a) || (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
    out.size = uint64_t(a.nFileSizeHigh) << 32 | a.nFileSizeLow;
    out.written = uint64_t(a.ftLastWriteTime.dwHighDateTime) << 32 | a.ftLastWriteTime.dwLowDateTime;
    return true;
}

// The game's path (slashes, sometimes doubled) and the worker's (backslashes) as one key. Only ASCII case is folded: two
// names that differ in another letter's case are two entries, never one.
inline std::wstring key_of(const wchar_t* path)
{
    std::wstring k;
    for (const wchar_t* p = path; *p; p++) {
        const wchar_t c = *p == L'\\' ? L'/' : *p >= L'A' && *p <= L'Z' ? wchar_t(*p + 32) : *p;
        if (c == L'/' && k.size() > 1 && k.back() == L'/') continue; // a leading double slash (a network path) stays
        k += c;
    }
    return k;
}

inline bool widen(const char* utf8, std::wstring& out)
{
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, nullptr, 0);
    if (n <= 1) return false;
    out.resize(size_t(n));
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, out.data(), n);
    out.resize(size_t(n) - 1);
    return true;
}

struct File {
    Stamp stamp;
    std::vector<uint8_t> bytes;
    mod_cache::Hash hash{};
};

// The buffer a file was just handed out in, so the packing that follows needn't hash it again. Every read of a mod
// download starts by forgetting it and it answers once: the game frees the buffer after packing, and the next file's may
// lie at the same address with the same size.
class HandedOut {
public:
    void forget() { ptr_ = nullptr; }
    void gave(const uint8_t* ptr, uint32_t size, const mod_cache::Hash& hash) { ptr_ = ptr, size_ = size, hash_ = hash; }
    bool take(const uint8_t* ptr, uint32_t size, mod_cache::Hash& hash)
    {
        const bool same = ptr_ && ptr == ptr_ && size == size_;
        if (same) hash = hash_;
        ptr_ = nullptr;
        return same;
    }

private:
    const uint8_t* ptr_ = nullptr;
    uint32_t size_ = 0;
    mod_cache::Hash hash_{};
};

// Filled by the prewarm worker and by the update thread's own reads, used by the update thread.
class Store {
public:
    explicit Store(uint64_t cap) : cap_(cap) {}
    void set_cap(uint64_t cap) { std::lock_guard l(mu_); cap_ = cap; }
    std::shared_ptr<const File> find(const std::wstring& key, const Stamp& now)
    {
        std::lock_guard l(mu_);
        const auto it = files_.find(key);
        if (it == files_.end()) return nullptr;
        if (it->second->stamp == now) return it->second;
        bytes_ -= it->second->bytes.size(); // changed on disk: the old bytes are of no use
        files_.erase(it);
        return nullptr;
    }
    bool put(const std::wstring& key, File&& f)
    {
        if (f.bytes.size() != f.stamp.size) return false; // changed while it was read
        std::lock_guard l(mu_);
        const auto it = files_.find(key);
        const uint64_t old = it == files_.end() ? 0 : it->second->bytes.size();
        if (bytes_ - old + f.bytes.size() > cap_) return false; // full: read from disk as before
        bytes_ += f.bytes.size() - old;
        files_[key] = std::make_shared<const File>(std::move(f));
        return true;
    }
    void clear() { std::lock_guard l(mu_); files_.clear(); bytes_ = 0; }
    uint64_t bytes() { std::lock_guard l(mu_); return bytes_; }
    size_t count() { std::lock_guard l(mu_); return files_.size(); }

private:
    std::mutex mu_;
    std::map<std::wstring, std::shared_ptr<const File>> files_;
    uint64_t bytes_ = 0, cap_;
};

} // namespace mod_reads
