// Optional: recovery items stack to 99 instead of 10.
//
// The game works out an item's stack limit in nine places, always the same way: story items 1, recovery
// items 10, everything else 99. In each of them the 10 is a constant in the code ("mov reg, 10"). This
// changes that one byte in all nine places to 99 - the limit the game already uses for materials - and
// puts it back when the option is turned off. All nine are checked first; if any looks different, none
// is touched.

#include "Common.h"

namespace st {
namespace {

struct Site { uintptr_t rva; uint8_t op[2]; uint8_t opLen; };   // followed by the 32-bit constant 10
constexpr Site kSites[] = {
    {0x3B4BDF, {0xB8, 0x00}, 1},   // add item
    {0x3B4F88, {0x41, 0xBC}, 2},   // weapon upgrade: can it be paid
    {0x3B56B9, {0x41, 0xBC}, 2},   // weapon upgrade: pay
    {0x3B5808, {0xB8, 0x00}, 1},   // how many more fit
    {0x3B59E8, {0xB8, 0x00}, 1},   // how many can be removed
    {0x3B5D5D, {0xB9, 0x00}, 1},   // limit for shops and menus
    {0x3B691A, {0xB8, 0x00}, 1},   // set item count
    {0x3B6B9F, {0x41, 0xBC}, 2},   // trims all counts to their limit
    {0x3B6E21, {0xB8, 0x00}, 1},   // remove item
};
constexpr uint8_t NORMAL = 10, BIG = 99;

std::atomic<bool> g_allowed{false};
bool              g_applied = false;

bool Verify(uint8_t want) {
    for (const Site& s : kSites) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(exeBase + s.rva);
        for (int i = 0; i < s.opLen; ++i) if (p[i] != s.op[i]) return false;
        p += s.opLen;
        if (p[0] != want || p[1] || p[2] || p[3]) return false;
    }
    return true;
}

} // namespace

bool BigStacksAvailable() { return g_allowed; }
bool BigStacksOn() { return g_applied; }

// Brings the code in line with the setting. Called at start-up and when the setting changes.
void ApplyStacks() {
    const bool want = cfg.bigRecoveryStacks;
    if (!g_allowed || want == g_applied) return;
    if (!Verify(g_applied ? BIG : NORMAL)) {
        Log(LT_LOG_ERROR, "Stacks: the game's code isn't what was expected - stack limit left alone");
        g_allowed = false;
        return;
    }
    for (const Site& s : kSites) {
        uint8_t* p = reinterpret_cast<uint8_t*>(exeBase + s.rva + s.opLen);
        DWORD old;
        if (!VirtualProtect(p, 1, PAGE_EXECUTE_READWRITE, &old)) {
            Log(LT_LOG_ERROR, "Stacks: could not change exe+0x%llX", static_cast<unsigned long long>(s.rva));
            continue;
        }
        *p = want ? BIG : NORMAL;
        VirtualProtect(p, 1, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, 1);
    }
    g_applied = want;
    Log(LT_LOG_INFO, "Stacks: recovery items stack to %d", want ? BIG : NORMAL);
}

void EnableStacks() {                              // after the exe version check
    g_allowed = Verify(NORMAL);
    if (!g_allowed) Log(LT_LOG_WARNING, "Stacks: stack limit code differs (another mod?) - option disabled");
    ApplyStacks();
}

} // namespace st
