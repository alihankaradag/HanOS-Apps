#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../sdk/hanos_sdk.h"

typedef struct {
    const hanos_sdk_t *sdk;
    void *disp_lbl;
    void *expr_lbl;
    double acc;
    char op;
    char cur[32];
    bool fresh;
} calc_state_t;

typedef struct {
    calc_state_t *st;
    char key;
} calc_key_t;

static void calc_update_ui(calc_state_t *st)
{
    st->sdk->set_label_text(st->disp_lbl, st->cur[0] ? st->cur : "0");
    char eb[64];
    if (st->op) snprintf(eb, sizeof(eb), "%.6g %c", st->acc, st->op);
    else eb[0] = '\0';
    st->sdk->set_label_text(st->expr_lbl, eb);
}

static void calc_apply(calc_state_t *st)
{
    double v = atof(st->cur);
    if (st->op == '+') st->acc += v;
    else if (st->op == '-') st->acc -= v;
    else if (st->op == '*') st->acc *= v;
    else if (st->op == '/') st->acc = (v != 0.0) ? (st->acc / v) : 0.0;
    else st->acc = v;
    snprintf(st->cur, sizeof(st->cur), "%.8g", st->acc);
}

static void on_key_click(void *ud)
{
    calc_key_t *k = (calc_key_t *)ud;
    calc_state_t *st = k->st;
    char c = k->key;

    if (c == 'C') {
        st->acc = 0.0;
        st->op = 0;
        strcpy(st->cur, "0");
        st->fresh = true;
    } else if (c == 'B') {
        size_t n = strlen(st->cur);
        if (n > 1) st->cur[n - 1] = '\0';
        else { strcpy(st->cur, "0"); st->fresh = true; }
    } else if (c == '=') {
        if (st->op) {
            calc_apply(st);
            st->op = 0;
            st->fresh = true;
        }
    } else if (c == '+' || c == '-' || c == '*' || c == '/') {
        if (st->op && !st->fresh) calc_apply(st);
        else st->acc = atof(st->cur);
        st->op = c;
        st->fresh = true;
    } else {
        if (st->fresh) {
            st->cur[0] = '\0';
            st->fresh = false;
        }
        size_t n = strlen(st->cur);
        if (c == '.' && strchr(st->cur, '.')) return;
        if (n + 1 < sizeof(st->cur)) {
            if (n == 0 && c == '.') { strcpy(st->cur, "0."); }
            else { st->cur[n] = c; st->cur[n + 1] = '\0'; }
        }
    }
    calc_update_ui(st);
}

uint32_t hanos_plugin_abi(void) { return HANOS_ABI_VERSION; }

void *hanos_plugin_open(const hanos_sdk_t *sdk, void *body, void *win_ctx, const char *app_dir)
{
    (void)win_ctx; (void)app_dir;
    calc_state_t *st = (calc_state_t *)calloc(1, sizeof(calc_state_t));
    if (!st) return NULL;
    st->sdk = sdk;
    strcpy(st->cur, "0");
    st->fresh = true;

    sdk->set_flex_col(body, 6);

    void *screen = sdk->make_panel(body, -100, 68, 0x080607, 8);
    sdk->set_flex_col(screen, 2);
    st->expr_lbl = sdk->make_label(screen, "", 0xF59E0B, 12);
    sdk->set_size(st->expr_lbl, -100, 16);
    sdk->set_text_align(st->expr_lbl, 2);
    st->disp_lbl = sdk->make_label(screen, "0", 0xF8FAFC, 24);
    sdk->set_size(st->disp_lbl, -100, 32);
    sdk->set_text_align(st->disp_lbl, 2);

    static const char *rows[5][4] = {
        {"C", "B", "/", "*"},
        {"7", "8", "9", "-"},
        {"4", "5", "6", "+"},
        {"1", "2", "3", "="},
        {"0", ".", "",  ""},
    };
    static calc_key_t keys[20];
    int ki = 0;

    for (int r = 0; r < 5; r++) {
        void *row = sdk->make_panel(body, -100, 38, 0xFFFFFFFFU, 0);
        sdk->set_pad(row, 0);
        sdk->set_flex_row(row, 6);
        for (int c = 0; c < 4; c++) {
            const char *lbl = rows[r][c];
            if (!lbl[0]) continue;
            char ch = lbl[0];
            uint32_t bg = 0x1D1619;
            if (ch == 'C' || ch == 'B') bg = 0x7F1D1D;
            else if (ch == '=') bg = 0xB91C1C;
            else if (ch == '+' || ch == '-' || ch == '*' || ch == '/') bg = 0x452730;
            int bw = (r == 4 && c == 0) ? 124 : 59;
            const char *disp = (ch == 'B') ? "DEL" : lbl;
            void *b = sdk->make_btn(row, disp, bg, bw, 36);
            keys[ki].st = st;
            keys[ki].key = ch;
            sdk->add_click_cb(b, on_key_click, &keys[ki]);
            ki++;
        }
    }
    return st;
}

void hanos_plugin_close(void *state)
{
    if (state) free(state);
}
