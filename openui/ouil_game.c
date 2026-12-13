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

/* ------------------------------------------------------------------ */
/* IRIS event detector + card builder (pure C99, no engine headers,   */
/* no heap allocation -- compiled standalone for the adapter tests    */
/* with -DOUIL_GAME_DETECTOR_ONLY; the engine bridge below is         */
/* excluded in that configuration).                                   */

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static const char *const ev_weapon_display[9] = {
    "FIST", "PISTOL", "SHOTGUN", "CHAINGUN", "ROCKET",
    "PLASMA", "BFG", "CHAINSAW", "SSG"
};
static const char *const ev_weapon_equip[9] = {
    "fist", "pistol", "shotgun", "chaingun", "rocket",
    "plasma", "bfg", "chainsaw", "ssg"
};
/* ammo index into state.ammo[4] per weapon (-1 = no ammo pool) and
 * the low-ammo threshold for that pool. */
static const int ev_weapon_ammo_idx[9] = {-1, 0, 1, 0, 3, 2, 2, -1, 1};
static const int ev_weapon_low_thr[9] = {0, 5, 2, 5, 1, 10, 10, 0, 2};
static const char *const ev_key_names[6] = {
    "BLUE KEY", "YELLOW KEY", "RED KEY",
    "BLUE SKULL", "YELLOW SKULL", "RED SKULL"
};

static void ev_copy(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    snprintf(dst, cap, "%s", src ? src : "");
}

static int ev_weapon_index_by_display(const char *name) {
    int i;
    if (!name) return -1;
    for (i = 0; i < 9; i++)
        if (strcmp(name, ev_weapon_display[i]) == 0) return i;
    return -1;
}

const char *OUIL_GameEventName(ouil_game_event_type_t type) {
    switch (type) {
        case OUIL_EV_LEVEL_START: return "LEVEL_START";
        case OUIL_EV_LOW_HEALTH: return "LOW_HEALTH";
        case OUIL_EV_LOW_AMMO: return "LOW_AMMO";
        case OUIL_EV_WEAPON_PICKUP: return "WEAPON_PICKUP";
        case OUIL_EV_KEY_PICKUP: return "KEY_PICKUP";
        case OUIL_EV_KILL_MILESTONE: return "KILL_MILESTONE";
        case OUIL_EV_FLANK: return "FLANK";
        default: return "NONE";
    }
}

int OUIL_GameBestBackup(const ouil_game_state_t *st,
                        char *display_buf, size_t display_cap,
                        char *equip_buf, size_t equip_cap) {
    static const int pref[7] = {2, 3, 5, 4, 6, 8, 1};
    int i;
    if (display_buf && display_cap) display_buf[0] = 0;
    if (equip_buf && equip_cap) equip_buf[0] = 0;
    if (!st || !st->in_level) return 0;
    for (i = 0; i < 7; i++) {
        int w = pref[i];
        int ai = ev_weapon_ammo_idx[w];
        if (w == st->ready_weapon) continue;
        if (!(st->weapons_owned & (1 << w))) continue;
        if (ai < 0) continue;
        if (st->ammo[ai] <= ev_weapon_low_thr[w]) continue;
        ev_copy(display_buf, display_cap, ev_weapon_display[w]);
        ev_copy(equip_buf, equip_cap, ev_weapon_equip[w]);
        return 1;
    }
    return 0;
}

/* --- detector state -------------------------------------------------- */

static ouil_game_state_t ev_prev;
static int ev_started;
static int ev_prev_in_level;
static int ev_cd_hp;
static int ev_cd_ammo;
static int ev_cd_flank;
static int ev_ms50_done;
static int ev_ms100_done;
static ouil_game_event_t ev_queue[8];
static int ev_queue_len;

void OUIL_GameResetEvents(void) {
    memset(&ev_prev, 0, sizeof(ev_prev));
    memset(ev_queue, 0, sizeof(ev_queue));
    ev_started = 0;
    ev_prev_in_level = 0;
    ev_cd_hp = 0;
    ev_cd_ammo = 0;
    ev_cd_flank = 0;
    ev_ms50_done = 0;
    ev_ms100_done = 0;
    ev_queue_len = 0;
}

static void ev_push(ouil_game_event_type_t type, const char *name,
                    const char *arg, int value, int aux) {
    ouil_game_event_t *e;
    if (ev_queue_len >= 8) return;
    e = &ev_queue[ev_queue_len++];
    memset(e, 0, sizeof(*e));
    e->type = type;
    ev_copy(e->name, sizeof(e->name), name);
    ev_copy(e->arg, sizeof(e->arg), arg);
    e->value = value;
    e->aux = aux;
}

static int ev_pop(ouil_game_event_t *ev_out) {
    if (ev_queue_len <= 0) {
        ev_out->type = OUIL_EV_NONE;
        return OUIL_EV_NONE;
    }
    *ev_out = ev_queue[0];
    memmove(ev_queue, ev_queue + 1,
            (size_t)(ev_queue_len - 1) * sizeof(ev_queue[0]));
    ev_queue_len--;
    return (int)ev_out->type;
}

static void ev_map_name(const ouil_game_state_t *st, char *buf, size_t cap) {
    if (st->doom1) snprintf(buf, cap, "E%dM%d", st->episode, st->map);
    else snprintf(buf, cap, "MAP%02d", st->map);
}

int OUIL_GamePollEvent(const ouil_game_state_t *cur,
                       ouil_game_event_t *ev_out) {
    int level_changed, suppress;
    if (!ev_out) return OUIL_EV_NONE;
    memset(ev_out, 0, sizeof(*ev_out));
    ev_out->type = OUIL_EV_NONE;
    if (!cur) return OUIL_EV_NONE;
    if (ev_cd_hp > 0) ev_cd_hp--;
    if (ev_cd_ammo > 0) ev_cd_ammo--;
    if (ev_cd_flank > 0) ev_cd_flank--;

    if (!cur->in_level) {
        ev_prev = *cur;
        ev_prev_in_level = 0;
        ev_started = 1;
        return ev_pop(ev_out);
    }

    level_changed = !ev_started || !ev_prev_in_level ||
                    cur->episode != ev_prev.episode ||
                    cur->map != ev_prev.map;
    /* On a level-change poll only LEVEL_START fires: the poll also
     * re-baselines weapons/cards/kills so carried-over inventory and
     * spawn stats never read as pickups or milestones. */
    suppress = level_changed;

    if (level_changed) {
        char mapname[16];
        ev_map_name(cur, mapname, sizeof(mapname));
        ev_push(OUIL_EV_LEVEL_START, mapname, "", cur->total_kills,
                cur->total_kills);
        ev_ms50_done = 0;
        ev_ms100_done = 0;
    }

    if (!suppress) {
        int i;
        /* FLANK (Milestone 4, checked first so it pops promptly):
         * an alerted living monster behind the player within 14m.
         * The engine scan pre-filters alerted (target != NULL) living
         * monsters into flank_*; the bearing/distance re-check here
         * keeps the pure detector honest for stub states too. */
        if (ev_cd_flank == 0 && cur->flank_count > 0 &&
            cur->flank_dist_m <= OUIL_FLANK_MAX_DIST_M &&
            (cur->flank_bearing >= OUIL_FLANK_MIN_BEARING ||
             cur->flank_bearing <= -OUIL_FLANK_MIN_BEARING)) {
            ev_push(OUIL_EV_FLANK, "FLANK", "enemy",
                    cur->flank_dist_m, cur->flank_bearing);
            ev_cd_flank = OUIL_EV_FLANK_COOLDOWN_TICS;
        }
        {
        int new_weapons = cur->weapons_owned & ~ev_prev.weapons_owned;
        for (i = 0; i < 9; i++) {
            if (new_weapons & (1 << i))
                ev_push(OUIL_EV_WEAPON_PICKUP, ev_weapon_display[i],
                        ev_weapon_equip[i], i, i);
        }
        for (i = 0; i < 6; i++) {
            if (cur->cards[i] && !ev_prev.cards[i])
                ev_push(OUIL_EV_KEY_PICKUP, ev_key_names[i], "exit",
                        i, cur->exit_target.found ? cur->exit_target.dist : 0);
        }
        /* damage taken and now below 40 (cooldown-gated) */
        if (cur->health < 40 && cur->health < ev_prev.health &&
            ev_cd_hp == 0) {
            ev_push(OUIL_EV_LOW_HEALTH, "LOW HEALTH", "medkit",
                    cur->health, cur->health);
            ev_cd_hp = OUIL_EV_COOLDOWN_TICS;
        }
        /* ready weapon's ammo dropped to/below its low threshold
         * while a backup weapon with ammo is owned (cooldown-gated) */
        {
            int rw = cur->ready_weapon;
            if (rw >= 0 && rw < 9 && rw == ev_prev.ready_weapon) {
                int ai = ev_weapon_ammo_idx[rw];
                if (ai >= 0 && ev_cd_ammo == 0 &&
                    ev_prev.ammo[ai] > cur->ammo[ai] &&
                    cur->ammo[ai] <= ev_weapon_low_thr[rw]) {
                    char disp[24], equip[24];
                    if (OUIL_GameBestBackup(cur, disp, sizeof(disp),
                                            equip, sizeof(equip))) {
                        ev_push(OUIL_EV_LOW_AMMO, disp, equip,
                                cur->ammo[ai], rw);
                        ev_cd_ammo = OUIL_EV_COOLDOWN_TICS;
                    }
                }
            }
        }
        /* kill milestones: crossing 50% then 100% of total_kills */
        if (cur->total_kills > 0) {
            if (!ev_ms100_done && cur->kills >= cur->total_kills &&
                ev_prev.kills < cur->total_kills) {
                ev_push(OUIL_EV_KILL_MILESTONE, "RECON", "exit",
                        cur->kills, cur->total_kills);
                ev_ms100_done = 1;
                ev_ms50_done = 1;
            } else if (!ev_ms50_done &&
                       ev_prev.kills * 2 < cur->total_kills &&
                       cur->kills * 2 >= cur->total_kills) {
                ev_push(OUIL_EV_KILL_MILESTONE, "RECON", "exit",
                        cur->kills, cur->total_kills);
                ev_ms50_done = 1;
            }
        }
        }
    }

    ev_prev = *cur;
    ev_prev_in_level = 1;
    ev_started = 1;
    return ev_pop(ev_out);
}

/* --- IRIS card builder ----------------------------------------------- */

static void card_put(char *buf, size_t cap, size_t *len,
                     const char *fmt, ...) {
    va_list ap;
    int n;
    if (*len >= cap) return;
    va_start(ap, fmt);
    n = vsnprintf(buf + *len, cap - *len, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= cap - *len) *len = cap - 1;
    else *len += (size_t)n;
}

static void card_equip_label(char *buf, size_t cap, const char *display) {
    snprintf(buf, cap, "[F] EQUIP %s", display);
    if ((int)strlen(buf) > 17) /* 18-char budget incl. tight offset */
        snprintf(buf, cap, "[F] USE %s", display);
}

int OUIL_GameBuildEventCard(const ouil_game_event_t *ev,
                            const ouil_game_state_t *st_in,
                            char *buf, size_t cap) {
    ouil_game_state_t local_st;
    const ouil_game_state_t *st = st_in;
    ouil_game_event_t local_ev;
    char badge[24], color[12], l1[40], l2[40], btn[32], actline[96];
    char mapname[16];
    int has_l2 = 0;
    size_t len = 0;
    if (!buf || cap < 2) return 0;
    buf[0] = 0;
    if (!st) { memset(&local_st, 0, sizeof(local_st)); st = &local_st; }
    if (!ev) {
        memset(&local_ev, 0, sizeof(local_ev));
        local_ev.type = OUIL_EV_KILL_MILESTONE;
        ev = &local_ev;
    }
    ev_map_name(st, mapname, sizeof(mapname));
    badge[0] = color[0] = l1[0] = l2[0] = btn[0] = actline[0] = 0;

    switch (ev->type) {
        case OUIL_EV_FLANK: {
            /* compact crimson strip: "BEHIND 8m <<" (arrow side by
             * bearing sign); the button tracks the hostile */
            int dist = ev->value > 0 ? ev->value : st->flank_dist_m;
            int bearing = ev->aux != 0 ? ev->aux : st->flank_bearing;
            ev_copy(badge, sizeof(badge), "FLANK");
            ev_copy(color, sizeof(color), "red");
            snprintf(l1, sizeof(l1), "BEHIND %dm %s", dist,
                     bearing >= 0 ? ">>" : "<<");
            ev_copy(btn, sizeof(btn), "[F] TRACK");
            snprintf(actline, sizeof(actline),
                     "@TrackTarget(\"enemy\")");
            break;
        }
        case OUIL_EV_LEVEL_START:
            ev_copy(badge, sizeof(badge), "SECTOR BRIEF");
            ev_copy(color, sizeof(color), "gold");
            if (st->exit_target.found)
                snprintf(l1, sizeof(l1), "%d FOES EXIT %dm",
                         st->total_kills, st->exit_target.dist);
            else
                snprintf(l1, sizeof(l1), "%d FOES EXIT ?m",
                         st->total_kills);
            ev_copy(btn, sizeof(btn), "[F] TRACK EXIT");
            snprintf(actline, sizeof(actline),
                     "@TrackTarget(\"exit\")");
            break;
        case OUIL_EV_LOW_HEALTH:
            ev_copy(badge, sizeof(badge), "TRIAGE");
            ev_copy(color, sizeof(color), "red");
            if (st->nearest_medkit.found)
                snprintf(l1, sizeof(l1), "HP %d%% MEDKIT %dm",
                         st->health, st->nearest_medkit.dist);
            else
                snprintf(l1, sizeof(l1), "HP %d%% NO MEDKIT",
                         st->health);
            ev_copy(btn, sizeof(btn), "[F] TRACK MEDKIT");
            snprintf(actline, sizeof(actline),
                     "@TrackTarget(\"medkit\")");
            break;
        case OUIL_EV_LOW_AMMO: {
            char disp[24], equip[24];
            const char *d = ev->name;
            const char *eq = ev->arg;
            ev_copy(badge, sizeof(badge), "LOW AMMO");
            ev_copy(color, sizeof(color), "gold");
            if (!d || !d[0]) {
                if (OUIL_GameBestBackup(st, disp, sizeof(disp), equip,
                                        sizeof(equip))) {
                    d = disp; eq = equip;
                } else { d = "PISTOL"; eq = "pistol"; }
            }
            if (!eq || !eq[0]) {
                int wi = ev_weapon_index_by_display(d);
                eq = wi >= 0 ? ev_weapon_equip[wi] : "pistol";
            }
            snprintf(l1, sizeof(l1), "BACKUP %s", d);
            card_equip_label(btn, sizeof(btn), d);
            snprintf(actline, sizeof(actline),
                     "@EquipWeapon(\"%s\")", eq);
            break;
        }
        case OUIL_EV_WEAPON_PICKUP: {
            const char *d = ev->name[0] ? ev->name : "WEAPON";
            const char *eq = ev->arg;
            int wi;
            ev_copy(badge, sizeof(badge), "WEAPON READY");
            ev_copy(color, sizeof(color), "green");
            snprintf(l1, sizeof(l1), "%s ACQUIRED", d);
            if (!eq || !eq[0]) {
                wi = ev_weapon_index_by_display(d);
                eq = wi >= 0 ? ev_weapon_equip[wi] : "pistol";
            }
            card_equip_label(btn, sizeof(btn), d);
            snprintf(actline, sizeof(actline),
                     "@EquipWeapon(\"%s\")", eq);
            break;
        }
        case OUIL_EV_KEY_PICKUP: {
            const char *d = ev->name[0] ? ev->name : "KEY";
            char tmp[48];
            ev_copy(badge, sizeof(badge), "KEY ACQUIRED");
            ev_copy(color, sizeof(color), "gold");
            if (st->exit_target.found)
                snprintf(tmp, sizeof(tmp), "%s EXIT %dm", d,
                         st->exit_target.dist);
            else
                snprintf(tmp, sizeof(tmp), "%s EXIT ?m", d);
            if ((int)strlen(tmp) <= 18) {
                ev_copy(l1, sizeof(l1), tmp);
            } else if (st->exit_target.found) {
                /* long key name: keep name + distance on one line */
                snprintf(l1, sizeof(l1), "%s %dm", d,
                         st->exit_target.dist);
            } else {
                ev_copy(l1, sizeof(l1), d);
            }
            ev_copy(btn, sizeof(btn), "[F] TRACK EXIT");
            snprintf(actline, sizeof(actline),
                     "@TrackTarget(\"exit\")");
            break;
        }
        case OUIL_EV_KILL_MILESTONE:
        default:
            ev_copy(badge, sizeof(badge), "RECON");
            ev_copy(color, sizeof(color), "green");
            snprintf(l1, sizeof(l1), "KILLS %d/%d", st->kills,
                     st->total_kills);
            ev_copy(btn, sizeof(btn), "[F] TRACK EXIT");
            snprintf(actline, sizeof(actline),
                     "@TrackTarget(\"exit\")");
            break;
    }

    card_put(buf, cap, &len,
             "// IRIS tactical HUD card. Press F for the primary action.\n"
             "// Backtick dismisses; the card auto-dismisses shortly.\n");
    card_put(buf, cap, &len, "$game_hp = %d\n", st->health);
    card_put(buf, cap, &len, "$game_armor = %d\n", st->armor);
    card_put(buf, cap, &len, "$game_map = \"%s\"\n", mapname);
    card_put(buf, cap, &len, "$game_weapon = \"%s\"\n",
             (st->ready_weapon >= 0 && st->ready_weapon < 9)
                 ? ev_weapon_display[st->ready_weapon] : "PISTOL");
    card_put(buf, cap, &len, "$game_kills = %d\n", st->kills);
    card_put(buf, cap, &len, "$game_total_kills = %d\n",
             st->total_kills);
    card_put(buf, cap, &len, "$game_enemies = %d\n", st->enemies_alive);
    card_put(buf, cap, &len, "$game_exit_dist = %d\n",
             st->exit_target.found ? st->exit_target.dist : 0);
    card_put(buf, cap, &len, "$game_medkit_dist = %d\n",
             st->nearest_medkit.found ? st->nearest_medkit.dist : 0);
    card_put(buf, cap, &len, "$game_flank_dist = %d\n",
             st->flank_count > 0 ? st->flank_dist_m : 0);
    card_put(buf, cap, &len, "$game_enemy_dist = %d\n",
             st->nearest_enemy.found ? st->nearest_enemy.dist : 0);
    if (has_l2) {
        card_put(buf, cap, &len,
                 "root = Stack([badge, line1, line2, act])\n");
        card_put(buf, cap, &len, "line2 = Text(\"%s\")\n", l2);
    } else {
        card_put(buf, cap, &len, "root = Stack([badge, line1, act])\n");
    }
    card_put(buf, cap, &len, "badge = Tag(\"%s\", \"%s\")\n", badge, color);
    card_put(buf, cap, &len, "line1 = Text(\"%s\")\n", l1);
    card_put(buf, cap, &len, "act = Button(\"%s\", %s, \"primary\")\n",
             btn, actline);
    buf[len < cap ? len : cap - 1] = 0;
    return (int)len;
}

#ifndef OUIL_GAME_DETECTOR_ONLY
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "d_player.h"
#include "doomstat.h"
#include "p_local.h"
#include "p_mobj.h"
#include "p_tick.h"
#include "r_draw.h"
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

/* Threat radar toggle (default ON); flipped by @ToggleRadar / 'R'
 * through OUIL_GameExec and mirrored into every state snapshot. */
static int radar_on_flag = 1;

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

static int is_ammo_sprite(spritenum_t sprite) {
    switch (sprite) {
        case SPR_CLIP: case SPR_AMMO: case SPR_ROCK: case SPR_BROK:
        case SPR_CELL: case SPR_CELP: case SPR_SHEL: case SPR_SBOX:
        case SPR_BPAK: case SPR_MGUN: case SPR_CSAW: case SPR_LAUN:
        case SPR_PLAS: case SPR_SHOT: case SPR_SGN2:
            return 1;
        default:
            return 0;
    }
}

/* Insert a blip keeping the OUIL_MAX_BLIPS nearest (by squared
 * distance), nearest first. Bounded work per call. */
static void blip_insert(ouil_game_blip_t *cand, double *cand_d2, int *ncand,
                        int kind, int dist_m, int bearing, int alert,
                        double d2) {
    int i = *ncand;
    if (i >= OUIL_MAX_BLIPS && d2 >= cand_d2[OUIL_MAX_BLIPS - 1]) return;
    if (i >= OUIL_MAX_BLIPS) i = OUIL_MAX_BLIPS - 1;
    while (i > 0 && cand_d2[i - 1] > d2) {
        cand[i] = cand[i - 1];
        cand_d2[i] = cand_d2[i - 1];
        i--;
    }
    cand[i].kind = kind;
    cand[i].dist_m = dist_m;
    cand[i].bearing = bearing;
    cand[i].alert = alert;
    cand_d2[i] = d2;
    if (*ncand < OUIL_MAX_BLIPS) (*ncand)++;
}

static void scan_now(ouil_game_state_t *out) {
    player_t *pl;
    mobj_t *player_mo;
    double px, py, player_deg;
    thinker_t *th;
    int i;
    ouil_game_blip_t cand[OUIL_MAX_BLIPS];
    double cand_d2[OUIL_MAX_BLIPS];
    int ncand;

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
    out->radar_on = radar_on_flag;

    px = (double)player_mo->x / 65536.0;
    py = (double)player_mo->y / 65536.0;
    player_deg = (double)player_mo->angle * 360.0 / 4294967296.0;

    /* radar candidates (declared with the locals above) reset here */
    ncand = 0;

    {
        double best_key = 1e30, best_med = 1e30, best_enemy = 1e30;
        double best_flank = 1e30;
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
            {
                int bkind = -1, alert = 0;
                if ((mo->flags & MF_COUNTKILL) && mo->health > 0) {
                    bkind = OUIL_BLIP_MONSTER;
                    alert = mo->target != NULL;
                } else if (is_key_sprite(mo->sprite)) {
                    bkind = OUIL_BLIP_KEY;
                } else if (mo->sprite == SPR_MEDI || mo->sprite == SPR_STIM) {
                    bkind = OUIL_BLIP_MEDKIT;
                } else if (is_ammo_sprite(mo->sprite)) {
                    bkind = OUIL_BLIP_AMMO;
                }
                if (bkind >= 0) {
                    int dist_m = (int)(sqrt(d2) / 32.0 + 0.5);
                    if (dist_m <= OUIL_RADAR_RANGE_M) {
                        int brg = wrap_bearing(player_deg,
                            atan2(ty - py, tx - px) * 180.0 / 3.14159265358979);
                        blip_insert(cand, cand_d2, &ncand, bkind, dist_m,
                                    brg, alert, d2);
                        if (bkind == OUIL_BLIP_MONSTER && alert &&
                            (brg >= OUIL_FLANK_MIN_BEARING ||
                             brg <= -OUIL_FLANK_MIN_BEARING) &&
                            dist_m <= OUIL_FLANK_MAX_DIST_M) {
                            out->flank_count++;
                            if (d2 < best_flank) {
                                best_flank = d2;
                                out->flank_dist_m = dist_m;
                                out->flank_bearing = brg;
                            }
                        }
                    }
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
        if (out->exit_target.found &&
            out->exit_target.dist <= OUIL_RADAR_RANGE_M) {
            blip_insert(cand, cand_d2, &ncand, OUIL_BLIP_KEY,
                        out->exit_target.dist, out->exit_target.bearing_deg,
                        0, best);
        }
    }

    out->nearby_count = ncand;
    for (i = 0; i < ncand; i++) out->nearby[i] = cand[i];
    out->nearest_enemy_m = out->nearest_enemy.found ? out->nearest_enemy.dist : 0;
    out->nearest_enemy_bearing = out->nearest_enemy.found
                                     ? out->nearest_enemy.bearing_deg
                                     : 0;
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
    if (strcmp(action, "ToggleRadar") == 0) {
        radar_on_flag = !radar_on_flag;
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
     * argument is the supported way to force the full refresh.)
     * R_FillBackScreen also repaints the static marble border, so
     * a dismissed IRIS card never leaves residue on the border at
     * any screenblocks setting (the 3D viewport itself is fully
     * repainted by the next R_RenderPlayerView). */
    if (gamestate == GS_LEVEL) {
        R_FillBackScreen();
        ST_Drawer(false, true);
    }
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

#endif /* OUIL_GAME_DETECTOR_ONLY */
