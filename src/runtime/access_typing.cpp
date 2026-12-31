// access_typing.cpp - typing on the game's own on-screen keyboard with the PC keyboard (TW05_PC_TYPING, on by default).
//
// The characters go in through the game's keyboard itself, so whatever screen it serves (a user's name now, online's
// names and messages later) gets them by its own rules, and nothing about the text box is assumed. A press reaches a
// menu as an event, one call into UI Studio; a player's is sent once a frame. Here the whole of it, the highlight's
// way to the character's key and A on it, is sent ahead of one frame's menu step, each move checked as it is made, so
// a character is in the box the frame after it is typed. The reader (access_menus.cpp) publishes the keys it sees each
// frame, their texts and places, the one highlighted, and the text box, and tells which key each move lights. Enter
// presses Done, Backspace is Y, the keyboard's own delete, Escape is B. A capital or a symbol not on the keys shown
// presses Shift first (then Caps) and looks again once the keys are redrawn.
//
// While the keyboard is up the PC keys' own bindings are held off (a W does not move the highlight, Backspace does
// not leave the screen); a controller still works as ever.
#include "access_typing.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>

#include <SDL3/SDL_keycode.h>

extern "C" ptrdiff_t g_xbox_mem_offset;
extern "C" void sub_00186C70(void);
#if defined(_MSC_VER)
extern "C" __declspec(thread) uint32_t g_esp, g_ebp, g_seh_ebp;
#else
extern "C" __thread uint32_t g_esp, g_ebp, g_seh_ebp;
#endif

namespace access_typing {
void Step();
namespace {

enum Event : uint32_t { kUp = 2, kDown = 3, kLeft = 4, kRight = 5, kB = 6, kA = 7, kY = 9 };  // the table at 0x29FD60
constexpr uint32_t kMenus = 0x398D14;  // the menus' UI Studio context
constexpr uint32_t kHeld = 0x398D24;   // each pad's buttons at the menus' last step: only what was not down is a press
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

uint32_t g_lit = 0;         // the key last lit
uint32_t g_field_text = 0;  // where the box's text is
int g_shifts = 0;           // Shift / Caps pressed for the character at the front
int g_busy = 0;             // frames the controllers' buttons are held off for
int g_typed = 0;            // the same, after a character: the highlight's hop is not to be read out
int g_rest = 0;             // frames to wait: the keys are being redrawn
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

uint32_t R32(uint32_t va) {
    uint32_t v;
    std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uintptr_t>(g_xbox_mem_offset) + va), 4);
    return v;
}

void Send(Event event) {  // sub_00186C70 (context, pad, event, 1, &amount, 0), as the menus' own input step calls it
    const uint32_t menus = R32(kMenus);
    if (!menus) return;
    const uint32_t esp = g_esp, ebp = g_ebp, seh = g_seh_ebp;
    const auto push = [](uint32_t v) {
        g_esp -= 4;
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(g_xbox_mem_offset) + g_esp), &v, 4);
    };
    push(0x3F800000);  // how far it is pressed: 1.0
    const uint32_t amount = g_esp;
    push(0), push(amount), push(1), push(event), push(0), push(R32(menus));
    push(0x001127E6u);
    sub_00186C70();
    g_esp = esp, g_ebp = ebp, g_seh_ebp = seh;
}

const Key* Lit() {
    for (const Key& k : g_keys)
        if (k.element == g_lit) return &k;
    return nullptr;
}

// the highlight to a key, by the way a player would take it; false if it was not reached
bool Walk(const Key& target) {
    std::map<uint32_t, int> visits;  // keys passed on the way, to tell when it goes round in circles
    Event last = kUp;
    int blind = 0;
    for (int moves = 0; moves < kMovesPerChar; moves++) {
        const Key* here = Lit();
        if (here == &target) return true;
        if (!here) {
            // on a key with no text (the cursor arrows beside Space): go on the same way until one is seen again
            if (blind++ >= 8) return false;
            Send(last);
            continue;
        }
        blind = 0;
        // along the axis with farther to go; where the highlight has been twice already, along the other one (a key
        // between rows, as Back is, is reached from the side)
        const float dy = target.y - here->y, dx = target.x - here->x;
        bool vertical = std::fabs(dy) > 8 && std::fabs(dy) >= std::fabs(dx);
        if (std::fabs(dx) < 8) vertical = true;
        if (std::fabs(dy) <= 8) vertical = false;
        if (++visits[here->element] > 2) vertical = !vertical;
        last = vertical ? (dy < 0 ? kUp : kDown) : (dx < 0 ? kLeft : kRight);
        g_lit = 0;
        Send(last);
    }
    return false;
}

}  // namespace

void Publish(bool open, const std::vector<Key>& keys, const std::string& highlighted, const std::string& field, uint32_t field_text) {
    std::lock_guard lk(g_lock);
    // a frame or two without a highlight seen is not the keyboard going away
    static int gone = 0;
    gone = open ? 0 : gone + 1;
    if (!open && gone < (field.empty() ? 4 : 60)) {  // on a key with no text, as the cursor arrows are: no highlight known meanwhile
        g_highlighted.clear();
        return;
    }
    if (!open && g_open) g_queue.clear();  // what was typed for a keyboard that went away is not for the next screen
    if (open && !g_open) g_busy = 30;  // see Step: the press that opened it is not for its first key, Done
    g_open = open && Enabled();
    g_keys = keys;
    g_highlighted = highlighted;
    g_field = field;
    g_field_text = field_text;
    for (const Key& k : keys)
        if (k.text == highlighted) g_lit = k.element;
}

void OnLit(uint32_t element) { g_lit = element; }

bool Busy() {
    std::lock_guard lk(g_lock);
    return g_open && (!g_queue.empty() || g_typed > 0);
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

bool Drive() {
    std::lock_guard lk(g_lock);
    return g_open;
}

void Step() {
    std::lock_guard lk(g_lock);
    if (g_busy > 0) g_busy--;
    if (g_typed > 0) g_typed--;
    if (!g_open) return;
    // a press left over from opening the keyboard came out as an A on Done, leaving it, or with the first character,
    // putting it in twice: at first, and while characters go in, the controllers' buttons all count as down already
    const auto hold = [] { std::memset(reinterpret_cast<void*>(static_cast<uintptr_t>(g_xbox_mem_offset) + kHeld), 0xFF, 8 * 4); };
    if (g_busy > 0) hold();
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
    if (g_rest > 0) {
        g_rest--;
        return;
    }
    while (!g_queue.empty()) {
        const char c = g_queue.front();
        g_busy = std::max(g_busy, 6), g_typed = 6;
        hold();
        if (c == 27 || c == '\b') {
            g_queue.pop_front();
            Send(c == 27 ? kB : kY);
            if (c == 27) g_rest = 10;
            continue;
        }
        const Key* key = Target(c);
        if (!key) {
            // a capital or a shifted symbol: Shift, then Caps, then give up on it
            const char* toggle = g_shifts == 0 ? "Shift" : g_shifts == 1 ? "Caps" : nullptr;
            const Key* shift = toggle ? Find(toggle) : nullptr;
            if (shift && Walk(*shift)) {
                g_shifts++;
                Send(kA);
                g_rest = 3;  // the keys' texts are read again as they are drawn
                return;
            }
            Log("no key for", c);
            g_queue.pop_front();
            g_shifts = 0;
            continue;
        }
        g_queue.pop_front();
        const bool shifted = g_shifts > 0;
        g_shifts = 0;
        if (!Walk(*key)) {
            Log("could not reach the key for", c);
            continue;
        }
        Send(kA);
        if (g_dump) std::fprintf(stderr, "[ACCESS] typing: '%c' in: %.40s\n", c >= 32 ? c : '?', g_field_text ? reinterpret_cast<const char*>(static_cast<uintptr_t>(g_xbox_mem_offset) + g_field_text) : "");
        if (c == '\n') g_queue.clear(), g_rest = 10;
        if (shifted) {  // Shift lets go after one character: the keys change again
            g_rest = 3;
            return;
        }
    }
}

}  // namespace access_typing

extern "C" void sub_00112E30_gen(void);
extern "C" void sub_00112E30(void) {  // the menus' step
    access_typing::Step();
    sub_00112E30_gen();
}
