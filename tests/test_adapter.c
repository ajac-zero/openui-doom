/*
 * test_adapter.c -- input-handoff regression tests for the DOOM
 * adapter (openui/ouil_doom.c), compiled against stub engine
 * boundary functions that record synthetic releases.
 *
 * Covered transitions:
 *  - key held by the game when the overlay opens: released exactly
 *    once via the engine path, repeats and the physical release
 *    swallowed, fresh press after close delivered again;
 *  - overlay-pressed keys: their releases never leak to the game
 *    after the overlay closes;
 *  - grave/F9 key repeat does not re-toggle;
 *  - window focus loss releases game-held input once and swallows
 *    late repeats/releases;
 *  - mouse buttons follow the same ownership rules;
 *  - Esc closes the overlay and is then game-owned again.
 *
 * Return value of OUIL_HandleKey/OUIL_HandleMouseButton is treated
 * as "consumed" (1) vs delivered to the game (0), matching the
 * i_video.c hook contract.
 */
#include <stdio.h>
#include <string.h>

#include "SDL.h"

#include "ouil_doom.h"

/* --- stubs for the engine boundary --------------------------------- */

int myargc = 1;
char *myargv[] = {(char *)"test_adapter", NULL};

int M_CheckParm(const char *check) { (void)check; return 0; }
int M_CheckParmWithArgs(const char *check, int num_args) {
    (void)check; (void)num_args; return 0;
}

static int quit_calls;
void I_Quit(void) { quit_calls++; }

static int release_key_count[512];
static int release_mouse_calls;

void OUIL_ReleaseGameKey(int scancode) {
    if (scancode >= 0 && scancode < 512) release_key_count[scancode]++;
}

void OUIL_ReleaseGameMouse(void) { release_mouse_calls++; }

/* --- test scaffolding ---------------------------------------------- */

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

/* key/button helpers: down=1 returns consumed? */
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
    kd(GRAVE); ku(GRAVE);
    if (OUIL_IsOpen()) { /* was open: toggle again to close */
        kd(GRAVE); ku(GRAVE);
    }
}

static void test_held_movement_across_open(void) {
    reset_releases();
    CHECK(!OUIL_IsOpen(), "starts closed");
    CHECK(kd(W) == 0, "closed: W press delivered to game");
    CHECK(kd(W) == 0, "closed: W repeat still delivered (game repeats normally)");
    CHECK(release_key_count[W] == 0, "no synthetic release while closed");

    CHECK(kd(GRAVE) == 1, "grave consumed");
    CHECK(OUIL_IsOpen(), "grave opens overlay");
    CHECK(release_key_count[W] == 1, "game-held W released exactly once on entry");

    CHECK(kd(W) == 1, "held W repeat swallowed while open");
    CHECK(release_key_count[W] == 1, "still exactly one synthetic release");
    CHECK(ku(W) == 1, "physical W release swallowed (game already got synthetic)");
    CHECK(release_key_count[W] == 1, "release not repeated on physical up");

    /* overlay-pressed key must not leak to the game on close */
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

int main(void) {
    OUIL_Init();
    test_held_movement_across_open();
    test_toggle_repeat();
    test_focus_loss();
    test_mouse_handoff();
    test_escape_handoff();
    test_no_spurious_releases();
    printf("adapter checks=%d failures=%d\n", checks, failures);
    return failures > 200 ? 200 : failures;
}
