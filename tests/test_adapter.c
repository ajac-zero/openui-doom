/*
 * test_adapter.c -- adapter regression tests, compiled by including
 * ouil_doom.c (TU copy in build/test-adapter/) against stub engine
 * boundary functions that record synthetic releases.
 *
 * Part 1 (public API): input ownership transitions — game-held keys
 * released once on entry/focus-loss, repeats and physical releases
 * swallowed while suppressed, no leaked overlay releases after
 * close, grave/F9 repeat does not re-toggle, mouse parity, Esc.
 *
 * Part 2 (internals): replay clock gating — delayed first open
 * (no feeding while closed), pause/reopen without catch-up burst or
 * lost edits, first-open hint only before first open, queued
 * captures taken from the actual presented framebuffer (partial vs
 * complete programs, pattern buffer proves no scratch re-render),
 * and live stdin feeding while the overlay is closed.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "SDL.h"

#include "ouil_doom.h"
#include "ouil_game.h"
#include "ouil_internal.h"

/* --- stubs for the engine boundary --------------------------------- */

static char replay_path_buf[256] = "/tmp/ouil_test_replay.oui";
static char shot_dir_buf[256] = "/tmp/ouil_test_shots";
static int stub_live, stub_replay, stub_shot;
static int stub_modal;

static char *myargv_data[8];
char **myargv = myargv_data;
int myargc = 5;

int M_CheckParm(const char *check) {
    if (strcmp(check, "-openui-live") == 0) return stub_live ? 1 : 0;
    if (strcmp(check, "-openui-modal") == 0) return stub_modal ? 1 : 0;
    return 0;
}
int M_CheckParmWithArgs(const char *check, int num_args) {
    (void)num_args;
    if (strcmp(check, "-openui") == 0 && stub_replay) return 1;
    if (strcmp(check, "-openui-shot") == 0 && stub_shot) return 3;
    return 0;
}

static int quit_calls;
void I_Quit(void) { quit_calls++; }

static int release_key_count[512];
static int release_mouse_calls;

void OUIL_ReleaseGameKey(int scancode) {
    if (scancode >= 0 && scancode < 512) release_key_count[scancode]++;
}
void OUIL_ReleaseGameMouse(void) { release_mouse_calls++; }

/* Milestone 5 showcase driver stub: records synthetic presses. */
static int post_key_count[512];
static int post_key_down_count[512];
void OUIL_PostGameKey(int scancode, int down) {
    if (scancode >= 0 && scancode < 512) {
        post_key_count[scancode]++;
        if (down) post_key_down_count[scancode]++;
    }
}

/* --- stub OUIL_Game* bridge (ouil_game.h) -------------------------- */

static ouil_game_state_t stub_state;
static int stub_exec_ret = 1;
static int stub_exec_calls;
static char stub_exec_action[64];
static char stub_exec_arg[64];
static int stub_refresh_count;
static int stub_tracked_active;
static char stub_tracked_label[24];
static int stub_tracked_dist;
static int stub_tracked_bearing;

int OUIL_GameSample(ouil_game_state_t *out) {
    if (!out) return 0;
    *out = stub_state;
    return stub_state.in_level;
}

int OUIL_GameExec(const char *action, const char *arg) {
    stub_exec_calls++;
    snprintf(stub_exec_action, sizeof(stub_exec_action), "%s",
             action ? action : "");
    snprintf(stub_exec_arg, sizeof(stub_exec_arg), "%s", arg ? arg : "");
    if (action && strcmp(action, "CloseVisor") == 0) return 2;
    if (action && strcmp(action, "ToggleRadar") == 0)
        stub_state.radar_on = !stub_state.radar_on;
    return stub_exec_ret;
}

void OUIL_GameRefreshHUD(void) { stub_refresh_count++; }

int OUIL_GameGetTracked(char *label_buf, size_t cap,
                        int *dist_out, int *bearing_deg_out) {
    if (!stub_tracked_active) return 0;
    if (label_buf && cap)
        snprintf(label_buf, cap, "%s", stub_tracked_label);
    if (dist_out) *dist_out = stub_tracked_dist;
    if (bearing_deg_out) *bearing_deg_out = stub_tracked_bearing;
    return 1;
}

const char *OUIL_GameCompassArrow(int bearing_deg) {
    if (bearing_deg <= -60) return "<<<";
    if (bearing_deg < -15) return "<";
    if (bearing_deg <= 15) return "^";
    if (bearing_deg <= 60) return ">";
    return ">>>";
}

static void reset_stub_game(void) {
    memset(&stub_state, 0, sizeof(stub_state));
    stub_exec_ret = 1;
    stub_exec_calls = 0;
    stub_exec_action[0] = 0;
    stub_exec_arg[0] = 0;
    stub_refresh_count = 0;
    stub_tracked_active = 0;
    stub_tracked_label[0] = 0;
    stub_tracked_dist = 0;
    stub_tracked_bearing = 0;
}

/* the adapter translation unit under test */
#include "ouil_doom.c"

/* engine viewport globals stub: zero = fallback anchor
 * (vx=14, vy=10, vw=292 -> radar (18,14), card (184,14,118)) */
int viewwindowx;
int viewwindowy;
int scaledviewwidth;

/* engine colormaps stub: NULL = dark_lut fallback; tests may point
 * this at fake_colormaps to verify level-20 compositing exactly */
lighttable_t *colormaps = NULL;
static unsigned char fake_colormaps[32 * 256];

/* --- scaffolding ---------------------------------------------------- */

static int checks, failures;

#define CHECK(cond, msg) do { \
    checks++; \
    if (!(cond)) { \
        failures++; \
        printf("FAIL: %s (line %d)\n", msg, __LINE__); \
    } \
} while (0)

static void reset_releases(void) {
    memset(release_key_count, 0, sizeof(release_key_count));
    release_mouse_calls = 0;
}

static int kd(int sc) { return OUIL_HandleKey(sc, 1, 0); }
static int ku(int sc) { return OUIL_HandleKey(sc, 0, 0); }
static int bd(int b) { return OUIL_HandleMouseButton(b, 1, 10, 10, 320, 200); }
static int bu(int b) { return OUIL_HandleMouseButton(b, 0, 10, 10, 320, 200); }

#define GRAVE SDL_SCANCODE_GRAVE
#define F9 SDL_SCANCODE_F9
#define W SDL_SCANCODE_W
#define A SDL_SCANCODE_A
#define ESC SDL_SCANCODE_ESCAPE
#define LEFTB SDL_BUTTON_LEFT

static void ensure_closed(void) {
    kd(GRAVE); ku(GRAVE); kd(F9); ku(F9);
    if (OUIL_IsOpen()) { kd(GRAVE); ku(GRAVE); }
}

/* --- part 1: ownership transitions (public API) --------------------- */

static void test_held_movement_across_open(void) {
    reset_releases();
    CHECK(!OUIL_IsOpen(), "starts closed");
    CHECK(kd(W) == 0, "closed: W press delivered to game");
    CHECK(kd(W) == 0, "closed: W repeat delivered (game handles repeats)");
    CHECK(release_key_count[W] == 0, "no synthetic release while closed");
    CHECK(kd(GRAVE) == 1, "grave consumed");
    CHECK(OUIL_IsOpen(), "grave opens overlay");
    CHECK(release_key_count[W] == 1, "game-held W released exactly once on entry");
    CHECK(kd(W) == 1, "held W repeat swallowed while open");
    CHECK(release_key_count[W] == 1, "still exactly one synthetic release");
    CHECK(ku(W) == 1, "physical W release swallowed");
    CHECK(release_key_count[W] == 1, "release not repeated on physical up");
    CHECK(kd(W) == 1, "W pressed inside overlay is consumed");
    CHECK(ku(GRAVE) == 1, "grave release consumed");
    CHECK(kd(GRAVE) == 1, "grave closes overlay");
    CHECK(!OUIL_IsOpen(), "overlay closed");
    CHECK(ku(W) == 1, "overlay-held W release swallowed after close (no leak)");
    CHECK(kd(W) == 0, "fresh W press delivered to game again");
    CHECK(ku(W) == 0, "fresh W release delivered to game");
    CHECK(release_key_count[W] == 1, "exactly one synthetic release overall");
}

static void test_toggle_repeat(void) {
    reset_releases();
    ensure_closed();
    CHECK(kd(GRAVE) == 1 && OUIL_IsOpen(), "grave down opens");
    CHECK(kd(GRAVE) == 1 && OUIL_IsOpen(), "grave repeat does not re-toggle");
    CHECK(kd(GRAVE) == 1 && OUIL_IsOpen(), "second repeat still open");
    CHECK(ku(GRAVE) == 1, "grave up consumed");
    CHECK(kd(F9) == 1 && !OUIL_IsOpen(), "F9 closes");
    CHECK(kd(F9) == 1 && !OUIL_IsOpen(), "F9 repeat does not re-toggle");
    CHECK(ku(F9) == 1, "F9 up consumed");
    CHECK(kd(F9) == 1 && OUIL_IsOpen(), "fresh F9 press opens again");
    CHECK(ku(F9) == 1, "F9 up consumed");
    CHECK(kd(GRAVE) == 1 && !OUIL_IsOpen(), "fresh grave closes");
    CHECK(ku(GRAVE) == 1, "grave up consumed");
}

static void test_focus_loss(void) {
    reset_releases();
    ensure_closed();
    CHECK(kd(A) == 0, "closed: A delivered to game");
    OUIL_HandleFocusLost();
    CHECK(release_key_count[A] == 1, "focus loss releases held key once");
    CHECK(kd(A) == 1, "late repeat after focus loss swallowed");
    CHECK(ku(A) == 1, "late release after focus loss swallowed");
    CHECK(release_key_count[A] == 1, "no second synthetic release");
    CHECK(kd(A) == 0, "fresh A press after focus return delivered");
    CHECK(ku(A) == 0, "fresh A release delivered");
    OUIL_HandleFocusLost();
    CHECK(release_key_count[A] == 1, "focus loss with nothing held releases nothing");
}

static void test_mouse_handoff(void) {
    reset_releases();
    ensure_closed();
    CHECK(bd(LEFTB) == 0, "closed: fire button delivered to game");
    CHECK(kd(GRAVE) == 1 && OUIL_IsOpen(), "open overlay while fire held");
    CHECK(release_mouse_calls == 1, "mouse released exactly once on entry");
    CHECK(bu(LEFTB) == 1, "physical button release swallowed");
    CHECK(release_mouse_calls == 1, "mouse release not repeated");
    CHECK(bd(LEFTB) == 1, "button pressed in overlay consumed");
    CHECK(ku(GRAVE) == 1, "grave up consumed");
    CHECK(kd(GRAVE) == 1 && !OUIL_IsOpen(), "close overlay");
    CHECK(bu(LEFTB) == 1, "overlay-held button release swallowed after close");
    CHECK(bd(LEFTB) == 0, "fresh button press delivered to game");
    CHECK(bu(LEFTB) == 0, "fresh button release delivered to game");
    CHECK(release_mouse_calls == 1, "exactly one synthetic mouse release");
}

static void test_escape_handoff(void) {
    reset_releases();
    ensure_closed();
    CHECK(kd(GRAVE) == 1 && OUIL_IsOpen(), "open overlay");
    CHECK(ku(GRAVE) == 1, "grave up consumed");
    CHECK(kd(ESC) == 1, "Esc consumed by overlay");
    CHECK(!OUIL_IsOpen(), "Esc closes overlay");
    CHECK(ku(ESC) == 1, "Esc release swallowed (overlay-owned press)");
    CHECK(kd(ESC) == 0, "fresh Esc delivered to game (menu)");
    CHECK(ku(ESC) == 0, "Esc release delivered to game");
}

static void test_no_spurious_releases(void) {
    reset_releases();
    ensure_closed();
    CHECK(kd(GRAVE) == 1 && OUIL_IsOpen(), "open with nothing held");
    CHECK(release_mouse_calls == 0, "no mouse release when nothing held");
    {
        int total = 0, i;
        for (i = 0; i < 512; i++) total += release_key_count[i];
        CHECK(total == 0, "no key releases when nothing held");
    }
    CHECK(ku(GRAVE) == 1, "grave up consumed");
    CHECK(kd(GRAVE) == 1 && !OUIL_IsOpen(), "close again");
    (void)quit_calls;
}

/* --- part 2: replay gating, hint, presented-frame captures ---------- */

static const char *TEST_PROG =
    "$x = 100\n"
    "root = Stack([h, note, bump])\n"
    "h = Header(\"Partial Composable Title\", \"rules the stream\")\n"
    "note = Text(\"v\" + $x)\n"
    "bump = Button(\"Bump\", @Set($x, $x + 1000))\n";

static unsigned char test_pal[256 * 4];
static unsigned char vbuf[320 * 200];

static void reset_adapter_state(void) {
    if (OUIL_IsOpen()) set_open(0);
    memset(key_state, 0, sizeof(key_state));
    memset(btn_state, 0, sizeof(btn_state));
    memset(toggle_held, 0, sizeof(toggle_held));
    cap_queue_len = 0;
    replay_pos = 0;
    replay_len = 0;
    stdin_eof = 0;
    ever_opened = 0;
    just_closed = 0;
    auto_stage = 0;
    tic_count = 0;
    last_event_seen = 0;
    draining_events = 0;
    /* modal by default for the Milestone-1/2 tests; HUD tests flip
     * stub_modal back to 0 before OUIL_Init */
    stub_modal = 1;
    hud_mode = 0;
    if (O) ouil_set_hud_mode(O, 0);
    hud_visible = 0;
    hud_pending_active = 0;
    hud_pending_len = hud_pending_pos = 0;
    hud_deadline_tic = -1;
    hud_just_hidden = 0;
    hud_f_held = 0;
    hud_f_consumed = 0;
    hud_r_held = 0;
    hud_next_dismiss_tics = OUIL_IRIS_DISMISS_TICS;
    live_line_len = 0;
    colormaps = NULL;
    viewwindowx = 0;
    viewwindowy = 0;
    scaledviewwidth = 0;
    last_live_tic = -1000000;
    events_path[0] = 0;
    telemetry_path[0] = 0;
    reset_stub_game();
}

static void init_replay(void) {
    FILE *f;
    int i;
    reset_adapter_state();
    stub_live = 0; stub_replay = 1; stub_shot = 1;
    myargv[0] = (char *)"test_adapter";
    myargv[1] = (char *)"-openui";
    myargv[2] = replay_path_buf;
    myargv[3] = (char *)"-openui-shot";
    myargv[4] = shot_dir_buf;
    f = fopen(replay_path_buf, "wb");
    fputs(TEST_PROG, f);
    fclose(f);
    mkdir(shot_dir_buf, 0777);
    for (i = 0; i < 256; i++) {
        test_pal[i * 4 + 0] = (unsigned char)i;
        test_pal[i * 4 + 1] = (unsigned char)i;
        test_pal[i * 4 + 2] = (unsigned char)i;
        test_pal[i * 4 + 3] = 255;
    }
    OUIL_Init();
    /* Init does not reset these in engine use (single Init); reset
     * explicitly for the re-Init test scenarios. */
    replay_pos = 0;
    replay_rate = 16;
}

static void pump_n(int n) { int i; for (i = 0; i < n; i++) OUIL_Pump(); }

static void test_delayed_open_and_pause(void) {
    size_t len = strlen(TEST_PROG);
    int i;
    init_replay();
    CHECK(replay_mode && replay_len == len, "replay file loaded");
    CHECK(!OUIL_IsOpen() && !ever_opened, "starts closed, never opened");

    /* hint only before first open */
    memset(vbuf, 0, sizeof(vbuf));
    OUIL_PaintHint(vbuf, 320, 200, test_pal);
    {
        int gold = 0, black = 0;
        ensure_lut(test_pal);
        for (i = 0; i < 320 * 200; i++) {
            if (vbuf[i] == render_lut[OUIL_P_GOLD]) gold++;
            if (vbuf[i] == render_lut[OUIL_P_BLACK]) black++;
        }
        CHECK(gold > 20, "hint text painted before first open");
        CHECK(black > 100, "hint strip background painted");
    }

    pump_n(30);
    CHECK(replay_pos == 0, "delayed first open: no feeding while closed");

    CHECK(kd(GRAVE) == 1 && OUIL_IsOpen(), "first open");
    CHECK(ever_opened, "first open recorded");
    memset(vbuf, 0, sizeof(vbuf));
    OUIL_PaintHint(vbuf, 320, 200, test_pal);
    {
        int nonzero = 0;
        for (i = 0; i < 320 * 200; i++) if (vbuf[i]) nonzero++;
        CHECK(nonzero == 0, "no hint after first open");
    }
    pump_n(5);
    CHECK(replay_pos == 80, "feeding runs at rate while open (5*16)");

    CHECK(ku(GRAVE) == 1, "grave up consumed");
    CHECK(kd(GRAVE) == 1 && !OUIL_IsOpen(), "close overlay (pause)");
    pump_n(20);
    CHECK(replay_pos == 80, "paused: no feeding, no catch-up debt");

    CHECK(ku(GRAVE) == 1, "grave up consumed");
    CHECK(kd(GRAVE) == 1 && OUIL_IsOpen(), "reopen");
    pump_n(1);
    CHECK(replay_pos == 96, "resume advances exactly one rate step (no burst)");
    CHECK(ku(GRAVE) == 1, "grave up consumed");
    CHECK(kd(GRAVE) == 1 && !OUIL_IsOpen(), "close again");
}

static unsigned char *read_ppm(const char *stage, size_t *out_len) {
    char path[512];
    FILE *f;
    unsigned char *buf;
    long n;
    snprintf(path, sizeof(path), "%s/%s.ppm", shot_dir_buf, stage);
    f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = (unsigned char *)malloc((size_t)n);
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); buf = NULL; }
    fclose(f);
    if (out_len) *out_len = (size_t)n;
    return buf;
}

static void test_presented_frame_captures(void) {
    size_t len = strlen(TEST_PROG);
    unsigned char *ppm_part = NULL, *ppm_full = NULL, *ppm_pat = NULL;
    size_t npart = 0, nfull = 0, npat = 0;
    int i;

    init_replay();
    CHECK(kd(GRAVE) == 1 && OUIL_IsOpen(), "open for capture scenario");

    /* partial presented frame: feed a little, present, capture */
    pump_n(3); /* 48 bytes: header statement not complete yet */
    CHECK(replay_pos == 48 && replay_pos < len, "partial feed position");
    OUIL_Render(vbuf, 320, 200, test_pal);
    {
        /* queue must capture THIS buffer, not a re-render */
        static unsigned char snapshot[320 * 200];
        memcpy(snapshot, vbuf, sizeof(snapshot));
        queue_capture("tpart", 0);
        OUIL_CaptureQueued(vbuf, 320, 200, test_pal);
        CHECK(capture_done("tpart"), "partial capture fulfilled from presented frame");
        ppm_part = read_ppm("tpart", &npart);
        CHECK(ppm_part != NULL, "partial PPM written");
        if (ppm_part) {
            int ok = 1;
            /* header is 15 bytes: P6\n320 200\n255\n */
            if (npart != 15u + 320u * 200u * 3u) ok = 0;
            else {
                for (i = 0; i < 320 * 200 && ok; i++) {
                    const unsigned char *px = ppm_part + 15 + (size_t)i * 3;
                    unsigned char idx = snapshot[i];
                    if (px[0] != test_pal[idx * 4 + 0] ||
                        px[1] != test_pal[idx * 4 + 1] ||
                        px[2] != test_pal[idx * 4 + 2]) ok = 0;
                }
            }
            CHECK(ok, "partial PPM pixels == presented framebuffer through actual palette");
        }
    }

    /* complete the stream naturally (no force-feed), capture again */
    { int guard; for (guard = 0; guard < 10000 && replay_pos < len; guard++)
          OUIL_Pump(); }
    CHECK(replay_pos == len, "replay completed naturally at rate steps");
    OUIL_Render(vbuf, 320, 200, test_pal);
    queue_capture("tfull", 0);
    OUIL_CaptureQueued(vbuf, 320, 200, test_pal);
    ppm_full = read_ppm("tfull", &nfull);
    CHECK(ppm_full != NULL, "complete PPM written");
    if (ppm_part && ppm_full) {
        CHECK(npart == nfull && memcmp(ppm_part, ppm_full, npart) != 0,
              "complete presented frame differs from partial");
    }

    /* pattern buffer: proves captures come from the presented
     * buffer, never from a scratch re-render of the program */
    memset(vbuf, 7, sizeof(vbuf));
    queue_capture("tpat", 0);
    OUIL_CaptureQueued(vbuf, 320, 200, test_pal);
    ppm_pat = read_ppm("tpat", &npat);
    CHECK(ppm_pat != NULL, "pattern PPM written");
    if (ppm_pat) {
        int ok = 1;
        for (i = 0; i < 320 * 200 && ok; i++) {
            const unsigned char *px = ppm_pat + 15 + (size_t)i * 3;
            if (px[0] != 7 || px[1] != 7 || px[2] != 7) ok = 0;
        }
        CHECK(ok, "pattern PPM is the presented buffer verbatim (no re-render)");
    }

    /* user edit survives close/reopen pause */
    {
        unsigned char scratch[320 * 200];
        double xv = 0;
        int bi = -1;
        OUIL_Render(scratch, 320, 200, test_pal);
        for (i = 0; i < ouil_interactive_count(O); i++)
            if (strcmp(ouil_interactive_label(O, i), "Bump") == 0) bi = i;
        CHECK(bi >= 0, "Bump registered on complete program");
        if (bi >= 0) ouil_activate(O, bi);
        ouil_state_get_number(O, "$x", &xv);
        CHECK(xv == 1100, "edit applied ($x 100 -> 1100)");
        CHECK(ku(GRAVE) == 1, "grave up consumed");
        CHECK(kd(GRAVE) == 1 && !OUIL_IsOpen(), "close overlay");
        pump_n(10);
        CHECK(replay_pos == len, "no drift while closed at end of replay");
        CHECK(ku(GRAVE) == 1, "grave up consumed");
        CHECK(kd(GRAVE) == 1 && OUIL_IsOpen(), "reopen");
        pump_n(2);
        xv = 0;
        ouil_state_get_number(O, "$x", &xv);
        CHECK(xv == 1100, "edit preserved across pause/reopen");
        CHECK(ku(GRAVE) == 1, "grave up consumed");
        CHECK(kd(GRAVE) == 1 && !OUIL_IsOpen(), "close again");
    }
    free(ppm_part); free(ppm_full); free(ppm_pat);
}

static void test_live_not_gated(void) {
    FILE *tmp;
    reset_adapter_state();
    stub_live = 1; stub_replay = 0; stub_shot = 0;
    myargv[0] = (char *)"test_adapter";
    tmp = tmpfile();
    CHECK(tmp != NULL, "live tmpfile created");
    if (!tmp) return;
    fputs(TEST_PROG, tmp);
    fflush(tmp);
    lseek(fileno(tmp), 0, SEEK_SET);
    dup2(fileno(tmp), STDIN_FILENO);
    OUIL_Init();
    CHECK(live_mode && !OUIL_IsOpen(), "live mode, overlay closed");
    pump_n(3);
    CHECK(ouil_input_bytes(O) == strlen(TEST_PROG),
          "live stdin feeds while closed (never gated on overlay)");
    fclose(tmp);
}

/* --- part 3: $game_* sync, action dispatch, inset, compass -------- */

static const char *GAME_PROG =
    "$game_hp = 100\n"
    "$game_armor = 0\n"
    "$game_map = \"E1M1\"\n"
    "$game_weapon = \"PISTOL\"\n"
    "$game_bullets = 50\n"
    "$game_shells = 0\n"
    "$game_kills = 0\n"
    "$game_total_kills = 0\n"
    "$game_enemies = 0\n"
    "$game_has_shotgun = false\n"
    "$game_has_chaingun = false\n"
    "$game_nearest_key = \"\"\n"
    "$game_key_dist = 0\n"
    "$game_medkit_dist = 0\n"
    "$game_exit_dist = 0\n"
    "$game_tracked = \"\"\n"
    "root = Stack([badge, stats, equipBtn, trackBtn, closeBtn])\n"
    "badge = $game_hp < 40 ? Tag(\"CRITICAL\", \"red\") : Tag(\"COMBAT READY\", \"green\")\n"
    "stats = Text(\"HP \" + $game_hp + \" \" + $game_map)\n"
    "equipBtn = Button(\"P9\", @EquipWeapon(\"shotgun\"))\n"
    "trackBtn = Button(\"TRK\", @TrackTarget(\"exit\"))\n"
    "closeBtn = Button(\"CLS\", @CloseVisor())\n";

static int find_btn(const char *label) {
    int i;
    for (i = 0; i < ouil_interactive_count(O); i++)
        if (strcmp(ouil_interactive_label(O, i), label) == 0) return i;
    return -1;
}

static void test_game_sync_and_dispatch(void) {
    double v = 0;
    char sbuf[64];
    char tree[8192];
    int b;

    reset_adapter_state();
    stub_live = 0; stub_replay = 0; stub_shot = 0;
    myargv[0] = (char *)"test_adapter";
    memset(&stub_state, 0, sizeof(stub_state));
    stub_state.in_level = 1;
    stub_state.doom1 = 1;
    stub_state.episode = 1;
    stub_state.map = 2;
    stub_state.health = 35;
    stub_state.armor = 50;
    stub_state.ready_weapon = 1;
    stub_state.weapons_owned = (1 << 0) | (1 << 1) | (1 << 2);
    stub_state.ammo[0] = 50;
    stub_state.ammo[1] = 8;
    stub_state.kills = 3;
    stub_state.total_kills = 12;
    stub_state.enemies_alive = 4;
    stub_state.nearest_key.found = 1;
    snprintf(stub_state.nearest_key.label, 24, "BLUE KEY");
    stub_state.nearest_key.dist = 20;
    stub_state.exit_target.found = 1;
    stub_state.exit_target.dist = 48;
    stub_tracked_active = 1;
    snprintf(stub_tracked_label, sizeof(stub_tracked_label), "EXIT");
    stub_tracked_dist = 48;
    stub_tracked_bearing = 80;

    OUIL_Init();
    last_event_seen = 0;
    ouil_feed(O, GAME_PROG, strlen(GAME_PROG));
    ouil_end_stream(O);

    CHECK(kd(GRAVE) == 1 && OUIL_IsOpen(), "visor opens for game test");
    CHECK(ku(GRAVE) == 1, "grave up consumed");
    pump_n(3); /* sync runs every 3 tics */
    OUIL_Render(vbuf, 320, 200, test_pal);

    CHECK(ouil_state_get_number(O, "$game_hp", &v) && v == 35,
          "$game_hp synced from engine sample");
    CHECK(ouil_state_get_number(O, "$game_armor", &v) && v == 50,
          "$game_armor synced");
    CHECK(ouil_state_get_number(O, "$game_bullets", &v) && v == 50,
          "$game_bullets synced");
    CHECK(ouil_state_get_number(O, "$game_shells", &v) && v == 8,
          "$game_shells synced");
    CHECK(ouil_state_get_number(O, "$game_kills", &v) && v == 3,
          "$game_kills synced");
    CHECK(ouil_state_get_number(O, "$game_total_kills", &v) && v == 12,
          "$game_total_kills synced");
    CHECK(ouil_state_get_number(O, "$game_enemies", &v) && v == 4,
          "$game_enemies synced");
    ouil_state_get_string(O, "$game_map", sbuf, sizeof(sbuf));
    CHECK(strcmp(sbuf, "E1M2") == 0, "$game_map formatted E#M#");
    ouil_state_get_string(O, "$game_weapon", sbuf, sizeof(sbuf));
    CHECK(strcmp(sbuf, "PISTOL") == 0, "$game_weapon name synced");
    ouil_state_get_string(O, "$game_has_shotgun", sbuf, sizeof(sbuf));
    CHECK(strcmp(sbuf, "true") == 0, "$game_has_shotgun synced true");
    ouil_state_get_string(O, "$game_has_chaingun", sbuf, sizeof(sbuf));
    CHECK(strcmp(sbuf, "false") == 0, "$game_has_chaingun synced false");
    ouil_state_get_string(O, "$game_nearest_key", sbuf, sizeof(sbuf));
    CHECK(strcmp(sbuf, "BLUE KEY") == 0, "$game_nearest_key synced");
    CHECK(ouil_state_get_number(O, "$game_key_dist", &v) && v == 20,
          "$game_key_dist synced");
    CHECK(ouil_state_get_number(O, "$game_exit_dist", &v) && v == 48,
          "$game_exit_dist synced");
    ouil_state_get_string(O, "$game_tracked", sbuf, sizeof(sbuf));
    CHECK(strcmp(sbuf, "EXIT") == 0, "$game_tracked synced from GetTracked");

    ouil_dump_tree(O, tree, sizeof(tree));
    CHECK(strstr(tree, "CRITICAL") != NULL,
          "reactive render: HP<40 shows CRITICAL badge from live $game_hp");

    /* EquipWeapon success dispatches and closes the visor */
    stub_exec_ret = 1;
    OUIL_Render(vbuf, 320, 200, test_pal); /* dump_tree cleared registry */
    b = find_btn("P9");
    CHECK(b >= 0, "equip button registered");
    if (b >= 0) ouil_activate(O, b);
    log_new_events();
    CHECK(stub_exec_calls == 1 &&
          strcmp(stub_exec_action, "EquipWeapon") == 0 &&
          strcmp(stub_exec_arg, "shotgun") == 0,
          "@EquipWeapon dispatched to OUIL_GameExec");
    CHECK(!OUIL_IsOpen(), "successful equip closes the visor");
    CHECK(stub_refresh_count >= 1, "HUD refreshed on visor close");

    /* TrackTarget(non-none) dispatches and closes */
    CHECK(kd(GRAVE) == 1 && OUIL_IsOpen(), "reopen for track test");
    CHECK(ku(GRAVE) == 1, "grave up consumed");
    OUIL_Render(vbuf, 320, 200, test_pal);
    b = find_btn("TRK");
    CHECK(b >= 0, "track button registered");
    if (b >= 0) ouil_activate(O, b);
    log_new_events();
    CHECK(strcmp(stub_exec_action, "TrackTarget") == 0 &&
          strcmp(stub_exec_arg, "exit") == 0,
          "@TrackTarget dispatched to OUIL_GameExec");
    CHECK(!OUIL_IsOpen(), "tracking a target closes the visor");

    /* failed equip (ret 0) leaves the visor open */
    CHECK(kd(GRAVE) == 1 && OUIL_IsOpen(), "reopen for failed equip");
    CHECK(ku(GRAVE) == 1, "grave up consumed");
    OUIL_Render(vbuf, 320, 200, test_pal);
    stub_exec_ret = 0;
    b = find_btn("P9");
    if (b >= 0) ouil_activate(O, b);
    log_new_events();
    CHECK(OUIL_IsOpen(), "failed equip keeps visor open");
    stub_exec_ret = 1;

    /* CloseVisor sentinel closes */
    b = find_btn("CLS");
    if (b >= 0) ouil_activate(O, b);
    log_new_events();
    CHECK(!OUIL_IsOpen(), "@CloseVisor closes the visor");
}

static void test_inset_mouse_compass_render(void) {
    static const char *prog =
        "$x = 0\n"
        "root = Stack([hitBtn])\n"
        "hitBtn = Button(\"HITME\", @Set($x, $x + 1))\n";
    double v = 0;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0, i, same_status, saw_green;

    reset_adapter_state();
    stub_live = 0; stub_replay = 0; stub_shot = 0;
    myargv[0] = (char *)"test_adapter";
    OUIL_Init();
    last_event_seen = 0;
    ouil_feed(O, prog, strlen(prog));
    ouil_end_stream(O);
    CHECK(kd(GRAVE) == 1 && OUIL_IsOpen(), "open for inset test");
    CHECK(ku(GRAVE) == 1, "grave up consumed");

    /* inset render: status bar untouched, inset interior painted */
    memset(vbuf, 9, sizeof(vbuf));
    OUIL_Render(vbuf, 320, 200, test_pal);
    same_status = 0;
    for (i = 0; i < 320; i++)
        if (vbuf[180 * 320 + i] == 9) same_status++;
    CHECK(same_status == 320, "status bar rows untouched by inset visor");
    CHECK(vbuf[(OUIL_INSET_Y + 30) * 320 + (OUIL_INSET_X + 30)] != 9,
          "inset interior painted over the 3D margin");
    ensure_lut(test_pal);
    CHECK(vbuf[OUIL_INSET_Y * 320 + OUIL_INSET_X] ==
          render_lut[OUIL_P_GOLD],
          "visor corner bracket painted at inset corner");

    /* mouse: window coords map into the inset rect */
    CHECK(ouil_focus_rect(O, &x0, &y0, &x1, &y1), "button rect available");
    CHECK(OUIL_HandleMouseButton(LEFTB, 1, OUIL_INSET_X + (x0 + x1) / 2,
                                 OUIL_INSET_Y + (y0 + y1) / 2, 320, 200) == 1,
          "inset click consumed");
    CHECK(bu(0 + LEFTB) == 1, "button release swallowed");
    ouil_state_get_number(O, "$x", &v);
    CHECK(v == 1, "inset-mapped mouse click activated the button");

    /* click outside the inset does not activate */
    CHECK(OUIL_HandleMouseButton(LEFTB, 1, 2, 190, 320, 200) == 1,
          "outside-inset click still consumed while open");
    CHECK(OUIL_HandleMouseButton(LEFTB, 0, 2, 190, 320, 200) == 1,
          "outside release consumed");
    ouil_state_get_number(O, "$x", &v);
    CHECK(v == 1, "click outside inset does not hit visor buttons");

    /* compass arrow bands */
    CHECK(strcmp(OUIL_GameCompassArrow(-180), "<<<") == 0, "arrow far left");
    CHECK(strcmp(OUIL_GameCompassArrow(-90), "<<<") == 0, "arrow left band");
    CHECK(strcmp(OUIL_GameCompassArrow(-30), "<") == 0, "arrow left");
    CHECK(strcmp(OUIL_GameCompassArrow(0), "^") == 0, "arrow ahead");
    CHECK(strcmp(OUIL_GameCompassArrow(15), "^") == 0, "arrow ahead edge");
    CHECK(strcmp(OUIL_GameCompassArrow(45), ">") == 0, "arrow right");
    CHECK(strcmp(OUIL_GameCompassArrow(90), ">>>") == 0, "arrow far right");
    CHECK(strcmp(OUIL_GameCompassArrow(180), ">>>") == 0, "arrow behind right");

    /* compass strip paint (visor closed, tracked target active) */
    CHECK(kd(GRAVE) == 1 && !OUIL_IsOpen(), "close visor for compass");
    stub_tracked_active = 1;
    snprintf(stub_tracked_label, sizeof(stub_tracked_label), "EXIT");
    stub_tracked_dist = 48;
    stub_tracked_bearing = 90;
    memset(vbuf, 7, sizeof(vbuf));
    OUIL_PaintCompass(vbuf, 320, 200, test_pal);
    saw_green = 0;
    for (i = 0; i < 320 * 60; i++)
        if (vbuf[i] == render_lut[OUIL_P_GREEN]) saw_green++;
    CHECK(saw_green > 0, "compass arrow painted in top strip");
    CHECK(vbuf[180 * 320 + 100] == 7, "compass leaves status bar alone");

    /* PostCloseClear: view cleared once, status bar rows preserved */
    memset(vbuf, 9, sizeof(vbuf));
    OUIL_PostCloseClear(vbuf, 320, 200);
    CHECK(vbuf[50 * 320 + 100] == 0, "close-clear clears the view area");
    CHECK(vbuf[167 * 320 + 100] == 0, "close-clear clears up to the status bar");
    CHECK(vbuf[168 * 320 + 100] == 9 && vbuf[180 * 320 + 100] == 9 &&
          vbuf[199 * 320 + 100] == 9,
          "close-clear never blanks the DOOM status bar (y>=168)");
    CHECK(!just_closed, "close-clear runs only once");

    stub_tracked_active = 0;
    memset(vbuf, 7, sizeof(vbuf));
    OUIL_PaintCompass(vbuf, 320, 200, test_pal);
    saw_green = 0;
    for (i = 0; i < 320 * 60; i++)
        if (vbuf[i] == render_lut[OUIL_P_GREEN]) saw_green++;
    CHECK(saw_green == 0, "no compass when no target tracked");
}

/* --- part 4: IRIS detector, card builder, HUD passthrough --------- */

static ouil_game_state_t ev_base_state(void) {
    ouil_game_state_t st;
    memset(&st, 0, sizeof(st));
    st.in_level = 1;
    st.doom1 = 1;
    st.episode = 1;
    st.map = 1;
    st.health = 100;
    st.armor = 0;
    st.ready_weapon = 1; /* pistol */
    st.weapons_owned = (1 << 0) | (1 << 1) | (1 << 2); /* fist/pistol/sg */
    st.ammo[0] = 50;
    st.ammo[1] = 8;
    st.kills = 0;
    st.total_kills = 19;
    st.exit_target.found = 1;
    st.exit_target.dist = 59;
    st.nearest_medkit.found = 1;
    st.nearest_medkit.dist = 13;
    st.nearest_enemy.found = 1;
    st.nearest_enemy.dist = 12;
    st.nearest_enemy.bearing_deg = 0;
    st.nearest_enemy_m = 12;
    st.nearest_enemy_bearing = 0;
    st.radar_on = 1;
    st.nearby_count = 2;
    st.nearby[0].kind = OUIL_BLIP_MONSTER;
    st.nearby[0].dist_m = 10;
    st.nearby[0].bearing = 90;
    st.nearby[0].alert = 1;
    st.nearby[1].kind = OUIL_BLIP_MEDKIT;
    st.nearby[1].dist_m = 13;
    st.nearby[1].bearing = 0;
    st.nearby[1].alert = 0;
    return st;
}

static int poll1(ouil_game_state_t *st, ouil_game_event_t *ev) {
    return OUIL_GamePollEvent(st, ev);
}

static void test_event_detector(void) {
    ouil_game_event_t ev;
    ouil_game_state_t st;
    int i, t;

    /* LEVEL_START: once on entry, again on map change, no refire */
    OUIL_GameResetEvents();
    st = ev_base_state();
    t = poll1(&st, &ev);
    CHECK(t == OUIL_EV_LEVEL_START && strcmp(ev.name, "E1M1") == 0,
          "LEVEL_START fires on first in-level poll");
    CHECK(poll1(&st, &ev) == OUIL_EV_NONE, "LEVEL_START does not refire");
    st.map = 2;
    t = poll1(&st, &ev);
    CHECK(t == OUIL_EV_LEVEL_START && strcmp(ev.name, "E1M2") == 0,
          "LEVEL_START fires on map change");

    /* LOW_HEALTH: crossing below 40 on damage, cooldown, then again */
    OUIL_GameResetEvents();
    st = ev_base_state();
    poll1(&st, &ev); /* drain LEVEL_START baseline */
    st.health = 50;
    CHECK(poll1(&st, &ev) == OUIL_EV_NONE, "no LOW_HEALTH at 50hp");
    st.health = 39;
    t = poll1(&st, &ev);
    CHECK(t == OUIL_EV_LOW_HEALTH && ev.value == 39,
          "LOW_HEALTH fires crossing below 40");
    st.health = 30;
    CHECK(poll1(&st, &ev) == OUIL_EV_NONE,
          "LOW_HEALTH cooldown suppresses immediate refire");
    for (i = 0; i < OUIL_EV_COOLDOWN_TICS + 10; i++)
        CHECK(poll1(&st, &ev) == OUIL_EV_NONE,
              "LOW_HEALTH quiet while standing at low hp");
    st.health = 25;
    CHECK(poll1(&st, &ev) == OUIL_EV_LOW_HEALTH,
          "LOW_HEALTH fires again after cooldown on new damage");

    /* LOW_AMMO: pistol bullets drop to 5 with shotgun backup */
    OUIL_GameResetEvents();
    st = ev_base_state();
    poll1(&st, &ev);
    st.ammo[0] = 6;
    CHECK(poll1(&st, &ev) == OUIL_EV_NONE, "no LOW_AMMO at 6 bullets");
    st.ammo[0] = 5;
    t = poll1(&st, &ev);
    CHECK(t == OUIL_EV_LOW_AMMO && strcmp(ev.name, "SHOTGUN") == 0 &&
          strcmp(ev.arg, "shotgun") == 0 && ev.value == 5,
          "LOW_AMMO at 5 bullets recommends shotgun backup");
    st.ammo[0] = 4;
    CHECK(poll1(&st, &ev) == OUIL_EV_NONE, "LOW_AMMO cooldown");

    /* LOW_AMMO needs a backup with ammo */
    OUIL_GameResetEvents();
    st = ev_base_state();
    st.weapons_owned = (1 << 0) | (1 << 1);
    poll1(&st, &ev);
    st.ammo[0] = 5;
    CHECK(poll1(&st, &ev) == OUIL_EV_NONE,
          "no LOW_AMMO without an armed backup weapon");

    /* LOW_AMMO shells threshold (ready shotgun -> chaingun backup) */
    OUIL_GameResetEvents();
    st = ev_base_state();
    st.ready_weapon = 2;
    st.weapons_owned |= (1 << 3);
    poll1(&st, &ev);
    st.ammo[1] = 2;
    t = poll1(&st, &ev);
    CHECK(t == OUIL_EV_LOW_AMMO && strcmp(ev.arg, "chaingun") == 0,
          "LOW_AMMO at 2 shells recommends chaingun");

    /* WEAPON_PICKUP */
    OUIL_GameResetEvents();
    st = ev_base_state();
    st.weapons_owned = (1 << 0) | (1 << 1);
    poll1(&st, &ev);
    st.weapons_owned |= (1 << 2);
    t = poll1(&st, &ev);
    CHECK(t == OUIL_EV_WEAPON_PICKUP && strcmp(ev.name, "SHOTGUN") == 0 &&
          strcmp(ev.arg, "shotgun") == 0, "WEAPON_PICKUP carries shotgun");
    CHECK(poll1(&st, &ev) == OUIL_EV_NONE, "WEAPON_PICKUP fires once");

    /* KEY_PICKUP */
    OUIL_GameResetEvents();
    st = ev_base_state();
    poll1(&st, &ev);
    st.cards[4] = 1;
    t = poll1(&st, &ev);
    CHECK(t == OUIL_EV_KEY_PICKUP && strcmp(ev.name, "YELLOW SKULL") == 0,
          "KEY_PICKUP carries the new key name");

    /* KILL_MILESTONE at 50% and 100%, and never at total 0 */
    OUIL_GameResetEvents();
    st = ev_base_state();
    st.total_kills = 10;
    poll1(&st, &ev);
    st.kills = 5;
    t = poll1(&st, &ev);
    CHECK(t == OUIL_EV_KILL_MILESTONE && ev.value == 5 && ev.aux == 10,
          "KILL_MILESTONE at 50%");
    st.kills = 7;
    CHECK(poll1(&st, &ev) == OUIL_EV_NONE, "no milestone between thresholds");
    st.kills = 10;
    t = poll1(&st, &ev);
    CHECK(t == OUIL_EV_KILL_MILESTONE && ev.value == 10,
          "KILL_MILESTONE at 100%");
    OUIL_GameResetEvents();
    st = ev_base_state();
    st.total_kills = 0;
    poll1(&st, &ev);
    st.kills = 5;
    CHECK(poll1(&st, &ev) == OUIL_EV_NONE,
          "no KILL_MILESTONE when total_kills is 0");

    /* FLANK: alerted monster behind within 14m, 6s cooldown */
    OUIL_GameResetEvents();
    st = ev_base_state();
    poll1(&st, &ev); /* drain LEVEL_START baseline */
    CHECK(poll1(&st, &ev) == OUIL_EV_NONE, "no FLANK without flank fields");
    st.flank_count = 1;
    st.flank_dist_m = 8;
    st.flank_bearing = -170;
    t = poll1(&st, &ev);
    CHECK(t == OUIL_EV_FLANK && ev.value == 8 && ev.aux == -170 &&
          strcmp(ev.arg, "enemy") == 0,
          "FLANK fires behind at 8m carrying enemy track arg");
    CHECK(poll1(&st, &ev) == OUIL_EV_NONE, "FLANK cooldown suppresses immediate refire");
    for (i = 0; i < OUIL_EV_FLANK_COOLDOWN_TICS - 2; i++)
        poll1(&st, &ev);
    t = poll1(&st, &ev);
    CHECK(t == OUIL_EV_FLANK, "FLANK fires again after 6s cooldown");
    /* bearing/distance gates */
    OUIL_GameResetEvents();
    st = ev_base_state();
    poll1(&st, &ev);
    st.flank_count = 1;
    st.flank_dist_m = 8;
    st.flank_bearing = -100;
    CHECK(poll1(&st, &ev) == OUIL_EV_NONE, "no FLANK at bearing -100 (not behind)");
    st.flank_bearing = 115;
    CHECK(poll1(&st, &ev) == OUIL_EV_FLANK, "FLANK at bearing +115 boundary");
    OUIL_GameResetEvents();
    st = ev_base_state();
    poll1(&st, &ev);
    st.flank_count = 2;
    st.flank_dist_m = 20;
    st.flank_bearing = 180;
    CHECK(poll1(&st, &ev) == OUIL_EV_NONE, "no FLANK beyond 14m");
    st.flank_dist_m = 14;
    CHECK(poll1(&st, &ev) == OUIL_EV_FLANK, "FLANK at 14m boundary");
}

static int quoted_len_after(const char *buf, const char *marker) {
    const char *p = strstr(buf, marker);
    const char *q;
    if (!p) return -1;
    q = strchr(p + strlen(marker), '"');
    if (!q) return -1;
    return (int)(strchr(q + 1, '"') - (q + 1));
}

static void check_card(const ouil_game_event_t *ev,
                       const ouil_game_state_t *st, const char *badge,
                       const char *button, const char *action) {
    char buf[3072];
    unsigned char fb[OUIL_HUD_W * OUIL_HUD_H];
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0, n;
    ouil_t *h;
    n = OUIL_GameBuildEventCard(ev, st, buf, sizeof(buf));
    CHECK(n > 300, "event card is a few hundred bytes (streams visibly)");
    CHECK(strstr(buf, badge) != NULL, "card carries its badge");
    CHECK(strstr(buf, button) != NULL, "card carries its [F] button");
    CHECK(strstr(buf, action) != NULL, "card carries its action");
    CHECK(quoted_len_after(buf, "Text(\"") >= 0 &&
          quoted_len_after(buf, "Text(\"") <= 18,
          "card first text line fits 18 chars (no wrap)");
    CHECK(quoted_len_after(buf, "Button(\"") >= 0 &&
          quoted_len_after(buf, "Button(\"") <= 18,
          "card button label fits 18 chars (no clipping)");
    h = ouil_new();
    ouil_set_hud_mode(h, 1);
    ouil_feed(h, buf, strlen(buf));
    ouil_end_stream(h);
    ouil_render(h, fb, OUIL_HUD_W, OUIL_HUD_H);
    CHECK(ouil_interactive_count(h) == 1 &&
          strcmp(ouil_interactive_label(h, 0), button) == 0,
          "built card renders its button in HUD");
    CHECK(ouil_focus_rect(h, &x0, &y0, &x1, &y1) &&
          x0 >= 0 && y0 >= 0 && x1 <= OUIL_HUD_W && y1 <= OUIL_HUD_H,
          "built card button rect inside 150x74");
    ouil_free(h);
}

static void test_card_builder(void) {
    ouil_game_event_t ev;
    ouil_game_state_t st = ev_base_state();
    char disp[24], equip[24];

    CHECK(OUIL_GameBestBackup(&st, disp, sizeof(disp), equip,
                              sizeof(equip)) &&
          strcmp(disp, "SHOTGUN") == 0 && strcmp(equip, "shotgun") == 0,
          "best backup prefers owned shotgun");

    memset(&ev, 0, sizeof(ev)); ev.type = OUIL_EV_LEVEL_START;
    check_card(&ev, &st, "SECTOR BRIEF", "[F] TRACK EXIT",
               "@TrackTarget(\"exit\")");

    st.health = 28;
    memset(&ev, 0, sizeof(ev)); ev.type = OUIL_EV_LOW_HEALTH;
    check_card(&ev, &st, "TRIAGE", "[F] TRACK MEDKIT",
               "@TrackTarget(\"medkit\")");

    st = ev_base_state();
    memset(&ev, 0, sizeof(ev)); ev.type = OUIL_EV_LOW_AMMO;
    snprintf(ev.name, sizeof(ev.name), "SHOTGUN");
    snprintf(ev.arg, sizeof(ev.arg), "shotgun");
    check_card(&ev, &st, "LOW AMMO", "[F] EQUIP SHOTGUN",
               "@EquipWeapon(\"shotgun\")");

    memset(&ev, 0, sizeof(ev)); ev.type = OUIL_EV_WEAPON_PICKUP;
    snprintf(ev.name, sizeof(ev.name), "SHOTGUN");
    snprintf(ev.arg, sizeof(ev.arg), "shotgun");
    check_card(&ev, &st, "WEAPON READY", "[F] EQUIP SHOTGUN",
               "@EquipWeapon(\"shotgun\")");

    st.exit_target.dist = 9;
    memset(&ev, 0, sizeof(ev)); ev.type = OUIL_EV_KEY_PICKUP;
    snprintf(ev.name, sizeof(ev.name), "BLUE KEY");
    check_card(&ev, &st, "KEY ACQUIRED", "[F] TRACK EXIT",
               "@TrackTarget(\"exit\")");

    st = ev_base_state();
    st.kills = 5; st.total_kills = 10;
    memset(&ev, 0, sizeof(ev)); ev.type = OUIL_EV_KILL_MILESTONE;
    check_card(&ev, &st, "RECON", "[F] TRACK EXIT",
               "@TrackTarget(\"exit\")");

    st = ev_base_state();
    st.flank_count = 1;
    st.flank_dist_m = 8;
    st.flank_bearing = -170;
    memset(&ev, 0, sizeof(ev)); ev.type = OUIL_EV_FLANK;
    snprintf(ev.name, sizeof(ev.name), "FLANK");
    snprintf(ev.arg, sizeof(ev.arg), "enemy");
    ev.value = 8;
    ev.aux = -170;
    check_card(&ev, &st, "FLANK", "[F] TRACK",
               "@TrackTarget(\"enemy\")");
}

static void init_hud(void) {
    reset_adapter_state();
    stub_live = 0; stub_replay = 0; stub_shot = 0;
    stub_modal = 0; /* no -openui-modal: HUD is the default */
    myargv[0] = (char *)"test_adapter";
    stub_state = ev_base_state();
    OUIL_Init();
}

static void pump_until_card_done(void) {
    int guard;
    for (guard = 0; guard < 500 && hud_pending_active; guard++)
        OUIL_Pump();
}

static void test_hud_passthrough_and_hotkeys(void) {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0, i, corner = 0;
    init_hud();
    CHECK(hud_mode && ouil_hud_mode(O), "HUD mode is the default");
    CHECK(!OUIL_IsOpen(), "HUD card never opens the modal visor");

    pump_n(3); /* LEVEL_START fires in the detector but stays silent */
    CHECK(!hud_visible && !hud_pending_active,
          "LEVEL_START is silent by default (no popup)");
    /* backtick summons the brief card on demand */
    CHECK(kd(GRAVE) == 1 && hud_visible && hud_pending_active,
          "backtick summons the brief when hidden");
    CHECK(ku(GRAVE) == 1, "grave release consumed");
    pump_until_card_done();
    CHECK(hud_visible && !hud_pending_active, "brief streamed in");
    CHECK(ouil_input_bytes(O) > 300, "card bytes fed at stream rate");

    memset(vbuf, 9, sizeof(vbuf));
    OUIL_Render(vbuf, 320, 200, test_pal);
    CHECK(ouil_interactive_count(O) == 1 &&
          strcmp(ouil_interactive_label(O, 0), "[F] TRACK EXIT") == 0,
          "brief primary button registered");
    CHECK(ouil_focus_rect(O, &x0, &y0, &x1, &y1) &&
          x0 >= 0 && y0 >= 0 && x1 <= OUIL_HUD_W && y1 <= OUIL_HUD_H,
          "brief button inside the corner rect");
    for (i = 0; i < OUIL_HUD_H; i++)
        for (corner = 0; corner < OUIL_HUD_W; corner++)
            if (vbuf[(OUIL_HUD_Y + i) * 320 + OUIL_HUD_X + corner] == 9)
                break;
    CHECK(vbuf[(OUIL_HUD_Y + 25) * 320 + OUIL_HUD_X + 60] != 9,
          "corner HUD card painted top-right");
    CHECK(vbuf[100 * 320 + 80] == 9, "center viewport unobstructed");
    CHECK(vbuf[180 * 320 + 100] == 9 && vbuf[180 * 320 + 200] == 9,
          "DOOM status bar intact under HUD card");
    CHECK(vbuf[40 * 320 + 100] == 9, "card paints only its own rect");

    /* gameplay input passes straight through while the card shows */
    CHECK(kd(W) == 0 && ku(W) == 0, "W passes through in HUD mode");
    CHECK(kd(A) == 0 && ku(A) == 0, "A passes through in HUD mode");
    CHECK(kd(SDL_SCANCODE_S) == 0 && ku(SDL_SCANCODE_S) == 0,
          "S passes through in HUD mode");
    CHECK(kd(SDL_SCANCODE_D) == 0 && ku(SDL_SCANCODE_D) == 0,
          "D passes through in HUD mode");
    CHECK(bd(LEFTB) == 0 && bu(LEFTB) == 0, "mouse fire passes through");
    CHECK(OUIL_HandleWheel(1) == 0, "wheel passes through in HUD mode");
    CHECK(!OUIL_IsOpen(), "still not modal after gameplay keys");

    /* F fires the primary action and dismisses cleanly */
    stub_exec_calls = 0; stub_exec_ret = 1;
    {
        int refresh_before = stub_refresh_count;
        CHECK(kd(SDL_SCANCODE_F) == 1, "F consumed while card visible");
        CHECK(stub_refresh_count > refresh_before,
              "dismiss refreshes border+status bar (no residue)");
    }
    CHECK(stub_exec_calls == 1 &&
          strcmp(stub_exec_action, "TrackTarget") == 0 &&
          strcmp(stub_exec_arg, "exit") == 0,
          "F executed @TrackTarget(exit)");
    CHECK(!hud_visible, "F dismisses the card");
    CHECK(ku(SDL_SCANCODE_F) == 1, "F release swallowed after consume");
    CHECK(kd(SDL_SCANCODE_F) == 0 && ku(SDL_SCANCODE_F) == 0,
          "F belongs to the game when no card shows");

    /* after dismissal PaintHudCorner paints nothing (the engine
     * border refresh + next viewport repaint own those pixels);
     * in particular it must never zero-fill the rect, which would
     * strand a black strip on the static marble border */
    memset(vbuf, 9, sizeof(vbuf));
    OUIL_Render(vbuf, 320, 200, test_pal);
    CHECK(vbuf[(OUIL_HUD_Y + 30) * 320 + OUIL_HUD_X + 30] == 9,
          "dismissed card rect left for engine repaint (no black fill)");
    CHECK(OUIL_HUD_X == 184 && OUIL_HUD_Y == 14 &&
          OUIL_HUD_W == 118 && OUIL_HUD_H == 38,
          "mini-HUD fallback rect is (184,14,118,38)");
    memset(vbuf, 9, sizeof(vbuf));
    OUIL_Render(vbuf, 320, 200, test_pal);
    CHECK(vbuf[(OUIL_HUD_Y + 30) * 320 + OUIL_HUD_X + 30] == 9,
          "no stale card pixels after dismiss");

    /* backtick: summon, repeat-safe, dismiss */
    reset_stub_game();
    stub_state = ev_base_state();
    CHECK(kd(GRAVE) == 1 && hud_visible && hud_pending_active,
          "backtick summons a card when hidden");
    CHECK(kd(GRAVE) == 1 && hud_visible,
          "backtick repeat does not re-toggle");
    CHECK(ku(GRAVE) == 1, "backtick release consumed");
    pump_until_card_done();
    OUIL_Render(vbuf, 320, 200, test_pal);
    CHECK(kd(GRAVE) == 1 && !hud_visible, "backtick dismisses the card");
    CHECK(ku(GRAVE) == 1, "backtick release consumed");

    /* F9 also fires the primary action in HUD mode */
    CHECK(kd(GRAVE) == 1 && hud_visible, "summon again for F9");
    CHECK(ku(GRAVE) == 1, "grave up");
    pump_until_card_done();
    OUIL_Render(vbuf, 320, 200, test_pal);
    stub_exec_calls = 0; stub_exec_ret = 1;
    CHECK(kd(F9) == 1 && stub_exec_calls == 1 && !hud_visible,
          "F9 fires primary action and dismisses");
    CHECK(ku(F9) == 1, "F9 release consumed");
}

static void test_hud_auto_dismiss_and_events_out(void) {
    char buf[8192];
    FILE *f;
    size_t n;
    init_hud();
    snprintf(events_path, sizeof(events_path), "/tmp/ouil_test_events.ndjson");
    snprintf(telemetry_path, sizeof(telemetry_path),
             "/tmp/ouil_test_telemetry.json");
    remove("/tmp/ouil_test_events.ndjson");
    remove("/tmp/ouil_test_telemetry.json");

    stub_state = ev_base_state();
    pump_n(1); /* LEVEL_START: logged, silent (no popup) */
    CHECK(!hud_visible, "LEVEL_START does not pop up by default");
    /* summoned cards still auto-dismiss after ~5s */
    CHECK(kd(GRAVE) == 1 && hud_visible, "backtick summons a card");
    CHECK(ku(GRAVE) == 1, "grave release consumed");
    pump_until_card_done();
    CHECK(hud_visible, "card visible before auto-dismiss");
    pump_n(OUIL_IRIS_DISMISS_TICS + 5);
    CHECK(!hud_visible, "card auto-dismisses after ~180 tics");

    /* damage crossing below 40 emits NDJSON + refreshes telemetry,
     * still without popping up (silent by default) */
    stub_state.health = 39;
    pump_n(3);
    CHECK(!hud_visible, "LOW_HEALTH does not pop up by default");
    f = fopen("/tmp/ouil_test_events.ndjson", "rb");
    CHECK(f != NULL, "events-out file written");
    if (f) {
        n = fread(buf, 1, sizeof(buf) - 1, f);
        buf[n] = 0;
        fclose(f);
        CHECK(strstr(buf, "\"event\":\"LEVEL_START\"") != NULL,
              "NDJSON has LEVEL_START line");
        CHECK(strstr(buf, "\"event\":\"LOW_HEALTH\"") != NULL,
              "NDJSON has LOW_HEALTH line");
        CHECK(strstr(buf, "\"value\":39") != NULL,
              "NDJSON carries the event value");
    }
    f = fopen("/tmp/ouil_test_telemetry.json", "rb");
    CHECK(f != NULL, "telemetry-out refreshed on event");
    if (f) {
        n = fread(buf, 1, sizeof(buf) - 1, f);
        buf[n] = 0;
        fclose(f);
        CHECK(strstr(buf, "\"health\":39") != NULL,
              "telemetry snapshot shows event-time health");
    }

    /* FLANK pops up (spatial danger) and dismisses in ~3.5s */
    stub_state = ev_base_state();
    stub_state.flank_count = 1;
    stub_state.flank_dist_m = 8;
    stub_state.flank_bearing = -170;
    stub_state.nearby_count = 1;
    stub_state.nearby[0].kind = OUIL_BLIP_MONSTER;
    stub_state.nearby[0].dist_m = 8;
    stub_state.nearby[0].bearing = -170;
    stub_state.nearby[0].alert = 1;
    pump_n(2);
    CHECK(hud_visible, "FLANK alert pops up unprompted");
    pump_until_card_done();
    CHECK(hud_visible, "FLANK card streamed in");
    pump_n(OUIL_IRIS_FLANK_DISMISS_TICS + 5);
    CHECK(!hud_visible, "FLANK auto-dismisses after ~3.5s");
    f = fopen("/tmp/ouil_test_events.ndjson", "rb");
    CHECK(f != NULL, "events-out still readable after FLANK");
    if (f) {
        n = fread(buf, 1, sizeof(buf) - 1, f);
        buf[n] = 0;
        fclose(f);
        CHECK(strstr(buf, "\"event\":\"FLANK\"") != NULL,
              "NDJSON has FLANK line");
    }
    f = fopen("/tmp/ouil_test_telemetry.json", "rb");
    CHECK(f != NULL, "telemetry-out refreshed on FLANK");
    if (f) {
        n = fread(buf, 1, sizeof(buf) - 1, f);
        buf[n] = 0;
        fclose(f);
        CHECK(strstr(buf, "\"flank_dist_m\":8") != NULL,
              "telemetry carries flank_dist_m");
        CHECK(strstr(buf, "\"flank_bearing\":-170") != NULL,
              "telemetry carries flank_bearing");
        CHECK(strstr(buf, "\"radar_on\":1") != NULL,
              "telemetry carries radar_on");
        CHECK(strstr(buf, "\"nearby\":[{\"kind\":\"monster\"") != NULL,
              "telemetry carries nearby blips");
        CHECK(strstr(buf, "\"nearest_enemy_m\":12") != NULL,
              "telemetry carries nearest_enemy_m");
    }

    /* modal flag still available for the tokyo demo */
    reset_adapter_state();
    stub_modal = 1; stub_live = 0; stub_replay = 0; stub_shot = 0;
    myargv[0] = (char *)"test_adapter";
    OUIL_Init();
    CHECK(!hud_mode && !ouil_hud_mode(O), "-openui-modal selects modal");
}

/* --- Milestone 4: radar paint, translucency compositing, R key,
 * @ToggleRadar/@TrackTarget("enemy") dispatch, live action lines --- */

static void test_radar_and_translucency(void) {
    int i;
    int cx = OUIL_RADAR_X + OUIL_RADAR_W / 2;
    int cy = OUIL_RADAR_Y + OUIL_RADAR_H / 2;
    init_hud();
    stub_state = ev_base_state(); /* radar_on=1, 2 blips */
    colormaps = NULL;

    /* radar paints over a pattern buffer with dark_lut fallback */
    memset(vbuf, 9, sizeof(vbuf));
    OUIL_Render(vbuf, 320, 200, test_pal);
    ensure_lut(test_pal);
    CHECK(vbuf[OUIL_RADAR_Y * 320 + OUIL_RADAR_X] == render_lut[OUIL_P_BORDER],
          "radar steel hairline border painted (top-left corner)");
    CHECK(vbuf[(OUIL_RADAR_Y + 35) * 320 + (OUIL_RADAR_X + 5)] == dark_lut[9],
          "radar interior is translucent glass (darkened scene, fallback)");
    CHECK(vbuf[(cy - 3) * 320 + cx] == render_lut[OUIL_P_WHITE],
          "radar centre chevron points UP");
    /* monster blip: bearing 90 (right), 10m -> rr=7px right of centre */
    CHECK(vbuf[cy * 320 + (cx + 7)] == render_lut[OUIL_P_BAR4],
          "alerted monster blip crimson-bright at bearing-relative spot");
    /* medkit blip: bearing 0 (ahead), 13m -> rr=9px above centre */
    CHECK(vbuf[(cy - 9) * 320 + cx] == render_lut[OUIL_P_GREEN],
          "medkit blip green ahead (up) of centre");
    CHECK(vbuf[100 * 320 + 100] == 9, "radar leaves centre viewport untouched");

    /* colormaps level-20 path: glass == colormaps[20*256+dst] */
    for (i = 0; i < 32 * 256; i++) fake_colormaps[i] = (unsigned char)(255 - (i & 255));
    colormaps = fake_colormaps;
    memset(vbuf, 9, sizeof(vbuf));
    OUIL_Render(vbuf, 320, 200, test_pal);
    CHECK(vbuf[(OUIL_RADAR_Y + 35) * 320 + (OUIL_RADAR_X + 5)] ==
          fake_colormaps[20 * 256 + 9],
          "GLASS composites via colormaps[20*256+dst]");
    /* summon a card: transparent pixels leave the scene untouched */
    CHECK(kd(GRAVE) == 1 && hud_visible, "summon card for compositing checks");
    CHECK(ku(GRAVE) == 1, "grave release consumed");
    pump_until_card_done();
    memset(vbuf, 9, sizeof(vbuf));
    OUIL_Render(vbuf, 320, 200, test_pal);
    CHECK(vbuf[(OUIL_HUD_Y + 10) * 320 + (OUIL_HUD_X + 110)] == 9,
          "TRANSPARENT card pixels leave 3D scene untouched");
    /* tag fill at rel (2,4): inside the tag border, left of its text */
    CHECK(vbuf[(OUIL_HUD_Y + 4) * 320 + (OUIL_HUD_X + 2)] ==
          fake_colormaps[20 * 256 + 9],
          "card GLASS backing darkens scene via colormaps");
    colormaps = NULL;
    iris_dismiss();

    /* R toggles the radar (first edge only), refresh on toggle */
    stub_exec_calls = 0;
    {
        int refresh_before = stub_refresh_count;
        CHECK(kd(SDL_SCANCODE_R) == 1, "R consumed in HUD mode");
        CHECK(stub_exec_calls == 1 &&
              strcmp(stub_exec_action, "ToggleRadar") == 0,
              "R dispatches @ToggleRadar to the game bridge");
        CHECK(stub_refresh_count > refresh_before,
              "radar toggle refreshes HUD (clean clear)");
        CHECK(kd(SDL_SCANCODE_R) == 1 && stub_exec_calls == 1,
              "R repeat does not re-toggle");
        CHECK(ku(SDL_SCANCODE_R) == 1, "R release consumed");
    }
    CHECK(stub_state.radar_on == 0, "radar now off in bridge state");
    memset(vbuf, 9, sizeof(vbuf));
    OUIL_Render(vbuf, 320, 200, test_pal);
    CHECK(vbuf[(OUIL_RADAR_Y + 35) * 320 + (OUIL_RADAR_X + 5)] == 9 &&
          vbuf[OUIL_RADAR_Y * 320 + OUIL_RADAR_X] == 9,
          "radar-off leaves zero residue in its rect");
    /* toggle back on */
    CHECK(kd(SDL_SCANCODE_R) == 1 && stub_state.radar_on == 1,
          "second R press turns radar back on");
    CHECK(ku(SDL_SCANCODE_R) == 1, "R release consumed again");

    /* @ToggleRadar card button + @TrackTarget("enemy") card button */
    {
        static const char *prog =
            "root = Stack([b1, b2])\n"
            "b1 = Button(\"RADAR\", @ToggleRadar(), \"primary\")\n"
            "b2 = Button(\"ENEMY\", @TrackTarget(\"enemy\"), \"primary\")\n";
        iris_queue_card(prog, strlen(prog));
        pump_until_card_done();
        OUIL_Render(vbuf, 320, 200, test_pal);
        stub_exec_calls = 0;
        CHECK(iris_primary_action() == 1, "F fires first card button");
        log_new_events();
        CHECK(stub_exec_calls >= 1 &&
              strcmp(stub_exec_action, "ToggleRadar") == 0,
              "@ToggleRadar button dispatches to bridge");
    }
    {
        static const char *prog =
            "root = Button(\"ENEMY\", @TrackTarget(\"enemy\"), \"primary\")\n";
        iris_queue_card(prog, strlen(prog));
        pump_until_card_done();
        OUIL_Render(vbuf, 320, 200, test_pal);
        stub_exec_calls = 0;
        stub_exec_ret = 1;
        CHECK(iris_primary_action() == 1, "F fires enemy track button");
        log_new_events();
        CHECK(stub_exec_calls == 1 &&
              strcmp(stub_exec_action, "TrackTarget") == 0 &&
              strcmp(stub_exec_arg, "enemy") == 0,
              "@TrackTarget(\\\"enemy\\\") dispatches to bridge");
    }

    /* viewport anchoring: engine-like inset viewport (32,20,256)
     * moves radar to (36,24) and card right edge to 284; the old
     * frame-edge spots stay untouched (no border bleed/residue) */
    viewwindowx = 32;
    viewwindowy = 20;
    scaledviewwidth = 256;
    stub_state.radar_on = 1;
    memset(vbuf, 9, sizeof(vbuf));
    OUIL_Render(vbuf, 320, 200, test_pal);
    ensure_lut(test_pal);
    CHECK(vbuf[24 * 320 + 36] == render_lut[OUIL_P_BORDER],
          "radar anchored at viewwindowx+4, viewwindowy+4");
    CHECK(vbuf[14 * 320 + 18] == 9,
          "fallback radar spot untouched under engine viewport");
    /* card: right edge 284 -> x=166, y=24 (compass inactive) */
    CHECK(kd(GRAVE) == 1 && hud_visible, "summon card under inset viewport");
    CHECK(ku(GRAVE) == 1, "grave release consumed");
    pump_until_card_done();
    memset(vbuf, 9, sizeof(vbuf));
    OUIL_Render(vbuf, 320, 200, test_pal);
    /* tag fill glass at card rel (2,4) -> abs (168,28); old fixed
     * spot at (312,22) (190+124-2, 14+8) must stay pattern */
    CHECK(vbuf[28 * 320 + 168] == dark_lut[9],
          "card anchored right edge inside viewport (glass pixel)");
    CHECK(vbuf[22 * 320 + 312] == 9,
          "old frame-edge card spot untouched (no border bleed)");
    /* compass active pushes the card below the strip (+12) */
    stub_tracked_active = 1;
    snprintf(stub_tracked_label, sizeof(stub_tracked_label), "EXIT");
    stub_tracked_dist = 48;
    stub_tracked_bearing = 0;
    memset(vbuf, 9, sizeof(vbuf));
    OUIL_Render(vbuf, 320, 200, test_pal);
    CHECK(vbuf[40 * 320 + 168] == dark_lut[9],
          "card drops below active compass strip");
    stub_tracked_active = 0;
    iris_dismiss();
    viewwindowx = 0;
    viewwindowy = 0;
    scaledviewwidth = 0;
}

static void test_live_action_lines(void) {
    static const char *prog_head =
        "root = Stack([badge, txt, act])\n"
        "badge = Tag(\"MEDKIT\", \"green\")\n"
        "txt = TextContent(\"MEDKIT 13m\")\n"
        "act = Button(\"[F] TRACK\", @TrackTarget(\"medkit\"), \"primary\")\n";
    FILE *tmp;
    reset_adapter_state();
    stub_live = 1; stub_replay = 0; stub_shot = 0;
    stub_modal = 0; /* HUD mode */
    stub_state = ev_base_state();
    myargv[0] = (char *)"test_adapter";
    tmp = tmpfile();
    CHECK(tmp != NULL, "live action tmpfile created");
    if (!tmp) return;
    fputs(prog_head, tmp);
    fputs("\n@TrackTarget(\"medkit\")\n", tmp);
    fflush(tmp);
    lseek(fileno(tmp), 0, SEEK_SET);
    dup2(fileno(tmp), STDIN_FILENO);
    OUIL_Init();
    CHECK(live_mode && hud_mode && !OUIL_IsOpen(), "live HUD mode for action lines");
    stub_exec_calls = 0;
    pump_n(3);
    CHECK(stub_exec_calls == 1 &&
          strcmp(stub_exec_action, "TrackTarget") == 0 &&
          strcmp(stub_exec_arg, "medkit") == 0,
          "bare @TrackTarget line executes immediately (voice protocol)");
    CHECK(ouil_input_bytes(O) == strlen(prog_head) + 1,
          "action line is not fed to the OpenUI parser");
    CHECK(hud_visible, "voice card shows in the mini-HUD");
    fclose(tmp);

    /* no-arg action line: @ToggleRadar() */
    reset_adapter_state();
    stub_live = 1; stub_replay = 0; stub_shot = 0;
    stub_modal = 0;
    stub_state = ev_base_state();
    myargv[0] = (char *)"test_adapter";
    tmp = tmpfile();
    if (!tmp) return;
    fputs("@ToggleRadar()\n", tmp);
    fflush(tmp);
    lseek(fileno(tmp), 0, SEEK_SET);
    dup2(fileno(tmp), STDIN_FILENO);
    OUIL_Init();
    stub_exec_calls = 0;
    pump_n(2);
    CHECK(stub_exec_calls == 1 &&
          strcmp(stub_exec_action, "ToggleRadar") == 0 &&
          stub_state.radar_on == 0,
          "bare @ToggleRadar() line flips radar immediately");
    fclose(tmp);
}

int main(void) {
    myargv[0] = (char *)"test_adapter";
    OUIL_Init();
    hud_mode = 0; /* Milestone-1/2 tests below drive the modal visor */
    if (O) ouil_set_hud_mode(O, 0);
    stub_modal = 1;
    test_held_movement_across_open();
    test_toggle_repeat();
    test_focus_loss();
    test_mouse_handoff();
    test_escape_handoff();
    test_no_spurious_releases();
    test_delayed_open_and_pause();
    test_presented_frame_captures();
    test_live_not_gated();
    test_game_sync_and_dispatch();
    test_inset_mouse_compass_render();
    test_event_detector();
    test_card_builder();
    test_hud_passthrough_and_hotkeys();
    test_hud_auto_dismiss_and_events_out();
    test_radar_and_translucency();
    test_live_action_lines();
    printf("adapter checks=%d failures=%d\n", checks, failures);
    return failures > 200 ? 200 : failures;
}
