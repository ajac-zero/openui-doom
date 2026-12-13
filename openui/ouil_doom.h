/*
 * ouil_doom.h -- Chocolate Doom adapter for the OpenUI client.
 * Hooks are called from i_video.c (see patches/chocolate-hooks.patch):
 * video init/finish, the SDL event pump, and each tic.
 */
#ifndef OUIL_DOOM_H
#define OUIL_DOOM_H

/* Parse -openui* parameters (call once, after SDL video init). */
void OUIL_Init(void);

/* 1 while the overlay owns the screen and all input. */
int OUIL_IsOpen(void);

/* Per-tic pump: nonblocking stdin (live) or timed replay feeding,
 * plus the -openui-auto evidence script. */
void OUIL_Pump(void);

/* Keyboard hook: returns 1 when the event is consumed (toggle key,
 * or any key while open). scancode is an SDL_Scancode value. */
int OUIL_HandleKey(int scancode, int down, int typed_char);

/* Mouse button hook (window coords): 1 when consumed. */
int OUIL_HandleMouseButton(int button, int down, int mx, int my,
                           int win_w, int win_h);

/* Window focus lost: release game-held keys/buttons once. */
void OUIL_HandleFocusLost(void);

/* Mouse wheel hook: 1 when consumed. */
int OUIL_HandleWheel(int y);

/* Paint the overlay into the paletted software framebuffer.
 * palette_rgba points at 256 SDL_Color-like RGBA quads (the current
 * PLAYPAL mapping); our theme colours are quantized to the nearest
 * entries and the LUT is rebuilt whenever the palette changes. */
void OUIL_Render(unsigned char *vbuf, int w, int h,
                 const void *palette_rgba);

/* Clear the framebuffer once on the first closed frame. */
void OUIL_PostCloseClear(unsigned char *vbuf, int w, int h);

/* Fulfil queued auto-script captures from the presented frame. */
void OUIL_CaptureQueued(unsigned char *vbuf, int w, int h,
                        const void *palette_rgba);

/* Paint the first-open hint (replay demos, until first open). */
void OUIL_PaintHint(unsigned char *vbuf, int w, int h,
                    const void *palette_rgba);

/* Paint the persistent waypoint compass strip (top-center) while
 * the visor is closed and a tracked target is found. */
void OUIL_PaintCompass(unsigned char *vbuf, int w, int h,
                       const void *palette_rgba);

/* Visor inset geometry inside the 320x200 framebuffer: the visor
 * occupies (16,10,288,152); the 32px status bar (y=168..199)
 * stays fully visible underneath. */
#define OUIL_INSET_X 16
#define OUIL_INSET_Y 10
#define OUIL_INSET_W 288
#define OUIL_INSET_H 152

/* IRIS corner HUD rect (top-right): 150x74 at (152,16), ending at
 * x=302 -- inside the inner 3D viewport (the static marble border
 * starts at x=304), so dismissing a card can never strand black
 * pixels on the border. Leaves the weapon and the status bar
 * (y=168..199) fully unobstructed; the waypoint compass strip
 * stays at y=2..13. */
#define OUIL_HUD_X 152
#define OUIL_HUD_Y 16
#define OUIL_HUD_W 150
#define OUIL_HUD_H 74

/* Paint the IRIS corner HUD card (HUD mode, when a card is visible)
 * into the top-right rect. Called every frame while closed. */
void OUIL_PaintHudCorner(unsigned char *vbuf, int w, int h,
                         const void *palette_rgba);

#endif
