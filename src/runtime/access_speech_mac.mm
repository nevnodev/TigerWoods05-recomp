// access_speech_mac.mm - macOS: VoiceOver's announcements, in the player's own voice, rate and verbosity. While
// VoiceOver is off nothing is spoken: there is no system voice, as on Windows without NVDA.
#import <AppKit/AppKit.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>

#include "access_speech.h"

// from any thread; the game's asks every frame, so the answer is kept for two seconds
bool AccessReaderRunning() {
    static std::atomic<int64_t> asked{INT64_MIN / 2};
    static std::atomic<bool> running{false};
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now - asked.load() >= 2000) {
        asked = now;
        @autoreleasepool {
            running = [[NSWorkspace sharedWorkspace] isVoiceOverEnabled];
        }
    }
    return running;
}

void AccessSpeakMac(const std::string &text) {
    @autoreleasepool {
        NSString *say = [NSString stringWithUTF8String:text.c_str()];
        if (!say) say = [NSString stringWithCString:text.c_str() encoding:NSISOLatin1StringEncoding];  // the game's own text
        if (!say) return;
        // AppKit wants the main thread: the window's own (tw_gfx_main_thread). High priority: the newest text cuts
        // off the one before, as NVDA's cancel does.
        dispatch_async(dispatch_get_main_queue(), ^{
          if (![[NSWorkspace sharedWorkspace] isVoiceOverEnabled]) return;
          id target = NSApp.mainWindow ? (id)NSApp.mainWindow : (id)NSApp;
          if (!target) return;
          NSAccessibilityPostNotificationWithUserInfo(
              target, NSAccessibilityAnnouncementRequestedNotification,
              @{NSAccessibilityAnnouncementKey : say, NSAccessibilityPriorityKey : @(NSAccessibilityPriorityHigh)});
        });
    }
}
