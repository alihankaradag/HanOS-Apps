#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../sdk/hanos_sdk.h"

typedef struct {
    const hanos_sdk_t *sdk;
    void *status_lbl;
    void *swatch;
    uint8_t r, g, b;
    uint8_t bright;
} hanled_state_t;

static void write_sysfs(const char *path, const char *val)
{
    FILE *f = fopen(path, "w");
    if (!f) return;
    fputs(val, f);
    fclose(f);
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
    char msg[96];
    snprintf(msg, sizeof(msg), "%s  •  RGB(%u,%u,%u)  •  %u%%",
             mode_name ? mode_name : "Custom",
             (unsigned)r, (unsigned)g, (unsigned)b,
             (unsigned)((st->bright * 100U) / 255U));
    if (st->status_lbl) st->sdk->set_label_text(st->status_lbl, msg);
}

typedef struct {
    hanled_state_t *st;
    const char *name;
    uint8_t r, g, b;
} preset_ctx_t;

static preset_ctx_t g_presets[8];

static void preset_cb(void *ud)
{
    preset_ctx_t *p = (preset_ctx_t *)ud;
    p->st->r = p->r;
    p->st->g = p->g;
    p->st->b = p->b;
    apply_led(p->st, p->name);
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

static trig_ctx_t g_trigs[4];

static void trig_cb(void *ud)
{
    trig_ctx_t *tc = (trig_ctx_t *)ud;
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
    snprintf(msg, sizeof(msg), "Kernel Trigger: %s", tc->label);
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

    sdk->set_flex_col(body, 8);

    /* Top Status + Live Color Swatch */
    void *top = sdk->make_panel(body, -100, 38, 0x161115, 8);
    sdk->set_pad(top, 6);
    sdk->set_flex_row(top, 10);
    st->swatch = sdk->make_btn(top, "", 0x000000, 26, 26);
    st->status_lbl = sdk->make_label(top, "WS2812 GPIO37 Ready  •  Off", 0xF59E0B, 12);

    /* Color Presets (2 rows x 4) */
    sdk->make_label(body, "Color Presets", 0x9CA3AF, 12);
    static const struct { const char *name; uint8_t r, g, b; uint32_t ui_hex; } cols[8] = {
        {"Off",     0,   0,   0,   0x27272A},
        {"Crimson", 220, 20,  20,  0xB91C1C},
        {"Amber",   245, 158, 11,  0xB45309},
        {"Emerald", 16,  185, 129, 0x047857},
        {"Cyan",    6,   182, 212, 0x0E7490},
        {"Blue",    37,  99,  235, 0x1D4ED8},
        {"Purple",  147, 51,  234, 0x6D28D9},
        {"White",   255, 255, 255, 0x52525B},
    };
    for (int row = 0; row < 2; row++) {
        void *rbox = sdk->make_panel(body, -100, 34, 0xFFFFFFFFU, 0);
        sdk->set_pad(rbox, 0);
        sdk->set_flex_row(rbox, 6);
        for (int c = 0; c < 4; c++) {
            int i = row * 4 + c;
            g_presets[i].st = st;
            g_presets[i].name = cols[i].name;
            g_presets[i].r = cols[i].r;
            g_presets[i].g = cols[i].g;
            g_presets[i].b = cols[i].b;
            void *b = sdk->make_btn(rbox, cols[i].name, cols[i].ui_hex, 96, 30);
            sdk->add_click_cb(b, preset_cb, &g_presets[i]);
        }
    }

    /* Brightness Row */
    sdk->make_label(body, "Brightness & Kernel Triggers", 0x9CA3AF, 12);
    void *brow = sdk->make_panel(body, -100, 34, 0xFFFFFFFFU, 0);
    sdk->set_pad(brow, 0);
    sdk->set_flex_row(brow, 6);
    static const struct { const char *lbl; uint8_t v; } brs[4] = {
        {"15%", 38}, {"40%", 102}, {"70%", 178}, {"100%", 255}
    };
    for (int i = 0; i < 4; i++) {
        g_brights[i].st = st;
        g_brights[i].bright = brs[i].v;
        void *b = sdk->make_btn(brow, brs[i].lbl, 0x1E1820, 96, 30);
        sdk->add_click_cb(b, bright_cb, &g_brights[i]);
    }

    /* Kernel Triggers Row */
    void *trow = sdk->make_panel(body, -100, 34, 0xFFFFFFFFU, 0);
    sdk->set_pad(trow, 0);
    sdk->set_flex_row(trow, 6);
    static const struct { const char *lbl; const char *trig; } trs[4] = {
        {"Heartbeat", "heartbeat"},
        {"SD I/O",    "mmc0"},
        {"Timer",     "timer"},
        {"LED Off",   "none"},
    };
    for (int i = 0; i < 4; i++) {
        g_trigs[i].st = st;
        g_trigs[i].trig = trs[i].trig;
        g_trigs[i].label = trs[i].lbl;
        void *b = sdk->make_btn(trow, trs[i].lbl, (i == 3) ? 0x7F1D1D : 0x261F28, 96, 30);
        sdk->add_click_cb(b, trig_cb, &g_trigs[i]);
    }

    return st;
}

void hanos_plugin_close(void *state)
{
    if (state) free(state);
}
