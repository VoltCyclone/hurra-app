/*
 * frontend_vcom.c — VCOM (PTY/com0com) frontend: Ferrum Software API over a
 * virtual serial port.
 *
 * The session (ferrum_parser.c) handles syntax, echo, prompts and reply text;
 * this file maps each command onto the input sink (move/button/wheel hot
 * path) or the Hurra client, and turns the firmware's physical-input
 * telemetry into Ferrum callbacks and km.catch_xy history.
 *
 * Commands the Hurra protocol cannot carry are left to the session's
 * defaults, which reply as the spec does for a missing feature: scales read
 * 1.0, directional locks follow the whole-axis lock, controller reads zeros,
 * device.VID/PID give 046d/c53f, ferrum.output stays 0, ferrum.serial_*
 * give no reply, mouse_proxy.fetch() gives "[  ]". km.baud is Legacy API
 * only and does nothing here.
 */

#include "frontend_vcom.h"
#include "ferrum_parser.h"
#include "virtual_port.h"
#include "hurra.h"
#include "hurra_types.h"
#include "motion_history.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── VCOM implementation state ─────────────────────────────────────────── */

typedef struct {
    vp_port_t        *vp;
    ferrum_session_t *parser;
    input_sink_t     *sink;
    hurra_client_t   *hc;
    int               timeout_ms;

    /* Optional host health hook, fired on each `version` re-probe. */
    vcom_health_cb    health_cb;
    void             *health_user;

    /* Host copies of state the firmware cannot read back. PHYS_MASK has no
     * getter, and KB_MASK has none either. */
    uint8_t  mouse_locks;        /* bit per ferrum_lock_t (ML..MW) */
    uint8_t  key_masks[32];      /* bit per HID key */

    /* Last physical state seen on the CB_PHYS stream, for change-only
     * button and key callbacks. */
    uint8_t  phys_buttons;
    uint8_t  phys_keys[32];      /* bit per HID key, modifiers as 224..231 */

    /* km.catch_xy history: physical (CB_PHYS) and software (our moves). */
    motion_history_t hist;

    /* API Tweaks (ferrum.*), in memory for the life of the bridge. */
    uint32_t tweak[4];
    int64_t  carry_x, carry_y;   /* move-multiplier remainders, millionths */
} vcom_t;

/* ── Write helpers ─────────────────────────────────────────────────────── */

/* Loop-write; drop remainder on buffer-full rather than spinning forever. */
static void vcom_write_all(vp_port_t *vp, const uint8_t *buf, size_t n) {
    size_t off = 0;
    while (off < n) {
        int w = vp_write(vp, buf + off, n - off);
        if (w < 0) return;
        if (w == 0) return;  /* Buffer full / no reader — drop the rest. */
        off += (size_t)w;
    }
}

/* Session writer: all Ferrum output (echo, results, prompts, callbacks). */
static void vcom_write(const uint8_t *buf, size_t n, void *user) {
    vcom_t *v = (vcom_t *)user;
    vcom_write_all(v->vp, buf, n);
}

/* ── Helpers ───────────────────────────────────────────────────────────── */

static int btn_index_for_mask(uint8_t mask) {
    switch (mask) {
        case FERRUM_BTN_LEFT:   return 0;
        case FERRUM_BTN_RIGHT:  return 1;
        case FERRUM_BTN_MIDDLE: return 2;
        case FERRUM_BTN_SIDE1:  return 3;
        case FERRUM_BTN_SIDE2:  return 4;
        default:                return -1;
    }
}

static bool bit_get(const uint8_t *set, uint8_t k) {
    return (set[k >> 3] >> (k & 7)) & 1u;
}
static void bit_put(uint8_t *set, uint8_t k, bool on) {
    if (on) set[k >> 3] |= (uint8_t)(1u << (k & 7));
    else    set[k >> 3] &= (uint8_t)~(1u << (k & 7));
}

/* ferrum_lock_t ML..MW line up with the firmware PHYS_MASK mouse codes. */
static uint8_t mask_code_for_lock(ferrum_lock_t which) {
    switch (which) {
        case FERRUM_LOCK_ML:  return HURRA_MASK_ML;
        case FERRUM_LOCK_MR:  return HURRA_MASK_MR;
        case FERRUM_LOCK_MM:  return HURRA_MASK_MM;
        case FERRUM_LOCK_MS1: return HURRA_MASK_MS1;
        case FERRUM_LOCK_MS2: return HURRA_MASK_MS2;
        case FERRUM_LOCK_MX:  return HURRA_MASK_MX;
        case FERRUM_LOCK_MY:  return HURRA_MASK_MY;
        default:              return HURRA_MASK_WHEEL;
    }
}

/* ── Telemetry handlers (Hurra physical stream → Ferrum callbacks) ─────── */

/* TLM_PHYS_AXIS: int16 dx | int16 dy | int8 wheel, little-endian, the
 * mouse's own input before locks. Feeds km.catch_xy and km.axes. */
static void fv_tlm_phys_axis(uint8_t type, const uint8_t *data,
                             uint16_t len, void *user) {
    (void)type;
    vcom_t *v = (vcom_t *)user;
    if (len < 5) return;
    int16_t dx = (int16_t)((uint16_t)data[0] | ((uint16_t)data[1] << 8));
    int16_t dy = (int16_t)((uint16_t)data[2] | ((uint16_t)data[3] << 8));
    int8_t  w  = (int8_t)data[4];
    if (dx || dy)
        motion_history_add(&v->hist, motion_history_now_ms(), dx, dy, false);
    if (dx || dy || w)
        ferrum_parser_send_axes(v->parser, dx, dy, w);
}

/* TLM_PHYS_BUTTONS: uint8 bitmap, sent with every report; km.buttons only
 * reports changes. */
static void fv_tlm_phys_buttons(uint8_t type, const uint8_t *data,
                                uint16_t len, void *user) {
    (void)type;
    vcom_t *v = (vcom_t *)user;
    if (len < 1 || data[0] == v->phys_buttons) return;
    v->phys_buttons = data[0];
    ferrum_parser_send_buttons(v->parser, data[0]);
}

/* TLM_PHYS_KB: modifier | reserved | keys[6]. Modifier bits are reported as
 * key codes 224..231, as in the spec's key table; codes 1..3 are HID error
 * codes, not keys. */
static void fv_tlm_phys_kb(uint8_t type, const uint8_t *data,
                           uint16_t len, void *user) {
    (void)type;
    vcom_t *v = (vcom_t *)user;
    if (len < 8) return;
    uint8_t set[32] = {0};
    uint8_t list[14];
    size_t  n = 0;
    for (int b = 0; b < 8; b++)
        if (data[0] & (1u << b)) {
            list[n++] = (uint8_t)(224 + b);
            bit_put(set, (uint8_t)(224 + b), true);
        }
    for (int i = 2; i < 8; i++)
        if (data[i] >= 4) {
            list[n++] = data[i];
            bit_put(set, data[i], true);
        }
    if (memcmp(set, v->phys_keys, sizeof set) == 0) return;
    memcpy(v->phys_keys, set, sizeof set);
    ferrum_parser_send_keys(v->parser, list, n);
}

/* ── Ferrum callbacks → sink / hurra calls ─────────────────────────────── */

/* km.version(): probe firmware so link health stays fresh; the session
 * replies "kmbox: Ferrum". */
static void fv_version(void *user) {
    vcom_t *v = (vcom_t *)user;
    char tmp[64] = {0};
    int rc = hurra_version(v->hc, tmp, sizeof(tmp), 250);
    if (rc == 0) {
        fprintf(stderr, "version probe ok: fw=\"%s\"\n", tmp);
    } else {
        fprintf(stderr, "version probe FAILED: rc=%d  (firmware not responding on real UART)\n", rc);
    }
    fflush(stderr);
    if (v->health_cb) v->health_cb(v->health_user, rc == 0);
}

/* Hurra always presents a mouse and a keyboard to the output PC and takes
 * software input for both; it has no controller support. */
static int fv_has_device(ferrum_dev_t dev, void *user) {
    (void)user;
    return dev != FERRUM_DEV_CONTROLLER;
}

/* km.move: apply ferrum.move_multiplier with carried remainders (spec "Move
 * Multiplier"), record for catch_xy, then hand to the sink. */
static void fv_move(int32_t x, int32_t y, void *user) {
    vcom_t *v = (vcom_t *)user;
    uint32_t mult = v->tweak[FERRUM_TWEAK_MOVE_MULTIPLIER];
    int32_t ox = x, oy = y;
    if (mult != FERRUM_DEC_ONE) {
        int64_t ax = v->carry_x + (int64_t)x * mult;
        int64_t ay = v->carry_y + (int64_t)y * mult;
        ox = (int32_t)(ax / FERRUM_DEC_ONE);
        oy = (int32_t)(ay / FERRUM_DEC_ONE);
        v->carry_x = ax - (int64_t)ox * FERRUM_DEC_ONE;
        v->carry_y = ay - (int64_t)oy * FERRUM_DEC_ONE;
    }
    if (ox == 0 && oy == 0) return;   /* (0, 0) after multiplying: not sent */
    motion_history_add(&v->hist, motion_history_now_ms(), ox, oy, true);
    v->sink->move(v->sink, ox, oy);
}

static void fv_button_set(uint8_t mask, uint8_t state, void *user) {
    vcom_t *v = (vcom_t *)user;
    int idx = btn_index_for_mask(mask);
    if (idx < 0) return;
    v->sink->button(v->sink, idx, state);
}

static int fv_button_get(uint8_t mask, void *user) {
    vcom_t *v = (vcom_t *)user;
    int idx = btn_index_for_mask(mask);
    if (idx < 0) return 0;
    bool down = false;
    int rc = hurra_button_get(v->hc, (uint8_t)idx, &down, v->timeout_ms);
    return rc == 0 && down;
}

/* Click: no sink verb for click; call hurra directly (1-based button). */
static void fv_click(uint8_t button_0based, void *user) {
    vcom_t *v = (vcom_t *)user;
    (void)hurra_click(v->hc, (uint8_t)(button_0based + 1), 1, 0);
}

static void fv_wheel(int32_t n, void *user) {
    vcom_t *v = (vcom_t *)user;
    v->sink->wheel(v->sink, n);
}

/* Locks map onto the firmware's physical-input mask, which works on both
 * firmware lines and covers the wheel. It masks whole axes only, so the
 * directional forms (lock_mx+ etc.) cannot be set; reading one reports the
 * whole-axis lock, which is what the device is doing. */
static void fv_lock_set(ferrum_lock_t which, ferrum_dir_t dir, uint8_t state,
                        void *user) {
    vcom_t *v = (vcom_t *)user;
    if (dir != FERRUM_DIR_BOTH) return;
    uint8_t bit = (uint8_t)(1u << which);
    if (state) v->mouse_locks |= bit;
    else       v->mouse_locks &= (uint8_t)~bit;
    (void)hurra_phys_mask(v->hc, HURRA_MASK_MOUSE, mask_code_for_lock(which),
                          state ? 1 : 0);
}

static int fv_lock_get(ferrum_lock_t which, ferrum_dir_t dir, void *user) {
    vcom_t *v = (vcom_t *)user;
    (void)dir;
    return (v->mouse_locks >> which) & 1u;
}

/* km.catch_xy: sum the recorded input over the last dur_ms and reply at
 * once. Physical input comes from the CB_PHYS stream. */
static void fv_catch_xy(uint32_t dur_ms, bool include_sw,
                        int32_t *x, int32_t *y, void *user) {
    vcom_t *v = (vcom_t *)user;
    motion_history_sum(&v->hist, motion_history_now_ms(), dur_ms, include_sw, x, y);
}

static void fv_kb_down(uint8_t hid, void *user) {
    vcom_t *v = (vcom_t *)user; (void)hurra_kb_down(v->hc, hid);
}
static void fv_kb_up(uint8_t hid, void *user) {
    vcom_t *v = (vcom_t *)user; (void)hurra_kb_up(v->hc, hid);
}
static void fv_kb_press(uint8_t hid, void *user) {
    vcom_t *v = (vcom_t *)user;
    (void)hurra_kb_press(v->hc, hid, 80, 30);
}

static void fv_kb_multi(int op, const uint8_t *keys, size_t n, void *user) {
    vcom_t *v = (vcom_t *)user;
    switch (op) {
        case 0: (void)hurra_kb_multidown (v->hc, keys, n); break;
        case 1: (void)hurra_kb_multiup   (v->hc, keys, n); break;
        case 2: (void)hurra_kb_multipress(v->hc, keys, n); break;
    }
}

static int fv_kb_isdown(uint8_t hid, void *user) {
    vcom_t *v = (vcom_t *)user;
    bool down = false;
    int rc = hurra_kb_isdown(v->hc, hid, &down, v->timeout_ms);
    return rc == 0 && down;
}

static void fv_kb_mask_set(uint8_t hid, uint8_t state, void *user) {
    vcom_t *v = (vcom_t *)user;
    bit_put(v->key_masks, hid, state != 0);
    (void)hurra_kb_mask(v->hc, hid, state);
}

static int fv_kb_mask_get(uint8_t hid, void *user) {
    vcom_t *v = (vcom_t *)user;
    return bit_get(v->key_masks, hid);
}

/* km.init clears keyboard masks. The firmware's INIT also clears the mouse
 * locks (and any injected buttons/keys), so put the locks back. */
static void fv_init(void *user) {
    vcom_t *v = (vcom_t *)user;
    (void)hurra_init_remote(v->hc);
    memset(v->key_masks, 0, sizeof v->key_masks);
    for (int w = 0; w < FERRUM_LOCK__COUNT; w++)
        if (v->mouse_locks & (1u << w))
            (void)hurra_phys_mask(v->hc, HURRA_MASK_MOUSE,
                                  mask_code_for_lock((ferrum_lock_t)w), 1);
}

static void fv_human(uint32_t level, void *user) {
    vcom_t *v = (vcom_t *)user;
    (void)hurra_human(v->hc, (uint8_t)level);
}

/* API Tweaks. Only the move multiplier changes behavior here (applied in
 * fv_move); the others are kept so they read back as set. */
static void fv_tweak_set(ferrum_tweak_t which, uint32_t value, void *user) {
    vcom_t *v = (vcom_t *)user;
    if ((unsigned)which >= 4u) return;
    v->tweak[which] = value;
    if (which == FERRUM_TWEAK_MOVE_MULTIPLIER) v->carry_x = v->carry_y = 0;
}

static uint32_t fv_tweak_get(ferrum_tweak_t which, void *user) {
    vcom_t *v = (vcom_t *)user;
    return (unsigned)which < 4u ? v->tweak[which] : 0u;
}

/* ── frontend_t vtable functions ───────────────────────────────────────── */

static int vcom_poll(frontend_t *fe) {
    vcom_t *v = (vcom_t *)fe->impl;
    uint8_t buf[256];

    int n = vp_read(v->vp, buf, sizeof(buf));
    if (n < 0) return -1;

    for (int i = 0; i < n; i++) {
        uint8_t c = buf[i];
        ferrum_parser_feed_byte(v->parser, c);
    }
    ferrum_parser_tick(v->parser);

    return n;
}

static void vcom_close(frontend_t *fe) {
    vcom_t *v = (vcom_t *)fe->impl;
    if (!v) return;
    (void)hurra_on_telemetry(v->hc, HURRA_TYPE_TLM_PHYS_AXIS,    NULL, NULL);
    (void)hurra_on_telemetry(v->hc, HURRA_TYPE_TLM_PHYS_BUTTONS, NULL, NULL);
    (void)hurra_on_telemetry(v->hc, HURRA_TYPE_TLM_PHYS_KB,      NULL, NULL);
    (void)hurra_cb_phys(v->hc, 0);
    ferrum_parser_destroy(v->parser);
    vp_close(v->vp);
    free(v);
    fe->impl = NULL;
}

static const char *vcom_describe(frontend_t *fe) {
    vcom_t *v = (vcom_t *)fe->impl;
    return vp_slave_path(v->vp);
}

/* ── Public API ────────────────────────────────────────────────────────── */

int frontend_vcom_open(frontend_t *out, input_sink_t *sink,
                       struct hurra_client *hc,
                       const char *vp_arg, const char *link_path,
                       int request_timeout_ms,
                       vcom_health_cb health_cb, void *health_user) {
    vcom_t *v = (vcom_t *)calloc(1, sizeof(vcom_t));
    if (!v) return -1;

    v->sink        = sink;
    v->hc          = hc;
    v->timeout_ms  = request_timeout_ms;
    v->health_cb   = health_cb;
    v->health_user = health_user;

    v->vp = vp_open(vp_arg, link_path);
    if (!v->vp) {
        free(v);
        return -1;
    }

    v->tweak[FERRUM_TWEAK_MOVE_MULTIPLIER] = FERRUM_DEC_ONE;
    motion_history_init(&v->hist);

    ferrum_callbacks_t cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_version     = fv_version;
    cbs.on_has_device  = fv_has_device;
    cbs.on_move        = fv_move;
    cbs.on_button_set  = fv_button_set;
    cbs.on_button_get  = fv_button_get;
    cbs.on_click       = fv_click;
    cbs.on_wheel       = fv_wheel;
    cbs.on_lock_set    = fv_lock_set;
    cbs.on_lock_get    = fv_lock_get;
    cbs.on_catch_xy    = fv_catch_xy;
    cbs.on_kb_down     = fv_kb_down;
    cbs.on_kb_up       = fv_kb_up;
    cbs.on_kb_press    = fv_kb_press;
    cbs.on_kb_multi    = fv_kb_multi;
    cbs.on_kb_isdown   = fv_kb_isdown;
    cbs.on_kb_mask_set = fv_kb_mask_set;
    cbs.on_kb_mask_get = fv_kb_mask_get;
    cbs.on_init        = fv_init;
    cbs.on_human       = fv_human;
    cbs.on_tweak_set   = fv_tweak_set;
    cbs.on_tweak_get   = fv_tweak_get;
    /* Left NULL, so the session gives the spec's reply for a missing
     * feature: on_device_id, on_scale_*, on_controller_*, on_output_set,
     * on_settings_locked, on_serial_*, on_proxy_*. on_baud: Legacy API
     * only. on_cb_*_set: the session keeps the enables and the physical
     * stream below is always on. */

    v->parser = ferrum_parser_create(&cbs, v);
    if (!v->parser) {
        vp_close(v->vp);
        free(v);
        return -1;
    }
    ferrum_parser_set_writer(v->parser, vcom_write, v);

    /* Physical-only telemetry feeds km.buttons/axes/keys and km.catch_xy;
     * catch_xy needs history from before it is called, so the stream stays
     * on while the frontend is open. */
    (void)hurra_on_telemetry(hc, HURRA_TYPE_TLM_PHYS_AXIS,    fv_tlm_phys_axis,    v);
    (void)hurra_on_telemetry(hc, HURRA_TYPE_TLM_PHYS_BUTTONS, fv_tlm_phys_buttons, v);
    (void)hurra_on_telemetry(hc, HURRA_TYPE_TLM_PHYS_KB,      fv_tlm_phys_kb,      v);
    (void)hurra_cb_phys(hc, 1);

    out->impl     = v;
    out->poll     = vcom_poll;
    out->close    = vcom_close;
    out->describe = vcom_describe;

    return 0;
}

const char *frontend_vcom_slave_path(frontend_t *fe) {
    vcom_t *v = (vcom_t *)fe->impl;
    return vp_slave_path(v->vp);
}
