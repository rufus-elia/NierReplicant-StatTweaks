// Fishing: "one good pull lands it".
//
// The game has a developer debug switch for this, left in the retail exe but never turned on:
// byte exe+0x4345AE3, read only by exe+0x3A7530, which is called only from the fight tick
// (exe+0x3A2575 for a "just" pull, exe+0x3A25FC for a "near" pull). When it is set, a pull in an
// accepted direction sets the fish's stamina to 0 instead of subtracting damage; the game then
// reels the fish in and gives it to you the normal way (fish life 0 + line left -> caught).
// Nothing in the exe writes this byte and no table points to it. Hooking, bait, which fish bites,
// rewards and fishing level are all untouched.

#include "Common.h"

namespace st {
namespace {
constexpr uintptr_t RVA_FISH_ONE_PULL = 0x4345AE3;
int g_lastWanted = -1;
std::atomic<bool> g_allowed{false};   // set only after the exe version check passed
}

void EnableFishing() { g_allowed = true; ApplyFishing(); }

// Called at start-up and every frame (cheap: one byte compare).
void ApplyFishing() {
    if (!g_allowed || !exeBase) return;
    volatile uint8_t* flag = reinterpret_cast<volatile uint8_t*>(exeBase + RVA_FISH_ONE_PULL);
    const uint8_t want = cfg.fishOnePull ? 1 : 0;
    if (*flag == want) { g_lastWanted = want; return; }
    *flag = want;
    if (g_lastWanted == want)
        Log(LT_LOG_WARNING, "Fishing: the game reset the one-pull switch - set it again");
    else
        Log(LT_LOG_INFO, "Fishing: one good pull lands the fish: %s", want ? "on" : "off");
    g_lastWanted = want;
}

} // namespace st
