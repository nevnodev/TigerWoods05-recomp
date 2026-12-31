// access_menus.cpp - speaking menus for screen reader users (TW05_ACCESS, on by default).
//
// The front end is EA's UI Studio (Data/FEnd/FEnd.xbx). Each text on a screen is an element drawn by 0x114900, which
// hands its string to the font (0x17E850); each picture is drawn by 0x113430 (element in esi). UI Studio's draw state
// at 0x399AF8 (from 0x115AF0) holds where an element goes: x and y in the 640 x 480 frame at +48 and +52, alpha at +76.
// The text element handler 0x115230 (element, op, ?, data) sets a text's style with op 8; the chosen row's texts
// get a style of their own.
//
// Texts that share a line make a row, read left to right. The row with the highlight is found by the first of:
//  - the style the game gives the chosen row's texts,
//  - its text drawn by more than one element of one kind (the glow a newly chosen item gets for a moment),
//  - pictures that moved or appeared on it (the arrows either side of a setting), followed until the screen changes;
//    on a screen that holds still with none, a row with pictures either side, or a message box's A beside a choice,
//  - the bar behind a row that lit up,
//  - its text a brighter colour of its own among texts that otherwise share one (the main menu),
//  - on a keyboard (ten or more keys of one kind), the one key in a colour of its own; then only that key is said.
// Also spoken: a screen's title, the middle one of a row of three tabs once it stops sliding and again when a list or
// keyboard lets go of the focus, a message box's words, a text box's words as they are typed, and the few new texts
// of a screen that has nothing else to say (a lesson's tip). A changed screen is spoken once it holds still for a few
// frames, title first. A frame ends when a text element comes round again.
//
// Ported from the same reader for Tiger Woods PGA TOUR 2004, whose front end is the same UI Studio.
// TW05_ACCESS=0 turns it off; TW05_ACCESS_DUMP=1 logs each screen's texts and the highlight picks.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <array>
#include <atomic>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <cstdio>

#include "access_speech.h"
#include "access_typing.h"
#include "access_golf.h"
#include "settings.h"

extern "C" {
extern ptrdiff_t g_xbox_mem_offset;
}
#if defined(_MSC_VER)
extern "C" __declspec(thread) uint32_t g_esp, g_esi;
#else
extern "C" __thread uint32_t g_esp, g_esi;
#endif

namespace kernel {
inline const uint8_t *Guest(uint32_t va) { return reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(g_xbox_mem_offset) + va); }
inline uint32_t R32(uint32_t va) { uint32_t v; std::memcpy(&v, Guest(va), 4); return v; }
inline uint16_t R16(uint32_t va) { uint16_t v; std::memcpy(&v, Guest(va), 2); return v; }
inline std::string ReadCString(uint32_t va, size_t max) {
    if (va < 0x10000 || va >= 0x84000000) return {};
    const char *p = reinterpret_cast<const char *>(Guest(va));
    size_t n = 0;
    while (n < max && p[n]) ++n;
    return std::string(p, n);
}
}  // namespace kernel
#define LOGR(...) (std::fprintf(stderr, "[ACCESS] " __VA_ARGS__), std::fputc('\n', stderr))

namespace {

constexpr uint32_t kState = 0x399AF8;  // UI Studio's draw state for the element being drawn
constexpr float kSameLine = 8, kOnRow = 14;
constexpr float kTabs = 70;          // above: a screen's tabs (2005's main menu starts at 74)
constexpr float kLegends = 400;      // below: the button legends (A Select, B Back)
constexpr uint16_t kTitle = 0x12;    // a screen's title: OPTIONS, USER SELECT
constexpr uint16_t kMessage = 0x1301;  // a message box's text: "Checking... Please Wait"
constexpr uint32_t kDisabled = 0xFF646464;  // a key or item that can't be chosen (the keyboard's Tab)
constexpr uint16_t kLabel = 0x2;    // a row's label (SETUP, MONTH): said before its value
constexpr uint16_t kField = 0x300;  // a text box being typed into (a new user's name)
const bool dump = [] { const char *v = std::getenv("TW05_ACCESS_DUMP"); return v && *v && *v != '0'; }();  // test runs: screens and cursor pictures in the log
constexpr int kStill = 6;            // frames a changed screen holds before it is spoken

struct Text {
    uint32_t element;
    std::string text;
    float x, y;
    uint32_t colour;
    uint16_t flags;
    uint32_t state = 0;  // the element's word at +8: 2005 sets 6 in it on the chosen row of a popup list (0x40007 for 0x40001)
};
struct Picture {
    uint32_t element;
    float x, y, alpha;
    uint32_t colour = 0;  // its corners' colour when all four share one (0xAABBGGRR), else 0: a colour swatch
};

// TEMP raw probe (TW05_ACCESS_RAW=1): what changes from frame to frame on a screen that looks the same
const bool raw = [] { const char *v = std::getenv("TW05_ACCESS_RAW"); return v && *v && *v != '0'; }();
std::map<uint32_t, std::array<uint32_t, 64>> g_raw_now, g_raw_last;   // element: draw state words, then element words
std::map<uint32_t, std::string> g_raw_text;
std::vector<std::string> g_raw_ops;
void RawFinish(const std::vector<Picture>& pics, const std::map<uint32_t, Picture>& last_pics) {
    int n = 0;
    for (const auto& [e, words] : g_raw_now) {
        auto was = g_raw_last.find(e);
        if (was == g_raw_last.end()) continue;
        for (int i = 0; i < 64 && n < 400; i++)
            if (words[i] != was->second[i] && !(i < 32 && (i <= 7 || (i >= 24 && i <= 29)))) {  // not the transform
                LOGR("raw: text %08X '%s' %s+%02X %08X -> %08X", e, g_raw_text[e].c_str(), i < 32 ? "state" : "elem", (i % 32) * 4, was->second[i], words[i]);
                n++;
            }
    }
    for (const Picture& p : pics) {
        auto was = last_pics.find(p.element);
        if (was == last_pics.end()) { if (!last_pics.empty() && n++ < 60) LOGR("raw: picture %08X new %.0f,%.0f a%.2f", p.element, p.x, p.y, p.alpha); }
        else if ((std::fabs(was->second.x - p.x) > 0.5f || std::fabs(was->second.y - p.y) > 0.5f || std::fabs(was->second.alpha - p.alpha) > 0.01f) && n++ < 60)
            LOGR("raw: picture %08X %.0f,%.0f a%.2f -> %.0f,%.0f a%.2f", p.element, was->second.x, was->second.y, was->second.alpha, p.x, p.y, p.alpha);
    }
    for (const auto& [e, p] : last_pics)
        if (std::none_of(pics.begin(), pics.end(), [&](const Picture& q) { return q.element == e; }) && n++ < 60) LOGR("raw: picture %08X gone", e);
    for (const std::string& o : g_raw_ops) LOGR("raw: op %s", o.c_str());
    g_raw_ops.clear();
    g_raw_last.swap(g_raw_now);
    g_raw_now.clear();
}

// the game's thread only
std::vector<Text> g_texts;
std::atomic<bool> g_opening{false};  // the opening screen, PRESS START, is up
std::vector<Picture> g_pictures;
int g_current = -1;  // the text element being drawn

std::map<uint32_t, Picture> g_last_pictures;  // the frame before
std::vector<uint32_t> g_last_screen;          // its text elements, to tell a change
std::set<uint32_t> g_box;                     // a message box's own texts while one is up
std::string g_message;                        // its words
std::string g_field;                          // a text box's words
uint32_t g_field_text = 0;                    // and where the game has them
std::vector<std::pair<uint32_t, uint32_t>> g_styled;  // texts given a style this frame (element, style)
uint32_t g_focus = 0;                         // a text the game styled as the chosen row's (Vital Info)
uint32_t g_lit = 0;                           // the bar behind a row that lit up last (EA SPORTS TRAX's songs)
std::string g_key;                            // the key the highlight is on, when it is a keyboard's
std::set<uint32_t> g_seen;                    // the pictures this screen has drawn, to tell one that appeared
uint32_t g_cursor = 0;                        // the picture that marks the row, once one moved
int g_still = 0;                              // frames the text elements have stayed the same

// what was spoken last, and what is waiting for the screen to hold still
std::string g_title, g_tab, g_said_message;
std::vector<std::string> g_said;
std::string g_new_title, g_new_tab, g_new_message, g_new_row;
std::set<uint32_t> g_before;  // the text elements before the screen changed, to tell its new ones
bool g_changing = false;      // the screen changed and has not held still yet
bool g_spoke = false;         // something was spoken since it changed

float F(uint32_t va) {
    float f;
    const uint32_t w = kernel::R32(va);
    std::memcpy(&f, &w, 4);
    return f;
}

// the game's text, Latin-1, as UTF-8; its font draws the registered sign at 0xA6
std::string Utf8(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        if (c == 0xA6) c = 0xAE;
        if (c < 0x80) out += char(c);
        else out += char(0xC0 | (c >> 6)), out += char(0x80 | (c & 0x3F));
    }
    return out;
}

// a screen's title: 2004 gives it a flag of its own; 2005 draws it with the label flag outside the frame's layout
// (and the pause menu's heading, drawn as plain text over its list)
bool IsTitle(const Text& t) {
    return t.flags == kTitle || (t.flags == kLabel && t.x == 0 && t.y == 0) || t.text == "GAME PAUSED";
}

bool g_box_choices = false;  // the message box up has choices of the kind all have (flags 1): its heading is not one

// a text that can be part of a row: shown, not a title, tab, legend or message, and in the box while one is up
bool InRows(const Text& t) {
    if (t.text.empty() || t.colour == kDisabled || t.flags == kField || IsTitle(t) || t.flags == kMessage || t.y < kTabs || t.y > kLegends) return false;
    if (g_box_choices && t.flags == 0) return false;
    return g_box.empty() || g_box.count(t.element);
}

// a colour's name, for a swatch the game shows as a setting's value (Game Face II: skin, eye and hair colour)
std::string ColourName(uint32_t abgr, bool hair) {
    const float r = float(abgr & 0xFF) / 255, g = float((abgr >> 8) & 0xFF) / 255, b = float((abgr >> 16) & 0xFF) / 255;
    const float hi = std::max({r, g, b}), lo = std::min({r, g, b}), l = (hi + lo) / 2, d = hi - lo;
    const float sat = d < 1e-4f ? 0 : d / (1 - std::fabs(2 * l - 1));
    if (sat < 0.12f || d < 0.06f) return l < 0.12f ? "black" : l < 0.35f ? "dark grey" : l < 0.65f ? "grey" : l < 0.9f ? "light grey" : "white";
    float h = hi == r ? std::fmod((g - b) / d, 6.f) : hi == g ? (b - r) / d + 2 : (r - g) / d + 4;
    h *= 60;
    if (h < 0) h += 360;
    if (h >= 12 && h < 45)  // skin and most hair: browns by lightness
        return hair && l >= 0.62f ? (l < 0.74f ? "dark blonde" : "blonde") : l < 0.2f ? "very dark brown" : l < 0.35f ? "dark brown" : l < 0.5f ? "brown" : l < 0.62f ? "light brown" : l < 0.74f ? "tan" : "pale";
    if (h >= 45 && h < 70) return l < 0.35f ? "dark gold" : l < 0.7f ? "blonde" : "light blonde";
    const char* name = h < 12 || h >= 340 ? (l < 0.35f ? "auburn" : "red") : h < 165 ? "green" : h < 195 ? "teal" : h < 255 ? "blue" : h < 290 ? "purple" : "pink";
    const std::string shade = l < 0.3f ? "dark " : sat < 0.4f ? "pale " : l > 0.72f ? "light " : "";
    return shade + name;
}

// The name with a number where the setting has shown another colour of that name ("blue 2"): a change is always heard.
std::string SwatchName(const std::string& setting, uint32_t colour) {
    static std::map<std::string, std::vector<uint32_t>> seen;
    const std::string name = ColourName(colour, setting.find("HAIR") != std::string::npos);
    std::vector<uint32_t>& same = seen[setting + "|" + name];
    size_t i = std::find(same.begin(), same.end(), colour) - same.begin();
    if (i == same.size()) same.push_back(colour);
    return i ? name + " " + std::to_string(i + 1) : name;
}

// the texts on the line at y, left to right, each once
std::vector<std::string> Row(float y) {
    std::vector<const Text*> on;
    for (const Text& t : g_texts)
        if (InRows(t) && std::fabs(t.y - y) <= kSameLine && !(t.x > 95 && t.x < 110 && (t.text == "ATTRIBUTE" || t.text == "MODIFIERS" || t.text == "TOTAL")))
            on.push_back(&t);  // (GOLFER SELECT's table headings, all in one spot)
    std::vector<std::string> row;
    while (!on.empty()) {
        size_t left = 0;
        for (size_t i = 1; i < on.size(); i++)
            // a label first (its x is not always left of its value's: APPEARANCE), then left to right
            if ((on[i]->flags == kLabel) != (on[left]->flags == kLabel) ? on[i]->flags == kLabel : on[i]->x < on[left]->x) left = i;
        bool seen = false;
        for (const std::string& s : row) seen |= s == on[left]->text;
        if (!seen) row.push_back(on[left]->text);
        on.erase(on.begin() + std::ptrdiff_t(left));
    }
    // a label alone: its value may be a swatch of colour beside it
    if (row.size() == 1 && (row[0].find("COLOR") != std::string::npos || row[0].find("COLOUR") != std::string::npos || row[0] == "HAIR" || row[0] == "FACIAL HAIR")) {
        float label_x = 0;
        for (const Text& t : g_texts)
            if (InRows(t) && std::fabs(t.y - y) <= kSameLine) label_x = t.x;
        const Picture* swatch = nullptr;  // the nearest: the next row's swatch is only a line away
        for (const Picture& p : g_pictures)
            if (p.colour && p.x > label_x && std::fabs(p.y - y) <= kOnRow && (!swatch || std::fabs(p.y - y) < std::fabs(swatch->y - y))) swatch = &p;
        if (swatch) row.push_back(SwatchName(row[0], swatch->colour));
    }
    return row;
}

// a row of tabs of one kind near the top, the middle one chosen (Options: HIGHLIGHTS, GAME SETUP, PASSWORD; Game Modes:
// five, SKILLZONE to BATTLE GOLF, drawn over a strip of one name repeated, which is left out)
std::string MiddleTab() {
    for (const Text& t : g_texts) {
        if (t.text.empty() || t.y >= kTabs || IsTitle(t)) continue;
        std::vector<const Text*> row;
        for (const Text& u : g_texts)
            if (!u.text.empty() && u.flags == t.flags && u.colour == t.colour && std::fabs(u.y - t.y) <= kSameLine) row.push_back(&u);
        std::vector<const Text*> tabs;
        for (const Text* u : row) {
            int same = 0;
            for (const Text* v : row) same += v->text == u->text;
            if (same == 1) tabs.push_back(u);
        }
        if (tabs.size() < 3 || tabs.size() % 2 == 0) continue;
        std::sort(tabs.begin(), tabs.end(), [](const Text* a, const Text* b) { return a->x < b->x; });
        if (tabs.back()->x - tabs.front()->x < 200) continue;  // lines of one block, not tabs across the screen
        return tabs[tabs.size() / 2]->text;
    }
    return {};
}

// the line of the row a picture marks, or NAN: pictures sit a little above their row's text (the arrows either side
// of a setting by 3, a message box's A by 8)
float OnRow(float y) {
    float best = NAN;
    for (const Text& t : g_texts)
        if (InRows(t) && std::fabs(t.y - (y + 3)) <= kOnRow && (std::isnan(best) || std::fabs(t.y - (y + 3)) < std::fabs(best - (y + 3)))) best = t.y;
    return best;
}

// a keyboard key as words, as a screen reader may leave a lone symbol unsaid
std::string KeyName(const std::string& key) {
    static const std::map<std::string, std::string> names = {
        {"`", "grave"}, {"-", "dash"}, {"=", "equals"}, {"[", "left bracket"}, {"]", "right bracket"},
        {"\\", "backslash"}, {";", "semicolon"}, {"'", "apostrophe"}, {",", "comma"}, {".", "period"},
        {"/", "slash"}, {"Back", "Backspace"}, {"~", "tilde"}, {"!", "exclamation"}, {"@", "at"}, {"#", "number sign"},
        {"$", "dollar"}, {"%", "percent"}, {"^", "caret"}, {"&", "and"}, {"*", "star"}, {"(", "left paren"},
        {")", "right paren"}, {"_", "underscore"}, {"+", "plus"}, {"{", "left brace"}, {"}", "right brace"},
        {"|", "bar"}, {":", "colon"}, {"\"", "quote"}, {"<", "less than"}, {">", "greater than"}, {"?", "question"},
        {" ", "space"}};
    auto n = names.find(key);
    return n == names.end() ? key : n->second;
}

// a text on a line that spans the screen, as a row of tabs
bool Spread(const Text& t) {
    float left = t.x, right = t.x;
    for (const Text& u : g_texts)
        if (!u.text.empty() && u.flags == t.flags && std::fabs(u.y - t.y) <= kSameLine) left = std::min(left, u.x), right = std::max(right, u.x);
    return right - left >= 200;
}

// the line of the row a lit picture marks, or NAN: a bar behind it starts a little above its text (EA SPORTS TRAX by
// 9), arrows beside it level with it (Vital Info)
float OnBar(float y) {
    float best = NAN;
    for (const Text& t : g_texts)
        if (InRows(t) && t.y >= y - 4 && t.y <= y + 14 && (std::isnan(best) || std::fabs(t.y - (y + 5)) < std::fabs(best - (y + 5)))) best = t.y;
    return best;
}

// the line the highlight is on, or NAN
float Highlight(bool same_screen) {
    g_key.clear();
    // a new screen: the text styled as chosen on the last one may live on as something else (2005 flies the chosen
    // main menu item up to be the popup's heading)
    if (!same_screen) g_focus = 0;

    // the game's own word: of texts styled together, the one styled 0 while the rest got another style
    {
        uint32_t chosen = 0;
        bool others = false;
        // 2004 styles the chosen row 0 and the rest another; 2005 styles it 0x40007 and the rest 0x40001 (6 is the choice)
        int marked = 0;
        for (const auto& [e, style] : g_styled) marked += (style & 6) == 6;
        for (const auto& [e, style] : g_styled)
            if (marked == 1 ? (style & 6) == 6 : style == 0) chosen = e;
            else others = true;
        if (chosen && others) {
            g_focus = chosen;
            g_cursor = g_lit = 0;
            if (dump) LOGR("access: styled %08X", chosen);
        }
        g_styled.clear();
    }
    if (g_focus)
        for (const Text& t : g_texts)
            if (t.element == g_focus && InRows(t)) return t.y;
    // 2005's popup lists: the one text of a list whose element word has 6 set, the rest of the list not
    for (const Text& t : g_texts) {
        if (!InRows(t) || (t.state & 6) != 6) continue;
        int others = 0, chosen = 0;
        for (const Text& u : g_texts)
            if (InRows(u) && u.flags == t.flags && (u.state >> 16) == (t.state >> 16) && (u.state & 0xFFF0) == (t.state & 0xFFF0)) ((u.state & 6) == 6 ? chosen : others)++;
        if (chosen == 1 && others >= 1) return t.y;
    }
    // 2005's main menu: the chosen item slides right of the column the others line up in
    {
        const Text* out = nullptr;
        int lined = 0;
        float column = 1e9f;
        for (const Text& t : g_texts)
            if (InRows(t)) column = std::min(column, t.x);
        for (const Text& t : g_texts) {
            if (!InRows(t) || t.x > column + 40) continue;
            if (t.x <= column + 2) lined++;
            else if (t.x >= column + 20 && !out) out = &t;
            else { out = nullptr; lined = -99; break; }  // still sliding: wait for it to settle
        }
        if (out && lined >= 3) {
            int same_line = 0;
            for (const Text& t : g_texts)
                if (InRows(t) && std::fabs(t.y - out->y) <= kSameLine) same_line++;
            if (same_line == 1) return out->y;
        }
    }
    // a text drawn by more than one element of one kind: the glow
    for (size_t i = 0; i < g_texts.size() && same_screen; i++)
        for (size_t j = i + 1; j < g_texts.size(); j++) {
            const Text &a = g_texts[i], &b = g_texts[j];
            if (InRows(a) && InRows(b) && a.text == b.text && a.element != b.element && a.flags == b.flags && std::fabs(a.y - b.y) <= kSameLine)
                { if (dump) LOGR("access: glow %s", a.text.c_str()); return a.y; }
        }

    // a picture that moved onto a row, or appeared on one, on a screen that stayed
    if (!same_screen) g_cursor = g_lit = 0;
    else {
        // the line most pictures moved or appeared on (the arrows come as sets), nearest a row's line on a tie
        std::map<int, std::pair<int, uint32_t>> lines;  // picture y: how many, and one of them
        for (const Picture& p : g_pictures) {
            auto was = g_last_pictures.find(p.element);
            const bool settled = g_still >= kStill;  // not pictures sliding in with a new screen
            const bool moved = settled && was != g_last_pictures.end() && std::fabs(was->second.y - p.y) >= 10 && std::fabs(was->second.x - p.x) < 2;
            const bool appeared = settled && was == g_last_pictures.end() && !g_last_pictures.empty() && !g_seen.count(p.element);
            if (dump && (moved || appeared)) LOGR("access: picture %08X %s %.0f,%.0f", p.element, moved ? "moved" : "appeared", p.x, p.y);
            if ((moved || appeared) && !std::isnan(OnRow(p.y))) {
                auto& line = lines[int(std::lround(p.y))];
                if (!line.first) line.second = p.element;
                line.first += moved ? 2 : 1;  // one picture appearing alone is likely a blinking caret
            }
        }
        for (auto i = lines.begin(); i != lines.end();) i = i->second.first < 2 ? lines.erase(i) : std::next(i);

        // a bar in a column of bars brightening to be the brightest of them: the row on it has the highlight
        uint32_t lit = 0;
        for (const Picture& p : g_pictures) {
            auto was = g_last_pictures.find(p.element);
            if (g_still < kStill || was == g_last_pictures.end() || p.alpha <= was->second.alpha + 0.005f || std::isnan(OnBar(p.y))) continue;
            int column = 0;
            bool brightest = true;
            for (const Picture& q : g_pictures)
                if (q.element != p.element && std::fabs(q.x - p.x) < 3 && std::fabs(q.y - p.y) >= 10) {
                    column++;
                    brightest &= q.alpha < p.alpha;
                }
            if (column >= 2 && brightest) lit = p.element;
        }
        if (lit && lit != g_lit) {
            if (dump) LOGR("access: lit %08X", lit);
            g_lit = lit;
            g_cursor = 0;
        }
        int most = 0;
        float near = kOnRow + 1;
        for (const auto& [py, line] : lines) {
            const float d = std::fabs(OnRow(float(py)) - (float(py) + 3));
            if (line.first > most || (line.first == most && d < near)) {
                most = line.first;
                near = d;
                g_cursor = line.second;
                g_lit = 0;
            }
        }
    }
    if (g_lit)
        for (const Picture& p : g_pictures)
            if (p.element == g_lit) {
                const float y = OnBar(p.y);
                if (!std::isnan(y)) return y;
            }
    if (g_cursor)
        for (const Picture& p : g_pictures)
            if (p.element == g_cursor) {
                const float y = OnRow(p.y);
                if (!std::isnan(y)) return y;
            }

    // a colour of its own: one text in it, two or more sharing another, all with the same flags
    for (const Text& t : g_texts) {
        if (!InRows(t)) continue;
        int same = 0, other = 0;
        uint32_t other_colour = 0;
        bool one_other = true;
        for (const Text& u : g_texts) {
            if (u.flags != t.flags || !InRows(u)) continue;
            if (u.colour == t.colour) same++;
            else if (!other++) other_colour = u.colour;
            else one_other &= u.colour == other_colour;
        }
        if (same == 1 && other >= 2 && one_other && (t.colour & 0xFF) > (other_colour & 0xFF)) return t.y;
    }

    // a key of a keyboard: the one text of ten or more of one kind in a colour of its own (dark on a lit key)
    for (const Text& t : g_texts) {
        if (!InRows(t)) continue;
        int same = 0, all = 0;
        for (const Text& u : g_texts)
            if (u.flags == t.flags && InRows(u)) all++, same += u.colour == t.colour;
        if (same == 1 && all >= 10) {
            g_key = t.text;
            return t.y;
        }
    }
    return NAN;
}

// ---- making a golfer: Game Face II, the clothes, the swing, the attributes

// what presses one of the pad's buttons: its key, or the controller's own button once that is used (input_sdl.cpp)
std::string KeyFor(const char* control) { return tw_input_prompt_name(control); }

// a text's words: a line's end is a stop where a sentence starts, and a run of spaces is where the game draws a
// button's picture. The two that do both show Y ("Press Y To Purchase/Outfit Item", "ADVANCED options by pressing Y").
std::string Words(const std::string& text) {
    std::string out;
    for (size_t i = 0; i < text.size();) {
        size_t j = i;
        bool line = false;
        while (j < text.size() && (text[j] == ' ' || text[j] == '\n' || text[j] == '\r')) line |= text[j] == '\n', j++;
        if (j == i) { out += text[i++]; continue; }
        if (!out.empty() && j < text.size()) {
            if (line) {
                if (text[j] == '.') { i = j; continue; }
                if (std::isalnum(uint8_t(out.back())) && std::isupper(uint8_t(text[j]))) out += '.';
            } else if (j - i >= 6)
                out += " " + (text.find("Purchase/Outfit") != std::string::npos || text.find("ADVANCED options") != std::string::npos || text.find("ideal ball path") != std::string::npos ? KeyFor("Y") : std::string("the button shown"));
            out += ' ';
        }
        i = j;
    }
    return out;
}

std::string TitleNow() {
    for (const Text& t : g_texts)
        if (IsTitle(t) && t.text.find_first_not_of(' ') != std::string::npos) return t.text;
    return {};
}

bool IsNumber(const std::string& s) {  // "50%" or "50": a slider's value
    return !s.empty() && std::isdigit(uint8_t(s[0])) && s.find_first_not_of("0123456789%") == std::string::npos;
}

// A slider's value is drawn on its bar, 10 or 11 above its label's line, and only on the chosen row: put it on the line.
void SliderValues() {
    for (Text& v : g_texts) {
        if (v.flags != 1 || !IsNumber(v.text) || v.y < kTabs) continue;
        for (const Text& t : g_texts)
            if (t.flags == kLabel && !t.text.empty() && t.y - v.y >= 9.5f && t.y - v.y <= 13 && t.x < v.x) {
                v.y = t.y;
                break;
            }
    }
}

bool g_in_shop = false;
std::string g_new_shop;  // the shop's words, waiting to be said

// The clothes (SHIRTS, PANTS/SHORTS, SHOES and the Pro Shop's like them): every text of the item is drawn at the panel's
// own corner, so none is on a line of its own. They are read by their words and taken out of the screen's texts.
void Shop(const std::string& title) {
    static std::string said_item, said_state, said_category, said_cash, was, hinted;
    static int still = 0, away = 0;
    const Text* count = nullptr;
    bool brand = false, box = false;
    for (const Text& t : g_texts) {
        const size_t slash = t.text.find(" / ");
        if (t.flags == 1 && slash != std::string::npos && slash > 0 && t.text.find_first_not_of("0123456789 /") == std::string::npos) count = &t;
        brand |= t.text.rfind("BRAND:", 0) == 0;
        box |= t.flags == kMessage && !t.text.empty();
    }
    g_in_shop = count && brand && !box;
    if (!count || !brand) {
        if (++away > 20) said_item.clear(), said_category.clear(), said_cash.clear(), g_new_shop.clear(), hinted.clear();
        return;
    }
    away = 0;
    const auto trim = [](std::string s) {
        const size_t a = s.find_first_not_of(' '), b = s.find_last_not_of(' ');
        s = a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
        for (size_t i; (i = s.find(" /")) != std::string::npos;) s.replace(i, 2, " and ");  // "Black /Light Bone"
        for (size_t i; (i = s.find("$ ")) != std::string::npos;) s.erase(i + 1, 1);
        return s;
    };
    const auto after = [&](const Text& t, const char* head, std::string& to) {
        if (t.text.rfind(head, 0) != 0) return false;
        to = trim(t.text.substr(std::strlen(head)));
        return true;
    };
    std::string name, colour, maker, level, stock, price, cash, category, helps, action;
    bool own = false, back = false, advance = false;
    std::vector<uint32_t> drop;
    const float px = [&] { for (const Text& t : g_texts) if (t.text.rfind("BRAND:", 0) == 0) return t.x; return 0.f; }();
    const float py = [&] { for (const Text& t : g_texts) if (t.text.rfind("BRAND:", 0) == 0) return t.y; return 0.f; }();
    for (const Text& t : g_texts) {
        if (t.flags == kMessage || IsTitle(t)) continue;
        back |= t.text == "BACK" && t.y > kLegends;
        advance |= t.text == "ADVANCE" && t.y > kLegends;
        if (t.y > kLegends) continue;
        const bool panel = std::fabs(t.x - px) < 1 && std::fabs(t.y - py) < 1;
        if (after(t, "BRAND:", maker) || after(t, "COLOR:", colour) || after(t, "LEVEL:", level) || after(t, "AVAILABILITY:", stock) || after(t, "PURCHASE PRICE:", price)) {
        } else if (t.text == "YOU OWN THIS ITEM") own = true;
        else if (t.text == "EQUIP" || t.text.rfind("PURCHASE", 0) == 0) action = t.text;
        else if (&t == count || t.text.find_first_not_of(' ') == std::string::npos) {
        } else if (panel && t.text.find('$') != std::string::npos) cash = trim(t.text);
        else if (panel && t.flags == 1 && t.text != "BUYING INFO") name = trim(t.text);
        else if (panel && t.flags == 0) helps += (helps.empty() ? "" : " and ") + trim(t.text);  // what it adds to: LUCK
        else if (panel) {
        } else if (!box && t.flags == 1 && std::fabs(t.y - py) > 20) category = trim(t.text);
        else continue;
        drop.push_back(t.element);
    }
    if (stock == "PURCHASED") own = true;
    std::string state = own ? (action.empty() ? "wearing it" : "you own it") : price.empty() ? stock : price;
    if (!own && !price.empty() && stock != "IN STOCK") state += ", " + stock;
    if (!own && back && !advance) state = "Preview. " + KeyFor("B") + ", back";
    const std::string place = trim(count->text), of = place.substr(0, place.find(' '));
    g_texts.erase(std::remove_if(g_texts.begin(), g_texts.end(), [&](const Text& t) { return std::find(drop.begin(), drop.end(), t.element) != drop.end(); }), g_texts.end());
    const std::string all = name + "|" + colour + "|" + maker + "|" + state + "|" + cash + "|" + category + "|" + place + (back ? "b" : "");
    still = all == was ? still + 1 : 0;
    was = all;
    if (box) {  // read again once the box has gone
        said_item.clear();
        g_new_shop.clear();
        return;
    }
    if (still < kStill || !back || name.empty()) return;
    std::string line;
    const auto add = [&](const std::string& s) { if (!s.empty()) line += (line.empty() ? "" : ", ") + s; };
    const std::string item = name + "|" + colour + "|" + maker + "|" + place + "|" + category;
    if (item != said_item) {
        if (category != said_category) line = category + ". ";
        std::string words = name;
        for (const std::string& s : {colour, maker, state, level.empty() ? std::string() : "level " + level, helps.empty() ? std::string() : "adds " + helps})
            if (!s.empty()) words += ", " + s;
        line += words + ", " + of + " of " + place.substr(place.rfind(' ') + 1);
    } else if (state != said_state) line = state;
    if (cash != said_cash && !cash.empty()) add("cash " + cash);
    if (line.empty()) return;
    if (hinted != title) {  // the screen's own button legends, once
        hinted = title;
        line += ". " + KeyFor("Y") + ", wear or buy. " + KeyFor("X") + ", search. " + KeyFor("A") + ", next screen";
    }
    said_item = item, said_state = state, said_category = category, said_cash = cash;
    g_new_shop = line;
}

// CREATE-A-SWING's rows have the same names in each part of the swing, which only a picture tells
const char* SwingPart(float y) {
    return y < 110 ? "Address" : y < 177 ? "Backswing" : y < 229 ? "Top of swing" : y < 280 ? "Downswing" : y < 336 ? "Follow through" : nullptr;
}

void Finish() {
    if (raw) RawFinish(g_pictures, g_last_pictures);
    {   // on a course, the shot HUD is the golf reader's (access_golf.cpp)
        std::vector<access_golf::HudText> hud;
        for (const Text& t : g_texts) hud.push_back({t.text, t.x, t.y});
        const bool shot = access_golf::Frame(hud);
        if (shot)
            g_texts.erase(std::remove_if(g_texts.begin(), g_texts.end(), [](const Text& t) { return access_golf::IsHud(t.text, t.x, t.y); }), g_texts.end());
        // the course's legend for a hint (a button's picture beside it) comes and goes with every menu
        g_texts.erase(std::remove_if(g_texts.begin(), g_texts.end(), [](const Text& t) { return t.text == "GAMEPLAY HINT" && t.x < 100 && t.y > 250; }), g_texts.end());
    }
    g_opening = std::any_of(g_texts.begin(), g_texts.end(), [](const Text& t) { return t.text == "PRESS START"; });
    const std::string title_now = TitleNow();
    const bool making = title_now == "GAME FACE II" || title_now == "GAMEFACE II" || title_now == "SET INITIAL SWING" || title_now == "CREATE-A-SWING" || title_now == "ATTRIBUTES";
    if (!making)
        g_texts.erase(std::remove_if(g_texts.begin(), g_texts.end(), [](const Text& t) { return access_golf::IsResult(t.text, t.x, t.y); }), g_texts.end());
    if (making)  // flashes over the golfer at every change, as if the screen had changed
        g_texts.erase(std::remove_if(g_texts.begin(), g_texts.end(), [](const Text& t) { return t.text == "CUSTOMIZING"; }), g_texts.end());
    SliderValues();
    Shop(title_now);
    std::vector<uint32_t> screen;
    for (const Text& t : g_texts) screen.push_back(t.element);
    // the same screen: nothing new but what came and went lately (a blinking caret), and at most two gone (a glow)
    static uint32_t frame = 0;
    static std::map<uint32_t, uint32_t> last_drawn;  // element: the frame it was last drawn
    frame++;
    bool same_screen = !g_last_screen.empty();
    for (uint32_t e : screen) {
        auto d = last_drawn.find(e);
        if (std::find(g_last_screen.begin(), g_last_screen.end(), e) == g_last_screen.end() && (d == last_drawn.end() || frame - d->second > 60))
            same_screen = false;
    }
    int gone = 0;
    for (uint32_t e : g_last_screen) gone += std::find(screen.begin(), screen.end(), e) == screen.end();
    if (gone > 2) same_screen = false;
    for (uint32_t e : screen) last_drawn[e] = frame;
    g_still = same_screen ? g_still + 1 : 0;

    // a message box: its text, and the texts that came with it
    // a message box: its lines top to bottom, and the texts that came with it
    std::vector<const Text*> lines;
    for (const Text& t : g_texts)
        if (t.flags == kMessage && !t.text.empty()) lines.push_back(&t);
    std::stable_sort(lines.begin(), lines.end(), [](const Text* a, const Text* b) { return a->y < b->y; });
    std::string words;
    for (size_t i = 0; i < lines.size(); i++)  // each line once (a glow draws one twice)
        if (lines[i]->text.find_first_not_of(" \n\r") != std::string::npos && std::none_of(lines.begin(), lines.begin() + std::ptrdiff_t(i), [&](const Text* u) { return u->text == lines[i]->text; }))
            words += (words.empty() ? "" : " ") + Words(lines[i]->text);
    if (!lines.empty())  // the box's heading, plain text just over its words (CONFIRM QUIT)
        for (const Text& t : g_texts)
            if (t.flags == 0 && !t.text.empty() && t.y < lines.front()->y && lines.front()->y - t.y < 40 && t.x > 0) {
                if (words.compare(0, t.text.size(), t.text) != 0) words = t.text + ". " + words;
                break;
            }
    const Text* message = lines.empty() ? nullptr : lines.back();
    if (!message) {
        g_box.clear();
        g_message.clear();
        g_said_message.clear();
        g_new_message.clear();  // gone before it was said
    } else if (g_box.empty() || words != g_message) {
        g_box.clear();
        std::set<uint32_t> before(g_last_screen.begin(), g_last_screen.end());
        for (const Text& t : g_texts)
            if (!before.count(t.element) || t.flags == kMessage) g_box.insert(t.element);
        g_message = words;
        g_cursor = 0;
    }
    g_box_choices = false;
    for (const Text& t : g_texts) g_box_choices |= !g_box.empty() && t.flags == 1 && !t.text.empty() && g_box.count(t.element) && t.y >= kTabs && t.y <= kLegends;
    if (!g_message.empty() && g_message != g_said_message) g_new_message = g_message;

    {   // the title; a screen without one forgets it, so a screen come back to says it again (GAME PAUSED)
        bool titled = false;
        for (const Text& t : g_texts)
            if (IsTitle(t) && t.text.find_first_not_of(' ') != std::string::npos) {
                titled = true;
                // on a course a hint box flashes its title on coming back from a menu: its tip is read, not that
                if (t.text != g_title && t.text != "GAMEPLAY HINT") g_new_title = t.text;
                break;
            }
        if (!titled && !same_screen) g_title.clear();
    }
    // a subtitle: one text alone in the band under the title (VITAL INFO, USER NAME), said after the title
    {
        std::string sub;
        int band = 0;
        for (const Text& t : g_texts)
            if (!t.text.empty() && t.y < kTabs && !IsTitle(t) && (t.x != 0 || t.y != 0)) band++, sub = t.text;
        if (band != 1) sub.clear();
        for (const Text& t : g_texts)
            if (IsTitle(t) && t.text == sub) sub.clear();  // USER SELECT says it twice
        if (!sub.empty() && sub != g_tab) g_new_tab = sub;
    }
    // the part of Game Face II a page is for, on a bar over its list (HAIR/SKIN, LOWER BODY): "LENGTH" alone says little
    {
        static std::string part_said, part_was;
        static int part_frames = 0;
        std::string part;
        if (making && g_box.empty())
            for (const Text& t : g_texts)
                if (t.flags == 0 && t.y >= kTabs && t.y < 100 && t.x > 0 && t.x < 145 && !t.text.empty()) { part = t.text; break; }
        part_frames = part == part_was ? part_frames + 1 : 0;
        part_was = part;
        if (!making) part_said.clear();
        if (!part.empty() && part != part_said && part_frames >= 3) {
            part_said = g_new_tab = part;
            g_said.clear();  // its row again after it
            g_new_row.clear();
        }
    }
    // the picture marking the row gone a while on the same screen: the list has let go (A in Options' list gives the
    // focus back to the tabs), so the tab is said again and the row will be when it comes back
    static int cursor_gone = 0;
    bool drawn = false;
    for (const Picture& p : g_pictures) drawn |= p.element == g_cursor;
    cursor_gone = g_cursor && !drawn && same_screen ? cursor_gone + 1 : 0;
    if (cursor_gone >= kStill) {
        g_cursor = 0;
        g_said.clear();
        g_tab.clear();
        cursor_gone = 0;
    }

    // the middle tab, once it has stayed a few frames (the tabs slide when changed)
    static std::string tab_was;
    static int tab_frames = 0;
    const std::string tab = MiddleTab();
    tab_frames = tab == tab_was ? tab_frames + 1 : 0;
    tab_was = tab;
    // (with a message box up only when the tabs moved under it: the main menu's tabs each show their mode's words in one)
    static std::string tab_held;
    // the words wait for it: a box's words change a few frames before the tab's name does
    static int words_wait = 0;
    static std::string words_were;
    if (!tab.empty() && same_screen && !g_message.empty() && g_message != words_were) words_wait = 30;
    words_were = g_message;
    if (words_wait > 0) words_wait--;
    const bool tab_moving = words_wait > 0 || (!tab.empty() && tab_frames < kStill && !tab_held.empty() && tab != tab_held);
    if (!tab.empty() && tab_frames >= kStill) {
        const bool moved = tab != tab_held;  // or newly come to
        if (tab != g_tab && (g_box.empty() || moved)) g_new_tab = tab;
        tab_held = tab;
    }
    if (!same_screen && tab.empty()) tab_held.clear();
    if (!same_screen) {  // a row is spoken again on a screen come back to, and not one of the screen going
        g_said.clear();
        g_new_row.clear();
    }

    // a message box that has held still with nothing chosen yet: the picture nearest one of its choices
    if (!g_box.empty() && !g_cursor && g_still == kStill) {
        float best = 9, left = 1e9f;  // left of the choices, as the A beside them
        for (const Text& t : g_texts)
            if (InRows(t)) left = std::min(left, t.x);
        for (const Picture& p : g_pictures) {
            const float row = OnRow(p.y);
            if (p.x >= left) continue;
            if (!std::isnan(row) && std::fabs(row - (p.y + 3)) < best) {
                best = std::fabs(row - (p.y + 3));
                g_cursor = p.element;
                if (dump) LOGR("access: box cursor %08X %.0f,%.0f", p.element, p.x, p.y);
            }
        }
    }

    // a screen that has held still with nothing chosen yet: a row with pictures either side of it (USER SELECT's arrows)
    if (g_box.empty() && !g_cursor && g_still == kStill && std::isnan(Highlight(true))) {
        for (const Picture& p : g_pictures) {
            const float row = OnRow(p.y);
            if (std::isnan(row)) continue;
            float left = 1e9f, right = -1e9f;
            for (const Text& t : g_texts)
                if (InRows(t) && std::fabs(t.y - row) <= kSameLine) left = std::min(left, t.x), right = std::max(right, t.x);
            bool other_side = false;
            for (const Picture& q : g_pictures)
                if (std::fabs(q.y - p.y) < 2 && ((p.x < left && q.x > right) || (p.x > right && q.x < left))) other_side = true;
            if (other_side) {
                g_cursor = p.element;
                if (dump) LOGR("access: framed cursor %08X %.0f,%.0f", p.element, p.x, p.y);
                break;
            }
        }
    }

    const uint32_t had_cursor = g_cursor;
    const float y = Highlight(same_screen);
    // the list let go: once the screen holds still with no highlight, the tabs have the focus back
    static bool let_go = false;
    if (had_cursor && !g_cursor) let_go = true;
    if (let_go && (g_cursor || g_lit)) let_go = false;
    if (let_go && g_still >= kStill && std::isnan(y)) {
        let_go = false;
        g_tab.clear();
    }
    static bool keyboard = false;  // a keyboard is up
    if (keyboard && g_key.empty() && !same_screen) {
        keyboard = false;
        g_tab.clear();
    }
    const bool keyboard_new = !g_key.empty() && !keyboard;
    if (!g_key.empty()) keyboard = true;
    // the keyboard's keys and text box for typing on the PC keyboard
    {
        std::vector<access_typing::Key> keys;
        std::string field;
        if (!g_key.empty()) {
            uint16_t flags = 0;
            for (const Text& t : g_texts) if (t.text == g_key && InRows(t)) flags = t.flags;
            for (const Text& t : g_texts)
                if (InRows(t) && t.flags == flags) keys.push_back({t.text, t.x, t.y, t.element});
        }
        for (const Text& t : g_texts) if (t.flags == kField) field = t.text;
        access_typing::Publish(!g_key.empty(), keys, g_key, field, g_field_text);
    }
    const bool typing = access_typing::Busy();  // the highlight hops across the keys: only the text box is read
    if (typing && !g_key.empty()) g_said = {KeyName(g_key)};  // where typing leaves the highlight was just said as typed
    if (!std::isnan(y) && !(typing && !g_key.empty())) {
        std::vector<std::string> row = g_key.empty() ? Row(y) : std::vector<std::string>{KeyName(g_key)};
        std::string about, cash, next;  // ATTRIBUTES: what the chosen one does, and the money left
        if (making && !row.empty()) {
            if (title_now == "CREATE-A-SWING" && g_box.empty() && SwingPart(y)) {
                row[0] = std::string(SwingPart(y)) + ", " + row[0];
                const Picture* mark = nullptr;  // its value: the red mark on its bar, 80 wide from 203 on the chosen row
                for (const Picture& p : g_pictures)
                    if (p.colour == 0xFF6464C8 && std::fabs(p.y - y) < 8 && (!mark || std::fabs(p.y - y) < std::fabs(mark->y - y))) mark = &p;
                if (mark) row.push_back(std::to_string(std::clamp(int(std::lround((mark->x - 203) / 0.8f)), 0, 100)) + "%");
            }
            const bool points = title_now == "ATTRIBUTES" ||  // also a tab of GAME FACE II
                                std::any_of(g_texts.begin(), g_texts.end(), [](const Text& t) { return t.text.rfind("CASH FOR NEXT POINT", 0) == 0; });
            if (points && g_box.empty())
                for (const Text& t : g_texts) {
                    if (t.flags == 1 && t.x == 0 && !t.text.empty() && t.text.back() == '.') about = t.text;
                    if (t.flags == 0 && t.x == 0 && t.text[0] == '$') (cash.empty() ? cash : next) = t.text;
                }
            // a row newly come to holds still a moment first, as its value is drawn a few frames after its label
            static std::vector<std::string> held;
            static int held_frames = 0;
            std::vector<std::string> now = row;
            now.push_back(about), now.push_back(cash);
            held_frames = now == held ? held_frames + 1 : 0;
            held = now;
            const bool come = g_said.empty() || row[0] != g_said[0];
            if (come && title_now == "CREATE-A-SWING" && held_frames < 8) row.clear();  // the bar grows as its row is chosen
            else if (held_frames < (come && row.size() == 1 ? 10 : come || !about.empty() ? 4 : 0)) row.clear();
        }
        if (!row.empty() && row != g_said) {
            std::string line;
            static std::string cash_said;
            const bool come = g_said.empty() || row[0] != g_said[0];
            if (row.size() == g_said.size() && row.size() > 1 && row[0] == g_said[0]) {
                for (size_t i = 1; i < row.size(); i++)  // the same setting: its new value
                    if (row[i] != g_said[i]) line += (line.empty() ? "" : ", ") + row[i];
            } else {
                for (const std::string& s : row) line += (line.empty() ? "" : ", ") + s;
            }
            if (come && !about.empty()) line += ". " + about;
            if (!cash.empty() && cash != cash_said) line += (std::ispunct(uint8_t(line.back())) && line.back() != '%' ? " cash " : ", cash ") + cash;
            static std::string next_said, hinted;
            if (!next.empty() && next != next_said) line += ", next point " + next, next_said = next;
            if (!cash.empty()) cash_said = cash;
            if (making && g_box.empty() && hinted != title_now) {  // the page's buttons that are not Enter or back, once
                hinted = title_now;
                if (title_now == "GAMEFACE II") line += ". " + KeyFor("X") + ", slider to its lowest or highest. " + KeyFor("WHITE") + ", randomize";
                if (title_now == "CREATE-A-SWING") line += ". " + KeyFor("X") + ", restore default. " + KeyFor("Y") + ", randomize";
            }
            g_said = row;
            g_new_row = keyboard_new ? "Keyboard, " + line : line;
        }
    }

    // a changed screen that holds still with nothing else to say: its new texts, a few at most (a lesson's tip)
    if (!same_screen && !g_changing) {
        g_changing = true;
        g_spoke = false;
        g_before = std::set<uint32_t>(g_last_screen.begin(), g_last_screen.end());
    }
    std::string block;
    if (g_changing && g_still >= kStill) {
        g_changing = false;
        if (!g_spoke && g_new_shop.empty() && g_new_title.empty() && g_new_tab.empty() && g_new_message.empty() && g_new_row.empty()) {
            std::vector<std::string> lines;
            // The tutorial's panel, top left ("LESSON 5", "50% POWER", its tip), comes back after every shot: each of
            // its lines is said once a lesson, and the next lesson's too, which reuses the same text elements.
            // ("50% POWER" after a swing sounded like the power set.)
            static std::string lesson;
            static std::set<std::string> panel_said;
            std::string on_screen;
            for (const Text& t : g_texts)
                if (t.y < 40 && t.x < 80 && t.text.rfind("LESSON ", 0) == 0) on_screen = t.text;
            if (!on_screen.empty() && on_screen != lesson) lesson = on_screen, panel_said.clear();
            const auto fresh = [&](const Text& t) {
                if (!on_screen.empty() && t.x < 80 && t.y < 100) return !panel_said.count(t.text);
                return !g_before.count(t.element);
            };
            for (const Text& t : g_texts)
                if (fresh(t) && t.text != "BALL POSITION" && !t.text.empty() && t.y <= kLegends && !Spread(t) &&
                    std::find(lines.begin(), lines.end(), t.text) == lines.end())
                    lines.push_back(t.text);
            if (lines.size() <= 6)
                for (const std::string& l : lines) {
                    if (!on_screen.empty())
                        for (const Text& t : g_texts)
                            if (t.text == l && t.x < 80 && t.y < 100) panel_said.insert(l);
                    const bool joins = !block.empty() && !std::ispunct(uint8_t(block.back())) && std::islower(uint8_t(l[0]));
                    block += block.empty() ? l : (joins ? " " : ". ") + l;
                }
        }
    }

    // a text box being typed into: its words when they change
    for (const Text& t : g_texts)
        if (t.flags == kField) {
            const std::string was = g_field == " " ? std::string() : g_field;
            if (same_screen && !g_field.empty() && t.text != was) {
                if (t.text.size() == was.size() + 1 && t.text.compare(0, was.size(), was) == 0)  // one typed: say it
                    g_new_row = KeyName(t.text.substr(was.size()));
                else if (was.size() == t.text.size() + 1 && was.compare(0, t.text.size(), t.text) == 0)  // one deleted
                    g_new_row = KeyName(was.substr(t.text.size())) + " deleted" + (t.text.empty() ? ", blank" : "");
                else
                    g_new_row = t.text.empty() ? "blank" : t.text;
            }
            g_field = t.text.empty() ? " " : t.text;
        }

    // spoken once the screen holds still: title, tab, message, row
    // (a page's name, or a box's words, waits a moment for the row that goes with it, which would cut it off)
    static int waited = 0;
    bool wait = false;
    if (!g_new_title.empty() || !g_new_tab.empty() || !g_new_message.empty()) {
        if (g_new_row.empty() && g_new_shop.empty() && (making || g_in_shop || g_box_choices)) wait = ++waited < 40;
    } else waited = 0;
    if ((g_still >= kStill || (!g_changing && g_still > 0)) && !tab_moving && !wait) {
        std::string say;
        auto add = [&](const std::string& s) {
            if (!s.empty()) say += (say.empty() ? "" : std::ispunct(uint8_t(say.back())) ? " " : ". ") + s;
        };
        if (!g_new_title.empty()) add(g_title = g_new_title);
        if (!g_new_tab.empty()) add(g_tab = g_new_tab);
        if (!g_new_message.empty()) {
            g_said_message = g_new_message;
            const std::string head = g_title + ". ";  // "USER CHOICE. ..." on the page USER CHOICE: once
            add(!say.empty() && !g_title.empty() && g_new_message.rfind(head, 0) == 0 ? g_new_message.substr(head.size()) : g_new_message);
        }
        add(g_new_row);
        add(g_new_shop);
        add(block);
        g_new_shop.clear();
        g_new_title.clear();
        g_new_tab.clear();
        g_new_message.clear();
        g_new_row.clear();
        if (const size_t at = say.find("PRESS START"); at != std::string::npos && tw_input_keyboard_last()) say.replace(at, 11, "PRESS ENTER");
        for (const auto& [words, control] : {std::pair{"Black button", "BLACK"}, std::pair{"White button", "WHITE"}})   // the caddy's words for the old controller
            if (const size_t at = say.find(words); at != std::string::npos) say.replace(at, 12, KeyFor(control) + (tw_input_keyboard_last() ? " key" : ""));
        say = access_golf::WithName(say);
        if (say.find_first_not_of(" .,") != std::string::npos) {
            AccessSay(Utf8(say));
            g_spoke = true;
        }
    }

    if (dump && !same_screen) {
        std::string all;
        for (const Text& t : g_texts)
            all += t.text + " (" + std::to_string(int(t.x)) + "," + std::to_string(int(t.y)) + " f" + std::to_string(t.flags) + " c" + std::to_string(t.colour & 0xFFFFFF) + ") | ";
        LOGR("access: screen %s", Utf8(all).c_str());
    }
    if (!same_screen) g_seen.clear();
    for (const Picture& p : g_pictures) g_seen.insert(p.element);
    g_last_screen = screen;
    g_last_pictures.clear();
    for (const Picture& p : g_pictures) g_last_pictures[p.element] = p;
    g_texts.clear();
    g_pictures.clear();
}


bool on() {
    static const bool v = [] { const char *e = std::getenv("TW05_ACCESS"); return !(e && e[0] == '0'); }();
    return v;
}

}  // namespace

extern "C" int tw_access_opening(void) { return g_opening; }  // input_sdl.cpp

// gen_wraps.h renames the lifted functions to sub_<va>_gen; these take their names, so every caller reaches them.
// On entry g_esp points at the return address and the arguments follow it.
extern "C" void sub_00114900_gen(void);
extern "C" void sub_00114900(void) {  // UI Studio: draw a text element (element)
    if (!on()) return sub_00114900_gen();
    const uint32_t element = kernel::R32(g_esp + 4);
    for (const Text& t : g_texts)
        if (t.element == element) {
            Finish();
            break;
        }
    g_texts.push_back({element, {}, 0, 0, kernel::R32(element + 0x10), kernel::R16(element + 0xC)});
    g_current = int(g_texts.size()) - 1;
    sub_00114900_gen();
    g_current = -1;
}

extern "C" void sub_0017E850_gen(void);
extern "C" void sub_0017E850(void) {  // the font: draw a string (x, y, text)
    if (on() && g_current >= 0 && g_current < int(g_texts.size())) {
        Text& t = g_texts[size_t(g_current)];
        if (t.text.empty()) {
            t.text = kernel::ReadCString(kernel::R32(g_esp + 12), 400);
            if (t.flags == kField) g_field_text = kernel::R32(g_esp + 12);
            t.x = F(kState + 48);
            t.y = F(kState + 52);
        }
        t.x = F(kState + 48);  // the chosen item slides; keep where it is now
        t.state = kernel::R32(t.element + 8);
        if (raw) {
            auto& w = g_raw_now[t.element];
            for (int i = 0; i < 32; i++) w[i] = kernel::R32(kState + 4 * i);
            for (int i = 0; i < 32; i++) w[32 + i] = kernel::R32(t.element + 4 * i);
            g_raw_text[t.element] = t.text;
        }
    }
    sub_0017E850_gen();
}

extern "C" void sub_00113430_gen(void);
extern "C" void sub_00113430(void) {  // UI Studio: draw a picture element (esi)
    const uint32_t pic = g_esi;
    if (on()) {
        // corner colours at +0x20, +0x38, +0x50, +0x68; white, and see-through, are not a swatch
        const uint32_t c = kernel::R32(pic + 0x20);
        const bool flat = c == kernel::R32(pic + 0x38) && c == kernel::R32(pic + 0x50) && c == kernel::R32(pic + 0x68);
        const bool swatch = flat && (c >> 24) == 0xFF && (c & 0xFFFFFF) != 0xFFFFFF;
        g_pictures.push_back({g_esi, F(kState + 48), F(kState + 52), F(kState + 76), swatch ? c : 0u});
    }
    sub_00113430_gen();
    if (on() && raw) {  // after the draw: the state it drew with
        auto& w = g_raw_now[pic];
        for (int i = 0; i < 32; i++) w[i] = kernel::R32(kState + 4 * i);
        for (int i = 0; i < 32; i++) w[32 + i] = kernel::R32(pic + 4 * i);
        g_raw_text[pic] = "(picture)";
    }
}

extern "C" void sub_00115230_gen(void);
extern "C" void sub_00115230(void) {  // UI Studio: a text element's handler (element, op, ?, data)
    // op 8 sets a text's style: a screen of rows sets every row's texts to one style, then the chosen row's to another
    if (raw && on()) {
        static std::map<uint32_t, std::string> last;
        char b[160];
        const uint32_t d = kernel::R32(g_esp + 16);
        std::snprintf(b, sizeof b, "%08X op %u a3 %08X data %08X [%08X]", kernel::R32(g_esp + 4), kernel::R32(g_esp + 8), kernel::R32(g_esp + 12), d,
                      (d >= 0x1000 && d < 0x84000000) ? kernel::R32(d) : 0);
        const uint32_t key = kernel::R32(g_esp + 4) * 31 + kernel::R32(g_esp + 8);
        if (last[key] != b) { last[key] = b; if (g_raw_ops.size() < 40) g_raw_ops.push_back(b); }
    }
    if (on() && kernel::R32(g_esp + 8) == 0 && kernel::R32(g_esp + 12) == 4) {  // op 0: its colour; a lit key's text is black
        const uint32_t data = kernel::R32(g_esp + 16);
        if (data >= 0x1000 && data < 0x84000000 && !kernel::R32(data) && !kernel::R32(data + 4) && !kernel::R32(data + 8)) access_typing::OnLit(kernel::R32(g_esp + 4));
    }
    if (on() && kernel::R32(g_esp + 8) == 8) {
        const uint32_t data = kernel::R32(g_esp + 16);
        if (data >= 0x1000 && data < 0x84000000) g_styled.push_back({kernel::R32(g_esp + 4), kernel::R32(data) & 0xFFFF});
    }
    sub_00115230_gen();
}
