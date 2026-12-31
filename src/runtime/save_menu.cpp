// The save menu, without the Xbox: its messages worded for a computer, and the
// question which storage device to use answered, as there is only the one.

#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(_WIN32)
extern "C" __declspec(thread) uint32_t g_eax, g_esp;
#else
extern "C" __thread uint32_t g_eax, g_esp;
#endif
extern "C" {
extern ptrdiff_t g_xbox_mem_offset;
void sub_00097E40_gen(void);
void sub_00119990_gen(void);
void sub_00116D40(void);
}

namespace {

uint8_t *mem(uint32_t va) { return reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(g_xbox_mem_offset) + va); }
uint32_t r32(uint32_t va) { uint32_t v; std::memcpy(&v, mem(va), 4); return v; }
void w32(uint32_t va, uint32_t v) { std::memcpy(mem(va), &v, 4); }

// The game's text -> ours. Ours is written over it, so it is never longer; it takes the same arguments in the same
// order, or only the first of them.
constexpr struct { const char *theirs, *ours; } kWords[] = {
    {"Please don't turn off your Xbox console.",
     "Please don't quit the game."},
    {"Please do not remove memory units or disconnect any controllers.",
     "Please don't quit the game."},
    {"Hard Disk",
     "your disk"},
    {"Please select Xbox storage location.\nXbox %s\n%s blocks available\n%d blocks required",
     "Save to your save folder?"},
    {"Please select Xbox storage location.\n Xbox %s\nWARNING: Loading a user profile will lose any unsaved game progress. Select a user profile to load or CANCEL to go back.",
     "Loading a user profile will lose any unsaved game progress. Select a user profile to load or CANCEL to go back."},
    {"Please select Xbox storage location.\n Xbox %s",
     "Choose from your saves."},
    {"Xbox %s already has the maximum amount of users. Would you like to overwrite an existing user?",
     "You have the maximum number of users. Would you like to overwrite an existing user?"},
    {"User: %s %s %s. Would you like to overwrite this user?",
     "User: %s already exists. Overwrite this user?"},
    {"No valid users detected on Xbox %s.",
     "No saved users found."},
    {"No replays detected on Xbox %s.",
     "No saved replays found."},
    {"WARNING: Xbox %s has been removed. Load cannot be performed.",
     "There is nothing saved to load yet."},
    {"WARNING: Xbox %s has been removed. %s",
     "WARNING: problem with %s. %s"},
    {"Xbox %s is not usable",
     "Can't use %s"},
    {"There is not enough space on the Xbox %s. In order to save %s, %d blocks are required.",
     "There is not enough space on %s to save %s."},
    {"Your Xbox doesn't have enough free blocks to save %s. You need to free %s more blocks. Warning: Freeing blocks will cause you to lose unsaved changes.",
     "There is not enough free space on your disk to save %s."},
    {"The Xbox %s was removed during use. %s failed.",
     "There was a problem with %s. %s failed."},
    {"The %s %s save on Xbox %s is damaged. The save needs to be deleted.",
     "The %s %s save is damaged. The save needs to be deleted."},
    {"The %s save on Xbox %s is damaged. The save needs to be deleted.",
     "The %s save is damaged. The save needs to be deleted."},
    {"Are you sure you want to delete the %s save from Xbox %s?",
     "Are you sure you want to delete the %s save?"},
    {"Deleting save from Xbox %s. %s",
     "Deleting save from %s. %s"}};

// The save menu's data: what it is doing at +4, its step at +0xC, whether its message is to be shown at +0x480.
constexpr uint32_t kMenu = 0x399B78;
constexpr uint32_t kChoosingDevice = 3;

bool g_answer = false;  // at the next step

}  // namespace

extern "C" void(sub_00097E40)(void) {  // a text by number
    sub_00097E40_gen();
    const uint32_t at = g_eax;
    if (at < 0x10000) return;
    char *s = reinterpret_cast<char *>(mem(at));
    if (!std::strchr("PHXUNWTYAD", *s)) return;
    for (const auto &w : kWords)
        if (std::strcmp(s, w.theirs) == 0) {
            std::strcpy(s, w.ours);
            return;
        }
}

extern "C" void(sub_00119990)(void) {  // ask where to save or load
    const uint32_t before = r32(r32(kMenu) + 0xC);
    sub_00119990_gen();
    const uint32_t menu = r32(kMenu), doing = r32(menu + 4);
    // Saving a user, settings or a replay: as if Save had been pressed. Not when it comes back here from "Overwrite
    // this user? No": the question has Don't Save and Cancel then.
    if (before == 0 && r32(menu + 0xC) == kChoosingDevice && (doing == 0 || doing == 2 || doing == 16)) {
        *mem(menu + 0x480) = 0;
        g_answer = true;
    }
}

void tw_save_menu_step() {  // once a frame, before the menus' own step
    if (!g_answer) return;
    g_answer = false;
    const uint32_t menu = r32(kMenu);
    if (!menu || r32(menu + 0xC) != kChoosingDevice) return;
    // What a press on the message's first button does: sub_00116D40(0).
    const uint32_t esp = g_esp;
    w32(g_esp -= 4, 0);
    w32(g_esp -= 4, 0);   // the return address
    sub_00116D40();
    g_esp = esp;
}
