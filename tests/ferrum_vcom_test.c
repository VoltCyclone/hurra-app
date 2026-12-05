/* ferrum_vcom_test — the VCOM front end's wiring from Ferrum commands to the
 * Hurra client and input sink (src/frontend_vcom.c), with the virtual port,
 * the Hurra client and the clock replaced by fakes defined here.
 *
 * Covers: physical-stream callbacks (km.buttons/axes/keys), km.catch_xy
 * summing the LAST duration and replying at once, locks via PHYS_MASK
 * (including mw and directional forms), key masks, km.init, the move
 * multiplier, and the replies for features the Hurra protocol lacks.
 */
#include "frontend_vcom.h"
#include "ferrum_parser.h"
#include "hurra.h"
#include "hurra_types.h"
#include "motion_history.h"
#include "virtual_port.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_fail = 1; } } while (0)

/* ── Fake clock ───────────────────────────────────────────────────────── */

static uint32_t g_now = 0;
uint32_t motion_history_now_ms(void) { return g_now; }

/* ── Fake virtual port ────────────────────────────────────────────────── */

struct vp_port { int dummy; };
static struct vp_port g_vp;
static const char *g_in = NULL;
static size_t      g_in_len = 0;
static char        g_out[4096];
static size_t      g_out_len = 0;

vp_port_t *vp_open(const char *arg, const char *link) { (void)arg; (void)link; return &g_vp; }
void vp_close(vp_port_t *vp) { (void)vp; }
const char *vp_slave_path(vp_port_t *vp) { (void)vp; return "fake"; }
int vp_read(vp_port_t *vp, uint8_t *buf, size_t n) {
    (void)vp;
    if (n > g_in_len) n = g_in_len;
    memcpy(buf, g_in, n);
    g_in += n; g_in_len -= n;
    return (int)n;
}
int vp_write(vp_port_t *vp, const uint8_t *buf, size_t n) {
    (void)vp;
    if (g_out_len + n > sizeof g_out) n = sizeof g_out - g_out_len;
    memcpy(g_out + g_out_len, buf, n);
    g_out_len += n;
    return (int)n;
}

/* ── Fake Hurra client: every call is appended to g_log ───────────────── */

struct hurra_client { int dummy; };
static struct hurra_client g_hc;
static char g_log[2048];
static size_t g_log_len = 0;
static void logf_(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(g_log + g_log_len, sizeof g_log - g_log_len, fmt, ap);
    va_end(ap);
    if (n > 0) g_log_len += (size_t)n;
    if (g_log_len >= sizeof g_log) g_log_len = sizeof g_log - 1;
}

static hurra_telemetry_cb g_tlm_cb[256];
static void              *g_tlm_user[256];

int hurra_on_telemetry(hurra_client_t *c, uint8_t type, hurra_telemetry_cb h, void *u) {
    (void)c; g_tlm_cb[type] = h; g_tlm_user[type] = u; return 0;
}
int hurra_cb_phys(hurra_client_t *c, uint8_t en) { (void)c; logf_("cb_phys(%u);", en); return 0; }
int hurra_phys_mask(hurra_client_t *c, uint8_t d, uint8_t code, uint8_t en) {
    (void)c; logf_("phys_mask(%u,%u,%u);", d, code, en); return 0;
}
int hurra_version(hurra_client_t *c, char *out, size_t n, int t) {
    (void)c; (void)t; logf_("version;"); if (n) snprintf(out, n, "fw"); return 0;
}
int hurra_button_get(hurra_client_t *c, uint8_t b, bool *out, int t) {
    (void)c; (void)t; logf_("button_get(%u);", b); *out = (b == 0); return 0;
}
int hurra_click(hurra_client_t *c, uint8_t b, uint8_t n, uint8_t d) {
    (void)c; logf_("click(%u,%u,%u);", b, n, d); return 0;
}
int hurra_kb_down(hurra_client_t *c, uint8_t k) { (void)c; logf_("kb_down(%u);", k); return 0; }
int hurra_kb_up  (hurra_client_t *c, uint8_t k) { (void)c; logf_("kb_up(%u);", k);   return 0; }
int hurra_kb_press(hurra_client_t *c, uint8_t k, uint8_t hold, uint8_t gap) {
    (void)c; logf_("kb_press(%u,%u,%u);", k, hold, gap); return 0;
}
int hurra_kb_isdown(hurra_client_t *c, uint8_t k, bool *out, int t) {
    (void)c; (void)t; logf_("kb_isdown(%u);", k); *out = (k == 4); return 0;
}
int hurra_kb_mask(hurra_client_t *c, uint8_t k, uint8_t s) { (void)c; logf_("kb_mask(%u,%u);", k, s); return 0; }
int hurra_kb_multidown (hurra_client_t *c, const uint8_t *k, size_t n) { (void)c; (void)k; logf_("multidown(%u);", (unsigned)n); return 0; }
int hurra_kb_multiup   (hurra_client_t *c, const uint8_t *k, size_t n) { (void)c; (void)k; logf_("multiup(%u);", (unsigned)n); return 0; }
int hurra_kb_multipress(hurra_client_t *c, const uint8_t *k, size_t n) { (void)c; (void)k; logf_("multipress(%u);", (unsigned)n); return 0; }
int hurra_init_remote(hurra_client_t *c) { (void)c; logf_("init;"); return 0; }
int hurra_human(hurra_client_t *c, uint8_t l) { (void)c; logf_("human(%u);", l); return 0; }

/* ── Fake input sink ──────────────────────────────────────────────────── */

static int g_moves = 0;
static int32_t g_mx = 0, g_my = 0;
static void s_move(input_sink_t *s, int32_t x, int32_t y) { (void)s; g_moves++; g_mx = x; g_my = y; logf_("move(%d,%d);", (int)x, (int)y); }
static void s_button(input_sink_t *s, int b, int d) { (void)s; logf_("button(%d,%d);", b, d); }
static void s_wheel(input_sink_t *s, int32_t t) { (void)s; logf_("wheel(%d);", (int)t); }

/* ── Helpers ──────────────────────────────────────────────────────────── */

static frontend_t g_fe;

static void send_line(const char *s) {
    g_out_len = 0; g_log_len = 0; g_log[0] = 0;
    g_in = s; g_in_len = strlen(s);
    while (g_in_len) g_fe.poll(&g_fe);
}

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
static int log_is(const char *exp) {
    if (strcmp(g_log, exp) != 0) { printf("  log: \"%s\"\n", g_log); return 0; }
    return 1;
}

static void tlm(uint8_t type, const uint8_t *d, uint16_t n) {
    g_out_len = 0;
    CHECK(g_tlm_cb[type] != NULL);
    if (g_tlm_cb[type]) g_tlm_cb[type](type, d, n, g_tlm_user[type]);
}
static void phys_axis(int16_t dx, int16_t dy, int8_t w) {
    uint8_t p[5] = { (uint8_t)dx, (uint8_t)((uint16_t)dx >> 8),
                     (uint8_t)dy, (uint8_t)((uint16_t)dy >> 8), (uint8_t)w };
    tlm(HURRA_TYPE_TLM_PHYS_AXIS, p, 5);
}

/* ── Tests ────────────────────────────────────────────────────────────── */

static void test_open(void) {
    CHECK(log_is("cb_phys(1);"));
    CHECK(g_tlm_cb[HURRA_TYPE_TLM_PHYS_AXIS] && g_tlm_cb[HURRA_TYPE_TLM_PHYS_BUTTONS] &&
          g_tlm_cb[HURRA_TYPE_TLM_PHYS_KB]);

    send_line("km.version()\n");
    CHECK(OUT_IS("km.version()\r\nkmbox: Ferrum\r\n>>> "));
    CHECK(log_is("version;"));
}

static void test_mouse_and_keyboard(void) {
    send_line("km.move(3, -4)\n");
    CHECK(OUT_IS("km.move(3, -4)\r\n>>> "));
    CHECK(log_is("move(3,-4);"));
    send_line("km.side1(1)\n");     CHECK(log_is("button(3,1);"));
    send_line("km.click(1)\n");     CHECK(log_is("click(2,1,0);"));
    send_line("km.wheel(-1)\n");    CHECK(log_is("wheel(-1);"));
    send_line("km.left()\n");
    CHECK(OUT_IS("km.left()\r\n1\r\n>>> "));
    CHECK(log_is("button_get(0);"));

    send_line("km.down(4)\n");      CHECK(log_is("kb_down(4);"));
    send_line("km.up(4)\n");        CHECK(log_is("kb_up(4);"));
    send_line("km.press(z)\n");     CHECK(log_is("kb_press(29,80,30);"));
    send_line("km.multipress(225, 11, 12)\n"); CHECK(log_is("multipress(3);"));
    send_line("km.isdown(4)\n");
    CHECK(OUT_IS("km.isdown(4)\r\n1\r\n>>> "));
    CHECK(log_is("kb_isdown(4);"));
    send_line("km.isdown()\n");
    CHECK(OUT_IS("km.isdown()\r\n0\r\n>>> "));
    CHECK(log_is(""));
    send_line("km.human(2)\n");     CHECK(log_is("human(2);"));

    /* km.baud is Legacy API only: echoed, no effect. */
    send_line("km.baud(9600)\n");
    CHECK(OUT_IS("km.baud(9600)\r\n>>> "));
    CHECK(log_is(""));
}

static void test_locks_and_masks(void) {
    send_line("km.lock_ml(1)\n");   CHECK(log_is("phys_mask(0,0,1);"));
    send_line("km.lock_mw(1)\n");   CHECK(log_is("phys_mask(0,7,1);"));
    send_line("km.lock_mw()\n");    CHECK(OUT_IS("km.lock_mw()\r\n1\r\n>>> "));
    /* Directional: the device masks whole axes only; set is ignored. */
    send_line("km.lock_mx+(1)\n");
    CHECK(OUT_IS("km.lock_mx+(1)\r\n>>> "));
    CHECK(log_is(""));
    send_line("km.lock_mx+()\n");   CHECK(OUT_IS("km.lock_mx+()\r\n0\r\n>>> "));
    send_line("km.lock_mx(1)\n");   CHECK(log_is("phys_mask(0,5,1);"));
    send_line("km.lock_mx-()\n");   CHECK(OUT_IS("km.lock_mx-()\r\n1\r\n>>> "));
    send_line("km.lock_my()\n");    CHECK(OUT_IS("km.lock_my()\r\n0\r\n>>> "));

    send_line("km.mask(44, 1)\n");  CHECK(log_is("kb_mask(44,1);"));
    send_line("km.mask(space)\n");  CHECK(OUT_IS("km.mask(space)\r\n1\r\n>>> "));

    /* km.init: key masks cleared; the firmware INIT also drops mouse locks,
     * so the front end puts them back. */
    send_line("km.init()\n");
    CHECK(log_is("init;phys_mask(0,0,1);phys_mask(0,5,1);phys_mask(0,7,1);"));
    send_line("km.mask(44)\n");     CHECK(OUT_IS("km.mask(44)\r\n0\r\n>>> "));
    send_line("km.lock_ml()\n");    CHECK(OUT_IS("km.lock_ml()\r\n1\r\n>>> "));

    send_line("km.lock_ml(0); km.lock_mx(0); km.lock_mw(0)\n");
    CHECK(log_is("phys_mask(0,0,0);phys_mask(0,5,0);phys_mask(0,7,0);"));
}

static void test_catch_xy(void) {
    g_now = 10000;
    phys_axis(10, 0, 0);               /* t=10000 */
    g_now = 10500;
    phys_axis(5, 5, 0);                /* t=10500 */
    phys_axis(-1, 2, 0);
    g_now = 10990;
    send_line("km.move(100, 0)\n");    /* software, t=10990 */
    g_now = 11000;

    /* Window is (now - dur, now]: t=10000 is just outside 1000 ms. */
    send_line("km.catch_xy()\n");
    CHECK(OUT_IS("km.catch_xy()\r\n(4, 7)\r\n>>> "));
    send_line("km.catch_xy(1000, true)\n");
    CHECK(OUT_IS("km.catch_xy(1000, true)\r\n(104, 7)\r\n>>> "));
    send_line("km.catch_xy(100)\n");
    CHECK(OUT_IS("km.catch_xy(100)\r\n(0, 0)\r\n>>> "));
    send_line("km.catch_xy(100, TRUE)\n");
    CHECK(OUT_IS("km.catch_xy(100, TRUE)\r\n(100, 0)\r\n>>> "));
    /* 999 ms after the first frame it is inside the window; durations
     * above 1000 are treated as 1000. */
    g_now = 10999;
    send_line("km.catch_xy(5000, false)\n");
    CHECK(OUT_IS("km.catch_xy(5000, false)\r\n(14, 7)\r\n>>> "));
    /* catch_xy never touches the device (no blocking round trip). */
    CHECK(log_is(""));
}

static void test_physical_callbacks(void) {
    uint8_t b;
    b = 1; tlm(HURRA_TYPE_TLM_PHYS_BUTTONS, &b, 1);   /* disabled: nothing */
    CHECK(OUT_IS(""));

    send_line("km.buttons(1)\n");
    CHECK(OUT_IS("km.buttons(1)\r\n>>> "));
    CHECK(log_is(""));   /* no device toggle: the physical stream is always on */
    b = 1; tlm(HURRA_TYPE_TLM_PHYS_BUTTONS, &b, 1);   /* unchanged since last */
    CHECK(OUT_IS(""));
    b = 9; tlm(HURRA_TYPE_TLM_PHYS_BUTTONS, &b, 1);
    CHECK(OUT_IS("km.\x09\r\n>>> "));
    b = 0; tlm(HURRA_TYPE_TLM_PHYS_BUTTONS, &b, 1);
    CHECK(OUT_IS("km.\0\r\n>>> "));

    send_line("km.axes(1)\n");
    phys_axis(7, 0, 0);   CHECK(OUT_IS("Axes(7, 0, 0)\r\n>>> "));
    phys_axis(0, 0, -1);  CHECK(OUT_IS("Axes(0, 0, -1)\r\n>>> "));
    phys_axis(0, 0, 0);   CHECK(OUT_IS(""));

    send_line("km.keys(1)\n");
    {
        uint8_t kb[8] = { 0x02, 0, 4, 0, 0, 0, 0, 0 };   /* LShift + A */
        tlm(HURRA_TYPE_TLM_PHYS_KB, kb, 8);
        CHECK(OUT_IS("Keys(4, 225)\r\n>>> "));
        tlm(HURRA_TYPE_TLM_PHYS_KB, kb, 8);              /* same set: nothing */
        CHECK(OUT_IS(""));
        uint8_t ro[8] = { 0, 0, 1, 1, 1, 1, 1, 1 };       /* ErrorRollOver */
        tlm(HURRA_TYPE_TLM_PHYS_KB, ro, 8);
        CHECK(OUT_IS("Keys()\r\n>>> "));
    }

    /* Echo off: callbacks still carry the prompt. */
    send_line("km.echo(0)\n");
    phys_axis(1, 1, 0);   CHECK(OUT_IS("Axes(1, 1, 0)\r\n>>> "));
    send_line("km.echo(1); km.buttons(0); km.axes(0); km.keys(0)\n");
}

static void test_unavailable_features(void) {
    send_line("km.has_mouse()\n");      CHECK(OUT_IS("km.has_mouse()\r\n1\r\n>>> "));
    send_line("km.has_keyboard()\n");   CHECK(OUT_IS("km.has_keyboard()\r\n1\r\n>>> "));
    send_line("km.has_controller()\n"); CHECK(OUT_IS("km.has_controller()\r\n0\r\n>>> "));
    send_line("device.VID()\n");        CHECK(OUT_IS("device.VID()\r\nVID=046d\r\n>>> "));
    send_line("device.PID()\n");        CHECK(OUT_IS("device.PID()\r\nPID=c53f\r\n>>> "));
    send_line("km.scale_mx(0.5)\n");    CHECK(log_is(""));
    send_line("km.scale_mx()\n");       CHECK(OUT_IS("km.scale_mx()\r\n(1.0, 1.0)\r\n>>> "));
    send_line("km.controller(a=1)\n");  CHECK(log_is(""));
    send_line("km.controller()\n");
    CHECK(OUT_IS("km.controller()\r\n(0, 0, 0, 0, 0, 0, 0)\r\n>>> "));
    send_line("km.controller_axes(1)\n");
    send_line("km.controller_axes()\n");
    CHECK(OUT_IS("km.controller_axes()\r\n1\r\n>>> "));
    send_line("ferrum.version()\n");    CHECK(OUT_IS("ferrum.version()\r\nv2.0.5\r\n>>> "));
    send_line("ferrum.output(1)\n");
    send_line("ferrum.output()\n");     CHECK(OUT_IS("ferrum.output()\r\n0\r\n>>> "));
    send_line("ferrum.settings_locked()\n");
    CHECK(OUT_IS("ferrum.settings_locked()\r\n0\r\n>>> "));
    send_line("ferrum.serial_mouse()\n");
    CHECK(OUT_IS("ferrum.serial_mouse()\r\n>>> "));
    send_line("ferrum.serial_mouse(\"AB 12/3\")\n");
    CHECK(OUT_IS("ferrum.serial_mouse(\"AB 12/3\")\r\n>>> "));
    send_line("mouse_proxy.start(80)\n");
    send_line("mouse_proxy.fetch()\n"); CHECK(OUT_IS("mouse_proxy.fetch()\r\n[  ]\r\n>>> "));
    send_line("mouse_proxy.modify([(1, 2, 0, 0)])\n");
    send_line("mouse_proxy.stop()\n");
    CHECK(log_is(""));
}

static void test_tweaks(void) {
    send_line("ferrum.move_multiplier()\n");
    CHECK(OUT_IS("ferrum.move_multiplier()\r\n1.0\r\n>>> "));
    send_line("ferrum.move_multiplier(0.5)\n");
    send_line("ferrum.move_multiplier()\n");
    CHECK(OUT_IS("ferrum.move_multiplier()\r\n0.5\r\n>>> "));

    /* Spec "Move Multiplier": 0.5 * move(1, 0) twice sends nothing, then 1. */
    g_moves = 0;
    send_line("km.move(1, 0)\n");   CHECK(g_moves == 0);
    send_line("km.move(1, 0)\n");   CHECK(g_moves == 1 && g_mx == 1 && g_my == 0);
    send_line("km.move(-7, 9)\n");  CHECK(g_moves == 2 && g_mx == -3 && g_my == 4);
    send_line("km.move(-1, 1)\n");  CHECK(g_moves == 3 && g_mx == -1 && g_my == 1);
    send_line("ferrum.move_multiplier(1)\n");
    send_line("km.move(5, 5)\n");   CHECK(g_mx == 5 && g_my == 5);

    send_line("ferrum.no_button_release(1)\n");
    send_line("ferrum.no_button_release()\n");
    CHECK(OUT_IS("ferrum.no_button_release()\r\n1\r\n>>> "));
    send_line("ferrum.mouse_rendering()\n");
    CHECK(OUT_IS("ferrum.mouse_rendering()\r\n0\r\n>>> "));
}

int main(void) {
    input_sink_t sink;
    memset(&sink, 0, sizeof sink);
    sink.move = s_move; sink.button = s_button; sink.wheel = s_wheel;

    memset(&g_fe, 0, sizeof g_fe);
    CHECK(frontend_vcom_open(&g_fe, &sink, &g_hc, NULL, NULL, 50, NULL, NULL) == 0);

    test_open();
    test_mouse_and_keyboard();
    test_locks_and_masks();
    test_catch_xy();
    test_physical_callbacks();
    test_unavailable_features();
    test_tweaks();

    g_log_len = 0; g_log[0] = 0;
    g_fe.close(&g_fe);
    CHECK(log_is("cb_phys(0);"));
    CHECK(g_tlm_cb[HURRA_TYPE_TLM_PHYS_AXIS] == NULL);

    if (g_fail) { printf("TESTS FAILED\n"); return 1; }
    printf("ALL TESTS PASSED\n");
    return 0;
}
