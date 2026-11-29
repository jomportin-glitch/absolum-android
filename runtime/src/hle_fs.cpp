// nn::fs at the API level, on host files. The game imports these by name (main), so no fsp-srv IPC is involved:
//   rom:   -> the game's RomFS read in place from the player's NSP (game_image.h), else private/extract/romfs
//   save:  -> private/user/save/<mount>
//   cache: -> private/user/cache<index>
#include <cctype>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

#include <nx/runtime.h>

#include "game_image.h"
#include "kernel.h"
#include "netplay/determinism.h"
#include "platform.h"
#include "users.h"

namespace fs = std::filesystem;

namespace nx {

namespace {

// NX_TRACE_FS=1: every file the game opens (and the ones it looks for and does not find).
bool trace_fs() {
    static const bool on = g_trace || std::getenv("NX_TRACE_FS") != nullptr;
    return on;
}

// The last opens, newest last: a crash report that says what was being loaded (log_recent_files, read by the crash
// handlers; try_lock there, a handler must not wait for a thread that holds the lock).
constexpr size_t kRecentOps = 24;
std::mutex g_recent_lock;
struct RecentOp {
    int64_t thread = 0;
    uint64_t seq = 0;
    char text[200] = {0};
} g_recent[kRecentOps];
uint64_t g_recent_seq = 0;

void note_open(const char* what, const std::string& guest_path, const char* result) {
    std::lock_guard lk(g_recent_lock);
    RecentOp& r = g_recent[g_recent_seq % kRecentOps];
    r.thread = plat::current_thread_id();
    r.seq = ++g_recent_seq;
    std::snprintf(r.text, sizeof r.text, "%s %s: %s", what, guest_path.c_str(), result);
    det::file_io();  // deterministic mode: this thread is a loader (netplay/determinism.h)
    // The determinism audit: on which frame and thread each file is opened (loads that end on a different frame).
    if (det::tracing()) {
        KThread* t = self_thread();
        log("det: %s %s (%s) thread %#llx frame %llu", what, guest_path.c_str(), result,
            (unsigned long long)(t ? t->id : 0), (unsigned long long)g_frame.load());
    }
}

constexpr uint32_t kOk = 0;
constexpr uint32_t kPathNotFound = 0x202;       // fs 1
constexpr uint32_t kPathAlreadyExists = 0x402;  // fs 2
constexpr uint32_t kTargetNotFound = 0x2EE202;  // fs 6001-ish: generic "not mounted"

std::recursive_mutex g_fs;
std::map<std::string, fs::path> g_mounts;
// Open files: shared so a read in progress survives a close from another thread. Reads run outside g_fs (which
// only guards the tables): one global lock made every streaming thread (Bink animations, FMOD banks) wait behind
// any big read, felt as hitches.
struct File {
    FILE* f;
    std::string path;
    const nxi::GameImage::Entry* entry = nullptr;  // a RomFS file of the game image (f is null)
    int aoc_index = -1;                            // -1 = main RomFS, >= 0 = AOC/DLC index
    const std::string* vdata = nullptr;            // in-memory virtual file (f is null)
    File(FILE* file, std::string p) : f(file), path(std::move(p)) {}
    File(const nxi::GameImage::Entry* e, int aoc, std::string p)
        : f(nullptr), path(std::move(p)), entry(e), aoc_index(aoc) {}
    File(const std::string* v, std::string p) : f(nullptr), path(std::move(p)), vdata(v) {}
    File(const File&) = delete;  // owns the FILE: one instance only
    File& operator=(const File&) = delete;
    ~File() {
        if (f) std::fclose(f);
    }
};
std::map<uint64_t, std::shared_ptr<File>> g_files;

// Files the runtime adds or replaces (mods): key = path under the mount point, '/' separated, lower case.
std::map<std::string, std::string> g_virtual;

std::string virtual_key(const fs::path& p) {
    auto g = p.lexically_normal().generic_u8string();
    std::string s(g.begin(), g.end());
    for (char& ch : s) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

// The virtual file whose key the resolved path ends with, or nullptr.
const std::string* find_virtual(const fs::path& resolved) {
    if (g_virtual.empty() || resolved.empty()) return nullptr;
    std::string k = virtual_key(resolved);
    for (auto& [key, data] : g_virtual)
        if (k.size() >= key.size() + 1 && k.compare(k.size() - key.size(), key.size(), key) == 0 &&
            k[k.size() - key.size() - 1] == '/')
            return &data;
    return nullptr;
}
struct Dir {
    std::vector<fs::directory_entry> entries;
    std::vector<std::pair<std::string, nxi::GameImage::Entry>> image;  // a folder of the game image's RomFS
    bool from_image = false;
    size_t pos = 0;
    size_t count() const { return from_image ? image.size() : entries.size(); }
};
std::map<uint64_t, Dir> g_dirs;
uint64_t g_next = 1;

fs::path data_root() { return fs::u8path(plat::data_root()); }

std::string utf8(const fs::path& p) {
    auto s = p.u8string();
    return std::string(s.begin(), s.end());
}

std::string cstr(uint64_t p) { return p ? std::string(reinterpret_cast<const char*>(p)) : std::string(); }

fs::path mod_file(const std::string& rel);

// Mounts served from the game image (RomFS read in place): -1 = main RomFS, >= 0 = AOC/DLC index.
// They keep a host folder in g_mounts too, only so the runtime's virtual files (add_virtual_file) still match.
std::map<std::string, int> g_image_mounts;

// "mount:/a/b" -> host path; empty when the mount is unknown.
fs::path resolve(const std::string& guest) {
    auto colon = guest.find(':');
    if (colon == std::string::npos) return {};
    auto it = g_mounts.find(guest.substr(0, colon));
    if (it == g_mounts.end()) return {};
    std::string rest = guest.substr(colon + 1);
    while (!rest.empty() && (rest[0] == '/' || rest[0] == '\\')) rest.erase(0, 1);
    auto im = g_image_mounts.find(it->first);
    if (it->first == "rom" || (im != g_image_mounts.end() && im->second < 0)) {
        if (fs::path mp = mod_file(game_image_path(rest)); !mp.empty()) return mp;
    }
    return it->second / fs::u8path(rest);
}

void mount(const std::string& name, const fs::path& p) {
    fs::create_directories(p);
    g_mounts[name] = p;
    log("fs: mounted %s: -> %s", name.c_str(), p.string().c_str());
}

// The RomFS path (and AOC index, -1 for main RomFS) of `guest` when its mount is served from the game image.
bool image_rel(const std::string& guest, std::string& rel, int& aoc_index) {
    auto colon = guest.find(':');
    if (colon == std::string::npos) return false;
    auto it = g_image_mounts.find(guest.substr(0, colon));
    if (it == g_image_mounts.end()) return false;
    aoc_index = it->second;
    rel = game_image_path(guest.substr(colon + 1));
    return true;
}

const nxi::GameImage::Entry* image_find(int aoc, const std::string& rel) {
    return aoc >= 0 ? game_image()->aoc_find(aoc, rel) : game_image()->find(rel);
}

std::vector<std::pair<std::string, nxi::GameImage::Entry>> image_list(int aoc, const std::string& rel) {
    return aoc >= 0 ? game_image()->aoc_list(aoc, rel) : game_image()->list(rel);
}

uint64_t image_read(int aoc, const nxi::GameImage::Entry& e, uint64_t off, void* dst, uint64_t n) {
    return aoc >= 0 ? game_image()->aoc_read(aoc, e, off, dst, n) : game_image()->read(e, off, dst, n);
}

// ---- mods (LayeredFS style) -----------------------------------------------------------------------------------
// <data folder>/mods/<ModName>/romfs/<same path as in the game's RomFS>. A file there replaces the game's file of the
// same path (or adds one). Folders whose name starts with '.' or '_' are ignored (rename to _Name to disable a mod).
// Mods apply in alphabetical order; the last one wins. Paths are case sensitive on Android: copy the game's case.
// Callers hold g_fs.
std::vector<fs::path> g_mod_roots;  // low priority first
const nxi::GameImage::Entry kModDir{0, 0, true};

fs::path find_case_insensitive(const fs::path& base, const std::string& rel) {
    fs::path current = base;
    size_t start = 0;
    std::error_code ec;
    while (start < rel.size()) {
        size_t next = rel.find('/', start);
        std::string part = (next == std::string::npos) ? rel.substr(start) : rel.substr(start, next - start);
        if (part.empty() || part == ".") {
            if (next == std::string::npos) break;
            start = next + 1;
            continue;
        }
        bool found = false;
        if (fs::is_directory(current, ec)) {
            for (auto& entry : fs::directory_iterator(current, ec)) {
                auto fn = entry.path().filename().u8string();
                std::string entry_name(fn.begin(), fn.end());
                if (entry_name.size() == part.size()) {
                    bool eq = true;
                    for (size_t i = 0; i < part.size(); i++) {
                        if (std::tolower((unsigned char)entry_name[i]) != std::tolower((unsigned char)part[i])) {
                            eq = false;
                            break;
                        }
                    }
                    if (eq) {
                        current = entry.path();
                        found = true;
                        break;
                    }
                }
            }
        }
        if (!found) return {};
        if (next == std::string::npos) break;
        start = next + 1;
    }
    return current;
}

void scan_mods() {
    g_mod_roots.clear();
    std::error_code ec;
    fs::path root = data_root() / "mods";
    std::vector<fs::path> found;

    // Check direct mods/romfs (Atmosphere layout dropped directly into mods/)
    if (fs::is_directory(root / "romfs", ec)) {
        found.push_back(root / "romfs");
    }

    // Check atmosphere/contents/<title_id>/romfs
    fs::path atmos = data_root() / "atmosphere" / "contents";
    if (fs::is_directory(atmos, ec)) {
        for (auto& e : fs::directory_iterator(atmos, ec)) {
            if (e.is_directory(ec) && fs::is_directory(e.path() / "romfs", ec))
                found.push_back(e.path() / "romfs");
        }
    }

    // Check mods/<ModName>...
    if (fs::is_directory(root, ec)) {
        for (auto& e : fs::directory_iterator(root, ec)) {
            if (!e.is_directory(ec)) continue;
            auto u8 = e.path().filename().u8string();
            std::string name(u8.begin(), u8.end());
            if (name.empty() || name[0] == '.' || name[0] == '_') continue;
            if (name == "romfs" || name == "exefs") continue;
            if (fs::is_directory(e.path() / "romfs", ec)) {
                found.push_back(e.path() / "romfs");
            } else if (fs::is_directory(e.path() / "CPK", ec) || fs::is_directory(e.path() / "cpk", ec) ||
                       fs::is_directory(e.path() / "sound", ec) || fs::is_directory(e.path() / "movie", ec) ||
                       fs::is_directory(e.path() / "field", ec) || fs::is_directory(e.path() / "app_config", ec)) {
                found.push_back(e.path());
            }
        }
    }

    std::sort(found.begin(), found.end());
    found.erase(std::unique(found.begin(), found.end()), found.end());
    g_mod_roots = std::move(found);
    for (auto& r : g_mod_roots) log("fs: mod active: %s", r.string().c_str());
}

bool safe_rel(const std::string& rel) {  // no ".." part: a mod path never leaves its folder
    size_t i = 0;
    while (i <= rel.size()) {
        size_t j = rel.find('/', i);
        if (j == std::string::npos) j = rel.size();
        if (rel.compare(i, j - i, "..") == 0) return false;
        i = j + 1;
    }
    return true;
}

// The host file of the highest priority mod that has `rel`, or empty.
fs::path mod_file(const std::string& rel) {
    if (g_mod_roots.empty() || rel.empty() || !safe_rel(rel)) return {};
    std::error_code ec;
    for (auto it = g_mod_roots.rbegin(); it != g_mod_roots.rend(); ++it) {
        fs::path p = *it / fs::u8path(rel);
        if (fs::is_regular_file(p, ec)) return p;
        fs::path ci = find_case_insensitive(*it, rel);
        if (!ci.empty() && fs::is_regular_file(ci, ec)) return ci;
    }
    return {};
}

bool mod_has_dir(const std::string& rel) {
    if (g_mod_roots.empty() || !safe_rel(rel)) return false;
    std::error_code ec;
    for (auto& r : g_mod_roots) {
        if (fs::is_directory(rel.empty() ? r : r / fs::u8path(rel), ec)) return true;
        if (!rel.empty()) {
            fs::path ci = find_case_insensitive(r, rel);
            if (!ci.empty() && fs::is_directory(ci, ec)) return true;
        }
    }
    return false;
}

// ---- mounts ---------------------------------------------------------------------------------------------------

void QueryMountRomCacheSize(CPU& c) {
    st<uint64_t>(c.x[0], 0x1000);
    c.x[0] = kOk;
}

void MountRom(CPU& c) {
    std::lock_guard lk(g_fs);
    std::string name = cstr(c.x[0]);
    scan_mods();
    if (game_image()) {
        g_mounts[name] = data_root() / "extract" / "romfs";
        g_image_mounts[name] = -1;
        log("fs: mounted %s: -> the game file's RomFS", name.c_str());
    } else {
        mount(name, data_root() / "extract" / "romfs");
    }
    c.x[0] = kOk;
}

bool has_aoc_index(int index) {
    if (index <= 0) return false;
    if (const nxi::GameImage* img = game_image()) return img->has_aoc(index);
    std::error_code ec;
    return fs::is_directory(data_root() / "extract" / "aoc" / std::to_string(index), ec);
}

void query_mount_aoc(CPU& c, int index) {
    if (!has_aoc_index(index)) {
        log("fs: QueryMountAddOnContentCacheSize(index=%d) -> not found", index);
        c.x[0] = kTargetNotFound;
        return;
    }
    if (c.x[0]) st<uint64_t>(c.x[0], 0x1000);
    c.x[0] = kOk;
}

void QueryMountAddOnContentCacheSize(CPU& c) { query_mount_aoc(c, int(int32_t(c.x[1]))); }
void QueryMountAddOnContentCacheSizeApp(CPU& c) { query_mount_aoc(c, int(int32_t(c.x[2]))); }

void mount_aoc(CPU& c, const std::string& name, int index) {
    std::lock_guard lk(g_fs);
    if (const nxi::GameImage* img = game_image()) {
        if (!img->has_aoc(index)) {
            log("fs: MountAddOnContent(%s:, index=%d) -> not found", name.c_str(), index);
            c.x[0] = kTargetNotFound;
            return;
        }
        g_mounts[name] = data_root() / "extract" / "aoc" / std::to_string(index);
        g_image_mounts[name] = index;
        log("fs: mounted %s: -> AOC #%d (%zu files)", name.c_str(), index, img->aoc_file_count(index));
        c.x[0] = kOk;
        return;
    }
    fs::path p = data_root() / "extract" / "aoc" / std::to_string(index);
    std::error_code ec;
    if (!fs::is_directory(p, ec)) {
        log("fs: MountAddOnContent(%s:, index=%d) -> folder not found", name.c_str(), index);
        c.x[0] = kTargetNotFound;
        return;
    }
    mount(name, p);
    c.x[0] = kOk;
}

void MountAddOnContent(CPU& c) { mount_aoc(c, cstr(c.x[0]), int(int32_t(c.x[1]))); }
void MountAddOnContentApp(CPU& c) { mount_aoc(c, cstr(c.x[0]), int(int32_t(c.x[2]))); }

std::string g_save_override;  // set_save_dir (netplay)

// The save folder of the account::Uid at a guest address: user/save for the first user, user/save_<uid> for the others
// (in a netplay session, the session's copy for every user).
fs::path save_dir_of(uint64_t uid_addr) {
    uint64_t lo = ld<uint64_t>(uid_addr), hi = ld<uint64_t>(uid_addr + 8);
    user_opened(lo, hi);
    if (!g_save_override.empty()) return fs::u8path(g_save_override);
    return data_root() / "user" / user_save_dir(lo, hi);
}

void EnsureSaveData(CPU& c) {
    std::error_code ec;
    fs::path p = save_dir_of(c.x[0]);
    fs::create_directories(p, ec);
    log("fs: EnsureSaveData -> %s", p.string().c_str());
    c.x[0] = kOk;
}

void MountSaveData(CPU& c) {
    std::lock_guard lk(g_fs);
    std::string name = cstr(c.x[0]);
    mount(name, save_dir_of(c.x[1]));
    c.x[0] = kOk;
}

void Unmount(CPU& c) {
    std::lock_guard lk(g_fs);
    g_mounts.erase(cstr(c.x[0]));
    g_image_mounts.erase(cstr(c.x[0]));
    c.x[0] = kOk;
}

void Commit(CPU& c) { c.x[0] = kOk; }
void EnableGlobalFileDataCache(CPU& c) { c.x[0] = kOk; }
void DisableGlobalFileDataCache(CPU& c) { c.x[0] = kOk; }

// ---- files ----------------------------------------------------------------------------------------------------

void CreateFile(CPU& c) {
    std::lock_guard lk(g_fs);
    fs::path p = resolve(cstr(c.x[0]));
    int64_t size = int64_t(c.x[1]);
    if (p.empty() || !fs::exists(p.parent_path())) {
        c.x[0] = kPathNotFound;
        return;
    }
    if (fs::exists(p)) {
        c.x[0] = kPathAlreadyExists;
        return;
    }
    FILE* f = plat::fopen_utf8(utf8(p), "wb");
    if (f) {
        if (size > 0) {
            plat::fseek64(f, size - 1, SEEK_SET);
            fputc(0, f);
        }
        fclose(f);
    }
    c.x[0] = f ? kOk : kPathNotFound;
}

void DeleteFile(CPU& c) {
    std::lock_guard lk(g_fs);
    fs::path p = resolve(cstr(c.x[0]));
    std::error_code ec;
    c.x[0] = !p.empty() && fs::remove(p, ec) ? kOk : kPathNotFound;
}

void CreateDirectory(CPU& c) {
    std::lock_guard lk(g_fs);
    fs::path p = resolve(cstr(c.x[0]));
    if (p.empty()) {
        c.x[0] = kPathNotFound;
        return;
    }
    if (fs::exists(p)) {
        c.x[0] = kPathAlreadyExists;
        return;
    }
    std::error_code ec;
    c.x[0] = fs::create_directory(p, ec) ? kOk : kPathNotFound;
}

static int64_t file_size_of(const File& file) {
    if (file.vdata) return int64_t(file.vdata->size());
    if (file.entry) return int64_t(file.entry->size);
    std::lock_guard lk(g_fs);
    FILE* f = file.f;
    if (!f) return 0;
    int64_t cur = plat::ftell64(f);
    plat::fseek64(f, 0, SEEK_END);
    int64_t sz = plat::ftell64(f);
    plat::fseek64(f, cur, SEEK_SET);
    return sz;
}

static bool stat_guest(const std::string& guest, bool& is_dir, int64_t& size) {
    fs::path p = resolve(guest);
    if (const std::string* v = find_virtual(p)) {
        is_dir = false;
        size = int64_t(v->size());
        return true;
    }
    std::string rel;
    int aoc = -1;
    if (image_rel(guest, rel, aoc)) {
        if (aoc < 0) {
            if (fs::path mp = mod_file(rel); !mp.empty()) {
                std::error_code ec;
                is_dir = false;
                size = int64_t(fs::file_size(mp, ec));
                return true;
            }
        }
        const nxi::GameImage::Entry* e = image_find(aoc, rel);
        if (e) {
            is_dir = e->dir;
            size = e->dir ? 0 : int64_t(e->size);
            return true;
        }
        if (aoc < 0 && mod_has_dir(rel)) {
            is_dir = true;
            size = 0;
            return true;
        }
        return false;
    }
    std::error_code ec;
    if (p.empty() || !fs::exists(p, ec)) return false;
    is_dir = fs::is_directory(p, ec);
    size = is_dir ? 0 : int64_t(fs::file_size(p, ec));
    return true;
}

void GetEntryType(CPU& c) {  // (DirectoryEntryType* out, path)
    std::lock_guard lk(g_fs);
    bool is_dir = false;
    int64_t size = 0;
    if (!stat_guest(cstr(c.x[1]), is_dir, size)) {
        c.x[0] = kPathNotFound;
        return;
    }
    st<uint32_t>(c.x[0], is_dir ? 0 : 1);
    c.x[0] = kOk;
}

// Opens a guest path; mode bits: 1 read, 2 write, 4 append. When create/trunc are set (POSIX open), creates or truncates host files.
static std::shared_ptr<File> open_guest_file(const std::string& guest, int mode, bool create, bool trunc, int& out_errno) {
    out_errno = ENOENT;
    fs::path p = resolve(guest);
    if (const std::string* v = find_virtual(p)) {  // served directly from memory (works on Android without /tmp)
        note_open("OpenFile", guest, "virtual");
        if (trace_fs()) log("fs: OpenFile(%s) -> virtual, %zu bytes", guest.c_str(), v->size());
        return std::make_shared<File>(v, guest);
    }
    std::string rel;
    int aoc = -1;
    if (image_rel(guest, rel, aoc)) {  // the game image's RomFS (or AOC RomFS): read only
        if (mode & 2) {
            out_errno = EROFS;
            return nullptr;
        }
        if (aoc < 0) {
            if (fs::path mp = mod_file(rel); !mp.empty()) {  // a mod's file replaces (or adds to) the game's
                if (FILE* f = plat::fopen_utf8(utf8(mp), "rb")) {
                    note_open("OpenFile", guest, "ok (mod)");
                    log("fs: mod file %s", rel.c_str());
                    return std::make_shared<File>(f, guest);
                }
            }
        }
        const nxi::GameImage::Entry* e = image_find(aoc, rel);
        if (!e || e->dir) {
            note_open("OpenFile", guest, aoc >= 0 ? "not in AOC" : "not in the game file");
            if (trace_fs()) log("fs: OpenFile(%s) not found in %s", guest.c_str(), aoc >= 0 ? "AOC" : "game file");
            out_errno = (e && e->dir) ? EISDIR : ENOENT;
            return nullptr;
        }
        note_open("OpenFile", guest, aoc >= 0 ? "ok (AOC)" : "ok (game file)");
        return std::make_shared<File>(e, aoc, guest);
    }
    std::error_code ec;
    if (p.empty()) {
        note_open("OpenFile", guest, "unknown mount");
        if (trace_fs()) log("fs: OpenFile(%s) not found", guest.c_str());
        return nullptr;
    }
    const bool exists = fs::exists(p, ec);
    if (exists && fs::is_directory(p, ec)) {
        out_errno = EISDIR;
        return nullptr;
    }
    if (!exists && !create) {
        note_open("OpenFile", guest, "not found");
        if (trace_fs()) log("fs: OpenFile(%s) not found", guest.c_str());
        return nullptr;
    }
    if (create && !p.parent_path().empty()) fs::create_directories(p.parent_path(), ec);
    const char* fmode = (mode & 2) ? (trunc || !exists ? "w+b" : "r+b") : "rb";
    FILE* f = plat::fopen_utf8(utf8(p), fmode);
    if (!f) {
        out_errno = errno ? errno : ENOENT;
        note_open("OpenFile", guest, "the host could not open it");
        if (trace_fs()) log("fs: OpenFile(%s) failed to open on the host (errno %d)", guest.c_str(), errno);
        return nullptr;
    }
    note_open("OpenFile", guest, "ok");
    return std::make_shared<File>(f, guest);
}

void OpenFile(CPU& c) {  // (FileHandle* out, path, int mode: 1 read, 2 write, 4 append)
    std::lock_guard lk(g_fs);
    std::string guest = cstr(c.x[1]);
    int mode = int(c.x[2]);
    int err = 0;
    auto file = open_guest_file(guest, mode, false, false, err);
    if (!file) {
        c.x[0] = kPathNotFound;
        return;
    }
    uint64_t h = g_next++;
    g_files[h] = std::move(file);
    st<uint64_t>(c.x[0], h);
    if (trace_fs()) log("fs: OpenFile(%s, %d) -> %llu", guest.c_str(), mode, (unsigned long long)h);
    c.x[0] = kOk;
}

std::shared_ptr<File> open_file(uint64_t h) {
    std::lock_guard lk(g_fs);
    auto it = g_files.find(h);
    return it == g_files.end() ? nullptr : it->second;
}

void CloseFile(CPU& c) {
    std::lock_guard lk(g_fs);
    g_files.erase(c.x[0]);
}

void GetFileSize(CPU& c) {  // (s64* out, FileHandle)
    auto file = open_file(c.x[1]);
    if (!file) {
        c.x[0] = kTargetNotFound;
        return;
    }
    int64_t sz = file_size_of(*file);
    st<int64_t>(c.x[0], sz);
    if (g_trace) log("fs: size %s = %lld", file->path.c_str(), (long long)sz);
    c.x[0] = kOk;
}

uint64_t read_at(const File& file, int64_t off, uint64_t buf, uint64_t size) {
    det::file_io();  // deterministic mode: this thread is a loader (also when another thread opened the file)
    // NX_FS_DELAY_US=<us>: each read takes that much longer, like slow storage (a test of the deterministic mode's
    // load barrier: loads that take more frames must not change the game's state on any frame). Off by default.
    static const uint64_t delay_ns = [] {
        const char* e = std::getenv("NX_FS_DELAY_US");
        return e ? std::strtoull(e, nullptr, 10) * 1000ull : 0ull;
    }();
    if (delay_ns) plat::sleep_ns(delay_ns);
    if (file.vdata) {
        if (off < 0 || uint64_t(off) >= file.vdata->size()) return 0;
        uint64_t n = std::min<uint64_t>(size, file.vdata->size() - uint64_t(off));
        std::memcpy(reinterpret_cast<void*>(buf), file.vdata->data() + off, n);
        return n;
    }
    uint64_t t0 = plat::monotonic_ns();
    uint64_t n = file.entry ? image_read(file.aoc_index, *file.entry, uint64_t(off), reinterpret_cast<void*>(buf), size)
                            : plat::read_at(file.f, off, reinterpret_cast<void*>(buf), size);
    uint64_t ms = (plat::monotonic_ns() - t0) / 1'000'000;
    if (g_trace) log("fs: read %s at %lld size %llu -> %llu", file.path.c_str(), (long long)off, (unsigned long long)size,
                     (unsigned long long)n);
    if (trace_fs() && file.path.find(".bwav") != std::string::npos) {  // streamed audio: is it being consumed?
        static std::mutex m;
        static std::map<std::string, uint64_t> reads;
        std::lock_guard lk(m);
        uint64_t k = ++reads[file.path];
        if (k <= 3 || k % 50 == 0) log("fs: stream read #%llu %s at %lld", (unsigned long long)k, file.path.c_str(), (long long)off);
    }
    if (ms >= 30)
        log("fs: slow read %s: %llu bytes at %lld took %llu ms", file.path.c_str(), (unsigned long long)size,
            (long long)off, (unsigned long long)ms);
    return n;
}

void ReadFileOut(CPU& c) {  // (size_t* out, FileHandle, s64 off, void* buf, size_t size)
    auto file = open_file(c.x[1]);
    if (!file) {
        c.x[0] = kTargetNotFound;
        return;
    }
    st<uint64_t>(c.x[0], read_at(*file, int64_t(c.x[2]), c.x[3], c.x[4]));
    c.x[0] = kOk;
}

void ReadFile(CPU& c) {  // (FileHandle, s64 off, void* buf, size_t size)
    auto file = open_file(c.x[0]);
    if (!file) {
        c.x[0] = kTargetNotFound;
        return;
    }
    read_at(*file, int64_t(c.x[1]), c.x[2], c.x[3]);
    c.x[0] = kOk;
}

void WriteFile(CPU& c) {  // (FileHandle, s64 off, const void* buf, size_t size, const WriteOption&)
    auto file = open_file(c.x[0]);
    if (!file || !file->f) {  // the game image is read only
        c.x[0] = kTargetNotFound;
        return;
    }
    std::lock_guard lk(g_fs);
    plat::fseek64(file->f, int64_t(c.x[1]), SEEK_SET);
    fwrite(reinterpret_cast<const void*>(c.x[2]), 1, c.x[3], file->f);
    fflush(file->f);  // positional reads bypass the FILE buffer (saves only: rare and small)
    c.x[0] = kOk;
}

void FlushFile(CPU& c) {
    if (auto file = open_file(c.x[0]); file && file->f) {
        std::lock_guard lk(g_fs);
        fflush(file->f);
    }
    c.x[0] = kOk;
}

// ---- directories ----------------------------------------------------------------------------------------------

static bool open_guest_dir(const std::string& guest, int mode, Dir& out) {
    fs::path p = resolve(guest);
    std::string rel;
    int aoc = -1;
    if (image_rel(guest, rel, aoc)) {
        const nxi::GameImage::Entry* e = image_find(aoc, rel);
        bool in_game = e && e->dir, in_mod = aoc < 0 && mod_has_dir(rel);
        note_open("OpenDirectory", guest, in_game || in_mod ? "ok (game file)" : "not in the game file");
        if (!in_game && !in_mod) return false;
        out.from_image = true;
        // The game's folder merged with the same folder of each mod (a mod's file wins; new names are added).
        std::vector<std::pair<std::string, nxi::GameImage::Entry>> all;
        std::unordered_map<std::string, size_t> at;
        if (in_game) all = image_list(aoc, rel);
        for (size_t i = 0; i < all.size(); i++) at[all[i].first] = i;
        std::error_code ec;
        if (aoc < 0) {
            for (auto& root : g_mod_roots) {
                fs::path dir = rel.empty() ? root : root / fs::u8path(rel);
                if (!safe_rel(rel) || !fs::is_directory(dir, ec)) continue;
                for (auto& me : fs::directory_iterator(dir, ec)) {
                    auto u8 = me.path().filename().u8string();
                    std::string name(u8.begin(), u8.end());
                    nxi::GameImage::Entry en;
                    en.dir = me.is_directory(ec);
                    en.size = en.dir ? 0 : uint64_t(me.file_size(ec));
                    if (auto f = at.find(name); f != at.end()) {
                        if (!(all[f->second].second.dir && en.dir)) all[f->second].second = en;  // dir + dir: keep
                    } else {
                        at[name] = all.size();
                        all.emplace_back(name, en);
                    }
                }
            }
        }
        for (auto& kid : all)
            if ((kid.second.dir && (mode & 1)) || (!kid.second.dir && (mode & 2))) out.image.push_back(kid);
        return true;
    }
    std::error_code ec;
    bool found = !p.empty() && fs::is_directory(p, ec);
    note_open("OpenDirectory", guest, found ? "ok" : "not found");
    if (trace_fs()) log("fs: OpenDirectory(%s, %d)%s", guest.c_str(), mode, found ? "" : " not found");
    if (!found) return false;
    for (auto& e : fs::directory_iterator(p, ec)) {
        bool dir = e.is_directory(ec);
        if ((dir && (mode & 1)) || (!dir && (mode & 2))) out.entries.push_back(e);
    }
    return true;
}

void OpenDirectory(CPU& c) {  // (DirectoryHandle* out, path, int mode: 1 dirs, 2 files)
    std::lock_guard lk(g_fs);
    Dir d;
    if (!open_guest_dir(cstr(c.x[1]), int(c.x[2]), d)) {
        c.x[0] = kPathNotFound;
        return;
    }
    uint64_t h = g_next++;
    g_dirs[h] = std::move(d);
    st<uint64_t>(c.x[0], h);
    c.x[0] = kOk;
}

void ReadDirectory(CPU& c) {  // (s64* out_count, DirectoryEntry* entries, DirectoryHandle, s64 max)
    std::lock_guard lk(g_fs);
    auto it = g_dirs.find(c.x[2]);
    if (it == g_dirs.end()) {
        c.x[0] = kTargetNotFound;
        return;
    }
    Dir& d = it->second;
    int64_t n = 0, max = int64_t(c.x[3]);
    for (; d.from_image && n < max && d.pos < d.image.size(); n++, d.pos++) {
        const auto& [name, e] = d.image[d.pos];
        uint64_t out = c.x[1] + uint64_t(n) * 0x310;
        std::memset(reinterpret_cast<void*>(out), 0, 0x310);
        std::memcpy(reinterpret_cast<void*>(out), name.c_str(), std::min<size_t>(name.size(), 0x300));
        st<int8_t>(out + 0x304, e.dir ? 0 : 1);
        st<int64_t>(out + 0x308, e.dir ? 0 : int64_t(e.size));
    }
    for (; !d.from_image && n < max && d.pos < d.entries.size(); n++, d.pos++) {
        const auto& e = d.entries[d.pos];
        uint64_t out = c.x[1] + uint64_t(n) * 0x310;
        std::memset(reinterpret_cast<void*>(out), 0, 0x310);
        auto u8 = e.path().filename().u8string();
        std::string name(u8.begin(), u8.end());
        std::memcpy(reinterpret_cast<void*>(out), name.c_str(), std::min<size_t>(name.size(), 0x300));
        bool dir = e.is_directory();
        st<int8_t>(out + 0x304, dir ? 0 : 1);
        st<int64_t>(out + 0x308, dir ? 0 : int64_t(e.file_size()));
    }
    st<int64_t>(c.x[0], n);
    c.x[0] = kOk;
}

void GetDirectoryEntryCount(CPU& c) {  // (s64* out, DirectoryHandle)
    std::lock_guard lk(g_fs);
    auto it = g_dirs.find(c.x[1]);
    st<int64_t>(c.x[0], it == g_dirs.end() ? 0 : int64_t(it->second.count()));
    c.x[0] = kOk;
}

void CloseDirectory(CPU& c) {
    std::lock_guard lk(g_fs);
    g_dirs.erase(c.x[0]);
}

// ---- cache storage --------------------------------------------------------------------------------------------

void OpenCacheStorageList(CPU& c) {
    st<uint64_t>(c.x[0], 1);
    c.x[0] = kOk;
}
void ReadCacheStorageList(CPU& c) {  // (int* out, CacheStorageInfo*, handle, int)
    st<int32_t>(c.x[0], 0);
    c.x[0] = kOk;
}
void CloseCacheStorageList(CPU& c) {}
void CreateCacheStorage(CPU& c) { c.x[0] = kOk; }
void DeleteCacheStorage(CPU& c) { c.x[0] = kOk; }
void MountCacheStorage(CPU& c) {  // (name, int index)
    std::lock_guard lk(g_fs);
    mount(cstr(c.x[0]), data_root() / "user" / ("cache" + std::to_string(int(c.x[1]))));
    c.x[0] = kOk;
}

// ---- SDK 16 additions (Super Mario Bros. Wonder) ---------------------------------------------------------------
// MountRom(name) without a cache buffer, and ReadFile(size_t* out, FileHandle, s64, void*, size_t, const ReadOption&)
// are the older calls with one argument less / more: the same functions serve them.

void IsSaveDataExisting(CPU& c) { c.x[0] = 1; }  // (const account::Uid&) -> bool: EnsureSaveData made it

void SetFileSize(CPU& c) {  // (FileHandle, s64 size)
    auto file = open_file(c.x[0]);
    if (!file) {
        c.x[0] = kTargetNotFound;
        return;
    }
    std::lock_guard lk(g_fs);
    if (!file->f) {  // the game image is read only
        c.x[0] = kTargetNotFound;
        return;
    }
    std::fflush(file->f);
#if defined(_WIN32)
    bool ok = _chsize_s(_fileno(file->f), int64_t(c.x[1])) == 0;
#else
    bool ok = ftruncate(fileno(file->f), off_t(c.x[1])) == 0;
#endif
    c.x[0] = ok ? kOk : kPathNotFound;
}

void DeleteDirectoryRecursively(CPU& c) {
    std::lock_guard lk(g_fs);
    fs::path p = resolve(cstr(c.x[0]));
    std::error_code ec;
    if (p.empty() || !fs::is_directory(p, ec)) {
        c.x[0] = kPathNotFound;
        return;
    }
    fs::remove_all(p, ec);
    c.x[0] = ec ? kPathNotFound : kOk;
}

// ---- POSIX stdio/unistd/dirent over Horizon mounts (e.g. ICU / C++ / SDL opening "rom:/...") --------------------

struct PosixFd {
    std::shared_ptr<File> file;
    std::mutex io_lock;
    int64_t pos = 0;
    bool append = false;
    bool writable = false;
};

constexpr int kPosixFdBase = 100;
std::map<int, std::shared_ptr<PosixFd>> g_posix_fds;
int g_next_posix_fd = kPosixFdBase;
std::map<uint64_t, Dir> g_posix_dirs;
uint64_t g_next_posix_dir = 0x5A00000000000001ull;

std::shared_ptr<PosixFd> get_posix_fd(int fd) {
    std::lock_guard lk(g_fs);
    auto it = g_posix_fds.find(fd);
    return it == g_posix_fds.end() ? nullptr : it->second;
}

std::string normalize_posix_guest(const std::string& raw) {
    if (raw.find(':') != std::string::npos) return raw;
    if (!raw.empty() && raw[0] != '/' && raw[0] != '\\' && g_mounts.count("rom")) return "rom:/" + raw;
    return raw;
}

void set_guest_errno(CPU& c, int err) {
    static const uint64_t fn = find_symbol("__errno_location");
    if (!fn) return;
    uint64_t saved_x0 = c.x[0];
    call(c, fn);
    if (c.x[0]) st<int32_t>(c.x[0], err);
    c.x[0] = saved_x0;
}

void write_linux_stat(uint64_t buf, bool is_dir, int64_t size) {
    if (!buf) return;
    std::memset(reinterpret_cast<void*>(buf), 0, 128);
    st<uint32_t>(buf + 0x10, is_dir ? 0040777u : 0100666u);  // st_mode
    st<uint32_t>(buf + 0x14, 1u);                             // st_nlink
    st<int64_t>(buf + 0x30, is_dir ? 0 : size);               // st_size
}

bool forward_sdk(CPU& c, const char* name) {
    uint64_t fn = find_symbol(name);
    if (!fn) return false;
    call(c, fn);
    return true;
}

void posix_open(CPU& c) {
    std::string raw = cstr(c.x[0]);
    int oflag = int(int32_t(c.x[1]));
    std::string guest;
    {
        std::lock_guard lk(g_fs);
        guest = normalize_posix_guest(raw);
        if (guest.find(':') == std::string::npos) {
            // Host / non-mount path: let sdk handle it if possible.
            if (forward_sdk(c, "open")) return;
            set_guest_errno(c, ENOENT);
            c.x[0] = uint64_t(-1);
            return;
        }
        int acc = oflag & 3;  // O_RDONLY=0, O_WRONLY=1, O_RDWR=2
        int mode = (acc == 0) ? 1 : (acc == 1 ? 2 : 3);
        bool create = (oflag & 0x40) != 0;   // O_CREAT on aarch64
        bool trunc = (oflag & 0x200) != 0;   // O_TRUNC on aarch64
        bool append = (oflag & 0x400) != 0;  // O_APPEND on aarch64
        int err = 0;
        auto file = open_guest_file(guest, mode, create, trunc, err);
        if (!file) {
            set_guest_errno(c, err);
            c.x[0] = uint64_t(-1);
            return;
        }
        auto pfd = std::make_shared<PosixFd>();
        pfd->file = std::move(file);
        pfd->append = append;
        pfd->writable = (acc != 0);
        int fd = g_next_posix_fd++;
        g_posix_fds[fd] = std::move(pfd);
        c.x[0] = uint64_t(fd);
    }
}

void posix_close(CPU& c) {
    int fd = int(int32_t(c.x[0]));
    if (fd < kPosixFdBase) {
        if (!forward_sdk(c, "close")) c.x[0] = 0;
        return;
    }
    std::lock_guard lk(g_fs);
    if (g_posix_fds.erase(fd) == 0) {
        set_guest_errno(c, EBADF);
        c.x[0] = uint64_t(-1);
        return;
    }
    c.x[0] = 0;
}

void posix_read(CPU& c) {
    int fd = int(int32_t(c.x[0]));
    if (fd < kPosixFdBase) {
        if (!forward_sdk(c, "read")) c.x[0] = uint64_t(-1);
        return;
    }
    auto pfd = get_posix_fd(fd);
    if (!pfd) {
        set_guest_errno(c, EBADF);
        c.x[0] = uint64_t(-1);
        return;
    }
    std::lock_guard iolk(pfd->io_lock);
    uint64_t n = read_at(*pfd->file, pfd->pos, c.x[1], c.x[2]);
    pfd->pos += int64_t(n);
    c.x[0] = n;
}

void posix_pread(CPU& c) {
    int fd = int(int32_t(c.x[0]));
    if (fd < kPosixFdBase) {
        if (!forward_sdk(c, "pread")) c.x[0] = uint64_t(-1);
        return;
    }
    auto pfd = get_posix_fd(fd);
    if (!pfd) {
        set_guest_errno(c, EBADF);
        c.x[0] = uint64_t(-1);
        return;
    }
    c.x[0] = read_at(*pfd->file, int64_t(c.x[3]), c.x[1], c.x[2]);
}

static int64_t write_at_fd(PosixFd& pfd, int64_t off, uint64_t buf, uint64_t size) {
    if (!pfd.writable || !pfd.file->f) return -1;
    std::lock_guard lk(g_fs);
    plat::fseek64(pfd.file->f, off, SEEK_SET);
    size_t n = std::fwrite(reinterpret_cast<const void*>(buf), 1, size_t(size), pfd.file->f);
    std::fflush(pfd.file->f);
    return int64_t(n);
}

void posix_write(CPU& c) {
    int fd = int(int32_t(c.x[0]));
    if (fd < kPosixFdBase) {
        if (!forward_sdk(c, "write")) c.x[0] = c.x[2];
        return;
    }
    auto pfd = get_posix_fd(fd);
    if (!pfd) {
        set_guest_errno(c, EBADF);
        c.x[0] = uint64_t(-1);
        return;
    }
    std::lock_guard iolk(pfd->io_lock);
    int64_t off = pfd->append ? file_size_of(*pfd->file) : pfd->pos;
    int64_t n = write_at_fd(*pfd, off, c.x[1], c.x[2]);
    if (n < 0) {
        set_guest_errno(c, EROFS);
        c.x[0] = uint64_t(-1);
        return;
    }
    pfd->pos = off + n;
    c.x[0] = uint64_t(n);
}

void posix_pwrite(CPU& c) {
    int fd = int(int32_t(c.x[0]));
    if (fd < kPosixFdBase) {
        if (!forward_sdk(c, "pwrite")) c.x[0] = uint64_t(-1);
        return;
    }
    auto pfd = get_posix_fd(fd);
    if (!pfd) {
        set_guest_errno(c, EBADF);
        c.x[0] = uint64_t(-1);
        return;
    }
    int64_t n = write_at_fd(*pfd, int64_t(c.x[3]), c.x[1], c.x[2]);
    if (n < 0) {
        set_guest_errno(c, EROFS);
        c.x[0] = uint64_t(-1);
        return;
    }
    c.x[0] = uint64_t(n);
}

void posix_lseek(CPU& c) {
    int fd = int(int32_t(c.x[0]));
    if (fd < kPosixFdBase) {
        if (!forward_sdk(c, "lseek")) c.x[0] = uint64_t(-1);
        return;
    }
    auto pfd = get_posix_fd(fd);
    if (!pfd) {
        set_guest_errno(c, EBADF);
        c.x[0] = uint64_t(-1);
        return;
    }
    std::lock_guard iolk(pfd->io_lock);
    int64_t off = int64_t(c.x[1]);
    int whence = int(int32_t(c.x[2]));
    int64_t next = pfd->pos;
    if (whence == 0) next = off;
    else if (whence == 1) next += off;
    else if (whence == 2) next = file_size_of(*pfd->file) + off;
    else {
        set_guest_errno(c, EINVAL);
        c.x[0] = uint64_t(-1);
        return;
    }
    if (next < 0) {
        set_guest_errno(c, EINVAL);
        c.x[0] = uint64_t(-1);
        return;
    }
    pfd->pos = next;
    c.x[0] = uint64_t(next);
}

void posix_fstat(CPU& c) {
    int fd = int(int32_t(c.x[0]));
    if (fd < kPosixFdBase) {
        if (!forward_sdk(c, "fstat")) c.x[0] = uint64_t(-1);
        return;
    }
    auto pfd = get_posix_fd(fd);
    if (!pfd) {
        set_guest_errno(c, EBADF);
        c.x[0] = uint64_t(-1);
        return;
    }
    write_linux_stat(c.x[1], false, file_size_of(*pfd->file));
    c.x[0] = 0;
}

void posix_stat(CPU& c) {
    std::string raw = cstr(c.x[0]);
    std::lock_guard lk(g_fs);
    std::string guest = normalize_posix_guest(raw);
    if (guest.find(':') == std::string::npos) {
        if (forward_sdk(c, "stat")) return;
        set_guest_errno(c, ENOENT);
        c.x[0] = uint64_t(-1);
        return;
    }
    bool is_dir = false;
    int64_t size = 0;
    if (!stat_guest(guest, is_dir, size)) {
        set_guest_errno(c, ENOENT);
        c.x[0] = uint64_t(-1);
        return;
    }
    write_linux_stat(c.x[1], is_dir, size);
    c.x[0] = 0;
}

void posix_ftruncate(CPU& c) {
    int fd = int(int32_t(c.x[0]));
    if (fd < kPosixFdBase) {
        if (!forward_sdk(c, "ftruncate")) c.x[0] = uint64_t(-1);
        return;
    }
    auto pfd = get_posix_fd(fd);
    if (!pfd || !pfd->writable || !pfd->file->f) {
        set_guest_errno(c, EBADF);
        c.x[0] = uint64_t(-1);
        return;
    }
    std::lock_guard lk(g_fs);
    std::fflush(pfd->file->f);
#if defined(_WIN32)
    bool ok = _chsize_s(_fileno(pfd->file->f), int64_t(c.x[1])) == 0;
#else
    bool ok = ftruncate(fileno(pfd->file->f), off_t(c.x[1])) == 0;
#endif
    c.x[0] = ok ? 0 : uint64_t(-1);
}

void posix_dup(CPU& c) {
    int fd = int(int32_t(c.x[0]));
    if (fd < kPosixFdBase) {
        if (!forward_sdk(c, "dup")) c.x[0] = uint64_t(-1);
        return;
    }
    std::lock_guard lk(g_fs);
    auto it = g_posix_fds.find(fd);
    if (it == g_posix_fds.end()) {
        set_guest_errno(c, EBADF);
        c.x[0] = uint64_t(-1);
        return;
    }
    int nfd = g_next_posix_fd++;
    g_posix_fds[nfd] = it->second;
    c.x[0] = uint64_t(nfd);
}

void posix_isatty(CPU& c) {
    int fd = int(int32_t(c.x[0]));
    if (fd < kPosixFdBase) {
        if (!forward_sdk(c, "isatty")) c.x[0] = 0;
        return;
    }
    c.x[0] = 0;
}

void posix_mkdir(CPU& c) {
    std::lock_guard lk(g_fs);
    std::string guest = normalize_posix_guest(cstr(c.x[0]));
    if (guest.find(':') == std::string::npos) {
        if (forward_sdk(c, "mkdir")) return;
        c.x[0] = uint64_t(-1);
        return;
    }
    fs::path p = resolve(guest);
    std::error_code ec;
    c.x[0] = (!p.empty() && fs::create_directories(p, ec)) || fs::is_directory(p, ec) ? 0 : uint64_t(-1);
}

void posix_unlink(CPU& c) {
    std::lock_guard lk(g_fs);
    std::string guest = normalize_posix_guest(cstr(c.x[0]));
    if (guest.find(':') == std::string::npos) {
        if (forward_sdk(c, "unlink")) return;
        c.x[0] = uint64_t(-1);
        return;
    }
    fs::path p = resolve(guest);
    std::error_code ec;
    c.x[0] = (!p.empty() && fs::remove(p, ec)) ? 0 : uint64_t(-1);
}

void posix_opendir(CPU& c) {
    std::lock_guard lk(g_fs);
    std::string guest = normalize_posix_guest(cstr(c.x[0]));
    if (guest.find(':') == std::string::npos) {
        if (forward_sdk(c, "opendir")) return;
        c.x[0] = 0;
        return;
    }
    Dir d;
    if (!open_guest_dir(guest, 3, d)) {
        set_guest_errno(c, ENOENT);
        c.x[0] = 0;
        return;
    }
    uint64_t h = g_next_posix_dir++;
    g_posix_dirs[h] = std::move(d);
    c.x[0] = h;
}

void posix_readdir_r(CPU& c) {  // (DIR*, dirent* entry, dirent** result)
    uint64_t dirp = c.x[0], entry = c.x[1], result = c.x[2];
    std::lock_guard lk(g_fs);
    auto it = g_posix_dirs.find(dirp);
    if (it == g_posix_dirs.end()) {
        if (forward_sdk(c, "readdir_r")) return;
        if (result) st<uint64_t>(result, 0);
        c.x[0] = EBADF;
        return;
    }
    Dir& d = it->second;
    if (d.pos >= d.count()) {
        if (result) st<uint64_t>(result, 0);
        c.x[0] = 0;
        return;
    }
    std::string name;
    bool is_dir = false;
    if (d.from_image) {
        name = d.image[d.pos].first;
        is_dir = d.image[d.pos].second.dir;
    } else {
        auto u8 = d.entries[d.pos].path().filename().u8string();
        name.assign(u8.begin(), u8.end());
        std::error_code ec;
        is_dir = d.entries[d.pos].is_directory(ec);
    }
    d.pos++;
    const size_t nlen = std::min<size_t>(name.size(), 255);
    const uint16_t reclen = uint16_t((19 + nlen + 1 + 7) & ~7);
    std::memset(reinterpret_cast<void*>(entry), 0, reclen);
    st<uint64_t>(entry + 0x00, d.pos);               // d_ino
    st<int64_t>(entry + 0x08, int64_t(d.pos));       // d_off
    st<uint16_t>(entry + 0x10, reclen);              // d_reclen
    st<uint8_t>(entry + 0x12, is_dir ? 4u : 8u);     // d_type (DT_DIR=4, DT_REG=8)
    std::memcpy(reinterpret_cast<void*>(entry + 0x13), name.c_str(), nlen);
    if (result) st<uint64_t>(result, entry);
    c.x[0] = 0;
}

void posix_closedir(CPU& c) {
    uint64_t dirp = c.x[0];
    std::lock_guard lk(g_fs);
    if (g_posix_dirs.erase(dirp) == 0) {
        if (forward_sdk(c, "closedir")) return;
        c.x[0] = uint64_t(-1);
        return;
    }
    c.x[0] = 0;
}

}  // namespace

NX_HLE("_ZN2nn2fs22QueryMountRomCacheSizeEPm", QueryMountRomCacheSize);
NX_HLE("_ZN2nn2fs8MountRomEPKcPvm", MountRom);
NX_HLE("_ZN2nn2fs31QueryMountAddOnContentCacheSizeEPmi", QueryMountAddOnContentCacheSize);
NX_HLE("_ZN2nn2fs31QueryMountAddOnContentCacheSizeEPmNS_13ApplicationIdEi", QueryMountAddOnContentCacheSizeApp);
NX_HLE("_ZN2nn2fs17MountAddOnContentEPKciPvm", MountAddOnContent);
NX_HLE("_ZN2nn2fs17MountAddOnContentEPKcNS_13ApplicationIdEiPvm", MountAddOnContentApp);
NX_HLE("_ZN2nn2fs17MountAddOnContentEPKci", MountAddOnContent);
NX_HLE("_ZN2nn2fs17MountAddOnContentEPKcNS_13ApplicationIdEi", MountAddOnContentApp);
NX_HLE("_ZN2nn2fs14EnsureSaveDataERKNS_7account3UidE", EnsureSaveData);
NX_HLE("_ZN2nn2fs13MountSaveDataEPKcRKNS_7account3UidE", MountSaveData);
NX_HLE("_ZN2nn2fs7UnmountEPKc", Unmount);
NX_HLE("_ZN2nn2fs10DeleteFileEPKc", DeleteFile);
NX_HLE("_ZN2nn2fs10CreateFileEPKcl", CreateFile);
NX_HLE("_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci", OpenFile);
NX_HLE("_ZN2nn2fs11GetFileSizeEPlNS0_10FileHandleE", GetFileSize);
NX_HLE("_ZN2nn2fs15CreateDirectoryEPKc", CreateDirectory);
NX_HLE("_ZN2nn2fs12GetEntryTypeEPNS0_18DirectoryEntryTypeEPKc", GetEntryType);
NX_HLE("_ZN2nn2fs9CloseFileENS0_10FileHandleE", CloseFile);
NX_HLE("_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvm", ReadFileOut);
NX_HLE("_ZN2nn2fs8ReadFileENS0_10FileHandleElPvm", ReadFile);
NX_HLE("_ZN2nn2fs9WriteFileENS0_10FileHandleElPKvmRKNS0_11WriteOptionE", WriteFile);
NX_HLE("_ZN2nn2fs9FlushFileENS0_10FileHandleE", FlushFile);
NX_HLE("_ZN2nn2fs25EnableGlobalFileDataCacheEPvm", EnableGlobalFileDataCache);
NX_HLE("_ZN2nn2fs26DisableGlobalFileDataCacheEv", DisableGlobalFileDataCache);
NX_HLE("_ZN2nn2fs6CommitEPKc", Commit);
NX_HLE("_ZN2nn2fs14CommitSaveDataEPKc", Commit);  // P4AU imports this one (the SDK's calls Commit inside itself)
NX_HLE("_ZN2nn2fs32EnableDefaultGlobalFileDataCacheEPvm", EnableGlobalFileDataCache);
NX_HLE("_ZN2nn2fs13OpenDirectoryEPNS0_15DirectoryHandleEPKci", OpenDirectory);
NX_HLE("_ZN2nn2fs13ReadDirectoryEPlPNS0_14DirectoryEntryENS0_15DirectoryHandleEl", ReadDirectory);
NX_HLE("_ZN2nn2fs14CloseDirectoryENS0_15DirectoryHandleE", CloseDirectory);
NX_HLE("_ZN2nn2fs22GetDirectoryEntryCountEPlNS0_15DirectoryHandleE", GetDirectoryEntryCount);
NX_HLE("_ZN2nn2fs20OpenCacheStorageListEPNS0_22CacheStorageListHandleE", OpenCacheStorageList);
NX_HLE("_ZN2nn2fs20ReadCacheStorageListEPiPNS0_16CacheStorageInfoENS0_22CacheStorageListHandleEi", ReadCacheStorageList);
NX_HLE("_ZN2nn2fs21CloseCacheStorageListENS0_22CacheStorageListHandleE", CloseCacheStorageList);
NX_HLE("_ZN2nn2fs18CreateCacheStorageEill", CreateCacheStorage);
NX_HLE("_ZN2nn2fs18DeleteCacheStorageEi", DeleteCacheStorage);
NX_HLE("_ZN2nn2fs17MountCacheStorageEPKci", MountCacheStorage);
NX_HLE("_ZN2nn2fs8MountRomEPKc", MountRom);
NX_HLE("_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvmRKNS0_10ReadOptionE", ReadFileOut);
NX_HLE("_ZN2nn2fs18IsSaveDataExistingERKNS_7account3UidE", IsSaveDataExisting);
NX_HLE("_ZN2nn2fs11SetFileSizeENS0_10FileHandleEl", SetFileSize);
NX_HLE("_ZN2nn2fs26DeleteDirectoryRecursivelyEPKc", DeleteDirectoryRecursively);

NX_HLE("open", posix_open);
NX_HLE("close", posix_close);
NX_HLE("read", posix_read);
NX_HLE("pread", posix_pread);
NX_HLE("write", posix_write);
NX_HLE("pwrite", posix_pwrite);
NX_HLE("lseek", posix_lseek);
NX_HLE("fstat", posix_fstat);
NX_HLE("stat", posix_stat);
NX_HLE("ftruncate", posix_ftruncate);
NX_HLE("dup", posix_dup);
NX_HLE("isatty", posix_isatty);
NX_HLE("mkdir", posix_mkdir);
NX_HLE("unlink", posix_unlink);
NX_HLE("opendir", posix_opendir);
NX_HLE("readdir_r", posix_readdir_r);
NX_HLE("closedir", posix_closedir);

void log_recent_files() {
    std::unique_lock lk(g_recent_lock, std::try_to_lock);
    if (!lk.owns_lock()) return;
    log("  last file opens (newest last; thread = host thread id):");
    for (uint64_t k = 0; k < kRecentOps; k++) {
        const RecentOp& r = g_recent[(g_recent_seq + k) % kRecentOps];
        if (r.seq) log("    #%llu thread %lld  %s", (unsigned long long)r.seq, (long long)r.thread, r.text);
    }
}

void set_save_dir(const std::string& dir) {
    g_save_override = dir;
    log("fs: save data from %s for this session", dir.c_str());
}

void add_virtual_file(const std::string& path, std::string data) {
    std::lock_guard lk(g_fs);
    g_virtual[virtual_key(fs::u8path(path))] = std::move(data);
}

std::string guest_to_host_path(const std::string& guest) {
    std::lock_guard lk(g_fs);
    fs::path p = resolve(guest);
    return p.empty() ? std::string() : utf8(p);
}

const nxi::GameImage::Entry* guest_to_image_entry(const std::string& guest, int* out_aoc) {
    const nxi::GameImage* img = game_image();
    if (!img) return nullptr;
    std::lock_guard lk(g_fs);
    std::string rel;
    int aoc = -1;
    if (!image_rel(guest, rel, aoc)) return nullptr;
    const nxi::GameImage::Entry* e = aoc >= 0 ? img->aoc_find(aoc, rel) : img->find(rel);
    if (!e || e->dir) return nullptr;
    if (out_aoc) *out_aoc = aoc;
    return e;
}

std::string read_game_file(const std::string& relative_to_romfs) {
    {
        std::lock_guard lk(g_fs);
        if (fs::path mp = mod_file(game_image_path(relative_to_romfs)); !mp.empty()) {
            if (FILE* f = plat::fopen_utf8(utf8(mp), "rb")) {
                std::string s;
                char buf[65536];
                size_t n;
                while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
                std::fclose(f);
                return s;
            }
        }
    }
    if (const nxi::GameImage* img = game_image()) {
        const nxi::GameImage::Entry* e = img->find(game_image_path(relative_to_romfs));
        if (!e || e->dir) return {};
        std::string s(size_t(e->size), '\0');
        s.resize(size_t(img->read(*e, 0, s.data(), e->size)));
        return s;
    }
    FILE* f = plat::fopen_utf8(utf8(data_root() / "extract" / "romfs" / fs::u8path(relative_to_romfs)), "rb");
    if (!f) return {};
    std::string s;
    char buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
    std::fclose(f);
    return s;
}

}  // namespace nx
