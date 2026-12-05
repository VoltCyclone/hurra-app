/*
 * ferrum_parser.c — host-side Ferrum ASCII front end.
 *
 * Line framing (incl. the 25 ms idle-gap reset that discards partial lines
 * after a baud mismatch), syntax and argument validation come from the shared
 * ferrum-parser library (third_party/ferrum-parser), the same code the Hurra
 * firmware uses. This file adds the host pieces: the callback table, the
 * Software-API echo / ">>> " prompt framing, and prompt-suffixed callback text.
 */

#include "ferrum_parser.h"
#include "ferrum_parse.h"

#include <stdbool.h>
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

/* ── Reply / callback text ───────────────────────────────────────────────
 * ferrum_format_int() is provided by ferrum-parser with the same signature
 * declared in ferrum_parser.h. */

static const uint8_t k_prompt[4] = { '>', '>', '>', ' ' };

/* Callback lines carry the ">>> " prompt (spec §6). */
static void emit_with_prompt(ferrum_write_fn w, void *u, char *buf, size_t n) {
    memcpy(buf + n, k_prompt, sizeof(k_prompt));
    w((const uint8_t *)buf, n + sizeof(k_prompt), u);
}

void ferrum_emit_version_text(ferrum_write_fn w, void *u) {
    char buf[FERRUM_FMT_MAX];
    if (w) w((const uint8_t *)buf, ferrum_fmt_version(buf), u);
}

void ferrum_emit_bool(ferrum_write_fn w, void *u, int v) {
    char buf[FERRUM_FMT_MAX];
    if (w) w((const uint8_t *)buf, ferrum_fmt_bool(buf, v != 0), u);
}

void ferrum_emit_pair(ferrum_write_fn w, void *u, int32_t x, int32_t y) {
    char buf[FERRUM_FMT_MAX];
    if (w) w((const uint8_t *)buf, ferrum_fmt_pair(buf, x, y), u);
}

void ferrum_emit_buttons_cb(ferrum_write_fn w, void *u, uint8_t bitmap) {
    /* §6: "km." + raw bitmap byte + "\r\n" + ">>> " prompt. */
    char buf[FERRUM_FMT_MAX + sizeof(k_prompt)];
    if (w) emit_with_prompt(w, u, buf, ferrum_fmt_buttons_cb(buf, bitmap));
}

void ferrum_emit_axes_cb(ferrum_write_fn w, void *u,
                         int32_t dx, int32_t dy, int32_t scroll) {
    char buf[FERRUM_FMT_MAX + sizeof(k_prompt)];
    if (w) emit_with_prompt(w, u, buf, ferrum_fmt_axes_cb(buf, dx, dy, scroll));
}

void ferrum_emit_keys_cb(ferrum_write_fn w, void *u, const uint8_t keys[6]) {
    char buf[FERRUM_FMT_MAX + sizeof(k_prompt)];
    if (w) emit_with_prompt(w, u, buf, ferrum_fmt_keys_cb(buf, keys));
}

/* ── Parser object ─────────────────────────────────────────────────────── */

struct ferrum_parser {
    ferrum_callbacks_t cbs;
    void              *user;
    ferrum_line_t      lb;

    /* Optional reply channel for Software-API framing (echo + ">>> " prompt).
     * NULL → no framing (Legacy API / tests). See ferrum_parser_set_writer. */
    ferrum_write_fn write;
    void           *write_user;
};

ferrum_parser_t *ferrum_parser_create(const ferrum_callbacks_t *cbs, void *user) {
    ferrum_parser_t *p = (ferrum_parser_t *)calloc(1, sizeof(*p));
    if (!p) return NULL;
    if (cbs) p->cbs = *cbs;
    p->user = user;
    ferrum_line_reset(&p->lb);
    return p;
}

void ferrum_parser_destroy(ferrum_parser_t *p) {
    free(p);
}

void ferrum_parser_set_writer(ferrum_parser_t *p, ferrum_write_fn w, void *user) {
    if (!p) return;
    p->write      = w;
    p->write_user = user;
}

/* Lock names passed to on_lock_set/get, indexed by ferrum_lock_t. */
static const char *const k_lock_names[FERRUM_LOCK__COUNT] = {
    "ml", "mr", "mm", "ms1", "ms2", "mx", "my",
};

#define CALL(fn, ...) do { if (p->cbs.fn) p->cbs.fn(__VA_ARGS__); } while (0)

static void dispatch(ferrum_parser_t *p, const ferrum_cmd_t *c) {
    void *u = p->user;
    switch (c->kind) {
    case FERRUM_CMD_VERSION: CALL(on_version, u); break;
    case FERRUM_CMD_MOVE:    CALL(on_move, c->u.move.x, c->u.move.y, u); break;
    case FERRUM_CMD_BUTTON:
        if (c->query) CALL(on_button_get, c->u.button.mask, u);
        else          CALL(on_button_set, c->u.button.mask, c->u.button.state, u);
        break;
    case FERRUM_CMD_CLICK:   CALL(on_click, c->u.click.button, u); break;
    case FERRUM_CMD_WHEEL:   CALL(on_wheel, c->u.wheel.amount, u); break;
    case FERRUM_CMD_LOCK: {
        const char *name = k_lock_names[c->u.lock.which];
        if (c->query) CALL(on_lock_get, name, u);
        else          CALL(on_lock_set, name, c->u.lock.state, u);
        break;
    }
    case FERRUM_CMD_CATCH_XY: CALL(on_catch_xy, c->u.catch_xy.dur_ms, u); break;
    case FERRUM_CMD_KB_DOWN:  CALL(on_kb_down, c->u.key.key, u); break;
    case FERRUM_CMD_KB_UP:    CALL(on_kb_up, c->u.key.key, u); break;
    case FERRUM_CMD_KB_PRESS: CALL(on_kb_press, c->u.key.key, u); break;
    case FERRUM_CMD_KB_MULTIDOWN:
    case FERRUM_CMD_KB_MULTIUP:
    case FERRUM_CMD_KB_MULTIPRESS: {
        int op = c->kind == FERRUM_CMD_KB_MULTIDOWN ? 0 :
                 c->kind == FERRUM_CMD_KB_MULTIUP   ? 1 : 2;
        CALL(on_kb_multi, op, c->u.multi.keys, c->u.multi.count, u);
        break;
    }
    case FERRUM_CMD_KB_ISDOWN: CALL(on_kb_isdown, c->u.key.key, u); break;
    case FERRUM_CMD_KB_MASK:
        if (c->query) CALL(on_kb_mask_get, c->u.mask.key, u);
        else          CALL(on_kb_mask_set, c->u.mask.key, c->u.mask.mode, u);
        break;
    case FERRUM_CMD_INIT:  CALL(on_init, u); break;
    case FERRUM_CMD_CB_BUTTONS:
        if (c->query) CALL(on_cb_buttons_get, u);
        else          CALL(on_cb_buttons_set, c->u.cb.enable, u);
        break;
    case FERRUM_CMD_CB_AXES:
        if (c->query) CALL(on_cb_axes_get, u);
        else          CALL(on_cb_axes_set, c->u.cb.enable, u);
        break;
    case FERRUM_CMD_CB_KEYS:
        if (c->query) CALL(on_cb_keys_get, u);
        else          CALL(on_cb_keys_set, c->u.cb.enable, u);
        break;
    case FERRUM_CMD_BAUD:  CALL(on_baud, c->u.baud.baud, u); break;
    case FERRUM_CMD_HUMAN: CALL(on_human, c->u.human.level, u); break;
    default: break;   /* unknown → silent drop, matching the firmware */
    }
}

#undef CALL

void ferrum_parser_feed_byte(ferrum_parser_t *p, uint8_t b) {
    if (!p) return;
    const char *line;
    uint8_t len;
    if (!ferrum_line_feed(&p->lb, b, now_ms(), &line, &len)) return;

    /* §2 output order for every accepted line:
     *   1. verbatim echo of the line, terminator normalized to "\r\n"
     *   2. the return value (written by the dispatched callback, if any)
     *   3. the ">>> " prompt
     * Steps 1 & 3 only when a Software-API writer is installed; the value
     * lands between them because callbacks write synchronously to the same
     * channel during dispatch. */
    if (p->write) {
        p->write((const uint8_t *)line, len, p->write_user);
        p->write((const uint8_t *)"\r\n", 2, p->write_user);
    }
    ferrum_cmd_t cmd;
    if (ferrum_parse_line(line, len, &cmd) == FERRUM_PARSE_OK)
        dispatch(p, &cmd);
    if (p->write)
        p->write(k_prompt, sizeof(k_prompt), p->write_user);
}

void ferrum_parser_tick(ferrum_parser_t *p) {
    if (!p) return;
    ferrum_line_tick(&p->lb, now_ms());
}
