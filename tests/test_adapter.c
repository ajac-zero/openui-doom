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

/* --- stubs for the engine boundary --------------------------------- */

static char replay_path_buf[256] = "/tmp/ouil_test_replay.oui";
static char shot_dir_buf[256] = "/tmp/ouil_test_shots";
static int stub_live, stub_replay, stub_shot;

static char *myargv_data[8];
char **myargv = myargv_data;
int myargc = 5;

int M_CheckParm(const char *check) {
    if (strcmp(check, "-openui-live") == 0) return stub_live ? 1 : 0;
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

/* the adapter translation unit under test */
#include "ouil_doom.c"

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

int main(void) {
    myargv[0] = (char *)"test_adapter";
    OUIL_Init();
    test_held_movement_across_open();
    test_toggle_repeat();
    test_focus_loss();
    test_mouse_handoff();
    test_escape_handoff();
    test_no_spurious_releases();
    test_delayed_open_and_pause();
    test_presented_frame_captures();
    test_live_not_gated();
    printf("adapter checks=%d failures=%d\n", checks, failures);
    return failures > 200 ? 200 : failures;
}
