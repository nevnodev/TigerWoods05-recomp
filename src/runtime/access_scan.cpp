// TEMP access_scan.cpp - find the swing's power in guest memory (TW05_SCAN=1). Not for commit.
// Snapshots of guest RAM during a swing; floats that rise steadily through the backswing are logged.
#include <windows.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

extern "C" {
extern ptrdiff_t g_xbox_mem_offset;
}

namespace {
constexpr uint32_t kLo = 0x00180000, kHi = 0x00800000;
std::vector<std::vector<uint8_t>> g_snaps;
std::vector<uint8_t> g_ok;  // a 4 KB page readable in every snapshot

bool Readable(const void* p) {
    MEMORY_BASIC_INFORMATION mi{};
    if (!VirtualQuery(p, &mi, sizeof mi)) return false;
    return mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD));
}
}  // namespace

bool AccessScanOn() {
    static const bool on = [] { const char* v = std::getenv("TW05_SCAN"); return v && *v == '1'; }();
    return on;
}

void AccessScanSnap(int i) {
    if (!AccessScanOn()) return;
    if (i == 0) g_snaps.clear(), g_ok.assign((kHi - kLo) / 4096, 1);
    std::vector<uint8_t> s(kHi - kLo);
    for (uint32_t a = kLo; a < kHi; a += 4096) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(g_xbox_mem_offset) + a);
        const size_t page = (a - kLo) / 4096;
        if (g_ok[page] && Readable(p)) std::memcpy(&s[a - kLo], p, 4096);
        else g_ok[page] = 0;
    }
    g_snaps.push_back(std::move(s));
}

void AccessScanReport(const char* what) {
    if (!AccessScanOn() || g_snaps.size() < 3) return;
    const size_t n = g_snaps.size();
    int found = 0;
    for (uint32_t off = 0; off + 4 <= kHi - kLo && found < 80; off += 4) {
        if (!g_ok[off / 4096]) continue;
        float v[16];
        for (size_t k = 0; k < n && k < 16; k++) std::memcpy(&v[k], &g_snaps[k][off], 4);
        bool rise = true;
        for (size_t k = 0; k + 1 < n - 1; k++)  // through the backswing snapshots (all but the last)
            if (!(v[k + 1] > v[k] + 1e-4f) || !std::isfinite(v[k + 1])) rise = false;
        if (!rise || !std::isfinite(v[0]) || std::fabs(v[0]) > 1000 || std::fabs(v[n - 2]) > 1000) continue;
        if (v[n - 2] - v[0] < 0.05f) continue;
        if (std::fabs(v[n - 1] - v[n - 2]) > 0.25f * std::fabs(v[n - 2] - v[0])) continue;  // kept through the downswing
        char line[300];
        int len = std::snprintf(line, sizeof line, "[SCAN] %s %08X:", what, kLo + off);
        for (size_t k = 0; k < n && k < 16; k++) len += std::snprintf(line + len, sizeof line - len, " %.3f", v[k]);
        std::fprintf(stderr, "%s\n", line);
        found++;
    }
    std::fprintf(stderr, "[SCAN] %s: %d rising floats\n", what, found);
}

// Whole of guest RAM 0x00200000-0x00300000 to scan/N_tag.bin, for matching against a putt's result offline
void AccessScanDump(int n, const char* tag) {
    if (!AccessScanOn()) return;
    CreateDirectoryA("scan", nullptr);
    char name[64];
    std::snprintf(name, sizeof name, "scan\\%03d_%s.bin", n, tag);
    std::FILE* f = std::fopen(name, "wb");
    if (!f) return;
    static std::vector<uint8_t> buf(kHi - kLo);
    for (uint32_t a = kLo; a < kHi; a += 4096) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(g_xbox_mem_offset) + a);
        if (Readable(p)) std::memcpy(&buf[a - kLo], p, 4096);
        else std::memset(&buf[a - kLo], 0xFF, 4096);
    }
    std::fwrite(buf.data(), 1, buf.size(), f);
    std::fclose(f);
    std::fprintf(stderr, "[SCAN] dump %s\n", name);
}
