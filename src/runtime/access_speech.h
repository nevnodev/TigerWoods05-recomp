// access_speech.h - text for a screen reader (access_speech.cpp).
#pragma once
#include <string>

// Says UTF-8 text at once, cutting off what was being said, and logs it ("[ACCESS] say: ...").
void AccessSay(const std::string &text);

// Whether a screen reader is running now (Windows: NVDA, asked at most every two seconds).
bool AccessReaderRunning();
