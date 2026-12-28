#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hanos_sdk.h"

typedef struct {
    const hanos_sdk_t *sdk;
    void *status_lbl;
    void *swatch;
    void *r_lbl;
    void *g_lbl;
    void *b_lbl;
    void *rainbow_tmr;
    uint8_t r, g, b;
    uint8_t bright;
    uint16_t hue;
} hanled_state_t;

static void write_sysfs(const char *path, const char *val)
{
    FILE *f = fopen(path, "w");
    if (!f) return;
    fputs(val, f);
    fclose(f);
}

static void stop_rainbow(hanled_state_t *st)
{
    if (st->rainbow_tmr) {
        st->sdk->delete_timer(st->rainbow_tmr);
        st->rainbow_tmr = NULL;
    }
}

static void update_rgb_labels(hanled_state_t *st)
{
    char b[16];
    if (st->r_lbl) { snprintf(b, sizeof(b), "R %u", (unsigned)st->r); st->sdk->set_label_text(st->r_lbl, b); }
    if (st->g_lbl) { snprintf(b, sizeof(b), "G %u", (unsigned)st->g); st->sdk->set_label_text(st->g_lbl, b); }
    if (st->b_lbl) { snprintf(b, sizeof(b), "B %u", (unsigned)st->b); st->sdk->set_label_text(st->b_lbl, b); }
}

static void apply_led(hanled_state_t *st, const char *mode_name)
{
    write_sysfs("/sys/class/leds/rgb:status/trigger", "none");
    char buf[48];
    uint8_t r = (uint8_t)((st->r * st->bright) / 255);
    uint8_t g = (uint8_t)((st->g * st->bright) / 255);
    uint8_t b = (uint8_t)((st->b * st->bright) / 255);
    snprintf(buf, sizeof(buf), "%u %u %u", (unsigned)r, (unsigned)g, (unsigned)b);
    write_sysfs("/sys/class/leds/rgb:status/multi_intensity", buf);
    write_sysfs("/sys/class/leds/rgb:status/brightness", (r | g | b) ? "255" : "0");

    uint32_t hex = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
    if (st->swatch) st->sdk->set_btn_color(st->swatch, hex);
    update_rgb_labels(st);

    char msg[96];
    snprintf(msg, sizeof(msg), "%s  #%02X%02X%02X  •  %u%%",
             mode_name ? mode_name : "RGB",
             (unsigned)st->r, (unsigned)st->g, (unsigned)st->b,
             (unsigned)((st->bright * 100U) / 255U));
    if (st->status_lbl) st->sdk->set_label_text(st->status_lbl, msg);
}

/* 24-Color Full Spectrum Palette */
typedef struct {
    hanled_state_t *st;
    const char *name;
    uint8_t r, g, b;
} pal_ctx_t;

static pal_ctx_t g_pal[24];

static void pal_cb(void *ud)
{
    pal_ctx_t *p = (pal_ctx_t *)ud;
    stop_rainbow(p->st);
    p->st->r = p->r;
    p->st->g = p->g;
    p->st->b = p->b;
    apply_led(p->st, p->name);
}

/* Fine R/G/B Channel Mixer (+/- 25) */
typedef struct {
    hanled_state_t *st;
    uint8_t ch; /* 0=R, 1=G, 2=B */
    int8_t  delta;
} mix_ctx_t;

static mix_ctx_t g_mix[6];

static void mix_cb(void *ud)
{
    mix_ctx_t *m = (mix_ctx_t *)ud;
    stop_rainbow(m->st);
    uint8_t *v = (m->ch == 0) ? &m->st->r : (m->ch == 1 ? &m->st->g : &m->st->b);
    int nv = (int)(*v) + (int)m->delta;
    if (nv < 0) nv = 0;
    if (nv > 255) nv = 255;
    *v = (uint8_t)nv;
    apply_led(m->st, "Custom");
}

/* Smooth Live Rainbow Timer */
static void rainbow_tick_cb(void *ud)
{
    hanled_state_t *st = (hanled_state_t *)ud;
    st->hue = (uint16_t)((st->hue + 6U) % 360U);
    uint16_t h = st->hue;
    uint8_t sect = (uint8_t)(h / 60U);
    uint8_t frac = (uint8_t)(((h % 60U) * 255U) / 60U);
    uint8_t r = 0, g = 0, b = 0;
    switch (sect) {
        case 0: r = 255; g = frac; b = 0; break;
        case 1: r = (uint8_t)(255 - frac); g = 255; b = 0; break;
        case 2: r = 0; g = 255; b = frac; break;
        case 3: r = 0; g = (uint8_t)(255 - frac); b = 255; break;
        case 4: r = frac; g = 0; b = 255; break;
        default: r = 255; g = 0; b = (uint8_t)(255 - frac); break;
    }
    st->r = r; st->g = g; st->b = b;
    apply_led(st, "Rainbow");
}

static void rainbow_btn_cb(void *ud)
{
    hanled_state_t *st = (hanled_state_t *)ud;
    if (st->rainbow_tmr) {
        stop_rainbow(st);
        apply_led(st, "Paused");
    } else {
        st->rainbow_tmr = st->sdk->create_timer(rainbow_tick_cb, 90, st);
    }
}

typedef struct {
    hanled_state_t *st;
    uint8_t bright;
} bright_ctx_t;

static bright_ctx_t g_brights[4];

static void bright_cb(void *ud)
{
    bright_ctx_t *bc = (bright_ctx_t *)ud;
    bc->st->bright = bc->bright;
    apply_led(bc->st, "Brightness");
}

typedef struct {
    hanled_state_t *st;
    const char *trig;
    const char *label;
} trig_ctx_t;

static trig_ctx_t g_trigs[3];

static void trig_cb(void *ud)
{
    trig_ctx_t *tc = (trig_ctx_t *)ud;
    stop_rainbow(tc->st);
    if (strcmp(tc->trig, "none") == 0) {
        tc->st->r = 0; tc->st->g = 0; tc->st->b = 0;
        apply_led(tc->st, "Off");
        return;
    }
    if ((tc->st->r | tc->st->g | tc->st->b) == 0) {
        tc->st->r = 220; tc->st->g = 24; tc->st->b = 24;
    }
    char buf[48];
    snprintf(buf, sizeof(buf), "%u %u %u", (unsigned)tc->st->r, (unsigned)tc->st->g, (unsigned)tc->st->b);
    write_sysfs("/sys/class/leds/rgb:status/multi_intensity", buf);
    write_sysfs("/sys/class/leds/rgb:status/trigger", tc->trig);
    char msg[96];
    snprintf(msg, sizeof(msg), "Trigger: %s", tc->label);
    if (tc->st->status_lbl) tc->st->sdk->set_label_text(tc->st->status_lbl, msg);
}

uint32_t hanos_plugin_abi(void) { return HANOS_ABI_VERSION; }

void *hanos_plugin_open(const hanos_sdk_t *sdk, void *body, void *win_ctx, const char *app_dir)
{
    (void)win_ctx; (void)app_dir;
    hanled_state_t *st = (hanled_state_t *)calloc(1, sizeof(hanled_state_t));
    if (!st) return NULL;
    st->sdk = sdk;
    st->bright = 153; /* Comfortable 60% default brightness */

    sdk->set_flex_col(body, 6);

    /* Top Status + Live Swatch */
    void *top = sdk->make_panel(body, -100, 36, 0x161115, 8);
    sdk->set_pad(top, 5);
    sdk->set_flex_row(top, 8);
    st->swatch = sdk->make_btn(top, "", 0x000000, 28, 26);
    st->status_lbl = sdk->make_label(top, "WS2812 RGB Palette  •  Off", 0xF59E0B, 12);

    /* 24-Color Spectrum Palette (3 rows x 8 swatches) */
    static const struct { const char *name; uint8_t r, g, b; } pal[24] = {
        {"Red",      255,   0,   0}, {"Crimson",  220,  20,  36}, {"Coral",    255,  80,  48}, {"Orange",   255, 115,   0},
        {"Amber",    245, 158,  11}, {"Gold",     255, 200,   0}, {"Yellow",   250, 235,  20}, {"Lime",     132, 235,  22},
        {"Green",     34, 197,  94}, {"Emerald",   16, 185, 129}, {"Mint",      45, 212, 170}, {"Teal",      20, 184, 166},
        {"Cyan",       6, 182, 212}, {"Sky",       56, 189, 248}, {"Azure",     37, 130, 245}, {"Blue",      29,  78, 216},
        {"Indigo",    79,  70, 229}, {"Violet",   124,  58, 237}, {"Purple",   168,  85, 247}, {"Magenta",  217,  70, 239},
        {"Pink",     236,  72, 153}, {"Rose",     244,  63,  94}, {"Warm W",   255, 214, 150}, {"White",    255, 255, 255},
    };
    for (int row = 0; row < 3; row++) {
        void *rbox = sdk->make_panel(body, -100, 30, 0xFFFFFFFFU, 0);
        sdk->set_pad(rbox, 0);
        sdk->set_flex_row(rbox, 5);
        for (int c = 0; c < 8; c++) {
            int i = row * 8 + c;
            g_pal[i].st = st;
            g_pal[i].name = pal[i].name;
            g_pal[i].r = pal[i].r;
            g_pal[i].g = pal[i].g;
            g_pal[i].b = pal[i].b;
            uint32_t hex = ((uint32_t)pal[i].r << 16) | ((uint32_t)pal[i].g << 8) | (uint32_t)pal[i].b;
            void *b = sdk->make_btn(rbox, "", hex, 49, 28);
            sdk->add_click_cb(b, pal_cb, &g_pal[i]);
        }
    }

    /* Custom R / G / B Fine Mixer */
    void *mrow = sdk->make_panel(body, -100, 32, 0x161115, 8);
    sdk->set_pad(mrow, 4);
    sdk->set_flex_row(mrow, 6);
    static const uint32_t ch_cols[3] = { 0x991B1B, 0x166534, 0x1E40AF };
    void **ch_lbls[3] = { &st->r_lbl, &st->g_lbl, &st->b_lbl };
    static const char *ch_init[3] = { "R 0", "G 0", "B 0" };
    for (int ch = 0; ch < 3; ch++) {
        g_mix[ch * 2 + 0].st = st; g_mix[ch * 2 + 0].ch = (uint8_t)ch; g_mix[ch * 2 + 0].delta = -25;
        g_mix[ch * 2 + 1].st = st; g_mix[ch * 2 + 1].ch = (uint8_t)ch; g_mix[ch * 2 + 1].delta = +25;
        void *bm = sdk->make_btn(mrow, "-", ch_cols[ch], 26, 24);
        sdk->add_click_cb(bm, mix_cb, &g_mix[ch * 2 + 0]);
        *ch_lbls[ch] = sdk->make_label(mrow, ch_init[ch], 0xF8FAFC, 12);
        sdk->set_size(*ch_lbls[ch], 46, 18);
        void *bp = sdk->make_btn(mrow, "+", ch_cols[ch], 26, 24);
        sdk->add_click_cb(bp, mix_cb, &g_mix[ch * 2 + 1]);
    }

    /* Brightness Row */
    void *brow = sdk->make_panel(body, -100, 30, 0xFFFFFFFFU, 0);
    sdk->set_pad(brow, 0);
    sdk->set_flex_row(brow, 6);
    static const struct { const char *lbl; uint8_t v; } brs[4] = {
        {"15%", 38}, {"40%", 102}, {"70%", 178}, {"100%", 255}
    };
    for (int i = 0; i < 4; i++) {
        g_brights[i].st = st;
        g_brights[i].bright = brs[i].v;
        void *b = sdk->make_btn(brow, brs[i].lbl, 0x1E1820, 102, 28);
        sdk->add_click_cb(b, bright_cb, &g_brights[i]);
    }

    /* Effects & Kernel Triggers Row */
    void *trow = sdk->make_panel(body, -100, 30, 0xFFFFFFFFU, 0);
    sdk->set_pad(trow, 0);
    sdk->set_flex_row(trow, 6);

    void *brb = sdk->make_btn(trow, "Rainbow", 0x9333EA, 102, 28);
    sdk->add_click_cb(brb, rainbow_btn_cb, st);

    static const struct { const char *lbl; const char *trig; uint32_t col; } trs[3] = {
        {"Heartbeat", "heartbeat", 0x261F28},
        {"SD I/O",    "mmc0",      0x261F28},
        {"LED Off",   "none",      0x7F1D1D},
    };
    for (int i = 0; i < 3; i++) {
        g_trigs[i].st = st;
        g_trigs[i].trig = trs[i].trig;
        g_trigs[i].label = trs[i].lbl;
        void *b = sdk->make_btn(trow, trs[i].lbl, trs[i].col, 102, 28);
        sdk->add_click_cb(b, trig_cb, &g_trigs[i]);
    }

    return st;
}

void hanos_plugin_close(void *state)
{
    if (state) {
        hanled_state_t *st = (hanled_state_t *)state;
        stop_rainbow(st);
        free(st);
    }
}
