#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "hanos_sdk.h"

#define GRID_N     9
#define GRID_CELLS (GRID_N * GRID_N)
#define MINE_CNT   10

typedef struct {
    const hanos_sdk_t *sdk;
    void *btns[GRID_CELLS];
    void *lbls[GRID_CELLS];
    void *mines_lbl;
    void *time_lbl;
    void *status_lbl;
    void *flag_btn;
    void *timer;

    uint8_t mine[GRID_CELLS];
    uint8_t adj[GRID_CELLS];
    uint8_t state[GRID_CELLS]; /* 0=hidden, 1=open, 2=flagged */
    bool placed;
    bool flag_mode;
    bool over;
    bool won;
    int flags;
    int opened;
    int secs;
} mine_t;

typedef struct {
    mine_t *st;
    int idx;
} cell_ctx_t;

static cell_ctx_t g_cell_ctx[GRID_CELLS];

static uint32_t num_color(uint8_t n)
{
    switch (n) {
        case 1: return 0x38BDF8;
        case 2: return 0x22C55E;
        case 3: return 0xEF4444;
        case 4: return 0xA855F7;
        case 5: return 0xF59E0B;
        case 6: return 0x06B6D4;
        case 7: return 0xF472B6;
        case 8: return 0xE2E8F0;
        default: return 0xF8FAFC;
    }
}

static void update_hud(mine_t *st)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "M: %02d", MINE_CNT - st->flags);
    st->sdk->set_label_text(st->mines_lbl, buf);
    snprintf(buf, sizeof(buf), "%03ds", st->secs);
    st->sdk->set_label_text(st->time_lbl, buf);
    if (st->won) {
        st->sdk->set_label_text(st->status_lbl, "KAZANDIN!");
    } else if (st->over) {
        st->sdk->set_label_text(st->status_lbl, "PATLADI!");
    } else if (st->flag_mode) {
        st->sdk->set_label_text(st->status_lbl, "MOD: BAYRAK");
    } else {
        st->sdk->set_label_text(st->status_lbl, "MOD: KAZ");
    }
    st->sdk->set_btn_color(st->flag_btn, st->flag_mode ? 0xD97706 : 0x334155);
}

static void render_cell(mine_t *st, int idx)
{
    void *btn = st->btns[idx];
    void *lbl = st->lbls[idx];
    if (st->state[idx] == 0) {
        if (st->over && !st->won && st->mine[idx]) {
            st->sdk->set_btn_color(btn, 0x7F1D1D);
            st->sdk->set_label_text(lbl, "*");
        } else {
            st->sdk->set_btn_color(btn, 0x2A2229);
            st->sdk->set_label_text(lbl, "");
        }
    } else if (st->state[idx] == 2) {
        st->sdk->set_btn_color(btn, 0x92400E);
        st->sdk->set_label_text(lbl, "F");
    } else {
        if (st->mine[idx]) {
            st->sdk->set_btn_color(btn, 0xDC2626);
            st->sdk->set_label_text(lbl, "X");
        } else {
            st->sdk->set_btn_color(btn, 0x141013);
            uint8_t n = st->adj[idx];
            if (n == 0) {
                st->sdk->set_label_text(lbl, "");
            } else {
                char t[4];
                t[0] = (char)('0' + n);
                t[1] = '\0';
                st->sdk->set_label_text(lbl, t);
                /* Highlight higher danger numbers with subtle tint */
                uint32_t bg = (n >= 4) ? 0x221426 : ((n == 3) ? 0x241316 : ((n == 2) ? 0x11221A : 0x121B28));
                st->sdk->set_btn_color(btn, bg);
                (void)num_color(n);
            }
        }
    }
}

static void render_all(mine_t *st)
{
    for (int i = 0; i < GRID_CELLS; i++) render_cell(st, i);
    update_hud(st);
}

static void place_mines(mine_t *st, int safe_idx)
{
    int sr = safe_idx / GRID_N, sc = safe_idx % GRID_N;
    memset(st->mine, 0, sizeof(st->mine));
    memset(st->adj, 0, sizeof(st->adj));

    int placed = 0;
    while (placed < MINE_CNT) {
        int idx = rand() % GRID_CELLS;
        if (st->mine[idx]) continue;
        int r = idx / GRID_N, c = idx % GRID_N;
        if (abs(r - sr) <= 1 && abs(c - sc) <= 1) continue;
        st->mine[idx] = 1;
        placed++;
    }

    for (int r = 0; r < GRID_N; r++) {
        for (int c = 0; c < GRID_N; c++) {
            int cnt = 0;
            for (int dr = -1; dr <= 1; dr++) {
                for (int dc = -1; dc <= 1; dc++) {
                    if (dr == 0 && dc == 0) continue;
                    int nr = r + dr, nc = c + dc;
                    if (nr >= 0 && nr < GRID_N && nc >= 0 && nc < GRID_N) {
                        if (st->mine[nr * GRID_N + nc]) cnt++;
                    }
                }
            }
            st->adj[r * GRID_N + c] = (uint8_t)cnt;
        }
    }
    st->placed = true;
}

static void reveal_cell(mine_t *st, int idx)
{
    int stack[GRID_CELLS];
    int sp = 0;
    stack[sp++] = idx;

    while (sp > 0) {
        int cur = stack[--sp];
        if (st->state[cur] != 0) continue;
        st->state[cur] = 1;
        st->opened++;
        if (st->adj[cur] == 0 && !st->mine[cur]) {
            int r = cur / GRID_N, c = cur % GRID_N;
            for (int dr = -1; dr <= 1; dr++) {
                for (int dc = -1; dc <= 1; dc++) {
                    if (dr == 0 && dc == 0) continue;
                    int nr = r + dr, nc = c + dc;
                    if (nr >= 0 && nr < GRID_N && nc >= 0 && nc < GRID_N) {
                        int nidx = nr * GRID_N + nc;
                        if (st->state[nidx] == 0 && !st->mine[nidx]) {
                            stack[sp++] = nidx;
                        }
                    }
                }
            }
        }
    }
}

static void reset_game(mine_t *st)
{
    memset(st->mine, 0, sizeof(st->mine));
    memset(st->adj, 0, sizeof(st->adj));
    memset(st->state, 0, sizeof(st->state));
    st->placed = false;
    st->flag_mode = false;
    st->over = false;
    st->won = false;
    st->flags = 0;
    st->opened = 0;
    st->secs = 0;
    render_all(st);
}

static void on_cell_click(void *ud)
{
    cell_ctx_t *cc = (cell_ctx_t *)ud;
    mine_t *st = cc->st;
    int idx = cc->idx;
    if (st->over) return;

    if (st->flag_mode) {
        if (st->state[idx] == 0) {
            st->state[idx] = 2;
            st->flags++;
        } else if (st->state[idx] == 2) {
            st->state[idx] = 0;
            st->flags--;
        }
        render_cell(st, idx);
        update_hud(st);
        return;
    }

    if (st->state[idx] != 0) return;

    if (!st->placed) place_mines(st, idx);

    if (st->mine[idx]) {
        st->state[idx] = 1;
        st->over = true;
        st->won = false;
        render_all(st);
        return;
    }

    reveal_cell(st, idx);
    if (st->opened >= GRID_CELLS - MINE_CNT) {
        st->over = true;
        st->won = true;
        for (int i = 0; i < GRID_CELLS; i++) {
            if (st->mine[i] && st->state[i] == 0) {
                st->state[i] = 2;
                st->flags++;
            }
        }
    }
    render_all(st);
}

static void on_flag_toggle(void *ud)
{
    mine_t *st = (mine_t *)ud;
    if (st->over) return;
    st->flag_mode = !st->flag_mode;
    update_hud(st);
}

static void on_new_game(void *ud)
{
    reset_game((mine_t *)ud);
}

static void on_timer(void *ud)
{
    mine_t *st = (mine_t *)ud;
    if (st->placed && !st->over && st->secs < 999) {
        st->secs++;
        update_hud(st);
    }
}

uint32_t hanos_plugin_abi(void) { return HANOS_ABI_VERSION; }

void hanos_plugin_key(void *state, uint32_t key)
{
    mine_t *st = (mine_t *)state;
    if (!st) return;
    if (key == 'r' || key == 'R') reset_game(st);
    else if (key == 'f' || key == 'F' || key == ' ') on_flag_toggle(st);
}

void *hanos_plugin_open(const hanos_sdk_t *sdk, void *body, void *win_ctx, const char *app_dir)
{
    (void)win_ctx;
    (void)app_dir;
    srand((unsigned int)time(NULL));

    mine_t *st = (mine_t *)calloc(1, sizeof(mine_t));
    if (!st) return NULL;
    st->sdk = sdk;

    sdk->set_flex_col(body, 6);
    sdk->set_pad(body, 6);
    sdk->set_scrollable(body, false);

    /* Top HUD */
    void *hud = sdk->make_panel(body, 326, 36, 0x161115, 8);
    sdk->set_flex_row(hud, 6);
    sdk->set_pad(hud, 4);
    sdk->set_scrollable(hud, false);

    st->mines_lbl = sdk->make_label(hud, "M: 10", 0xEF4444, 14);
    st->time_lbl  = sdk->make_label(hud, "000s", 0xF59E0B, 14);
    st->status_lbl = sdk->make_label(hud, "MOD: KAZ", 0x38BDF8, 12);
    st->flag_btn = sdk->make_btn(hud, "Bayrak", 0x334155, 68, 26);
    sdk->add_click_cb(st->flag_btn, on_flag_toggle, st);
    void *new_btn = sdk->make_btn(hud, "Yeni", 0xB91C1C, 54, 26);
    sdk->add_click_cb(new_btn, on_new_game, st);

    /* 9x9 Mine Grid */
    void *grid = sdk->make_panel(body, 326, 304, 0x0B080A, 8);
    sdk->set_flex_col(grid, 3);
    sdk->set_pad(grid, 6);
    sdk->set_scrollable(grid, false);

    for (int r = 0; r < GRID_N; r++) {
        void *row = sdk->make_panel(grid, 312, 30, 0x0B080A, 0);
        sdk->set_flex_row(row, 3);
        sdk->set_pad(row, 0);
        sdk->set_scrollable(row, false);
        for (int c = 0; c < GRID_N; c++) {
            int idx = r * GRID_N + c;
            void *b = sdk->make_btn(row, "", 0x2A2229, 32, 30);
            void *l = sdk->make_label(b, "", 0xF8FAFC, 14);
            st->btns[idx] = b;
            st->lbls[idx] = l;
            g_cell_ctx[idx].st = st;
            g_cell_ctx[idx].idx = idx;
            sdk->add_click_cb(b, on_cell_click, &g_cell_ctx[idx]);
        }
    }

    st->timer = sdk->create_timer(on_timer, 1000, st);
    reset_game(st);
    return st;
}

void hanos_plugin_close(void *state)
{
    mine_t *st = (mine_t *)state;
    if (!st) return;
    if (st->timer) st->sdk->delete_timer(st->timer);
    free(st);
}
