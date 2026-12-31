// access_typing.h - typing on the game's own on-screen keyboard with the PC keyboard (TW05_PC_TYPING, on by default).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace access_typing {

struct Key {
    std::string text;
    float x, y;
};

// access_menus.cpp, each frame on the game thread: whether a keyboard is up, its keys, the one highlighted, the field
void Publish(bool open, const std::vector<Key>& keys, const std::string& highlighted, const std::string& field);
// access_menus.cpp: characters are being typed in, so the highlight hopping across the keys is not to be read out
bool Busy();

// the window's thread: whether the keyboard is up (to start and stop the window's text input), typed text, and keys
bool Open();
void OnText(const char* utf8);
bool OnKey(int sdl_key, bool down);  // true: taken (Enter, Backspace, Escape while the keyboard is up)

// controller 1's poll: the presses that walk the highlight to each typed character's key and press it. True while the
// keyboard is up: the keys' own bindings are held off meanwhile
bool Drive(uint16_t& buttons, uint8_t (&analog)[8]);

}  // namespace access_typing
