# StatTweaks: a Lunar Tear plugin for NieR Replicant ver.1.22474487139

This plugin changes your character's stats using multipliers you set in a config file:
- **Max HP and max MP**
- **Attack, magic, defense and magic defense**
- **Physical Strength**, which is what sets attack speed

It only works with the **Steam build whose exe is dated 2021-06-02**, which is the game's final patch. On any other build it logs an error and installs nothing.

## Install
1. Install **Lunar Tear** (Nexus mod 87) and run the game once, so that `LunarTear\LunarTear.ini` gets created.
2. In `LunarTear\LunarTear.ini`, find the `[main]` section and set `EnablePlugins = true`.
3. Copy the `StatTweaks` folder (it contains the DLL, `config.ini` and `manifest.json`) to:
   `...\NieR Replicant ver.1.22474487139\LunarTear\mods\StatTweaks\`
4. Edit `config.ini`, then start the game.

To uninstall, delete the folder. Your stats are recalculated from scratch on every load, so nothing stays modified in your save. Lunar Tear also backs up your saves on each launch.

## Parry window extension
- The game decides parries ("just guard") with one flag on the player (+0x160C4).
- Only two commands from the move data change it: 0x3A opens it and 0x3B closes it. In `param/action/player_default`, every guard start opens the window and closes it when the animation reaches a set frame (16 in the standard guard start; 12 and 40 in other variants).
- The mod keeps the window open for `extend_ms` more milliseconds after the game closes it, but only while you're still guarding. A hit is only parried while the flag is set, so the extra time is checked right before each hit is evaluated, using the player object the game itself passes in.
- The menu and the debug log show how long the game's own window lasted, and count parries landed in the extra time.

## Fishing

Menu -> **Fishing** -> "One good pull lands the fish" (`[Fishing] one_pull_catch`). After you hook a
fish, the first pull in an accepted direction empties its stamina and the game reels it in. This turns on
a developer switch the game already has (exe+0x4345AE3, read only by the fishing fight); hooking, bait,
which fish bites and rewards are unchanged.

## Garden

Menu -> **Garden** (works once a save is loaded):

* **Grow everything now** - crops become ripe, flowers come into bloom (withered plants are brought back).
* **Flowers: go to seed** - flowers move to the stage where harvesting gives seeds instead of 1 flower.
* **Per plot** - every planted plot with its stage and hours left; set Sprout / Grow / Almost ripe (Bloom) /
  Ripe (Seeds).
* **Never wither** (`[Garden] never_wither`) - ripe crops and seeding flowers wait for you.
* **Max yield** (`[Garden] max_yield`) - harvest the most the game's formula allows.
* **Crossbreed chance** (`[Garden] crossbreed_multiplier`, 1 = normal ... 100 = always) - flowers crossbreed
  when you plant one next to another; the chances are raised only during that planting check and put back
  right after. "Flower combinations" lists every pair with its normal and current chance.

Only the plant's planted time (and for max yield its yield) is changed, on the game thread, and every change
is checked with the game's own hour calculation and undone if it doesn't land on the intended stage. At the
garden the game's own update runs right away; elsewhere plants update the next time you visit.

## Inventory editor

Menu -> **Inventory** (works once a save is loaded):

* **Gold** - set any amount up to 9,999,999.
* **Items** by tab (Recovery, Cultivation, Fishing, Materials, Key items, Documents, Maps), with names
  in your game's language and a search box. Type a count, use +/-, **Max** or **0**, or "Max all" per tab.
  Stack limits are the game's own: recovery items 10, everything else 99, key items/documents/maps 1.
  Optional: **Recovery items stack to 99** (Recovery tab, or `[Inventory] recovery_stack_99 = true`). It
  applies to pickups and shops too. Turned off or without the mod, the game trims stacks back to 10.
* **Weapons** - add any of the 34 weapons, including Kainé's Sword (normally found after Ending E), or set
  Lv1-4. Weapons are never removed. The four NieR:Automata DLC weapons are listed when your save has them.

Story tabs (Key items, Documents, Maps) are hidden behind a button: getting quest items early can skip or
break quests. Every change goes through the game's own functions (the ones its quest scripts use) on the
game thread, and is written to your save the next time you save. Lunar Tear backs up your save every time
the game starts (`LunarTear\backups`). The editor is off while playing as Kainé.

## Playtime

Menu -> **Playtime**: shows the loaded save's playtime and lets you set it (hours and minutes). It also says
whether the save can still get the *Lightspeed Fighter* achievement, which the game checks once, when you save
your clear data after Ending A with less than 15 hours on the clock.

## In-game menu
- **Insert** opens or closes it, as does **L3 + R3** on a gamepad. **Esc** also closes it.
- Use it with the mouse, keyboard (arrows, Enter/Space, left/right to change sliders) or gamepad (D-pad, A, B).
- **Attack speed:** Strength boost on/off, Strength multiplier, minimum tier, plus a live readout of your last swing (Strength, weapon weight, ratio, tier out of 9).
- **Stats:** a multiplier slider for each stat, showing the base and modded value. "Apply now" recalculates immediately; otherwise changes apply at the next loading screen.
- **Config:** save to `config.ini`, reload it, reset everything to 1.0, and toggle the debug log.
- **While the menu is open, the game doesn't receive your keyboard, mouse or controller input,** so you won't swing or move the camera by accident. The game keeps running, so open the menu somewhere safe.
- The menu is drawn with Dear ImGui (MIT license, `third_party/imgui`).

Item names appear in the game's language. For Chinese, Japanese and Korean the menu adds the matching Windows
font (YaHei, JhengHei, Yu Gothic, Malgun Gothic). To use another font, or if your system lacks them, set
`[Menu] font` to a .ttf/.ttc/.otf file (full path, or a file next to `config.ini`) and restart the game.

## Hotkeys (game window focused)
- **F8**: turn the Strength boost on or off. Takes effect on your next swing. A high beep means on, a low beep means off.
- **F9**: reload `config.ini`. `[AttackSpeed]` changes apply on your next swing; `[Stats]` changes apply at the next loading screen or level-up.
- You can change both keys under `[Hotkeys]` in `config.ini`, using Windows virtual-key codes.

## First test (about 5 minutes)
1. Start the game with `[Debug] log = true` and load a save.
2. Open `LunarTear\lunartear.log`. You should see:
   - `StatTweaks loaded: ...`, which shows the plugin loaded and lists your multipliers.
   - `LoadStats lv.. | HP a->b ...` lines after each loading screen.
   - Once you start swinging a weapon: `Swing thresholds: ...` (the game's 10 speed thresholds) and `Swing: strength/weight = X -> tier N`.
3. Set `attack = 2.0`, restart the game, and check that the status screen's attack value has doubled.
4. Change `strength` and compare how fast you swing. The log shows your tier, and anything above 9 has no further effect.

## How the game works (checked by disassembling the exe)
**Base stats**
- `CPlayerParam::LoadStats` is at exe+0x407AD0, in vtable slot 0xE0.
- It runs on every level-up and loading screen. It clamps the level index to 0–98, so the max level is 99.
- It writes max HP through a virtual setter that applies the difficulty multiplier, and stores max MP as a float at +0x1C.
- It stores six integer stats at +0x3C to +0x50.

**Only the player is affected**
- The class that owns `LoadStats` is created exactly once, as the global at exe+0x122D2C0.
- The exe contains only one pointer to `LoadStats`, so the hook only ever runs for the player. That covers playing as Nier and as Kaine.

**Which field is which**
- The status screen reads the stats in the order +0x3C, +0x4C, +0x40, +0x50, so +0x3C is attack, +0x4C defense, +0x40 magic and +0x50 magic defense.
- The getters for defense and magic defense scale +0x4C and +0x50 by the Physical Defense and Magic Defense words (effect IDs 7 and 8).
- So **defense is +0x4C and magic defense is +0x50**. The Hardcore mod's "defense" and "magic defense" addresses (+0x48 and +0x4C) are off by one field.

**Words**
- Every word-boosted stat is calculated as `base × (1 + word% / 100)`.
- There are 12 effect IDs:
  - Weapon words: 1, 2, 3, 9, 10
  - Sealed verse words: 0, 3, 4, 9, 10
  - Summed across all equipment: 5, 6, 7, 8, 11

**Attack speed**
1. Strength = `ceil(levelTable[level].strength × (1 + word5% / 100))`, computed at exe+0x407D10.
2. The game divides Strength by your weapon's weight for its current upgrade level. Weights come from `param/xon/weapon_param/weapon_spec.bxon`.
3. exe+0x408690 turns that ratio into a tier: the highest of the 10 thresholds in `weapon_swing_app.bxon` (pointer stored at exe+0x47C2668) that the ratio reaches.
   - I confirmed this by running the game's own code for this function in an emulator. The tier caps at 9, and a ratio of 50 gives the same tier as one just over the last threshold.
4. The tier picks one of 10 per-tier values from the attack's motion data. Those values drive the swing.

**What hasn't been tested in game**
- The actual swing speed at each tier. Those values live in the motion data, so whether tier 9 really is the fastest is an inference: higher Strength means a higher tier.
- How the per-tier values are applied to the animation.

## Build

- **Any OS:** `pip install ziglang`, then run `./build.sh`.
- **Visual Studio:** `cmake -B build -A x64 && cmake --build build --config Release`

Releases are built by GitHub Actions (`.github/workflows/release.yml`) from the tagged source when a version tag
like `v1.1.1` is pushed. Its section in `CHANGELOG.md` becomes the release notes.

## License
GPL-2.0. The Lunar Tear API requires plugins that use it to be GPL-2 compatible. `include/` contains Lunar Tear's API headers, copied from commit 00d8fb4 of ifa-ifa/Lunar-Tear.
