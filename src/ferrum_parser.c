/*
 * ferrum_parser.c — host-side Ferrum Software API front end.
 *
 * Line framing, syntax, validation and reply text come from the shared
 * ferrum-parser library (vendor/ferrum-parser). This file is the session:
 * it runs each line's commands through the callback table, keeps the
 * per-session state the spec defines (km.echo, callback enables,
 * ferrum.output), and writes echo / result / prompt in the order the spec
 * gives in "Command Echoing" and "Multiple Commands per Line".
 */

#include "ferrum_parser.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#endif

static uint32_t now_ms(void) {
#ifdef _WIN32
    return (uint32_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000ULL +
                      (uint64_t)ts.tv_nsec / 1000000ULL);
#endif
}

/* Longest result: a full mouse_proxy.fetch() of FERRUM_PROXY_MAX frames,
 * each at most "(-32768, -32768, -128, 255)" plus separator. */
#define RESULT_MAX (FERRUM_PROXY_MAX * 32u + FERRUM_FMT_MAX)
/* Callback lines held while a line runs. Overflow drops the newest. */
#define ASYNC_MAX  4096u

enum { CB_BUTTONS = 0, CB_AXES, CB_KEYS, CB_CTRL_AXES, CB_CTRL_BUTTONS, CB__COUNT };

struct ferrum_session {
    ferrum_callbacks_t cbs;
    void              *user;
    ferrum_line_t      lb;
    ferrum_parser_t    ps;

    ferrum_write_fn write;
    void           *write_user;

    bool echo;
    bool output;
    bool cb[CB__COUNT];

    bool   in_line;
    bool   has_result;
    size_t result_len;
    char   result[RESULT_MAX];

    size_t  async_len;
    uint8_t async[ASYNC_MAX];

    ferrum_frame_t frames[FERRUM_PROXY_MAX];
};

/* ── Output ────────────────────────────────────────────────────────────── */

static void out(ferrum_session_t *p, const void *buf, size_t n) {
    if (p->write && n) p->write((const uint8_t *)buf, n, p->write_user);
}

/* A command's result replaces any earlier one on the same line: only the
 * last result is sent. */
static void set_result(ferrum_session_t *p, const char *buf, size_t n) {
    if (n > sizeof(p->result)) n = sizeof(p->result);
    memcpy(p->result, buf, n);
    p->result_len = n;
    p->has_result = true;
}

static void result_bool(ferrum_session_t *p, int v) {
    char buf[FERRUM_FMT_MAX];
    set_result(p, buf, ferrum_fmt_bool(buf, v != 0));
}

static void send_async(ferrum_session_t *p, const void *buf, size_t n) {
    if (!p->in_line) { out(p, buf, n); return; }
    if (p->async_len + n > sizeof(p->async)) return;
    memcpy(p->async + p->async_len, buf, n);
    p->async_len += n;
}

/* ── Session lifecycle ─────────────────────────────────────────────────── */

ferrum_session_t *ferrum_parser_create(const ferrum_callbacks_t *cbs, void *user) {
    ferrum_session_t *p = (ferrum_session_t *)calloc(1, sizeof(*p));
    if (!p) return NULL;
    if (cbs) p->cbs = *cbs;
    p->user = user;
    p->echo = true;   /* Software API: echo on by default. */
    ferrum_line_reset(&p->lb);
    return p;
}

void ferrum_parser_destroy(ferrum_session_t *p) {
    free(p);
}

void ferrum_parser_set_writer(ferrum_session_t *p, ferrum_write_fn w, void *user) {
    if (!p) return;
    p->write      = w;
    p->write_user = user;
}

void ferrum_parser_port_closed(ferrum_session_t *p) {
    if (!p) return;
    p->echo = true;
    if (p->output) {
        p->output = false;
        if (p->cbs.on_output_set) (void)p->cbs.on_output_set(0, p->user);
    }
}

bool ferrum_parser_echo(const ferrum_session_t *p) { return p && p->echo; }

static int cb_slot(ferrum_cmd_kind_t k) {
    switch (k) {
    case FERRUM_CMD_CB_BUTTONS:      return CB_BUTTONS;
    case FERRUM_CMD_CB_AXES:         return CB_AXES;
    case FERRUM_CMD_CB_KEYS:         return CB_KEYS;
    case FERRUM_CMD_CB_CTRL_AXES:    return CB_CTRL_AXES;
    case FERRUM_CMD_CB_CTRL_BUTTONS: return CB_CTRL_BUTTONS;
    default:                         return -1;
    }
}

bool ferrum_parser_cb_enabled(const ferrum_session_t *p, ferrum_cmd_kind_t which) {
    int s = cb_slot(which);
    return p && s >= 0 && p->cb[s];
}

bool ferrum_parser_output_enabled(const ferrum_session_t *p) { return p && p->output; }

/* ── Dispatch ──────────────────────────────────────────────────────────── */

#define CB(fn) (p->cbs.fn)
#define CALL(fn, ...) do { if (p->cbs.fn) p->cbs.fn(__VA_ARGS__); } while (0)

static bool settings_locked(ferrum_session_t *p) {
    return CB(on_settings_locked) && CB(on_settings_locked)(p->user) != 0;
}

static void do_scale_query(ferrum_session_t *p, const ferrum_cmd_t *c) {
    uint32_t pos = FERRUM_DEC_ONE, neg = FERRUM_DEC_ONE;
    char buf[FERRUM_FMT_MAX];
    size_t n;
    CALL(on_scale_get, c->u.scale.axis, &pos, &neg, p->user);
    switch (c->u.scale.dir) {
    case FERRUM_DIR_POS: n = ferrum_fmt_decimal(buf, pos); break;
    case FERRUM_DIR_NEG: n = ferrum_fmt_decimal(buf, neg); break;
    default:             n = ferrum_fmt_scale_pair(buf, pos, neg); break;
    }
    set_result(p, buf, n);
}

static void do_fetch(ferrum_session_t *p) {
    size_t count = 0, n = 0;
    if (CB(on_proxy_fetch))
        count = CB(on_proxy_fetch)(p->frames, FERRUM_PROXY_MAX, p->user);
    if (count > FERRUM_PROXY_MAX) count = FERRUM_PROXY_MAX;
    n += ferrum_fmt_fetch_begin(p->result + n);
    for (size_t i = 0; i < count; i++) {
        const ferrum_frame_t *f = &p->frames[i];
        n += ferrum_fmt_fetch_frame(p->result + n, i == 0, f->x, f->y,
                                    f->scroll, f->buttons);
    }
    n += ferrum_fmt_fetch_end(p->result + n);
    p->result_len = n;
    p->has_result = true;
}

static void do_modify(ferrum_session_t *p, const ferrum_cmd_t *c) {
    ferrum_frame_iter_t it;
    size_t n = 0;
    ferrum_frames_begin(&it, c);
    while (n < FERRUM_PROXY_MAX && ferrum_frames_next(&it, &p->frames[n])) n++;
    CALL(on_proxy_modify, p->frames, n, p->user);
}

static void dispatch(ferrum_session_t *p, const ferrum_cmd_t *c) {
    void *u = p->user;
    char buf[FERRUM_FMT_MAX];

    switch (c->kind) {
    /* km.* misc */
    case FERRUM_CMD_VERSION:
        CALL(on_version, u);
        set_result(p, buf, ferrum_fmt_version(buf));
        break;
    case FERRUM_CMD_ECHO:
        if (c->query) result_bool(p, p->echo);
        else          p->echo = c->u.cb.enable != 0;
        break;
    case FERRUM_CMD_HAS_DEVICE:
        result_bool(p, CB(on_has_device) ? CB(on_has_device)(c->u.has.dev, u) : 0);
        break;
    case FERRUM_CMD_DEVICE_ID: {
        bool pid = c->u.device_id.pid;
        uint16_t id = 0;
        if (!CB(on_device_id) || CB(on_device_id)(pid, &id, u) != 0)
            id = pid ? 0xc53fu : 0x046du;   /* spec "VID/PID" defaults */
        set_result(p, buf, ferrum_fmt_device_id(buf, pid, id));
        break;
    }

    /* Mouse */
    case FERRUM_CMD_MOVE:  CALL(on_move, c->u.move.x, c->u.move.y, u); break;
    case FERRUM_CMD_BUTTON:
        if (c->query)
            result_bool(p, CB(on_button_get) ? CB(on_button_get)(c->u.button.mask, u) : 0);
        else
            CALL(on_button_set, c->u.button.mask, c->u.button.state, u);
        break;
    case FERRUM_CMD_CLICK: CALL(on_click, c->u.click.button, u); break;
    case FERRUM_CMD_WHEEL: CALL(on_wheel, c->u.wheel.amount, u); break;
    case FERRUM_CMD_LOCK:
        if (c->query)
            result_bool(p, CB(on_lock_get)
                           ? CB(on_lock_get)(c->u.lock.which, c->u.lock.dir, u) : 0);
        else
            CALL(on_lock_set, c->u.lock.which, c->u.lock.dir, c->u.lock.state, u);
        break;
    case FERRUM_CMD_SCALE:
        if (c->query) do_scale_query(p, c);
        else CALL(on_scale_set, c->u.scale.axis, c->u.scale.dir, c->u.scale.value, u);
        break;
    case FERRUM_CMD_CATCH_XY: {
        int32_t x = 0, y = 0;
        CALL(on_catch_xy, c->u.catch_xy.dur_ms, c->u.catch_xy.include_sw, &x, &y, u);
        set_result(p, buf, ferrum_fmt_pair(buf, x, y));
        break;
    }

    /* Keyboard */
    case FERRUM_CMD_KB_DOWN:  CALL(on_kb_down,  c->u.key.key, u); break;
    case FERRUM_CMD_KB_UP:    CALL(on_kb_up,    c->u.key.key, u); break;
    case FERRUM_CMD_KB_PRESS: CALL(on_kb_press, c->u.key.key, u); break;
    case FERRUM_CMD_KB_MULTIDOWN:
    case FERRUM_CMD_KB_MULTIUP:
    case FERRUM_CMD_KB_MULTIPRESS: {
        int op = c->kind == FERRUM_CMD_KB_MULTIDOWN ? 0 :
                 c->kind == FERRUM_CMD_KB_MULTIUP   ? 1 : 2;
        CALL(on_kb_multi, op, c->u.multi.keys, c->u.multi.count, u);
        break;
    }
    case FERRUM_CMD_KB_ISDOWN:
        /* No key or an unknown key replies 0 (spec "Get Key State"). */
        result_bool(p, (c->u.key.valid && CB(on_kb_isdown))
                       ? CB(on_kb_isdown)(c->u.key.key, u) : 0);
        break;
    case FERRUM_CMD_KB_MASK:
        if (c->query)
            result_bool(p, CB(on_kb_mask_get) ? CB(on_kb_mask_get)(c->u.mask.key, u) : 0);
        else
            CALL(on_kb_mask_set, c->u.mask.key, c->u.mask.state, u);
        break;
    case FERRUM_CMD_INIT: CALL(on_init, u); break;

    /* Controller */
    case FERRUM_CMD_CONTROLLER:
        if (c->query) {
            uint32_t buttons = 0;
            int32_t  axes[FERRUM_CAXIS__COUNT] = {0};
            CALL(on_controller_get, &buttons, axes, u);
            set_result(p, buf, ferrum_fmt_controller(buf, buttons, axes));
        } else {
            CALL(on_controller_set, c, u);
        }
        break;

    /* Callback toggles */
    case FERRUM_CMD_CB_BUTTONS:
    case FERRUM_CMD_CB_AXES:
    case FERRUM_CMD_CB_KEYS:
    case FERRUM_CMD_CB_CTRL_AXES:
    case FERRUM_CMD_CB_CTRL_BUTTONS: {
        int s = cb_slot(c->kind);
        if (c->query) { result_bool(p, p->cb[s]); break; }
        p->cb[s] = c->u.cb.enable != 0;
        switch (c->kind) {
        case FERRUM_CMD_CB_BUTTONS:    CALL(on_cb_buttons_set,      c->u.cb.enable, u); break;
        case FERRUM_CMD_CB_AXES:       CALL(on_cb_axes_set,         c->u.cb.enable, u); break;
        case FERRUM_CMD_CB_KEYS:       CALL(on_cb_keys_set,         c->u.cb.enable, u); break;
        case FERRUM_CMD_CB_CTRL_AXES:  CALL(on_cb_ctrl_axes_set,    c->u.cb.enable, u); break;
        default:                       CALL(on_cb_ctrl_buttons_set, c->u.cb.enable, u); break;
        }
        break;
    }

    /* Extensions */
    case FERRUM_CMD_BAUD:  CALL(on_baud,  c->u.baud.baud,   u); break;
    case FERRUM_CMD_HUMAN: CALL(on_human, c->u.human.level, u); break;

    /* ferrum.* */
    case FERRUM_CMD_FERRUM_VERSION:
        set_result(p, buf, ferrum_fmt_ferrum_version(buf));
        break;
    case FERRUM_CMD_OUTPUT:
        if (c->query) { result_bool(p, p->output); break; }
        if (!c->u.cb.enable) {
            p->output = false;
            CALL(on_output_set, 0, u);
        } else {
            p->output = CB(on_output_set) && CB(on_output_set)(1, u) != 0;
        }
        break;
    case FERRUM_CMD_TWEAK:
        if (c->query) {
            ferrum_tweak_t w = c->u.tweak.which;
            uint32_t v = CB(on_tweak_get) ? CB(on_tweak_get)(w, u)
                       : (w == FERRUM_TWEAK_MOVE_MULTIPLIER ? FERRUM_DEC_ONE : 0u);
            if (w == FERRUM_TWEAK_MOVE_MULTIPLIER)
                set_result(p, buf, ferrum_fmt_decimal(buf, v));
            else
                result_bool(p, v != 0);
        } else if (!settings_locked(p)) {
            CALL(on_tweak_set, c->u.tweak.which, c->u.tweak.value, u);
        }
        break;
    case FERRUM_CMD_SETTINGS_LOCKED:
        result_bool(p, settings_locked(p));
        break;
    case FERRUM_CMD_SERIAL:
        switch (c->u.serial.op) {
        case FERRUM_SERIAL_QUERY: {
            char s[FERRUM_SERIAL_MAX + 1];
            int n = CB(on_serial_get) ? CB(on_serial_get)(c->u.serial.dev, s, sizeof s, u) : -1;
            if (n >= 0) {   /* -1: no device of that type, no response */
                if ((size_t)n > FERRUM_SERIAL_MAX) n = FERRUM_SERIAL_MAX;
                set_result(p, buf, ferrum_fmt_serial(buf, s, (size_t)n));
            }
            break;
        }
        case FERRUM_SERIAL_SET:
            if (!settings_locked(p))
                CALL(on_serial_set, c->u.serial.dev, c->u.serial.str, c->u.serial.len, u);
            break;
        default:
            if (!settings_locked(p)) CALL(on_serial_reset, c->u.serial.dev, u);
            break;
        }
        break;

    /* mouse_proxy.* */
    case FERRUM_CMD_PROXY_START:  CALL(on_proxy_start, c->u.proxy_start.window, u); break;
    case FERRUM_CMD_PROXY_FETCH:  do_fetch(p); break;
    case FERRUM_CMD_PROXY_MODIFY: do_modify(p, c); break;
    case FERRUM_CMD_PROXY_STOP:   CALL(on_proxy_stop, u); break;

    default: break;
    }
}

#undef CALL
#undef CB

/* Run one complete line. */
static void run_line(ferrum_session_t *p, const char *line, uint16_t len) {
    /* JUNK (invalid) and blank lines: discard, send nothing back. */
    if (ferrum_parse_begin(&p->ps, line, len) != FERRUM_PARSE_OK) return;

    p->in_line    = true;
    p->has_result = false;
    p->result_len = 0;
    ferrum_cmd_t cmd;
    ferrum_parse_status_t st;
    while (ferrum_parse_next(&p->ps, &cmd, &st))
        if (st == FERRUM_PARSE_OK) dispatch(p, &cmd);
        /* UNKNOWN / BAD_ARGS: echoed below, no effect. */
    p->in_line = false;

    /* Echo state after the line decides its framing: km.echo takes effect
     * immediately, so "km.echo(0)" is not echoed and "km.echo(1)" is. */
    if (p->echo) {
        out(p, line, len);
        out(p, "\r\n", 2);
    }
    if (p->has_result) out(p, p->result, p->result_len);
    if (p->echo) out(p, FERRUM_PROMPT, FERRUM_PROMPT_LEN);

    if (p->async_len) {
        out(p, p->async, p->async_len);
        p->async_len = 0;
    }
}

void ferrum_parser_feed_byte(ferrum_session_t *p, uint8_t b) {
    if (!p) return;
    const char *line;
    uint16_t len;
    if (ferrum_line_feed(&p->lb, b, now_ms(), &line, &len))
        run_line(p, line, len);
}

void ferrum_parser_tick(ferrum_session_t *p) {
    if (!p) return;
    ferrum_line_tick(&p->lb, now_ms());
}

/* ── Callback lines ────────────────────────────────────────────────────── */

/* "Keys(k1, k2, ...)\r\n>>> ": ascending, zeros skipped, duplicates collapsed.
 * Writes at most 6 + 256 * 5 + 6 bytes. */
static size_t fmt_keys(char *buf, const uint8_t *keys, size_t n) {
    uint8_t seen[32] = {0};
    for (size_t i = 0; i < n; i++)
        if (keys[i]) seen[keys[i] >> 3] |= (uint8_t)(1u << (keys[i] & 7));
    size_t o = 0;
    memcpy(buf, "Keys(", 5); o = 5;
    bool first = true;
    for (int k = 1; k < 256; k++) {
        if (!(seen[k >> 3] & (1u << (k & 7)))) continue;
        if (!first) { buf[o++] = ','; buf[o++] = ' '; }
        o += ferrum_format_int(k, buf + o);
        first = false;
    }
    memcpy(buf + o, ")\r\n" FERRUM_PROMPT, 3 + FERRUM_PROMPT_LEN);
    return o + 3 + FERRUM_PROMPT_LEN;
}
#define KEYS_FMT_MAX (16 + 256 * 5)

void ferrum_parser_send_buttons(ferrum_session_t *p, uint8_t bitmap) {
    char buf[FERRUM_FMT_MAX];
    if (p && p->cb[CB_BUTTONS]) send_async(p, buf, ferrum_fmt_buttons_cb(buf, bitmap));
}

void ferrum_parser_send_axes(ferrum_session_t *p, int32_t dx, int32_t dy, int32_t scroll) {
    char buf[FERRUM_FMT_MAX];
    if (p && p->cb[CB_AXES]) send_async(p, buf, ferrum_fmt_axes_cb(buf, dx, dy, scroll));
}

void ferrum_parser_send_keys(ferrum_session_t *p, const uint8_t *keys, size_t n) {
    char buf[KEYS_FMT_MAX];
    if (p && p->cb[CB_KEYS]) send_async(p, buf, fmt_keys(buf, keys, n));
}

void ferrum_parser_send_ctrl_axes(ferrum_session_t *p, const int32_t axes[FERRUM_CAXIS__COUNT]) {
    char buf[FERRUM_FMT_MAX];
    if (p && p->cb[CB_CTRL_AXES]) send_async(p, buf, ferrum_fmt_ctrl_axes_cb(buf, axes));
}

void ferrum_parser_send_ctrl_buttons(ferrum_session_t *p, uint32_t buttons) {
    char buf[FERRUM_FMT_MAX];
    if (p && p->cb[CB_CTRL_BUTTONS]) send_async(p, buf, ferrum_fmt_ctrl_buttons_cb(buf, buttons));
}

void ferrum_parser_send_raw(ferrum_session_t *p, const void *buf, size_t n) {
    if (p) send_async(p, buf, n);
}

/* ── Stateless formatters ──────────────────────────────────────────────── */

void ferrum_emit_buttons_cb(ferrum_write_fn w, void *u, uint8_t bitmap) {
    char buf[FERRUM_FMT_MAX];
    if (w) w((const uint8_t *)buf, ferrum_fmt_buttons_cb(buf, bitmap), u);
}

void ferrum_emit_axes_cb(ferrum_write_fn w, void *u,
                         int32_t dx, int32_t dy, int32_t scroll) {
    char buf[FERRUM_FMT_MAX];
    if (w) w((const uint8_t *)buf, ferrum_fmt_axes_cb(buf, dx, dy, scroll), u);
}

void ferrum_emit_keys_cb(ferrum_write_fn w, void *u, const uint8_t *keys, size_t n) {
    char buf[KEYS_FMT_MAX];
    if (w) w((const uint8_t *)buf, fmt_keys(buf, keys, n), u);
}
