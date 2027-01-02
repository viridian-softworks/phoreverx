#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif
#endif
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <stdexcept>
#include <thread>

#include "gamertags.h"
#include "savesync.h"

namespace fs = std::filesystem;
using std::string;

#define KEEP          10                /* snapshots in the sync folder, and backups */
#define PARENTS_MAX   200
#define SAVE_MAX      (64u << 20)       /* bytes; PSO's is 1.4 MB */
#define MANIFEST      "phorever.ini"    /* in the zip; the name before 0.3.0, kept so that older saves still open */
#define STATE         "sync.ini"        /* the same in the save folder: the snapshot this save is */
#define READY         "sync.ready"      /* a whole save, to replace the one here */

/* What a save folder holds that is the player's, and the state that goes with it. */
static const char *const s_items[] = { "UDATA", "TDATA", "gamertags.ini", STATE };

struct File {
    string path, data;                  /* path: from the save folder, with '/' */
};
struct Save {
    std::vector<File> files;
    int64_t changed = 0;                /* Unix time */
};
/* A snapshot's identity. Its parents are every snapshot it came from, so "newer"
 * doesn't depend on the devices' clocks or on the old files still being there. */
struct Stamp {
    string id, device;
    std::vector<string> parents;
    int64_t time = 0;                   /* when the save last changed */
    string print;                       /* of the save's files */
    string same;                        /* the parent this save was taken from unchanged, if any */
};
struct Snapshot {
    fs::path file;
    Stamp stamp;
};

static bool s_on;                       /* sync_start has run, with a sync folder */
static std::vector<Snapshot> s_others;  /* sync_start's question */
static bool s_offer_local;
static std::vector<string> s_choices;

static bool has(const std::vector<string> &list, const string &s)
{
    return std::find(list.begin(), list.end(), s) != list.end();
}

static fs::path save_path() { return fs::u8path(save_folder()); }

/* ── Files ─────────────────────────────────────────────────── */

static string read_file(const fs::path &path)
{
    std::ifstream f(path, std::ios::binary);
    string data{ std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>() };
    if (!f.is_open() || f.bad())
        throw std::runtime_error("cannot read " + path.u8string());
    return data;
}

static void write_file(const fs::path &path, const string &data)
{
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(data.data(), (std::streamsize)data.size());
    f.close();
    if (!f)
        throw std::runtime_error("cannot write " + path.u8string());
}

/* Windows refuses while something (a virus scanner, the sync program) has a file open. */
static void move(const fs::path &from, const fs::path &to)
{
    std::error_code ec;
    for (int i = 0; i < 10; i++) {
        fs::rename(from, to, ec);
        if (!ec)
            return;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    throw std::runtime_error("cannot move " + from.u8string() + ": " + ec.message());
}

static int64_t unix_time(fs::file_time_type t)
{
    using namespace std::chrono;
    const auto ago = duration_cast<seconds>(fs::file_time_type::clock::now() - t);
    return (int64_t)std::time(nullptr) - (int64_t)ago.count();
}

static string time_text(int64_t t, const char *format)
{
    const time_t when = (time_t)t;
    struct tm tm = {};
    char text[64];
#if defined(_WIN32)
    localtime_s(&tm, &when);
#else
    localtime_r(&when, &tm);
#endif
    return string(text, strftime(text, sizeof text, format, &tm));
}

/* Letters, numbers, '-' and '_': it goes in file names and on the screen. */
static string plain(const string &s)
{
    string out;
    for (unsigned char c : s.substr(0, 32))
        out += isalnum(c) || c == '_' ? (char)c : '-';
    return out.empty() ? "Unknown" : out;
}

static string this_device()
{
#if defined(_WIN32)
    char name[MAX_COMPUTERNAME_LENGTH + 1] = "";
    DWORD n = sizeof name;
    GetComputerNameA(name, &n);
#elif defined(__ANDROID__)
    char name[PROP_VALUE_MAX] = "";     /* its host name is always localhost */
    __system_property_get("ro.product.model", name);
#else
    char name[256] = "";
    gethostname(name, sizeof name - 1);
#endif
    return plain(name);
}

/* One program at a time on a save. Held until the program ends. */
static bool lock_save()
{
    static fs::path locked;
    const fs::path path = save_path() / "sync.lock";
    if (path == locked)
        return true;
#if defined(_WIN32)
    static HANDLE handle = INVALID_HANDLE_VALUE;
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    if (handle != INVALID_HANDLE_VALUE)
        CloseHandle(handle);
    handle = h;
#else
    static int handle = -1;
    const int h = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (h < 0)
        return false;
    if (flock(h, LOCK_EX | LOCK_NB) != 0) {
        close(h);
        return false;
    }
    if (handle >= 0)
        close(handle);
    handle = h;
#endif
    locked = path;
    return true;
}

/* ── A save and its stamp ──────────────────────────────────── */

static Save read_save(const fs::path &root)
{
    Save save;
    size_t total = 0;
    const auto add = [&](const fs::path &p) {
        save.files.push_back({ p.lexically_relative(root).generic_u8string(), read_file(p) });
        total += save.files.back().data.size();
        if (total > SAVE_MAX)
            throw std::runtime_error("the save folder holds more than a save: " + root.u8string());
        save.changed = std::max(save.changed, unix_time(fs::last_write_time(p)));
    };
    for (const char *dir : { "UDATA", "TDATA" })
        if (fs::is_directory(root / dir))
            for (const auto &e : fs::recursive_directory_iterator(root / dir))
                if (e.is_regular_file())
                    add(e.path());
    if (fs::exists(root / "gamertags.ini") && fs::file_size(root / "gamertags.ini"))
        add(root / "gamertags.ini");
    std::sort(save.files.begin(), save.files.end(), [](const File &a, const File &b) { return a.path < b.path; });
    return save;
}

static string hex64(uint64_t v)
{
    char text[17];
    snprintf(text, sizeof text, "%016llx", (unsigned long long)v);
    return text;
}

/* FNV-1a: whether two saves are the same, not a protection against anyone. */
static string print_of(const Save &save)
{
    uint64_t h = 0xCBF29CE484222325ull;
    const auto mix = [&h](const string &s) {
        for (unsigned char c : s + '\0')
            h = (h ^ c) * 0x100000001B3ull;
    };
    for (const File &f : save.files) {
        mix(f.path);
        mix(std::to_string(f.data.size()));
        mix(f.data);
    }
    return hex64(h);
}

static string new_id()
{
    std::random_device r;
    return hex64((uint64_t)r() << 32 | r());
}

static string stamp_text(const Stamp &s)
{
    string t = "; Which snapshot of the save this is, for PhoreverX's sync folder.\r\nFormat = 1\r\nId = " + s.id +
               "\r\nDevice = " + s.device + "\r\nTime = " + std::to_string(s.time) + "\r\nSave = " + s.print + "\r\n";
    if (!s.same.empty())
        t += "Same = " + s.same + "\r\n";
    for (const string &p : s.parents)
        t += "Parent = " + p + "\r\n";
    return t;
}

/* No id: none, or not one this version reads. */
static Stamp stamp_read(const string &text)
{
    Stamp s;
    bool known = false;
    for (size_t at = 0; at < text.size(); ) {
        const size_t end = std::min(text.find('\n', at), text.size());
        string line = text.substr(at, end - at);
        at = end + 1;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const size_t eq = line.find(" = ");
        if (line[0] == ';' || eq == string::npos)
            continue;
        const string key = line.substr(0, eq), value = line.substr(eq + 3);
        if (key == "Format")
            known = value == "1";
        else if (key == "Id")
            s.id = value;
        else if (key == "Device")
            s.device = plain(value);
        else if (key == "Time")
            s.time = strtoll(value.c_str(), nullptr, 10);
        else if (key == "Save")
            s.print = value;
        else if (key == "Same")
            s.same = value;
        else if (key == "Parent" && s.parents.size() < PARENTS_MAX)
            s.parents.push_back(value);
    }
    return known ? s : Stamp();
}

static Stamp read_state(const fs::path &root)
{
    return fs::exists(root / STATE) ? stamp_read(read_file(root / STATE)) : Stamp();
}

static void write_state(const fs::path &root, const Stamp &s)
{
    write_file(root / (STATE ".new"), stamp_text(s));
    move(root / (STATE ".new"), root / STATE);
}

/* A new snapshot's stamp, which came from all of these and what they came from. */
static Stamp child_of(const std::vector<Stamp> &from, const string &device, int64_t time, const string &print)
{
    Stamp s;
    const auto add = [&s](const string &id) {
        if (!id.empty() && !has(s.parents, id) && s.parents.size() < PARENTS_MAX)
            s.parents.push_back(id);
    };
    s.id = new_id();
    s.device = device;
    s.time = time;
    s.print = print;
    for (const Stamp &f : from)
        add(f.id);
    for (const Stamp &f : from)
        for (const string &p : f.parents)
            add(p);
    return s;
}

/* ── Zip: stored, not compressed, with a CRC-32 for each file ── */

static uint32_t crc32(const string &data)
{
    static uint32_t table[256];
    if (!table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    uint32_t c = ~0u;
    for (unsigned char b : data)
        c = table[(c ^ b) & 0xFF] ^ (c >> 8);
    return ~c;
}

static void put(string &out, uint32_t v, int bytes)
{
    for (; bytes--; v >>= 8)
        out += (char)(v & 0xFF);
}

static uint32_t get(const string &in, size_t at, int bytes)
{
    uint32_t v = 0;
    if (at > in.size() || in.size() - at < (size_t)bytes)
        throw std::runtime_error("not a whole zip");
    for (int i = bytes; i--; )
        v = v << 8 | (unsigned char)in[at + (size_t)i];
    return v;
}

static string zip_make(const Save &save, const Stamp &stamp)
{
    std::vector<File> files{ { MANIFEST, stamp_text(stamp) } };
    files.insert(files.end(), save.files.begin(), save.files.end());
    string out, list;
    for (const File &f : files) {
        const uint32_t at = (uint32_t)out.size();
        string same;                    /* in both headers */
        put(same, 20, 2);               /* version needed */
        put(same, 0x800, 2);            /* UTF-8 names */
        put(same, 0, 2);                /* stored */
        put(same, 0, 2);                /* time */
        put(same, 0x21, 2);             /* date: 1980-01-01 */
        put(same, crc32(f.data), 4);
        put(same, (uint32_t)f.data.size(), 4);
        put(same, (uint32_t)f.data.size(), 4);
        put(same, (uint32_t)f.path.size(), 2);
        put(same, 0, 2);                /* extra */
        put(out, 0x04034B50, 4);
        out += same + f.path + f.data;
        put(list, 0x02014B50, 4);
        put(list, 20, 2);               /* made by */
        list += same;
        put(list, 0, 2);                /* comment */
        put(list, 0, 2);                /* disk */
        put(list, 0, 2);                /* attributes */
        put(list, 0, 4);
        put(list, at, 4);
        list += f.path;
    }
    const uint32_t at = (uint32_t)out.size();
    out += list;
    put(out, 0x06054B50, 4);
    put(out, 0, 4);
    put(out, (uint32_t)files.size(), 2);
    put(out, (uint32_t)files.size(), 2);
    put(out, (uint32_t)list.size(), 4);
    put(out, at, 4);
    put(out, 0, 2);
    return out;
}

/* Only what a snapshot holds, so a zip can't write anywhere else. */
static bool good_path(const string &path)
{
    if (path == "gamertags.ini")
        return true;
    if (path.compare(0, 6, "UDATA/") && path.compare(0, 6, "TDATA/"))
        return false;
    for (size_t at = 0; at <= path.size(); ) {
        const size_t end = std::min(path.find('/', at), path.size());
        if (end == at || path[end - 1] == '.' || path[end - 1] == ' ')
            return false;               /* also "." and ".." */
        at = end + 1;
    }
    for (unsigned char c : path)
        if (c < 32 || strchr("\\:*?\"<>|", c))
            return false;
    return true;
}

/* All of it, checked. Throws on anything not as zip_make makes it. */
static Save zip_read(const fs::path &path, Stamp &stamp)
{
    if (fs::file_size(path) > SAVE_MAX + (1u << 20))
        throw std::runtime_error("too large");
    const string in = read_file(path);
    if (in.size() < 22 || get(in, in.size() - 22, 4) != 0x06054B50)
        throw std::runtime_error("not a whole zip");
    const uint32_t count = get(in, in.size() - 12, 2);
    size_t at = get(in, in.size() - 6, 4);
    Save save;
    stamp = Stamp();
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t crc = get(in, at + 16, 4), size = get(in, at + 24, 4), name = get(in, at + 28, 2);
        const size_t local = get(in, at + 42, 4);
        if (get(in, at, 4) != 0x02014B50 || get(in, at + 10, 2) != 0 || get(in, at + 20, 4) != size ||
            get(in, local, 4) != 0x04034B50)
            throw std::runtime_error("not a zip PhoreverX made");
        const size_t data = local + 30 + get(in, local + 26, 2) + get(in, local + 28, 2);
        if (data > in.size() || in.size() - data < size || in.size() - at < 46 + (size_t)name)
            throw std::runtime_error("not a whole zip");
        File f{ in.substr(at + 46, name), in.substr(data, size) };
        if (crc32(f.data) != crc)
            throw std::runtime_error(f.path + " is damaged");
        at += 46 + (size_t)name + get(in, at + 30, 2) + get(in, at + 32, 2);
        if (f.path == MANIFEST)
            stamp = stamp_read(f.data);
        else if (good_path(f.path))
            save.files.push_back(std::move(f));
        else
            throw std::runtime_error("a file that is not a save's: " + f.path);
    }
    if (stamp.id.empty())
        throw std::runtime_error("not a snapshot this version reads");
    if (save.files.empty() || print_of(save) != stamp.print)
        throw std::runtime_error("its files are not the ones it lists");
    return save;
}

/* ── Replacing the save ────────────────────────────────────── */

/* The oldest first, by their names. */
static void prune_backups(const fs::path &dir)
{
    std::vector<fs::path> all;
    for (const auto &e : fs::directory_iterator(dir)) {
        const string name = e.path().filename().u8string();
        if (e.is_directory() && name.size() >= 17 && name.find_first_not_of("0123456789-") == string::npos)
            all.push_back(e.path());
    }
    std::sort(all.begin(), all.end());
    for (size_t i = 0; i + KEEP < all.size(); i++)
        fs::remove_all(all[i]);
}

/* sync.ready in, what was there to backups. After a crash halfway, the next start
 * does the rest: what is no longer in sync.ready is in its place already. */
static void finish_replace(const fs::path &root)
{
    const fs::path ready = root / READY;
    const string now = time_text(std::time(nullptr), "%Y-%m-%d-%H%M%S");
    fs::path backup = root / "backups" / now;
    std::vector<std::pair<fs::path, fs::path>> done;

    for (int n = 2; fs::exists(backup); n++)
        backup = root / "backups" / (now + "-" + std::to_string(n));
    fs::create_directories(backup);
    try {
        const auto step = [&done](const fs::path &from, const fs::path &to) {
            move(from, to);
            done.push_back({ from, to });
        };
        for (const char *item : s_items)
            if (fs::exists(ready / item)) {
                if (fs::exists(root / item))
                    step(root / item, backup / item);
                step(ready / item, root / item);
            }
    } catch (...) {
        for (auto i = done.rbegin(); i != done.rend(); ++i)
            move(i->second, i->first);
        std::error_code ec;
        fs::remove(backup, ec);
        throw;
    }
    std::error_code ec;                 /* the save is in place: nothing below undoes that */
    fs::remove_all(ready, ec);
    fs::remove(backup, ec);             /* only if empty */
    try {
        prune_backups(root / "backups");
    } catch (const std::exception &e) {
        fprintf(stderr, "[SYNC] old backups: %s\n", e.what());
    }
}

/* The save there is replaced whole, or left as it was. */
static void replace_save(const fs::path &root, const Save &save, const Stamp &stamp)
{
    const fs::path staging = root / "sync.new";

    fs::remove_all(staging);
    fs::create_directories(staging / "UDATA");
    fs::create_directories(staging / "TDATA");
    write_file(staging / "gamertags.ini", "");      /* every item, so the old ones all go */
    write_file(staging / STATE, stamp.id.empty() ? "" : stamp_text(stamp));
    for (const File &f : save.files) {
        const fs::path to = staging / fs::u8path(f.path);
        fs::create_directories(to.parent_path());
        write_file(to, f.data);
    }
    move(staging, root / READY);
    try {
        finish_replace(root);
    } catch (...) {
        std::error_code ec;
        fs::remove_all(root / READY, ec);
        throw;
    }
}

/* ── The sync folder ───────────────────────────────────────── */

/* The whole snapshots there. bad: how many were not. */
static std::vector<Snapshot> read_snapshots(const fs::path &folder, int &bad)
{
    std::vector<Snapshot> all;
    bad = 0;
    for (const auto &e : fs::directory_iterator(folder)) {
        const string name = e.path().filename().u8string();
        if (name.compare(0, 8, "Phorever") /* "Phorever-" before 0.3.0 */ || e.path().extension() != ".zip")
            continue;
        try {
            Snapshot s{ e.path(), {} };
            zip_read(s.file, s.stamp);
            if (std::none_of(all.begin(), all.end(), [&](const Snapshot &o) { return o.stamp.id == s.stamp.id; }))
                all.push_back(std::move(s));
        } catch (const std::exception &x) {
            fprintf(stderr, "[SYNC] %s left out: %s\n", name.c_str(), x.what());
            bad++;
        }
    }
    return all;
}

/* Written under another name first: the sync program should never take half a zip. */
static void publish(const fs::path &folder, const Save &save, const Stamp &stamp)
{
    const string name = "PhoreverX-" + time_text(stamp.time, "%Y-%m-%d-%H%M%S") + "-" + stamp.device +
                        "-" + stamp.id.substr(0, 4);
    const fs::path file = folder / (name + ".zip");
    const fs::path part = folder / ("." + name + ".tmp");
    std::error_code ec;

    try {
        write_file(part, zip_make(save, stamp));
        move(part, file);
    } catch (...) {
        fs::remove(part, ec);
        throw;
    }
    fprintf(stderr, "[SYNC] wrote %s\n", file.u8string().c_str());

    /* Only what this one came from: a save no one has chosen or left behind yet stays. */
    try {
        int bad;
        std::vector<Snapshot> old = read_snapshots(folder, bad);
        old.erase(std::remove_if(old.begin(), old.end(),
                                 [&](const Snapshot &s) { return !has(stamp.parents, s.stamp.id); }), old.end());
        std::sort(old.begin(), old.end(),
                  [](const Snapshot &a, const Snapshot &b) { return a.stamp.time > b.stamp.time; });
        for (size_t i = KEEP - 1; i < old.size(); i++)
            fs::remove(old[i].file, ec);
    } catch (const std::exception &e) {
        fprintf(stderr, "[SYNC] old snapshots: %s\n", e.what());
    }
}

static string named(const string &device, int64_t time)
{
    return device + ", " + time_text(time, "%Y-%m-%d %H:%M");
}

static void load(const Snapshot &from, const Stamp &as)
{
    Stamp read;
    const Save save = zip_read(from.file, read);
    if (read.id != from.stamp.id)
        throw std::runtime_error("the snapshot changed while it was read");
    replace_save(save_path(), save, as);
}

static SyncResult start(const fs::path &folder, string &message)
{
    const fs::path root = save_path();
    if (!fs::is_directory(folder)) {
        message = "The sync folder can't be found. Playing the save on this device.";
        return SYNC_DONE;
    }
    int bad;
    const std::vector<Snapshot> all = read_snapshots(folder, bad);
    const Save save = read_save(root);
    const bool empty = save.files.empty();
    const string print = print_of(save);
    const Stamp base = empty ? Stamp() : read_state(root);
    const bool changed = base.id.empty() || print != base.print;

    /* The newest of each line of play that this save doesn't already come from. */
    for (const Snapshot &s : all)
        if (s.stamp.id != base.id && !has(base.parents, s.stamp.id) &&
            std::none_of(all.begin(), all.end(), [&](const Snapshot &o) { return has(o.stamp.parents, s.stamp.id); }))
            s_others.push_back(s);
    std::sort(s_others.begin(), s_others.end(),
              [](const Snapshot &a, const Snapshot &b) { return a.stamp.time > b.stamp.time; });
    const bool behind = !changed && std::any_of(s_others.begin(), s_others.end(),
                                                [&](const Snapshot &s) { return has(s.stamp.parents, base.id); });

    if (s_others.empty()) {
        const bool there = std::any_of(all.begin(), all.end(), [&](const Snapshot &s) { return s.stamp.id == base.id; });
        if (!empty && (changed || !there)) {
            const Stamp now = changed ? child_of({ base }, this_device(), save.changed, print) : base;
            publish(folder, save, now);
            write_state(root, now);
        }
        message = bad ? "A save in the sync folder isn't complete yet. Playing the save on this device."
                : empty ? "The sync folder has no save yet." : "Your save is in the sync folder.";
        return SYNC_DONE;
    }
    const Snapshot &other = s_others[0];
    if (s_others.size() == 1 && other.stamp.print == print) {
        write_state(root, other.stamp);
        message = "Your save is in the sync folder.";
        return SYNC_DONE;
    }
    if (s_others.size() == 1 && (empty || behind)) {
        load(other, other.stamp);
        message = "Loaded the save from " + named(other.stamp.device, other.stamp.time) + ".";
        return SYNC_DONE;
    }
    s_offer_local = !empty && !behind;
    if (s_offer_local)
        s_choices.push_back("This device, " + time_text(changed ? save.changed : base.time, "%Y-%m-%d %H:%M"));
    for (const Snapshot &s : s_others)
        s_choices.push_back(named(s.stamp.device, s.stamp.time));
    return SYNC_ASK;
}

SyncResult sync_start(string &message)
{
    const char *folder = sync_folder();

    message.clear();
    s_on = false;
    s_others.clear();
    s_choices.clear();
    try {
        const bool unfinished = fs::exists(save_path() / READY);
        if (!*folder && !unfinished)
            return SYNC_OFF;
        fs::create_directories(save_path());
        if (!lock_save()) {
            message = "Not synced: another PhoreverX is using this save.";
            return SYNC_DONE;
        }
        if (unfinished)
            finish_replace(save_path());
        if (!*folder)
            return SYNC_OFF;
        s_on = true;
        const SyncResult r = start(fs::u8path(folder), message);
        fprintf(stderr, "[SYNC] %s\n", r == SYNC_ASK ? "saves went separate ways: asking" : message.c_str());
        return r;
    } catch (const std::exception &e) {
        fprintf(stderr, "[SYNC] %s\n", e.what());
        message = "Could not sync. Playing the save on this device.";
        return *folder ? SYNC_DONE : SYNC_OFF;
    }
}

const std::vector<string> &sync_choices()
{
    return s_choices;
}

/* The answer is a new snapshot that comes from all of them, so no device asks again. */
void sync_choose(int i, string &message)
{
    try {
        const fs::path root = save_path(), folder = fs::u8path(sync_folder());
        std::vector<Stamp> from;
        for (const Snapshot &s : s_others)
            from.push_back(s.stamp);
        from.push_back(read_state(root));
        if (s_offer_local && i == 0) {
            const Save save = read_save(root);
            const Stamp now = child_of(from, this_device(), save.changed, print_of(save));
            publish(folder, save, now);
            write_state(root, now);
            message = "Kept the save on this device.";
        } else {
            const Snapshot &s = s_others.at((size_t)(i - (s_offer_local ? 1 : 0)));
            Stamp now = child_of(from, s.stamp.device, s.stamp.time, s.stamp.print);
            now.same = s.stamp.id;
            load(s, now);
            message = "Loaded the save from " + named(s.stamp.device, s.stamp.time) + ".";
            publish(folder, read_save(root), now);      /* if it fails, the next start does it */
        }
    } catch (const std::exception &e) {
        fprintf(stderr, "[SYNC] %s\n", e.what());
        if (message.empty())
            message = "Could not sync. Playing the save on this device.";
    }
    fprintf(stderr, "[SYNC] %s\n", message.c_str());
}

/* A snapshot, if the save changed since the last. False: the game began saving. */
static bool snapshot(int (*saving)(void))
{
    const fs::path root = save_path(), folder = fs::u8path(sync_folder());
    const Save save = read_save(root);
    if (saving && saving())
        return false;
    const Stamp base = read_state(root);
    const string print = print_of(save);
    if (save.files.empty() || (!base.id.empty() && print == base.print))
        return true;
    if (!fs::is_directory(folder))
        throw std::runtime_error("the sync folder can't be found");
    const Stamp now = child_of({ base }, this_device(), save.changed, print);
    publish(folder, save, now);
    write_state(root, now);
    return !saving || !saving();
}

/* The game runs on until the process ends, and may begin a save at any moment:
 * then this waits for its end and looks again. */
void sync_end(int (*saving)(void))
{
    using namespace std::chrono;
    const auto until = steady_clock::now() + seconds(10);

    if (!s_on || !*sync_folder())       /* off, or turned off since */
        return;
    do {
        while (saving && saving() && steady_clock::now() < until)
            std::this_thread::sleep_for(milliseconds(20));
        try {
            if (snapshot(saving))
                return;
        } catch (const std::exception &e) {
            /* A file the game is writing can't be read either. */
            if (!saving || !saving()) {
                fprintf(stderr, "[SYNC] no snapshot, the next start makes it: %s\n", e.what());
                return;
            }
        }
    } while (steady_clock::now() < until);
    fprintf(stderr, "[SYNC] no snapshot, the next start makes it: the game was still saving\n");
}

/* ── Export and import ─────────────────────────────────────── */

static Save s_import;
static Stamp s_import_as;

string save_about()
{
    try {
        const Save save = read_save(save_path());
        return save.files.empty() ? "There is no save on this device yet."
                                  : "On this device: last changed " + time_text(save.changed, "%Y-%m-%d %H:%M");
    } catch (const std::exception &e) {
        fprintf(stderr, "[SYNC] %s\n", e.what());
        return "The save on this device can't be read.";
    }
}

static bool starts_with_ci(const string &s, const char *prefix)
{
    size_t i = 0;
    for (; prefix[i]; i++) {
        if (i >= s.size())
            return false;
        unsigned char a = (unsigned char)s[i];
        unsigned char b = (unsigned char)prefix[i];
        if (a >= 'A' && a <= 'Z') a = (unsigned char)(a + ('a' - 'A'));
        if (b >= 'A' && b <= 'Z') b = (unsigned char)(b + ('a' - 'A'));
        if (a != b)
            return false;
    }
    return true;
}

int64_t save_last_saved()
{
    int64_t char_time = 0, any_time = 0;
    try {
        std::error_code ec;
        const fs::path udata = save_path() / "UDATA";
        if (!fs::is_directory(udata, ec) || ec)
            return 0;
        for (fs::recursive_directory_iterator it(udata, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code fe;
            if (!it->is_regular_file(fe) || fe)
                continue;
            const auto wt = fs::last_write_time(it->path(), fe);
            if (fe)
                continue;
            const int64_t t = unix_time(wt);
            if (t > any_time)
                any_time = t;
            const string name = it->path().filename().u8string();
            if (starts_with_ci(name, "PSO_CHARACTER_") && t > char_time)
                char_time = t;
        }
    } catch (...) {
        return char_time > 0 ? char_time : any_time;
    }
    return char_time > 0 ? char_time : any_time;
}

string save_last_saved_text()
{
    const int64_t t = save_last_saved();
    if (t <= 0)
        return "No save on disk yet.";
    int64_t ago = (int64_t)std::time(nullptr) - t;
    if (ago < 0)
        ago = 0;
    if (ago < 5)
        return "Last saved just now.";
    if (ago < 60)
        return "Last saved " + std::to_string(ago) + " seconds ago.";
    if (ago < 3600) {
        const int64_t mins = ago / 60;
        return "Last saved " + std::to_string(mins) + (mins == 1 ? " minute ago." : " minutes ago.");
    }
    if (ago < 86400) {
        const int64_t hours = ago / 3600;
        const int64_t mins = (ago % 3600) / 60;
        string text = "Last saved " + std::to_string(hours) + (hours == 1 ? " hour" : " hours");
        if (mins > 0)
            text += " " + std::to_string(mins) + (mins == 1 ? " minute" : " minutes");
        return text + " ago.";
    }
    return "Last saved " + time_text(t, "%Y-%m-%d %H:%M") + ".";
}

string save_export_name()
{
    return "PhoreverX-" + time_text(std::time(nullptr), "%Y-%m-%d-%H%M%S") + "-" + this_device() + ".zip";
}

bool save_export(const string &to, string &message)
{
    fs::path file = fs::u8path(to), part;
    std::error_code ec;
    try {
        const fs::path root = save_path();
        const Save save = read_save(root);
        if (save.files.empty()) {
            message = "There is no save to export yet.";
            return false;
        }
        const string print = print_of(save);
        Stamp now = read_state(root);
        const bool changed = now.id.empty() || now.print != print;
        if (changed)
            now = child_of({ now }, this_device(), save.changed, print);
        if (fs::is_directory(file))
            file /= fs::u8path(save_export_name());
        part = file;
        part += ".tmp";
        write_file(part, zip_make(save, now));
        move(part, file);
        if (changed)
            write_state(root, now);
        message = "Your save was exported to " + file.u8string() + ".";
        return true;
    } catch (const std::exception &e) {
        fprintf(stderr, "[SYNC] %s\n", e.what());
        if (!part.empty())
            fs::remove(part, ec);
        message = "Could not write the file there.";
        return false;
    }
}

bool save_import_check(const string &path, string &about, string &warning, string &message)
{
    Stamp stamp;
    warning.clear();
    try {
        s_import = zip_read(fs::u8path(path), stamp);
    } catch (const std::exception &e) {
        fprintf(stderr, "[SYNC] %s: %s\n", path.c_str(), e.what());
        message = "That file isn't a whole PhoreverX save. Your save hasn't changed.";
        return false;
    }
    try {
        const fs::path root = save_path();
        const Save save = read_save(root);
        const Stamp base = read_state(root);
        const string print = print_of(save);
        if (print == stamp.print) {
            message = "That is the save this device already has.";
            return false;
        }
        const bool changed = !save.files.empty() && (base.id.empty() || print != base.print);
        about = named(stamp.device, stamp.time);
        if (save.files.empty() || (!changed && has(stamp.parents, base.id))) {
            s_import_as = stamp;        /* it goes on from this device's */
            return true;
        }
        /* The player's choice: newer than both, or a sync would bring the other back. */
        s_import_as = child_of({ stamp, base }, stamp.device, stamp.time, stamp.print);
        s_import_as.same = stamp.id;
        if (!changed && !base.same.empty() && has(stamp.parents, base.same))
            return true;                /* from another device's save, taken here as it was */
        warning = stamp.id == base.id || has(base.parents, stamp.id)
                      ? "This is an older save: the one on this device goes on from it."
                      : "The save on this device has play that this one doesn't.";
        return true;
    } catch (const std::exception &e) {
        fprintf(stderr, "[SYNC] %s\n", e.what());
        message = "The save on this device can't be read. Nothing has changed.";
        return false;
    }
}

bool save_import(string &message)
{
    try {
        fs::create_directories(save_path());
        if (!lock_save()) {
            message = "Not imported: another PhoreverX is using this save.";
            return false;
        }
        replace_save(save_path(), s_import, s_import_as);
        message = "Imported the save from " + named(s_import_as.device, s_import_as.time) + ".";
        return true;
    } catch (const std::exception &e) {
        fprintf(stderr, "[SYNC] %s\n", e.what());
        message = "Could not import it. Your save hasn't changed.";
        return false;
    }
}

const char *sync_folder_wrong(const char *path)
{
    std::error_code ec;
    const fs::path to = fs::weakly_canonical(fs::u8path(path), ec), save = fs::weakly_canonical(save_path(), ec);
    if (!fs::is_directory(to, ec))
        return "That folder can't be opened.";
    if (strlen(path) > 230)             /* a line of pso.ini */
        return "That folder's path is too long.";
    for (fs::path p = to; ; p = p.parent_path()) {
        if (p == save)
            return "The game keeps its own save there. Choose another folder.";
        if (p == p.parent_path())
            return nullptr;
    }
}

bool saves_to_usual_folder(string &message)
{
    try {
        const fs::path from = save_path(), to = fs::u8path(save_folder_usual());
        const Save save = read_save(from);
        fs::create_directories(to);
        replace_save(to, save, read_state(from));
        if (!save_folder_reset()) {
            message = "Could not save pso.ini.";
            return false;
        }
        message = "Your save is now in " + to.u8string() + ". A copy is still in " + from.u8string() + ".";
        return true;
    } catch (const std::exception &e) {
        fprintf(stderr, "[SYNC] %s\n", e.what());
        message = "Could not copy your save to the usual folder. Nothing has changed.";
        return false;
    }
}
