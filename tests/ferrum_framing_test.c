/* ferrum_framing_test — exact output bytes of the Ferrum Software API session
 * (src/ferrum_parser.c), checked against https://docs.xferrum.dev/print.html:
 * "Command Echoing", "Command Syntax", "Multiple Commands per Line",
 * "Button State Change Callback", "Axis State Change Callback",
 * "Key State Change Callback", and each command's reply format.
 */
#include "ferrum_parser.h"

#include <stdio.h>
#include <string.h>

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_fail = 1; } } while (0)

/* ── Output capture ───────────────────────────────────────────────────── */

static char   g_out[16384];
static size_t g_out_len = 0;

static void cap_write(const uint8_t *buf, size_t n, void *user) {
    (void)user;
    if (g_out_len + n > sizeof g_out) n = sizeof g_out - g_out_len;
    memcpy(g_out + g_out_len, buf, n);
    g_out_len += n;
}
static void cap_reset(void) { g_out_len = 0; }

/* Exact comparison with a byte-length (expected strings may contain NUL). */
static int out_is(const char *exp, size_t n) {
    if (g_out_len != n || memcmp(g_out, exp, n) != 0) {
        printf("  got (%u): \"", (unsigned)g_out_len);
        for (size_t i = 0; i < g_out_len; i++) {
            unsigned char ch = (unsigned char)g_out[i];
            if (ch == '\r') printf("\\r"); else if (ch == '\n') printf("\\n");
            else if (ch < 32) printf("\\x%02x", ch); else putchar(ch);
        }
        printf("\"\n");
        return 0;
    }
    return 1;
}
#define OUT_IS(lit) out_is((lit), sizeof(lit) - 1)

/* ── Recording callbacks ──────────────────────────────────────────────── */

static struct {
    int calls;            /* any callback */
    int version;
    int move_n; int32_t mx, my;
    int bset_n; uint8_t bmask, bstate;
    int bget_n; uint8_t bget_mask;
    int click_n; uint8_t click;
    int wheel_n; int32_t wheel;
    int lset_n; ferrum_lock_t lwhich; ferrum_dir_t ldir; uint8_t lstate;
    int lget_n; ferrum_lock_t lgwhich; ferrum_dir_t lgdir;
    int sset_n; ferrum_axis_t saxis; ferrum_dir_t sdir; uint32_t sval;
    int sget_n;
    int catch_n; uint32_t catch_dur; bool catch_sw;
    int kdown_n, kup_n, kpress_n; uint8_t key;
    int multi_n; int multi_op; size_t multi_cnt; uint8_t multi_keys[FERRUM_MAX_MULTI];
    int isdown_n; uint8_t isdown_key;
    int mset_n; uint8_t mkey, mstate;
    int mget_n;
    int init_n;
    int cget_n, cset_n; ferrum_cmd_t cset;
    int cb_buttons_n, cb_axes_n, cb_keys_n, cb_cax_n, cb_cbt_n; uint8_t cb_last;
    int baud_n; uint32_t baud;
    int human_n; uint32_t human;
    int has_n; ferrum_dev_t has_dev;
    int vidpid_n; bool vidpid_pid;
    int out_n; uint8_t out_en;
    int tset_n; ferrum_tweak_t twhich; uint32_t tval;
    int tget_n;
    int ser_get_n, ser_set_n, ser_reset_n; ferrum_dev_t ser_dev; char ser[200]; size_t ser_len;
    int pstart_n; uint8_t pwindow;
    int pfetch_n;
    int pmod_n; size_t pmod_cnt; ferrum_frame_t pmod[4];
    int pstop_n;
} R;

/* Tunables for the query callbacks. */
static int      g_button_down_mask = FERRUM_BTN_LEFT;   /* left pressed, others not */
static int      g_locked = 0;
static int      g_output_ok = 0;
static ferrum_session_t *g_sess = NULL;   /* for re-entrant async sends */
static int      g_async_from_query = 0;

static void c_version(void *u) { (void)u; R.calls++; R.version++; }
static void c_move(int32_t x, int32_t y, void *u) { (void)u; R.calls++; R.move_n++; R.mx = x; R.my = y; }
static void c_bset(uint8_t m, uint8_t s, void *u) { (void)u; R.calls++; R.bset_n++; R.bmask = m; R.bstate = s; }
static int  c_bget(uint8_t m, void *u) {
    (void)u; R.calls++; R.bget_n++; R.bget_mask = m;
    if (g_async_from_query) ferrum_parser_send_axes(g_sess, 7, 0, 0);
    return (m & g_button_down_mask) != 0;
}
static void c_click(uint8_t b, void *u) { (void)u; R.calls++; R.click_n++; R.click = b; }
static void c_wheel(int32_t n, void *u) { (void)u; R.calls++; R.wheel_n++; R.wheel = n; }
static void c_lset(ferrum_lock_t w, ferrum_dir_t d, uint8_t s, void *u) {
    (void)u; R.calls++; R.lset_n++; R.lwhich = w; R.ldir = d; R.lstate = s;
}
static int c_lget(ferrum_lock_t w, ferrum_dir_t d, void *u) {
    (void)u; R.calls++; R.lget_n++; R.lgwhich = w; R.lgdir = d; return d == FERRUM_DIR_NEG;
}
static void c_sset(ferrum_axis_t a, ferrum_dir_t d, uint32_t v, void *u) {
    (void)u; R.calls++; R.sset_n++; R.saxis = a; R.sdir = d; R.sval = v;
}
static void c_sget(ferrum_axis_t a, uint32_t *pos, uint32_t *neg, void *u) {
    (void)u; (void)a; R.calls++; R.sget_n++; *pos = FERRUM_DEC_ONE; *neg = 250000u;
}
static void c_catch(uint32_t dur, bool sw, int32_t *x, int32_t *y, void *u) {
    (void)u; R.calls++; R.catch_n++; R.catch_dur = dur; R.catch_sw = sw; *x = -3; *y = 10;
}
static void c_kdown (uint8_t k, void *u) { (void)u; R.calls++; R.kdown_n++;  R.key = k; }
static void c_kup   (uint8_t k, void *u) { (void)u; R.calls++; R.kup_n++;    R.key = k; }
static void c_kpress(uint8_t k, void *u) { (void)u; R.calls++; R.kpress_n++; R.key = k; }
static void c_multi(int op, const uint8_t *k, size_t n, void *u) {
    (void)u; R.calls++; R.multi_n++; R.multi_op = op; R.multi_cnt = n;
    memcpy(R.multi_keys, k, n);
}
static int  c_isdown(uint8_t k, void *u) { (void)u; R.calls++; R.isdown_n++; R.isdown_key = k; return k == 4; }
static void c_mset(uint8_t k, uint8_t s, void *u) { (void)u; R.calls++; R.mset_n++; R.mkey = k; R.mstate = s; }
static int  c_mget(uint8_t k, void *u) { (void)u; R.calls++; R.mget_n++; R.mkey = k; return k == 44; }
static void c_init(void *u) { (void)u; R.calls++; R.init_n++; }
static void c_cget(uint32_t *b, int32_t ax[FERRUM_CAXIS__COUNT], void *u) {
    (void)u; R.calls++; R.cget_n++;
    *b = 1088;
    for (int i = 0; i < FERRUM_CAXIS__COUNT; i++) ax[i] = i * 100;
}
static void c_cset(const ferrum_cmd_t *c, void *u) { (void)u; R.calls++; R.cset_n++; R.cset = *c; }
static void c_cb_buttons(uint8_t e, void *u) { (void)u; R.calls++; R.cb_buttons_n++; R.cb_last = e; }
static void c_cb_axes   (uint8_t e, void *u) { (void)u; R.calls++; R.cb_axes_n++;    R.cb_last = e; }
static void c_cb_keys   (uint8_t e, void *u) { (void)u; R.calls++; R.cb_keys_n++;    R.cb_last = e; }
static void c_cb_cax    (uint8_t e, void *u) { (void)u; R.calls++; R.cb_cax_n++;     R.cb_last = e; }
static void c_cb_cbt    (uint8_t e, void *u) { (void)u; R.calls++; R.cb_cbt_n++;     R.cb_last = e; }
static void c_baud (uint32_t b, void *u) { (void)u; R.calls++; R.baud_n++;  R.baud = b; }
static void c_human(uint32_t l, void *u) { (void)u; R.calls++; R.human_n++; R.human = l; }
static int  c_has(ferrum_dev_t d, void *u) { (void)u; R.calls++; R.has_n++; R.has_dev = d; return d != FERRUM_DEV_CONTROLLER; }
static int  c_vidpid(bool pid, uint16_t *id, void *u) {
    (void)u; R.calls++; R.vidpid_n++; R.vidpid_pid = pid; *id = pid ? 0x1234 : 0xabcd; return 0;
}
static int  c_out(uint8_t e, void *u) { (void)u; R.calls++; R.out_n++; R.out_en = e; return e && g_output_ok; }
static void c_tset(ferrum_tweak_t w, uint32_t v, void *u) { (void)u; R.calls++; R.tset_n++; R.twhich = w; R.tval = v; }
static uint32_t c_tget(ferrum_tweak_t w, void *u) {
    (void)u; R.calls++; R.tget_n++;
    return w == FERRUM_TWEAK_MOVE_MULTIPLIER ? 500000u : 1u;
}
static int  c_locked(void *u) { (void)u; return g_locked; }
static int  c_ser_get(ferrum_dev_t d, char *buf, size_t cap, void *u) {
    (void)u; R.calls++; R.ser_get_n++; R.ser_dev = d;
    if (d != FERRUM_DEV_MOUSE) return -1;
    (void)cap; memcpy(buf, "3A1F09C2", 8); return 8;
}
static void c_ser_set(ferrum_dev_t d, const char *s, size_t n, void *u) {
    (void)u; R.calls++; R.ser_set_n++; R.ser_dev = d;
    if (n >= sizeof R.ser) n = sizeof R.ser - 1;
    memcpy(R.ser, s, n); R.ser[n] = 0; R.ser_len = n;
}
static void c_ser_reset(ferrum_dev_t d, void *u) { (void)u; R.calls++; R.ser_reset_n++; R.ser_dev = d; }
static void c_pstart(uint8_t w, void *u) { (void)u; R.calls++; R.pstart_n++; R.pwindow = w; }
static size_t c_pfetch(ferrum_frame_t *f, size_t max, void *u) {
    (void)u; (void)max; R.calls++; R.pfetch_n++;
    f[0].x = 1; f[0].y = 2; f[0].scroll = 0; f[0].buttons = 0;
    f[1].x = -5; f[1].y = 0; f[1].scroll = -1; f[1].buttons = 1;
    return 2;
}
static void c_pmod(const ferrum_frame_t *f, size_t n, void *u) {
    (void)u; R.calls++; R.pmod_n++; R.pmod_cnt = n;
    memcpy(R.pmod, f, (n < 4 ? n : 4) * sizeof *f);
}
static void c_pstop(void *u) { (void)u; R.calls++; R.pstop_n++; }

static ferrum_callbacks_t full_cbs(void) {
    ferrum_callbacks_t c;
    memset(&c, 0, sizeof c);
    c.on_version = c_version;         c.on_has_device = c_has;       c.on_device_id = c_vidpid;
    c.on_move = c_move;               c.on_button_set = c_bset;      c.on_button_get = c_bget;
    c.on_click = c_click;             c.on_wheel = c_wheel;
    c.on_lock_set = c_lset;           c.on_lock_get = c_lget;
    c.on_scale_set = c_sset;          c.on_scale_get = c_sget;       c.on_catch_xy = c_catch;
    c.on_kb_down = c_kdown;           c.on_kb_up = c_kup;            c.on_kb_press = c_kpress;
    c.on_kb_multi = c_multi;          c.on_kb_isdown = c_isdown;
    c.on_kb_mask_set = c_mset;        c.on_kb_mask_get = c_mget;     c.on_init = c_init;
    c.on_controller_get = c_cget;     c.on_controller_set = c_cset;
    c.on_cb_buttons_set = c_cb_buttons; c.on_cb_axes_set = c_cb_axes; c.on_cb_keys_set = c_cb_keys;
    c.on_cb_ctrl_axes_set = c_cb_cax; c.on_cb_ctrl_buttons_set = c_cb_cbt;
    c.on_baud = c_baud;               c.on_human = c_human;
    c.on_output_set = c_out;          c.on_tweak_set = c_tset;       c.on_tweak_get = c_tget;
    c.on_settings_locked = c_locked;
    c.on_serial_get = c_ser_get;      c.on_serial_set = c_ser_set;   c.on_serial_reset = c_ser_reset;
    c.on_proxy_start = c_pstart;      c.on_proxy_fetch = c_pfetch;
    c.on_proxy_modify = c_pmod;       c.on_proxy_stop = c_pstop;
    return c;
}

static ferrum_session_t *mk(const ferrum_callbacks_t *cbs) {
    memset(&R, 0, sizeof R);
    g_locked = 0; g_output_ok = 0; g_async_from_query = 0;
    ferrum_session_t *p = ferrum_parser_create(cbs, NULL);
    ferrum_parser_set_writer(p, cap_write, NULL);
    g_sess = p;
    cap_reset();
    return p;
}

static void feed(ferrum_session_t *p, const char *s) {
    cap_reset();
    for (; *s; s++) ferrum_parser_feed_byte(p, (uint8_t)*s);
}

/* ── Echo on (default) ────────────────────────────────────────────────── */

static void test_echo_on_default(void) {
    ferrum_callbacks_t c = full_cbs();
    ferrum_session_t *p = mk(&c);
    CHECK(ferrum_parser_echo(p));

    feed(p, "km.version()\r");
    CHECK(OUT_IS("km.version()\r\nkmbox: Ferrum\r\n>>> "));
    CHECK(R.version == 1);

    /* Action: echo + prompt, nothing between. \r\n counts as one terminator. */
    feed(p, "km.move(10, 10)\r\n");
    CHECK(OUT_IS("km.move(10, 10)\r\n>>> "));
    CHECK(R.move_n == 1 && R.mx == 10 && R.my == 10);

    /* Query: result between echo and prompt. */
    feed(p, "km.left()\n");
    CHECK(OUT_IS("km.left()\r\n1\r\n>>> "));
    CHECK(R.bget_mask == FERRUM_BTN_LEFT);

    /* The echo is the line as received (alias and spacing kept). */
    feed(p, "m(5,   10)\n");
    CHECK(OUT_IS("m(5,   10)\r\n>>> "));
    CHECK(R.mx == 5 && R.my == 10);

    /* Blank lines and runs of terminators: nothing. */
    feed(p, "\n\r\n\r\r   \n");
    CHECK(OUT_IS(""));
    ferrum_parser_destroy(p);
}

/* ── JUNK, UNKNOWN, BAD_ARGS ──────────────────────────────────────────── */

static void test_invalid_lines(void) {
    ferrum_callbacks_t c = full_cbs();
    ferrum_session_t *p = mk(&c);

    /* JUNK: no output at all, no effect. */
    feed(p, "km.move(1, 2\n");             CHECK(OUT_IS(""));
    feed(p, "km.move(1, 2) trailing\n");   CHECK(OUT_IS(""));
    feed(p, "km.move(1, 2)  # comment\n"); CHECK(OUT_IS(""));
    feed(p, "km.left(1); km.move(1\n");    CHECK(OUT_IS(""));
    CHECK(R.calls == 0);

    /* UNKNOWN: echoed + prompt, no effect. */
    feed(p, "km.frobnicate(1)\n");
    CHECK(OUT_IS("km.frobnicate(1)\r\n>>> "));
    CHECK(R.calls == 0);

    /* BAD_ARGS: echoed + prompt, no effect. */
    feed(p, "km.move(1)\n");
    CHECK(OUT_IS("km.move(1)\r\n>>> "));
    feed(p, "km.left(7)\n");
    CHECK(OUT_IS("km.left(7)\r\n>>> "));
    feed(p, "device.VID(1)\n");
    CHECK(OUT_IS("device.VID(1)\r\n>>> "));
    CHECK(R.calls == 0);

    /* With echo off, UNKNOWN / BAD_ARGS lines produce nothing. */
    feed(p, "km.echo(0)\n");
    feed(p, "km.frobnicate(1)\n");  CHECK(OUT_IS(""));
    feed(p, "km.move(1)\n");        CHECK(OUT_IS(""));
    CHECK(R.move_n == 0);
    ferrum_parser_destroy(p);
}

/* ── km.echo ──────────────────────────────────────────────────────────── */

static void test_echo_off(void) {
    ferrum_callbacks_t c = full_cbs();
    ferrum_session_t *p = mk(&c);

    feed(p, "km.echo()\n");
    CHECK(OUT_IS("km.echo()\r\n1\r\n>>> "));

    /* km.echo(0) takes effect at once: its own line is not echoed. */
    feed(p, "km.echo(0)\n");
    CHECK(OUT_IS(""));
    CHECK(!ferrum_parser_echo(p));

    feed(p, "km.move(1, 2)\n");     CHECK(OUT_IS(""));  CHECK(R.move_n == 1);
    feed(p, "km.left()\n");         CHECK(OUT_IS("1\r\n"));
    feed(p, "km.right()\n");        CHECK(OUT_IS("0\r\n"));
    feed(p, "km.version()\n");      CHECK(OUT_IS("kmbox: Ferrum\r\n"));
    feed(p, "km.echo()\n");         CHECK(OUT_IS("0\r\n"));
    feed(p, "km.catch_xy()\n");     CHECK(OUT_IS("(-3, 10)\r\n"));

    /* km.echo(1) takes effect at once too: its line is echoed. */
    feed(p, "km.echo(1)\n");
    CHECK(OUT_IS("km.echo(1)\r\n>>> "));
    CHECK(ferrum_parser_echo(p));

    /* Closing the port re-enables echo. */
    feed(p, "km.echo(0)\n");
    ferrum_parser_port_closed(p);
    CHECK(ferrum_parser_echo(p));
    ferrum_parser_destroy(p);
}

/* ── ';' lines ────────────────────────────────────────────────────────── */

static void test_multi_command(void) {
    ferrum_callbacks_t c = full_cbs();
    ferrum_session_t *p = mk(&c);

    /* Echoed once; only the last result is sent. */
    feed(p, "km.left(); km.right()\n");
    CHECK(OUT_IS("km.left(); km.right()\r\n0\r\n>>> "));
    CHECK(R.bget_n == 2);

    /* Last command without a result: the last result produced still wins. */
    feed(p, "km.right(); km.left(); km.move(3, 4)\n");
    CHECK(OUT_IS("km.right(); km.left(); km.move(3, 4)\r\n1\r\n>>> "));
    CHECK(R.mx == 3 && R.my == 4);

    /* No results at all: echo + prompt. All commands run in order. */
    feed(p, "km.move(1, 1); km.left(1); km.wheel(-1)\n");
    CHECK(OUT_IS("km.move(1, 1); km.left(1); km.wheel(-1)\r\n>>> "));
    CHECK(R.move_n == 2 && R.bset_n == 1 && R.wheel == -1);

    /* UNKNOWN / BAD_ARGS parts are skipped, the rest still run. */
    R.move_n = 0;
    feed(p, "km.move(1, 1); km.nope(); km.move(2); km.move(2, 2)\n");
    CHECK(OUT_IS("km.move(1, 1); km.nope(); km.move(2); km.move(2, 2)\r\n>>> "));
    CHECK(R.move_n == 2 && R.mx == 2);

    /* A no-reply query (serial of a device that isn't there) after a
     * result leaves the earlier result as the last one. */
    feed(p, "km.left(); ferrum.serial_keyboard()\n");
    CHECK(OUT_IS("km.left(); ferrum.serial_keyboard()\r\n1\r\n>>> "));

    /* km.echo(0) on a ';' line: the line is not echoed; result still sent. */
    feed(p, "km.echo(0); km.left()\n");
    CHECK(OUT_IS("1\r\n"));
    feed(p, "km.left(); km.right(); km.left()\n");
    CHECK(OUT_IS("1\r\n"));
    ferrum_parser_destroy(p);
}

/* ── Callbacks ────────────────────────────────────────────────────────── */

static void test_callbacks(void) {
    ferrum_callbacks_t c = full_cbs();
    ferrum_session_t *p = mk(&c);

    /* Disabled: nothing is sent. */
    cap_reset();
    ferrum_parser_send_buttons(p, 1);
    ferrum_parser_send_axes(p, 1, 2, 0);
    { uint8_t k[1] = {4}; ferrum_parser_send_keys(p, k, 1); }
    CHECK(OUT_IS(""));

    feed(p, "km.buttons(1)\n");
    CHECK(OUT_IS("km.buttons(1)\r\n>>> "));
    CHECK(R.cb_buttons_n == 1 && R.cb_last == 1);
    CHECK(ferrum_parser_cb_enabled(p, FERRUM_CMD_CB_BUTTONS));
    feed(p, "km.buttons()\n");
    CHECK(OUT_IS("km.buttons()\r\n1\r\n>>> "));

    cap_reset(); ferrum_parser_send_buttons(p, 9);
    CHECK(OUT_IS("km.\x09\r\n>>> "));
    cap_reset(); ferrum_parser_send_buttons(p, 0);   /* NUL byte, not a string end */
    CHECK(OUT_IS("km.\0\r\n>>> "));

    feed(p, "km.axes(1)\n");
    cap_reset(); ferrum_parser_send_axes(p, -8, 0, 0);
    CHECK(OUT_IS("Axes(-8, 0, 0)\r\n>>> "));
    feed(p, "km.axis()\n");                          /* alias of km.axes */
    CHECK(OUT_IS("km.axis()\r\n1\r\n>>> "));

    feed(p, "km.keys(1)\n");
    {
        uint8_t k[6] = {14, 0, 6, 0, 0, 0};
        cap_reset(); ferrum_parser_send_keys(p, k, 6);
        CHECK(OUT_IS("Keys(6, 14)\r\n>>> "));
        cap_reset(); ferrum_parser_send_keys(p, k, 0);
        CHECK(OUT_IS("Keys()\r\n>>> "));
        /* More than 6 keys (modifiers plus 6 keys), sorted, duplicates once. */
        uint8_t m[9] = {225, 42, 6, 224, 4, 5, 7, 8, 6};
        cap_reset(); ferrum_parser_send_keys(p, m, 9);
        CHECK(OUT_IS("Keys(4, 5, 6, 7, 8, 42, 224, 225)\r\n>>> "));
    }

    feed(p, "km.controller_axes(1)\n");
    CHECK(R.cb_cax_n == 1);
    {
        int32_t ax[FERRUM_CAXIS__COUNT] = {0, 32768, 32767, 0, 0, 0};
        cap_reset(); ferrum_parser_send_ctrl_axes(p, ax);
        CHECK(OUT_IS("ControllerAxes(0, 32768, 32767, 0, 0, 0)\r\n>>> "));
    }
    feed(p, "km.controller_buttons(1)\n");
    CHECK(R.cb_cbt_n == 1);
    cap_reset(); ferrum_parser_send_ctrl_buttons(p, 1088);
    CHECK(OUT_IS("ControllerButtons(1088)\r\n>>> "));
    feed(p, "km.controller_buttons()\n");
    CHECK(OUT_IS("km.controller_buttons()\r\n1\r\n>>> "));

    /* Callbacks keep their prompt with echo off. */
    feed(p, "km.echo(0)\n");
    cap_reset(); ferrum_parser_send_axes(p, 4, 5, 0);
    CHECK(OUT_IS("Axes(4, 5, 0)\r\n>>> "));

    /* A callback raised while a line runs goes out after that line. */
    feed(p, "km.echo(1)\n");
    g_async_from_query = 1;
    feed(p, "km.left()\n");
    CHECK(OUT_IS("km.left()\r\n1\r\n>>> Axes(7, 0, 0)\r\n>>> "));
    g_async_from_query = 0;

    feed(p, "km.axes(0)\n");
    cap_reset(); ferrum_parser_send_axes(p, 1, 1, 0);
    CHECK(OUT_IS(""));
    CHECK(!ferrum_parser_cb_enabled(p, FERRUM_CMD_CB_AXES));

    /* Stateless formatters end in ">>> " too. */
    cap_reset(); ferrum_emit_buttons_cb(cap_write, NULL, 1);
    CHECK(OUT_IS("km.\x01\r\n>>> "));
    cap_reset(); ferrum_emit_axes_cb(cap_write, NULL, 1, -2, 1);
    CHECK(OUT_IS("Axes(1, -2, 1)\r\n>>> "));
    { uint8_t k[3] = {6, 4, 0}; cap_reset(); ferrum_emit_keys_cb(cap_write, NULL, k, 3); }
    CHECK(OUT_IS("Keys(4, 6)\r\n>>> "));
    ferrum_parser_destroy(p);
}

/* ── km.* commands ────────────────────────────────────────────────────── */

static void test_km_commands(void) {
    ferrum_callbacks_t c = full_cbs();
    ferrum_session_t *p = mk(&c);

    feed(p, "km.has_mouse()\n");      CHECK(OUT_IS("km.has_mouse()\r\n1\r\n>>> "));
    CHECK(R.has_dev == FERRUM_DEV_MOUSE);
    feed(p, "km.has_keyboard()\n");   CHECK(OUT_IS("km.has_keyboard()\r\n1\r\n>>> "));
    feed(p, "km.has_controller()\n"); CHECK(OUT_IS("km.has_controller()\r\n0\r\n>>> "));

    feed(p, "device.VID()\n");        CHECK(OUT_IS("device.VID()\r\nVID=abcd\r\n>>> "));
    feed(p, "device.PID()\n");        CHECK(OUT_IS("device.PID()\r\nPID=1234\r\n>>> "));

    feed(p, "km.click(4)\n");         CHECK(R.click_n == 1 && R.click == 4);
    feed(p, "km.side2(1)\n");         CHECK(R.bmask == FERRUM_BTN_SIDE2 && R.bstate == 1);
    feed(p, "km.wheel(300)\n");       CHECK(R.wheel_n == 1);

    /* Locks: new mw, directions. */
    feed(p, "km.lock_mw(1)\n");
    CHECK(OUT_IS("km.lock_mw(1)\r\n>>> "));
    CHECK(R.lwhich == FERRUM_LOCK_MW && R.ldir == FERRUM_DIR_BOTH && R.lstate == 1);
    feed(p, "km.lock_mx+(1)\n");
    CHECK(R.lwhich == FERRUM_LOCK_MX && R.ldir == FERRUM_DIR_POS);
    feed(p, "km.lock_my-(0)\n");
    CHECK(R.lwhich == FERRUM_LOCK_MY && R.ldir == FERRUM_DIR_NEG && R.lstate == 0);
    feed(p, "km.lock_mx-()\n");
    CHECK(OUT_IS("km.lock_mx-()\r\n1\r\n>>> "));
    CHECK(R.lgwhich == FERRUM_LOCK_MX && R.lgdir == FERRUM_DIR_NEG);
    feed(p, "km.lock_ms2()\n");
    CHECK(OUT_IS("km.lock_ms2()\r\n0\r\n>>> "));
    CHECK(R.lgwhich == FERRUM_LOCK_MS2);

    /* Scales. */
    feed(p, "km.scale_my-(0.25)\n");
    CHECK(OUT_IS("km.scale_my-(0.25)\r\n>>> "));
    CHECK(R.saxis == FERRUM_AXIS_Y && R.sdir == FERRUM_DIR_NEG && R.sval == 250000u);
    feed(p, "km.scale_my-()\n");      CHECK(OUT_IS("km.scale_my-()\r\n0.25\r\n>>> "));
    feed(p, "km.scale_my+()\n");      CHECK(OUT_IS("km.scale_my+()\r\n1.0\r\n>>> "));
    feed(p, "km.scale_my()\n");       CHECK(OUT_IS("km.scale_my()\r\n(1.0, 0.25)\r\n>>> "));
    R.sset_n = 0;
    feed(p, "km.scale_mw(17)\n");     CHECK(R.sset_n == 0);   /* out of range: ignored */

    /* catch_xy: default duration 1000, include_sw any case. */
    feed(p, "km.catch_xy()\n");
    CHECK(OUT_IS("km.catch_xy()\r\n(-3, 10)\r\n>>> "));
    CHECK(R.catch_dur == 1000 && !R.catch_sw);
    feed(p, "km.catch_xy(10, TrUe)\n");
    CHECK(R.catch_dur == 10 && R.catch_sw);
    feed(p, "km.catch_xy(5000)\n");
    CHECK(R.catch_dur == 1000 && !R.catch_sw);

    /* Keyboard. */
    feed(p, "km.down(space)\n");      CHECK(R.kdown_n == 1 && R.key == 44);
    feed(p, "km.up('A')\n");          CHECK(R.kup_n == 1 && R.key == 4);
    feed(p, "km.press(29)\n");        CHECK(R.kpress_n == 1 && R.key == 29);
    feed(p, "km.multipress(225, 11, 12)\n");
    CHECK(R.multi_op == 2 && R.multi_cnt == 3 && R.multi_keys[0] == 225 && R.multi_keys[2] == 12);
    feed(p, "km.multidown(4, 5)\n");  CHECK(R.multi_op == 0 && R.multi_cnt == 2);
    feed(p, "km.multiup(4)\n");       CHECK(R.multi_op == 1 && R.multi_cnt == 1);

    /* isdown: no key / unknown key reply 0 without asking. */
    feed(p, "km.isdown()\n");         CHECK(OUT_IS("km.isdown()\r\n0\r\n>>> "));
    feed(p, "km.isdown(notakey)\n");  CHECK(OUT_IS("km.isdown(notakey)\r\n0\r\n>>> "));
    CHECK(R.isdown_n == 0);
    feed(p, "km.isdown(4)\n");        CHECK(OUT_IS("km.isdown(4)\r\n1\r\n>>> "));
    CHECK(R.isdown_n == 1 && R.isdown_key == 4);

    feed(p, "km.mask(44, 1)\n");      CHECK(R.mset_n == 1 && R.mkey == 44 && R.mstate == 1);
    feed(p, "km.mask(space)\n");      CHECK(OUT_IS("km.mask(space)\r\n1\r\n>>> "));
    feed(p, "km.init()\n");           CHECK(R.init_n == 1);

    /* Controller. */
    feed(p, "km.controller()\n");
    CHECK(OUT_IS("km.controller()\r\n(1088, 0, 100, 200, 300, 400, 500)\r\n>>> "));
    feed(p, "km.controller(a=1, hold=100)\n");
    CHECK(R.cset_n == 1 && R.cset.kind == FERRUM_CMD_CONTROLLER && !R.cset.query);
    feed(p, "km.controller(bogus=1)\n");      /* invalid: whole command ignored */
    CHECK(R.cset_n == 1);

    /* Extensions. */
    feed(p, "km.human(2)\n");         CHECK(R.human_n == 1 && R.human == 2);
    feed(p, "km.baud(115200)\n");     CHECK(R.baud_n == 1 && R.baud == 115200);
    ferrum_parser_destroy(p);
}

/* ── ferrum.* and mouse_proxy.* ───────────────────────────────────────── */

static void test_ferrum_commands(void) {
    ferrum_callbacks_t c = full_cbs();
    ferrum_session_t *p = mk(&c);

    feed(p, "ferrum.version()\n");
    CHECK(OUT_IS("ferrum.version()\r\nv2.0.5\r\n>>> "));

    /* Output: the application decides whether it can be turned on. */
    feed(p, "ferrum.output(1)\n");    CHECK(OUT_IS("ferrum.output(1)\r\n>>> "));
    CHECK(R.out_n == 1 && R.out_en == 1);
    feed(p, "ferrum.output()\n");     CHECK(OUT_IS("ferrum.output()\r\n0\r\n>>> "));
    g_output_ok = 1;
    feed(p, "ferrum.output(1)\n");
    feed(p, "ferrum.output()\n");     CHECK(OUT_IS("ferrum.output()\r\n1\r\n>>> "));
    CHECK(ferrum_parser_output_enabled(p));
    ferrum_parser_port_closed(p);     /* closing the port turns it off */
    CHECK(!ferrum_parser_output_enabled(p) && R.out_en == 0);

    /* Tweaks. */
    feed(p, "ferrum.move_multiplier()\n");
    CHECK(OUT_IS("ferrum.move_multiplier()\r\n0.5\r\n>>> "));
    feed(p, "ferrum.mouse_rendering()\n");
    CHECK(OUT_IS("ferrum.mouse_rendering()\r\n1\r\n>>> "));
    feed(p, "ferrum.move_multiplier(0.75)\n");
    CHECK(OUT_IS("ferrum.move_multiplier(0.75)\r\n>>> "));
    CHECK(R.tset_n == 1 && R.twhich == FERRUM_TWEAK_MOVE_MULTIPLIER && R.tval == 750000u);
    feed(p, "ferrum.no_button_release(1)\n");
    CHECK(R.tset_n == 2 && R.twhich == FERRUM_TWEAK_NO_BUTTON_RELEASE && R.tval == 1);
    feed(p, "ferrum.no_baseline_frame(2)\n");     /* out of range: ignored */
    CHECK(R.tset_n == 2);

    /* Settings lock: sets dropped, reads still work. */
    feed(p, "ferrum.settings_locked()\n");
    CHECK(OUT_IS("ferrum.settings_locked()\r\n0\r\n>>> "));
    g_locked = 1;
    feed(p, "ferrum.settings_locked()\n");
    CHECK(OUT_IS("ferrum.settings_locked()\r\n1\r\n>>> "));
    feed(p, "ferrum.mouse_rendering(0)\n");
    CHECK(OUT_IS("ferrum.mouse_rendering(0)\r\n>>> "));
    CHECK(R.tset_n == 2);
    feed(p, "ferrum.serial_mouse(\"X\")\n");
    feed(p, "ferrum.serial_mouse_reset()\n");
    CHECK(R.ser_set_n == 0 && R.ser_reset_n == 0);
    g_locked = 0;

    /* Serials. */
    feed(p, "ferrum.serial_mouse()\n");
    CHECK(OUT_IS("ferrum.serial_mouse()\r\n\"3A1F09C2\"\r\n>>> "));
    feed(p, "ferrum.serial_controller()\n");     /* no such device: no reply */
    CHECK(OUT_IS("ferrum.serial_controller()\r\n>>> "));
    feed(p, "ferrum.serial_keyboard(\"KB \"0042\")\n");
    CHECK(R.ser_set_n == 1 && R.ser_dev == FERRUM_DEV_KEYBOARD && strcmp(R.ser, "KB \"0042") == 0);
    feed(p, "ferrum.serial_keyboard_reset()\n");
    CHECK(R.ser_reset_n == 1 && R.ser_dev == FERRUM_DEV_KEYBOARD);

    /* Mouse proxy. */
    feed(p, "mouse_proxy.start(80)\n");
    CHECK(OUT_IS("mouse_proxy.start(80)\r\n>>> "));
    CHECK(R.pstart_n == 1 && R.pwindow == 80);
    feed(p, "mouse_proxy.start(2)\n");           /* out of range: ignored */
    CHECK(R.pstart_n == 1);
    feed(p, "mouse_proxy.fetch()\n");
    CHECK(OUT_IS("mouse_proxy.fetch()\r\n[ (1, 2, 0, 0), (-5, 0, -1, 1) ]\r\n>>> "));
    feed(p, "mouse_proxy.modify([(-1, -2, 0, 0), (99999, 0, 300, 255)])\n");
    CHECK(OUT_IS("mouse_proxy.modify([(-1, -2, 0, 0), (99999, 0, 300, 255)])\r\n>>> "));
    CHECK(R.pmod_n == 1 && R.pmod_cnt == 2);
    CHECK(R.pmod[0].x == -1 && R.pmod[0].y == -2);
    CHECK(R.pmod[1].x == 32767 && R.pmod[1].scroll == 127 && R.pmod[1].buttons == 0x1f);
    feed(p, "mouse_proxy.stop()\n");
    CHECK(R.pstop_n == 1);
    ferrum_parser_destroy(p);
}

/* ── Defaults with no application callbacks (spec "unavailable") ──────── */

static void test_null_callbacks(void) {
    ferrum_callbacks_t c;
    memset(&c, 0, sizeof c);
    ferrum_session_t *p = mk(&c);

    feed(p, "km.version()\n");          CHECK(OUT_IS("km.version()\r\nkmbox: Ferrum\r\n>>> "));
    feed(p, "km.has_controller()\n");   CHECK(OUT_IS("km.has_controller()\r\n0\r\n>>> "));
    feed(p, "device.VID()\n");          CHECK(OUT_IS("device.VID()\r\nVID=046d\r\n>>> "));
    feed(p, "device.PID()\n");          CHECK(OUT_IS("device.PID()\r\nPID=c53f\r\n>>> "));
    feed(p, "km.scale_mx()\n");         CHECK(OUT_IS("km.scale_mx()\r\n(1.0, 1.0)\r\n>>> "));
    feed(p, "km.scale_mw-()\n");        CHECK(OUT_IS("km.scale_mw-()\r\n1.0\r\n>>> "));
    feed(p, "km.lock_mw()\n");          CHECK(OUT_IS("km.lock_mw()\r\n0\r\n>>> "));
    feed(p, "km.catch_xy(10)\n");       CHECK(OUT_IS("km.catch_xy(10)\r\n(0, 0)\r\n>>> "));
    feed(p, "km.isdown(4)\n");          CHECK(OUT_IS("km.isdown(4)\r\n0\r\n>>> "));
    feed(p, "km.controller()\n");
    CHECK(OUT_IS("km.controller()\r\n(0, 0, 0, 0, 0, 0, 0)\r\n>>> "));
    feed(p, "ferrum.output(1)\n");
    feed(p, "ferrum.output()\n");       CHECK(OUT_IS("ferrum.output()\r\n0\r\n>>> "));
    feed(p, "ferrum.move_multiplier()\n");
    CHECK(OUT_IS("ferrum.move_multiplier()\r\n1.0\r\n>>> "));
    feed(p, "ferrum.no_button_release()\n");
    CHECK(OUT_IS("ferrum.no_button_release()\r\n0\r\n>>> "));
    feed(p, "ferrum.serial_mouse()\n"); CHECK(OUT_IS("ferrum.serial_mouse()\r\n>>> "));
    feed(p, "mouse_proxy.fetch()\n");   CHECK(OUT_IS("mouse_proxy.fetch()\r\n[  ]\r\n>>> "));
    feed(p, "mouse_proxy.modify([(1, 1, 0, 0)])\n");
    CHECK(OUT_IS("mouse_proxy.modify([(1, 1, 0, 0)])\r\n>>> "));

    /* No writer: nothing is written, nothing crashes. */
    ferrum_parser_set_writer(p, NULL, NULL);
    feed(p, "km.version()\n");
    CHECK(OUT_IS(""));
    ferrum_parser_destroy(p);
}

/* A full-size mouse_proxy.modify line (240 frames) fits FERRUM_LINE_MAX. */
static void test_long_line(void) {
    ferrum_callbacks_t c = full_cbs();
    ferrum_session_t *p = mk(&c);
    static char line[FERRUM_LINE_MAX];
    size_t n = 0;
    n += (size_t)sprintf(line + n, "mouse_proxy.modify([");
    for (int i = 0; i < 240; i++)
        n += (size_t)sprintf(line + n, "%s(-32768, 32767, -128, 31)", i ? ", " : "");
    n += (size_t)sprintf(line + n, "])\n");
    CHECK(n < sizeof line);
    feed(p, line);
    CHECK(R.pmod_n == 1 && R.pmod_cnt == 240);
    CHECK(g_out_len == n - 1 + 2 + 4);   /* echo + \r\n + prompt */
    ferrum_parser_destroy(p);
}

int main(void) {
    test_echo_on_default();
    test_invalid_lines();
    test_echo_off();
    test_multi_command();
    test_callbacks();
    test_km_commands();
    test_ferrum_commands();
    test_null_callbacks();
    test_long_line();
    if (g_fail) { printf("TESTS FAILED\n"); return 1; }
    printf("ALL TESTS PASSED\n");
    return 0;
}
