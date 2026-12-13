/*
 * ouil_doom.c -- Chocolate Doom (GPL) adapter for the OpenUI client.
 *
 * The overlay renders directly into Doom's paletted software
 * framebuffer (I_VideoBuffer) from I_FinishUpdate, before the blit
 * to the presentation texture. Input is intercepted in the SDL event
 * pump: while the overlay is open every keyboard/mouse event is
 * consumed by the UI and the game receives nothing; closing it
 * restores the normal Doom input path untouched.
 *
 * Parameters (parsed with Doom's own M_CheckParm):
 *   -openui <file>        offline timed replay of a program file
 *                         (labelled REPLAY on screen, never as live)
 *   -openui-live          nonblocking stdin/pipe as the live stream
 *   -openui-stdin         alias for -openui-live
 *   -openui-rate <n>      replay bytes per tic (default 24)
 *   -openui-shot <dir>    write PPM frames for the auto script
 *   -openui-auto          deterministic demo+evidence script
 *   -openui-telemetry-out <path>
 *                         JSON gameplay snapshot written on visor
 *                         open, at in-level startup, and per event
 *   -openui-events-out <path>
 *                         NDJSON gameplay events (IRIS detector)
 *   -openui-hud           IRIS non-blocking corner HUD (default)
 *   -openui-modal         blocking modal visor (tokyo demo)
 *   -openui-quit-after <s> quit after s seconds (auto runs / CI)
 *   -openui-record-rgb <path.rgb>
 *                         append every presented 320x200 frame as
 *                         RGB24 (PLAYPAL-resolved) to <path.rgb>,
 *                         recorded right after HUD compositing in
 *                         OUIL_CaptureQueued (Milestone 5 video)
 *   -openui-showcase      scripted ~42 s E1M1 gameplay drive
 *                         (1470 tics: real synthetic movement /
 *                         turning / firing through the engine event
 *                         queue, voice-card + FLANK + radar beats);
 *                         quits cleanly at the end
 * HUD hotkeys: F/F9 primary action, R threat radar, grave
 * dismiss/summon. Modal toggle key: grave (`~) or F9.
 * Live stdin lines that are bare action calls (e.g.
 * @TrackTarget("medkit")) execute immediately via OUIL_GameExec
 * instead of being fed to the parser (voice-companion protocol).
 *
 * Milestone 2: the visor renders inset at (16,10,288,152) over the
 * live 3D view (the DOOM status bar stays fully visible), live
 * $game_* telemetry syncs from OUIL_GameSample, custom actions
 * (@EquipWeapon/@TrackTarget/@ToggleAutomap/@CloseVisor) dispatch
 * to OUIL_GameExec, and a waypoint compass strip persists at 35fps
 * while the visor is closed.
 */
#include "ouil_doom.h"

#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "SDL.h"

#include "../m_argv.h"
/* defined once in ouil_render.c (public-domain font8x8_basic.h) */
extern char font8x8_basic[128][8];
#include "font5x7_basic.h" /* static 5x7 mini-HUD font (compass text) */

/* DOOM colormaps for true translucency (Milestone 4): OUIL_P_GLASS
 * pixels darken the 3D scene via colormaps[20*256 + dst] instead of
 * painting an opaque colour. Declared exactly as in r_state.h
 * (extern lighttable_t *colormaps; lighttable_t is the engine's
 * pixel_t, an unsigned char palette index) because r_state.h's
 * include chain (doomtype.h) is not on this target's include path.
 * In headless unit tests the stub keeps colormaps NULL and
 * compositing falls back to the darkened-playpal LUT. */
typedef unsigned char lighttable_t;
extern lighttable_t *colormaps;

/* 3D viewport geometry (r_main.h/r_state.h: extern int ...), used
 * to anchor the radar/card/compass strictly inside the viewport
 * instead of bleeding onto the stone border at default
 * screenblocks. Zero in headless tests -> fallback anchor. */
extern int viewwindowx;
extern int viewwindowy;
extern int scaledviewwidth;
#include "ouil.h"
#include "ouil_game.h"

extern void I_Quit(void);

static ouil_t *O;
static int open_flag;
static int live_mode;
static int replay_mode;
static char *replay_data;
static size_t replay_len, replay_pos;
static int replay_rate = 24;
static int stdin_eof;
static int auto_mode;
static int showcase_mode;
static FILE *record_file;
static long record_frames;
static void record_close(void); /* defined with the recorder below */
static int tic_count;
static char shot_dir[512];
static int quit_after_tics = -1;
static int last_event_seen;

static unsigned char inset_idx[OUIL_INSET_W * OUIL_INSET_H];
static unsigned char render_lut[256];
static unsigned char dark_lut[256];
static char telemetry_path[512];
static int telemetry_startup_done;
static unsigned char last_palette[256 * 4];
static int lut_valid;
static int ever_opened;

/* --- IRIS HUD mode (Milestone 3) --------------------------------------
 * Default mode is the non-blocking corner HUD: OUIL_IsOpen() stays 0
 * so WASD/mouse flow straight to the game; event cards stream into
 * the top-right 150x74 rect, F/F9 fires the primary action, backtick
 * dismisses/summons, and cards auto-dismiss ~5s after streaming. */
static int hud_mode = 1;
static int hud_visible;
static int hud_deadline_tic = -1;
static int hud_just_hidden;
static int hud_f_held;
static int hud_f_consumed;
static int hud_r_held;
static int last_live_tic = -1000000;
static char events_path[512];
static unsigned char hud_idx[OUIL_HUD_W * OUIL_HUD_H];
#define OUIL_IRIS_STREAM_RATE 68 /* bytes/tic ~ 2400 B/s at 35 tics/s */
#define OUIL_IRIS_DISMISS_TICS 180 /* ~5 s after the stream completes */
#define OUIL_IRIS_FLANK_DISMISS_TICS 123 /* ~3.5 s for FLANK strips */
static int hud_next_dismiss_tics = OUIL_IRIS_DISMISS_TICS;
static char hud_pending[3072];
static size_t hud_pending_len, hud_pending_pos;
static int hud_pending_active;

/* Queued presented-frame captures (auto script): fulfilled from the
 * actual I_VideoBuffer after composition, before present. */
typedef struct { char stage[40]; int done; int wait; } cap_entry_t;
static cap_entry_t cap_queue[16];
static int cap_queue_len;

/* --- SDL-boundary input ownership -----------------------------------
 * The game, the overlay, and nobody must disagree about who holds a
 * key. Per scancode:
 *   KS_GAME       keydown was delivered to the game; its keyup is owed
 *   KS_SUPPRESSED swallow everything (repeats + final release) until
 *                 the physical release, then back to KS_FREE
 * KS_SUPPRESSED covers both keys the overlay pressed and game keys
 * that were released exactly once (synthetic ev_keyup through the
 * normal engine queue) when the overlay opened or focus was lost.
 * Toggle keys (grave/F9) have their own held flags so key repeat
 * cannot re-toggle, and they never reach the game. */
enum { KS_FREE = 0, KS_GAME = 1, KS_SUPPRESSED = 2 };
#define OUIL_NUM_SCANCODES 512
#define OUIL_MAX_BUTTONS 8
static unsigned char key_state[OUIL_NUM_SCANCODES];
static unsigned char btn_state[OUIL_MAX_BUTTONS];
static unsigned char toggle_held[2]; /* 0 grave, 1 f9 */
static int just_closed;

/* Engine-side release helpers (i_input.c, via the hooks patch):
 * synthesize one ev_keyup / mouse release through D_PostEvent. */
extern void OUIL_ReleaseGameKey(int scancode);
extern void OUIL_ReleaseGameMouse(void);
/* Milestone 5 showcase driver: post one press/release through the
 * normal engine event queue (i_input.c, via the hooks patch), so
 * scripted headless gameplay drives the real player/ticcmd path. */
extern void OUIL_PostGameKey(int scancode, int down);

static void release_game_owned(void) {
    int i, any_btn = 0;
    for (i = 0; i < OUIL_NUM_SCANCODES; i++) {
        if (key_state[i] == KS_GAME) {
            OUIL_ReleaseGameKey(i);
            key_state[i] = KS_SUPPRESSED;
        }
    }
    for (i = 0; i < OUIL_MAX_BUTTONS; i++) {
        if (btn_state[i] == KS_GAME) {
            btn_state[i] = KS_SUPPRESSED;
            any_btn = 1;
        }
    }
    if (any_btn) OUIL_ReleaseGameMouse();
}

static void set_open(int on);

/* Compact JSON snapshot of ouil_game_state_t for the LLM bridge
 * (scripts/ask.sh reads this file). Written when the visor opens,
 * once at in-level startup, and on every IRIS gameplay event.
 * Labels are plain ASCII names. */
static const char *blip_kind_name(int kind) {
    switch (kind) {
        case OUIL_BLIP_MEDKIT: return "medkit";
        case OUIL_BLIP_KEY: return "key";
        case OUIL_BLIP_AMMO: return "ammo";
        case OUIL_BLIP_MONSTER:
        default: return "monster";
    }
}

static int format_telemetry(const ouil_game_state_t *st, char *buf,
                            size_t cap) {
    int n = snprintf(buf, cap,
        "{\"in_level\":%d,\"doom1\":%d,\"episode\":%d,\"map\":%d,"
        "\"health\":%d,\"armor\":%d,\"ready_weapon\":%d,"
        "\"weapons_owned\":%d,"
        "\"ammo\":[%d,%d,%d,%d],\"maxammo\":[%d,%d,%d,%d],"
        "\"cards\":[%d,%d,%d,%d,%d,%d],"
        "\"kills\":%d,\"total_kills\":%d,\"enemies_alive\":%d,"
        "\"exit\":{\"found\":%d,\"dist\":%d,\"bearing_deg\":%d},"
        "\"nearest_key\":{\"found\":%d,\"dist\":%d,\"bearing_deg\":%d,"
        "\"label\":\"%s\"},"
        "\"nearest_medkit\":{\"found\":%d,\"dist\":%d,\"bearing_deg\":%d},"
        "\"nearest_enemy\":{\"found\":%d,\"dist\":%d,\"bearing_deg\":%d},"
        "\"nearest_enemy_m\":%d,\"nearest_enemy_bearing\":%d,"
        "\"flank_count\":%d,\"flank_dist_m\":%d,\"flank_bearing\":%d,"
        "\"radar_on\":%d,\"nearby\":[",
        st->in_level, st->doom1, st->episode, st->map, st->health, st->armor,
        st->ready_weapon, st->weapons_owned,
        st->ammo[0], st->ammo[1], st->ammo[2], st->ammo[3],
        st->maxammo[0], st->maxammo[1], st->maxammo[2], st->maxammo[3],
        st->cards[0], st->cards[1], st->cards[2], st->cards[3], st->cards[4],
        st->cards[5], st->kills, st->total_kills, st->enemies_alive,
        st->exit_target.found, st->exit_target.dist,
        st->exit_target.bearing_deg,
        st->nearest_key.found, st->nearest_key.dist,
        st->nearest_key.bearing_deg,
        st->nearest_key.label[0] ? st->nearest_key.label : "",
        st->nearest_medkit.found, st->nearest_medkit.dist,
        st->nearest_medkit.bearing_deg,
        st->nearest_enemy.found, st->nearest_enemy.dist,
        st->nearest_enemy.bearing_deg,
        st->nearest_enemy_m, st->nearest_enemy_bearing,
        st->flank_count, st->flank_dist_m, st->flank_bearing,
        st->radar_on);
    int i, count = st->nearby_count;
    if (count < 0) count = 0;
    if (count > OUIL_MAX_BLIPS) count = OUIL_MAX_BLIPS;
    for (i = 0; i < count; i++) {
        int m = snprintf(buf + (n < (int)cap ? n : (int)cap - 1),
                         n < (int)cap ? cap - (size_t)n : 0,
                         "%s{\"kind\":\"%s\",\"dist_m\":%d,"
                         "\"bearing\":%d,\"alert\":%d}",
                         i ? "," : "", blip_kind_name(st->nearby[i].kind),
                         st->nearby[i].dist_m, st->nearby[i].bearing,
                         st->nearby[i].alert);
        if (m > 0) n += m;
    }
    {
        int m = snprintf(buf + (n < (int)cap ? n : (int)cap - 1),
                         n < (int)cap ? cap - (size_t)n : 0, "]}");
        if (m > 0) n += m;
    }
    return n;
}

static void write_telemetry(void) {
    ouil_game_state_t st;
    char buf[3072];
    FILE *f;
    if (!telemetry_path[0] || !O) return;
    memset(&st, 0, sizeof(st));
    OUIL_GameSample(&st);
    f = fopen(telemetry_path, "w");
    if (!f) {
        fprintf(stderr, "[openui] telemetry: cannot open %s\n",
                telemetry_path);
        return;
    }
    format_telemetry(&st, buf, sizeof(buf));
    fprintf(f, "%s\n", buf);
    fclose(f);
    fprintf(stderr, "[openui] telemetry: %s\n", telemetry_path);
}

/* Emit one compact NDJSON line per triggered gameplay event to the
 * optional -openui-events-out file, with the current telemetry JSON
 * embedded, so external LLM / voice listeners can react live. */
static void emit_event_ndjson(const ouil_game_event_t *ev,
                              const ouil_game_state_t *st) {
    char tele[3072];
    FILE *f;
    if (!events_path[0]) return;
    f = fopen(events_path, "a");
    if (!f) {
        fprintf(stderr, "[openui] events: cannot open %s\n", events_path);
        return;
    }
    format_telemetry(st, tele, sizeof(tele));
    fprintf(f,
            "{\"event\":\"%s\",\"name\":\"%s\",\"arg\":\"%s\","
            "\"value\":%d,\"aux\":%d,\"tic\":%d,\"telemetry\":%s}\n",
            OUIL_GameEventName(ev->type), ev->name, ev->arg, ev->value,
            ev->aux, tic_count, tele);
    fclose(f);
    fprintf(stderr, "[openui] iris event: %s %s=%s\n",
            OUIL_GameEventName(ev->type), ev->name, ev->arg);
}

/* Sync live engine telemetry into $game_* state (host setters). */
static const char *game_weapon_names[9] = {
    "FIST", "PISTOL", "SHOTGUN", "CHAINGUN", "ROCKET",
    "PLASMA", "BFG", "CHAINSAW", "SSG"
};

static void sync_game_state(void) {
    ouil_game_state_t st;
    char mapname[16];
    char tracked[32];
    int dist = 0, bearing = 0;
    if (!O) return;
    if (!OUIL_GameSample(&st) || !st.in_level) {
        telemetry_startup_done = 0;
        return;
    }
    if (st.doom1) snprintf(mapname, sizeof(mapname), "E%dM%d",
                            st.episode, st.map);
    else snprintf(mapname, sizeof(mapname), "MAP%02d", st.map);
    tracked[0] = 0;
    if (!OUIL_GameGetTracked(tracked, sizeof(tracked), &dist, &bearing))
        tracked[0] = 0;
    ouil_state_set_number(O, "$game_hp", st.health);
    ouil_state_set_number(O, "$game_armor", st.armor);
    ouil_state_set_string(O, "$game_map", mapname);
    ouil_state_set_string(O, "$game_weapon",
        (st.ready_weapon >= 0 && st.ready_weapon < 9)
            ? game_weapon_names[st.ready_weapon] : "FIST");
    ouil_state_set_number(O, "$game_bullets", st.ammo[0]);
    ouil_state_set_number(O, "$game_shells", st.ammo[1]);
    ouil_state_set_number(O, "$game_cells", st.ammo[2]);
    ouil_state_set_number(O, "$game_rockets", st.ammo[3]);
    ouil_state_set_number(O, "$game_kills", st.kills);
    ouil_state_set_number(O, "$game_total_kills", st.total_kills);
    ouil_state_set_number(O, "$game_enemies", st.enemies_alive);
    ouil_state_set_bool(O, "$game_has_shotgun",
                        (st.weapons_owned & (1 << 2)) != 0);
    ouil_state_set_bool(O, "$game_has_chaingun",
                        (st.weapons_owned & (1 << 3)) != 0);
    ouil_state_set_string(O, "$game_nearest_key",
        st.nearest_key.found ? st.nearest_key.label : "");
    ouil_state_set_number(O, "$game_key_dist",
        st.nearest_key.found ? st.nearest_key.dist : 0);
    ouil_state_set_number(O, "$game_medkit_dist",
        st.nearest_medkit.found ? st.nearest_medkit.dist : 0);
    ouil_state_set_number(O, "$game_exit_dist",
        st.exit_target.found ? st.exit_target.dist : 0);
    ouil_state_set_number(O, "$game_enemy_dist",
        st.nearest_enemy.found ? st.nearest_enemy.dist : 0);
    ouil_state_set_number(O, "$game_enemy_bearing",
        st.nearest_enemy.found ? st.nearest_enemy.bearing_deg : 0);
    ouil_state_set_number(O, "$game_flank_dist",
        st.flank_count > 0 ? st.flank_dist_m : 0);
    ouil_state_set_number(O, "$game_flank_bearing", st.flank_bearing);
    ouil_state_set_bool(O, "$game_radar_on", st.radar_on);
    ouil_state_set_string(O, "$game_tracked", tracked);
    if (!telemetry_startup_done) {
        telemetry_startup_done = 1;
        write_telemetry();
    }
}

static void iris_dismiss(void); /* defined with the IRIS queue below */

/* Drain host events: log them, dispatch custom game actions to
 * OUIL_GameExec, and close the visor cleanly when a weapon equip
 * succeeds, a non-"none" target is tracked, or CloseVisor runs —
 * so the player immediately sees the switch / live compass. */
static int draining_events;

static void log_new_events(void) {
    int n, close_visor = 0;
    if (!O || draining_events) return;
    draining_events = 1;
    n = ouil_event_count(O);
    while (last_event_seen < n) {
        char buf[1024];
        const char *line = ouil_event_line(O, last_event_seen);
        fprintf(stderr, "[openui] event: %s\n", line ? line : "");
        if (line && strncmp(line, "custom\t", 7) == 0) {
            char *action, *arg, *tab;
            snprintf(buf, sizeof(buf), "%s", line);
            action = buf + 7;
            tab = strchr(action, '\t');
            if (tab) { *tab = 0; arg = tab + 1; }
            else arg = (char *)"";
            {
                int ret = OUIL_GameExec(action, arg);
                fprintf(stderr, "[openui] game exec: %s(%s) -> %d\n",
                        action, arg, ret);
                if (strcmp(action, "ToggleRadar") == 0)
                    OUIL_GameRefreshHUD(); /* clean radar clear */
                if (ret == 2 || strcmp(action, "CloseVisor") == 0)
                    close_visor = 1;
                else if (ret == 1 && strcmp(action, "EquipWeapon") == 0)
                    close_visor = 1;
                else if (ret == 1 && strcmp(action, "TrackTarget") == 0 &&
                         strcmp(arg, "none") != 0)
                    close_visor = 1;
            }
        }
        last_event_seen++;
    }
    if (last_event_seen > n) last_event_seen = n;
    draining_events = 0;
    if (close_visor && hud_mode) iris_dismiss(); /* @CloseVisor in HUD */
    if (close_visor) set_open(0);
}

/* --- IRIS HUD card queue / poll / dismiss --------------------------- */

static void iris_dismiss(void) {
    if (!hud_visible && !hud_pending_active) return;
    hud_visible = 0;
    hud_pending_active = 0;
    hud_pending_len = hud_pending_pos = 0;
    hud_deadline_tic = -1;
    hud_just_hidden = 1;
    /* Repaint the marble border + status bar now (dismissal happens
     * in the tic/event pump, before the next D_Display repaints the
     * viewport), so no card residue survives on the border at any
     * screenblocks setting. */
    OUIL_GameRefreshHUD();
}

/* Queue a compact card to stream into the corner HUD at
 * OUIL_IRIS_STREAM_RATE bytes/tic. Replaces any card in flight. */
static void iris_queue_card(const char *text, size_t len) {
    if (!O || !text || len == 0) return;
    if (len >= sizeof(hud_pending)) len = sizeof(hud_pending) - 1;
    memcpy(hud_pending, text, len);
    hud_pending[len] = 0;
    hud_pending_len = len;
    hud_pending_pos = 0;
    hud_pending_active = 1;
    hud_visible = 1;
    hud_just_hidden = 0; /* a new card wins over a pending clear */
    hud_deadline_tic = -1;
    ouil_end_stream(O); /* next feed starts a fresh program */
    ouil_set_mode(O, "EVENT");
}

static void iris_queue_event(const ouil_game_event_t *ev,
                             const ouil_game_state_t *st) {
    char buf[3072];
    int n = OUIL_GameBuildEventCard(ev, st, buf, sizeof(buf));
    /* FLANK strips auto-dismiss in ~3.5s; summoned/voice cards in ~5s */
    hud_next_dismiss_tics = (ev && ev->type == OUIL_EV_FLANK)
                                ? OUIL_IRIS_FLANK_DISMISS_TICS
                                : OUIL_IRIS_DISMISS_TICS;
    if (n > 0) iris_queue_card(buf, (size_t)n);
}

static int iris_live_overriding(void) {
    return live_mode && (tic_count - last_live_tic) < 70;
}

static void iris_poll_events(void) {
    ouil_game_state_t st;
    ouil_game_event_t ev;
    if (!hud_mode || !O) return;
    memset(&st, 0, sizeof(st));
    if (!OUIL_GameSample(&st) || !st.in_level) return;
    if (OUIL_GamePollEvent(&st, &ev) != OUIL_EV_NONE) {
        emit_event_ndjson(&ev, &st);
        write_telemetry();
        /* Milestone 4: IRIS is SILENT by default. LEVEL_START,
         * LOW_HEALTH, LOW_AMMO, WEAPON_PICKUP and KILL_MILESTONE are
         * logged (NDJSON + telemetry) but never pop up -- they only
         * duplicate the DOOM status bar. FLANK (spatial danger) and
         * KEY_PICKUP (exit direction) still surface unprompted;
         * anything else appears only when summoned with ` or by
         * voice (live stdin). */
        if ((ev.type == OUIL_EV_FLANK || ev.type == OUIL_EV_KEY_PICKUP) &&
            !iris_live_overriding())
            iris_queue_event(&ev, &st);
    }
}

static void iris_feed_pending(void) {
    size_t chunk;
    if (!hud_pending_active || !O) return;
    chunk = hud_pending_len - hud_pending_pos;
    if (chunk > OUIL_IRIS_STREAM_RATE) chunk = OUIL_IRIS_STREAM_RATE;
    if (chunk > 0) ouil_feed(O, hud_pending + hud_pending_pos, chunk);
    hud_pending_pos += chunk;
    hud_visible = 1;
    if (hud_pending_pos >= hud_pending_len) {
        hud_pending_active = 0;
        ouil_end_stream(O);
        hud_deadline_tic = tic_count + hud_next_dismiss_tics;
    }
}

static void iris_check_dismiss(void) {
    if (hud_mode && hud_visible && !hud_pending_active &&
        hud_deadline_tic >= 0 && tic_count >= hud_deadline_tic)
        iris_dismiss();
}

/* Summon an on-demand Recon/Brief card (backtick while hidden). */
static void iris_summon(void) {
    ouil_game_state_t st;
    ouil_game_event_t ev;
    memset(&st, 0, sizeof(st));
    OUIL_GameSample(&st);
    memset(&ev, 0, sizeof(ev));
    if (st.in_level) {
        ev.type = OUIL_EV_LEVEL_START;
    } else {
        ev.type = OUIL_EV_KILL_MILESTONE;
    }
    iris_queue_event(&ev, &st);
}

/* F/F9 in HUD mode: activate the card's primary (first) control,
 * dispatch its action, then dismiss the card cleanly. */
static int iris_primary_action(void) {
    if (!hud_visible) return 0;
    /* Refresh the interactive registry against the current program
     * first: feeding/reparsing since the last presented frame may
     * have freed the arena the registered actions point into. */
    ouil_render(O, hud_idx, OUIL_HUD_W, OUIL_HUD_H);
    if (ouil_interactive_count(O) > 0) {
        ouil_activate(O, 0);
        log_new_events();
    }
    iris_dismiss();
    return 1;
}

static int param_int(const char *name, int deflt) {
    int p = M_CheckParmWithArgs(name, 1);
    if (p > 0 && p + 1 < myargc) return atoi(myargv[p + 1]);
    return deflt;
}

static const char *param_str(const char *name) {
    int p = M_CheckParmWithArgs(name, 1);
    if (p > 0 && p + 1 < myargc) return myargv[p + 1];
    return NULL;
}

void OUIL_Init(void) {
    int p;
    O = ouil_new();
    if (!O) return;

    live_mode = M_CheckParm("-openui-live") > 0 ||
                M_CheckParm("-openui-stdin") > 0;
    replay_mode = 0;
    hud_visible = 0;
    hud_pending_active = 0;
    hud_pending_len = hud_pending_pos = 0;
    hud_deadline_tic = -1;
    {
        const char *tp = param_str("-openui-telemetry-out");
        if (tp) snprintf(telemetry_path, sizeof(telemetry_path), "%s", tp);
    }
    {
        const char *ep = param_str("-openui-events-out");
        if (ep) snprintf(events_path, sizeof(events_path), "%s", ep);
    }
    /* IRIS HUD is the default; -openui-modal restores the blocking
     * visor (tokyo demo). -openui-hud forces HUD mode explicitly. */
    hud_mode = 1;
    if (M_CheckParm("-openui-modal") > 0) hud_mode = 0;
    if (M_CheckParm("-openui-hud") > 0) hud_mode = 1;
    if (M_CheckParm("-openui-modal") > 0 &&
        M_CheckParm("-openui-hud") <= 0) hud_mode = 0;
    ouil_set_hud_mode(O, hud_mode);
    OUIL_GameResetEvents();
    p = M_CheckParmWithArgs("-openui", 1);
    if (p > 0 && p + 1 < myargc) {
        const char *path = myargv[p + 1];
        FILE *f = fopen(path, "rb");
        if (f) {
            size_t cap = 65536;
            replay_data = (char *)malloc(cap);
            replay_len = 0;
            for (;;) {
                size_t r;
                if (replay_len == cap) {
                    cap *= 2;
                    replay_data = (char *)realloc(replay_data, cap);
                }
                r = fread(replay_data + replay_len, 1, cap - replay_len, f);
                if (r == 0) break;
                replay_len += r;
            }
            fclose(f);
            replay_mode = 1;
            fprintf(stderr, "[openui] replay: %s (%zu bytes)\n",
                    path, replay_len);
        } else {
            fprintf(stderr, "[openui] cannot open replay file: %s\n", path);
            replay_mode = 1; /* still labelled honestly */
        }
    }
    replay_rate = param_int("-openui-rate", 24);
    if (replay_rate < 1) replay_rate = 1;
    {
        const char *sd = param_str("-openui-shot");
        if (sd) snprintf(shot_dir, sizeof(shot_dir), "%s", sd);
    }
    auto_mode = M_CheckParm("-openui-auto") > 0;
    showcase_mode = M_CheckParm("-openui-showcase") > 0;
    if (showcase_mode) { hud_mode = 1; ouil_set_hud_mode(O, 1); }
    {
        const char *rp = param_str("-openui-record-rgb");
        if (rp) {
            record_file = fopen(rp, "wb");
            if (record_file) {
                atexit(record_close);
                fprintf(stderr, "[openui] record: RGB24 -> %s\n", rp);
            } else {
                fprintf(stderr, "[openui] record: cannot open %s\n", rp);
            }
        }
    }
    {
        int secs = param_int("-openui-quit-after", 0);
        if (secs > 0) quit_after_tics = secs * 35;
    }
    if (live_mode) ouil_set_mode(O, "LIVE");
    else if (replay_mode) ouil_set_mode(O, "REPLAY");
    else ouil_set_mode(O, "LIVE");

    if (auto_mode) {
        /* the auto script opens the visor itself after the
         * gameplay capture (see auto_script) */
        if (replay_mode) replay_rate = 12;
    }
    fprintf(stderr, "[openui] ready (%s)%s%s\n",
            hud_mode ? "IRIS HUD: F/F9 action, R radar, ` dismiss/summon"
                     : "toggle `~` or F9",
            live_mode ? " live stdin" : "",
            replay_mode ? " replay" : "");
}

int OUIL_IsOpen(void) { return open_flag; }

static void set_open(int on) {
    if (hud_mode) { open_flag = 0; return; } /* HUD mode never blocks */
    if (on == open_flag) return;
    if (on) {
        release_game_owned();
        ever_opened = 1;
        sync_game_state();
        write_telemetry();
    }
    open_flag = on;
    if (!on) {
        just_closed = 1;
        OUIL_GameRefreshHUD();
    }
    fprintf(stderr, "[openui] %s\n", on ? "visor open" : "visor closed, game input restored");
    if (!on) log_new_events();
}

void OUIL_HandleFocusLost(void) {
    /* SDL may never deliver the pending keyups after focus loss:
     * release game-held input once now; suppressed keys swallow any
     * late repeats/releases when focus returns. */
    release_game_owned();
}

int OUIL_HandleKey(int scancode, int down, int typed_char) {
    if (!O) return 0;
    if (scancode < 0 || scancode >= OUIL_NUM_SCANCODES)
        return open_flag ? 1 : 0;
    /* IRIS HUD mode: never block gameplay input. Only the two
     * hotkeys (F/F9 primary action, backtick dismiss/summon) are
     * consumed, and only on their first edge while a card shows;
     * every other key (WASD, firing, turning, Esc, ...) passes
     * straight through to Chocolate Doom. */
    if (hud_mode && !open_flag) {
        if (scancode == SDL_SCANCODE_GRAVE) {
            if (down) {
                if (!toggle_held[0]) {
                    toggle_held[0] = 1;
                    if (hud_visible) iris_dismiss();
                    else iris_summon();
                }
            } else toggle_held[0] = 0;
            return 1;
        }
        if (scancode == SDL_SCANCODE_F9) {
            if (down) {
                if (!toggle_held[1]) {
                    toggle_held[1] = 1;
                    if (hud_visible) iris_primary_action();
                }
            } else toggle_held[1] = 0;
            return 1;
        }
        if (scancode == SDL_SCANCODE_R) {
            /* threat radar toggle: non-blocking, first edge only */
            if (down) {
                if (!hud_r_held) {
                    hud_r_held = 1;
                    {
                        int ret = OUIL_GameExec("ToggleRadar", "");
                        fprintf(stderr, "[openui] game exec: ToggleRadar -> %d\n",
                                ret);
                    }
                    /* toggling off must leave zero residue: refresh
                     * the border/status now; the next viewport frame
                     * repaints the radar rect cleanly */
                    OUIL_GameRefreshHUD();
                }
            } else hud_r_held = 0;
            return 1;
        }
        if (scancode == SDL_SCANCODE_F) {
            if (down) {
                if (hud_f_held) return 1; /* repeat: swallow */
                hud_f_held = 1;
                if (hud_visible) {
                    hud_f_consumed = 1;
                    iris_primary_action();
                    return 1;
                }
                hud_f_consumed = 0;
                key_state[scancode] = KS_GAME;
                return 0; /* no card: F belongs to the game */
            }
            hud_f_held = 0;
            if (hud_f_consumed) { hud_f_consumed = 0; return 1; }
            key_state[scancode] = KS_FREE;
            return 0;
        }
        if (key_state[scancode] == KS_SUPPRESSED) {
            if (!down) key_state[scancode] = KS_FREE;
            return 1;
        }
        key_state[scancode] = down ? KS_GAME : KS_FREE;
        return 0;
    }
    if (scancode == SDL_SCANCODE_GRAVE || scancode == SDL_SCANCODE_F9) {
        int ti = (scancode == SDL_SCANCODE_F9) ? 1 : 0;
        if (down) {
            if (!toggle_held[ti]) { /* first edge only: ignore repeats */
                toggle_held[ti] = 1;
                set_open(!open_flag);
            }
        } else {
            toggle_held[ti] = 0;
        }
        return 1;
    }
    if (key_state[scancode] == KS_SUPPRESSED) {
        if (!down) key_state[scancode] = KS_FREE;
        return 1; /* swallow repeats and the physical release */
    }
    if (open_flag) {
        if (!down) return 1; /* stray release: game never saw the press */
        key_state[scancode] = KS_SUPPRESSED; /* overlay owns it now */
        switch (scancode) {
            case SDL_SCANCODE_UP: ouil_key(O, OUIL_KEY_UP, 0); break;
            case SDL_SCANCODE_DOWN: ouil_key(O, OUIL_KEY_DOWN, 0); break;
            case SDL_SCANCODE_LEFT: ouil_key(O, OUIL_KEY_LEFT, 0); break;
            case SDL_SCANCODE_RIGHT: ouil_key(O, OUIL_KEY_RIGHT, 0); break;
            case SDL_SCANCODE_RETURN:
            case SDL_SCANCODE_KP_ENTER:
                ouil_key(O, OUIL_KEY_ENTER, 0);
                break;
            case SDL_SCANCODE_ESCAPE:
                set_open(0);
                break;
            case SDL_SCANCODE_BACKSPACE: ouil_key(O, OUIL_KEY_BACKSPACE, 0); break;
            case SDL_SCANCODE_PAGEUP: ouil_key(O, OUIL_KEY_PGUP, 0); break;
            case SDL_SCANCODE_PAGEDOWN: ouil_key(O, OUIL_KEY_PGDN, 0); break;
            case SDL_SCANCODE_HOME: ouil_key(O, OUIL_KEY_HOME, 0); break;
            case SDL_SCANCODE_END: ouil_key(O, OUIL_KEY_END, 0); break;
            default:
                if (typed_char >= 32 && typed_char < 127)
                    ouil_key(O, OUIL_KEY_CHAR, typed_char);
                break;
        }
        log_new_events();
        return 1;
    }
    /* closed: the game owns this key from its first press */
    key_state[scancode] = down ? KS_GAME : KS_FREE;
    return 0;
}

int OUIL_HandleMouseButton(int button, int down, int mx, int my,
                           int win_w, int win_h) {
    int fx, fy, hit;
    if (!O) return 0;
    if (button < 0 || button >= OUIL_MAX_BUTTONS)
        return open_flag ? 1 : 0;
    if (btn_state[button] == KS_SUPPRESSED) {
        if (!down) btn_state[button] = KS_FREE;
        return 1; /* swallow repeats and the physical release */
    }
    if (open_flag) {
        if (!down) return 1; /* stray release: game never saw the press */
        btn_state[button] = KS_SUPPRESSED; /* overlay owns it now */
        if (button == SDL_BUTTON_LEFT && win_w > 0 && win_h > 0) {
            /* window -> 320x200 framebuffer -> inset-local coords */
            fx = mx * 320 / win_w - OUIL_INSET_X;
            fy = my * 200 / win_h - OUIL_INSET_Y;
            if (fx >= 0 && fx < OUIL_INSET_W &&
                fy >= 0 && fy < OUIL_INSET_H)
                hit = ouil_hit(O, fx, fy);
            else
                hit = -1;
            if (hit >= 0) {
                ouil_activate(O, hit);
                log_new_events();
            }
        }
        return 1;
    }
    /* closed: the game owns this button */
    btn_state[button] = down ? KS_GAME : KS_FREE;
    return 0;
}

int OUIL_HandleWheel(int y) {
    if (!O || !open_flag) return 0;
    ouil_scroll(O, -y * 3);
    return 1;
}

/* Live stdin is line-oriented (Milestone 4): ordinary lines are fed
 * to the OpenUI parser verbatim; a line that is a bare action call
 * such as @TrackTarget("medkit") or @ToggleRadar() is executed
 * immediately through OUIL_GameExec instead of being fed. This is
 * the hands-free voice protocol: scripts/iris_voice.py emits a
 * compact card, a blank line, then the immediate action line, so
 * "Iris, track medkit" shows the card AND starts tracking without
 * pressing F. Partial lines buffer across reads; EOF flushes. */
static char live_line[1024];
static size_t live_line_len;

static void live_dispatch_line(const char *line, size_t len) {
    if (len > 0 && line[0] == '@') {
        char name[48], arg[64];
        const char *lp = memchr(line, '(', len);
        size_t nl;
        if (!lp) return; /* not an action line: drop */
        nl = (size_t)(lp - (line + 1));
        if (nl >= sizeof(name)) nl = sizeof(name) - 1;
        memcpy(name, line + 1, nl);
        name[nl] = 0;
        arg[0] = 0;
        {
            const char *p = lp + 1;
            const char *end = line + len;
            while (p < end && (*p == ' ' || *p == '\t')) p++;
            if (p < end && *p == '"') {
                const char *q = memchr(p + 1, '"', (size_t)(end - (p + 1)));
                size_t al = q ? (size_t)(q - (p + 1)) : 0;
                if (al >= sizeof(arg)) al = sizeof(arg) - 1;
                memcpy(arg, p + 1, al);
                arg[al] = 0;
            } else {
                const char *q = memchr(p, ')', (size_t)(end - p));
                size_t al = q ? (size_t)(q - p) : 0;
                while (al > 0 && (p[al - 1] == ' ' || p[al - 1] == '\t')) al--;
                if (al >= sizeof(arg)) al = sizeof(arg) - 1;
                memcpy(arg, p, al);
                arg[al] = 0;
            }
        }
        {
            int ret = OUIL_GameExec(name, arg);
            fprintf(stderr, "[openui] live action: %s(%s) -> %d\n",
                    name, arg, ret);
            if (hud_mode && strcmp(name, "CloseVisor") == 0)
                iris_dismiss();
            if (hud_mode && strcmp(name, "ToggleRadar") == 0)
                OUIL_GameRefreshHUD();
        }
        return;
    }
    ouil_feed(O, line, len);
    ouil_feed(O, "\n", 1);
    if (hud_mode) {
        /* live program streams into the same corner HUD and
         * pushes the auto-dismiss deadline out */
        hud_visible = 1;
        hud_just_hidden = 0;
        hud_pending_active = 0;
        last_live_tic = tic_count;
        hud_deadline_tic = tic_count + OUIL_IRIS_DISMISS_TICS;
        ouil_set_mode(O, "LIVE");
    }
}

static void live_flush_partial(void) {
    if (live_line_len > 0) {
        live_dispatch_line(live_line, live_line_len);
        live_line_len = 0;
    }
}

static void pump_live(void) {
    struct pollfd pfd;
    char buf[8192];
    if (stdin_eof) return;
    pfd.fd = STDIN_FILENO;
    pfd.events = POLLIN;
    pfd.revents = 0;
    if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
        ssize_t r = read(STDIN_FILENO, buf, sizeof(buf));
        if (r > 0) {
            ssize_t i;
            for (i = 0; i < r; i++) {
                char ch = buf[i];
                if (ch == '\n') {
                    live_dispatch_line(live_line, live_line_len);
                    live_line_len = 0;
                } else if (live_line_len < sizeof(live_line) - 1) {
                    live_line[live_line_len++] = ch;
                } else {
                    /* over-long line: flush what we have, keep going */
                    live_dispatch_line(live_line, live_line_len);
                    live_line_len = 0;
                    live_line[live_line_len++] = ch;
                }
            }
        } else if (r == 0) {
            live_flush_partial();
            stdin_eof = 1;
            ouil_end_stream(O);
            ouil_set_mode(O, "ENDED");
            if (hud_mode)
                hud_deadline_tic = tic_count + OUIL_IRIS_DISMISS_TICS;
            fprintf(stderr, "[openui] live stdin ended\n");
        }
    } else if (pfd.revents & (POLLHUP | POLLERR)) {
        live_flush_partial();
        stdin_eof = 1;
        ouil_end_stream(O);
        ouil_set_mode(O, "ENDED");
        if (hud_mode)
            hud_deadline_tic = tic_count + OUIL_IRIS_DISMISS_TICS;
    }
}

static void pump_replay(void) {
    size_t chunk;
    /* The replay clock runs only while the overlay is visible:
     * it starts at first open, pauses while closed (no catch-up
     * burst on reopen; position and user edits are preserved).
     * Live stdin is never gated (see pump_live). In HUD mode the
     * replay streams into the corner card while it is visible and
     * pauses for event cards (queued via hud_pending). */
    if (hud_mode) {
        if (!hud_visible || hud_pending_active) return;
        if (!replay_data || replay_pos >= replay_len) {
            if (replay_data && !stdin_eof) {
                stdin_eof = 1;
                ouil_end_stream(O);
                ouil_set_mode(O, "ENDED");
                hud_deadline_tic = tic_count + OUIL_IRIS_DISMISS_TICS;
                fprintf(stderr, "[openui] replay finished\n");
            }
            return;
        }
        chunk = replay_len - replay_pos;
        if (chunk > (size_t)replay_rate) chunk = (size_t)replay_rate;
        ouil_feed(O, replay_data + replay_pos, chunk);
        replay_pos += chunk;
        hud_deadline_tic = tic_count + OUIL_IRIS_DISMISS_TICS;
        return;
    }
    if (!open_flag) return;
    if (!replay_data || replay_pos >= replay_len) {
        if (replay_data && !stdin_eof) {
            stdin_eof = 1;
            ouil_end_stream(O);
            ouil_set_mode(O, "ENDED");
            fprintf(stderr, "[openui] replay finished\n");
        }
        return;
    }
    chunk = replay_len - replay_pos;
    if (chunk > (size_t)replay_rate) chunk = (size_t)replay_rate;
    ouil_feed(O, replay_data + replay_pos, chunk);
    replay_pos += chunk;
}

/* --- Milestone 5 headless RGB recorder --------------------------------
 * -openui-record-rgb <path.rgb>: every presented frame (called from
 * OUIL_CaptureQueued, i.e. right after HUD/modal compositing and
 * before presentation) is converted from PLAYPAL-indexed pixels to
 * RGB24 and appended to the file: 320*200*3 bytes per frame at
 * 35 fps. Closed cleanly via atexit on I_Quit/exit (and explicitly
 * by the showcase script at the end of the drive). */
static void record_close(void) {
    if (!record_file) return;
    fclose(record_file);
    record_file = NULL;
    fprintf(stderr, "[openui] record: closed (%ld frames)\n",
            record_frames);
}

static void record_frame(unsigned char *vbuf, int w, int h,
                         const unsigned char *pal) {
    unsigned char row[320 * 3];
    int x, y;
    if (!record_file || !vbuf || !pal || w != 320 || h != 200) return;
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            unsigned char idx = vbuf[y * w + x];
            row[x * 3 + 0] = pal[idx * 4 + 0];
            row[x * 3 + 1] = pal[idx * 4 + 1];
            row[x * 3 + 2] = pal[idx * 4 + 2];
        }
        if (fwrite(row, 1, sizeof(row), record_file) != sizeof(row)) {
            fprintf(stderr, "[openui] record: write failed; stopping\n");
            record_close();
            return;
        }
    }
    record_frames++;
}

static void write_ppm(const char *stage, unsigned char *idx, int w, int h,
                      const unsigned char *pal_rgba, int use_our_palette) {
    char path[1024];
    int i;
    FILE *f;
    if (!shot_dir[0]) return;
    if (w > 320 || h > 200) return;
    snprintf(path, sizeof(path), "%s/%s.ppm", shot_dir, stage);
    f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (i = 0; i < w * h; i++) {
        unsigned char rgb[3];
        if (use_our_palette) {
            ouil_palette_rgb(idx[i], &rgb[0], &rgb[1], &rgb[2]);
        } else if (pal_rgba) {
            rgb[0] = pal_rgba[idx[i] * 4 + 0];
            rgb[1] = pal_rgba[idx[i] * 4 + 1];
            rgb[2] = pal_rgba[idx[i] * 4 + 2];
        } else {
            rgb[0] = rgb[1] = rgb[2] = idx[i];
        }
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
    fprintf(stderr, "[openui] shot: %s\n", path);
}

static int find_label(const char *label) {
    /* Search the registry built by the last presented frame; the
     * auto script only acts after a captured presented frame, so
     * this never needs a scratch re-render. */
    int i;
    for (i = 0; i < ouil_interactive_count(O); i++)
        if (strcmp(ouil_interactive_label(O, i), label) == 0) return i;
    return -1;
}

static void queue_capture(const char *stage, int wait_frames) {
    int i;
    for (i = 0; i < cap_queue_len; i++)
        if (strcmp(cap_queue[i].stage, stage) == 0) return;
    if (cap_queue_len >= 16) return;
    snprintf(cap_queue[cap_queue_len].stage,
             sizeof(cap_queue[cap_queue_len].stage), "%s", stage);
    cap_queue[cap_queue_len].done = 0;
    cap_queue[cap_queue_len].wait = wait_frames;
    cap_queue_len++;
}

static int capture_done(const char *stage) {
    int i;
    for (i = 0; i < cap_queue_len; i++)
        if (strcmp(cap_queue[i].stage, stage) == 0)
            return cap_queue[i].done;
    return 0;
}

static int auto_stage;
static int auto_quit_tic;
static int auto_mark_tic;

static int game_in_level(void) {
    ouil_game_state_t st;
    return OUIL_GameSample(&st) && st.in_level;
}

/* IRIS HUD auto evidence script (Milestone 4): IRIS is silent on
 * E1M1 entry (no LEVEL_START popup); the flank, voice-nav and
 * voice-threat cards are synthetic triggers queued through the same
 * builder/streamer and live-action path the voice companion uses
 * (no engine state is faked beyond the flank fields). Captures:
 *   01-clean-radar     gameplay + translucent 44x44 radar, no popup
 *   02-flank-alert     compact crimson FLANK strip + radar
 *   03-voice-nav       voice OpenUI Lang card + compass on target
 *   04-voice-threat    voice threat/loadout card (Progress bar)
 *   05-radar-off       clean gameplay: card dismissed, radar off   */
static void auto_script_hud(void) {
    ouil_game_state_t st;
    ouil_game_event_t ev;
    char card[1024];
    switch (auto_stage) {
        case 0: /* clean gameplay: silent IRIS + radar ON by default */
            if (tic_count >= 90 && game_in_level()) {
                queue_capture("01-clean-radar", 2);
                auto_stage = 1;
            }
            break;
        case 1:
            if (capture_done("01-clean-radar")) auto_stage = 2;
            break;
        case 2: /* synthetic FLANK: alerted monster behind, 8m */
            memset(&st, 0, sizeof(st));
            OUIL_GameSample(&st);
            st.flank_count = 1;
            st.flank_dist_m = 8;
            st.flank_bearing = -170;
            memset(&ev, 0, sizeof(ev));
            ev.type = OUIL_EV_FLANK;
            snprintf(ev.name, sizeof(ev.name), "FLANK");
            snprintf(ev.arg, sizeof(ev.arg), "enemy");
            ev.value = 8;
            ev.aux = -170;
            emit_event_ndjson(&ev, &st);
            iris_queue_event(&ev, &st);
            auto_stage = 3;
            break;
        case 3:
            if (!hud_pending_active && hud_visible &&
                ouil_at_stream_end(O)) {
                queue_capture("02-flank-alert", 1);
                auto_stage = 4;
            }
            break;
        case 4:
            if (capture_done("02-flank-alert")) auto_stage = 5;
            break;
        case 5: /* voice nav: track medkit (compass locks), show card */
            memset(&st, 0, sizeof(st));
            OUIL_GameSample(&st);
            OUIL_GameExec("TrackTarget", "medkit");
            snprintf(card, sizeof(card),
                     "root = Stack([badge, txt, act])\n"
                     "badge = Tag(\"MEDKIT\", \"green\")\n"
                     "txt = TextContent(\"MEDKIT %dm AHEAD\")\n"
                     "act = Button(\"[F] TRACK\", @TrackTarget(\"medkit\"), \"primary\")\n",
                     st.nearest_medkit.found ? st.nearest_medkit.dist : 13);
            iris_dismiss();
            iris_queue_card(card, strlen(card));
            auto_stage = 6;
            break;
        case 6:
            if (!hud_pending_active && hud_visible &&
                ouil_at_stream_end(O)) {
                queue_capture("03-voice-nav", 1);
                auto_stage = 7;
            } else if (capture_done("03-voice-nav")) {
                auto_stage = 7;
            }
            break;
        case 7:
            if (capture_done("03-voice-nav")) auto_stage = 8;
            break;
        case 8: /* voice threat: HP progress + equip, card streamed live */
            memset(&st, 0, sizeof(st));
            OUIL_GameSample(&st);
            snprintf(card, sizeof(card),
                     "root = Stack([badge, hp, act])\n"
                     "badge = Tag(\"THREAT\", \"red\")\n"
                     "hp = Progress(\"HP %d\", %d, 100)\n"
                     "act = Button(\"[F] EQUIP SHOTGUN\", @EquipWeapon(\"shotgun\"), \"primary\")\n",
                     st.health > 0 ? st.health : 28,
                     st.health > 0 ? st.health : 28);
            iris_dismiss();
            iris_queue_card(card, strlen(card));
            auto_stage = 9;
            break;
        case 9:
            if (!hud_pending_active && hud_visible &&
                ouil_at_stream_end(O)) {
                queue_capture("04-voice-threat", 1);
                auto_stage = 10;
            }
            break;
        case 10:
            if (capture_done("04-voice-threat")) auto_stage = 11;
            break;
        case 11: /* dismiss + untrack + radar off: zero residue */
            iris_dismiss();
            OUIL_GameExec("TrackTarget", "none");
            OUIL_GameExec("ToggleRadar", "");
            OUIL_GameRefreshHUD(); /* border+status repaint before capture */
            auto_mark_tic = tic_count;
            auto_stage = 12;
            break;
        case 12:
            if (tic_count >= auto_mark_tic + 6) {
                queue_capture("05-radar-off", 2);
                auto_stage = 13;
            }
            break;
        case 13:
            if (capture_done("05-radar-off")) {
                auto_quit_tic = tic_count + 20;
                auto_stage = 14;
            }
            break;
        case 14:
            if (tic_count >= auto_quit_tic) {
                fprintf(stderr, "[openui] auto script done; quitting\n");
                I_Quit();
            }
            break;
        default:
            break;
    }
}

static void auto_script(void) {
    int b;
    if (!auto_mode) return;
    if (tic_count > 35 * 90) { /* safety: never hang a smoke run */
        fprintf(stderr, "[openui] auto script timeout; quitting\n");
        I_Quit();
        return;
    }
    if (hud_mode) { auto_script_hud(); return; }
    /* Each stage waits for its presented-frame capture before the
     * next action; the replay is never force-fed to fake streaming.
     * Captures (build/shots/):
     *   01-gameplay          live 3D frame + first-open hint
     *   02-visor-streaming   inset visor mid-stream over the 3D world
     *   03-visor-brief       complete Tactical Brief (live $game_*)
     *   04-visor-loadout     Loadout tab with weapon buttons
     *   05-compass-hud       visor closed after equip + track:
     *                        live waypoint compass over gameplay     */
    switch (auto_stage) {
        case 0: /* gameplay first, visor still closed: wait until
                 * actually in a level (demo.sh auto uses -warp 1 1;
                 * never capture the title screen) */
            if (tic_count >= 60 && game_in_level()) {
                queue_capture("01-gameplay", 2);
                auto_stage = 1;
            }
            break;
        case 1:
            if (capture_done("01-gameplay")) {
                set_open(1);
                auto_mark_tic = tic_count;
                auto_stage = 2;
            }
            break;
        case 2: /* mid-stream inset visor: capture only once the
                 * stream has delivered the root, header line and
                 * tab buttons (real partial components rendering
                 * over live 3D), not the bare "waiting" frame */
            if (replay_data && replay_pos >= 1500 &&
                replay_pos < replay_len &&
                ouil_interactive_count(O) >= 3) {
                queue_capture("02-visor-streaming", 0);
                auto_stage = 3;
            } else if (!replay_data || replay_pos >= replay_len) {
                queue_capture("02-visor-streaming", 0);
                auto_stage = 3;
            }
            break;
        case 3:
            if (capture_done("02-visor-streaming")) auto_stage = 4;
            break;
        case 4: /* natural replay completion only (pump_replay) */
            if (!replay_data || replay_pos >= replay_len) {
                queue_capture("03-visor-brief", 1);
                auto_stage = 5;
            }
            break;
        case 5:
            if (capture_done("03-visor-brief")) {
                b = find_label("LOADOUT");
                if (b >= 0) ouil_activate(O, b);
                log_new_events();
                auto_stage = 6;
            }
            break;
        case 6:
            queue_capture("04-visor-loadout", 1);
            auto_stage = 7;
            break;
        case 7:
            if (capture_done("04-visor-loadout")) {
                /* PISTOL is owned from spawn: equip succeeds,
                 * the dispatch closes the visor (stage 8). */
                b = find_label("PISTOL");
                if (b >= 0) ouil_activate(O, b);
                log_new_events();
                auto_mark_tic = tic_count;
                auto_stage = 8;
            }
            break;
        case 8: /* visor closed by the equip dispatch */
            if (!OUIL_IsOpen() && tic_count >= auto_mark_tic + 10) {
                set_open(1); /* reopen to pick the tracked target */
                auto_mark_tic = tic_count;
                auto_stage = 9;
            }
            break;
        case 9:
            if (tic_count >= auto_mark_tic + 5) {
                b = find_label("NAV");
                if (b >= 0) ouil_activate(O, b);
                log_new_events();
                auto_mark_tic = tic_count;
                auto_stage = 10;
            }
            break;
        case 10:
            if (tic_count >= auto_mark_tic + 5) {
                b = find_label("EXIT");
                if (b >= 0) ouil_activate(O, b);
                log_new_events();
                auto_mark_tic = tic_count;
                auto_stage = 11;
            }
            break;
        case 11: /* closed by the track dispatch; compass is live */
            if (!OUIL_IsOpen() && tic_count >= auto_mark_tic + 5) {
                /* wait past the close-clear so the capture is a
                 * real gameplay frame with the compass strip */
                queue_capture("05-compass-hud", 4);
                auto_stage = 12;
            }
            break;
        case 12:
            if (capture_done("05-compass-hud")) {
                auto_quit_tic = tic_count + 20;
                auto_stage = 13;
            }
            break;
        case 13:
            if (tic_count >= auto_quit_tic) {
                fprintf(stderr, "[openui] auto script done; quitting\n");
                I_Quit();
            }
            break;
        default:
            break;
    }
}

/* --- Milestone 5 showcase drive ----------------------------------------
 * -openui-showcase: a real, lively ~42 s (1470 tics at 35 fps) E1M1
 * gameplay sequence driven through the engine event queue
 * (OUIL_PostGameKey): forward/turn/fire/weapon inputs are posted
 * exactly like a player's keys, so the view, monsters, radar blips
 * and compass all move for real. Four acts:
 *   Act 1 (tics 0-350):    cruise + turns, translucent radar live
 *   Act 2 (350-700):       voice MEDKIT card + @TrackTarget medkit;
 *                          compass tracks live as the player turns
 *   Act 3 (700-1050):      synthetic FLANK alert mid-combat; at tic
 *                          875 F fires the primary action (tracks the
 *                          hostile, dismisses the card) while turning
 *   Act 4 (1050-1470):     voice THREAT card (HP bar + [F] EQUIP
 *                          SHOTGUN); at tic 1330 radar toggles off and
 *                          tracking clears for a clean final lap
 * Ends by closing the RGB recorder and quitting (I_Quit). */
#define OUIL_SHOWCASE_TICS 1470
static int showcase_started;
static int showcase_t0;
static int sc_beat_medkit, sc_beat_flank, sc_beat_f1;
static int sc_beat_threat, sc_beat_f2, sc_beat_clean;
static unsigned char synth_down[OUIL_NUM_SCANCODES];

static void synth_key(int scancode, int down) {
    if (scancode < 0 || scancode >= OUIL_NUM_SCANCODES) return;
    if (synth_down[scancode] == (unsigned char)(down ? 1 : 0)) return;
    synth_down[scancode] = down ? 1 : 0;
    OUIL_PostGameKey(scancode, down);
}

static void synth_release_all(void) {
    int i;
    for (i = 0; i < OUIL_NUM_SCANCODES; i++) synth_key(i, 0);
}

static void showcase_drive(int t) {
    int fwd = 1, left = 0, right = 0, fire = 0;
    if ((t >= 35 && t < 50) || (t >= 210 && t < 228) ||
        (t >= 520 && t < 538) || (t >= 1150 && t < 1168))
        left = 1;
    if ((t >= 120 && t < 138) || (t >= 300 && t < 318) ||
        (t >= 800 && t < 818) || (t >= 1400 && t < 1418))
        right = 1;
    if (t >= 350 && t < 382) { fwd = 1; right = 1; } /* turn to medkit */
    if (t >= 700 && t < 735) { fwd = 1; right = 1; } /* combat near flank */
    if (t >= 875 && t < 908) { fwd = 1; left = 1; }  /* swing onto hostile */
    if (t > 120) fire = (t % 70) < 16; /* periodic pistol bursts */
    synth_key(SDL_SCANCODE_UP, fwd);
    synth_key(SDL_SCANCODE_LEFT, left);
    synth_key(SDL_SCANCODE_RIGHT, right);
    synth_key(SDL_SCANCODE_LCTRL, fire);
    /* brief fist/pistol swaps so the weapon visibly changes */
    synth_key(SDL_SCANCODE_1, t >= 180 && t < 185);
    synth_key(SDL_SCANCODE_2, t >= 240 && t < 245);
}

static void showcase_script(void) {
    int t;
    ouil_game_state_t st;
    ouil_game_event_t ev;
    char card[1024];
    if (!showcase_mode || !hud_mode || !O) return;
    if (!showcase_started) {
        if (!game_in_level()) return;
        showcase_started = 1;
        showcase_t0 = tic_count;
        fprintf(stderr, "[openui] showcase: drive started (tic %d)\n",
                tic_count);
    }
    t = tic_count - showcase_t0;
    if (t < 0) return;
    if (t >= OUIL_SHOWCASE_TICS) {
        synth_release_all();
        record_close();
        fprintf(stderr, "[openui] showcase: done (%d tics); quitting\n", t);
        I_Quit();
        return;
    }
    if (!sc_beat_medkit && t >= 350) { /* Act 2: voice medkit card */
        int dist = 13, bearing = 30;
        const char *dir = "RIGHT";
        sc_beat_medkit = 1;
        memset(&st, 0, sizeof(st));
        OUIL_GameSample(&st);
        if (st.nearest_medkit.found) {
            dist = st.nearest_medkit.dist;
            bearing = st.nearest_medkit.bearing_deg;
        }
        if (bearing > 15) dir = "RIGHT";
        else if (bearing < -15) dir = "LEFT";
        else dir = "AHEAD";
        snprintf(card, sizeof(card),
                 "root = Stack([badge, txt, act])\n"
                 "badge = Tag(\"MEDKIT\", \"green\")\n"
                 "txt = TextContent(\"MEDKIT %dm %s\")\n"
                 "act = Button(\"[F] TRACK\", @TrackTarget(\"medkit\"), \"primary\")\n",
                 dist, dir);
        iris_dismiss();
        iris_queue_card(card, strlen(card));
        OUIL_GameExec("TrackTarget", "medkit");
        fprintf(stderr, "[openui] showcase: voice medkit card\n");
    }
    if (!sc_beat_flank && t >= 700) { /* Act 3: real FLANK alert */
        sc_beat_flank = 1;
        memset(&st, 0, sizeof(st));
        OUIL_GameSample(&st);
        st.flank_count = 1;
        st.flank_dist_m = 8;
        st.flank_bearing = -170;
        memset(&ev, 0, sizeof(ev));
        ev.type = OUIL_EV_FLANK;
        snprintf(ev.name, sizeof(ev.name), "FLANK");
        snprintf(ev.arg, sizeof(ev.arg), "enemy");
        ev.value = 8;
        ev.aux = -170;
        emit_event_ndjson(&ev, &st);
        iris_queue_event(&ev, &st);
        fprintf(stderr, "[openui] showcase: FLANK alert\n");
    }
    if (!sc_beat_f1 && t >= 875) { /* Act 3: F tracks, card dismisses */
        sc_beat_f1 = 1;
        iris_primary_action();
        fprintf(stderr, "[openui] showcase: F -> track hostile\n");
    }
    if (!sc_beat_threat && t >= 1050) { /* Act 4: voice threat card */
        int hp = 63, dist = 12, bearing = -170;
        const char *dir = "BEHIND";
        sc_beat_threat = 1;
        memset(&st, 0, sizeof(st));
        OUIL_GameSample(&st);
        if (st.health > 0) hp = st.health;
        if (st.nearest_enemy.found) {
            dist = st.nearest_enemy.dist;
            bearing = st.nearest_enemy.bearing_deg;
        }
        if (bearing >= -15 && bearing <= 15) dir = "AHEAD";
        else if (bearing > 15 && bearing < 115) dir = "RIGHT";
        else if (bearing < -15 && bearing > -115) dir = "LEFT";
        else dir = "BEHIND";
        snprintf(card, sizeof(card),
                 "root = Stack([badge, row, act])\n"
                 "badge = Tag(\"THREAT\", \"red\")\n"
                 "row = Row([txt, hp])\n"
                 "txt = TextContent(\"%dm %s\")\n"
                 "hp = Progress(\"HP %d\", %d, 100)\n"
                 "act = Button(\"[F] EQUIP SHOTGUN\", @EquipWeapon(\"shotgun\"), \"primary\")\n",
                 dist, dir, hp, hp);
        iris_dismiss();
        iris_queue_card(card, strlen(card));
        fprintf(stderr, "[openui] showcase: voice threat card\n");
    }
    if (!sc_beat_f2 && t >= 1230) { /* Act 4: F runs the equip button */
        sc_beat_f2 = 1;
        iris_primary_action();
        fprintf(stderr, "[openui] showcase: F -> equip shotgun\n");
    }
    if (!sc_beat_clean && t >= 1330) { /* Act 4: radar off, clean view */
        sc_beat_clean = 1;
        iris_dismiss();
        OUIL_GameExec("TrackTarget", "none");
        OUIL_GameExec("ToggleRadar", "");
        OUIL_GameRefreshHUD();
        fprintf(stderr, "[openui] showcase: radar off, clean gameplay\n");
    }
    showcase_drive(t);
}

/* Modal RGB clip driver (Milestone 5, Tokyo demo): when recording a
 * modal replay, open the visor shortly after launch and press a few
 * real buttons on a schedule so Tabs/cards/chart/buttons visibly
 * update across the 10 s clip. Quitting is via -openui-quit-after. */
static int modal_opened;
static void record_modal_script(void) {
    int b = -1;
    if (!record_file || hud_mode || !replay_mode || !O) return;
    if (!open_flag) {
        if (!modal_opened && tic_count >= 8) {
            modal_opened = 1;
            set_open(1);
            fprintf(stderr, "[openui] record: modal visor opened\n");
        }
        return;
    }
    if (tic_count == 90) b = find_label("Sunday");
    else if (tic_count == 170) b = find_label("+Y1000 food");
    else if (tic_count == 230) b = find_label("+Y1000 fun");
    else if (tic_count == 290) b = find_label("Saturday");
    /* scroll so the budget BarChart / cards pass through the
     * 152px-tall visor during the clip, then back to the top */
    if (tic_count == 205) ouil_scroll(O, 150);
    else if (tic_count == 265) ouil_scroll(O, 170);
    else if (tic_count == 325) ouil_scroll(O, -320);
    if (b >= 0) {
        ouil_activate(O, b);
        log_new_events();
        fprintf(stderr, "[openui] record: modal button %d at tic %d\n",
                b, tic_count);
    }
}

void OUIL_Pump(void) {
    if (!O) return;
    tic_count++;
    if (live_mode) pump_live();
    else if (replay_mode) pump_replay();
    if (hud_mode) {
        iris_poll_events();
        iris_feed_pending();
        iris_check_dismiss();
    }
    /* live $game_* telemetry: fresh every few tics (OUIL_GameSample
     * itself caches the scan; the compass samples on demand) */
    if (tic_count % 3 == 0) sync_game_state();
    log_new_events();
    showcase_script();
    record_modal_script();
    auto_script();
    if (quit_after_tics > 0 && tic_count >= quit_after_tics) {
        fprintf(stderr, "[openui] quit-after reached\n");
        I_Quit();
    }
}

static void ensure_lut(const unsigned char *pal) {
    int c, p;
    if (lut_valid && memcmp(last_palette, pal, 256 * 4) == 0) return;
    for (c = 0; c < 256; c++) {
        unsigned char r, g, b;
        long best = 1L << 60;
        int bestp = 0;
        ouil_palette_rgb(c, &r, &g, &b);
        for (p = 0; p < 256; p++) {
            long dr = (long)r - pal[p * 4 + 0];
            long dg = (long)g - pal[p * 4 + 1];
            long db = (long)b - pal[p * 4 + 2];
            long d = dr * dr + dg * dg + db * db;
            if (d < best) { best = d; bestp = p; }
        }
        render_lut[c] = (unsigned char)bestp;
    }
    /* darkened copy of the current PLAYPAL for the 3D margin
     * outside the visor (index -> nearest darkened entry) */
    for (c = 0; c < 256; c++) {
        long best = 1L << 60;
        int bestp = 0;
        for (p = 0; p < 256; p++) {
            long dr = (long)(pal[c * 4 + 0] * 55 / 100) - pal[p * 4 + 0];
            long dg = (long)(pal[c * 4 + 1] * 55 / 100) - pal[p * 4 + 1];
            long db = (long)(pal[c * 4 + 2] * 55 / 100) - pal[p * 4 + 2];
            long d = dr * dr + dg * dg + db * db;
            if (d < best) { best = d; bestp = p; }
        }
        dark_lut[c] = (unsigned char)bestp;
    }
    memcpy(last_palette, pal, 256 * 4);
    lut_valid = 1;
}

static void vbuf_px(unsigned char *vbuf, int w, int h, int x, int y,
                    unsigned char col) {
    if (x < 0 || y < 0 || x >= w || y >= h) return;
    vbuf[y * w + x] = col;
}

/* Industrial visor frame: 1px near-black outer bevel, 1px amber
 * border on the inset edge, steel inner hairline, and short
 * corner brackets. */
static void draw_visor_frame(unsigned char *vbuf, int w, int h) {
    int x0 = OUIL_INSET_X, y0 = OUIL_INSET_Y;
    int x1 = x0 + OUIL_INSET_W - 1, y1 = y0 + OUIL_INSET_H - 1;
    unsigned char black = render_lut[OUIL_P_BLACK];
    unsigned char amber = render_lut[OUIL_P_PINK];
    unsigned char gold = render_lut[OUIL_P_GOLD];
    unsigned char steel = render_lut[OUIL_P_BORDER];
    int i;
    for (i = x0 - 1; i <= x1 + 1; i++) {
        vbuf_px(vbuf, w, h, i, y0 - 1, black);
        vbuf_px(vbuf, w, h, i, y1 + 1, black);
    }
    for (i = y0 - 1; i <= y1 + 1; i++) {
        vbuf_px(vbuf, w, h, x0 - 1, i, black);
        vbuf_px(vbuf, w, h, x1 + 1, i, black);
    }
    for (i = x0; i <= x1; i++) {
        vbuf_px(vbuf, w, h, i, y0, amber);
        vbuf_px(vbuf, w, h, i, y1, amber);
        vbuf_px(vbuf, w, h, i, y0 + 1, steel);
        vbuf_px(vbuf, w, h, i, y1 - 1, steel);
    }
    for (i = y0; i <= y1; i++) {
        vbuf_px(vbuf, w, h, x0, i, amber);
        vbuf_px(vbuf, w, h, x1, i, amber);
        vbuf_px(vbuf, w, h, x0 + 1, i, steel);
        vbuf_px(vbuf, w, h, x1 - 1, i, steel);
    }
    for (i = 0; i < 10; i++) {
        vbuf_px(vbuf, w, h, x0 + i, y0, gold);
        vbuf_px(vbuf, w, h, x1 - i, y0, gold);
        vbuf_px(vbuf, w, h, x0 + i, y1, gold);
        vbuf_px(vbuf, w, h, x1 - i, y1, gold);
        vbuf_px(vbuf, w, h, x0, y0 + i, gold);
        vbuf_px(vbuf, w, h, x1, y0 + i, gold);
        vbuf_px(vbuf, w, h, x0, y1 - i, gold);
        vbuf_px(vbuf, w, h, x1, y1 - i, gold);
    }
}

void OUIL_Render(unsigned char *vbuf, int w, int h,
                 const void *palette_rgba) {
    const unsigned char *pal = (const unsigned char *)palette_rgba;
    int i;
    if (!O || !vbuf || !pal) return;
    if (hud_mode) {
        /* non-blocking corner card only; the rest of the frame
         * (center view, weapon, status bar) is left untouched */
        OUIL_PaintHudCorner(vbuf, w, h, palette_rgba);
        return;
    }
    if (!open_flag) return;
    ensure_lut(pal);

    if (w == 320 && h == 200) {
        int x, y;
        ouil_render(O, inset_idx, OUIL_INSET_W, OUIL_INSET_H);
        /* darken the live 3D margin outside the visor (status bar
         * at y>=168 stays 100% untouched) */
        for (y = 0; y < OUIL_INSET_Y + OUIL_INSET_H + 1; y++) {
            for (x = 0; x < OUIL_INSET_X; x++)
                vbuf[y * w + x] = dark_lut[vbuf[y * w + x]];
            for (x = OUIL_INSET_X + OUIL_INSET_W + 1; x < w; x++)
                vbuf[y * w + x] = dark_lut[vbuf[y * w + x]];
        }
        for (y = 0; y < OUIL_INSET_H; y++)
            for (x = 0; x < OUIL_INSET_W; x++)
                vbuf[(OUIL_INSET_Y + y) * w + (OUIL_INSET_X + x)] =
                    render_lut[inset_idx[y * OUIL_INSET_W + x]];
        draw_visor_frame(vbuf, w, h);
        (void)i;
    } else {
        /* generic size: render small into scratch then nearest-copy */
        unsigned char small[320 * 200];
        int x, y;
        ouil_render(O, small, 320, 200);
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++)
                vbuf[y * w + x] = render_lut[small[(y * 200 / h) * 320 +
                                                   (x * 320 / w)]];
    }
}

/* Called from I_FinishUpdate while closed: on the first frame
 * after closing, clear the view area once so no stale visor pixels
 * survive (the game repaints its view on the next frames, but
 * border strips it does not redraw every frame would otherwise
 * keep stale overlay pixels).
 *
 * Rows y>=168 (the 32px DOOM status bar) are NEVER cleared here:
 * this runs after D_Display() already drew the status bar, and
 * the status bar only diff-redraws changed numbers on later
 * frames, so clearing it would blank its background/face/arms
 * panel. The inset visor only paints y=10..162, so clearing
 * y<168 covers every pixel it touched. */
#define OUIL_STATUS_BAR_Y 168
void OUIL_PostCloseClear(unsigned char *vbuf, int w, int h) {
    int rows, y;
    if (!just_closed || !vbuf) return;
    just_closed = 0;
    rows = h < OUIL_STATUS_BAR_Y ? h : OUIL_STATUS_BAR_Y;
    for (y = 0; y < rows; y++)
        memset(vbuf + (size_t)y * (size_t)w, 0, (size_t)w);
}

/* Fulfil queued captures from the actual framebuffer after
 * composition (overlay painted if open, game if closed), using
 * the actual current palette, before presentation. Called every
 * I_FinishUpdate; a no-op when the queue is empty. */
void OUIL_CaptureQueued(unsigned char *vbuf, int w, int h,
                        const void *palette_rgba) {
    int i;
    if (!vbuf || !palette_rgba || w != 320 || h != 200) return;
    for (i = 0; i < cap_queue_len; i++) {
        cap_entry_t *e = &cap_queue[i];
        if (e->done) continue;
        if (e->wait > 0) { e->wait--; continue; }
        write_ppm(e->stage, vbuf, w, h,
                  (const unsigned char *)palette_rgba, 0);
        e->done = 1;
    }
    /* Milestone 5: record the fully composited presented frame
     * (HUD card + radar + compass, or the modal visor) as RGB24. */
    record_frame(vbuf, w, h, (const unsigned char *)palette_rgba);
}

/* Viewport anchor with headless fallback: engine values when the
 * renderer has sized the view, else (14,10,292) so the radar sits
 * at (18,14) and the card at (184,14) in unit tests. */
static int hud_vx(void) { return scaledviewwidth > 0 ? viewwindowx : 14; }
static int hud_vy(void) { return scaledviewwidth > 0 ? viewwindowy : 10; }
static int hud_vw(void) { return scaledviewwidth > 0 ? scaledviewwidth : 292; }

/* Darken one 3D pixel behind a translucent OUIL_P_GLASS backing:
 * DOOM's native colormaps at level 20 when available, else the
 * darkened-playpal LUT (headless unit tests, colormaps == NULL). */
static unsigned char glass_pixel(unsigned char dst) {
    if (colormaps) return colormaps[20 * 256 + dst];
    return dark_lut[dst];
}

/* Threat/motion radar (top-left 44x44): translucent backing, 1px
 * steel hairline, centre up-chevron, and 2x2 colour-coded blips in
 * player-heading-relative coordinates (ahead = up, right = right).
 * Called every presented frame (via OUIL_PaintHudCorner) while the
 * radar is on; toggling off leaves the rect to the next viewport
 * repaint, so no residue survives. */
void OUIL_PaintRadar(unsigned char *vbuf, int w, int h,
                       const void *palette_rgba) {
    ouil_game_state_t st;
    int x, y, i, count;
    /* strictly inside the 3D viewport: (viewwindowx+4, viewwindowy+4) */
    int rx = hud_vx() + 4, ry = hud_vy() + 4;
    int cx = rx + OUIL_RADAR_W / 2;
    int cy = ry + OUIL_RADAR_H / 2;
    unsigned char steel;
    if (!O || !hud_mode || !vbuf || !palette_rgba || w != 320 || h != 200)
        return;
    memset(&st, 0, sizeof(st));
    if (!OUIL_GameSample(&st) || !st.in_level || !st.radar_on) return;
    ensure_lut((const unsigned char *)palette_rgba);
    steel = render_lut[OUIL_P_BORDER];
    for (y = 0; y < OUIL_RADAR_H; y++)
        for (x = 0; x < OUIL_RADAR_W; x++) {
            int vx = rx + x, vy = ry + y;
            vbuf[vy * w + vx] = glass_pixel(vbuf[vy * w + vx]);
        }
    for (x = 0; x < OUIL_RADAR_W; x++) {
        vbuf_px(vbuf, w, h, rx + x, ry, steel);
        vbuf_px(vbuf, w, h, rx + x, ry + OUIL_RADAR_H - 1, steel);
    }
    for (y = 0; y < OUIL_RADAR_H; y++) {
        vbuf_px(vbuf, w, h, rx, ry + y, steel);
        vbuf_px(vbuf, w, h, rx + OUIL_RADAR_W - 1, ry + y, steel);
    }
    /* centre chevron pointing UP (player heading) */
    {
        unsigned char up = render_lut[OUIL_P_WHITE];
        int dx;
        vbuf_px(vbuf, w, h, cx, cy - 3, up);
        for (dx = -1; dx <= 1; dx++) vbuf_px(vbuf, w, h, cx + dx, cy - 2, up);
        for (dx = -2; dx <= 2; dx++) vbuf_px(vbuf, w, h, cx + dx, cy - 1, up);
        vbuf_px(vbuf, w, h, cx, cy, up);
    }
    count = st.nearby_count;
    if (count < 0) count = 0;
    if (count > OUIL_MAX_BLIPS) count = OUIL_MAX_BLIPS;
    for (i = 0; i < count; i++) {
        const ouil_game_blip_t *b = &st.nearby[i];
        double rad, rr;
        int bx, by, col;
        unsigned char pix;
        switch (b->kind) {
            case OUIL_BLIP_MEDKIT: col = OUIL_P_GREEN; break;
            case OUIL_BLIP_KEY: col = OUIL_P_GOLD; break;
            case OUIL_BLIP_AMMO: col = OUIL_P_BLUE; break;
            case OUIL_BLIP_MONSTER:
            default:
                col = b->alert ? OUIL_P_BAR4 : OUIL_P_RED;
                break;
        }
        pix = render_lut[col];
        rad = (double)b->bearing * 3.14159265358979 / 180.0;
        rr = (double)b->dist_m / (double)OUIL_RADAR_RANGE_M * 20.0;
        if (rr > 20.0) rr = 20.0;
        bx = cx + (int)(sin(rad) * rr + (sin(rad) >= 0 ? 0.5 : -0.5));
        by = cy - (int)(cos(rad) * rr + (cos(rad) >= 0 ? 0.5 : -0.5));
        if (bx < rx + 1) bx = rx + 1;
        if (bx > rx + OUIL_RADAR_W - 3) bx = rx + OUIL_RADAR_W - 3;
        if (by < ry + 1) by = ry + 1;
        if (by > ry + OUIL_RADAR_H - 3) by = ry + OUIL_RADAR_H - 3;
        vbuf_px(vbuf, w, h, bx, by, pix);
        vbuf_px(vbuf, w, h, bx + 1, by, pix);
        vbuf_px(vbuf, w, h, bx, by + 1, pix);
        vbuf_px(vbuf, w, h, bx + 1, by + 1, pix);
    }
}

/* Paint the IRIS mini-HUD card anchored inside the viewport's
 * top-right (118x38 max) plus the threat radar. Compositing is truly
 * translucent: OUIL_P_TRANSPARENT leaves the 3D pixel untouched,
 * OUIL_P_GLASS darkens it through the engine colormaps, and every
 * other index maps to PLAYPAL as before. The painted height
 * auto-tightens to the last non-transparent row (typically
 * 20-30px, no chrome header). On dismissal nothing is erased
 * here: iris_dismiss
 * already repainted the border via OUIL_GameRefreshHUD and the
 * next D_Display repaints the viewport over the card pixels. */
void OUIL_PaintHudCorner(unsigned char *vbuf, int w, int h,
                         const void *palette_rgba) {
    const unsigned char *pal = (const unsigned char *)palette_rgba;
    int x, y, i, used_h = 0;
    if (!O || !vbuf || !pal || w != 320 || h != 200) return;
    if (!hud_mode) return;
    ensure_lut(pal);
    OUIL_PaintRadar(vbuf, w, h, palette_rgba);
    if (hud_just_hidden) {
        hud_just_hidden = 0; /* border refresh already done at dismiss */
        return;
    }
    if (!hud_visible) return;
    ouil_render(O, hud_idx, OUIL_HUD_W, OUIL_HUD_H);
    for (y = OUIL_HUD_H - 1; y >= 0; y--) {
        int any = 0;
        for (x = 0; x < OUIL_HUD_W; x++)
            if (hud_idx[y * OUIL_HUD_W + x] != OUIL_P_TRANSPARENT) { any = 1; break; }
        if (any) { used_h = y + 1; break; }
    }
    if (used_h <= 0) return;
    {
        /* strictly inside the viewport: right edge vx+vw-4, top
         * vy+4 (pushed below the 10px compass strip when active) */
        char clabel[24];
        int cdist = 0, cbearing = 0;
        int card_x = hud_vx() + hud_vw() - 4 - OUIL_HUD_W;
        int card_y = hud_vy() + 4;
        if (OUIL_GameGetTracked(clabel, sizeof(clabel), &cdist, &cbearing))
            card_y += 12;
        if (card_x < hud_vx()) card_x = hud_vx();
        if (card_y < hud_vy()) card_y = hud_vy();
    for (y = 0; y < used_h; y++)
        for (x = 0; x < OUIL_HUD_W; x++) {
            unsigned char idx = hud_idx[y * OUIL_HUD_W + x];
            int vx = card_x + x, vy = card_y + y;
            if (idx == OUIL_P_TRANSPARENT) continue; /* see-through */
            if (idx == OUIL_P_GLASS) {
                vbuf[vy * w + vx] = glass_pixel(vbuf[vy * w + vx]);
            } else {
                vbuf[vy * w + vx] = render_lut[idx];
            }
        }
    /* gold corner ticks on the (tightened) card frame */
    {
        unsigned char gold = render_lut[OUIL_P_GOLD];
        int x0 = card_x, y0 = card_y;
        int x1 = x0 + OUIL_HUD_W - 1, y1 = y0 + used_h - 1;
        int tick = 6;
        if (tick > used_h) tick = used_h;
        for (i = 0; i < tick; i++) {
            vbuf_px(vbuf, w, h, x0 + i, y0, gold);
            vbuf_px(vbuf, w, h, x1 - i, y0, gold);
            vbuf_px(vbuf, w, h, x0 + i, y1, gold);
            vbuf_px(vbuf, w, h, x1 - i, y1, gold);
            vbuf_px(vbuf, w, h, x0, y0 + i, gold);
            vbuf_px(vbuf, w, h, x1, y0 + i, gold);
            vbuf_px(vbuf, w, h, x0, y1 - i, gold);
            vbuf_px(vbuf, w, h, x1, y1 - i, gold);
        }
    }
    }
}

/* First-open hint for replay demos: a small strip painted into the
 * game frame (after game composition, before present) until the
 * overlay has been opened once. */
void OUIL_PaintHint(unsigned char *vbuf, int w, int h,
                    const void *palette_rgba) {
    const char *msg = "press ` or F9 for the OpenUI demo";
    int tw, x, y, i, xx, yy;
    unsigned char bg, fg;
    if (!O || !replay_mode || hud_mode || ever_opened || !vbuf ||
        !palette_rgba || w != 320 || h != 200)
        return;
    ensure_lut((const unsigned char *)palette_rgba);
    tw = (int)strlen(msg) * 8;
    x = (w - tw) / 2;
    y = h - 48;
    bg = render_lut[OUIL_P_BLACK];
    fg = render_lut[OUIL_P_GOLD];
    for (yy = y - 3; yy < y + 11; yy++)
        for (xx = x - 5; xx < x + tw + 5; xx++)
            if (xx >= 0 && xx < w && yy >= 0 && yy < h)
                vbuf[yy * w + xx] = bg;
    for (i = 0; msg[i]; i++) {
        unsigned char ch = (unsigned char)msg[i];
        int gx, gy;
        if (ch >= 128) ch = '?';
        for (gy = 0; gy < 8; gy++) {
            unsigned char bits = (unsigned char)font8x8_basic[ch][gy];
            for (gx = 0; gx < 8; gx++) {
                if ((bits >> gx) & 1)
                    vbuf[(y + gy) * w + (x + i * 8 + gx)] = fg;
            }
        }
    }
}

/* 5x7 text into the game frame (mini-HUD font, 6px advance). */
static void compass_text(unsigned char *vbuf, int w, int h, int x, int y,
                         const char *s, unsigned char col) {
    int i, gx, gy;
    for (i = 0; s[i]; i++) {
        unsigned char ch = (unsigned char)s[i];
        int idx = (int)ch - 32;
        if (idx < 0 || idx > 94) idx = '?' - 32;
        for (gy = 0; gy < 7; gy++) {
            unsigned char bits = font5x7_basic[idx][gy];
            for (gx = 0; gx < 5; gx++) {
                if ((bits >> gx) & 1)
                    vbuf_px(vbuf, w, h, x + i * 6 + gx, y + gy, col);
            }
        }
    }
}

/* Persistent waypoint compass (visor closed): translucent diegetic
 * strip at top-center (~10px tall, 5x7 font), e.g.
 * [ WAYPOINT: EXIT  48m  >>> ], with the arrow updating live from
 * the tracked bearing. The backing darkens the 3D scene through
 * the colormaps (OUIL_P_GLASS treatment) instead of an opaque box.
 * Called every presented frame from I_FinishUpdate. */
void OUIL_PaintCompass(unsigned char *vbuf, int w, int h,
                       const void *palette_rgba) {
    char label[24], prefix[64], suffix[32];
    int dist = 0, bearing = 0, tw, x, xx, yy;
    const char *arrow;
    unsigned char steel, gold, green;
    if (!O || open_flag || !vbuf || !palette_rgba || w != 320 || h != 200)
        return;
    if (!OUIL_GameGetTracked(label, sizeof(label), &dist, &bearing))
        return;
    ensure_lut((const unsigned char *)palette_rgba);
    arrow = OUIL_GameCompassArrow(bearing);
    snprintf(prefix, sizeof(prefix), "[ WAYPOINT: %s  %dm  ", label, dist);
    snprintf(suffix, sizeof(suffix), "%s ]", arrow);
    tw = (int)(strlen(prefix) + strlen(suffix)) * 6;
    /* centred inside the 3D viewport (never on the stone border) */
    x = hud_vx() + (hud_vw() - tw) / 2;
    steel = render_lut[OUIL_P_BORDER];
    gold = render_lut[OUIL_P_GOLD];
    green = render_lut[OUIL_P_GREEN];
    for (yy = hud_vy() + 2; yy < hud_vy() + 12; yy++)
        for (xx = x - 5; xx < x + tw + 5; xx++)
            if (xx >= 0 && xx < w && yy >= 0 && yy < h) {
                size_t off = (size_t)yy * (size_t)w + (size_t)xx;
                vbuf[off] = glass_pixel(vbuf[off]);
            }
    for (xx = x - 5; xx < x + tw + 5; xx++) {
        vbuf_px(vbuf, w, h, xx, hud_vy() + 2, steel);
        vbuf_px(vbuf, w, h, xx, hud_vy() + 11, steel);
    }
    compass_text(vbuf, w, h, x, hud_vy() + 3, prefix, gold);
    compass_text(vbuf, w, h, x + (int)strlen(prefix) * 6, hud_vy() + 3, arrow, green);
    compass_text(vbuf, w, h, x + (int)(strlen(prefix) + strlen(arrow)) * 6,
                 hud_vy() + 3, " ]", gold);
}
