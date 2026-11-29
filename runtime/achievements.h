// Achievements read from the game's save data (achievements.c), reported to RecompLauncher (achievements_rl.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void achievements_frame(uint64_t frame);  // once per presented frame (the renderer)
// a save file read or written by the game (runtime/services/fs.c): guest = the game's buffer
void achievements_save_io(const char *path, uint64_t guest, uint64_t size, bool write);

// the F1 menu's Achievements tab (runtime/ui/menu.mm)
typedef struct {
    uint32_t id;
    const char *title, *description;
    int points;
    bool tracked;      // this copy of the game has everything the condition reads
    int64_t unlocked;  // Unix time, 0 = locked
} AchInfo;
int achievements_count(void);
bool achievements_get(int i, AchInfo *out);
// the unlock toast to draw (each achievement unlocked, in turn, for a few seconds; age: seconds it has shown). False
// when there's none, or when RecompLauncher shows the toasts itself ("quiet").
bool achievements_toast(AchInfo *out, float *age);

// ---- achievements_rl.c: RecompLauncher's channel (RL_SESSION). Without RL_SESSION every call does nothing.
void rl_init(const char *game);  // (game: RecompLauncher's id; the version is TriRod's)
bool rl_connected(void);  // started by RecompLauncher (and the channel is open)
bool rl_quiet(void);      // the launcher shows the toasts: hide the game's own
void rl_poll(void);       // read what the launcher sent (once per frame)
void rl_event(const char *name, uint64_t frame);
void rl_save_loaded(uint64_t frame);
void rl_casual(const char *reason);

#ifdef __cplusplus
}
#endif
