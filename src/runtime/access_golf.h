// access_golf.h - golf by ear and from the PC keyboard and mouse (access_golf.cpp).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace access_golf {

struct HudText {
    std::string text;
    float x, y;
};

// The reader, once a frame on a course: the frame's texts. Returns true when they were the shot HUD's, which the
// golf reader speaks itself; the menu reader then leaves the HUD's own texts alone (IsHud).
bool Frame(const std::vector<HudText>& texts);
bool IsHud(const std::string& text, float x, float y);
std::string WithName(const std::string& say);  // "PAR": whose, before it
bool IsResult(const std::string& text, float x, float y);  // left out whether or not the HUD is up

// The shot HUD is up: it is the player's turn to aim and swing.
bool HudUp();

// Controller 1's poll: the PC keys and mouse that play golf, and the mouse in menus, on top of the pad.
void Drive(uint16_t& buttons, uint8_t (&analog)[8], int16_t& lx, int16_t& ly, bool& changed);

// From the window's events.
void OnWheel(float dy);
void OnMouseButton(int button, bool down);
void OnMouseMotion(float dx, float dy);
bool OnKey(int sdl_key, bool down, bool repeat, uint16_t mods);  // true when the key was taken
bool WantsRelativeMouse();

}  // namespace access_golf
