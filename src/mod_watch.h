#pragma once
#include "mod_reads.h"

#include <windows.h>
#include <algorithm>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace mod_watch {

using mod_reads::Stamp;
using List = std::vector<WIN32_FIND_DATAW>; // one folder, as FindFirstFileW and FindNextFileW hand it out, "." and ".." too
constexpr size_t kMostFiles = 100000;

struct Content {
    std::unordered_map<std::wstring, std::shared_ptr<const List>> folders; // by mod_reads::key_of
    std::unordered_map<std::wstring, Stamp> files;
};

inline bool same(const Content& a, const Content& b)
{
    if (a.files != b.files || a.folders.size() != b.folders.size()) return false;
    for (const auto& [k, l] : a.folders) {
        const auto it = b.folders.find(k);
        if (it == b.folders.end() || it->second->size() != l->size()) return false;
        for (size_t i = 0; i < l->size(); i++) {
            const WIN32_FIND_DATAW &x = (*l)[i], &y = (*it->second)[i];
            if (x.dwFileAttributes != y.dwFileAttributes || wcscmp(x.cFileName, y.cFileName) != 0) return false;
        }
    }
    return true;
}

// false: something here isn't watched (a link to elsewhere) or can't be read.
inline bool read_folder(const std::wstring& dir, Content& out)
{
    WIN32_FIND_DATAW fd;
    const HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    auto list = std::make_shared<List>();
    std::vector<std::wstring> under;
    bool ok = true;
    do {
        list->push_back(fd);
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        const std::wstring path = dir + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ok = false;
        else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) under.push_back(path);
        else {
            Stamp s;
            ok = mod_reads::stamp_of(path.c_str(), s) && out.files.size() < kMostFiles;
            if (ok) out.files[mod_reads::key_of(path.c_str())] = s;
        }
    } while (ok && FindNextFileW(h, &fd));
    ok &= GetLastError() == ERROR_NO_MORE_FILES;
    FindClose(h);
    if (!ok) return false;
    out.folders[mod_reads::key_of(dir.c_str())] = std::move(list);
    for (const std::wstring& u : under)
        if (!read_folder(u, out)) return false;
    return true;
}

class Folders {
public:
    ~Folders() { want({}); round(); }

    // The mod folders in use from now on. Any thread; the worker's next round does the work.
    void want(std::vector<std::wstring> roots)
    {
        for (std::wstring& r : roots) { // the game's: slashes, sometimes one at the end
            for (wchar_t& c : r) if (c == L'/') c = L'\\';
            while (!r.empty() && r.back() == L'\\') r.pop_back();
        }
        std::lock_guard l(mu_);
        wanted_ = std::move(roots);
    }
    // The worker, every second or so; again: everything is listed anew, changed or not. Returns how many folders are answered from memory.
    size_t round(bool again = false)
    {
        std::vector<std::wstring> wanted;
        {
            std::lock_guard l(mu_);
            wanted = wanted_;
            std::erase_if(roots_, [&](const std::shared_ptr<Root>& r) {
                return std::none_of(wanted.begin(), wanted.end(), [&](const std::wstring& w) { return mod_reads::key_of(w.c_str()) == r->key; });
            });
        }
        for (const std::wstring& w : wanted) {
            const std::wstring key = mod_reads::key_of(w.c_str());
            if (find_root(key)) continue;
            auto r = std::make_shared<Root>();
            r->key = key, r->path = w;
            if (watchable(r->path))
                r->change = FindFirstChangeNotificationW(r->path.c_str(), TRUE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                                                         FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE);
            if (r->change != INVALID_HANDLE_VALUE) list(*r);
            std::lock_guard l(mu_);
            roots_.push_back(std::move(r)); // one that can't be watched stays without content: the disk is asked
        }
        std::vector<std::shared_ptr<Root>> all;
        {
            std::lock_guard l(mu_);
            all = roots_;
        }
        size_t held = 0;
        for (const auto& r : all) {
            if (r->change == INVALID_HANDLE_VALUE) continue;
            if (WaitForSingleObject(r->change, 0) == WAIT_OBJECT_0) {
                { // before the notification is armed again: content() looks at the notification first, then at this
                    std::lock_guard l(mu_);
                    r->content = nullptr;
                }
                changes_++;
                if (!FindNextChangeNotification(r->change)) continue;
                list(*r);
            } else if (again || !content_of(*r))
                list(*r);
            held += content_of(*r) != nullptr;
        }
        return held;
    }

    // The update thread. False / null: ask the disk.
    std::shared_ptr<const List> folder(const std::wstring& key)
    {
        const auto c = content(key);
        if (!c) return nullptr;
        const auto it = c->folders.find(key);
        return it == c->folders.end() ? nullptr : it->second;
    }
    bool file(const std::wstring& key, Stamp& out)
    {
        const auto c = content(key);
        if (!c) return false;
        const auto it = c->files.find(key);
        if (it == c->files.end()) return false;
        out = it->second;
        return true;
    }
    uint64_t changes() const { return changes_; } // the worker's

private:
    struct Root {
        std::wstring key, path;
        HANDLE change = INVALID_HANDLE_VALUE;
        std::shared_ptr<const Content> content; // null: not known (any more). mu_
        ~Root() { if (change != INVALID_HANDLE_VALUE) FindCloseChangeNotification(change); }
    };

    static bool watchable(const std::wstring& path)
    {
        // (Wine's notifications for a whole tree depend on the Linux side: the disk is asked there, as before.)
        if (GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version")) return false;
        if (path.size() < 3 || path[1] != L':' || path[2] != L'\\') return false;
        return GetDriveTypeW(path.substr(0, 3).c_str()) == DRIVE_FIXED;
    }
    void list(Root& r)
    {
        auto c = std::make_shared<Content>();
        std::shared_ptr<const Content> now;
        if (read_folder(r.path, *c)) now = std::move(c);
        std::lock_guard l(mu_);
        if (now && r.content && same(*now, *r.content)) return;
        r.content = std::move(now); // a change while it was listed has fired the notification: content() won't use it
    }
    std::shared_ptr<const Content> content_of(const Root& r)
    {
        std::lock_guard l(mu_);
        return r.content;
    }
    std::shared_ptr<Root> find_root(const std::wstring& key)
    {
        std::lock_guard l(mu_);
        for (const auto& r : roots_)
            if (key.size() >= r->key.size() && key.compare(0, r->key.size(), r->key) == 0 && (key.size() == r->key.size() || key[r->key.size()] == L'/'))
                return r;
        return nullptr;
    }
    std::shared_ptr<const Content> content(const std::wstring& key)
    {
        const auto r = find_root(key);
        if (!r || r->change == INVALID_HANDLE_VALUE || WaitForSingleObject(r->change, 0) != WAIT_TIMEOUT) return nullptr;
        return content_of(*r);
    }

    std::mutex mu_;
    std::vector<std::wstring> wanted_;
    std::vector<std::shared_ptr<Root>> roots_;
    uint64_t changes_ = 0;
};

// A folder's listing handed out call by call, in place of a find handle. One thread.
class Find {
public:
    HANDLE open(std::shared_ptr<const List> l, WIN32_FIND_DATAW* out)
    {
        if (!l || l->empty() || !out) return INVALID_HANDLE_VALUE;
        *out = l->front();
        live_.push_back(std::make_unique<One>(One{std::move(l), 1}));
        return live_.back().get();
    }
    bool ours(HANDLE h) const { return one(h) != nullptr; }
    BOOL next(HANDLE h, WIN32_FIND_DATAW* out)
    {
        One* o = one(h);
        if (o->at >= o->list->size()) {
            SetLastError(ERROR_NO_MORE_FILES);
            return FALSE;
        }
        *out = (*o->list)[o->at++];
        return TRUE;
    }
    void close(HANDLE h) { std::erase_if(live_, [&](const std::unique_ptr<One>& o) { return o.get() == h; }); }
    size_t count() const { return live_.size(); }

private:
    struct One {
        std::shared_ptr<const List> list;
        size_t at;
    };
    One* one(HANDLE h) const
    {
        for (const auto& o : live_)
            if (o.get() == h) return o.get();
        return nullptr;
    }
    std::vector<std::unique_ptr<One>> live_;
};

} // namespace mod_watch
