// The player's saves as ordinary files, in a folder they can choose.
//
// The title only knows the Xbox's hard disk: saves in folders named by a code
// (UDATA\45410054\14091AA11778\User 1, with the name in SaveMeta.xbx beside
// it), cache partitions, a partition table. All of that now lives in a scratch
// folder that is made at start and removed at the end. What the player has is
//
//   saves/User 1.sav           the title's own file, byte for byte
//   saves/Game Settings.sav
//   saves/backups/             each file as it was before a session changed it
//
// At start the plain files are laid out in the scratch folder the way the
// title expects; each time it closes a save it wrote, that one file is
// written back (to a temporary name, then renamed, so a save is never half
// there). A save folder from before this (UDATA and the Partition images) is
// taken over the first time.
//
// save_folder.txt beside the game names another folder for the saves, as in
// the Fight Night port: a missing folder is said, never quietly replaced; an
// empty one is offered this computer's saves; in-use.txt there names the
// computer playing from it.

#include "plain_saves.h"

#if defined(TW05_PLAIN_SAVES)

#include <SDL3/SDL.h>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "access_speech.h"

namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;

bool tw_save_intact(const uint8_t *data, size_t size);   // save_sign.cpp
extern "C" void (*g_xbox_file_hook)(const char *host_path, int removed);   // kernel_file.c
extern "C" void (*g_xbox_exit_hook)(void);   // kernel_hal.c: the title's own way out

namespace {

constexpr const char *kTitle = "Tiger Woods PGA TOUR 2005";
constexpr const char *kScratch = "TigerWoods05-";
constexpr size_t kBackupsKept = 5;   // of each save

std::recursive_mutex g_mu;
fs::path g_folder;    // the player's
fs::path g_local;     // the one beside the game
fs::path g_scratch;
fs::path g_lock;      // in-use.txt we wrote
std::string g_lock_text;
std::set<fs::path> g_backed_up;       // this session
std::map<fs::path, fs::path> g_plain; // a file in the scratch folder -> the player's
std::set<fs::path> g_waiting;         // written before its name was known

#if defined(_WIN32)
int pid_now() { return static_cast<int>(GetCurrentProcessId()); }
bool pid_gone(int pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!h) return GetLastError() == ERROR_INVALID_PARAMETER;
    DWORD code = 0;
    const bool gone = GetExitCodeProcess(h, &code) && code != STILL_ACTIVE;
    CloseHandle(h);
    return gone;
}
#else
int pid_now() { return static_cast<int>(getpid()); }
bool pid_gone(int pid) { return kill(pid, 0) != 0 && errno == ESRCH; }
#endif

// For the log: a path as text.
std::string ps(const fs::path &p) { return p.string(); }

bool read(const fs::path &p, Bytes &out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), {});
    return !f.bad();
}

// All of it, or the old file stays.
bool write(const fs::path &p, const Bytes &d) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    const fs::path tmp = p.parent_path() / ("." + p.filename().string() + ".new");
#if defined(_WIN32)
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    size_t at = 0;
    while (at < d.size()) {
        DWORD n = 0;
        const DWORD want = static_cast<DWORD>(std::min<size_t>(d.size() - at, 1u << 30));
        if (!WriteFile(h, d.data() + at, want, &n, nullptr) || n == 0) break;
        at += n;
    }
    bool ok = at == d.size() && FlushFileBuffers(h);
    ok = CloseHandle(h) && ok;
    if (ok && !MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) ok = false;
#else
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;
    size_t at = 0;
    while (at < d.size()) {
        const ssize_t n = ::write(fd, d.data() + at, d.size() - at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        at += static_cast<size_t>(n);
    }
    bool ok = at == d.size() && ::fsync(fd) == 0;
    ok = ::close(fd) == 0 && ok;
    if (ok) fs::rename(tmp, p, ec);
#endif
    if (!ok || ec) {
        std::error_code e2;
        fs::remove(tmp, e2);
        return false;
    }
    return true;
}

std::string lower(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string stamp() {
    const std::time_t now = std::time(nullptr);
    char b[32];
    std::strftime(b, sizeof b, "%Y-%m-%d %H%M%S", std::localtime(&now));
    return b;
}

// A name that can be a file here and on Windows; %XX for what cannot.
std::string to_file(const std::string &s) {
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 32 || std::strchr("/\\:*?\"<>|%", c) || (c == '.' && (i == 0 || i + 1 == s.size()))) {
            char b[4];
            std::snprintf(b, sizeof b, "%%%02X", c);
            o += b;
        } else {
            o += static_cast<char>(c);
        }
    }
    return o;
}

std::string from_file(const std::string &s) {
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            o += static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            o += s[i];
        }
    }
    return o;
}

// SaveMeta.xbx: UTF-16 "Name=User 1". Empty if it is not there yet.
std::string meta_name(const fs::path &save) {
    Bytes d;
    if (!read(save / "SaveMeta.xbx", d) || d.size() < 2 || d[0] != 0xFF || d[1] != 0xFE) return {};
    std::string s;
    for (size_t i = 2; i + 1 < d.size(); i += 2) {
        const unsigned c = d[i] | d[i + 1] << 8;
        if (c < 0x80) s += static_cast<char>(c);
        else if (c < 0x800) { s += static_cast<char>(0xC0 | c >> 6); s += static_cast<char>(0x80 | (c & 63)); }
        else { s += static_cast<char>(0xE0 | c >> 12); s += static_cast<char>(0x80 | (c >> 6 & 63)); s += static_cast<char>(0x80 | (c & 63)); }
    }
    size_t a = s.find("Name=");
    if (a == std::string::npos) return {};
    a += 5;
    return s.substr(a, s.find_first_of("\r\n", a) - a);
}

Bytes meta(const std::string &name) {
    Bytes o{0xFF, 0xFE};
    const std::string s = "Name=" + name + "\r\n";
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        unsigned v = c;
        size_t n = 1;
        if (c >= 0xE0 && i + 2 < s.size()) { v = (c & 15u) << 12 | (s[i + 1] & 63u) << 6 | (s[i + 2] & 63u); n = 3; }
        else if (c >= 0xC0 && i + 1 < s.size()) { v = (c & 31u) << 6 | (s[i + 1] & 63u); n = 2; }
        o.push_back(static_cast<uint8_t>(v));
        o.push_back(static_cast<uint8_t>(v >> 8));
        i += n;
    }
    return o;
}

// The folder code the title gave these two; any 12 hex digits do for others
// (it finds a save by the name in its SaveMeta.xbx).
std::string code(const std::string &name) {
    if (name == "User 1") return "14091AA11778";
    if (name == "Game Settings") return "CB074ECEE314";
    uint64_t h = 0xCBF29CE484222325u;
    for (const char c : name) h = (h ^ static_cast<unsigned char>(c)) * 0x100000001B3u;
    char b[16];
    std::snprintf(b, sizeof b, "%012llX", static_cast<unsigned long long>(h >> 16));
    return b;
}

fs::path title_dir(const fs::path &root) { return root / "UDATA" / "45410054"; }

fs::path plain_path(const std::string &save, const std::string &file) {
    if (save == file) return fs::path(to_file(save) + ".sav");
    return fs::path(to_file(save)) / (to_file(file) + ".sav");
}

// --- the player's folder -------------------------------------------------------

// Copies a file about to change (or go) to backups/, once a session.
void back_up(const fs::path &p, bool always) {
    std::error_code ec;
    if (!fs::exists(p, ec) || (!always && g_backed_up.count(p))) return;
    g_backed_up.insert(p);
    std::string flat = p.lexically_relative(g_folder).generic_string();
    for (char &c : flat) if (c == '/') c = '-';
    const std::string stem = flat.substr(0, flat.size() - p.extension().string().size());
    const fs::path dir = g_folder / "backups";
    Bytes d;
    if (!read(p, d) || !write(dir / (stem + " " + stamp() + p.extension().string()), d)) return;
    std::vector<fs::path> old;
    const size_t len = stem.size() + 1 + 17 + p.extension().string().size();   // "<stem> 2026-12-31 235959.sav"
    for (const auto &e : fs::directory_iterator(dir, ec)) {
        const std::string n = e.path().filename().string();
        if (n.size() == len && n.compare(0, stem.size() + 1, stem + " ") == 0) old.push_back(e.path());
    }
    std::sort(old.begin(), old.end());
    for (size_t i = 0; i + kBackupsKept < old.size(); i++) fs::remove(old[i], ec);
}

// The player's file for one in the scratch folder. False: not a save, or its name is not known yet (waits).
bool plain_for(const fs::path &file, fs::path &out) {
    const fs::path rel = file.lexically_relative(g_scratch);
    std::vector<std::string> part;
    for (const auto &c : rel) part.push_back(c.string());
    if (part.size() < 2 || part[0] == "..") return false;
    const std::string top = lower(part[0]);
    const bool xbx = lower(file.extension().string()) == ".xbx";
    if (top == "udata" && part[1] == "45410054") {
        if (part.size() != 4 || xbx) return false;   // the dashboard's pictures, and the name kept in our file's own
        if (const auto it = g_plain.find(file); it != g_plain.end()) { out = it->second; return true; }
        const std::string name = meta_name(file.parent_path());
        if (name.empty()) {
            g_waiting.insert(file);
            return false;
        }
        out = g_folder / plain_path(name, part[3]);
        g_plain[file] = out;
        return true;
    }
    if (top == "udata" || top == "tdata" || top == "userdata" || top == "titledata") {
        out = g_folder / "other" / rel;   // nothing known writes here; kept if something does
        return true;
    }
    return false;
}

void trouble(const std::string &why) {
    std::fprintf(stderr, "[SAVE] %s\n", why.c_str());
    AccessSay(why);
}

void put(const fs::path &file) {
    std::error_code ec;
    fs::path to;
    Bytes d, have;
    if (!fs::is_regular_file(file, ec) || !plain_for(file, to)) return;
    g_waiting.erase(file);
    if (!read(file, d)) return;
    const bool there = read(to, have);
    if (there && have == d) return;
    // Between two writes of one save it does not add up; the last one does.
    if (to.extension() == ".sav" && there && !tw_save_intact(d.data(), d.size()) && tw_save_intact(have.data(), have.size())) {
        std::fprintf(stderr, "[SAVE] %s is not complete yet\n", ps(to.filename()).c_str());
        return;
    }
    // A drive that went away must not come back as a new folder under its name.
    const bool folder = fs::is_directory(g_folder, ec);
    if (folder) back_up(to, false);
    if (folder && write(to, d)) {
        std::fprintf(stderr, "[SAVE] saved %s\n", to.string().c_str());
        return;
    }
    const fs::path copy = g_local / "backups" / (to.stem().string() + " not saved " + stamp() + ".sav");
    const bool kept = write(copy, d);
    trouble("Could not save " + to.stem().string() + " to your save folder. " +
            (kept ? "A copy is in the backups folder in saves, beside the game." : "It could not be copied either."));
}

void file_hook(const char *path, int removed) {
    std::lock_guard lk(g_mu);
    if (g_scratch.empty()) return;
#if defined(_WIN32)
    const fs::path p = fs::path(reinterpret_cast<const char8_t *>(path)).lexically_normal();
#else
    const fs::path p(path);
#endif
    const std::string s = p.string(), root = (g_scratch / "").string();
    if (s.compare(0, root.size(), root) != 0) return;
    std::error_code ec;
    if (!removed) {
        put(p);
        for (const fs::path &w : std::set<fs::path>(g_waiting)) put(w);
        return;
    }
    g_waiting.erase(p);
    if (fs::exists(p, ec)) return;
    const auto it = g_plain.find(p);
    if (it == g_plain.end()) return;
    back_up(it->second, true);
    fs::remove(it->second, ec);
    std::fprintf(stderr, "[SAVE] deleted %s (a copy is in backups)\n", it->second.string().c_str());
    g_plain.erase(it);
}

// --- a save folder from before -------------------------------------------------

// UDATA (the title's folders, or a save just imported into them) and the partition images.
void take_over(const fs::path &folder) {
    std::error_code ec;
    const fs::path old = title_dir(folder);
    bool all = true, any = false;
    if (fs::is_directory(old, ec)) {
        for (const auto &e : fs::directory_iterator(old, ec)) {
            if (!e.is_directory(ec)) continue;
            const std::string name = meta_name(e.path());
            for (const auto &f : fs::directory_iterator(e.path(), ec)) {
                if (!f.is_regular_file(ec) || lower(f.path().extension().string()) == ".xbx") continue;
                Bytes d, have;
                if (name.empty() || !read(f.path(), d)) { all = false; continue; }
                fs::path to = folder / plain_path(name, f.path().filename().string());
                if (read(to, have) && have != d) {
                    // Another profile: the next free one. Anything else: ours is the newer, theirs goes to backups below.
                    if (name.compare(0, 5, "User ") != 0) continue;
                    bool done = false;
                    for (int n = 1; n <= 8 && !done; n++) {
                        const std::string u = "User " + std::to_string(n);
                        to = folder / plain_path(u, u);
                        done = !read(to, have) || have == d;
                    }
                    if (!done) { all = false; continue; }
                }
                Bytes check;
                if (!write(to, d) || !read(to, check) || check != d) { all = false; continue; }
                any = true;
                std::fprintf(stderr, "[SAVE] %s is now %s\n", ps(f.path().lexically_relative(folder)).c_str(), ps(to.lexically_relative(folder)).c_str());
            }
        }
    }
    if (!all) {
        std::fprintf(stderr, "[SAVE] the old UDATA folder was left as it is: not all of it could be read\n");
        return;
    }
    // The old folders go to backups if they hold anything, the empty ones go.
    const fs::path keep = folder / "backups" / ("Xbox layout " + stamp());
    for (const char *n : {"UDATA", "TDATA", "TitleData", "UserData", "resign_backup"}) {
        const fs::path p = folder / n;
        if (!fs::is_directory(p, ec)) continue;
        bool files = false;
        for (const auto &e : fs::recursive_directory_iterator(p, ec)) files |= e.is_regular_file(ec);
        if (!files) {
            fs::remove_all(p, ec);
            continue;
        }
        if (std::strcmp(n, "UDATA") != 0 && std::strcmp(n, "resign_backup") != 0) {
            fs::create_directories(folder / "other", ec);
            fs::copy(p, folder / "other" / n, fs::copy_options::recursive | fs::copy_options::skip_existing, ec);
        }
        fs::create_directories(keep, ec);
        fs::rename(p, keep / n, ec);
        if (ec) std::fprintf(stderr, "[SAVE] could not move %s: %s\n", ps(p).c_str(), ec.message().c_str());
    }
    uintmax_t freed = 0;
    for (int i = 0; i <= 5; i++) {   // blank devices this runtime made: a partition table, and a cache formatted at each start
        const fs::path p = folder / ("Partition" + std::to_string(i) + ".img");
        const uintmax_t size = fs::file_size(p, ec);
        if (!ec && fs::remove(p, ec)) freed += size;
    }
    for (const char *n : {"Cache", "SystemData", "TitleCache"}) fs::remove(folder / n, ec);   // if empty
    if (any || freed) std::fprintf(stderr, "[SAVE] save folder tidied, %.1f GB freed\n", static_cast<double>(freed) / 1e9);
}

// --- the scratch folder ----------------------------------------------------------

fs::path scratch_root() {
#if defined(__ANDROID__)
    return fs::absolute("scratch");
#else
    std::error_code ec;
    const fs::path t = fs::temp_directory_path(ec);
    return ec ? fs::path("/tmp") : t;
#endif
}

// Left by a copy of the game that did not end properly.
void sweep(const fs::path &root) {
    std::error_code ec;
    std::vector<fs::path> gone;
    for (const auto &e : fs::directory_iterator(root, fs::directory_options::skip_permission_denied, ec)) {
        const std::string n = e.path().filename().string();
        if (n.compare(0, std::strlen(kScratch), kScratch) != 0 || !e.is_directory(ec)) continue;
        const int pid = std::atoi(n.c_str() + std::strlen(kScratch));
        if (pid > 0 && (pid == pid_now() || pid_gone(pid))) gone.push_back(e.path());
    }
    for (const fs::path &p : gone) fs::remove_all(p, ec);
}

void lay_out_one(const fs::path &plain, const std::string &save, const std::string &file) {
    Bytes d;
    if (!read(plain, d)) {
        std::fprintf(stderr, "[SAVE] cannot read %s\n", ps(plain).c_str());
        return;
    }
    const fs::path dir = title_dir(g_scratch) / code(save);
    if (write(dir / file, d) && write(dir / "SaveMeta.xbx", meta(save))) g_plain[dir / file] = plain;
}

void lay_out() {
    std::error_code ec;
    int n = 0;
    for (const auto &e : fs::directory_iterator(g_folder, ec)) {
        const std::string name = e.path().filename().string();
        if (name[0] == '.') continue;
        if (e.is_regular_file(ec) && lower(e.path().extension().string()) == ".sav") {
            const std::string s = from_file(e.path().stem().string());
            lay_out_one(e.path(), s, s);
            n++;
        } else if (e.is_directory(ec) && name != "backups" && name != "import_backup" && name != "other") {
            for (const auto &f : fs::directory_iterator(e.path(), ec)) {
                if (!f.is_regular_file(ec) || lower(f.path().extension().string()) != ".sav" || f.path().filename().string()[0] == '.') continue;
                lay_out_one(f.path(), from_file(name), from_file(f.path().stem().string()));
                n++;
            }
        }
    }
    if (fs::is_directory(g_folder / "other", ec))
        fs::copy(g_folder / "other", g_scratch, fs::copy_options::recursive | fs::copy_options::skip_existing, ec);
    std::fprintf(stderr, "[SAVE] %d save(s) from %s\n", n, g_folder.string().c_str());
}

// --- save_folder.txt ---------------------------------------------------------------

bool headless() {
    const char *v = std::getenv("RECOMP_HEADLESS");
    return v && *v && *v != '0';
}

// Yes: the first button. test_answer: for runs with nobody there.
bool ask(const std::string &text, const char *yes, const char *no) {
    std::fprintf(stderr, "[SAVE] asked: %s\n", text.c_str());
    if (headless()) {
        const char *v = std::getenv("TW05_SAVE_ANSWER");
        return !v || *v != '0';
    }
    const SDL_MessageBoxButtonData buttons[] = {{SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, no},
                                                {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, yes}};
    const SDL_MessageBoxData m{SDL_MESSAGEBOX_WARNING, nullptr, kTitle, text.c_str(), 2, buttons, nullptr};
    int hit = 0;
    return SDL_ShowMessageBox(&m, &hit) && hit == 1;
}

std::string trim(std::string s) {
    while (!s.empty() && std::strchr("\r\n \t\"", s.back())) s.pop_back();
    size_t a = 0;
    while (a < s.size() && std::strchr(" \t\"", s[a])) a++;
    return s.substr(a);
}

std::string computer() {
#if defined(_WIN32)
    const char *n = std::getenv("COMPUTERNAME");
    return n && *n ? n : "this computer";
#else
    char n[256] = {};
    return gethostname(n, sizeof n - 1) == 0 && n[0] ? n : "this computer";
#endif
}

bool has_saves(const fs::path &p) {
    std::error_code ec;
    if (fs::is_directory(title_dir(p), ec)) return true;
    for (const auto &e : fs::directory_iterator(p, ec))
        if (lower(e.path().extension().string()) == ".sav") return true;
    return false;
}

fs::path chosen_folder(const fs::path &local) {
    std::string path;
    if (const char *v = std::getenv("RECOMP_SAVE_DIR"); v && *v) {
        path = v;
#if defined(_WIN32)
        _putenv("RECOMP_SAVE_DIR=");
#else
        unsetenv("RECOMP_SAVE_DIR");
#endif
        // the kernel would send the title's saves straight there
    } else {
        const fs::path file = "save_folder.txt";
        std::error_code ec;
        if (!fs::exists(file, ec)) {
            std::ofstream(file) << "# Where the game keeps its saves. Put a folder's full path on a line of its own below, without a #, such as\n"
                                   "#   ~/Documents/Tiger Woods saves   (~ is your home folder; on Windows a path such as D:\\Tiger Woods saves works too)\n"
                                   "# It can be in a folder that iCloud Drive, Google Drive or another sync app shares between your computers.\n"
                                   "# With no path, the saves stay in the saves folder beside the game. An empty folder is offered this\n"
                                   "# computer's saves the first time.\n";
            return local;
        }
        std::ifstream in(file);
        for (std::string line; path.empty() && std::getline(in, line);)
            if (line = trim(line); !line.empty() && line[0] != '#') path = line;
    }
    if (path.empty()) return local;
    if (path == "~" || path.compare(0, 2, "~/") == 0)
        if (const char *home = std::getenv("HOME") ? std::getenv("HOME") : std::getenv("USERPROFILE")) path = home + path.substr(1);
    std::error_code ec;
    const fs::path chosen = fs::absolute(path, ec);
    if (!fs::is_directory(chosen, ec)) {
        if (fs::is_directory(chosen.parent_path(), ec)) fs::create_directory(chosen, ec);
        if (!fs::is_directory(chosen, ec)) {
            if (!ask("Your save folder is not there: " + path + "\n\nIs the drive connected, or the sync app running? You can play with the "
                     "saves on this computer this time, or quit and try again.", "Play", "Quit"))
                std::exit(0);
            return local;
        }
    }
    if (!has_saves(chosen) && has_saves(local) &&
        ask("Your save folder has no saves in it yet: " + path + "\n\nCopy this computer's saves into it? They also stay where they are.",
            "Copy", "Start empty")) {
        take_over(local);
        for (const auto &e : fs::directory_iterator(local, ec)) {
            const std::string n = e.path().filename().string();
            if (n == "backups" || n == "import_backup" || n[0] == '.') continue;
            std::error_code e2;
            fs::copy(e.path(), chosen / n, fs::copy_options::recursive | fs::copy_options::skip_existing, e2);
            if (e2) std::fprintf(stderr, "[SAVE] could not copy %s: %s\n", n.c_str(), e2.message().c_str());
        }
    }
    const fs::path lock = chosen / "in-use.txt";
    const std::string me = computer();
    if (std::ifstream l(lock); l) {
        std::string who, since;
        std::getline(l, who);
        std::getline(l, since);
        who = trim(who);
        if (!who.empty() && who != me &&
            ask("Your saves look in use on " + who + (since.empty() ? "" : ", since " + trim(since)) + ", or the game closed there without "
                "tidying up.\n\nPlay with the saves on this computer this time, so the two never write the same files, or use the shared "
                "saves anyway?", "This computer's saves", "Shared saves"))
            return local;
    }
    const std::time_t now = std::time(nullptr);
    char when[64] = {};
    std::strftime(when, sizeof when, "%Y-%m-%d %H:%M", std::localtime(&now));
    g_lock_text = me + "\n" + when + "\n";
    std::ofstream(lock, std::ios::binary) << g_lock_text;
    g_lock = lock;
    return chosen;
}

}  // namespace

fs::path tw_plain_saves_begin(const fs::path &local, bool may_ask) {
    std::error_code ec;
    std::lock_guard lk(g_mu);
    fs::create_directories(local, ec);
    g_local = local;
    std::atexit(tw_plain_saves_end);
    g_folder = may_ask ? chosen_folder(local) : local;
    take_over(g_folder);
    const fs::path root = scratch_root();
    fs::create_directories(root, ec);
    sweep(root);
    g_scratch = root / (kScratch + std::to_string(pid_now()));
    if (!fs::create_directories(g_scratch, ec) && !fs::is_directory(g_scratch, ec)) {
        std::fprintf(stderr, "[SAVE] cannot make %s: %s\n", ps(g_scratch).c_str(), ec.message().c_str());
        std::exit(1);
    }
    g_scratch = fs::canonical(g_scratch, ec);
    lay_out();
    g_xbox_file_hook = file_hook;
    g_xbox_exit_hook = tw_plain_saves_end;
    return g_scratch;
}

extern "C" void tw_plain_saves_end(void) {
    std::lock_guard lk(g_mu);
    std::error_code ec;
    if (!g_scratch.empty()) {
        // A save still open for writing at the end.
        const fs::path dir = title_dir(g_scratch);
        for (const auto &e : fs::recursive_directory_iterator(dir, ec))
            if (e.is_regular_file(ec)) {
                Bytes d;
                if (lower(e.path().extension().string()) != ".xbx" && read(e.path(), d) && tw_save_intact(d.data(), d.size())) put(e.path());
            }
        g_xbox_file_hook = nullptr;
        fs::remove_all(g_scratch, ec);
        g_scratch.clear();
    }
    if (!g_lock.empty()) {
        std::ifstream in(g_lock);
        const std::string have((std::istreambuf_iterator<char>(in)), {});
        in.close();
        if (have == g_lock_text) fs::remove(g_lock, ec);
        g_lock.clear();
    }
}

#endif  // TW05_PLAIN_SAVES
