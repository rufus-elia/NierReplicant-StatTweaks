// Shared state between the stat hooks (StatTweaks.cpp) and the in-game menu (Overlay.cpp).
#pragma once
#include <windows.h>
#include <atomic>
#include <string>
#include <cstdint>
#include "LunarTear.h"

namespace st {

// ---- Executable RVAs (verified against the 2021-06-02 Steam exe) --------------------------
constexpr uintptr_t RVA_LOAD_STATS    = 0x407AD0;  // CPlayerParam::LoadStats, vtable slot 0xE0
constexpr uintptr_t RVA_GET_STRENGTH  = 0x407D10;  // ceil(levelTable.strength * (1 + word%/100))
constexpr uintptr_t RVA_SPEED_TIER    = 0x408690;  // (Strength / WeaponWeight) -> tier 0..9
constexpr uintptr_t RVA_PLAYER_PARAM  = 0x122D2C0; // the player's CPlayerParam (single global)
constexpr uintptr_t RVA_SWING_TABLE   = 0x47C2668; // float* -> 10 thresholds (weapon_swing_app.bxon)
constexpr uintptr_t RVA_SAVE_DATA     = 0x4374A20; // PlayerSaveData
constexpr uintptr_t RVA_GET_LEVEL     = 0x3BBEF0;  // int (PlayerSaveData*, charIndex) -> level index 0..98
constexpr uintptr_t RVA_KEYBOARD_HOOK = 0x7C4B00;  // game's WH_KEYBOARD procedure (key state bitmask)

struct Config {
    std::atomic<double> maxHp{1.0}, maxMp{1.0}, attack{1.0}, magic{1.0}, defense{1.0}, magicDefense{1.0};
    std::atomic<double> strength{1.0};
    std::atomic<long>   minSpeedTier{-1};   // -1 = off, 0..9
    std::atomic<bool>   debug{false};
    std::atomic<int>    toggleKey{VK_F8}, reloadKey{VK_F9};
    std::atomic<int>    menuKey{VK_INSERT};
    std::atomic<bool>   gamepadMenuCombo{true};   // L3 + R3 opens/closes the menu
    std::atomic<bool>   parryEnabled{true};
    std::atomic<int>    parryExtendMs{0};         // extra time added after the game's own window
    std::atomic<bool>   parryRequireGuard{true};  // end the extra time early when the player moves on
    std::atomic<bool>   fishOnePull{false};       // fishing: first good pull drains the fish's stamina
    std::atomic<bool>   gardenNeverWither{false}; // ripe crops / seeding flowers never wither
    std::atomic<bool>   gardenMaxYield{false};    // harvests give the most the game's formula allows
    std::atomic<bool>   bigRecoveryStacks{false}; // recovery items stack to 99 instead of 10
    std::atomic<int>    gardenCrossMult{1};       // crossbreed chance multiplier (1 = normal, 100 = always)
};

// Last values seen by the hooks, for display in the menu.
struct Snapshot {
    std::atomic<int>   level{-1};
    std::atomic<int>   baseHp{0}, hp{0}, baseAtk{0}, atk{0}, baseMag{0}, mag{0};
    std::atomic<int>   baseDef{0}, def{0}, baseMdef{0}, mdef{0};
    std::atomic<float> baseMp{0}, mp{0};
    std::atomic<int>   baseStrength{0}, strength{0};
    std::atomic<float> ratio{0};
    std::atomic<int>   tier{-1}, usedTier{-1};
    std::atomic<bool>  haveSwing{false};
    // parry
    std::atomic<int>   parryOpens{0};             // times the game opened its window
    std::atomic<float> parryVanillaMs{-1};        // length of the game's last window
    std::atomic<bool>  parryExtActive{false};     // extra time currently running
    std::atomic<int>   parries{0}, parriesFromExtension{0};
};

extern Config              cfg;
extern Snapshot            snap;
extern std::atomic<bool>   strengthBoostOn;
extern const LunarTearAPI* api;
extern LT_PluginHandle     handle;
extern uintptr_t           exeBase;
extern uintptr_t           exeEnd;

void Log(LT_LogLevel lvl, const char* fmt, ...);
void LoadConfig();
bool SaveConfig();
void ResetMultipliers();
void QueueApplyStatsNow();         // recalculates stats on the game thread
void PumpApplyStats();             // call every frame; re-queues until the game has applied it
bool ApplyStatsPending();
const float* SwingThresholds();    // nullptr until the game has loaded them

bool InstallHook(uintptr_t target, void* detour, void** original, const char* name);
bool InstallParryHooks();          // Parry.cpp
void ParryNotifySwing();           // ends the extra parry time early when the player attacks

// Fishing (Fishing.cpp)
void EnableFishing();              // after the exe version check
void ApplyFishing();               // keeps the game's one-pull switch in sync with the config

// Inventory editor (Inventory.cpp)
void PumpInventory();              // every frame: hands queued edits to the game thread
void DrawInventory();              // menu section
bool RefreshCatalogue();           // (re)reads the names if needed; true if they changed
std::string CatalogueText();       // all names, for the font
bool GameInPlay();                 // a save is loaded, a player exists, not loading
std::string GameItemName(int id);  // item name in the game's language

// Stack limit for recovery items (Stacks.cpp)
void EnableStacks();
void ApplyStacks();
bool BigStacksAvailable();
bool BigStacksOn();

// Menu fonts (MenuFont.cpp)
int  GameLanguage();               // 1 ja, 2 en, 3 fr, 4 de, 5 it, 6 es, 7 zh-CN, 8 zh-TW, 9 ko
void InitMenuFont(float scale);
void EnsureMenuGlyphs(const std::string& text);
std::wstring MenuFontSetting();    // [Menu] font as a full path, empty if not set

// Playtime editor (Playtime.cpp)
void PumpPlaytime();
void DrawPlaytime();

// Garden (Garden.cpp)
bool InstallGardenHooks();
void PumpGarden();
void DrawGarden();

// Overlay
void StartOverlay();
extern std::atomic<bool> menuOpen;

inline bool FromGame(void* returnAddress) {
    auto a = reinterpret_cast<uintptr_t>(returnAddress);
    return a >= exeBase && a < exeEnd;
}

} // namespace st
