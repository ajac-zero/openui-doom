/*
 * ouil_game.h -- clean engine telemetry/action interface for the
 * Tactical Visor (Milestone 2).
 *
 * This header is the ONLY game-state contract shared between the
 * engine-independent adapter (ouil_doom.c) and the engine bridge
 * (ouil_game.c, compiled inside Chocolate Doom's `doom` library
 * from src/doom/ouil_game.c after scripts/build.sh copies it there).
 * No DOOM types leak through here: plain C99 ints/chars only, so the
 * adapter tests can stub this interface without the engine.
 *
 * Licence: GPL-3.0-or-later (see LICENSE).
 */
#ifndef OUIL_GAME_H
#define OUIL_GAME_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One spatial target (exit / key / medkit / enemy).
 * found: 1 when a matching thing exists in the current level.
 * dist: distance in metres (map units / 32, rounded).
 * bearing_deg: relative to the player's facing angle, -180..+180;
 *   0 is straight ahead, negative is to the left, positive right.
 * label: short display name (key colour, e.g. "BLUE KEY"; "" for
 *   exit/medkit/enemy). */
typedef struct {
    int found;
    int dist;
    int bearing_deg;
    char label[24];
} ouil_game_target_t;

/* Snapshot of live gameplay state. ammo/maxammo are indexed by the
 * engine ammunition order: 0 bullets (clip), 1 shells, 2 cells,
 * 3 rockets. cards are indexed 0..5: blue, yellow, red card,
 * blue, yellow, red skull. weapons_owned is a bitmask whose bit N
 * is weapontype_t N (0 fist, 1 pistol, 2 shotgun, 3 chaingun,
 * 4 rocket launcher, 5 plasma, 6 bfg, 7 chainsaw, 8 super shotgun).
 * ready_weapon is a weapontype_t value (same numbering). */
typedef struct {
    int in_level;
    int episode;
    int map;
    int health;
    int armor;
    int ready_weapon;
    int weapons_owned;
    int ammo[4];
    int maxammo[4];
    int cards[6];
    int doom1;            /* 1 = Doom 1 mission (E#M#), 0 = MAP## */
    int kills;
    int total_kills;
    int enemies_alive;
    ouil_game_target_t exit_target;
    ouil_game_target_t nearest_key;
    ouil_game_target_t nearest_medkit;
    ouil_game_target_t nearest_enemy;
} ouil_game_state_t;

/* Fill *out with the current snapshot. Zero heap allocation; the
 * scan is bounded by the thinker/line lists and is cheap enough to
 * call on demand (the bridge caches a scan for a few tics).
 * Returns 1 when in_level (out is fully valid), 0 otherwise
 * (out is zeroed). */
int OUIL_GameSample(ouil_game_state_t *out);

/* Execute a gameplay action from the visor.
 *   EquipWeapon  arg in {"fist","pistol","shotgun","chaingun",
 *                "rocket","plasma","bfg","chainsaw","ssg"}:
 *                validates ownership, sets pendingweapon.
 *                1 = switched/requested, 0 = unowned/invalid.
 *   TrackTarget  arg in {"exit","key","medkit","enemy","none"}:
 *                sets the active HUD waypoint target. 1 if valid.
 *   ToggleAutomap: toggles the automap cleanly. 1.
 *   CloseVisor:  returns sentinel 2; the adapter closes the visor.
 * Unknown actions/args return 0. */
int OUIL_GameExec(const char *action, const char *arg);

/* Repaint the DOOM status bar (ST_Drawer) when in a level, so
 * closing the visor never leaves a partially drawn HUD. */
void OUIL_GameRefreshHUD(void);

/* If a waypoint target is active (TrackTarget) and found in the
 * current level, populate label (e.g. "EXIT", "BLUE KEY",
 * "MEDKIT", "HOSTILE"), *dist_out (metres) and *bearing_deg_out
 * (live, -180..+180) and return 1. Otherwise return 0. */
int OUIL_GameGetTracked(char *label_buf, size_t cap,
                        int *dist_out, int *bearing_deg_out);

/* Compass arrow for a bearing: "<<<" far left, "<" left, "^"
 * ahead, ">" right, ">>>" far right. Pure helper (also stubbed
 * for the adapter tests via the same rule in ouil_doom.c). */
const char *OUIL_GameCompassArrow(int bearing_deg);

/* --- IRIS gameplay event detector (Milestone 3) ---------------------
 * Pure state-diffing detector: no engine types, no heap allocation.
 * OUIL_GamePollEvent compares *cur against the previous polled
 * snapshot and returns the next queued event (one per call; call it
 * once per tic and drain leftovers on later tics). Returns
 * OUIL_EV_NONE when nothing fired. Cooldowns (in polls/tics) keep
 * LOW_HEALTH / LOW_AMMO from spamming while a condition persists.
 * Reset with OUIL_GameResetEvents (tests / new game). */
typedef enum {
    OUIL_EV_NONE = 0,
    OUIL_EV_LEVEL_START,
    OUIL_EV_LOW_HEALTH,
    OUIL_EV_LOW_AMMO,
    OUIL_EV_WEAPON_PICKUP,
    OUIL_EV_KEY_PICKUP,
    OUIL_EV_KILL_MILESTONE
} ouil_game_event_type_t;

#define OUIL_EV_COOLDOWN_TICS 175 /* ~5 s at 35 tics/s */

typedef struct {
    ouil_game_event_type_t type;
    char name[24]; /* display: weapon ("SHOTGUN"), key ("BLUE KEY"),
                      backup weapon for LOW_AMMO, map for LEVEL_START */
    char arg[24];  /* machine arg: equip name ("shotgun") for weapon /
                      low-ammo events, track target where relevant */
    int value;     /* health / ammo / kills depending on type */
    int aux;       /* total_kills (milestone) / ready weapon (low ammo) */
} ouil_game_event_t;

int OUIL_GamePollEvent(const ouil_game_state_t *cur,
                       ouil_game_event_t *ev_out);
void OUIL_GameResetEvents(void);
const char *OUIL_GameEventName(ouil_game_event_type_t type);

/* Best owned backup weapon (not the ready one) with usable ammo,
 * written as display ("SHOTGUN") and equip ("shotgun") names.
 * Preference order: shotgun, chaingun, plasma, rocket, bfg, ssg,
 * pistol. Returns 1 when a backup exists. Pure helper. */
int OUIL_GameBestBackup(const ouil_game_state_t *st,
                        char *display_buf, size_t display_cap,
                        char *equip_buf, size_t equip_cap);

/* Build a compact spec-valid OpenUI Lang IRIS card for an event as
 * NUL-terminated text in buf (the adapter streams it into ouil_t at
 * ~2400 B/s). Every text/button line fits the 150x74 HUD with no
 * wrapping or clipping. Returns bytes written (excluding NUL). */
int OUIL_GameBuildEventCard(const ouil_game_event_t *ev,
                            const ouil_game_state_t *st,
                            char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* OUIL_GAME_H */
