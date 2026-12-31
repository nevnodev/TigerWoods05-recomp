// access_typing.cpp - typing on the game's own on-screen keyboard with the PC keyboard (TW05_PC_TYPING, on by default).
//
// The characters go in through the game's keyboard itself, as a player with a pad would put them in: the highlight
// is walked to the character's key with the D-pad and A pressed on it. So whatever screen the keyboard serves (a
// user's name now, online's names and messages later) gets them by its own rules, and nothing about the text box is
// assumed. The reader (access_menus.cpp) publishes the keys it sees each frame: their texts and places, the one
// highlighted, and the text box. Enter presses Done, Backspace the Back key, Escape is B. A capital or a symbol not
// on the keys shown presses Shift first (then Caps) and looks again.
//
// While the keyboard is up the PC keys' own bindings are held off (a W does not move the highlight, Backspace does
// not leave the screen); a controller still works as ever.
#include "access_typing.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>

#include <SDL3/SDL_keycode.h>

namespace access_typing {
namespace {

using Clock = std::chrono::steady_clock;

constexpr uint16_t kDpadUp = 0x0001, kDpadDown = 0x0002, kDpadLeft = 0x0004, kDpadRight = 0x0008;
enum { kA, kB, kX, kY };
constexpr auto kPress = std::chrono::milliseconds(50);    // a press held this long: the game sees it once
constexpr auto kRelease = std::chrono::milliseconds(50);  // and let go this long before the next
constexpr auto kSettle = std::chrono::milliseconds(450);  // the most to wait for the highlight or text to change
constexpr int kMovesPerChar = 60;

bool Enabled() {
    static const bool on = [] {
        const char* v = std::getenv("TW05_PC_TYPING");
        return !v || !*v || *v != '0';
    }();
    return on;
}

std::mutex g_lock;
bool g_open = false;
std::vector<Key> g_keys;
std::string g_highlighted, g_field;
std::deque<char> g_queue;

// the game thread's driving
enum class Phase { Idle, Pressing, Releasing, Settling };
Phase g_phase = Phase::Idle;
Clock::time_point g_until{};
uint16_t g_buttons = 0;  // what is held during Pressing
int g_analog = -1;
std::string g_was_highlighted, g_was_field;
int g_moves = 0;
int g_shifts = 0;  // Shift / Caps pressed for the character at the front
uint16_t g_last_dir = 0;  // the way the highlight last went, to carry on past keys with no text (the cursor arrows)
int g_blind = 0;
std::map<std::string, int> g_visits;  // keys the highlight passed on the way, to tell when it goes round in circles
const bool g_dump = [] { const char* v = std::getenv("TW05_ACCESS_DUMP"); return v && *v && *v != '0'; }();

void Log(const char* what, char c) { std::fprintf(stderr, "[ACCESS] typing: %s '%c'\n", what, c >= 32 ? c : '?'); }

const Key* Find(const std::string& text) {
    for (const Key& k : g_keys)
        if (k.text == text) return &k;
    return nullptr;
}

// the key a character goes in by, or null
const Key* Target(char c) {
    if (c == '\n') return Find("Done");
    if (c == '\b') return Find("Back");
    if (c == ' ') {
        if (const Key* k = Find(" ")) return k;
        return Find("Space");
    }
    return Find(std::string(1, c));
}

void Start(uint16_t buttons, int analog) {
    g_buttons = buttons;
    g_analog = analog;
    g_phase = Phase::Pressing;
    g_until = Clock::now() + kPress;
}

}  // namespace

void Publish(bool open, const std::vector<Key>& keys, const std::string& highlighted, const std::string& field) {
    std::lock_guard lk(g_lock);
    // a frame or two without a highlight seen is not the keyboard going away
    static int gone = 0;
    gone = open ? 0 : gone + 1;
    if (!open && gone < 60) {  // on a key with no text, as the cursor arrows are: no highlight known meanwhile
        g_highlighted.clear();
        return;
    }
    if (!open && g_open) g_queue.clear();  // what was typed for a keyboard that went away is not for the next screen
    g_open = open && Enabled();
    g_keys = keys;
    g_highlighted = highlighted;
    g_field = field;
}

bool Busy() {
    std::lock_guard lk(g_lock);
    return g_open && (!g_queue.empty() || g_phase != Phase::Idle);
}

bool Open() {
    std::lock_guard lk(g_lock);
    return g_open;
}

void OnText(const char* utf8) {
    std::lock_guard lk(g_lock);
    if (!g_open) return;
    // the keyboard's keys are ASCII; other characters have no key to press
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(utf8); *p; ++p)
        if (*p >= 32 && *p < 127) g_queue.push_back(char(*p));
}

bool OnKey(int sdl_key, bool down) {
    std::lock_guard lk(g_lock);
    if (!g_open) return false;
    char c = 0;
    if (sdl_key == SDLK_RETURN || sdl_key == SDLK_KP_ENTER) c = '\n';
    else if (sdl_key == SDLK_BACKSPACE) c = '\b';
    else if (sdl_key == SDLK_ESCAPE) c = 27;
    else return false;
    if (down) g_queue.push_back(c);
    return true;
}

bool Drive(uint16_t& buttons, uint8_t (&analog)[8]) {
    std::lock_guard lk(g_lock);
    if (!g_open) {
        g_phase = Phase::Idle;
        return false;
    }
    // TW05_TYPE_FILE=<file>: a test aid, as TW05_INPUT_HOLD is. Its text is typed, then the file is removed;
    // \n is Enter, \b Backspace, \e Escape
    static const char* type_file = std::getenv("TW05_TYPE_FILE");
    if (type_file && *type_file) {
        if (std::FILE* f = std::fopen(type_file, "rb")) {
            char buf[256];
            const size_t n = std::fread(buf, 1, sizeof buf, f);
            std::fclose(f);
            std::remove(type_file);
            for (size_t i = 0; i < n; i++) {
                char c = buf[i];
                if (c == '\\' && i + 1 < n) {
                    const char e = buf[++i];
                    c = e == 'n' ? '\n' : e == 'b' ? '\b' : e == 'e' ? char(27) : e;
                } else if (c == '\r' || c == '\n') continue;
                g_queue.push_back(c);
            }
        }
    }
    const auto now = Clock::now();
    switch (g_phase) {
    case Phase::Pressing:
        if (now < g_until) {
            buttons |= g_buttons;
            if (g_analog >= 0) analog[g_analog] = 255;
            return true;
        }
        g_phase = Phase::Releasing;
        g_until = now + kRelease;
        return true;
    case Phase::Releasing:
        if (now < g_until) return true;
        g_phase = Phase::Settling;
        g_until = now + kSettle;
        return true;
    case Phase::Settling:
        // the press shows: the highlight moved, or the text changed (or the time ran out: the key did nothing)
        if (now < g_until && g_highlighted == g_was_highlighted && g_field == g_was_field) return true;
        g_phase = Phase::Idle;
        [[fallthrough]];
    case Phase::Idle:
        break;
    }
    if (g_queue.empty()) return true;

    const char c = g_queue.front();
    g_was_highlighted = g_highlighted;
    g_was_field = g_field;
    if (c == 27 || c == '\b') {  // Escape is B; Backspace is the keyboard's own Y
        g_queue.pop_front();
        Start(0, c == 27 ? kB : kY);
        return true;
    }
    const Key* target = Target(c);
    if (!target) {
        // a capital or a shifted symbol: Shift, then Caps, then give up on it
        const char* toggle = g_shifts == 0 ? "Shift" : g_shifts == 1 ? "Caps" : nullptr;
        target = toggle ? Find(toggle) : nullptr;
        if (!target || g_shifts >= 3) {
            Log("no key for", c);
            g_queue.pop_front();
            g_shifts = g_moves = 0, g_visits.clear();
            return true;
        }
        if (g_highlighted == target->text) g_shifts++;
    }
    const Key* here = Find(g_highlighted);
    if (!here) {
        // on a key with no text (the cursor arrows beside Space): go on the same way, or up, until one is seen again
        if (g_blind++ < 8) Start(g_last_dir ? g_last_dir : kDpadUp, -1);
        else g_blind = 0, g_last_dir = 0;
        return true;
    }
    g_blind = 0;
    if (here == target || here->text == target->text) {
        if (Target(c) == target) g_queue.pop_front(), g_shifts = 0, g_moves = 0, g_visits.clear();  // else Shift or Caps: look again after
        Start(0, kA);
        return true;
    }
    if (++g_moves > kMovesPerChar) {
        Log("could not reach the key for", c);
        g_queue.pop_front();
        g_shifts = g_moves = 0, g_visits.clear();
        return true;
    }
    // along the axis with farther to go; where the highlight has been twice already, along the other one (a key
    // between rows, as Back is, is reached from the side)
    const float dy = target->y - here->y, dx = target->x - here->x;
    bool vertical = std::fabs(dy) > 8 && std::fabs(dy) >= std::fabs(dx);
    if (std::fabs(dx) < 8) vertical = true;
    if (std::fabs(dy) <= 8) vertical = false;
    if (++g_visits[here->text] > 2) vertical = !vertical;
    if (g_dump) std::fprintf(stderr, "[ACCESS] typing: '%c' to %s from %s (%.0f,%.0f) %s\n", c >= 32 ? c : '?', target->text.c_str(),
                             here->text.c_str(), dx, dy, vertical ? "vertical" : "across");
    g_last_dir = vertical ? (dy < 0 ? kDpadUp : kDpadDown) : (dx < 0 ? kDpadLeft : kDpadRight);
    Start(g_last_dir, -1);
    return true;
}

}  // namespace access_typing
