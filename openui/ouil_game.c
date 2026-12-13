/*
 * ouil_game.c -- engine telemetry/action bridge for the Tactical
 * Visor. Compiled inside Chocolate Doom's `doom` library (copied
 * to src/doom/ouil_game.c by scripts/build.sh), so this file —
 * and only this file — includes DOOM engine headers and touches
 * engine globals. The shared contract is ouil_game.h.
 *
 * Licence: GPL-3.0-or-later.
 */
#include "ouil_game.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "d_player.h"
#include "doomstat.h"
#include "p_local.h"
#include "p_mobj.h"
#include "p_tick.h"
#include "r_main.h"
#include "r_state.h"
#include "st_stuff.h"
#include "am_map.h"

/* AM_Start is defined in am_map.c but not declared in am_map.h. */
extern void AM_Start(void);

/* ------------------------------------------------------------------ */
/* tracked waypoint target                                             */

enum {
    OUIL_TRACK_NONE = 0,
    OUIL_TRACK_EXIT,
    OUIL_TRACK_KEY,
    OUIL_TRACK_MEDKIT,
    OUIL_TRACK_ENEMY
};

static int tracked_kind = OUIL_TRACK_NONE;

/* scan cache: recompute at most every OUIL_SCAN_TICS tics */
#define OUIL_SCAN_TICS 4
static ouil_game_state_t scan_cache;
static int scan_cache_tic = -1000000;
static int scan_cache_valid;

const char *OUIL_GameCompassArrow(int bearing_deg) {
    if (bearing_deg <= -60) return "<<<";
    if (bearing_deg < -15) return "<";
    if (bearing_deg <= 15) return "^";
    if (bearing_deg <= 60) return ">";
    return ">>>";
}

static int wrap_bearing(double player_deg, double target_deg) {
    /* Doom angles grow counter-clockwise on the map (turning left),
     * so a target to the player's left has delta > 0; the visor
     * convention is negative = left, positive = right. */
    double delta = target_deg - player_deg;
    double bearing;
    while (delta > 180.0) delta -= 360.0;
    while (delta <= -180.0) delta += 360.0;
    bearing = -delta;
    if (bearing <= -180.0) bearing += 360.0;
    return (int)(bearing + (bearing >= 0 ? 0.5 : -0.5));
}

static void fill_target(ouil_game_target_t *t, double px, double py,
                        double player_deg, double tx, double ty) {
    double dx = tx - px, dy = ty - py;
    t->found = 1;
    t->dist = (int)(sqrt(dx * dx + dy * dy) / 32.0 + 0.5);
    t->bearing_deg = wrap_bearing(player_deg, atan2(dy, dx) * 180.0 / 3.14159265358979);
}

static const char *key_label_for_sprite(spritenum_t sprite) {
    switch (sprite) {
        case SPR_BKEY: return "BLUE KEY";
        case SPR_YKEY: return "YELLOW KEY";
        case SPR_RKEY: return "RED KEY";
        case SPR_BSKU: return "BLUE SKULL";
        case SPR_YSKU: return "YELLOW SKULL";
        case SPR_RSKU: return "RED SKULL";
        default: return "";
    }
}

static int is_key_sprite(spritenum_t sprite) {
    return sprite == SPR_BKEY || sprite == SPR_YKEY || sprite == SPR_RKEY ||
           sprite == SPR_BSKU || sprite == SPR_YSKU || sprite == SPR_RSKU;
}

static int is_exit_special(short special) {
    return special == 11 || special == 51 || special == 52 || special == 124;
}

static void scan_now(ouil_game_state_t *out) {
    player_t *pl;
    mobj_t *player_mo;
    double px, py, player_deg;
    thinker_t *th;
    int i;

    memset(out, 0, sizeof(*out));
    if (gamestate != GS_LEVEL) return;
    pl = &players[consoleplayer];
    player_mo = pl->mo;
    if (!player_mo) return;

    out->in_level = 1;
    out->doom1 = (logical_gamemission == doom) ? 1 : 0;
    out->episode = gameepisode;
    out->map = gamemap;
    out->health = player_mo->health;
    out->armor = pl->armorpoints;
    out->ready_weapon = (int)pl->readyweapon;
    for (i = 0; i < NUMWEAPONS; i++)
        if (pl->weaponowned[i]) out->weapons_owned |= (1 << i);
    for (i = 0; i < NUMAMMO && i < 4; i++) {
        out->ammo[i] = pl->ammo[i];
        out->maxammo[i] = pl->maxammo[i];
    }
    for (i = 0; i < NUMCARDS && i < 6; i++)
        out->cards[i] = pl->cards[i] ? 1 : 0;
    out->kills = pl->killcount;
    out->total_kills = totalkills;
    out->enemies_alive = 0;

    px = (double)player_mo->x / 65536.0;
    py = (double)player_mo->y / 65536.0;
    player_deg = (double)player_mo->angle * 360.0 / 4294967296.0;

    {
        double best_key = 1e30, best_med = 1e30, best_enemy = 1e30;
        for (th = thinkercap.next; th != &thinkercap; th = th->next) {
            mobj_t *mo;
            double tx, ty, d2;
            if (th->function.acp1 != (actionf_p1)P_MobjThinker) continue;
            mo = (mobj_t *)th;
            tx = (double)mo->x / 65536.0;
            ty = (double)mo->y / 65536.0;
            d2 = (tx - px) * (tx - px) + (ty - py) * (ty - py);

            if (is_key_sprite(mo->sprite) && d2 < best_key) {
                best_key = d2;
                fill_target(&out->nearest_key, px, py, player_deg, tx, ty);
                strncpy(out->nearest_key.label,
                        key_label_for_sprite(mo->sprite),
                        sizeof(out->nearest_key.label) - 1);
            }
            if ((mo->sprite == SPR_MEDI || mo->sprite == SPR_STIM) &&
                d2 < best_med) {
                best_med = d2;
                fill_target(&out->nearest_medkit, px, py, player_deg, tx, ty);
            }
            if ((mo->flags & MF_COUNTKILL) && mo->health > 0) {
                out->enemies_alive++;
                if (d2 < best_enemy) {
                    best_enemy = d2;
                    fill_target(&out->nearest_enemy, px, py, player_deg,
                                tx, ty);
                }
            }
        }
    }

    /* nearest exit: midpoint of the closest exit linedef */
    {
        double best = 1e30;
        int li;
        for (li = 0; li < numlines; li++) {
            line_t *ln = &lines[li];
            double mx, my, d2;
            if (!is_exit_special(ln->special)) continue;
            if (!ln->v1 || !ln->v2) continue;
            mx = ((double)ln->v1->x + (double)ln->v2->x) * 0.5 / 65536.0;
            my = ((double)ln->v1->y + (double)ln->v2->y) * 0.5 / 65536.0;
            d2 = (mx - px) * (mx - px) + (my - py) * (my - py);
            if (d2 < best) {
                best = d2;
                fill_target(&out->exit_target, px, py, player_deg, mx, my);
            }
        }
    }
}

int OUIL_GameSample(ouil_game_state_t *out) {
    if (!out) return 0;
    if (scan_cache_valid && abs(leveltime - scan_cache_tic) < OUIL_SCAN_TICS &&
        gamestate == GS_LEVEL) {
        *out = scan_cache;
        return out->in_level;
    }
    scan_now(&scan_cache);
    scan_cache_tic = leveltime;
    scan_cache_valid = 1;
    *out = scan_cache;
    return scan_cache.in_level;
}

/* ------------------------------------------------------------------ */
/* actions                                                             */

static int weapon_for_name(const char *arg, weapontype_t *out) {
    static const struct { const char *name; weapontype_t wp; } map[] = {
        {"fist", wp_fist},       {"pistol", wp_pistol},
        {"shotgun", wp_shotgun}, {"chaingun", wp_chaingun},
        {"rocket", wp_missile},  {"missile", wp_missile},
        {"plasma", wp_plasma},   {"bfg", wp_bfg},
        {"chainsaw", wp_chainsaw},
        {"ssg", wp_supershotgun},{"supershotgun", wp_supershotgun},
    };
    size_t i;
    if (!arg) return 0;
    for (i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (strcmp(arg, map[i].name) == 0) { *out = map[i].wp; return 1; }
    }
    return 0;
}

int OUIL_GameExec(const char *action, const char *arg) {
    if (!action) return 0;
    if (strcmp(action, "EquipWeapon") == 0) {
        weapontype_t wp;
        player_t *pl;
        if (!weapon_for_name(arg, &wp)) return 0;
        pl = &players[consoleplayer];
        if (!pl->weaponowned[wp]) return 0;
        pl->pendingweapon = wp;
        return 1;
    }
    if (strcmp(action, "TrackTarget") == 0) {
        if (!arg) return 0;
        if (strcmp(arg, "exit") == 0) tracked_kind = OUIL_TRACK_EXIT;
        else if (strcmp(arg, "key") == 0) tracked_kind = OUIL_TRACK_KEY;
        else if (strcmp(arg, "medkit") == 0) tracked_kind = OUIL_TRACK_MEDKIT;
        else if (strcmp(arg, "enemy") == 0) tracked_kind = OUIL_TRACK_ENEMY;
        else if (strcmp(arg, "none") == 0) tracked_kind = OUIL_TRACK_NONE;
        else return 0;
        scan_cache_valid = 0; /* next sample is fresh */
        return 1;
    }
    if (strcmp(action, "ToggleAutomap") == 0) {
        if (automapactive) AM_Stop();
        else AM_Start();
        return 1;
    }
    if (strcmp(action, "CloseVisor") == 0) {
        return 2; /* sentinel: the adapter closes the visor */
    }
    return 0;
}

void OUIL_GameRefreshHUD(void) {
    /* refresh=true makes ST_Drawer set st_firsttime and run a
     * full ST_doRefresh (background, face, arms, ammo panel), so
     * the entire status bar is intact after the visor closes.
     * (st_firsttime itself is static to st_stuff.c; the refresh
     * argument is the supported way to force the full refresh.) */
    if (gamestate == GS_LEVEL) ST_Drawer(false, true);
}

int OUIL_GameGetTracked(char *label_buf, size_t cap,
                        int *dist_out, int *bearing_deg_out) {
    ouil_game_state_t st;
    const ouil_game_target_t *t = NULL;
    const char *label = "";
    if (tracked_kind == OUIL_TRACK_NONE) return 0;
    if (!OUIL_GameSample(&st) || !st.in_level) return 0;
    switch (tracked_kind) {
        case OUIL_TRACK_EXIT: t = &st.exit_target; label = "EXIT"; break;
        case OUIL_TRACK_KEY:
            t = &st.nearest_key;
            label = t->label[0] ? t->label : "KEY";
            break;
        case OUIL_TRACK_MEDKIT: t = &st.nearest_medkit; label = "MEDKIT"; break;
        case OUIL_TRACK_ENEMY: t = &st.nearest_enemy; label = "HOSTILE"; break;
        default: return 0;
    }
    if (!t || !t->found) return 0;
    if (label_buf && cap) {
        strncpy(label_buf, label, cap - 1);
        label_buf[cap - 1] = 0;
    }
    if (dist_out) *dist_out = t->dist;
    if (bearing_deg_out) *bearing_deg_out = t->bearing_deg;
    return 1;
}
