/*
 * ferrum_parser.h — host-side Ferrum Software API front end.
 *
 * Spec: https://docs.xferrum.dev/print.html. Syntax, validation and reply
 * formatting come from the shared ferrum-parser library (vendor/ferrum-parser,
 * the same code as the Hurra firmware). This layer adds what a Software API
 * host owns: the serial session (echo and prompt framing, the last-result
 * rule for ';' lines, km.echo state, callback enable state, settings lock) and
 * a callback table that hands every recognized command to the application.
 *
 * Output for each line, per spec "Command Echoing" and "Command Syntax":
 *   - JUNK lines (invalid syntax) and blank lines produce no output at all.
 *   - Every other line (OK, UNKNOWN, BAD_ARGS) with echo on:
 *       <line as received>\r\n  <result>\r\n  ">>> "
 *     UNKNOWN and BAD_ARGS commands have no effect and no result.
 *   - With echo off (km.echo(0)): only the result, if any. km.echo takes
 *     effect immediately, so the line that turns echo off is not echoed and
 *     the line that turns it on is. Echo is on when the session is created.
 *   - On a ';' line every command runs in order and only the result of the
 *     last command that produced one is sent.
 * Results are formatted by this layer from the values the callbacks return,
 * and the whole line's output is written after the line has run. Callback
 * lines (Axes(...), Keys(...), ...) sent with ferrum_parser_send_*() while a
 * line is running are held and written after that line's prompt.
 *
 * Callbacks run synchronously from ferrum_parser_feed_byte(). Every entry may
 * be NULL; a NULL query callback makes the command reply with what the spec
 * gives for a missing or unavailable feature (see each entry).
 */
#ifndef HURRA_FERRUM_PARSER_H
#define HURRA_FERRUM_PARSER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ferrum_parse.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One Ferrum serial session. (Named "session" because the shared library
 * already uses ferrum_parser_t for its per-line parser state.) */
typedef struct ferrum_session ferrum_session_t;

typedef struct {
    /* ── km.* misc ──────────────────────────────────────────────────────── */
    /* km.version(): optional hook (e.g. a firmware health probe). The reply
     * is always "kmbox: Ferrum". */
    void (*on_version)    (void *user);
    /* km.has_mouse/has_keyboard/has_controller(): 1 if such a device is
     * connected. NULL replies 0. */
    int  (*on_has_device) (ferrum_dev_t dev, void *user);
    /* device.VID()/device.PID(): return 0 and set *id, or nonzero when there
     * is no peripheral. NULL or nonzero replies the spec defaults 046d/c53f. */
    int  (*on_device_id)  (bool pid, uint16_t *id, void *user);

    /* ── Mouse ──────────────────────────────────────────────────────────── */
    void (*on_move)       (int32_t x, int32_t y, void *user);
    /* mask is one FERRUM_BTN_* bit. */
    void (*on_button_set) (uint8_t mask, uint8_t state, void *user);
    int  (*on_button_get) (uint8_t mask, void *user);           /* NULL: 0 */
    void (*on_click)      (uint8_t button_0based, void *user);
    void (*on_wheel)      (int32_t n, void *user);              /* raw; clamp to int8 */

    /* km.lock_ml/mr/mm/ms1/ms2/mx/my/mw, and lock_mx/my/mw + and -.
     * dir is FERRUM_DIR_BOTH for the plain names (buttons always BOTH). */
    void (*on_lock_set)   (ferrum_lock_t which, ferrum_dir_t dir,
                           uint8_t state, void *user);
    int  (*on_lock_get)   (ferrum_lock_t which, ferrum_dir_t dir,
                           void *user);                         /* NULL: 0 */

    /* km.scale_mx/my/mw[+|-]: value in millionths (FERRUM_DEC_ONE = 1.0),
     * 0..16.0. on_scale_get fills both directions; NULL replies 1.0. */
    void (*on_scale_set)  (ferrum_axis_t axis, ferrum_dir_t dir,
                           uint32_t value, void *user);
    void (*on_scale_get)  (ferrum_axis_t axis, uint32_t *pos, uint32_t *neg,
                           void *user);

    /* km.catch_xy([dur], [include_sw]): fill the x/y input summed over the
     * LAST dur_ms milliseconds (physical input, plus software input when
     * include_sw) and return at once; the session replies "(x, y)". dur_ms
     * is 0..1000 and is 1000 when the client gave none. NULL replies (0, 0). */
    void (*on_catch_xy)   (uint32_t dur_ms, bool include_sw,
                           int32_t *x, int32_t *y, void *user);

    /* ── Keyboard ───────────────────────────────────────────────────────── */
    void (*on_kb_down)    (uint8_t hid, void *user);
    void (*on_kb_up)      (uint8_t hid, void *user);
    void (*on_kb_press)   (uint8_t hid, void *user);
    /* op: 0=down, 1=up, 2=press. n is 1..FERRUM_MAX_MULTI. */
    void (*on_kb_multi)   (int op, const uint8_t *keys, size_t n, void *user);
    /* Called only with a recognized key; km.isdown() with no key or an
     * unknown key replies 0 without calling. NULL replies 0. */
    int  (*on_kb_isdown)  (uint8_t hid, void *user);
    void (*on_kb_mask_set)(uint8_t hid, uint8_t state, void *user);   /* 0/1 */
    int  (*on_kb_mask_get)(uint8_t hid, void *user);            /* NULL: 0 */
    /* km.init(): clear all keyboard masks. */
    void (*on_init)       (void *user);

    /* ── Controller ─────────────────────────────────────────────────────── */
    /* km.controller(): fill the physical state. NULL replies all zeros. */
    void (*on_controller_get)(uint32_t *buttons,
                              int32_t axes[FERRUM_CAXIS__COUNT], void *user);
    /* km.controller(name=value, ...): cmd->u.controller holds the overrides. */
    void (*on_controller_set)(const ferrum_cmd_t *cmd, void *user);

    /* ── Callback toggles ───────────────────────────────────────────────── */
    /* km.buttons/axes/keys/controller_axes/controller_buttons(0|1). The
     * session keeps the enable state (and answers the no-argument queries);
     * these hooks only report changes, e.g. to start telemetry. */
    void (*on_cb_buttons_set)     (uint8_t enable, void *user);
    void (*on_cb_axes_set)        (uint8_t enable, void *user);
    void (*on_cb_keys_set)        (uint8_t enable, void *user);
    void (*on_cb_ctrl_axes_set)   (uint8_t enable, void *user);
    void (*on_cb_ctrl_buttons_set)(uint8_t enable, void *user);

    /* ── Extensions outside the Software API ───────────────────────────── */
    void (*on_baud)       (uint32_t baud, void *user);   /* Legacy API only */
    void (*on_human)      (uint32_t level, void *user);  /* Hurra: 0..3 */

    /* ── ferrum.* ───────────────────────────────────────────────────────── */
    /* ferrum.output(0|1): return the state now in effect (1 = MouseOutput
     * lines will be sent). NULL keeps it 0 (output unavailable). */
    int      (*on_output_set)    (uint8_t enable, void *user);
    /* ferrum.move_multiplier/mouse_rendering/no_baseline_frame/
     * no_button_release. Values: 0/1, or millionths for the multiplier.
     * Sets are dropped while settings are locked. NULL get replies 1.0 for
     * the multiplier and 0 for the others. */
    void     (*on_tweak_set)     (ferrum_tweak_t which, uint32_t value, void *user);
    uint32_t (*on_tweak_get)     (ferrum_tweak_t which, void *user);
    /* ferrum.settings_locked(): NULL replies 0. */
    int      (*on_settings_locked)(void *user);
    /* ferrum.serial_<dev>(): copy the serial (no quotes) into buf and return
     * its length, or return -1 when no device has that type (no reply).
     * NULL: no reply. */
    int      (*on_serial_get)    (ferrum_dev_t dev, char *buf, size_t cap, void *user);
    void     (*on_serial_set)    (ferrum_dev_t dev, const char *s, size_t len, void *user);
    void     (*on_serial_reset)  (ferrum_dev_t dev, void *user);

    /* ── mouse_proxy.* ──────────────────────────────────────────────────── */
    void   (*on_proxy_start) (uint8_t window, void *user);       /* 3..240 */
    /* Copy up to max unmodified frames, oldest first; return the count.
     * NULL replies "[  ]" (proxy not running). */
    size_t (*on_proxy_fetch) (ferrum_frame_t *out, size_t max, void *user);
    /* Frames are already clamped as the spec requires. */
    void   (*on_proxy_modify)(const ferrum_frame_t *frames, size_t n, void *user);
    void   (*on_proxy_stop)  (void *user);
} ferrum_callbacks_t;

/* Writer for all session output. */
typedef void (*ferrum_write_fn)(const uint8_t *buf, size_t n, void *user);

ferrum_session_t *ferrum_parser_create(const ferrum_callbacks_t *cbs, void *user);
void              ferrum_parser_destroy(ferrum_session_t *p);

/* Install the output channel. With w == NULL (the default after create)
 * nothing is written. Callback text sent by the application must go through
 * ferrum_parser_send_*() so it stays ordered with replies. */
void ferrum_parser_set_writer(ferrum_session_t *p, ferrum_write_fn w, void *user);

/* Feed one byte of input. A line is run when its terminator (\r or \n) is
 * seen. A partial line is dropped after FERRUM_IDLE_GAP_MS of silence. */
void ferrum_parser_feed_byte(ferrum_session_t *p, uint8_t b);
/* Apply the idle-gap rule without a new byte (call from the poll loop). */
void ferrum_parser_tick(ferrum_session_t *p);

/* The client closed the serial port: re-enable echo and turn ferrum.output
 * off (spec "Reconnecting", "Hardware Output"). */
void ferrum_parser_port_closed(ferrum_session_t *p);

bool ferrum_parser_echo(const ferrum_session_t *p);
/* Enable state of a callback: FERRUM_CMD_CB_BUTTONS, _CB_AXES, _CB_KEYS,
 * _CB_CTRL_AXES, _CB_CTRL_BUTTONS. */
bool ferrum_parser_cb_enabled(const ferrum_session_t *p, ferrum_cmd_kind_t which);
/* Whether ferrum.output is on. */
bool ferrum_parser_output_enabled(const ferrum_session_t *p);

/* ── Callback lines ───────────────────────────────────────────────────────
 * Each sends nothing unless its callback is enabled, and always ends with
 * "\r\n>>> " (spec: callbacks carry the prompt even with echo off). The
 * caller decides when state changed; these do no deduplication. */
void ferrum_parser_send_buttons(ferrum_session_t *p, uint8_t bitmap);
void ferrum_parser_send_axes   (ferrum_session_t *p, int32_t dx, int32_t dy,
                                int32_t scroll);
/* keys: HID codes in any order, zeros skipped, duplicates collapsed. */
void ferrum_parser_send_keys   (ferrum_session_t *p, const uint8_t *keys, size_t n);
void ferrum_parser_send_ctrl_axes   (ferrum_session_t *p,
                                     const int32_t axes[FERRUM_CAXIS__COUNT]);
void ferrum_parser_send_ctrl_buttons(ferrum_session_t *p, uint32_t buttons);
/* Any other asynchronous text (e.g. MouseOutput lines), sent as is. */
void ferrum_parser_send_raw    (ferrum_session_t *p, const void *buf, size_t n);

/* ── Stateless callback formatters (writer-based) ─────────────────────────
 * Each writes one complete callback line ending in "\r\n>>> ". */
void ferrum_emit_buttons_cb(ferrum_write_fn w, void *u, uint8_t bitmap);
void ferrum_emit_axes_cb   (ferrum_write_fn w, void *u,
                            int32_t dx, int32_t dy, int32_t scroll);
/* Sorted ascending, zero slots skipped, duplicates collapsed. */
void ferrum_emit_keys_cb   (ferrum_write_fn w, void *u,
                            const uint8_t *keys, size_t n);

#ifdef __cplusplus
}
#endif

#endif /* HURRA_FERRUM_PARSER_H */
