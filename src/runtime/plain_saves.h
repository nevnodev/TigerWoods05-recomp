// plain_saves.h - the player's saves as ordinary files (plain_saves.cpp).
#pragma once
#include <filesystem>

#if !defined(_WIN32)
#define TW05_PLAIN_SAVES 1

// Before the kernel's paths are set up. local: the saves folder beside the game; ask: a save_folder.txt there may name
// another, and the player may be asked about it. Returns the folder to give the emulated Xbox: a scratch one, filled
// from the plain files and thrown away afterwards.
std::filesystem::path tw_plain_saves_begin(const std::filesystem::path &local, bool ask);

// Before the program ends (also run by exit()).
extern "C" void tw_plain_saves_end(void);
#endif
