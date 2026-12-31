// access_speech.cpp - speech for screen reader users.
//
// Windows: NVDA, through its controller client (nvdaControllerClient64.dll, from NVDA's controller client
// package) beside the exe, while NVDA runs. With no screen reader nothing is spoken: there is no system voice, so a
// player who does not use one hears nothing new. macOS: VoiceOver (access_speech_mac.mm).
// Other platforms only log for now.
// Every text is also logged, so a run can be checked without a reader.
#include "access_speech.h"

#include <cstdio>
#include <cstdlib>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <condition_variable>
#include <filesystem>
#include <atomic>
#include <mutex>
#include <thread>

namespace {

// NVDA's controller client: testIfRunning is 0 while NVDA runs
struct Nvda {
    unsigned long(__stdcall *test)() = nullptr;
    unsigned long(__stdcall *speak)(const wchar_t *) = nullptr;
    unsigned long(__stdcall *cancel)() = nullptr;
};
const Nvda &Client() {
    static const Nvda nvda = [] {
        Nvda c;
        wchar_t path[MAX_PATH];
        const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (!n || n >= MAX_PATH) return c;
        for (const wchar_t *name : {L"nvdaControllerClient64.dll", L"nvdaControllerClient.dll"}) {
            HMODULE m = LoadLibraryW((std::filesystem::path(path).parent_path() / name).c_str());
            if (!m) continue;
            c.test = reinterpret_cast<decltype(c.test)>(GetProcAddress(m, "nvdaController_testIfRunning"));
            c.speak = reinterpret_cast<decltype(c.speak)>(GetProcAddress(m, "nvdaController_speakText"));
            c.cancel = reinterpret_cast<decltype(c.cancel)>(GetProcAddress(m, "nvdaController_cancelSpeech"));
            if (c.test && c.speak && c.cancel) break;
            c = Nvda{};
        }
        std::fprintf(stderr, "[ACCESS] speech: NVDA controller %s\n",
                     c.speak ? "found" : "not beside the exe, nothing will be spoken");
        return c;
    }();
    return nvda;
}

// NVDA is asked on a thread of its own (its calls go to another process): the newest text wins.
std::mutex g_lock;
std::condition_variable g_wake;
std::wstring g_pending;
bool g_has = false;

void Worker() {
    for (;;) {
        std::wstring say;
        {
            std::unique_lock<std::mutex> lock(g_lock);
            g_wake.wait(lock, [] { return g_has; });
            say = std::move(g_pending);
            g_has = false;
        }
        const Nvda &c = Client();
        if (c.test && c.test() == 0) {
            c.cancel();
            c.speak(say.c_str());
        }
    }
}

void Speak(const std::string &text) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (n <= 0) return;
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, w.data(), n);
    static std::once_flag started;
    std::call_once(started, [] { std::thread(Worker).detach(); });
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_pending = std::move(w);
        g_has = true;
    }
    g_wake.notify_one();
}

}  // namespace

bool AccessReaderRunning() {
    static std::atomic<int64_t> asked{0};
    static std::atomic<bool> running{false};
    const int64_t now = static_cast<int64_t>(GetTickCount64());
    if (now - asked.load() >= 2000) {
        asked = now;
        const Nvda &c = Client();
        running = c.test && c.test() == 0;
    }
    return running;
}
#elif defined(__APPLE__)
void AccessSpeakMac(const std::string &text);   // access_speech_mac.mm
namespace {
void Speak(const std::string &text) { AccessSpeakMac(text); }
}  // namespace
#else
namespace {
void Speak(const std::string &) {}
}  // namespace

bool AccessReaderRunning() { return false; }
#endif

void AccessSay(const std::string &text) {
    if (text.empty()) return;
    std::fprintf(stderr, "[ACCESS] say: %s\n", text.c_str());
    // TW05_ACCESS_MUTE=1: a test aid, the log only
    static const bool mute = [] { const char *v = std::getenv("TW05_ACCESS_MUTE"); return v && *v == '1'; }();
    if (!mute) Speak(text);
}
