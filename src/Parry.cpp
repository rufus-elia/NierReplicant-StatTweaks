// Parry (just guard) window extension.
//
// How the game does it (verified against the exe, the game's action data and an in-game log):
//   * ActorPlayable+0x160C4 is the "just-guard window open" flag. When a hit is evaluated
//     (ActorPlayable vslot 0x558, exe+0x6C7B90) the hit becomes a just guard (reaction 8 ->
//     StateActionJustGuard) only while that flag is set. ActorPlayable vslot 0x5D0
//     (exe+0x6BF570) checks the same flag.
//   * Only two action commands touch the flag, both run by the action-command interpreter
//     exe+0x69AAB0: 0x3A sets it, 0x3B clears it. In param/action/player_default the guard
//     start actions do: 0x3A, "wait until motion frame 12/16", 0x3B.
//   * In game the window measured 215-270 ms. The game does NOT check whether guard is still
//     held - the window simply runs for N animation frames from the guard press. Other actions
//     send their own 0x3B as a clean-up when the player moves on; the same close is often sent
//     twice at the same instant.
//
// What this module does:
//   * When the game closes a window it opened itself, the flag is set back to 1 for extend_ms.
//   * The extra time ends early (when end_early is on) if the game sends a later 0x3B (the player
//     moved on to another action) or the player swings.
//   * The flag is only read while a hit is evaluated, so expiry is checked at the start of those
//     two functions, with the player object the game passes in.

#include "Common.h"
#include <cstdio>

namespace st {

namespace {

constexpr uintptr_t RVA_ACTION_CMD     = 0x69AAB0;  // bool (executor*, const cmd*, ctx*)
constexpr uintptr_t RVA_RESOLVE_HANDLE = 0x0B1960;  // actor* (const handle*)
constexpr uintptr_t RVA_RECEIVE_DAMAGE = 0x6C7B90;  // ActorPlayable vslot 0x558
constexpr uintptr_t RVA_CAN_JUST_GUARD = 0x6BF570;  // ActorPlayable vslot 0x5D0
constexpr uintptr_t RVA_REACTION_STATE = 0x6B6E40;  // ActorPlayable vslot 0xE80 (reaction 8 = just guard)

constexpr size_t OFF_JG_WINDOW      = 0x160C4;  // uint8: just-guard window open
constexpr size_t OFF_CURRENT_ACTION = 0x16200;  // object running the current action (diagnostics)
constexpr size_t OFF_REACTION_STATE = 0x16208;  // reaction state (guard block / just guard / damage)
constexpr size_t VT_IS_PLAYABLE     = 0x700;    // bool () - true for the playable actor class

constexpr uint8_t CMD_JG_OPEN  = 0x3A;
constexpr uint8_t CMD_JG_CLOSE = 0x3B;
constexpr int     REACTION_JUST_GUARD = 8;
constexpr double  DUPLICATE_CLOSE_MS = 40.0;    // the game often sends the same close twice
constexpr double  MAX_GAME_WINDOW_MS = 1000.0;  // longest plausible window from a guard start

using ActionCmdFn     = uint8_t(*)(void* executor, const uint8_t* cmd, void* ctx);
using ResolveHandleFn = void*(*)(const void* handle);
using ReceiveDamageFn = uint8_t(*)(void* self, void* dmg, void* out, int flags);
using CanJustGuardFn  = uint8_t(*)(void* self, void* dmg);
using ReactionFn      = uint8_t(*)(void* self, void* dmg, uint8_t flag, int reaction, void* arg5);

ActionCmdFn     g_origActionCmd = nullptr;
ReceiveDamageFn g_origReceiveDamage = nullptr;
CanJustGuardFn  g_origCanJustGuard = nullptr;
ReactionFn      g_origReaction = nullptr;

// Game-thread state (atomics because the menu reads some of it).
std::atomic<bool>   g_gameWindowOpen{false};  // opened by 0x3A, not yet closed by the game
std::atomic<void*>  g_extActor{nullptr};      // non-null while extra time is running
std::atomic<double> g_extDeadline{0};

std::atomic<bool>   g_cancel{false};          // set by a swing
std::atomic<double> g_openedAt{0};
std::atomic<double> g_closedByGameAt{0};

double NowMs() {
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

template <typename T> T& At(void* obj, size_t off) { return *reinterpret_cast<T*>(static_cast<uint8_t*>(obj) + off); }
uint8_t& WindowFlag(void* actor) { return At<uint8_t>(actor, OFF_JG_WINDOW); }
void* ReactionState(void* actor) { return At<void*>(actor, OFF_REACTION_STATE); }
void* CurrentAction(void* actor) { return At<void*>(actor, OFF_CURRENT_ACTION); }

bool InExe(uintptr_t p) { return p >= exeBase && p < exeEnd; }

// MSVC RTTI class name of a game object ("StateActionGuard"), for diagnostics.
const char* ClassName(void* obj, char* buf, size_t n) {
    if (!obj) return "none";
    uintptr_t vt = *reinterpret_cast<uintptr_t*>(obj);
    if (!InExe(vt)) return "?";
    uintptr_t col = *reinterpret_cast<uintptr_t*>(vt - sizeof(void*));
    if (!InExe(col) || *reinterpret_cast<uint32_t*>(col) != 1) return "?";
    uint32_t td = *reinterpret_cast<uint32_t*>(col + 12);
    if (!td || !InExe(exeBase + td)) return "?";
    const char* raw = reinterpret_cast<const char*>(exeBase + td + 0x10);   // ".?AVStateActionGuard@snow@@"
    if (raw[0] == '.' && raw[1] == '?' && raw[2] == 'A') raw += 4;
    size_t i = 0;
    for (; raw[i] && raw[i] != '@' && i + 1 < n; ++i) buf[i] = raw[i];
    buf[i] = 0;
    return buf;
}

void LogStates(const char* what, void* actor, const char* extra = "") {
    if (!cfg.debug) return;
    char a[64], r[64];
    Log(LT_LOG_INFO, "Parry: %s | action %s, reaction %s%s", what, ClassName(CurrentAction(actor), a, sizeof(a)),
        ClassName(ReactionState(actor), r, sizeof(r)), extra);
}

void* ResolveActor(void* ctx) {
    if (!ctx) return nullptr;
    auto resolve = reinterpret_cast<ResolveHandleFn>(exeBase + RVA_RESOLVE_HANDLE);
    void* actor = resolve(static_cast<uint8_t*>(ctx) + 0x10);   // same lookup the interpreter does
    if (!actor) return nullptr;
    auto isPlayable = (*reinterpret_cast<uint8_t(***)(void*)>(actor))[VT_IS_PLAYABLE / sizeof(void*)];
    return isPlayable(actor) ? actor : nullptr;
}

void EndExtension(void* actor, const char* why) {
    if (g_extActor.load() != actor || !actor) return;
    WindowFlag(actor) = 0;
    g_extActor = nullptr;
    g_cancel = false;
    snap.parryExtActive = false;
    if (cfg.debug) {
        char msg[96];
        snprintf(msg, sizeof(msg), "extra window closed (%s, %.0f ms after the game's)", why,
                 NowMs() - g_closedByGameAt.load());
        LogStates(msg, actor);
    }
}

// Called right before the game reads the window flag.
void ExpireIfDue(void* actor) {
    if (!actor || g_extActor.load() != actor) return;
    if (NowMs() >= g_extDeadline.load()) { EndExtension(actor, "time up"); return; }
    if (cfg.parryRequireGuard && g_cancel) EndExtension(actor, "attacked");
}

uint8_t Hook_ActionCmd(void* executor, const uint8_t* cmd, void* ctx) {
    uint8_t id = cmd ? cmd[4] : 0;
    if (id != CMD_JG_OPEN && id != CMD_JG_CLOSE) return g_origActionCmd(executor, cmd, ctx);

    void* actor = ResolveActor(ctx);
    uint8_t result = g_origActionCmd(executor, cmd, ctx);
    if (!actor) return result;
    double now = NowMs();

    if (id == CMD_JG_OPEN) {
        if (g_extActor.load() == actor) { g_extActor = nullptr; snap.parryExtActive = false; }   // game takes over
        g_gameWindowOpen = true;
        g_cancel = false;
        g_openedAt = now;
        snap.parryOpens++;
        LogStates("window opened", actor);
        return result;
    }

    // CMD_JG_CLOSE - the game has just cleared the flag.
    if (g_gameWindowOpen.exchange(false)) {
        // The game closing a window it opened: this is where the extra time starts.
        double vanilla = now - g_openedAt.load();
        snap.parryVanillaMs = static_cast<float>(vanilla);
        g_closedByGameAt = now;
        int ext = cfg.parryExtendMs;
        // Guard-start windows close after 12-16 animation frames (~200-270 ms measured). A "close"
        // much later than that belongs to some other action, so never start extra time from it.
        bool plausible = vanilla >= 0 && vanilla < MAX_GAME_WINDOW_MS;
        bool extend = cfg.parryEnabled && ext > 0 && plausible;
        if (extend) {
            WindowFlag(actor) = 1;
            g_extDeadline = now + ext;

            g_cancel = false;
            g_extActor = actor;
            snap.parryExtActive = true;
        }
        char extra[64] = "";
        if (extend) snprintf(extra, sizeof(extra), " -> keeping it open +%d ms", ext);
        char what[64];
        snprintf(what, sizeof(what), "game closed the window after %.0f ms", vanilla);
        LogStates(what, actor, extra);
    } else if (g_extActor.load() == actor) {
        if (now - g_closedByGameAt.load() < DUPLICATE_CLOSE_MS) {
            WindowFlag(actor) = 1;   // same close sent twice: keep the extra time running
        } else if (cfg.parryRequireGuard) {
            EndExtension(actor, "moved on to another action");
        } else {
            WindowFlag(actor) = 1;
        }
    }
    return result;
}

uint8_t Hook_ReceiveDamage(void* self, void* dmg, void* out, int flags) {
    ExpireIfDue(self);
    if (cfg.debug && g_extActor.load() == self)
        Log(LT_LOG_INFO, "Parry: hit arrived during the extra window (%.0f ms after the game's)",
            NowMs() - g_closedByGameAt.load());
    return g_origReceiveDamage(self, dmg, out, flags);
}

uint8_t Hook_CanJustGuard(void* self, void* dmg) {
    ExpireIfDue(self);
    return g_origCanJustGuard(self, dmg);
}

// Pass-through; counts just guards so the menu/log can show whether the extension helped.
uint8_t Hook_Reaction(void* self, void* dmg, uint8_t flag, int reaction, void* arg5) {
    if (reaction == REACTION_JUST_GUARD) {
        snap.parries++;
        g_gameWindowOpen = false;   // this guard's window has been used
        bool inExtension = g_extActor.load() == self;
        if (inExtension) snap.parriesFromExtension++;
        if (cfg.debug) {
            if (inExtension)
                Log(LT_LOG_INFO, "Parry: JUST GUARD in the extra window (%.0f ms after the game's window closed)",
                    NowMs() - g_closedByGameAt.load());
            else
                Log(LT_LOG_INFO, "Parry: JUST GUARD inside the game's own window");
        }
    }
    return g_origReaction(self, dmg, flag, reaction, arg5);
}

} // namespace

void ParryNotifySwing() {
    if (g_extActor.load()) g_cancel = true;
}

bool InstallParryHooks() {
    bool ok = InstallHook(exeBase + RVA_ACTION_CMD, (void*)&Hook_ActionCmd, (void**)&g_origActionCmd, "ActionCommand");
    ok &= InstallHook(exeBase + RVA_RECEIVE_DAMAGE, (void*)&Hook_ReceiveDamage, (void**)&g_origReceiveDamage,
                      "ReceiveDamage");
    ok &= InstallHook(exeBase + RVA_CAN_JUST_GUARD, (void*)&Hook_CanJustGuard, (void**)&g_origCanJustGuard,
                      "CanJustGuard");
    ok &= InstallHook(exeBase + RVA_REACTION_STATE, (void*)&Hook_Reaction, (void**)&g_origReaction, "ReactionState");
    return ok;
}

} // namespace st
