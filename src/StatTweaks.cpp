// StatTweaks - Lunar Tear plugin for NieR Replicant ver.1.22474487139 (Steam, exe built 2021-06-02)
//
//   * Multiplies the player's base stats (max HP, max MP, attack, magic, defense, magic defense)
//     right after the game recalculates them (level-up / loading screen / "Apply now" in the menu).
//   * Multiplies Physical Strength, which the game divides by weapon weight to pick an
//     attack-speed tier (0..9). Strength is re-read on every swing, so changes apply instantly.
//   * In-game menu (Insert or L3+R3) - see Overlay.cpp.
//   * Hotkeys: F8 toggles the Strength boost, F9 reloads config.ini.
//
// Every address was checked against the game executable by disassembly (see README.md).
// License: GPL-2.0 (required because this plugin uses the Lunar Tear plugin API).

#include "Common.h"
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstdarg>
#include <cwchar>

namespace st {

Config              cfg;
Snapshot            snap;
std::atomic<bool>   strengthBoostOn{true};
const LunarTearAPI* api = nullptr;
LT_PluginHandle     handle = nullptr;
uintptr_t           exeBase = 0;
uintptr_t           exeEnd = 0;

namespace {

// ---- CPlayerParam field offsets ---------------------------------------------------------
constexpr size_t OFF_CHAR    = 0x10; // int, 0 = player
constexpr size_t OFF_MAX_HP  = 0x18; // int
constexpr size_t OFF_MAX_MP  = 0x1C; // float
constexpr size_t OFF_ATTACK  = 0x3C; // int   (status screen "attack")
constexpr size_t OFF_MAGIC   = 0x40; // int   (status screen "magic attack")
constexpr size_t OFF_DEFENSE = 0x4C; // int   (Physical Defense word, effect id 7, scales this)
constexpr size_t OFF_MDEF    = 0x50; // int   (Magic Defense word, effect id 8, scales this)

// ---- CPlayerParam vtable slots (byte offsets) ---------------------------------------------
constexpr size_t VT_GET_HP     = 0x60;  // int  ()
constexpr size_t VT_GET_MAX_HP = 0x78;  // int  ()
constexpr size_t VT_SET_HP     = 0x90;  // void (int)   clamps to [0, maxHP], writes save data
constexpr size_t VT_LOAD_STATS = 0xE0;  // void (int level, bool setExp, bool refill)
constexpr size_t VT_GET_MP     = 0xE8;  // float()
constexpr size_t VT_SET_MP     = 0xF8;  // void (float) clamps to [0, maxMP], writes save data
constexpr size_t VT_GET_MAX_MP = 0x100; // float()

using LoadStatsFn   = void(*)(void* self, int level, uint8_t setExp, uint8_t refill);
using GetStrengthFn = int(*)(void* self);
using SpeedTierFn   = uint8_t(*)(const float* ratio);
using GetLevelFn    = int(*)(void* saveData, int charIndex);

LoadStatsFn   g_origLoadStats   = nullptr;
GetStrengthFn g_origGetStrength = nullptr;
SpeedTierFn   g_origSpeedTier   = nullptr;

wchar_t g_configPath[MAX_PATH] = {};

template <typename T> T& Field(void* obj, size_t off) {
    return *reinterpret_cast<T*>(static_cast<uint8_t*>(obj) + off);
}

template <typename Fn> Fn VFunc(void* obj, size_t slot) {
    void** vtable = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<Fn>(vtable[slot / sizeof(void*)]);
}

double Clamp(double v, double lo, double hi) { return v < lo ? lo : (v > hi ? hi : v); }

int ScaleInt(int v, double mul) {
    if (v <= 0 || mul == 1.0) return v;   // leave zero stats (e.g. magic defense at Lv1) untouched
    double r = std::floor(static_cast<double>(v) * mul + 0.5);
    return static_cast<int>(Clamp(r, 1.0, 9999999.0));
}

void* PlayerParam() { return reinterpret_cast<void*>(exeBase + RVA_PLAYER_PARAM); }
bool IsPlayer(void* param) { return param == PlayerParam(); }

// ---- config file ----------------------------------------------------------------------------
double IniReal(const wchar_t* sec, const wchar_t* key, double def) {
    wchar_t buf[64];
    if (!GetPrivateProfileStringW(sec, key, L"", buf, 64, g_configPath) || !buf[0]) return def;
    wchar_t* end = nullptr;
    double v = wcstod(buf, &end);
    return end == buf ? def : v;
}

long IniInt(const wchar_t* sec, const wchar_t* key, long def) {
    wchar_t buf[64];
    if (!GetPrivateProfileStringW(sec, key, L"", buf, 64, g_configPath) || !buf[0]) return def;
    wchar_t* end = nullptr;
    long v = wcstol(buf, &end, 0);   // accepts 119 or 0x77
    return end == buf ? def : v;
}

bool IniBool(const wchar_t* sec, const wchar_t* key, bool def) {
    wchar_t buf[16];
    if (!GetPrivateProfileStringW(sec, key, L"", buf, 16, g_configPath) || !buf[0]) return def;
    wchar_t c = buf[0] | 0x20;
    return c == L't' || c == L'1' || c == L'y' || (c == L'o' && (buf[1] | 0x20) == L'n');
}

bool WriteReal(const wchar_t* sec, const wchar_t* key, double v) {
    wchar_t buf[32];
    swprintf(buf, 32, L"%.2f", v);
    return WritePrivateProfileStringW(sec, key, buf, g_configPath) != 0;
}

bool WriteInt(const wchar_t* sec, const wchar_t* key, long v) {
    wchar_t buf[32];
    swprintf(buf, 32, L"%ld", v);
    return WritePrivateProfileStringW(sec, key, buf, g_configPath) != 0;
}

// config.ini lives next to this DLL, whatever the mod folder is called.
bool FindConfigPath() {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&FindConfigPath), &self)) return false;
    DWORD n = GetModuleFileNameW(self, g_configPath, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;
    wchar_t* slash = nullptr;
    for (wchar_t* p = g_configPath; *p; ++p) if (*p == L'\\' || *p == L'/') slash = p;
    if (!slash) return false;
    slash[1] = 0;
    return wcscat_s(g_configPath, MAX_PATH, L"config.ini") == 0;
}

void LogConfig(const char* what) {
    Log(LT_LOG_INFO,
        "StatTweaks %s: HP x%.2f MP x%.2f ATK x%.2f MAG x%.2f DEF x%.2f MDEF x%.2f STR x%.2f (boost %s) minTier %ld"
        " | parry +%d ms (%s) | one-pull fishing %s | garden never-wither %s, max-yield %s, crossbreed x%d",
        what, cfg.maxHp.load(), cfg.maxMp.load(), cfg.attack.load(), cfg.magic.load(), cfg.defense.load(),
        cfg.magicDefense.load(), cfg.strength.load(), strengthBoostOn ? "on" : "off", cfg.minSpeedTier.load(),
        cfg.parryExtendMs.load(), cfg.parryEnabled ? "on" : "off", cfg.fishOnePull ? "on" : "off",
        cfg.gardenNeverWither ? "on" : "off", cfg.gardenMaxYield ? "on" : "off", cfg.gardenCrossMult.load());
}

// ---- hooks ---------------------------------------------------------------------------------
void Hook_LoadStats(void* self, int level, uint8_t setExp, uint8_t refill) {
    g_origLoadStats(self, level, setExp, refill);   // game writes normal stats for this level
    if (!IsPlayer(self)) return;

    int   hp0 = Field<int>(self, OFF_MAX_HP);
    float mp0 = Field<float>(self, OFF_MAX_MP);
    int   a0 = Field<int>(self, OFF_ATTACK), m0 = Field<int>(self, OFF_MAGIC);
    int   d0 = Field<int>(self, OFF_DEFENSE), md0 = Field<int>(self, OFF_MDEF);

    Field<int>(self, OFF_MAX_HP)   = ScaleInt(hp0, cfg.maxHp);
    Field<float>(self, OFF_MAX_MP) = static_cast<float>(Clamp(mp0 * cfg.maxMp, 1.0, 1.0e6));
    Field<int>(self, OFF_ATTACK)   = ScaleInt(a0, cfg.attack);
    Field<int>(self, OFF_MAGIC)    = ScaleInt(m0, cfg.magic);
    Field<int>(self, OFF_DEFENSE)  = ScaleInt(d0, cfg.defense);
    Field<int>(self, OFF_MDEF)     = ScaleInt(md0, cfg.magicDefense);

    // Keep current HP/MP consistent with the new maximums, the same way the game does.
    auto getHp    = VFunc<int(*)(void*)>(self, VT_GET_HP);
    auto getMaxHp = VFunc<int(*)(void*)>(self, VT_GET_MAX_HP);
    auto setHp    = VFunc<void(*)(void*, int)>(self, VT_SET_HP);
    auto getMp    = VFunc<float(*)(void*)>(self, VT_GET_MP);
    auto getMaxMp = VFunc<float(*)(void*)>(self, VT_GET_MAX_MP);
    auto setMp    = VFunc<void(*)(void*, float)>(self, VT_SET_MP);
    if (refill) { setHp(self, getMaxHp(self)); setMp(self, getMaxMp(self)); }
    else        { setHp(self, getHp(self));    setMp(self, getMp(self)); }

    snap.level = level + 1;
    snap.baseHp = hp0;   snap.hp = Field<int>(self, OFF_MAX_HP);
    snap.baseMp = mp0;   snap.mp = Field<float>(self, OFF_MAX_MP);
    snap.baseAtk = a0;   snap.atk = Field<int>(self, OFF_ATTACK);
    snap.baseMag = m0;   snap.mag = Field<int>(self, OFF_MAGIC);
    snap.baseDef = d0;   snap.def = Field<int>(self, OFF_DEFENSE);
    snap.baseMdef = md0; snap.mdef = Field<int>(self, OFF_MDEF);

    if (cfg.debug) {
        Log(LT_LOG_INFO,
            "LoadStats lv%d refill=%d | HP %d->%d MP %.0f->%.0f ATK %d->%d MAG %d->%d DEF %d->%d MDEF %d->%d",
            level + 1, refill, hp0, snap.hp.load(), mp0, snap.mp.load(), a0, snap.atk.load(), m0, snap.mag.load(),
            d0, snap.def.load(), md0, snap.mdef.load());
    }
}

// Called on every swing, right before the speed-tier lookup.
int Hook_GetStrength(void* self) {
    int base = g_origGetStrength(self);
    if (IsPlayer(self)) ParryNotifySwing();
    int s = base;
    double mul = cfg.strength;
    if (s > 0 && mul != 1.0 && strengthBoostOn && IsPlayer(self)) {
        s = static_cast<int>(Clamp(std::ceil(s * mul), 1.0, 9999999.0));
    }
    snap.baseStrength = base;
    snap.strength = s;
    return s;
}

uint8_t Hook_SpeedTier(const float* ratio) {
    uint8_t tier = g_origSpeedTier(ratio);
    uint8_t out = tier;
    long minTier = cfg.minSpeedTier;
    if (minTier >= 0 && out < minTier) out = static_cast<uint8_t>(minTier);

    float r = ratio ? *ratio : 0.0f;
    snap.ratio = r;
    snap.tier = tier;
    snap.usedTier = out;
    snap.haveSwing = true;

    if (cfg.debug) {
        static bool loggedTable = false;
        const float* t = SwingThresholds();
        if (!loggedTable && t) {
            Log(LT_LOG_INFO, "Swing thresholds: %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f",
                t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7], t[8], t[9]);
            loggedTable = true;
        }
        int s = snap.strength;
        Log(LT_LOG_INFO, "Swing: strength %d (base %d) / weight %.1f = %.3f -> tier %u (used %u)",
            s, snap.baseStrength.load(), r > 0.0f ? s / r : 0.0f, r, tier, out);
    }
    return out;
}

std::atomic<bool>     g_applyPending{false};
std::atomic<ULONGLONG> g_applyQueuedAt{0};

void ApplyStatsTask(void*) {
    if (!g_applyPending.exchange(false)) return;   // already done by an earlier copy of this task
    void* p = PlayerParam();
    int charIndex = Field<int>(p, OFF_CHAR);
    auto getLevel = reinterpret_cast<GetLevelFn>(exeBase + RVA_GET_LEVEL);
    int level = getLevel(reinterpret_cast<void*>(exeBase + RVA_SAVE_DATA), charIndex);
    if (level < 0 || level > 98) return;
    VFunc<LoadStatsFn>(p, VT_LOAD_STATS)(p, level, 0, 0);   // goes through Hook_LoadStats
    Log(LT_LOG_INFO, "Stats re-applied (lv%d)", level + 1);
}

// ---- hotkeys -------------------------------------------------------------------------------
bool GameIsFocused() {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

DWORD WINAPI HotkeyThread(LPVOID) {
    bool prevToggle = false, prevReload = false;
    for (;;) {
        Sleep(30);
        bool focused = GameIsFocused() && !menuOpen;
        bool toggle = focused && (GetAsyncKeyState(cfg.toggleKey) & 0x8000);
        bool reload = focused && (GetAsyncKeyState(cfg.reloadKey) & 0x8000);

        if (toggle && !prevToggle) {
            bool on = !strengthBoostOn;
            strengthBoostOn = on;
            Log(LT_LOG_INFO, "Strength boost %s (x%.2f)", on ? "ON" : "OFF", cfg.strength.load());
            if (on) Beep(1200, 90); else Beep(500, 140);
        }
        if (reload && !prevReload) {
            LoadConfig();
            LogConfig("config reloaded");
            Beep(900, 60); Sleep(40); Beep(900, 60);
        }
        prevToggle = toggle;
        prevReload = reload;
    }
}

// Make sure this is the exe the addresses were verified against (built 2021-06-02).
bool CheckGameVersion() {
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(exeBase);
    auto nt  = reinterpret_cast<IMAGE_NT_HEADERS64*>(exeBase + dos->e_lfanew);
    exeEnd = exeBase + nt->OptionalHeader.SizeOfImage;
    return nt->FileHeader.TimeDateStamp == 1622621184u;
}

} // namespace

// ---- shared API ------------------------------------------------------------------------------
void Log(LT_LogLevel lvl, const char* fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    api->Log(handle, lvl, buf);
}

// [Menu] font: full path, or a file next to config.ini.
std::wstring MenuFontSetting() {
    wchar_t raw[MAX_PATH] = {}, path[MAX_PATH] = {};
    if (!GetPrivateProfileStringW(L"Menu", L"font", L"", raw, MAX_PATH, g_configPath) || !raw[0]) return {};
    DWORD n = ExpandEnvironmentStringsW(raw, path, MAX_PATH);
    std::wstring p = (n > 0 && n <= MAX_PATH) ? path : raw;
    if (p.size() > 1 && (p[1] == L':' || p[0] == L'\\' || p[0] == L'/')) return p;
    std::wstring dir = g_configPath;
    return dir.substr(0, dir.find_last_of(L"\\/") + 1) + p;
}

void LoadConfig() {
    cfg.maxHp        = Clamp(IniReal(L"Stats", L"max_hp",        1.0), 0.01, 100.0);
    cfg.maxMp        = Clamp(IniReal(L"Stats", L"max_mp",        1.0), 0.01, 100.0);
    cfg.attack       = Clamp(IniReal(L"Stats", L"attack",        1.0), 0.01, 100.0);
    cfg.magic        = Clamp(IniReal(L"Stats", L"magic",         1.0), 0.01, 100.0);
    cfg.defense      = Clamp(IniReal(L"Stats", L"defense",       1.0), 0.01, 100.0);
    cfg.magicDefense = Clamp(IniReal(L"Stats", L"magic_defense", 1.0), 0.01, 100.0);
    cfg.strength     = Clamp(IniReal(L"AttackSpeed", L"strength", 1.0), 0.01, 100.0);
    long tier = IniInt(L"AttackSpeed", L"min_speed_tier", -1);
    cfg.minSpeedTier = tier > 9 ? 9 : (tier < -1 ? -1 : tier);
    cfg.debug        = IniBool(L"Debug", L"log", false);
    cfg.toggleKey    = static_cast<int>(IniInt(L"Hotkeys", L"toggle_strength", VK_F8));
    cfg.reloadKey    = static_cast<int>(IniInt(L"Hotkeys", L"reload_config", VK_F9));
    cfg.menuKey      = static_cast<int>(IniInt(L"Menu", L"open_key", VK_INSERT));
    cfg.gamepadMenuCombo = IniBool(L"Menu", L"gamepad_l3_r3", true);
    cfg.bigRecoveryStacks = IniBool(L"Inventory", L"recovery_stack_99", false);
    ApplyStacks();
    cfg.parryEnabled      = IniBool(L"Parry", L"enabled", true);
    cfg.parryExtendMs     = static_cast<int>(Clamp(static_cast<double>(IniInt(L"Parry", L"extend_ms", 0)), 0.0, 2000.0));
    cfg.parryRequireGuard = IniBool(L"Parry", L"end_early", true);
    cfg.fishOnePull       = IniBool(L"Fishing", L"one_pull_catch", false);
    cfg.gardenNeverWither = IniBool(L"Garden", L"never_wither", false);
    cfg.gardenMaxYield    = IniBool(L"Garden", L"max_yield", false);
    cfg.gardenCrossMult   = static_cast<int>(Clamp(static_cast<double>(IniInt(L"Garden", L"crossbreed_multiplier", 1)), 1.0, 100.0));
}

bool SaveConfig() {
    bool ok = true;
    ok &= WriteReal(L"Stats", L"max_hp", cfg.maxHp);
    ok &= WriteReal(L"Stats", L"max_mp", cfg.maxMp);
    ok &= WriteReal(L"Stats", L"attack", cfg.attack);
    ok &= WriteReal(L"Stats", L"magic", cfg.magic);
    ok &= WriteReal(L"Stats", L"defense", cfg.defense);
    ok &= WriteReal(L"Stats", L"magic_defense", cfg.magicDefense);
    ok &= WriteReal(L"AttackSpeed", L"strength", cfg.strength);
    ok &= WriteInt(L"AttackSpeed", L"min_speed_tier", cfg.minSpeedTier);
    ok &= WritePrivateProfileStringW(L"Debug", L"log", cfg.debug ? L"true" : L"false", g_configPath) != 0;
    ok &= WritePrivateProfileStringW(L"Parry", L"enabled", cfg.parryEnabled ? L"true" : L"false", g_configPath) != 0;
    ok &= WriteInt(L"Parry", L"extend_ms", cfg.parryExtendMs);
    ok &= WritePrivateProfileStringW(L"Parry", L"end_early", cfg.parryRequireGuard ? L"true" : L"false",
                                     g_configPath) != 0;
    ok &= WritePrivateProfileStringW(L"Fishing", L"one_pull_catch", cfg.fishOnePull ? L"true" : L"false",
                                     g_configPath) != 0;
    ok &= WritePrivateProfileStringW(L"Garden", L"never_wither", cfg.gardenNeverWither ? L"true" : L"false",
                                     g_configPath) != 0;
    ok &= WritePrivateProfileStringW(L"Garden", L"max_yield", cfg.gardenMaxYield ? L"true" : L"false",
                                     g_configPath) != 0;
    ok &= WriteInt(L"Garden", L"crossbreed_multiplier", cfg.gardenCrossMult);
    ok &= WritePrivateProfileStringW(L"Inventory", L"recovery_stack_99", cfg.bigRecoveryStacks ? L"true" : L"false",
                                     g_configPath) != 0;
    Log(ok ? LT_LOG_INFO : LT_LOG_ERROR, ok ? "Config saved" : "Could not save config.ini");
    return ok;
}

void ResetMultipliers() {
    cfg.maxHp = 1.0; cfg.maxMp = 1.0; cfg.attack = 1.0; cfg.magic = 1.0;
    cfg.defense = 1.0; cfg.magicDefense = 1.0; cfg.strength = 1.0; cfg.minSpeedTier = -1;
}

void QueueApplyStatsNow() {
    g_applyPending = true;
    g_applyQueuedAt = 0;
    PumpApplyStats();
}

// Lunar Tear drops tasks that wait too long (e.g. while the game is paused), so keep
// re-queueing once a second until the game thread has actually run it.
void PumpApplyStats() {
    if (!g_applyPending) return;
    ULONGLONG now = GetTickCount64();
    if (now - g_applyQueuedAt < 1000) return;
    g_applyQueuedAt = now;
    api->QueuePhaseUpdateTask(handle, ApplyStatsTask, nullptr);
}

bool ApplyStatsPending() { return g_applyPending; }

const float* SwingThresholds() {
    return *reinterpret_cast<float**>(exeBase + RVA_SWING_TABLE);
}

bool InstallHook(uintptr_t target, void* detour, void** original, const char* name) {
    void* t = reinterpret_cast<void*>(target);
    LT_HookStatus s = api->Hook_Create(handle, t, detour, original);
    if (s != LT_HOOK_OK) { Log(LT_LOG_ERROR, "Hook_Create(%s) failed: %d", name, (int)s); return false; }
    s = api->Hook_Enable(handle, t);
    if (s != LT_HOOK_OK) { Log(LT_LOG_ERROR, "Hook_Enable(%s) failed: %d", name, (int)s); return false; }
    return true;
}

} // namespace st

extern "C" __declspec(dllexport)
void LunarTearPluginInit(const LunarTearAPI* a, LT_PluginHandle h) {
    using namespace st;
    api = a;
    handle = h;
    exeBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));

    if ((a->api_version >> 16) != LUNAR_TEAR_VERSION_MAJOR) {
        Log(LT_LOG_ERROR, "StatTweaks: unsupported Lunar Tear API version 0x%x", a->api_version);
        return;
    }
    if (!CheckGameVersion()) {
        Log(LT_LOG_ERROR, "StatTweaks: unknown game build, not installing hooks");
        return;
    }
    if (!FindConfigPath()) Log(LT_LOG_WARNING, "StatTweaks: could not locate config.ini, using defaults");
    LoadConfig();
    EnableFishing();
    EnableStacks();

    bool ok = InstallHook(exeBase + RVA_LOAD_STATS, (void*)&Hook_LoadStats, (void**)&g_origLoadStats, "LoadStats");
    ok &= InstallHook(exeBase + RVA_GET_STRENGTH, (void*)&Hook_GetStrength, (void**)&g_origGetStrength, "GetStrength");
    ok &= InstallHook(exeBase + RVA_SPEED_TIER, (void*)&Hook_SpeedTier, (void**)&g_origSpeedTier, "SpeedTier");
    if (!InstallParryHooks()) Log(LT_LOG_ERROR, "StatTweaks: parry hooks failed, parry extension disabled");
    if (!InstallGardenHooks()) Log(LT_LOG_ERROR, "StatTweaks: garden hook failed, garden tools disabled");

    if (ok) {
        HANDLE t = CreateThread(nullptr, 0, HotkeyThread, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
        StartOverlay();
    }
    LogConfig(ok ? "loaded" : "partially loaded");
}
