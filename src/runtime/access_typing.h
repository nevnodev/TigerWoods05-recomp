// access_typing.h - typing on the game's own on-screen keyboard with the PC keyboard (TW05_PC_TYPING, on by default).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace access_typing {

struct Key {
    std::string text;
    float x, y;
    uint32_t element;  // the game's text element
};

// access_menus.cpp, each frame on the game thread: whether a keyboard is up, its keys, the one highlighted, the field and where its text is
void Publish(bool open, const std::vector<Key>& keys, const std::string& highlighted, const std::string& field, uint32_t field_text);
// access_menus.cpp, as the game colours a key's text: the highlight came to it, also between frames
void OnLit(uint32_t element);
// access_menus.cpp: characters are being typed in, so the highlight hopping across the keys is not to be read out
bool Busy();

// the window's thread: whether the keyboard is up (to start and stop the window's text input), typed text, and keys
bool Open();
void OnText(const char* utf8);
bool OnKey(int sdl_key, bool down);  // true: taken (Enter, Backspace, Escape while the keyboard is up)

// controller 1's poll: true while the keyboard is up, the keys' own bindings being held off then
bool Drive();

}  // namespace access_typing
