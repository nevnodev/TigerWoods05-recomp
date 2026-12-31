// access_golf.cpp - golf by ear and from the PC keyboard and mouse (TW05_ACCESS_GOLF, on by default).
//
// The reader (access_menus.cpp) hands over each frame's texts on a course. The shot HUD is the club and its distance
// and the shot type bottom left, the lie, its quality and the wind bottom right, and a top panel that takes turns
// between the player (shot number, yards to the hole, score) and the hole (par, handicap, number). Once it holds still
// the player hears where they stand and what is in hand; then each change: the club, the shot type, the wind.
//
// The PC controls follow the PC release's (its box's control summary), on top of the pad, while the HUD is up:
//   Space              swing, with the power set by the number keys (1 is 10%, 0 is 100%), at one steady tempo
//   comma / period     club down / up (the mouse wheel too)
//   [ / ]              shot type
//   /                  the putter
//   left / right       aim (the pad's d-pad, as ever)
//   left mouse held    TrueSwing: pull the mouse back for the backswing, push it forward to swing
//   I, H               say the shot again, say the hole
//   M                  the mulligan, on a shot's result
// (W A S D, J K L and the keypad's arrows, the pad's sticks elsewhere, do nothing then: they would swing.)
// and on a green, where a putt rolls to its target (a full stroke, whatever the power):
//   up / down          the target further / nearer (the d-pad), spoken once it stops ("target 2 feet long")
//   left / right       the target across
//   T                  where the target is, and the hole
//   C                  the target to where the caddy reads the putt; then Space
// and in the menus the mouse wheel moves, the left button selects and the right goes back.
#include "access_golf.h"

#include <algorithm>
#include <cctype>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <random>
#include <regex>
#include <string>

#include <SDL3/SDL.h>

#include "access_speech.h"
#include "access_typing.h"

extern "C" int tw_gfx_in_world(void);  // gfx_nv2a.cpp
extern "C" ptrdiff_t g_xbox_mem_offset;  // the guest's RAM in ours
#if defined(_WIN32)
bool AccessScanOn();  // TEMP access_scan.cpp
void AccessScanSnap(int i);
void AccessScanReport(const char* what);
void AccessScanDump(int n, const char* tag);
#else
static bool AccessScanOn() { return false; }
static void AccessScanDump(int, const char*) {}
#endif

namespace access_golf {
namespace {

using Clock = std::chrono::steady_clock;
constexpr uint16_t kDpadUp = 0x0001, kDpadDown = 0x0002, kDpadLeft = 0x0004, kDpadRight = 0x0008;
enum { kA, kB, kX, kY, kBlack, kWhite, kLTrig, kRTrig };

// The golf keys and speech are for screen reader users: on while one runs, unless TW05_ACCESS_GOLF says (1 on, 0 off),
// so the keys the vanilla game's players have bound are left to them.
bool GolfOn() {
    static const int forced = [] {
        const char* v = std::getenv("TW05_ACCESS_GOLF");
        return v && *v ? (*v == '0' ? 0 : 1) : -1;
    }();
    return forced >= 0 ? forced == 1 : AccessReaderRunning();
}
const bool g_dump = [] { const char* v = std::getenv("TW05_ACCESS_DUMP"); return v && *v && *v != '0'; }();

// ---- the HUD --------------------------------------------------------------------------------------------------

struct Hud {
    std::string club, dist, type, wind, lie, quality;  // bottom
    std::string shot, to_pin, score;                    // the player's panel
    std::string par, hcp, hole;                         // the hole's panel
    std::string aim;                                    // the aim marker's height
    std::string read;                                   // the caddy's read of a putt: "AIM: 10 IN LONG"
};

std::mutex g_lock;  // the HUD said and the one in hand, read by the keys' thread
Hud g_hud, g_said;
std::atomic<int> g_hud_frames{0};      // frames since the HUD was last seen (large: none)
std::atomic<bool> g_mulligan{false};  // a shot's result is up with its mulligan offer
std::atomic<bool> g_mulligan_taken{false};
std::atomic<bool> g_hud_up{false};

bool Has(const std::string& s, const char* w) { return s.find(w) != std::string::npos; }

bool IsClub(const std::string& s) {
    return Has(s, "WOOD") || Has(s, "IRON") || Has(s, "WEDGE") || Has(s, "DRIVER") || Has(s, "PUTTER") ||
           Has(s, "HYBRID");
}

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// "331 yds" "162 yards" "24ft" "5 MPH" "74%-83%" "1ST shot": as said
std::string Words(std::string s) {
    static const std::regex yds("(\\d+) ?(yds|yards|YARDS)"), ft("(\\d+) ?(ft|feet)"), mph("(\\d+) ?MPH"),
        range("(\\d+)%-(\\d+)%"), pct("(\\d+)%"), nth("(\\d+)(ST|ND|RD|TH|st|nd|rd|th)");
    s = std::regex_replace(s, yds, "$1 yards");
    s = std::regex_replace(s, ft, "$1 feet");
    s = std::regex_replace(s, mph, "$1 miles an hour");
    s = std::regex_replace(s, range, "$1 to $2 percent");
    s = std::regex_replace(s, pct, "$1 percent");
    s = std::regex_replace(s, nth, "$1$2");
    return Lower(s);
}

std::string LieName(const std::string& lie) {
    const std::string l = Lower(lie);
    if (l == "medium" || l == "heavy" || l == "light") return l + " rough";
    return l;
}

std::string WindWords(const std::string& w) {
    if (w.empty()) return {};
    if (Lower(w) == "calm") return "no wind";
    return "wind " + Words(w);
}

std::string ShotLine(const Hud& h) {  // the club in hand
    std::string s = Lower(h.club);
    if (const size_t deg = s.find('\xB0'); deg != std::string::npos) s.replace(deg, 1, " degree");  // "8° DRIVER", not UTF-8
    if (!h.dist.empty()) s += ", " + Words(h.dist);
    if (!h.type.empty() && Lower(h.type) != "full") s += ", " + Lower(h.type);
    return s;
}

std::string Where(const Hud& h) {  // where the ball is
    std::string s;
    if (!h.shot.empty()) s += Words(h.shot);
    if (!h.to_pin.empty()) s += (s.empty() ? "" : ", ") + Words(h.to_pin) + " to the hole";
    if (!h.lie.empty()) s += (s.empty() ? "" : ". ") + LieName(h.lie);
    if (!h.quality.empty() && h.quality != "100%") s += " " + Words(h.quality);
    return s;
}

std::string ReadWords(const std::string& r) {  // "AIM: 1 IN RIGHT. 3 FT 1 IN LONG": aim an inch right, putt it 3 feet 1 long
    std::string s = Lower(r);
    if (s.rfind("aim: ", 0) == 0) s = "aim " + s.substr(5);
    static const std::regex in("(\\d+) in\\b"), ft("(\\d+) ft\\b");
    s = std::regex_replace(s, in, "$1 inches");
    s = std::regex_replace(s, ft, "$1 feet");
    return "caddy: " + s;
}

std::string HoleLine(const Hud& h) {
    std::string s;
    if (!h.hole.empty()) s += Words(h.hole) + " hole";
    if (!h.par.empty()) s += (s.empty() ? "" : ", ") + Lower(h.par);
    if (!h.hcp.empty()) {
        const size_t d = h.hcp.find_first_of("0123456789");
        s += std::string(s.empty() ? "" : ", ") + "handicap " + h.hcp.substr(d == std::string::npos ? 0 : d);
    }
    if (!h.score.empty()) s += (s.empty() ? "" : ", ") + std::string("score ") + (h.score == "E" ? "even" : h.score);
    return s;
}

std::string Full(const Hud& h) {
    std::string s = Where(h);
    s += (s.empty() ? "" : ". ") + ShotLine(h);
    const std::string w = WindWords(h.wind);
    if (!w.empty()) s += ". " + w;
    if (!h.read.empty()) s += ". " + ReadWords(h.read);
    return s;
}

}  // namespace

bool IsHud(const std::string& t, float x, float y) {
    if (!GolfOn() || t.empty()) return false;
    if (g_hud_up && (t.rfind("AIM:", 0) == 0 || t.rfind("CADDY TIP", 0) == 0 || t.rfind("Tiger Vision", 0) == 0 ||
                     t.find("READING GREEN") != std::string::npos || (x >= 380 && y >= 295 && y <= 345)))
        return true;
    if (y >= 380 && y <= 410 && (x < 250 || x > 330) && t.find("TO PIN") == std::string::npos)
        return true;  // bottom: club, distance, type, lie, wind (but not a shot's result, "16 FEET TO PIN")
    static const std::regex top("^(\\d+(ST|ND|RD|TH|st|nd|rd|th)( shot)?|\\d+ yds|PAR \\d|HCP \\d+|E|[+-]\\d+)$");
    if (y >= 28 && y <= 58) return true;  // the top panels: the player's and the hole's, and the money
    (void)top;
    static const std::regex aim("^\\d+ ?ft$");
    if (y < 200 && std::regex_match(t, aim)) return true;                   // the aim marker's height
    return false;
}

void Putting(const Hud& h);  // below
void Aiming(const Hud& h);
void ShotEnd();
std::atomic<bool> g_stance_reset{false}, g_aim_reset{false}, g_stance_busy{false}, g_panel{false}, g_vision_asked{false};
std::atomic<int> g_stance_said{-1};  // a new place for the ball, to say with the distance it gives

bool Frame(const std::vector<HudText>& texts) {
    if (!GolfOn()) return false;
    {   // the game's ball position panel, open
        bool open = false;
        for (const HudText& t : texts) open = open || t.text == "BALL POSITION";
        g_panel = open;
        // Tiger Vision: White held brings up "Remaining Time: 14"; the tip box counts the uses, "Tiger Vision: 3/4"
        static bool seeing = false;
        static int asked = 0;
        bool now_seeing = false;
        std::string uses;
        for (const HudText& t : texts) {
            if (t.text.rfind("Remaining Time", 0) == 0) now_seeing = true;
            if (t.text.rfind("Tiger Vision: ", 0) == 0) uses = std::to_string(std::atoi(t.text.c_str() + 14));
        }
        if (g_vision_asked.exchange(false)) asked = 150;
        if (now_seeing && !seeing) AccessSay("Tiger Vision on" + (uses.empty() ? "" : ", " + uses + " left")), asked = 0;
        else if (asked > 0 && --asked == 0) AccessSay("no Tiger Vision, try again when the caddy has spoken");
        seeing = now_seeing;
    }
    static Hud now;
    static int still = 0;
    static bool pending_full = true;
    {   // after a shot: "REPLAY" on X and "MULLIGAN" on B; M takes the mulligan, and then the shot is said again
        bool m = false;
        for (const HudText& t : texts) m = m || t.text == "MULLIGAN";
        if (g_mulligan && !m && g_mulligan_taken.exchange(false)) pending_full = true, still = 0;
        static bool result = false;  // "167 YARDS" under the shot's line: the ball is at rest
        bool r = false;
        for (const HudText& t : texts)
            r = r || (t.y >= 360 && t.y <= 375 && t.x < 200 &&
                      (Has(t.text, " YARDS") || Has(t.text, " FEET") || Has(t.text, " FOOT") || t.text == "INCHES"));
        (void)r;  // (the ball's place is only updated at the next address: ShotEnd waits for that)
        result = r;
        g_mulligan = m;
    }
    const HudText* club = nullptr;
    for (const HudText& t : texts)
        if (t.y >= 383 && t.y <= 393 && t.x < 150 && IsClub(t.text)) club = &t;
    if (!club) {
        const int f = ++g_hud_frames;
        if (f > 20) g_hud_up = false;
        return false;
    }
    const bool fresh = g_hud_frames.exchange(0) > 30;  // came back after a shot or a menu
    if (fresh) ShotEnd(), g_stance_reset = true, g_aim_reset = true;  // each shot starts with the ball in the middle
    g_hud_up = true;
    Hud h = now;
    if (fresh) h.read.clear();  // a new lie: the caddy reads it again
    h.club = club->text;
    static const std::regex nth_shot("^\\d+(ST|ND|RD|TH) shot$"), yds("^\\d+ yds$"), par("^PAR \\d$"),
        hcp("^HCP \\d+$"), hole("^\\d+(st|nd|rd|th)$"), score("^(E|[+-]\\d+)$"), aim("^\\d+ ?ft$");
    for (const HudText& t : texts) {
        if (t.y >= 383 && t.y <= 393 && t.x >= 150 && t.x < 260) h.dist = t.text;
        else if (t.y >= 398 && t.y <= 408 && t.x < 150) h.type = t.text;
        else if (t.y >= 398 && t.y <= 408 && t.x >= 300 && t.x < 400) h.wind = t.text;
        else if (t.y >= 383 && t.y <= 393 && t.x >= 400) h.lie = t.text;
        else if (t.y >= 398 && t.y <= 408 && t.x >= 400) h.quality = t.text;
        else if (std::regex_match(t.text, nth_shot)) h.shot = t.text;
        else if (std::regex_match(t.text, yds) || (t.y < 60 && std::regex_match(t.text, aim))) h.to_pin = t.text;  // feet on a green
        else if (std::regex_match(t.text, par)) h.par = t.text;
        else if (std::regex_match(t.text, hcp)) h.hcp = t.text;
        else if (t.y < 60 && std::regex_match(t.text, hole)) h.hole = t.text;
        else if (t.y < 60 && std::regex_match(t.text, score)) h.score = t.text;
        else if (t.y >= 60 && t.y < 200 && std::regex_match(t.text, aim)) h.aim = t.text;
    }
    {   // the caddy's tip box: its lines top to bottom ("AIM: 1 IN RIGHT", "3 FT 1 IN LONG"), not the Tiger Vision count
        std::vector<const HudText*> box;
        bool caddy = false;
        for (const HudText& t : texts) {
            if (t.text.rfind("CADDY TIP", 0) == 0 || t.text.rfind("AIM:", 0) == 0) caddy = true;
            if (t.x >= 380 && t.y >= 295 && t.y <= 345 && t.text.find_first_not_of(' ') != std::string::npos &&
                t.text.rfind("Tiger Vision", 0) != 0 && t.text.find("READING") == std::string::npos)
                box.push_back(&t);
        }
        std::sort(box.begin(), box.end(), [](const HudText* a, const HudText* b) { return a->y < b->y; });
        h.read.clear();
        if (caddy)
            for (const HudText* t : box) h.read += (h.read.empty() ? "" : ". ") + t->text;
    }
    const auto key = [](const Hud& a) { return a.club + "|" + a.dist + "|" + a.type + "|" + a.wind + "|" + a.lie + "|" + a.quality + "|" + a.shot + "|" + a.to_pin + "|" + a.read; };
    still = key(h) == key(now) ? still + 1 : 0;
    now = h;
    if (fresh) pending_full = true;
    if (g_stance_busy && still > 7) still = 7;
    if (still != 8) {
        {
            std::lock_guard lk(g_lock);
            g_hud = now;
        }
        Putting(now);
        Aiming(now);
        return true;
    }
    std::unique_lock lk(g_lock);
    g_hud = now;
    std::string say;
    const bool new_shot = pending_full || now.shot != g_said.shot || now.to_pin != g_said.to_pin;
    const int stance = g_stance_said.exchange(-1);
    if (stance >= 0) say = std::string(stance == 1 ? "higher shot" : stance == 2 ? "lower shot" : "normal shot") + ", " + (new_shot ? "" : Words(now.dist));
    if (new_shot) {
        if (now.hole != g_said.hole && !now.hole.empty()) say += HoleLine(now) + ". ";
        say += Full(now);
        pending_full = false;
    } else if (stance < 0) {
        if (now.club != g_said.club || now.dist != g_said.dist || now.type != g_said.type) say = ShotLine(now);
        if (now.wind != g_said.wind) say += (say.empty() ? "" : ". ") + WindWords(now.wind);
        if (now.lie != g_said.lie) say += (say.empty() ? "" : ". ") + LieName(now.lie);
        if (now.read != g_said.read && !now.read.empty()) say += (say.empty() ? "" : ". ") + ReadWords(now.read);
    }
    g_said = now;
    if (!say.empty()) AccessSay(say);
    if (g_dump) std::fprintf(stderr, "[ACCESS] golf: club=%s dist=%s type=%s wind=%s lie=%s %s shot=%s pin=%s score=%s hole=%s par=%s aim=%s\n",
                             now.club.c_str(), now.dist.c_str(), now.type.c_str(), now.wind.c_str(), now.lie.c_str(),
                             now.quality.c_str(), now.shot.c_str(), now.to_pin.c_str(), now.score.c_str(), now.hole.c_str(),
                             now.par.c_str(), now.aim.c_str());
    lk.unlock();
    Putting(now);
    Aiming(now);
    return true;
}

// ---- putting ---------------------------------------------------------------------------------------------------
//
// On a green the d-pad's up and down move a target marker along the line, left and right swing it across, and a full
// stroke rolls the ball to the target as on level ground (the caddy's read says where it goes: "8 FT 4 IN LONG" is
// eight feet past the hole). The ball and the target are in the game's data, in yards; each putt's target starts on
// the hole, which is how the hole is found.

namespace {

constexpr uint32_t kBallAt = 0x003A3F30, kTargetAt = 0x003A3F40;

struct Vec {
    float x, y, z;
};

Vec Guest(uint32_t a) {
    Vec v;
    std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(g_xbox_mem_offset) + a), sizeof v);
    return v;
}

struct Green {
    bool ok = false;
    float pin = 0;   // feet from the ball to the hole
    float past = 0;  // feet the target is past the hole (short: below 0)
    float side = 0;  // feet the target is right of the hole's line (left: below 0)
};

bool PinFeet(const std::string& to_pin) {
    return !to_pin.empty() && std::isdigit(static_cast<unsigned char>(to_pin[0])) && Has(to_pin, "ft");
}

Green ReadGreen(const std::string& to_pin, const Vec& h) {
    Green g;
    const Vec b = Guest(kBallAt), t = Guest(kTargetAt);
    for (float f : {b.x, b.z, t.x, t.z, h.x, h.z})
        if (!std::isfinite(f) || std::fabs(f) > 5000) return g;
    const float hx = h.x - b.x, hz = h.z - b.z, len = std::sqrt(hx * hx + hz * hz);
    if (len < 0.05f) return g;
    const float ux = hx / len, uz = hz / len, tx = t.x - b.x, tz = t.z - b.z;
    g.pin = len * 3;
    g.past = (tx * ux + tz * uz) * 3 - g.pin;
    g.side = (ux * tz - uz * tx) * 3;
    // "15 ft": the same hole as the HUD's? The tutorial's panel has no distance to check by.
    g.ok = !PinFeet(to_pin) || std::fabs(std::atoi(to_pin.c_str()) - g.pin) < 2.5f;
    return g;
}

std::string FeetInches(float ft) {  // 3.4 -> "3 feet 5 inches"
    int in = static_cast<int>(std::lround(std::fabs(ft) * 12));
    const int f = in / 12;
    in %= 12;
    std::string s;
    if (f) s = std::to_string(f) + (f == 1 ? " foot" : " feet");
    if (in) s += (s.empty() ? "" : " ") + std::to_string(in) + (in == 1 ? " inch" : " inches");
    return s.empty() ? "0" : s;
}

std::string TargetWords(const Green& g) {
    std::string s = std::fabs(g.past) < 1.f / 24 ? "at the hole"
                                                 : FeetInches(g.past) + (g.past > 0 ? " long" : " short");
    if (std::fabs(g.side) >= 1.f / 24) s += ", " + FeetInches(g.side) + (g.side > 0 ? " right" : " left");
    return "target " + s;
}

bool ParseRead(const std::string& read, float& past, float& side) {  // "AIM: 1 FT 7 IN LEFT. 8 FT 4 IN LONG"
    static const std::regex part("(?:(\\d+) FT)? ?(?:(\\d+) IN)? (LEFT|RIGHT|LONG|SHORT)");
    past = side = 0;
    bool any = false;
    for (std::sregex_iterator it(read.begin(), read.end(), part), end; it != end; ++it) {
        const auto& m = *it;
        if (!m[1].matched && !m[2].matched) continue;
        const float ft = (m[1].matched ? std::stof(m[1]) : 0.f) + (m[2].matched ? std::stof(m[2]) : 0.f) / 12;
        const std::string w = m[3];
        if (w == "LONG") past = ft;
        else if (w == "SHORT") past = -ft;
        else if (w == "RIGHT") side = ft;
        else side = -ft;
        any = true;
    }
    return any;
}

std::atomic<bool> g_caddy_go{false};  // C: set the target where the caddy says
std::atomic<bool> g_drive_idle{true};
std::atomic<bool> g_walk{false};      // C at work: Space waits for it
Green g_green;                        // the last read, for the keys

}  // namespace

void PushPad(uint16_t b, float held = 0.06f);  // the controls' queue, below

// Each frame on a green: says the target when it settles after a move, and walks it to the caddy's mark on C
void Putting(const Hud& h) {
    static Green last;
    static int still = 0, wait = 0, steps = 0;
    static bool moved = false, walking = false;
    if (!Has(h.club, "PUTTER")) {
        walking = false, g_walk = false;
        g_caddy_go = false;
        last = {};
        return;
    }
    static Vec hole{};
    static std::string hole_for;  // the putt the hole was found for
    static int settle = 0;
    std::string putt = h.hole + "|" + h.shot + "|" + h.to_pin;
    const bool feet = PinFeet(h.to_pin);
    if (!feet) {  // the tutorial's putts: no hole, shot or distance on screen, so a putt is where its ball lies
        const Vec b = Guest(kBallAt);
        char at[64];
        std::snprintf(at, sizeof at, "ball %.1f %.1f", b.x, b.z);
        putt = at;
    }
    if (putt != hole_for) {  // a new putt: its target starts on the hole once it holds still
        static Vec prev{};
        const Vec b = Guest(kBallAt), t = Guest(kTargetAt);
        settle = (t.x == prev.x && t.z == prev.z) ? settle + 1 : 0;
        prev = t;
        const float d = std::hypot(t.x - b.x, t.z - b.z) * 3;
        const int hud = std::atoi(h.to_pin.c_str());
        if (feet ? settle >= 5 && std::fabs(d - hud) < 2.5f : settle >= 20 && d > 0.5f && d < 150.f) {
            hole = t, hole_for = putt, last = {};
            if (g_dump) std::fprintf(stderr, "[ACCESS] golf: hole found, %.1f feet (%s)\n", d, putt.c_str());
        } else {
            std::lock_guard lk(g_lock);
            g_green = {};
            return;
        }
    }
    const Green g = ReadGreen(h.to_pin, hole);
    {
        std::lock_guard lk(g_lock);
        g_green = g;
    }
    if (!g.ok) return;
    // (a tap moves it by less than a tenth of an inch a frame, so what counts is the way from what was last said)
    const bool same = last.ok && std::fabs(g.past - last.past) < 0.001f && std::fabs(g.side - last.side) < 0.001f;
    static Green told;
    static int quiet = 0;
    if (!last.ok) told = g, quiet = 0, moved = false;
    quiet++;
    still = same ? still + 1 : 0;
    last = g;
    static int read_wait = 0;  // C before the caddy has read the green: wait for the read, up to 10 s
    if (g_caddy_go.exchange(false)) read_wait = 600;
    if (read_wait > 0) {
        float past, side;
        if (ParseRead(h.read, past, side)) walking = true, g_walk = true, steps = 0, wait = 0, read_wait = 0;
        else if (--read_wait == 0) g_walk = false, AccessSay("no caddy read");
    }
    if (walking) {
        float past = 0, side = 0;
        ParseRead(h.read, past, side);
        side *= 1.12f;  // a putt at the mark itself finishes about 0.3 ft on the low side of a 1.3 ft break; the hole takes 0.2
        if (--wait > 0 || !g_drive_idle) return;
        const float dp = past - g.past, ds = side - g.side;
        if (g_dump) std::fprintf(stderr, "[ACCESS] golf: caddy step %d: %.3f along, %.3f across to go\n", steps, dp, ds);
        // the hole is four inches across: to half an inch, with shorter and shorter taps
        const float near = steps > 90 ? 0.1f : 0.045f;
        const auto tap = [](float d) { d = std::fabs(d); return d > 1.f ? 0.17f : d > 0.5f ? 0.12f : d > 0.12f ? 0.06f : 0.018f; };
        if (++steps > 200) walking = false;
        else if (std::fabs(dp) > near) PushPad(dp > 0 ? kDpadUp : kDpadDown, tap(dp)), wait = 6;
        else if (std::fabs(ds) > near) PushPad(ds > 0 ? kDpadRight : kDpadLeft, tap(ds)), wait = 6;
        else walking = false;
        if (!walking) moved = true, still = 0, g_walk = false;
        return;
    }
    if (moved) {
        if (still < 10) return;
        moved = false, told = g, quiet = 0;
        AccessSay(TargetWords(g));
        return;
    }
    // moved by hand: the part that changed, once it rests, or every so often while it is on its way
    const auto inches = [](float ft) { return static_cast<int>(std::lround(ft * 12)); };
    const bool along = inches(g.past) != inches(told.past), across = inches(g.side) != inches(told.side);
    if (still >= 6 && !along && !across) quiet = 0;  // at rest
    if ((along || across) && (still >= 6 || quiet >= 50)) {
        std::string s;
        if (along) s = inches(g.past) == 0 ? "level with the hole" : FeetInches(g.past) + (g.past > 0 ? " long" : " short");
        if (across) s += (s.empty() ? "" : ", ") + (inches(g.side) == 0 ? std::string("on line") : FeetInches(g.side) + (g.side > 0 ? " right" : " left"));
        told = g, quiet = 0;
        AccessSay(s);
    }
}

// Each frame before a full shot: says how far the aim has been moved from where the game set it, once it settles
void Aiming(const Hud& h) {
    static Vec ball{}, base{}, prev{};
    static int still = 0;
    static bool have = false;
    static int said = 0;
    if (Has(h.club, "PUTTER") || h.club.empty()) {
        have = false;
        return;
    }
    const Vec b = Guest(kBallAt), t = Guest(kTargetAt);
    for (float f : {b.x, b.z, t.x, t.z})
        if (!std::isfinite(f) || std::fabs(f) > 5000) return;
    still = std::hypot(t.x - prev.x, t.z - prev.z) < 0.01f ? still + 1 : 0;
    prev = t;
    static int quiet = 0;
    quiet++;
    if ((still < 10 && (!have || quiet < 50)) || g_stance_busy || g_panel) return;
    if (!have || g_aim_reset.exchange(false) || std::hypot(b.x - ball.x, b.z - ball.z) > 0.5f) {
        have = true, ball = b, base = t, said = 0;
        return;
    }
    // the turn from the first aim, as yards sideways at the target's distance (a change of club moves it along the line)
    const float ax = base.x - b.x, az = base.z - b.z, tx = t.x - b.x, tz = t.z - b.z;
    const float al = std::hypot(ax, az), tl = std::hypot(tx, tz);
    if (al < 1 || tl < 1) return;
    const int off = static_cast<int>(std::lround((ax * tz - az * tx) / tl));
    if (off == said) {
        if (still >= 10) quiet = 0;
        return;
    }
    said = off, quiet = 0;
    AccessSay(off == 0 ? std::string("aim straight") : "aim " + std::to_string(std::abs(off)) + (std::abs(off) == 1 ? " yard " : " yards ") + (off > 0 ? "right" : "left"));
}

bool HudUp() { return GolfOn() && g_hud_up.load(); }

// ---- the controls ---------------------------------------------------------------------------------------------

namespace {

struct Pulse {
    uint16_t buttons;
    int analog;  // -1 none
    float held = 0.06f;
};

std::mutex g_in;  // the keys' and mouse's thread and the poll's
std::deque<Pulse> g_pulses;
int g_power = 100;            // percent, from the number keys
bool g_swing_go = false;      // Space pressed
bool g_down_go = false;       // Space again: the downswing
std::atomic<bool> g_swinging{false};  // from the first Space until the stroke is over: Space is the swing's, HUD or not

// The time the stick is held back against the shot's distance, as measured (see Drive), and a putt's
constexpr float kPower[] = {0.f, 0.21f, 0.40f, 0.61f, 0.91f, 1.f};
constexpr float kHeld[] = {0.15f, 0.25f, 0.35f, 0.50f, 0.70f, 0.85f};
constexpr float kPuttFull = 0.9f, kSwingLimit = 1.8f;
float PowerAt(float s, bool putt) {
    if (putt) return std::clamp(s < 0.6f ? s / 0.6f * 0.5f : 0.5f + (s - 0.6f) / 0.3f * 0.5f, 0.f, 1.f);
    if (s <= kHeld[0]) return 0;
    for (int i = 1; i < 6; i++)
        if (s < kHeld[i]) return kPower[i - 1] + (kPower[i] - kPower[i - 1]) * (s - kHeld[i - 1]) / (kHeld[i] - kHeld[i - 1]);
    return 1;
}

// The backswing in sound: a tone that rises with the power, a tick at the number key's mark, a ding at the top
struct Tone {
    std::atomic<float> hz{0};     // 0: silent
    std::atomic<int> ding{0};     // 1 the mark's tick, 2 the top's ding
    SDL_AudioStream* stream = nullptr;
    double phase = 0, ding_phase = 0;
    float vol = 0, last = 440, ding_vol = 0, ding_hz = 0, ding_fade = 0;
    static void SDLCALL Fill(void* self, SDL_AudioStream* out, int need, int) {
        Tone& o = *static_cast<Tone*>(self);
        float buf[256];
        for (int left = need / 4; left > 0;) {
            const int n = std::min(left, 256);
            const float want = o.hz;
            if (const int d = o.ding.exchange(0)) o.ding_hz = d == 2 ? 1760.f : 1175.f, o.ding_vol = 0.35f, o.ding_fade = d == 2 ? 0.99975f : 0.9985f, o.ding_phase = 0;
            for (int i = 0; i < n; i++) {
                if (want > 0) o.last += (want - o.last) * 0.01f;
                o.vol += ((want > 0 ? 0.14f : 0.f) - o.vol) * 0.004f;
                o.phase += o.last / 48000.0, o.ding_phase += o.ding_hz / 48000.0;
                o.phase -= std::floor(o.phase), o.ding_phase -= std::floor(o.ding_phase);
                buf[i] = o.vol * std::sin(6.2831853f * static_cast<float>(o.phase)) + o.ding_vol * std::sin(6.2831853f * static_cast<float>(o.ding_phase));
                o.ding_vol *= o.ding_fade;
            }
            SDL_PutAudioStreamData(out, buf, n * 4);
            left -= n;
        }
    }
    void Open() {
        static bool tried = false;
        if (tried) return;
        tried = true;
        const SDL_AudioSpec spec{SDL_AUDIO_F32, 1, 48000};
        if (SDL_InitSubSystem(SDL_INIT_AUDIO)) stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, Fill, this);
        if (stream) SDL_ResumeAudioStreamDevice(stream);
        else std::fprintf(stderr, "[ACCESS] golf: no swing tone: %s\n", SDL_GetError());
    }
} g_tone;
int g_shape = 0;              // the next full shot's curve: -1 a draw (left), 1 a fade (right)
bool g_boost = false;         // the next full shot has the power boost: White tapped in the backswing
int g_stance = 0;             // where the ball is in the stance: 0 middle, 1 forward (high), 2 back (low)
int g_stance_step = 0;        // open the panel, hold the stick, close it, let go
int g_stance_go = 0;          // presses of E waiting
int g_to_putter = 0;          // presses of club down left to reach the putter
bool g_mouse_swing = false;   // left button held on a course
float g_mouse_y = 0, g_mouse_x = 0;
#if defined(__APPLE__)
const float kMouseFull = 150;  // a trackpad's stroke is short
#else
const float kMouseFull = 300;  // pixels of mouse travel for full deflection
#endif
// The Mac's pull and push: back past half way, then forward again by two fifths, is a stroke, finished for the player
// (a trackpad runs out of room, and the button may be let go early). Its line is taken from where it turned.
float g_mouse_deep = 0, g_mouse_deep_x = 0, g_mouse_through_x = 0;
Clock::time_point g_mouse_through{};  // when the stroke went forward
bool g_mouse_struck = false;

void Push(uint16_t b, int a = -1) { g_pulses.push_back({b, a}); }

void Say(const std::string& s) { AccessSay(s); }

}  // namespace

void PushPad(uint16_t b, float held) {
    std::lock_guard lk(g_in);
    g_pulses.push_back({b, -1, held});
}

void OnWheel(float dy) {
    if (!GolfOn() || dy == 0 || access_typing::Open()) return;
    std::lock_guard lk(g_in);
    Push(dy > 0 ? kDpadUp : kDpadDown);  // club up / down, or up and down a menu
}

void OnMouseButton(int button, bool down) {
    if (g_dump) std::fprintf(stderr, "[ACCESS] golf: mouse %d %s\n", button, down ? "down" : "up");
    if (!GolfOn() || access_typing::Open()) return;
    std::lock_guard lk(g_in);
    if (HudUp() || (g_mouse_swing && !down)) {  // (the panel goes once the club is back: the release still ends it)
        if (button == SDL_BUTTON_LEFT) {
#if defined(__APPLE__)
            if (!down && g_mouse_swing && !g_mouse_struck)
                Say(g_mouse_deep < kMouseFull / 2 ? "no swing, pull back further" : "no swing, push forward before letting go");
            if (down) g_mouse_deep = g_mouse_deep_x = 0, g_mouse_struck = false;
#endif
            g_mouse_swing = down;
            g_mouse_x = g_mouse_y = 0;
        }
        return;
    }
    if (!down) return;  // off the shot: the menus, the pause menu, a shot's result
    if (button == SDL_BUTTON_LEFT) Push(0, kA);
    else if (button == SDL_BUTTON_RIGHT) Push(0, kB);
}

void OnMouseMotion(float dx, float dy) {
    if (!GolfOn()) return;
    std::lock_guard lk(g_in);
    if (!g_mouse_swing) return;
    g_mouse_y = std::clamp(g_mouse_y + dy, -kMouseFull, kMouseFull);
    g_mouse_x = std::clamp(g_mouse_x + dx, -kMouseFull, kMouseFull);
#if defined(__APPLE__)
    if (g_mouse_struck) return;
    if (g_mouse_y >= g_mouse_deep) g_mouse_deep = g_mouse_y, g_mouse_deep_x = g_mouse_x;
    const float up = g_mouse_deep - g_mouse_y;
    if (g_mouse_deep >= kMouseFull / 2 && up >= kMouseFull * 0.4f) {
        const float side = (g_mouse_x - g_mouse_deep_x) / up;
        g_mouse_through_x = std::fabs(side) < 0.3f ? 0.f : std::clamp(side, -0.7f, 0.7f);
        g_mouse_through = Clock::now();
        g_mouse_struck = true;
    }
#endif
}

bool WantsRelativeMouse() {
#if defined(__APPLE__)
    // On a course the pointer is the game's: a blind player can't see to put it on the window, and a click that misses
    // lands on whatever is under it (the Apple menu). It is let go in the menus, and when another app comes forward.
    if (GolfOn() && tw_gfx_in_world()) return true;
#endif
    std::lock_guard lk(g_in);
    return g_mouse_swing;
}

bool OnKey(int key, bool down, bool repeat, uint16_t mods) {
    if (!GolfOn() || access_typing::Open() || (mods & (SDL_KMOD_CTRL | SDL_KMOD_ALT))) return false;
    if (key == SDLK_F9 && AccessScanOn()) {  // TEMP: a memory dump on demand
        static int n = 0;
        if (down && !repeat) AccessScanDump(++n, "key");
        return true;
    }
    if (key == SDLK_M && g_mulligan) {  // the PC game's mulligan key: B on the shot's result
        if (down && !repeat) {
            std::lock_guard lk(g_in);
            Push(0, kB);
            g_mulligan_taken = true;
            Say("mulligan");
        }
        return true;
    }
    if (key == SDLK_SPACE && g_swinging) {  // the second tap; the HUD is gone by now, and Space's own binding is pause
        if (down && !repeat) {
            std::lock_guard lk(g_in);
            g_down_go = true;
        }
        return down;
    }
    if (!HudUp()) return false;
    const bool digit = key >= SDLK_0 && key <= SDLK_9;
    switch (key) {
    // The keyboard pad's sticks (keyboard.c): with a shot in hand a stray W or S would be a stroke at the ball. They
    // come back once it is hit (spin in the air), and in the menus.
    case SDLK_W: case SDLK_S: case SDLK_J: case SDLK_K: case SDLK_L:
    case SDLK_KP_2: case SDLK_KP_4: case SDLK_KP_6: case SDLK_KP_8:
        return down;  // (a release always goes through: one held since the ball was in the air would stay down)
    case SDLK_A: case SDLK_D: case SDLK_B:  // a draw, a fade, the power boost
        break;
    case SDLK_V:  // Tiger Vision, on a green
        if (!Has([] { std::lock_guard hl(g_lock); return g_hud.club; }(), "PUTTER")) return false;
        break;
    case SDLK_E:  // the ball's place in the stance; its game panel left open by a bare press of Black eats the swing
        if (Has([] { std::lock_guard hl(g_lock); return g_hud.club; }(), "PUTTER")) return false;
        break;
    case SDLK_SPACE: case SDLK_COMMA: case SDLK_PERIOD: case SDLK_LEFTBRACKET: case SDLK_RIGHTBRACKET:
    case SDLK_SLASH: case SDLK_I: case SDLK_H: case SDLK_C: case SDLK_T:
        break;
    default:
        if (!digit) return false;
    }
    if (!down) return false;
    if (repeat) return true;
    std::lock_guard lk(g_in);
    if (digit) {
        g_power = key == SDLK_0 ? 100 : (key - SDLK_0) * 10;
        Say("mark at " + std::to_string(g_power));
        return true;
    }
    switch (key) {
    case SDLK_SPACE:
        if (g_walk) Say("still aiming");  // the club would start back at a moment the player did not pick
        else g_swing_go = true;
        break;
    case SDLK_A: case SDLK_D: case SDLK_B: {
        {
            std::lock_guard hl(g_lock);
            if (Has(g_hud.club, "PUTTER")) break;
        }
        if (key == SDLK_B) {
            g_boost = !g_boost;
            Say(g_boost ? "power boost on" : "power boost off");
            break;
        }
        g_shape = std::clamp(g_shape + (key == SDLK_A ? -1 : 1), -1, 1);
        Say(g_shape < 0 ? "draw, curves left" : g_shape > 0 ? "fade, curves right" : "straight");
        break;
    }
    case SDLK_V: g_pulses.push_back({0, kWhite, 1.8f}); g_vision_asked = true; break;
    case SDLK_E: g_stance_go = std::min(g_stance_go + 1, 2); break;
    case SDLK_COMMA: Push(kDpadDown); break;
    case SDLK_PERIOD: Push(kDpadUp); break;
    case SDLK_LEFTBRACKET: Push(0, kX); break;
    case SDLK_RIGHTBRACKET: Push(0, kY); break;
    case SDLK_SLASH: {
        std::lock_guard hl(g_lock);
        if (IsClub(g_hud.club) && !Has(g_hud.club, "PUTTER")) g_to_putter = 16;
        else Say("putter");
        break;
    }
    case SDLK_I: {
        std::lock_guard hl(g_lock);
        std::string s = Full(g_hud);
        if (Has(g_hud.club, "PUTTER")) {
            if (g_green.ok) s += ". " + TargetWords(g_green);
            Say(s);
            break;
        }
        if (!g_hud.aim.empty()) s += ". aim point " + Words(g_hud.aim);
        Say(s + (g_power < 100 ? ". mark at " + std::to_string(g_power) : ""));
        break;
    }
    case SDLK_H: {
        std::lock_guard hl(g_lock);
        Say(HoleLine(g_hud));
        break;
    }
    case SDLK_C: {  // the putting target to where the caddy reads it
        std::lock_guard hl(g_lock);
        if (Has(g_hud.club, "PUTTER")) g_caddy_go = true, g_walk = true, Say(g_hud.read.empty() ? "waiting for the caddy" : "setting the target");
        else Say("the caddy reads putts");
        break;
    }
    case SDLK_T: {  // where the putting target is
        std::lock_guard hl(g_lock);
        if (Has(g_hud.club, "PUTTER") && g_green.ok) Say(TargetWords(g_green) + ". hole " + FeetInches(g_green.pin));
        else Say("no target");
        break;
    }
    }
    return true;
}

namespace {

// A steady player's hands, so a Space swing is no better than a good one on the stick: its time back a few percent
// off and the stick a little off straight on the way through (TW05_SWING_ERROR scales it; 0 is none). Measured in
// Practice: the stick 0.2 off straight puts an 8 iron 3 yards off line at 100, and 0.4 a putt 2 feet off at 22 feet;
// so a full swing is typically within a yard or two of the line, and a putt within a few inches.
void HumanError(float& back_s, float& side, bool putt) {
    static const float scale = [] { const char* v = std::getenv("TW05_SWING_ERROR"); return v ? std::strtof(v, nullptr) : 1.f; }();
    static std::mt19937 rng(static_cast<uint32_t>(Clock::now().time_since_epoch().count()));
    if (scale <= 0) return;
    std::normal_distribution<float> n(0.f, 1.f);
    if (!putt) back_s *= 1.f + std::clamp(n(rng), -2.f, 2.f) * 0.03f * scale;  // a putt is a full stroke to its target
    side = std::clamp(n(rng), -2.f, 2.f) * (putt ? 0.01f : 0.08f) * scale;
}

Vec g_shot_from{}, g_shot_aim{};
std::atomic<bool> g_shot_out{false};

void ShotStart() {  // where the ball and the aim are, to say afterwards how it went
    g_shot_from = Guest(kBallAt);
    g_shot_aim = Guest(kTargetAt);
    g_shot_out = true;
}

}  // namespace

// At the next address, where the ball now is: how far it went and how far off the line, in the log
void ShotEnd() {
    if (!g_shot_out.exchange(false)) return;
    const Vec b = Guest(kBallAt);
    const float ax = g_shot_aim.x - g_shot_from.x, az = g_shot_aim.z - g_shot_from.z, al = std::hypot(ax, az);
    const float mx = b.x - g_shot_from.x, mz = b.z - g_shot_from.z;
    if (al < 0.01f) return;
    const float along = (mx * ax + mz * az) / al, off = (ax * mz - az * mx) / al;
    if (g_dump) std::fprintf(stderr, "[ACCESS] golf: shot went %.1f yds, %.2f yds right of the line\n", along, off);
}

void Drive(uint16_t& buttons, uint8_t (&analog)[8], int16_t& lx, int16_t& ly, bool& changed) {
    if (!GolfOn()) return;
    enum class Phase { Idle, Press, Release, Back, Through, Done, Stance, Ease };
    static Phase phase = Phase::Idle;
    static Clock::time_point start;
    static Pulse current{};
    static float power = 1;
    static float back_s = 0.8f, fwd_s = 0.f, depth = 1.f;  // this swing's time held back and its downswing
    static float side = 0;                                 // the stick off straight in the downswing (-1..1)
    static float curve = 0;                                // back diagonally and through the opposite way (-1..1)
    static float follow = 0.15f, ramp = 0;                 // the follow-through held, the stick's time to go back
    static bool tapped = false, putt = false, marked = false, topped = false;  // the second Space's swing
    static float boost_at = -1, boost_n = 0;               // an analog button tapped in the backswing, how often
    const auto now = Clock::now();
    const float t = std::chrono::duration<float>(now - start).count();
    // TW05_GOLF_KEYS=<file>: a test aid, as TW05_INPUT_HOLD is. Its characters are pressed as keys, then it is removed.
    static const char* keys_file = std::getenv("TW05_GOLF_KEYS");
    if (keys_file && *keys_file)
        if (std::FILE* f = std::fopen(keys_file, "rb")) {
            char buf[32];
            const size_t n = std::fread(buf, 1, sizeof buf, f);
            std::fclose(f);
            std::remove(keys_file);
            for (size_t i = 0; i < n; i++)
                if (buf[i] >= ' ') {
                    const bool taken = OnKey(buf[i], true, false, 0);
                    std::fprintf(stderr, "[ACCESS] golf: test key '%c' %s\n", buf[i], taken ? "taken" : "passed on");
                }
        }
    std::lock_guard lk(g_in);
    g_drive_idle = phase == Phase::Idle && g_pulses.empty();
    if (!tw_gfx_in_world() && !keys_file) {  // nothing of a course's carries into the menus (a windowless test never sees one)
        g_swing_go = false;
        g_mouse_swing = false;
        g_to_putter = 0;
        g_stance_go = 0;
        g_stance_busy = false;
    }
    if (g_stance_reset.exchange(false)) g_stance = g_shape = 0, g_boost = false;
    // the mouse swing: the stick follows the mouse while the left button is held
#if defined(__APPLE__)
    if (g_mouse_struck && std::chrono::duration<float>(now - g_mouse_through).count() < 0.2f) {
        ly = 32767;
        lx = static_cast<int16_t>(32767.f * g_mouse_through_x);
        changed = true;
    } else if (g_mouse_swing && !g_mouse_struck && g_mouse_y > 0) {
        const float side = g_mouse_x / std::max(g_mouse_y, 1.f);
        ly = static_cast<int16_t>(-32767.f * g_mouse_y / kMouseFull);
        lx = std::fabs(side) < 0.3f ? 0 : static_cast<int16_t>(32767.f * std::clamp(side, -0.7f, 0.7f) * g_mouse_y / kMouseFull);
        changed = true;
    }
#else
    if (g_mouse_swing) {
        float y = -g_mouse_y / kMouseFull, x = g_mouse_x / kMouseFull;
        if (std::fabs(x) < 0.15f) x = 0;
        ly = static_cast<int16_t>(32767.f * std::clamp(y, -1.f, 1.f));
        lx = static_cast<int16_t>(32767.f * std::clamp(x, -1.f, 1.f));
        changed = true;
    }
#endif
    if (phase == Phase::Idle && !g_mouse_swing) {  // TEMP: a controller swing's stick, frame by frame, to swingtrace.txt
        static FILE* trace;
        static Clock::time_point trace_t0, trace_last;
        const bool moving = ly < -8000 || ly > 8000 || lx < -8000 || lx > 8000;
        if (moving && !trace) {
            trace = std::fopen("swingtrace.txt", "a");
            trace_t0 = now;
            if (trace) std::fprintf(trace, "swing (club %s)\n", g_hud.club.c_str());
        }
        if (trace) {
            if (moving) trace_last = now;
            std::fprintf(trace, "%.3f %d %d a%d,%d,%d,%d,%d,%d,%d,%d b%04x\n", std::chrono::duration<float>(now - trace_t0).count(), ly, lx,
                         analog[0], analog[1], analog[2], analog[3], analog[4], analog[5], analog[6], analog[7], buttons);
            if (std::chrono::duration<float>(now - trace_last).count() > 1.5f) std::fclose(trace), trace = nullptr;
        }
    }
    switch (phase) {
    case Phase::Idle:
        if (g_stance_go > 0 && HudUp()) {
            g_stance_go--;
            g_stance = (g_stance + 1) % 3;
            Say(g_stance == 1 ? "ball forward" : g_stance == 2 ? "ball back" : "ball in the middle");
            g_stance_busy = true;  // the shot's line waits for the new distance
            phase = Phase::Stance;
            g_stance_step = 0;
            start = now;
            break;
        }
        g_stance_go = 0;
        if (g_swing_go && HudUp() && !g_walk) {
            g_swing_go = false;
            power = g_power / 100.f;
            bool is_putter = false;
            {   // The stick held back until the club reaches the top gives full power, let go sooner less. The game's
                // golfers get there at 0.8 to 0.85 s with every club measured (the ball followed in the tutorial: 3 wood,
                // 7, 9 and pitching wedge), and holding much past it loses a little again. Distance is not in step
                // with the time: a 140 yard wedge goes 30 yards at 0.25 s, 56 at 0.35, 86 at 0.5, 128 at 0.7, 145 at 0.85.
                bool putter;
                {
                    std::lock_guard hl(g_lock);
                    putter = Has(g_hud.club, "PUTTER");
                }
                is_putter = putter;
                back_s = 0;  // a putt rolls to the target on a full stroke, however long past the top (0.6 s: half way)
            }
            fwd_s = 0.f, depth = 1.f, side = 0, follow = 0.15f, ramp = 0, boost_at = -1, boost_n = 0;
            {
                std::lock_guard hl(g_lock);
                HumanError(back_s, side, Has(g_hud.club, "PUTTER"));
            }
            static const float amount = [] { const char* v = std::getenv("TW05_CURVE"); return v ? std::strtof(v, nullptr) : 0.6f; }();
            curve = is_putter ? 0.f : g_shape * amount;
            if (g_boost && !is_putter) boost_at = kWhite, boost_n = 6;
            if (const char* path = std::getenv("TW05_SWING_FILE"))  // test runs: "back fwd depth side"
                if (std::FILE* f = std::fopen(path, "rb")) {
                    depth = 1.f, side = 0;
                    if (std::fscanf(f, "%f %f %f %f %f %f %f %f", &back_s, &fwd_s, &depth, &side, &follow, &ramp, &boost_at, &boost_n) < 2) back_s = 0.8f, fwd_s = 0.f;
                    std::fclose(f);
                }
            tapped = back_s <= 0;  // the second Space ends the backswing
            putt = is_putter, marked = power >= 1, topped = false;
            if (tapped) back_s = kSwingLimit;
            g_down_go = false, g_swinging = true;
            g_tone.Open();
            ShotStart();
            phase = Phase::Back;
            start = now;
            if (g_dump) std::fprintf(stderr, "[ACCESS] golf: swing at %d%% back %.2f fwd %.2f depth %.2f side %.3f\n", g_power, back_s, fwd_s, depth, side);
            break;
        }
        if (!g_walk || !HudUp()) g_swing_go = false;
        if (g_to_putter > 0) {
            std::string club;
            {
                std::lock_guard hl(g_lock);
                club = g_hud.club;
            }
            if (Has(club, "PUTTER") || !HudUp()) {
                g_to_putter = 0;
            } else {
                g_to_putter--;
                current = {kDpadDown, -1};
                phase = Phase::Press;
                start = now;
            }
            break;
        }
        if (!g_pulses.empty()) {
            current = g_pulses.front();
            g_pulses.pop_front();
            phase = Phase::Press;
            start = now;
        }
        break;
    case Phase::Stance: {  // each step waits for the panel itself: a press the game missed is made again
        const bool open = g_panel;
        if (g_stance_step == 0 ? open : g_stance_step == 1 ? t >= 0.5f : g_stance_step == 2 ? !open : t >= 0.3f) g_stance_step++, start = now;
        else if (t > 4) g_stance_step = 4;
        if (g_stance_step >= 4) {
            phase = Phase::Idle;
            if (g_stance_go == 0) g_stance_said = g_stance, g_stance_busy = false;
        }
        break;
    }
    case Phase::Press:
        if (t >= current.held) phase = Phase::Release, start = now;
        break;
    case Phase::Release:
        if (t >= (g_to_putter > 0 ? 0.25f : 0.06f)) phase = Phase::Idle;
        break;
    case Phase::Back: {
        static int dumps = 0;  // TEMP: guest RAM at the top of the backswing and after the stroke
        const float p = PowerAt(t, putt);
        g_tone.hz = tapped ? 260.f * std::pow(3.f, p) : 0.f;
        if (tapped && !marked && p >= power) marked = true, g_tone.ding = 1;
        if (tapped && !topped && p >= 1) topped = true, g_tone.ding = 2;
        if (tapped && !g_down_go && t >= back_s) {  // no second tap: the stick eased home, which is no stroke
            g_tone.hz = 0;
            phase = Phase::Ease, start = now;
            AccessSay("no swing");
            break;
        }
        if (tapped ? g_down_go : t >= back_s) {
            g_tone.hz = 0;
            phase = Phase::Through, start = now;
            if (tapped) {
                AccessSay(std::to_string(static_cast<int>(std::lround(p * 100))) + " percent");
                if (g_dump) std::fprintf(stderr, "[ACCESS] golf: down after %.3f s, %.0f%%\n", t, p * 100);
            }
            AccessScanDump(++dumps, "top");
        }
        break;
    }
    case Phase::Through:
        if (t >= fwd_s + follow) phase = Phase::Done, start = now;
        break;
    case Phase::Ease:
        if (t >= 0.8f) phase = Phase::Idle, g_swinging = false, g_shot_out = false;
        break;
    case Phase::Done:
        if (t >= 1.0f) {
            phase = Phase::Idle;
            g_swinging = false;
            static int after = 0;
            AccessScanDump(++after, "after");
        }
        break;
    }
    const float tt = std::chrono::duration<float>(now - start).count();
    switch (phase) {
    case Phase::Stance:  // Black opens BALL POSITION, the stick holds a place in it (it springs back), Black keeps it
        if ((g_stance_step == 0 || g_stance_step == 2) && std::fmod(tt, 0.8f) < 0.12f) analog[kBlack] = 255;
        ly = g_stance_step == 0 || g_stance == 0 ? 0 : g_stance == 1 ? 32767 : -32767;
        lx = 0;
        changed = true;
        break;
    case Phase::Press:
        buttons |= current.buttons;
        if (current.analog >= 0) analog[current.analog] = 255;
        changed = true;
        break;
    case Phase::Back:
        ly = static_cast<int16_t>(-32767.f * depth * (ramp > 0 ? std::min(1.f, tt / ramp) : 1.f));
        lx = static_cast<int16_t>(32767.f * curve);
        if (boost_at >= 0 && tt < boost_n * 0.1f && std::fmod(tt, 0.1f) < 0.05f) analog[static_cast<int>(boost_at) & 7] = 255;
        changed = true;
        break;
    case Phase::Ease:
        ly = static_cast<int16_t>(-32767.f * std::max(0.f, 1.f - tt / 0.6f));
        lx = static_cast<int16_t>(32767.f * curve * std::max(0.f, 1.f - tt / 0.6f));
        changed = true;
        break;
    case Phase::Through: {
        const float f = fwd_s > 0 ? std::min(1.f, tt / fwd_s) : 1.f;
        ly = static_cast<int16_t>(32767.f * (-1.f + 2.f * f));
        lx = static_cast<int16_t>(32767.f * std::clamp(side - curve, -1.f, 1.f));
        changed = true;
        break;
    }
    default:
        break;
    }
}

}  // namespace access_golf
