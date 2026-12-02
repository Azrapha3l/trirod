# Achievements

Working in game, not committed (2026-11-29; status and open items: docs/STATUS.md). Achievements are read from the game's own save data while it plays and reported to
RecompLauncher through the Recomp Achievements channel (https://github.com/elripalda/RecompAchievements, read at
commit `faf094a`).

## Recomp Achievements, as it applies here

- RecompLauncher starts the game with `RL_SESSION` set to a named pipe (`\\.\pipe\RecompLauncher-<session>`). No
  `RL_SESSION`: not started by RecompLauncher, and nothing is sent. This is also how the game tells whether it was
  started by RecompLauncher.
- One JSON object per line, both ways. From the game: `hello` (`sdk` 1, `console`, `memory`, `game`, `version`),
  `event` (`name`, `frame`), `save_loaded` (`frame`), `casual` (`reason`). From the launcher: `quiet` (the launcher
  shows the toasts; the game hides its own), `list` (memory rules only: not used by an events port).
- List file (hosted by RecompLauncher, edited in the developer hub at https://recompstore.com/hub): `format` 1, `game`,
  `source` (`events` here: the port's code fires them), `console`, `versions`, `achievements` [{`id` (number),
  `title`, `description`, `points` (5, 10, 25 or 50), `type`? (`progression`, `win`, `missable`), `event`}]. No icons in
  version 1 (every achievement shows the same star).
- Firing rule: memory rules only fire after being false for a frame, so a loaded save never fires them. Events are the
  port's job: this runtime fires an event only when its condition was seen false and then true in the same session (a
  save loaded with the condition already true never fires it). Ranked also needs: no burst right after `save_loaded`,
  no `casual` (cheats) in the session.
- The SDK (`rl_achievements.c`) needs rcheevos for memory rules; an events port only needs the channel, so
  `runtime/achievements_rl.c` speaks it directly (same messages as the SDK, SPEC version 1).
- Open question: the list's `console` has no Switch value in format 1 (`n64`, `snes`, `gb`, `gba`, `psx`, `ps2`, `ps3`,
  `dc`, `xbox`, `x360`). RecompLauncher has to add one (or say what to use) before the list can be uploaded.

## The game's save data (measured on v1.0.0 and v1.1.0 saves)

- `main.bin`: header `S4` (u16 0x3453, u16 version 1), u32 size (v1.0.0 0x9d70, v1.1.0 0xad80), then chunks from
  +0x50: tag (2 chars), u16 version, u32 CRC32 of the chunk's name, u32 size (header included). Chunks: `Lc` `Pl` `Cp`
  `Fg` `[]` `Fl` `Qt` `Sr` `Ui` `Dc` `Ka` `Md` `Hr` `Mn` `Rp` `Am` (v1.1.0's `Ui` is version 2 and 0x1010 bytes larger).
- Names are CRC32 (zlib's) of the name: 60 of the 63 echo hashes in a save's `Cp` chunk are CRC32s of actor names in
  `datasheets/CopyableActor.gsheet`.
- `Pl` (chunk-relative; the save-load init v1.0.0 `f_70020d5aa0` copies it into the player): +0x10 u32 rupees,
  +0x14 i16 life (quarter hearts), +0x16 u16 heart containers (a bit each), +0x18 u64 Pieces of Heart (a bit each;
  max life = 12 + 4 x containers + 4 x (pieces / 4) quarters, at most 80), +0x20 u32 upgrade bits (the Might Crystals
  left, `f_70021d5070`: 0x20 / 0x40 sword Lv. 2 / 3, 0x100 / 0x200 bow, 0x800 / 0x1000 bombs, 0x2000 / 0x4000 /
  0x8000 energy gauge levels; 0x10 / 0x80 / 0x400 look like owning sword / bow / bombs). Checked on a v1.1.0 save:
  2 containers + 9 pieces = 7 hearts = its life 28; gauge Lv. 2 and no bombs yet match its 0x2000 and no 0x400.
- `Cp`: +0x10 u32 echoes learned, +0x14 the selected echo, +0x18 ?, +0x1c 0, +0x20 the learned echoes' CRC32s, newest
  first (the oldest three on the test saves: Table, Wooden Box, Hyrule Castle Pot: the prison escape's).
- `datasheets/CopyableActor.gsheet`: 127 echoes in v1.1.0 (128 rows; RollingPoleSide has no name of its own),
  `mUi.mCategory` 0 = monster, 1 = object.
- `Sr`: a `C*` sub-chunk header (+0x1c: stamps so far), then 25 `St` sub-chunks of 0x20 bytes, +0x10 the CRC32 of the
  stamped stand's key (`Stamp_00`...`Stamp_24`, `datasheets/Stamp.gsheet`), 0 while empty.
- `Fg` after the flags (v1.1.0 save, offsets in the chunk): +0x138 26 entries (`datasheets/EventVariables.gsheet`),
  +0x540 302 bits (`message/FlagList.mflg`), +0x648 803 entries (`level/RoomFlagList.mflg`), +0xe50 171 CRC32s,
  +0x1e60 106 bits (`ui/UiMapIconSensorLevelOpen.gsheet`), +0x1e88 11 entries (`TransitCounter.gsheet`).
- Might Crystals: no 150-entry array in any chunk; the count (v1.0.0 `f_7002312350`, 150 rows of
  `PieceOfPowers.gsheet`) reads a bit set the game builds while it runs. Not tracked.
- `Qt`: +0x10 u32 107 (the rows of `datasheets/Quest.gsheet`), then per-quest words: not decoded yet.
- `Fg`: +0x10 u32 count (v1.0.0 1624, v1.1.0 1625 = the rows of `datasheets/GlobalFlags.gsheet`), +0x14 the flags,
  one bit each, **bit i = row i** of the running game's GlobalFlags.gsheet; more data follows in the chunk (not used).
  Measured: a new game (empty save, scripted run, `EOWRECOMP_ACH_TRACE=1`) first sets bits 973, 61 and 55; by row those
  are MapIcon_09, FoxQuizClear01 and EvAreaA016, the same odd trio the user's v1.0.0 prologue saves have, and those
  saves read by row also show EvPrologue001, 002, 004, 005... (no permutation gives both). Some flags have unexpected
  names, so dungeon conditions come from saves either side of the event, not from the names: the Suthorn Ruins boss
  sets `EvB_AreaBBossDead` (the user's saves 08:53 / 09:01 around that boss, 2026-12-01; its rooms are the `L002R…`
  flags; `EventTestBossDead` stays clear), and Jabul is `EvB_ReconciliationConcert` (set on the save with Jabul done,
  clear right after Suthorn). Earlier `EvB_AreaBBossDead` was taken for Jabul from a save with both done, and Jabul
  unlocked at Suthorn. The Tri Rod is `EvWakingPasteLink` (on between the user's last save without an echo and the
  first with one, 2026-11-29; `EventUseCopyRod` only comes after Suthorn). `L001BossDead` / `L002BossDead` stay clear on
  saves past those dungeons.
- `datasheets/*.gsheet` layout: "gsht", u32 2; +0x18 u32 field count; +0x20 u64 rows offset, u32 row count, u32 row
  size; field descriptors from +0x30 (0x30 bytes: name, type name, kind, offset in the row at +0x14, sub-field count
  at +0x1a and sub-field descriptors at +0x20 for inline structs). Strings are u64 file offsets.
- Dungeons (`glossary/Location`): L_Dungeon001 Suthorn Ruins, 002 Jabul Ruins, 003 Gerudo Sanctum, 004 Eldin Temple,
  005 Faron Temple, 006 Lanayru Temple, L_DungeonCastle Hyrule Castle, L_DungeonLast Null's Body. Flags `L00<n>BossDead`,
  `LCastleBossDead`, `EventEnding`.
- The game keeps the image in memory: the save-data object's constructor (v1.0.0 `f_700182a0f0`, v1.1.0
  `f_700186cb80`) writes each chunk header at the file's offsets. `tools/patches.py` `_save_image` reports the object
  (`rt_save_image`). Measured (v1.1.0, trace run loading a save): four objects at boot; the game reads `main.bin` into
  a buffer of its own and copies it into objects 0 and 1; object 1 is the live one (its location and play time change
  every few frames while Zelda walks); an autosave writes from another buffer. Other objects (constructed later) can be
  reused for something else: the runtime only reads objects whose flag count matches GlobalFlags.

## Implementation

- Source table: `tools/achievements.csv` (numeric `id` = the CSV's EOW_NN number, `event`, title, description, points,
  type, condition; rows without a condition are excluded and keep their id). `python tools/achievements.py` writes
  `achievements/trirod-achievements.json` (the RecompLauncher list) and `runtime/achievements_table.h`; `--check` fails
  when either is stale.
- `runtime/achievements.c`: names from the player's own RomFS (GlobalFlags, CopyableActor); every 30 frames it
  evaluates each condition on the live save-data object (the one the last `main.bin` read went into / write came from).
  An achievement is earned when its condition is true after having been seen false since the last save load. Each
  time it's earned (once per session) its `event` goes to RecompLauncher, also when it's already in
  `<save folder>/achievements.txt`: one earned without RecompLauncher still reaches it later, and the launcher ignores
  ones it has. The first time only, it's written to `achievements.txt` (`<id> <unix time>`) and shown as a toast
  (unless RecompLauncher said `quiet`). Tested: a seeded `0 <time>` line (the test achievement) gives the event, an
  "earned again" log line and no toast. Cheats on: `casual` once.
- The list's `voids` names the cheat keys of `eowrecomp.ini` (`cheat_rupees`, `cheat_health`, `cheat_energy`):
  RecompLauncher reads them when the session starts (a setting id of `recomplauncher.json` or a key of its config
  files, RecompLauncher `src-tauri/src/ach.rs` `voided`) and makes that session's unlocks Casual; a cheat switched on
  later in the F1 menu is the game's `casual` message.
- `runtime/achievements_rl.c`: the channel (`RL_SESSION`), `hello` with `game` "trirod" and TriRod's version.
- F1 menu: an Achievements tab (in game), drawn badges (gold when unlocked), points and unlock dates.
- Toast: unlocks queue and show in turn (6 s each, slide in, fade out), as a bar above the bottom centre with the
  badge, "Achievement unlocked", points and title. RecompLauncher sends `quiet` whenever it shows its own toasts: then
  the game's stay hidden (they still count down, so none pile up). Without RecompLauncher, the game's toast shows.
- The channel runs on its own thread: the frame only queues lines, so a launcher that stops reading can't stall it.

## Debugging

- `EOWRECOMP_ACH_TRACE=1`: logs each save-data object, each flag bit that changes in one, and each `main.bin` read /
  write with the game's buffer (and which object it is).
- `EOWRECOMP_ACH_TEST=<condition>`: an extra achievement (id 0, event "test", not kept, not in the menu) to see the
  whole path fire on something a scripted run reaches; `flag:EvAreaA016` turns true about frame 1350 of a new game.
- Test launcher: `tools/fake_recomplauncher.c` (`clang tools/fake_recomplauncher.c -o build/fake_recomplauncher.exe`;
  `fake_recomplauncher.exe <pipe> <log> [--quiet] [--seconds N]`), then the game with `RL_SESSION=<pipe>`. The channel
  alone: `tools/test_achievements_rl.c` (build line in the file). A PowerShell `NamedPipeServerStream` test server
  received nothing from the game: don't use it.
- Window shots in a run: `EOWRECOMP_HOST_INPUT=1400:shot:ts_1400,1500:shot:ts_1500,...` (files in `<data>/build/`). Test runs: `EOWRECOMP_HIDDEN=1`, `EOWRECOMP_NO_USER_INPUT=1`.

## Excluded achievements

Listed with the reason in `tools/achievements.csv` (rows without a condition): 14 Tri's level, 19 gliding time,
20 bed bridge, 29 all automatons, 30 outfits, 31 accessories, 34/35 Might Crystals, 40 fairy slots, 41 map fog,
43 own horse, 45/46 mango minigame, 48/49/50 dojo, 51/52 side quests, 53 pacifist, 54 no-damage boss, 55 cuccos,
56 cats, 57 bed in battle, 58 peaks. Movement / combat feats (19, 20, 53-58) need live actor state the save doesn't
keep; the others need save data not located yet.
