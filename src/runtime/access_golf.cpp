// access_golf.cpp - golf by ear and from the PC keyboard and mouse (TW05_ACCESS_GOLF, on by default).
//
// The reader (access_menus.cpp) hands over each frame's texts on a course. The shot HUD is the club and its distance
// and the shot type bottom left, the lie, its quality and the wind bottom right, and a top panel that takes turns
// between the player (shot number, yards to the hole, score) and the hole (par, handicap, number). Once it holds still
// the player hears where they stand and what is in hand; then each change: the club, the shot type, the wind.
//
// The PC controls follow the PC release's (its box's control summary), on top of the pad, while the HUD is up:
//   Space, Space       back, then down: the time between is the power, heard as a rising tone with a ding at the top
//   1 to 9             a tick on the way up at 10 to 90 percent (0 takes it off)
//   Shift              tapped during the backswing: the power boost, more for each tap (White on the pad)
//   comma / period     club down / up (the mouse wheel too)
//   [ / ]              shot type
//   /                  the putter
//   left / right       aim (the pad's d-pad, as ever)
//   up / down, E       the ball forward / back in the stance (Black's panel and the stick), E locks it there
//   left mouse held    TrueSwing: pull the mouse back for the backswing, push it forward to swing
//   I, H               say the shot again, say the hole
//   M                  the mulligan, on a shot's result
// (W A S D, J K L and the keypad's arrows, the pad's sticks elsewhere, do nothing then: they would swing.)
// and on a green, where a putt rolls to its target (a full stroke, whatever the power):
//   up / down          the target further / nearer (the d-pad), spoken once it stops ("target 2 feet long")
//   left / right       the target across
//   T                  where the target is, and the hole
//   C                  where the caddy says to aim the putt, again (the arrows move the target there)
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
#include <map>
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
    static const std::regex one_foot("\\b1 feet"), one_yard("\\b1 yards");
    s = std::regex_replace(std::regex_replace(s, one_foot, "1 foot"), one_yard, "1 yard");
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

std::string MarkWords(const std::string& r);  // below
std::string g_putt_said;             // how a putt missed: said with the next putt's line too, if that comes at once
Clock::time_point g_putt_said_at;

std::string ReadWords(const std::string& r) {  // "AIM: 1 IN RIGHT. 3 FT 1 IN LONG": aim an inch right, putt it 3 feet 1 long
    if (std::string exact = MarkWords(r); !exact.empty()) return exact;
    std::string s = Lower(r);
    if (s.rfind("aim: ", 0) == 0) s = "aim " + s.substr(5);
    static const std::regex in("(\\d+) in\\b"), ft("(\\d+) ft\\b");
    s = std::regex_replace(s, in, "$1 inches");
    s = std::regex_replace(s, ft, "$1 feet");
    static const std::regex one_in("\\b1 inches"), one_ft("\\b1 feet");
    s = std::regex_replace(std::regex_replace(s, one_in, "1 inch"), one_ft, "1 foot");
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
    if (y >= 380 && y <= 410 && (x < 250 || x > 330)) return true;  // bottom: club, distance, type, lie, wind
    static const std::regex top("^(\\d+(ST|ND|RD|TH|st|nd|rd|th)( shot)?|\\d+ yds|PAR \\d|HCP \\d+|E|[+-]\\d+)$");
    if (y >= 28 && y <= 58) return true;  // the top panels: the player's and the hole's, and the money
    (void)top;
    static const std::regex aim("^\\d+ ?(ft|in)$");
    if (y < 260 && std::regex_match(t, aim)) return true;                   // the aim marker's height
    return false;
}

// The box that comes and goes before a shot, "LONGEST DRIVE" and each golfer's: Contest finds it and says it. It is at
// the right on a fairway and in the middle on a tee: a title at 75, its rows from 103 on, 23 left of it.
float g_contest_x = NAN;
bool IsContest(float x, float y) { return y >= 70 && y <= 150 && (x >= 560 || std::fabs(x - g_contest_x) < 30); }  // (it slides in from the right)

// A shot's result, which Landed says, and the aim marker's height before the HUD is up
bool IsResult(const std::string& t, float x, float y) {
    if (!GolfOn()) return false;
    if (x < 200 && y >= 360 && y <= 390 && (Has(t, "YARD") || Has(t, "FEET") || Has(t, "FOOT") || Has(t, "INCH"))) return true;
    if (x < 60 && y >= 290 && y <= 310 && t == "REPLAY") return true;
    if (IsContest(x, y)) return true;
    static const std::regex aim("^\\d+ ?(ft|in)$");
    return y > 60 && y < 330 && std::regex_match(t, aim);
}

void Putting(const Hud& h);  // below
void Contest(const std::vector<HudText>& texts);
void MarkReset();
void Aiming(const Hud& h);
void ShotEnd();
void Landed(const std::vector<HudText>& texts);
void LearnLie(const Hud& h);
std::atomic<bool> g_stance_reset{false}, g_aim_reset{false}, g_stance_busy{false}, g_panel{false}, g_vision_asked{false};
std::atomic<int> g_stance_said{99};  // a new place for the ball, to say with the distance it gives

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
        g_mulligan = m;
    }
    Landed(texts);
    Contest(texts);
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
    if (fresh) {  // a new lie: the caddy reads it again, and the hole's own panel comes later
        h.read.clear(), h.hole.clear(), h.par.clear(), h.hcp.clear();
        MarkReset();
    }
    h.club = club->text;
    static const std::regex nth_shot("^(\\d+(ST|ND|RD|TH) shot|(FOR|TO) .+)$"), yds("^\\d+ yds$"), par("^PAR \\d$"),
        hcp("^HCP \\d+$"), hole("^\\d+(st|nd|rd|th)$"), score("^(E|[+-]\\d+)$"), aim("^\\d+ ?ft$");
    for (const HudText& t : texts) {
        if (t.y >= 383 && t.y <= 393 && t.x >= 150 && t.x < 260) h.dist = t.text;
        else if (t.y >= 398 && t.y <= 408 && t.x < 150) h.type = t.text;
        else if (t.y >= 398 && t.y <= 408 && t.x >= 300 && t.x < 400) h.wind = t.text;
        else if (t.y >= 383 && t.y <= 393 && t.x >= 400) h.lie = t.text;
        else if (t.y >= 398 && t.y <= 408 && t.x >= 400) h.quality = t.text;
        else if (std::regex_match(t.text, nth_shot)) h.shot = t.text;
        else if ((t.y < 60 && t.x < 200 && std::regex_match(t.text, yds)) || (t.y < 60 && t.x < 200 && std::regex_match(t.text, aim))) h.to_pin = t.text;  // feet on a green
        else if (std::regex_match(t.text, par)) h.par = t.text;
        else if (std::regex_match(t.text, hcp)) h.hcp = t.text;
        else if (t.y < 60 && std::regex_match(t.text, hole)) h.hole = t.text;
        else if (t.y < 60 && std::regex_match(t.text, score)) h.score = t.text;
        else if (t.y < 260 && std::regex_match(t.text, aim)) h.aim = t.text;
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
    const auto key = [](const Hud& a) { return a.club + "|" + a.dist + "|" + a.type + "|" + a.wind + "|" + a.lie + "|" + a.quality + "|" + a.shot + "|" + a.to_pin + "|" + a.read + "|" + a.hole; };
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
    static std::string hole_said;
    const bool new_shot = pending_full || now.shot != g_said.shot || now.to_pin != g_said.to_pin;
    const int stance = g_stance_said.exchange(99);
    if (stance != 99) say = std::string(stance > 0 ? "locked, higher shot" : stance < 0 ? "locked, lower shot" : "locked, normal shot") + ", " + (new_shot ? "" : Words(now.dist));
    if (new_shot) {
        if (now.hole != hole_said && !now.hole.empty()) say += HoleLine(now) + ". ", hole_said = now.hole;
        if (!g_putt_said.empty() && std::chrono::duration<float>(Clock::now() - g_putt_said_at).count() < 3) say = g_putt_said + ". " + say;
        g_putt_said.clear();
        say += Full(now);
        pending_full = false;
    } else if (stance == 99) {
        if (now.club != g_said.club || now.dist != g_said.dist || now.type != g_said.type) say = ShotLine(now);
        if (now.wind != g_said.wind) say += (say.empty() ? "" : ". ") + WindWords(now.wind);
        if (now.hole != hole_said && !now.hole.empty()) say += (say.empty() ? "" : ". ") + HoleLine(now), hole_said = now.hole;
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
    LearnLie(now);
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
    Vec hole{};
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
    g.hole = h;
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

Green g_green;                        // the last read, for the keys

// A place on the green, as feet past the hole and right of its line
bool Spot(const Vec& at, const Vec& ball, const Vec& hole, float& past, float& side) {
    const float hx = hole.x - ball.x, hz = hole.z - ball.z, len = std::hypot(hx, hz);
    if (!std::isfinite(at.x) || !std::isfinite(at.z) || len < 0.05f) return false;
    const float ux = hx / len, uz = hz / len, tx = at.x - ball.x, tz = at.z - ball.z;
    past = (tx * ux + tz * uz - len) * 3, side = (ux * tz - uz * tx) * 3;
    return true;
}

// The caddy's mark itself. The tip on screen drops the fractions of an inch ("1 FT 4 IN" is 16.7 inches in lesson 13,
// and 16 misses), so the exact place is read from the game's data, if it is the one the tip tells of.
constexpr uint32_t kMarkAt = 0x0039E54C;
bool Mark(const std::string& read, float& past, float& side) {
    if (!g_green.ok || read.empty()) return false;
    if (!Spot(Guest(kMarkAt), Guest(kBallAt), g_green.hole, past, side)) return false;
    float tp = 0, ts = 0;
    static const std::regex part("(?:(\\d+) FT)? ?(?:(\\d+) IN)? (LEFT|RIGHT|LONG|SHORT)");
    bool any = false;
    for (std::sregex_iterator it(read.begin(), read.end(), part), end; it != end; ++it) {
        const auto& m = *it;
        if (!m[1].matched && !m[2].matched) continue;
        const float in = (m[1].matched ? std::stof(m[1]) * 12 : 0.f) + (m[2].matched ? std::stof(m[2]) : 0.f);
        const std::string w = m[3];
        (w == "LONG" || w == "SHORT" ? tp : ts) = w == "SHORT" || w == "LEFT" ? -in : in;
        any = true;
    }
    return any && std::fabs(past * 12 - tp) < 1.2f && std::fabs(side * 12 - ts) < 1.2f;
}

bool OnMark(const Green& g, const std::string& read) {
    float past, side;
    const auto in = [](float ft) { return std::lround(ft * 12); };
    return Mark(read, past, side) && in(g.past) == in(past) && in(g.side) == in(side);  // the same words
}

std::string MarkWords(const std::string& read) {
    Green m;
    if (!Mark(read, m.past, m.side)) return "";
    const std::string s = TargetWords(m);  // "target 1 inch short, 1 foot 5 inches left"
    return "caddy: aim " + s.substr(7);
}

// A putt on its way: where it ends up, in words. The ball in flight is not the one at address.
constexpr uint32_t kLiveBall = 0x002DB2FC;
bool g_rolling = false;
Vec g_roll_from{}, g_roll_last{}, g_roll_hole{};
float g_roll_near = 1e9f;
Clock::time_point g_roll_start, g_roll_moved;
std::atomic<bool> g_putt_over{false};  // the target goes back to the hole by itself

void PuttStart() {
    g_rolling = g_green.ok;
    g_roll_from = g_roll_last = Guest(kBallAt), g_roll_hole = g_green.hole;
    g_roll_near = 1e9f, g_roll_start = g_roll_moved = Clock::now();
}

void PuttRoll() {
    if (!g_rolling) return;
    const auto now = Clock::now();
    const auto since = [&](Clock::time_point a) { return std::chrono::duration<float>(now - a).count(); };
    const Vec b = Guest(kLiveBall);
    const float moved = std::hypot(b.x - g_roll_last.x, b.z - g_roll_last.z) * 3;
    const bool begun = std::hypot(g_roll_last.x - g_roll_from.x, g_roll_last.z - g_roll_from.z) * 3 > 0.3f;
    const bool jumped = !std::isfinite(moved) || moved > 3;  // put back for another go, or on to the next tee
    if (!jumped) {
        if (moved > 0.002f) g_roll_moved = now;
        g_roll_last = b;
        g_roll_near = std::min(g_roll_near, std::hypot(b.x - g_roll_hole.x, b.z - g_roll_hole.z) * 3);
    }
    if (!begun) {
        if (jumped) g_roll_last = b;
        if (since(g_roll_start) > 6) g_rolling = false;
        return;
    }
    const bool in = g_roll_near < 0.15f;
    if (!in && !jumped && since(g_roll_moved) < 0.35f && since(g_roll_start) < 30) return;
    g_rolling = false;
    float past = 0, side = 0;
    Spot(g_roll_last, g_roll_from, g_roll_hole, past, side);
    std::string s = in ? "in the hole" : "missed";
    if (!in) {
        if (std::fabs(past) >= 1.f / 24) s += ", " + FeetInches(past) + (past > 0 ? " long" : " short");
        if (std::fabs(side) >= 1.f / 24) s += ", " + FeetInches(side) + (side > 0 ? " right" : " left");
    }
    if (g_dump) std::fprintf(stderr, "[ACCESS] golf: putt over, nearest %.2f ft, %.2f past %.2f right%s\n", g_roll_near, past, side, jumped ? " (jumped)" : "");
    AccessSay(s);
    g_putt_said = in ? "" : s, g_putt_said_at = now, g_putt_over = true;
}

}  // namespace

// Each frame on a green: says the target when it settles after a move
void Putting(const Hud& h) {
    static Green last;
    static int still = 0, wait = 0, steps = 0;
    if (!Has(h.club, "PUTTER")) {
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
    static int back = 0;  // a putt over: the target's own way back to the hole is not told
    if (g_putt_over.exchange(false)) back = 240;
    const bool same = last.ok && std::fabs(g.past - last.past) < 0.001f && std::fabs(g.side - last.side) < 0.001f;
    static Green told;
    static int quiet = 0;
    if (!last.ok) told = g, quiet = 0;
    if (back > 0 && --back > 0 && std::fabs(g.past) < 0.02f && std::fabs(g.side) < 0.02f) told = g, back = 0;
    quiet++;
    still = same ? still + 1 : 0;
    last = g;
    // moved by hand: the part that changed, once it rests, or every so often while it is on its way
    const auto inches = [](float ft) { return static_cast<int>(std::lround(ft * 12)); };
    const bool along = inches(g.past) != inches(told.past), across = inches(g.side) != inches(told.side);
    if (still >= 6 && !along && !across) quiet = 0;  // at rest
    static bool on_mark = false;
    const bool on = still >= 6 && OnMark(g, h.read), reached = on && !on_mark;
    if (still >= 6) on_mark = on;
    if ((along || across || reached) && (still >= 6 || quiet >= 50)) {
        std::string s;
        if (along) s = inches(g.past) == 0 ? "level with the hole" : FeetInches(g.past) + (g.past > 0 ? " long" : " short");
        if (across) s += (s.empty() ? "" : ", ") + (inches(g.side) == 0 ? std::string("on line") : FeetInches(g.side) + (g.side > 0 ? " right" : " left"));
        told = g, quiet = 0;
        if (on) s += s.empty() ? "on the mark" : ", on the mark";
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

namespace {
std::atomic<bool> g_mark_reset{false};
}

// The number key's mark is for one shot: the next, from another place, starts at full power again
void MarkReset() {
    static Vec was{};
    const Vec b = Guest(kBallAt);
    if (std::hypot(b.x - was.x, b.z - was.z) > 0.1f) g_mark_reset = true;
    was = b;
}

// The target's height against the ball, as the marker shows it without saying which way: "7 feet below you"
std::string TargetHeight() {
    const int ft = static_cast<int>(std::lround((Guest(kTargetAt).y - Guest(kBallAt).y) * 3));
    if (std::abs(ft) > 500) return {};
    return ft == 0 ? "level with you" : std::to_string(std::abs(ft)) + (std::abs(ft) == 1 ? " foot " : " feet ") + (ft > 0 ? "above you" : "below you");
}

// Off the green: how far the target is, where it is against the hole, and its height
std::string TargetLine() {
    const Vec b = Guest(kBallAt), t = Guest(kTargetAt), h = Guest(0x0039BE28);
    const float hx = h.x - b.x, hz = h.z - b.z, tx = t.x - b.x, tz = t.z - b.z;
    const float hl = std::hypot(hx, hz), tl = std::hypot(tx, tz);
    if (!std::isfinite(hl + tl) || tl < 0.5f || tl > 700) return "no target";
    const auto length = [](float yd) {
        const bool feet = yd < 10;
        const int n = static_cast<int>(std::lround(feet ? yd * 3 : yd));
        return std::to_string(n) + (feet ? n == 1 ? " foot" : " feet" : " yards");
    };
    std::string s = "target " + length(tl) + " away";
    if (hl > 0.5f && hl < 1000) {
        const float along = (tx * hx + tz * hz) / hl - hl, side = (hx * tz - hz * tx) / hl;  // past the hole, right of it
        s += std::fabs(side) * 3 < 0.5f ? ", in line with the hole" : ", " + length(std::fabs(side)) + (side > 0 ? " right" : " left") + (std::fabs(along) < 60 ? " of the hole" : " of the line to the hole");
        if (std::fabs(along) * 3 < 0.5f) s += ", level with it";
        else if (std::fabs(along) < 60) s += ", " + length(std::fabs(along)) + (along > 0 ? " past it" : " short of it");
    }
    const std::string height = TargetHeight();
    return height.empty() ? s : s + ", " + height;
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
std::atomic<bool> g_backswing{false};  // the club on its way back, a full shot: Shift counts
std::atomic<bool> g_swinging{false};  // from the first Space until the stroke is over: Space is the swing's, HUD or not

// The time the stick is held back against the shot's distance, as measured (see Drive), and a putt's
constexpr float kPower[] = {0.f, 0.21f, 0.40f, 0.61f, 0.91f, 1.f};
constexpr float kHeld[] = {0.15f, 0.25f, 0.35f, 0.50f, 0.70f, 0.85f};
constexpr float kSwingLimit = 1.8f;
// A putt rolls a fifth of the way to its target at 0.25 s and about half at 0.4; between 0.45 and 0.6 it went all the
// way or only half, and all of the way every time from 0.61 on (lessons 7 and 13), so its top is a little past that
constexpr float kPuttPower[] = {0.f, 0.20f, 0.33f, 0.50f, 0.70f, 1.f};
constexpr float kPuttHeld[] = {0.15f, 0.25f, 0.34f, 0.42f, 0.58f, 0.75f};
float PowerAt(float s, bool putt) {
    const auto& power = putt ? kPuttPower : kPower;
    const auto& held = putt ? kPuttHeld : kHeld;
    if (s <= held[0]) return 0;
    for (int i = 1; i < 6; i++)
        if (s < held[i]) return power[i - 1] + (power[i] - power[i - 1]) * (s - held[i - 1]) / (held[i] - held[i - 1]);
    return 1;
}

// The backswing in sound: a tone that rises with the power, a ding at the number key's mark, and where that is short of full power a low knock at the top
struct Tone {
    std::atomic<float> hz{0};     // 0: silent
    std::atomic<int> ding{0};     // 1 the mark's ding, 2 the top's knock, 3 a boost's click
    SDL_AudioStream* stream = nullptr;
    double phase = 0, ding_phase = 0;
    float vol = 0, last = 440, ding_vol = 0, ding_hz = 0, ding_fade = 0;
    static void SDLCALL Fill(void* self, SDL_AudioStream* out, int need, int) {
        Tone& o = *static_cast<Tone*>(self);
        float buf[256];
        for (int left = need / 4; left > 0;) {
            const int n = std::min(left, 256);
            const float want = o.hz;
            if (const int d = o.ding.exchange(0)) o.ding_hz = d == 1 ? 1760.f : d == 2 ? 440.f : 2600.f, o.ding_vol = d == 2 ? 0.45f : 0.35f, o.ding_fade = d == 1 ? 0.99975f : d == 2 ? 0.9992f : 0.998f, o.ding_phase = 0;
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
int g_boost_taps = 0;         // Shift tapped in this backswing, and those not yet passed on to White
int g_boost_due = 0;
int g_stance = 0;             // where the ball is in the stance, the three places the game has: 0 middle, 1 forward (high), -1 back (low)
int g_stance_step = 0;        // open the panel, the player moves the ball, close it, let go
bool g_stance_open = false;   // up, down or E: open the panel
bool g_stance_lock = false;   // E with it open: lock the ball there
constexpr int kPutterPresses = 20;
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

void OnWheel(float dy) {
    if (!GolfOn() || dy == 0 || access_typing::Open()) return;
    std::lock_guard lk(g_in);
    if (HudUp()) Push(0, dy > 0 ? kRTrig : kLTrig);  // club up / down
    else Push(dy > 0 ? kDpadUp : kDpadDown);         // up and down a menu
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
    if ((key == SDLK_LSHIFT || key == SDLK_RSHIFT) && (g_swinging || HudUp())) {  // the pad's stick click otherwise
        if (down && !repeat) {
            std::lock_guard lk(g_in);
            if (g_backswing) g_boost_taps++, g_boost_due++, g_tone.ding = 3;
        }
        return down;
    }
    // the ball in the stance: up and down move it (the panel opens for them), E locks it
    if ((key == SDLK_UP || key == SDLK_DOWN || key == SDLK_E || key == SDLK_SPACE) && (g_stance_busy || (key != SDLK_SPACE && HudUp()))) {
        if (Has([] { std::lock_guard hl(g_lock); return g_hud.club; }(), "PUTTER")) return key == SDLK_E && down;  // (a putt's arrows are its target)
        if (!down || repeat) return down;
        std::lock_guard lk(g_in);
        if (key == SDLK_SPACE) Say("press E to lock the ball first");
        else if (key == SDLK_E && g_stance_busy) g_stance_lock = true;
        else if (!g_stance_lock) {
            g_stance_open = true;
            if (key != SDLK_E) g_stance = std::clamp(g_stance + (key == SDLK_UP ? 1 : -1), -1, 1);
            Say(g_stance > 0 ? "ball forward" : g_stance < 0 ? "ball back" : "ball in the middle");
        }
        return true;
    }
    if (!HudUp()) return false;
    const bool digit = key >= SDLK_0 && key <= SDLK_9;
    switch (key) {
    // The keyboard pad's sticks (keyboard.c): with a shot in hand a stray W or S would be a stroke at the ball. They
    // come back once it is hit (spin in the air), and in the menus.
    case SDLK_W: case SDLK_S: case SDLK_J: case SDLK_K: case SDLK_L:
    case SDLK_KP_2: case SDLK_KP_4: case SDLK_KP_6: case SDLK_KP_8:
        return down;  // (a release always goes through: one held since the ball was in the air would stay down)
    case SDLK_A: case SDLK_D:  // a draw, a fade
        break;
    case SDLK_V:  // Tiger Vision, on a green
        if (!Has([] { std::lock_guard hl(g_lock); return g_hud.club; }(), "PUTTER")) return false;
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
        g_swing_go = true;
        break;
    case SDLK_A: case SDLK_D: {
        {
            std::lock_guard hl(g_lock);
            if (Has(g_hud.club, "PUTTER")) break;
        }
        g_shape = std::clamp(g_shape + (key == SDLK_A ? -1 : 1), -1, 1);
        Say(g_shape < 0 ? "draw, curves left" : g_shape > 0 ? "fade, curves right" : "straight");
        break;
    }
    case SDLK_V: g_pulses.push_back({0, kWhite, 1.8f}); g_vision_asked = true; break;
    // The triggers are the game's club buttons. (Its d-pad moves the target nearer or further, and the club only follows
    // once the target is out of its reach: a tap there changed nothing most of the time.)
    case SDLK_COMMA: Push(0, kLTrig); break;
    case SDLK_PERIOD: Push(0, kRTrig); break;
    case SDLK_LEFTBRACKET: Push(0, kX); break;
    case SDLK_RIGHTBRACKET: Push(0, kY); break;
    case SDLK_SLASH: {
        std::lock_guard hl(g_lock);
        if (IsClub(g_hud.club) && !Has(g_hud.club, "PUTTER")) g_to_putter = kPutterPresses;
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
        if (const std::string height = TargetHeight(); !height.empty()) s += ". target " + height;
        Say(s + (g_power < 100 ? ". mark at " + std::to_string(g_power) : ""));
        break;
    }
    case SDLK_H: {
        std::lock_guard hl(g_lock);
        Say(HoleLine(g_hud));
        break;
    }
    case SDLK_C: {  // the caddy's read of the putt, again; the player moves the target there
        std::lock_guard hl(g_lock);
        if (!Has(g_hud.club, "PUTTER")) Say("the caddy reads putts");
        else Say(g_hud.read.empty() ? "no caddy tip yet" : ReadWords(g_hud.read));
        break;
    }
    case SDLK_T: {  // where the putting target is
        std::lock_guard hl(g_lock);
        if (Has(g_hud.club, "PUTTER") && g_green.ok) Say(TargetWords(g_green) + (OnMark(g_green, g_hud.read) ? ", on the mark" : "") + ". hole " + FeetInches(g_green.pin));
        else Say(Has(g_hud.club, "PUTTER") ? "no target" : TargetLine());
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
    if (putt) return;  // the player's own aim and timing decide a putt: an inch off is already a miss
    back_s *= 1.f + std::clamp(n(rng), -2.f, 2.f) * 0.03f * scale;
    side = std::clamp(n(rng), -2.f, 2.f) * 0.08f * scale;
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

// ---- where a shot came to rest -----------------------------------------------------------------------------------
//
// The game writes "258 YARDS" and, but for a drive, "7 FEET TO PIN" once a ball is at rest, whoever hit it, and shows
// the rest: whose it was, the lie, the side. Each golfer's ball is in the game's data, its place and what it lies on.

namespace {
constexpr uint32_t kBallRecord = 0x003A4014, kRecordSize = 0xF38, kRecordLie = 0x6C, kHoleAt = 0x0039BE28;
std::string g_lies[16] = {"tee", "fairway", "", "light rough", "medium rough", "", "sand", "", "buried", "green"};  // the others as the HUD names them

uint32_t LieCode(int golfer) {
    uint32_t v;
    std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(g_xbox_mem_offset) + kBallRecord + golfer * kRecordSize + kRecordLie), sizeof v);
    return v;
}

int BallOwner(const Vec& ball) {  // whose ball is there, or -1
    for (int i = 0; i < 4; ++i)
        if (const Vec r = Guest(kBallRecord + i * kRecordSize); std::hypot(r.x - ball.x, r.z - ball.z) < 0.3f) return i;
    return -1;
}

bool Sane(const Vec& v) { return std::isfinite(v.x) && std::isfinite(v.z) && std::fabs(v.x) < 5000 && std::fabs(v.z) < 5000; }
}  // namespace

void LearnLie(const Hud& h) {
    const Vec b = Guest(kBallAt);
    const int who = BallOwner(b);
    if (who < 0 || h.lie.empty()) return;
    const uint32_t code = LieCode(who);
    if (code < 16) g_lies[code] = LieName(h.lie);
    const Vec hole = Guest(kHoleAt);
    if (g_dump) std::fprintf(stderr, "[ACCESS] golf: golfer %d on lie %u is %s, hole %.1f yds (%s)\n", who, code, h.lie.c_str(), std::hypot(hole.x - b.x, hole.z - b.z), h.to_pin.c_str());
}

namespace {
std::string g_player;  // whose turn the panel shows, or last did
}

// A hole's result is written alone, "PAR", for whichever golfer has just holed out
std::string WithName(const std::string& say) {
    static const std::regex result("^((DOUBLE |TRIPLE |QUADRUPLE )?(BOGEY|EAGLE)|PAR|BIRDIE|ALBATROSS|HOLE IN ONE|[+]\\d+)$");
    if (!GolfOn() || g_player.empty() || !std::regex_match(say, result)) return say;
    return g_player.substr(std::min(g_player.find_first_not_of(' '), g_player.size())) + ": " + say;
}

void Contest(const std::vector<HudText>& texts) {
    static std::string was;
    static std::map<std::string, std::string> said;  // each box's words by its title: said again only when they change
    static int still = 0;
    std::vector<const HudText*> box;
    g_contest_x = NAN;
    for (const HudText& t : texts)
        if (std::fabs(t.y - 75) < 2 && t.text.size() > 5)
            for (const HudText& u : texts)
                if (std::fabs(u.y - 103) < 2 && std::fabs(t.x - u.x - 23) < 4 && !u.text.empty()) g_contest_x = t.x;
    for (const HudText& t : texts)
        if (IsContest(t.x, t.y) && t.text.find_first_not_of(' ') != std::string::npos) box.push_back(&t);
    if (box.empty()) return;
    std::stable_sort(box.begin(), box.end(), [](const HudText* a, const HudText* b) { return a->y < b->y; });
    std::string s;
    for (size_t i = 0; i < box.size(); i++)
        s += (i == 0 ? "" : std::fabs(box[i]->y - box[i - 1]->y) < 3 ? ", " : ". ") + (box[i]->text == "-" ? std::string("none") : i && box[i]->text.find_first_of("0123456789") == 0 ? Words(box[i]->text) : box[i]->text.substr(box[i]->text.find_first_not_of(' ')));
    still = s == was ? still + 1 : 0;
    was = s;
    if (still != 4 || said[box[0]->text] == s) return;
    said[box[0]->text] = s;
    AccessSay(s);
}

void Landed(const std::vector<HudText>& texts) {
    static std::string name, prev;
    static int still = 0;
    static bool done = false;
    std::string went, left;
    const HudText* top = nullptr;
    for (const HudText& t : texts) {
        // (the name is the text before "2ND shot" or "FOR PAR"; the hole's panel is drawn in the same place)
        static const std::regex turn("^(\\d+(ST|ND|RD|TH) shot|(FOR|TO) .+)$");
        if (&t != &texts.back() && t.y >= 30 && t.y <= 40 && t.x < 150 && std::regex_match((&t + 1)->text, turn)) top = &t;
        if (t.x >= 200) continue;
        const bool length = Has(t.text, "YARD") || Has(t.text, "FEET") || Has(t.text, "FOOT") || Has(t.text, "INCH");
        if (t.y >= 360 && t.y <= 375 && length) went = t.text;
        if (t.y >= 378 && t.y <= 392 && Has(t.text, "TO PIN")) left = t.text.substr(0, t.text.find(" TO PIN"));
    }
    if (top) g_player = name = top->text;
    if (went.empty()) {
        prev.clear(), still = 0, done = false;
        return;
    }
    still = went + left == prev ? still + 1 : 0;
    prev = went + left;
    if (done || still < 6) return;
    done = true;
    const Vec ball = Guest(kLiveBall), hole = Guest(kHoleAt);
    const int who = BallOwner(ball);
    std::string s = who > 0 || (who < 0 && !name.empty()) ? (name.empty() ? "other golfer" : name) + ": " : "";
    s += Lower(went);
    if (who == 0 && g_shot_out && Has(went, "YARD")) {  // across the line it was aimed on
        const float ax = g_shot_aim.x - g_shot_from.x, az = g_shot_aim.z - g_shot_from.z, al = std::hypot(ax, az);
        const int off = al < 1 ? 0 : static_cast<int>(std::lround((ax * (ball.z - g_shot_from.z) - az * (ball.x - g_shot_from.x)) / al));
        if (std::abs(off) >= 3) s += ", " + std::to_string(std::abs(off)) + (off > 0 ? " yards right" : " yards left") + " of your aim";
    }
    if (who >= 0)
        if (const uint32_t code = LieCode(who); code < 16 && !g_lies[code].empty()) s += ", " + g_lies[code];
    if (left.empty() && who >= 0 && Sane(ball) && Sane(hole))
        if (const float d = std::hypot(hole.x - ball.x, hole.z - ball.z); d > 2 && d < 700) left = std::to_string(std::lround(d)) + " yards";
    if (Has(left, "INCH") && left.find_first_of("0123456789") == std::string::npos && Sane(ball) && Sane(hole)) {  // the game leaves the number out
        const int in = std::max(1, static_cast<int>(std::lround(std::hypot(hole.x - ball.x, hole.z - ball.z) * 36)));
        left = std::to_string(in) + (in == 1 ? " inch" : " inches");
    }
    if (!left.empty()) s += ", " + Lower(left) + " to the hole";
    AccessSay(s);
    if (g_dump) std::fprintf(stderr, "[ACCESS] golf: landed, golfer %d lie %u at %.1f %.1f, %s; %s\n", who, who < 0 ? 99 : LieCode(who), ball.x, ball.z, went.c_str(), left.c_str());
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
                    const bool taken = OnKey(buf[i] == '^' ? static_cast<int>(SDLK_LSHIFT) : buf[i] == '>' ? static_cast<int>(SDLK_UP) : buf[i] == '<' ? static_cast<int>(SDLK_DOWN) : buf[i], true, false, 0);
                    std::fprintf(stderr, "[ACCESS] golf: test key '%c' %s\n", buf[i], taken ? "taken" : "passed on");
                }
        }
    std::lock_guard lk(g_in);
    if (!tw_gfx_in_world() && !keys_file) {  // nothing of a course's carries into the menus (a windowless test never sees one)
        g_swing_go = false;
        g_mouse_swing = false;
        g_to_putter = 0;
        g_stance_open = g_stance_lock = false;
        g_stance_busy = false;
    }
    if (g_stance_reset.exchange(false)) g_stance = g_shape = 0;
    if (g_mark_reset.exchange(false)) g_power = 100;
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
    {   // a swing with the stick, a controller's or the mouse's: back from the address, then through
        static bool back = false;
        static Clock::time_point off;   // when the stick was last off its middle
        if (ly < -4000 || ly > 4000) off = now;
        if (phase != Phase::Idle || g_panel) back = false;
        else if (!back) {
            if (ly < -20000 && HudUp()) back = true, ShotStart();
        } else if (ly > 16000) {
            back = false;
            std::lock_guard hl(g_lock);
            if (Has(g_hud.club, "PUTTER")) PuttStart();
        } else if (std::chrono::duration<float>(now - off).count() > 0.3f) back = false, g_shot_out = false;  // let go: no swing
    }
    PuttRoll();
    if (phase == Phase::Stance && (buttons & 0x0010)) {  // START: the pause menu must not find the stick held
        AccessSay("ball position closed");
        phase = Phase::Idle;
        g_stance = 0;
        g_stance_open = g_stance_lock = false;
        g_stance_busy = false;
    }
    switch (phase) {
    case Phase::Idle:
        if (g_stance_open && HudUp()) {
            g_stance_busy = true;  // the shot's line waits for the new distance
            phase = Phase::Stance;
            g_stance_step = 0;
            start = now;
            break;
        }
        g_stance_open = g_stance_lock = false;
        if (g_swing_go && HudUp()) {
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
            if (const char* path = std::getenv("TW05_SWING_FILE"))  // test runs: "back fwd depth side"
                if (std::FILE* f = std::fopen(path, "rb")) {
                    depth = 1.f, side = 0;
                    if (std::fscanf(f, "%f %f %f %f %f %f %f %f", &back_s, &fwd_s, &depth, &side, &follow, &ramp, &boost_at, &boost_n) < 2) back_s = 0.8f, fwd_s = 0.f;
                    std::fclose(f);
                }
            tapped = back_s <= 0;  // the second Space ends the backswing
            putt = is_putter, marked = false, topped = power >= 1;
            if (tapped) back_s = kSwingLimit;
            g_down_go = false, g_swinging = true;
            g_boost_taps = g_boost_due = 0, g_backswing = tapped && !is_putter;
            g_tone.Open();
            ShotStart();
            phase = Phase::Back;
            start = now;
            if (g_dump) std::fprintf(stderr, "[ACCESS] golf: swing at %d%% back %.2f fwd %.2f depth %.2f side %.3f\n", g_power, back_s, fwd_s, depth, side);
            break;
        }
        g_swing_go = false;
        if (g_to_putter > 0) {
            std::string club;
            {
                std::lock_guard hl(g_lock);
                club = g_hud.club;
            }
            static std::string from;  // once round the bag without one: too far from the green for the game to offer it
            if (g_to_putter == kPutterPresses) from = club;
            const bool round = g_to_putter < kPutterPresses - 1 && club == from;
            if (Has(club, "PUTTER") || !HudUp() || round) {
                g_to_putter = 0;
                if (round) AccessSay("no putter here");
            } else {
                g_to_putter--;
                current = {0, kLTrig};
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
        static Clock::time_point seen;
        if (open) seen = now;
        const bool gone = std::chrono::duration<float>(now - seen).count() > 0.7f;
        if (g_stance_step == 0 && t > 4) AccessSay("the ball can't be moved now"), g_stance = 0, g_stance_step = 5;
        else if (g_stance_step == 1 && gone) AccessSay("ball position closed"), g_stance = 0, g_stance_step = 5;  // a pause, say
        else if (g_stance_step == 0 ? open : g_stance_step == 1 ? g_stance_lock && t >= 0.4f : g_stance_step == 2 ? !open || t > 4 : t >= 0.3f)
            g_stance_step++, start = now;
        if (g_stance_step >= 4) {
            phase = Phase::Idle;
            g_stance_open = g_stance_lock = false;
            if (g_stance_step == 4) g_stance_said = g_stance;
            g_stance_busy = false;
        }
        break;
    }
    case Phase::Press:
        if (t >= current.held) phase = Phase::Release, start = now;
        break;
    case Phase::Release:
        if (t >= (g_to_putter > 0 ? 0.35f : 0.06f)) phase = Phase::Idle;
        break;
    case Phase::Back: {
        static int dumps = 0;  // TEMP: guest RAM at the top of the backswing and after the stroke
        const float p = PowerAt(t, putt);
        g_tone.hz = tapped ? 260.f * std::pow(3.f, p) : 0.f;
        if (tapped && !marked && p >= power) {
            marked = true, g_tone.ding = 1;
            if (g_dump) std::fprintf(stderr, "[ACCESS] golf: ding for %d%% at %.3f s\n", g_power, t);
        }
        if (tapped && !topped && p >= 1) {
            topped = true, g_tone.ding = 2;
            if (g_dump) std::fprintf(stderr, "[ACCESS] golf: knock at %.3f s\n", t);
        }
        if (tapped && !g_down_go && t >= back_s) {  // no second tap: the stick eased home, which is no stroke
            g_tone.hz = 0, g_backswing = false;
            phase = Phase::Ease, start = now;
            AccessSay("no swing");
            break;
        }
        if (tapped ? g_down_go : t >= back_s) {
            g_tone.hz = 0, g_backswing = false;
            phase = Phase::Through, start = now;
            if (putt) {
                std::lock_guard hl(g_lock);
                PuttStart();
            }
            if (tapped) {
                AccessSay(std::to_string(static_cast<int>(std::lround(p * 100))) + " percent" + (g_boost_taps ? ", " + std::to_string(g_boost_taps) + (g_boost_taps == 1 ? " boost" : " boosts") : ""));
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
        ly = g_stance_step == 0 || (g_stance_step == 1 && !g_panel) ? 0 : static_cast<int16_t>(32767 * g_stance);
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
        {   // each tap of Shift is one press of White, long enough for the game to see and apart from the next
            static Clock::time_point white;
            const float w = std::chrono::duration<float>(now - white).count();
            if (g_boost_due > 0 && w > 0.08f) g_boost_due--, white = now, analog[kWhite] = 255;
            else if (w < 0.04f) analog[kWhite] = 255;
        }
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
