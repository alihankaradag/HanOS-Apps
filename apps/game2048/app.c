#include <fcntl.h>
#include <linux/joystick.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "../../sdk/hanos_sdk.h"

#define G_UP    0
#define G_DOWN  1
#define G_LEFT  2
#define G_RIGHT 3

typedef struct {
    const hanos_sdk_t *sdk;
    void *tile_panels[16];
    void *tile_lbls[16];
    void *score_lbl;
    void *best_lbl;
    void *status_lbl;
    void *timer;

    int grid[16];
    int prev_grid[16];
    int score;
    int prev_score;
    int best;
    bool can_undo;
    bool won;
    bool over;

    char best_path[192];
    int js_fd;
    int js_scan_div;
    int axis_x_latch;
    int axis_y_latch;
} g2048_t;

typedef struct {
    g2048_t *st;
    int dir;
} dir_arg_t;

static dir_arg_t g_dir_args[4];

static uint32_t tile_color(int v)
{
    switch (v) {
        case 0:    return 0x1A151C;
        case 2:    return 0x2563EB; /* Vivid Blue */
        case 4:    return 0x0D9488; /* Teal */
        case 8:    return 0xD97706; /* Amber */
        case 16:   return 0xEA580C; /* Bright Orange */
        case 32:   return 0xE11D48; /* Rose Red */
        case 64:   return 0xDC2626; /* Crimson */
        case 128:  return 0xCA8A04; /* Rich Gold */
        case 256:  return 0x65A30D; /* Lime Green */
        case 512:  return 0x059669; /* Emerald */
        case 1024: return 0x0284C7; /* Ocean Sky */
        default:   return 0x9333EA; /* Royal Purple 2048+ */
    }
}

static void save_best(g2048_t *st)
{
    FILE *f = fopen(st->best_path, "w");
    if (!f) return;
    fprintf(f, "%d\n", st->best);
    fclose(f);
}

static void load_best(g2048_t *st)
{
    FILE *f = fopen(st->best_path, "r");
    if (!f) return;
    int b = 0;
    if (fscanf(f, "%d", &b) == 1 && b > 0) st->best = b;
    fclose(f);
}

static void spawn_tile(g2048_t *st)
{
    int empty[16];
    int n = 0;
    for (int i = 0; i < 16; i++) {
        if (st->grid[i] == 0) empty[n++] = i;
    }
    if (n == 0) return;
    int idx = empty[rand() % n];
    st->grid[idx] = ((rand() % 10) == 0) ? 4 : 2;
}

static bool has_moves(const int *g)
{
    for (int i = 0; i < 16; i++) {
        if (g[i] == 0) return true;
        int r = i / 4, c = i % 4;
        if (c < 3 && g[i] == g[i + 1]) return true;
        if (r < 3 && g[i] == g[i + 4]) return true;
    }
    return false;
}

static void render_ui(g2048_t *st)
{
    char buf[32];
    for (int i = 0; i < 16; i++) {
        int v = st->grid[i];
        st->sdk->set_btn_color(st->tile_panels[i], tile_color(v));
        if (v > 0) {
            snprintf(buf, sizeof(buf), "%d", v);
            st->sdk->set_label_text(st->tile_lbls[i], buf);
        } else {
            st->sdk->set_label_text(st->tile_lbls[i], "");
        }
    }
    snprintf(buf, sizeof(buf), "SKOR: %d", st->score);
    st->sdk->set_label_text(st->score_lbl, buf);
    snprintf(buf, sizeof(buf), "REKOR: %d", st->best);
    st->sdk->set_label_text(st->best_lbl, buf);

    if (st->over) {
        st->sdk->set_label_text(st->status_lbl, "OYUN BITTI! Yeni oyun icin 'Yeni' / R");
    } else if (st->won) {
        st->sdk->set_label_text(st->status_lbl, "2048 KAZANDIN! Devam edebilirsin");
    } else if (st->js_fd >= 0) {
        st->sdk->set_label_text(st->status_lbl, "Gamepad Bagli  |  Kaydir / Ok / WASD");
    } else {
        st->sdk->set_label_text(st->status_lbl, "Kaydir  |  Ok / WASD  |  Gamepad");
    }
}

static bool slide_line(int line[4], int *add_score, bool *hit2048)
{
    int tmp[4] = {0, 0, 0, 0};
    int k = 0;
    for (int i = 0; i < 4; i++) {
        if (line[i] != 0) tmp[k++] = line[i];
    }
    int out[4] = {0, 0, 0, 0};
    int o = 0;
    for (int i = 0; i < k; i++) {
        if (i + 1 < k && tmp[i] == tmp[i + 1]) {
            int merged = tmp[i] * 2;
            out[o++] = merged;
            *add_score += merged;
            if (merged >= 2048) *hit2048 = true;
            i++;
        } else {
            out[o++] = tmp[i];
        }
    }
    bool changed = false;
    for (int i = 0; i < 4; i++) {
        if (line[i] != out[i]) changed = true;
        line[i] = out[i];
    }
    return changed;
}

static void do_move(g2048_t *st, int dir)
{
    if (st->over) return;
    int backup[16];
    memcpy(backup, st->grid, sizeof(backup));
    int old_score = st->score;

    bool moved = false;
    int add = 0;
    bool hit2048 = false;

    for (int i = 0; i < 4; i++) {
        int line[4];
        for (int j = 0; j < 4; j++) {
            int idx = 0;
            if (dir == G_LEFT)       idx = i * 4 + j;
            else if (dir == G_RIGHT) idx = i * 4 + (3 - j);
            else if (dir == G_UP)    idx = j * 4 + i;
            else                     idx = (3 - j) * 4 + i;
            line[j] = st->grid[idx];
        }
        if (slide_line(line, &add, &hit2048)) moved = true;
        for (int j = 0; j < 4; j++) {
            int idx = 0;
            if (dir == G_LEFT)       idx = i * 4 + j;
            else if (dir == G_RIGHT) idx = i * 4 + (3 - j);
            else if (dir == G_UP)    idx = j * 4 + i;
            else                     idx = (3 - j) * 4 + i;
            st->grid[idx] = line[j];
        }
    }

    if (!moved) return;

    memcpy(st->prev_grid, backup, sizeof(backup));
    st->prev_score = old_score;
    st->can_undo = true;
    st->score += add;
    if (hit2048) st->won = true;
    if (st->score > st->best) {
        st->best = st->score;
        save_best(st);
    }
    spawn_tile(st);
    if (!has_moves(st->grid)) st->over = true;
    render_ui(st);
}

static void reset_game(g2048_t *st)
{
    memset(st->grid, 0, sizeof(st->grid));
    st->score = 0;
    st->can_undo = false;
    st->won = false;
    st->over = false;
    spawn_tile(st);
    spawn_tile(st);
    render_ui(st);
}

static void undo_game(g2048_t *st)
{
    if (!st->can_undo) return;
    memcpy(st->grid, st->prev_grid, sizeof(st->grid));
    st->score = st->prev_score;
    st->can_undo = false;
    st->over = false;
    render_ui(st);
}

static void on_dir_click(void *ud)
{
    dir_arg_t *da = (dir_arg_t *)ud;
    do_move(da->st, da->dir);
}

static void on_new_click(void *ud)  { reset_game((g2048_t *)ud); }
static void on_undo_click(void *ud) { undo_game((g2048_t *)ud); }

static void try_open_gamepad(g2048_t *st)
{
    if (st->js_fd >= 0) return;
    for (int i = 0; i < 2; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/input/js%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd >= 0) {
            st->js_fd = fd;
            render_ui(st);
            return;
        }
    }
}

static void on_poll_timer(void *ud)
{
    g2048_t *st = (g2048_t *)ud;
    if (st->js_fd < 0) {
        if (++st->js_scan_div >= 25) {
            st->js_scan_div = 0;
            try_open_gamepad(st);
        }
        return;
    }

    struct js_event ev;
    for (int n = 0; n < 16; n++) {
        ssize_t r = read(st->js_fd, &ev, sizeof(ev));
        if (r != (ssize_t)sizeof(ev)) {
            if (r == 0) {
                close(st->js_fd);
                st->js_fd = -1;
                render_ui(st);
            }
            break;
        }
        uint8_t type = ev.type & ~JS_EVENT_INIT;
        if (type == JS_EVENT_AXIS) {
            /* Standard Left Stick (0,1) + D-Pad Hat (6,7) */
            if (ev.number == 0 || ev.number == 6) {
                if (ev.value < -16000 && st->axis_x_latch != -1) {
                    st->axis_x_latch = -1;
                    do_move(st, G_LEFT);
                } else if (ev.value > 16000 && st->axis_x_latch != 1) {
                    st->axis_x_latch = 1;
                    do_move(st, G_RIGHT);
                } else if (ev.value > -8000 && ev.value < 8000) {
                    st->axis_x_latch = 0;
                }
            } else if (ev.number == 1 || ev.number == 7) {
                if (ev.value < -16000 && st->axis_y_latch != -1) {
                    st->axis_y_latch = -1;
                    do_move(st, G_UP);
                } else if (ev.value > 16000 && st->axis_y_latch != 1) {
                    st->axis_y_latch = 1;
                    do_move(st, G_DOWN);
                } else if (ev.value > -8000 && ev.value < 8000) {
                    st->axis_y_latch = 0;
                }
            }
        } else if (type == JS_EVENT_BUTTON && ev.value == 1) {
            if (ev.number == 1 || ev.number == 6) undo_game(st);       /* B / Back */
            else if (ev.number == 3 || ev.number == 7) reset_game(st); /* Y / Start */
        }
    }
}

uint32_t hanos_plugin_abi(void) { return HANOS_ABI_VERSION; }

void hanos_plugin_key(void *state, uint32_t key)
{
    g2048_t *st = (g2048_t *)state;
    if (!st) return;
    if (key == 0x1001 || key == 'w' || key == 'W')      do_move(st, G_UP);
    else if (key == 0x1002 || key == 's' || key == 'S') do_move(st, G_DOWN);
    else if (key == 0x1003 || key == 'a' || key == 'A') do_move(st, G_LEFT);
    else if (key == 0x1004 || key == 'd' || key == 'D') do_move(st, G_RIGHT);
    else if (key == 'u' || key == 'U' || key == '\b')   undo_game(st);
    else if (key == 'r' || key == 'R')                  reset_game(st);
}

void *hanos_plugin_open(const hanos_sdk_t *sdk, void *body, void *win_ctx, const char *app_dir)
{
    (void)win_ctx;
    g2048_t *st = (g2048_t *)calloc(1, sizeof(g2048_t));
    if (!st) return NULL;
    st->sdk = sdk;
    st->js_fd = -1;
    snprintf(st->best_path, sizeof(st->best_path), "%s/best.cfg",
             (app_dir && app_dir[0]) ? app_dir : "/root/HanOS");
    srand((unsigned int)time(NULL) ^ (unsigned int)(uintptr_t)st);
    load_best(st);

    sdk->set_flex_col(body, 6);
    sdk->set_scrollable(body, false);

    /* Top HUD: Score + Best + Undo + New */
    void *top = sdk->make_panel(body, -100, 34, 0x0C090D, 8);
    sdk->set_pad(top, 4);
    sdk->set_flex_row(top, 6);
    st->score_lbl = sdk->make_label(top, "SKOR: 0", 0xF8FAFC, 12);
    st->best_lbl  = sdk->make_label(top, "REKOR: 0", 0xF59E0B, 12);
    void *bu = sdk->make_btn(top, "Geri", 0x261F28, 48, 24);
    sdk->add_click_cb(bu, on_undo_click, st);
    void *bn = sdk->make_btn(top, "Yeni", 0x991B1B, 48, 24);
    sdk->add_click_cb(bn, on_new_click, st);

    /* 4x4 Board */
    void *board = sdk->make_panel(body, 294, 224, 0x0C090D, 10);
    sdk->set_pad(board, 6);
    sdk->set_flex_col(board, 6);
    for (int r = 0; r < 4; r++) {
        void *row = sdk->make_panel(board, -100, 48, 0xFFFFFFFFU, 0);
        sdk->set_pad(row, 0);
        sdk->set_flex_row(row, 6);
        for (int c = 0; c < 4; c++) {
            void *tp = sdk->make_panel(row, 66, 48, 0x1A151C, 8);
            sdk->set_pad(tp, 0);
            sdk->set_flex_col(tp, 0);
            void *tl = sdk->make_label(tp, "", 0xF8FAFC, 18);
            sdk->set_size(tl, -100, 24);
            sdk->set_text_align(tl, 1);
            st->tile_panels[r * 4 + c] = tp;
            st->tile_lbls[r * 4 + c] = tl;
        }
    }

    /* Tactile D-Pad row for instant touch & mouse play */
    void *ctrl = sdk->make_panel(body, -100, 36, 0xFFFFFFFFU, 0);
    sdk->set_pad(ctrl, 0);
    sdk->set_flex_row(ctrl, 8);
    static const struct { const char *lbl; int dir; uint32_t col; } db[4] = {
        {"< SOL",   G_LEFT,  0x261F28},
        {"^ YUK",   G_UP,    0xB45309},
        {"v ASG",   G_DOWN,  0xB45309},
        {"SAG >",   G_RIGHT, 0x261F28},
    };
    for (int i = 0; i < 4; i++) {
        g_dir_args[i].st = st;
        g_dir_args[i].dir = db[i].dir;
        void *b = sdk->make_btn(ctrl, db[i].lbl, db[i].col, 68, 34);
        sdk->add_click_cb(b, on_dir_click, &g_dir_args[i]);
    }

    st->status_lbl = sdk->make_label(body, "Dokunmatik  |  Ok / WASD  |  Gamepad", 0x9CA3AF, 12);
    sdk->set_size(st->status_lbl, -100, 16);
    sdk->set_text_align(st->status_lbl, 1);

    try_open_gamepad(st);
    reset_game(st);
    st->timer = sdk->create_timer(on_poll_timer, 60, st);
    return st;
}

void hanos_plugin_close(void *state)
{
    g2048_t *st = (g2048_t *)state;
    if (!st) return;
    if (st->timer) st->sdk->delete_timer(st->timer);
    if (st->js_fd >= 0) close(st->js_fd);
    free(st);
}
