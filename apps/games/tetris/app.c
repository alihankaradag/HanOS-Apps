#include <fcntl.h>
#include <linux/joystick.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "hanos_sdk.h"

#define BW 10
#define BH 18

/* 7 classic tetrominoes x 4 rotations (4x4 bitmasks, MSB = (0,0)) */
static const uint16_t SHAPES[7][4] = {
    /* I */ {0x0F00, 0x2222, 0x00F0, 0x4444},
    /* O */ {0x6600, 0x6600, 0x6600, 0x6600},
    /* T */ {0x4E00, 0x4640, 0x0E40, 0x4C40},
    /* S */ {0x6C00, 0x4620, 0x06C0, 0x8C40},
    /* Z */ {0xC600, 0x2640, 0x0C60, 0x4C80},
    /* J */ {0x8E00, 0x6440, 0x0E20, 0x44C0},
    /* L */ {0x2E00, 0x4460, 0x0E80, 0xC440},
};

static const uint32_t PIECE_COL[8] = {
    0x151118, /* 0: empty cell */
    0x06B6D4, /* 1: I cyan */
    0xEAB308, /* 2: O gold */
    0xA855F7, /* 3: T purple */
    0x22C55E, /* 4: S emerald */
    0xEF4444, /* 5: Z crimson */
    0x3B82F6, /* 6: J blue */
    0xF97316, /* 7: L orange */
};
#define GHOST_COL 0x352B3D

typedef struct {
    const hanos_sdk_t *sdk;
    void *cells[BH * BW];
    void *next_cells[16];
    void *score_lbl;
    void *best_lbl;
    void *lvl_lbl;
    void *status_lbl;
    void *pause_btn;
    void *timer;

    uint8_t board[BH][BW];
    uint32_t rendered[BH * BW];

    int cur_type, cur_rot, cur_x, cur_y;
    int next_type;
    int score, best, lines, level;
    int tick_ms, fall_acc;
    bool paused, over;

    char best_path[192];
    int js_fd;
    int js_scan_div;
    int ax_latch, ay_latch;
} tetris_t;

static inline bool shape_bit(int type, int rot, int r, int c)
{
    uint16_t m = SHAPES[type][rot & 3];
    return ((m >> (15 - (r * 4 + c))) & 1) != 0;
}

static void save_best(tetris_t *st)
{
    FILE *f = fopen(st->best_path, "w");
    if (!f) return;
    fprintf(f, "%d\n", st->best);
    fclose(f);
}

static void load_best(tetris_t *st)
{
    FILE *f = fopen(st->best_path, "r");
    if (!f) return;
    int b = 0;
    if (fscanf(f, "%d", &b) == 1 && b > 0) st->best = b;
    fclose(f);
}

static bool collides(const tetris_t *st, int type, int rot, int px, int py)
{
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            if (!shape_bit(type, rot, r, c)) continue;
            int bx = px + c, by = py + r;
            if (bx < 0 || bx >= BW || by >= BH) return true;
            if (by >= 0 && st->board[by][bx] != 0) return true;
        }
    }
    return false;
}

static void render_next(tetris_t *st)
{
    uint32_t col = PIECE_COL[st->next_type + 1];
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            bool on = shape_bit(st->next_type, 0, r, c);
            st->sdk->set_btn_color(st->next_cells[r * 4 + c], on ? col : 0x151118);
        }
    }
}

static void render_all(tetris_t *st)
{
    uint32_t frame[BH * BW];
    for (int r = 0; r < BH; r++) {
        for (int c = 0; c < BW; c++) {
            frame[r * BW + c] = PIECE_COL[st->board[r][c] & 7];
        }
    }

    if (!st->over) {
        /* Ghost piece projection */
        int gy = st->cur_y;
        while (!collides(st, st->cur_type, st->cur_rot, st->cur_x, gy + 1)) gy++;
        if (gy > st->cur_y) {
            for (int r = 0; r < 4; r++) {
                for (int c = 0; c < 4; c++) {
                    if (!shape_bit(st->cur_type, st->cur_rot, r, c)) continue;
                    int bx = st->cur_x + c, by = gy + r;
                    if (by >= 0 && by < BH && bx >= 0 && bx < BW) frame[by * BW + bx] = GHOST_COL;
                }
            }
        }
        /* Active falling piece */
        uint32_t pcol = PIECE_COL[st->cur_type + 1];
        for (int r = 0; r < 4; r++) {
            for (int c = 0; c < 4; c++) {
                if (!shape_bit(st->cur_type, st->cur_rot, r, c)) continue;
                int bx = st->cur_x + c, by = st->cur_y + r;
                if (by >= 0 && by < BH && bx >= 0 && bx < BW) frame[by * BW + bx] = pcol;
            }
        }
    }

    /* Diff-update only changed cells for 0% idle CPU */
    for (int i = 0; i < BH * BW; i++) {
        if (frame[i] != st->rendered[i]) {
            st->rendered[i] = frame[i];
            st->sdk->set_btn_color(st->cells[i], frame[i]);
        }
    }

    char buf[48];
    snprintf(buf, sizeof(buf), "SKOR: %d", st->score);
    st->sdk->set_label_text(st->score_lbl, buf);
    snprintf(buf, sizeof(buf), "REKOR: %d", st->best);
    st->sdk->set_label_text(st->best_lbl, buf);
    snprintf(buf, sizeof(buf), "SVY:%d  STR:%d", st->level, st->lines);
    st->sdk->set_label_text(st->lvl_lbl, buf);

    if (st->over) st->sdk->set_label_text(st->status_lbl, "OYUN BITTI! (R)");
    else if (st->paused) st->sdk->set_label_text(st->status_lbl, "DURAKLATILDI");
    else st->sdk->set_label_text(st->status_lbl, "Ok/WASD | Space");
}

static void spawn_piece(tetris_t *st)
{
    st->cur_type = st->next_type;
    st->next_type = rand() % 7;
    st->cur_rot = 0;
    st->cur_x = 3;
    st->cur_y = 0;
    if (collides(st, st->cur_type, st->cur_rot, st->cur_x, st->cur_y)) {
        st->over = true;
    }
    render_next(st);
}

static void lock_and_clear(tetris_t *st)
{
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            if (!shape_bit(st->cur_type, st->cur_rot, r, c)) continue;
            int bx = st->cur_x + c, by = st->cur_y + r;
            if (by >= 0 && by < BH && bx >= 0 && bx < BW) {
                st->board[by][bx] = (uint8_t)(st->cur_type + 1);
            }
        }
    }

    int cleared = 0;
    for (int r = BH - 1; r >= 0; r--) {
        bool full = true;
        for (int c = 0; c < BW; c++) {
            if (st->board[r][c] == 0) { full = false; break; }
        }
        if (full) {
            cleared++;
            for (int y = r; y > 0; y--) memcpy(st->board[y], st->board[y - 1], BW);
            memset(st->board[0], 0, BW);
            r++;
        }
    }

    if (cleared > 0) {
        static const int pts[5] = {0, 100, 300, 500, 800};
        st->lines += cleared;
        st->score += pts[cleared < 5 ? cleared : 4] * st->level;
        st->level = 1 + (st->lines / 10);
        if (st->score > st->best) {
            st->best = st->score;
            save_best(st);
        }
    }
    spawn_piece(st);
}

static void reset_game(tetris_t *st)
{
    memset(st->board, 0, sizeof(st->board));
    memset(st->rendered, 0xFF, sizeof(st->rendered));
    st->score = 0;
    st->lines = 0;
    st->level = 1;
    st->fall_acc = 0;
    st->paused = false;
    st->over = false;
    st->next_type = rand() % 7;
    spawn_piece(st);
    render_all(st);
}

static void move_dx(tetris_t *st, int dx)
{
    if (st->over || st->paused) return;
    if (!collides(st, st->cur_type, st->cur_rot, st->cur_x + dx, st->cur_y)) {
        st->cur_x += dx;
        render_all(st);
    }
}

static void rotate_cw(tetris_t *st)
{
    if (st->over || st->paused) return;
    int nr = (st->cur_rot + 1) & 3;
    /* Simple wall-kick: 0, -1, +1, -2, +2 */
    static const int kicks[5] = {0, -1, 1, -2, 2};
    for (int i = 0; i < 5; i++) {
        if (!collides(st, st->cur_type, nr, st->cur_x + kicks[i], st->cur_y)) {
            st->cur_rot = nr;
            st->cur_x += kicks[i];
            render_all(st);
            return;
        }
    }
}

static void step_down(tetris_t *st, bool soft_pts)
{
    if (st->over || st->paused) return;
    if (!collides(st, st->cur_type, st->cur_rot, st->cur_x, st->cur_y + 1)) {
        st->cur_y++;
        if (soft_pts) {
            st->score += 1;
            if (st->score > st->best) { st->best = st->score; save_best(st); }
        }
    } else {
        lock_and_clear(st);
    }
    render_all(st);
}

static void hard_drop(tetris_t *st)
{
    if (st->over || st->paused) return;
    int dropped = 0;
    while (!collides(st, st->cur_type, st->cur_rot, st->cur_x, st->cur_y + 1)) {
        st->cur_y++;
        dropped++;
    }
    st->score += dropped * 2;
    if (st->score > st->best) { st->best = st->score; save_best(st); }
    lock_and_clear(st);
    st->fall_acc = 0;
    render_all(st);
}

static void toggle_pause(tetris_t *st)
{
    if (st->over) return;
    st->paused = !st->paused;
    render_all(st);
}

/* Button callbacks */
static void on_left_cb(void *ud)  { move_dx((tetris_t *)ud, -1); }
static void on_right_cb(void *ud) { move_dx((tetris_t *)ud,  1); }
static void on_rot_cb(void *ud)   { rotate_cw((tetris_t *)ud); }
static void on_down_cb(void *ud)  { step_down((tetris_t *)ud, true); }
static void on_drop_cb(void *ud)  { hard_drop((tetris_t *)ud); }
static void on_pause_cb(void *ud) { toggle_pause((tetris_t *)ud); }
static void on_new_cb(void *ud)   { reset_game((tetris_t *)ud); }

static void poll_gamepad(tetris_t *st)
{
    if (st->js_fd < 0) {
        if (++st->js_scan_div >= 25) {
            st->js_scan_div = 0;
            st->js_fd = open("/dev/input/js0", O_RDONLY | O_NONBLOCK);
        }
        return;
    }
    struct js_event ev;
    while (read(st->js_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
        uint8_t t = ev.type & ~JS_EVENT_INIT;
        if (t == JS_EVENT_AXIS) {
            if (ev.number == 0 || ev.number == 6) {
                if (ev.value < -15000 && st->ax_latch != -1) { st->ax_latch = -1; move_dx(st, -1); }
                else if (ev.value > 15000 && st->ax_latch != 1) { st->ax_latch = 1; move_dx(st, 1); }
                else if (ev.value > -7000 && ev.value < 7000) st->ax_latch = 0;
            } else if (ev.number == 1 || ev.number == 7) {
                if (ev.value < -15000 && st->ay_latch != -1) { st->ay_latch = -1; rotate_cw(st); }
                else if (ev.value > 15000 && st->ay_latch != 1) { st->ay_latch = 1; step_down(st, true); }
                else if (ev.value > -7000 && ev.value < 7000) st->ay_latch = 0;
            }
        } else if (t == JS_EVENT_BUTTON && ev.value == 1) {
            if (ev.number == 0) rotate_cw(st);
            else if (ev.number == 1 || ev.number == 2) hard_drop(st);
            else if (ev.number == 7) toggle_pause(st);
            else if (ev.number == 6) reset_game(st);
        }
    }
}

static void on_tick(void *ud)
{
    tetris_t *st = (tetris_t *)ud;
    poll_gamepad(st);
    if (st->over || st->paused) return;

    int drop_period = 620 - (st->level - 1) * 55;
    if (drop_period < 110) drop_period = 110;
    st->fall_acc += st->tick_ms;
    if (st->fall_acc >= drop_period) {
        st->fall_acc = 0;
        step_down(st, false);
    }
}

uint32_t hanos_plugin_abi(void) { return HANOS_ABI_VERSION; }

void hanos_plugin_key(void *state, uint32_t key)
{
    tetris_t *st = (tetris_t *)state;
    if (!st) return;
    if (key == 0x1003 || key == 'a' || key == 'A')       move_dx(st, -1);
    else if (key == 0x1004 || key == 'd' || key == 'D')  move_dx(st,  1);
    else if (key == 0x1001 || key == 'w' || key == 'W')  rotate_cw(st);
    else if (key == 0x1002 || key == 's' || key == 'S')  step_down(st, true);
    else if (key == ' ' || key == '\r' || key == '\n')   hard_drop(st);
    else if (key == 'p' || key == 'P')                   toggle_pause(st);
    else if (key == 'r' || key == 'R')                   reset_game(st);
}

void *hanos_plugin_open(const hanos_sdk_t *sdk, void *body, void *win_ctx, const char *app_dir)
{
    (void)win_ctx;
    tetris_t *st = (tetris_t *)calloc(1, sizeof(tetris_t));
    if (!st) return NULL;
    st->sdk = sdk;
    st->js_fd = -1;
    st->tick_ms = 55;
    snprintf(st->best_path, sizeof(st->best_path), "%s/best.cfg",
             (app_dir && app_dir[0]) ? app_dir : "/root/HanOS");
    srand((unsigned int)time(NULL) ^ (unsigned int)(uintptr_t)st);
    load_best(st);

    sdk->set_flex_row(body, 8);
    sdk->set_scrollable(body, false);

    /* Left: 10x18 Board (16px cells + 1px gap = 179 x 315) */
    void *board = sdk->make_panel(body, 180, 326, 0x0A080C, 8);
    sdk->set_pad(board, 4);
    sdk->set_flex_col(board, 1);
    for (int r = 0; r < BH; r++) {
        void *row = sdk->make_panel(board, 170, 16, 0xFFFFFFFFU, 0);
        sdk->set_pad(row, 0);
        sdk->set_flex_row(row, 1);
        for (int c = 0; c < BW; c++) {
            void *cell = sdk->make_panel(row, 16, 16, 0x151118, 3);
            sdk->set_pad(cell, 0);
            st->cells[r * BW + c] = cell;
        }
    }

    /* Right: HUD + Next + Touch Controls */
    void *side = sdk->make_panel(body, 152, 326, 0x0C090F, 8);
    sdk->set_pad(side, 6);
    sdk->set_flex_col(side, 6);

    st->score_lbl = sdk->make_label(side, "SKOR: 0", 0xF8FAFC, 14);
    st->best_lbl  = sdk->make_label(side, "REKOR: 0", 0xF59E0B, 12);
    st->lvl_lbl   = sdk->make_label(side, "SVY:1  STR:0", 0x94A3B8, 12);

    /* Next Piece 4x4 Preview */
    void *nwrap = sdk->make_panel(side, 138, 76, 0x120E16, 6);
    sdk->set_pad(nwrap, 4);
    sdk->set_flex_col(nwrap, 2);
    sdk->make_label(nwrap, "SONRAKI", 0xA78BFA, 10);
    void *ngrid = sdk->make_panel(nwrap, 68, 56, 0x0A080C, 4);
    sdk->set_pad(ngrid, 2);
    sdk->set_flex_col(ngrid, 1);
    for (int r = 0; r < 4; r++) {
        void *nr = sdk->make_panel(ngrid, 62, 12, 0xFFFFFFFFU, 0);
        sdk->set_pad(nr, 0);
        sdk->set_flex_row(nr, 1);
        for (int c = 0; c < 4; c++) {
            void *nc = sdk->make_panel(nr, 12, 12, 0x151118, 2);
            sdk->set_pad(nc, 0);
            st->next_cells[r * 4 + c] = nc;
        }
    }

    /* Touch D-Pad Row 1: <  DON  > */
    void *r1 = sdk->make_panel(side, 138, 36, 0xFFFFFFFFU, 0);
    sdk->set_pad(r1, 0);
    sdk->set_flex_row(r1, 4);
    void *bl = sdk->make_btn(r1, "<",   0x261F28, 42, 34); sdk->add_click_cb(bl, on_left_cb, st);
    void *bo = sdk->make_btn(r1, "DON", 0x7C3AED, 46, 34); sdk->add_click_cb(bo, on_rot_cb,  st);
    void *br = sdk->make_btn(r1, ">",   0x261F28, 42, 34); sdk->add_click_cb(br, on_right_cb, st);

    /* Touch D-Pad Row 2: IN  DUS! */
    void *r2 = sdk->make_panel(side, 138, 36, 0xFFFFFFFFU, 0);
    sdk->set_pad(r2, 0);
    sdk->set_flex_row(r2, 4);
    void *bd = sdk->make_btn(r2, "v IN", 0xB45309, 64, 34); sdk->add_click_cb(bd, on_down_cb, st);
    void *bh = sdk->make_btn(r2, "DUS!", 0xDC2626, 68, 34); sdk->add_click_cb(bh, on_drop_cb, st);

    /* Action Row: Dur / Yeni */
    void *r3 = sdk->make_panel(side, 138, 30, 0xFFFFFFFFU, 0);
    sdk->set_pad(r3, 0);
    sdk->set_flex_row(r3, 4);
    st->pause_btn = sdk->make_btn(r3, "Dur",  0x334155, 64, 28); sdk->add_click_cb(st->pause_btn, on_pause_cb, st);
    void *bn      = sdk->make_btn(r3, "Yeni", 0x991B1B, 68, 28); sdk->add_click_cb(bn, on_new_cb, st);

    st->status_lbl = sdk->make_label(side, "Ok/WASD | Space", 0x9CA3AF, 11);

    st->js_fd = open("/dev/input/js0", O_RDONLY | O_NONBLOCK);
    reset_game(st);
    st->timer = sdk->create_timer(on_tick, (uint32_t)st->tick_ms, st);
    return st;
}

void hanos_plugin_close(void *state)
{
    tetris_t *st = (tetris_t *)state;
    if (!st) return;
    if (st->timer) st->sdk->delete_timer(st->timer);
    if (st->js_fd >= 0) close(st->js_fd);
    free(st);
}
