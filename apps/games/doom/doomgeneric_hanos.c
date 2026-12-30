#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <linux/joystick.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

/* Preserve Linux evdev keycodes before doomkeys.h redefines KEY_ENTER/TAB/BACKSPACE */
enum {
    EV_KEY_ENTER     = KEY_ENTER,
    EV_KEY_KPENTER   = KEY_KPENTER,
    EV_KEY_TAB       = KEY_TAB,
    EV_KEY_BACKSPACE = KEY_BACKSPACE,
};

#include "d_event.h"
#include "doomgeneric.h"
#include "doomkeys.h"
#include "i_sound.h"

#define FB_W 800
#define FB_H 480
#define VIEW_X 80
#define VIEW_Y 0
#define VIEW_W 640
#define VIEW_H 480
#define BAR_Y  480
static int g_doom_y_lut[VIEW_H];

static int       g_fb_fd = -1;
static uint16_t *g_fb = NULL;
static int       g_fb_stride_px = FB_W;
static size_t    g_fb_size = 0;

/* ESP32-S31 PPA SRM hardware scaler (/dev/hanos_ppa) -> true 800x475 fullscreen! */
#define HANOS_PPA_MAGIC 'H'
struct hanos_ppa_info {
    uint32_t ppa_date, fb_phys, fb_w, fb_h, buf_size, buf_phys;
};
struct hanos_ppa_srm_req {
    uint16_t src_w, src_h, src_stride_px, dst_x, dst_y, scale_x_q4, scale_y_q4, flags;
    uint32_t src_offset_bytes, elapsed_us;
};
#define HANOS_PPA_IOC_INFO   _IOR(HANOS_PPA_MAGIC, 1, struct hanos_ppa_info)
#define HANOS_PPA_IOC_SRM_FB _IOWR(HANOS_PPA_MAGIC, 4, struct hanos_ppa_srm_req)

static int       g_ppa_fd = -1;
static uint16_t *g_ppa_stage = NULL;
static size_t    g_ppa_stage_sz = 0;
static bool      g_ppa_srm_ok = false;

static int       g_touch_fd = -1;
static int       g_abs_max_x = FB_W - 1;
static int       g_abs_max_y = FB_H - 1;
static int       g_tx = 0, g_ty = 0;
static bool      g_tdown = false;

static int       g_kbd_fds[4] = {-1, -1, -1, -1};
static int       g_kbd_ev[4]  = {-1, -1, -1, -1};
static int       g_mouse_fds[4] = {-1, -1, -1, -1};
static int       g_mouse_ev[4]  = {-1, -1, -1, -1};
static int       g_mouse_btns = 0;
static int       g_js_fd = -1;
static uint64_t  g_t0_ms = 0;
static uint64_t  g_last_scan_ms = 0;

/* Key event FIFO for DG_GetKey */
#define KEYQ_SZ 64
static struct { int pressed; unsigned char key; } g_keyq[KEYQ_SZ];
static int g_kq_h = 0, g_kq_t = 0;

static void push_doom_key(int pressed, unsigned char key)
{
    if (!key) return;
    int nxt = (g_kq_h + 1) % KEYQ_SZ;
    if (nxt != g_kq_t) {
        g_keyq[g_kq_h].pressed = pressed;
        g_keyq[g_kq_h].key = key;
        g_kq_h = nxt;
    }
}

typedef struct {
    int x1, y1, x2, y2;
    const char *label;
    uint16_t bg;
    uint16_t border;
    unsigned char key;
    bool is_exit;
} touch_btn_t;

static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

static const touch_btn_t g_tbtns[8] = {
    { 14, BAR_Y + 4, 100, BAR_Y + 60, "<",    0x2104, 0x630C, KEY_LEFTARROW,  false},
    {108, BAR_Y + 4, 194, BAR_Y + 60, "^",    0x2104, 0x630C, KEY_UPARROW,    false},
    {202, BAR_Y + 4, 288, BAR_Y + 60, "v",    0x2104, 0x630C, KEY_DOWNARROW,  false},
    {296, BAR_Y + 4, 382, BAR_Y + 60, ">",    0x2104, 0x630C, KEY_RIGHTARROW, false},
    {404, BAR_Y + 4, 514, BAR_Y + 60, "FIRE", 0xB800, 0xF986, KEY_FIRE,       false},
    {522, BAR_Y + 4, 608, BAR_Y + 60, "USE",  0xB300, 0xFD20, KEY_USE,        false},
    {616, BAR_Y + 4, 700, BAR_Y + 60, "OK",   0x19E5, 0x4B8F, KEY_ENTER,      false},
    {708, BAR_Y + 4, 786, BAR_Y + 60, "EXIT", 0x6000, 0xD800, 0,              true },
};
static int g_active_tbtn = -1;

static const uint8_t *glyph5x7(char c)
{
    static const uint8_t sp[7] = {0,0,0,0,0,0,0};
    static const uint8_t lt[7] = {0x02,0x04,0x08,0x10,0x08,0x04,0x02};
    static const uint8_t gt[7] = {0x08,0x04,0x02,0x01,0x02,0x04,0x08};
    static const uint8_t up[7] = {0x04,0x0E,0x15,0x04,0x04,0x04,0x04};
    static const uint8_t dn[7] = {0x04,0x04,0x04,0x04,0x15,0x0E,0x04};
    static const uint8_t cF[7] = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10};
    static const uint8_t cI[7] = {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E};
    static const uint8_t cR[7] = {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11};
    static const uint8_t cE[7] = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F};
    static const uint8_t cU[7] = {0x11,0x11,0x11,0x11,0x11,0x11,0x0E};
    static const uint8_t cS[7] = {0x0E,0x11,0x10,0x0E,0x01,0x11,0x0E};
    static const uint8_t cO[7] = {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E};
    static const uint8_t cK[7] = {0x11,0x12,0x14,0x18,0x14,0x12,0x11};
    static const uint8_t cX[7] = {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11};
    static const uint8_t cT[7] = {0x1F,0x04,0x04,0x04,0x04,0x04,0x04};
    switch (c) {
        case '<': return lt; case '>': return gt; case '^': return up; case 'v': return dn;
        case 'F': return cF; case 'I': return cI; case 'R': return cR; case 'E': return cE;
        case 'U': return cU; case 'S': return cS; case 'O': return cO; case 'K': return cK;
        case 'X': return cX; case 'T': return cT; default: return sp;
    }
}

static void fb_fill_rect(int x1, int y1, int x2, int y2, uint16_t col)
{
    if (!g_fb) return;
    if (x1 < 0) x1 = 0; if (y1 < 0) y1 = 0;
    if (x2 >= FB_W) x2 = FB_W - 1; if (y2 >= FB_H) y2 = FB_H - 1;
    for (int y = y1; y <= y2; y++) {
        uint16_t *row = g_fb + y * g_fb_stride_px;
        for (int x = x1; x <= x2; x++) row[x] = col;
    }
}

static void fb_draw_text_2x(int cx, int cy, const char *s, uint16_t col)
{
    int n = (int)strlen(s);
    int total_w = n * 12 - 2;
    int x0 = cx - total_w / 2;
    int y0 = cy - 7;
    for (int i = 0; i < n; i++) {
        const uint8_t *g = glyph5x7(s[i]);
        for (int r = 0; r < 7; r++) {
            for (int c = 0; c < 5; c++) {
                if ((g[r] >> (4 - c)) & 1) {
                    fb_fill_rect(x0 + i * 12 + c * 2, y0 + r * 2,
                                 x0 + i * 12 + c * 2 + 1, y0 + r * 2 + 1, col);
                }
            }
        }
    }
}

static void draw_touch_bar(int hi_idx)
{
    for (int i = 0; i < 8; i++) {
        const touch_btn_t *b = &g_tbtns[i];
        uint16_t bg = (i == hi_idx) ? b->border : b->bg;
        fb_fill_rect(b->x1, b->y1, b->x2, b->y2, b->border);
        fb_fill_rect(b->x1 + 2, b->y1 + 2, b->x2 - 2, b->y2 - 2, bg);
        fb_draw_text_2x((b->x1 + b->x2) / 2, (b->y1 + b->y2) / 2, b->label, 0xFFFF);
    }
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static unsigned char map_linux_key(uint16_t code)
{
    switch (code) {
        case EV_KEY_ENTER: case EV_KEY_KPENTER: return KEY_ENTER;
        case KEY_ESC:       return KEY_ESCAPE;
        case KEY_LEFT:  case KEY_A: return KEY_LEFTARROW;
        case KEY_RIGHT: case KEY_D: return KEY_RIGHTARROW;
        case KEY_UP:    case KEY_W: return KEY_UPARROW;
        case KEY_DOWN:  case KEY_S: return KEY_DOWNARROW;
        case KEY_LEFTCTRL: case KEY_RIGHTCTRL: case KEY_F: return KEY_FIRE;
        case KEY_SPACE: case KEY_E: return KEY_USE;
        case KEY_LEFTSHIFT: case KEY_RIGHTSHIFT: return KEY_RSHIFT;
        case KEY_LEFTALT:   case KEY_RIGHTALT:   return KEY_RALT;
        case EV_KEY_TAB:       return KEY_TAB;
        case EV_KEY_BACKSPACE: return KEY_BACKSPACE;
        case KEY_Y: return 'y'; case KEY_N: return 'n'; case KEY_Q: return 'q';
        case KEY_1: return '1'; case KEY_2: return '2'; case KEY_3: return '3';
        case KEY_4: return '4'; case KEY_5: return '5'; case KEY_6: return '6';
        case KEY_7: return '7';
        default: return 0;
    }
}

static bool test_bit_ul(const unsigned long *arr, int bit)
{
    return (arr[bit / (8 * sizeof(unsigned long))] & (1UL << (bit % (8 * sizeof(unsigned long))))) != 0;
}

static void clean_exit(void)
{
    I_ShutdownSound();
    _exit(0);
}

static void poll_inputs(void)
{
    /* 1. Goodix GT1158 Touchscreen */
    if (g_touch_fd >= 0) {
        struct input_event ev;
        bool changed = false;
        while (read(g_touch_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == EV_ABS) {
                if (ev.code == ABS_X || ev.code == ABS_MT_POSITION_X) {
                    g_tx = (g_abs_max_x > 0) ? (ev.value * (FB_W - 1)) / g_abs_max_x : ev.value;
                    changed = true;
                } else if (ev.code == ABS_Y || ev.code == ABS_MT_POSITION_Y) {
                    g_ty = (g_abs_max_y > 0) ? (ev.value * (FB_H - 1)) / g_abs_max_y : ev.value;
                    changed = true;
                } else if (ev.code == ABS_MT_TRACKING_ID) {
                    g_tdown = (ev.value >= 0);
                    changed = true;
                }
            } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
                g_tdown = (ev.value != 0);
                changed = true;
            }
        }
        if (changed && g_tdown) {
            /* Clean Fullscreen mode: no bottom touch bar; double-tap top-right corner exits if no keyboard */
            if (g_tx >= FB_W - 72 && g_ty <= 64) {
                static uint64_t last_exit_tap = 0;
                uint64_t now = now_ms();
                if (last_exit_tap && (now - last_exit_tap) < 500ULL) clean_exit();
                last_exit_tap = now;
            }
        }
    }

    /* Live BT/USB Hotplug rescan every 1.2s (catches Pebble K380s / BT gamepad reconnects) */
    uint64_t t_now = now_ms();
    if (g_last_scan_ms == 0 || (t_now - g_last_scan_ms) >= 1200ULL) {
        g_last_scan_ms = t_now;
        for (int idx = 1; idx <= 15; idx++) {
            bool already = false;
            for (int k = 0; k < 4; k++) {
                if ((g_kbd_fds[k] >= 0 && g_kbd_ev[k] == idx) ||
                    (g_mouse_fds[k] >= 0 && g_mouse_ev[k] == idx)) { already = true; break; }
            }
            if (already) continue;
            char p[32];
            snprintf(p, sizeof(p), "/dev/input/event%d", idx);
            int fd = open(p, O_RDONLY | O_NONBLOCK);
            if (fd < 0) continue;
            unsigned long evb[2] = {0}, relb[2] = {0};
            unsigned long kb[(KEY_MAX / (8 * sizeof(unsigned long))) + 2];
            memset(kb, 0, sizeof(kb));
            bool used = false;
            if (ioctl(fd, EVIOCGBIT(0, sizeof(evb)), evb) >= 0) {
                if (test_bit_ul(evb, EV_REL) &&
                    ioctl(fd, EVIOCGBIT(EV_REL, sizeof(relb)), relb) >= 0 &&
                    test_bit_ul(relb, REL_X) && test_bit_ul(relb, REL_Y)) {
                    for (int s = 0; s < 4; s++) {
                        if (g_mouse_fds[s] < 0) { g_mouse_fds[s] = fd; g_mouse_ev[s] = idx; used = true; break; }
                    }
                } else if (test_bit_ul(evb, EV_KEY) &&
                           ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(kb)), kb) >= 0 &&
                           test_bit_ul(kb, KEY_A) && test_bit_ul(kb, EV_KEY_ENTER)) {
                    for (int s = 0; s < 4; s++) {
                        if (g_kbd_fds[s] < 0) { g_kbd_fds[s] = fd; g_kbd_ev[s] = idx; used = true; break; }
                    }
                }
            }
            if (!used) close(fd);
        }
        if (g_js_fd < 0) g_js_fd = open("/dev/input/js0", O_RDONLY | O_NONBLOCK);
    }

    /* 2. USB / Bluetooth Keyboard (auto-drops stale fd on disconnect) */
    static bool g_alt_held = false;
    static uint64_t g_last_esc_ms = 0;
    for (int i = 0; i < 4; i++) {
        if (g_kbd_fds[i] < 0) continue;
        struct input_event ev;
        for (;;) {
            ssize_t n = read(g_kbd_fds[i], &ev, sizeof(ev));
            if (n == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_KEY && (ev.value == 0 || ev.value == 1)) {
                    if (ev.code == KEY_LEFTALT || ev.code == KEY_RIGHTALT) g_alt_held = (ev.value != 0);
                    if (g_alt_held && ev.code == KEY_F4 && ev.value == 1) clean_exit();
                    if (ev.code == KEY_ESC && ev.value == 1) {
                        uint64_t now = now_ms();
                        if (g_last_esc_ms && (now - g_last_esc_ms) < 450ULL) clean_exit();
                        g_last_esc_ms = now;
                    }
                    unsigned char dk = map_linux_key(ev.code);
                    if (dk) push_doom_key(ev.value, dk);
                }
            } else {
                if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
                    close(g_kbd_fds[i]); g_kbd_fds[i] = -1; g_kbd_ev[i] = -1;
                }
                break;
            }
        }
    }

    /* 3. USB Mouse (smooth FPS turning via REL_X + Left=FIRE + Right=USE) */
    {
        int dx = 0;
        bool m_changed = false;
        for (int i = 0; i < 4; i++) {
            if (g_mouse_fds[i] < 0) continue;
            struct input_event ev;
            for (;;) {
                ssize_t n = read(g_mouse_fds[i], &ev, sizeof(ev));
                if (n == (ssize_t)sizeof(ev)) {
                    if (ev.type == EV_REL && ev.code == REL_X) {
                        dx += ev.value;
                        m_changed = true;
                    } else if (ev.type == EV_KEY && (ev.value == 0 || ev.value == 1)) {
                        if (ev.code == BTN_LEFT) {
                            if (ev.value) g_mouse_btns |= 1; else g_mouse_btns &= ~1;
                            push_doom_key(ev.value, KEY_FIRE);
                            m_changed = true;
                        } else if (ev.code == BTN_RIGHT) {
                            if (ev.value) g_mouse_btns |= 2; else g_mouse_btns &= ~2;
                            push_doom_key(ev.value, KEY_USE);
                            m_changed = true;
                        } else if (ev.code == BTN_MIDDLE) {
                            push_doom_key(ev.value, KEY_ENTER);
                        }
                    }
                } else {
                    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
                        close(g_mouse_fds[i]); g_mouse_fds[i] = -1; g_mouse_ev[i] = -1;
                    }
                    break;
                }
            }
        }
        if (m_changed && dx != 0) {
            event_t mev;
            mev.type = ev_mouse;
            mev.data1 = g_mouse_btns;
            mev.data2 = dx * 8;
            mev.data3 = 0;
            mev.data4 = 0;
            D_PostEvent(&mev);
        }
    }

    /* 4. USB / Bluetooth Gamepad (/dev/input/js0) — Modern Twin-Stick FPS Controls */
    if (g_js_fd >= 0) {
        static int mapped_fd = -1;
        static uint8_t axmap[ABS_CNT];
        static uint16_t btnmap[KEY_MAX - BTN_MISC + 1];
        static int lx = 0, ly = 0, hx = 0, hy = 0;
        static int rx_val = 0;
        static int rt_down = 0, lt_down = 0;
        static int cur_wpn = 2;
        static uint64_t last_rx_ms = 0;

        if (mapped_fd != g_js_fd) {
            memset(axmap, 0, sizeof(axmap));
            memset(btnmap, 0, sizeof(btnmap));
            if (ioctl(g_js_fd, JSIOCGAXMAP, axmap) < 0) {
                axmap[0] = ABS_X; axmap[1] = ABS_Y; axmap[2] = ABS_Z;
                axmap[3] = ABS_RX; axmap[4] = ABS_RY; axmap[5] = ABS_RZ;
                axmap[6] = ABS_HAT0X; axmap[7] = ABS_HAT0Y;
            }
            ioctl(g_js_fd, JSIOCGBTNMAP, btnmap);
            mapped_fd = g_js_fd;
            lx = ly = hx = hy = rx_val = rt_down = lt_down = 0;
        }

        struct js_event je;
        for (;;) {
            ssize_t n = read(g_js_fd, &je, sizeof(je));
            if (n != (ssize_t)sizeof(je)) {
                if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
                    close(g_js_fd); g_js_fd = -1; mapped_fd = -1; rx_val = 0;
                }
                break;
            }
            bool is_init = (je.type & JS_EVENT_INIT) != 0;
            uint8_t t = je.type & ~JS_EVENT_INIT;
            if (t == JS_EVENT_AXIS && je.number < ABS_CNT) {
                uint8_t ac = axmap[je.number];
                if (ac == ABS_X) {
                    int nx = (je.value < -12000) ? -1 : ((je.value > 12000) ? 1 : 0);
                    if (nx != lx) {
                        if (lx == -1) push_doom_key(0, KEY_STRAFE_L);
                        if (lx ==  1) push_doom_key(0, KEY_STRAFE_R);
                        if (nx == -1) push_doom_key(1, KEY_STRAFE_L);
                        if (nx ==  1) push_doom_key(1, KEY_STRAFE_R);
                        lx = nx;
                    }
                } else if (ac == ABS_Y) {
                    int ny = (je.value < -12000) ? -1 : ((je.value > 12000) ? 1 : 0);
                    if (ny != ly) {
                        if (ly == -1) push_doom_key(0, KEY_UPARROW);
                        if (ly ==  1) push_doom_key(0, KEY_DOWNARROW);
                        if (ny == -1) push_doom_key(1, KEY_UPARROW);
                        if (ny ==  1) push_doom_key(1, KEY_DOWNARROW);
                        ly = ny;
                    }
                } else if (ac == ABS_HAT0X) {
                    int nx = (je.value < -12000) ? -1 : ((je.value > 12000) ? 1 : 0);
                    if (nx != hx) {
                        if (hx == -1) push_doom_key(0, KEY_LEFTARROW);
                        if (hx ==  1) push_doom_key(0, KEY_RIGHTARROW);
                        if (nx == -1) push_doom_key(1, KEY_LEFTARROW);
                        if (nx ==  1) push_doom_key(1, KEY_RIGHTARROW);
                        hx = nx;
                    }
                } else if (ac == ABS_HAT0Y) {
                    int ny = (je.value < -12000) ? -1 : ((je.value > 12000) ? 1 : 0);
                    if (ny != hy) {
                        if (hy == -1) push_doom_key(0, KEY_UPARROW);
                        if (hy ==  1) push_doom_key(0, KEY_DOWNARROW);
                        if (ny == -1) push_doom_key(1, KEY_UPARROW);
                        if (ny ==  1) push_doom_key(1, KEY_DOWNARROW);
                        hy = ny;
                    }
                } else if (ac == ABS_Z || ac == ABS_RX) {
                    /* Right Stick X on Xbox BLE (ABS_Z) or USB xpad (ABS_RX) */
                    /* Distinguish analog LT (ABS_Z when ABS_RX also exists) vs Right Stick X */
                    bool has_rx = false;
                    for (int k = 0; k < 16; k++) if (axmap[k] == ABS_RX) has_rx = true;
                    if (ac == ABS_RX || !has_rx) {
                        rx_val = is_init ? 0 : je.value;
                    } else if (!is_init) {
                        int d = (je.value > 2000) ? 1 : 0;
                        if (d != lt_down) { lt_down = d; push_doom_key(d, KEY_RSHIFT); }
                    }
                } else if (ac == ABS_GAS || ac == ABS_RZ) {
                    /* Right Trigger (RT) -> FIRE (unless ABS_RZ is Right Stick Y on BLE) */
                    bool has_gas = false;
                    for (int k = 0; k < 16; k++) if (axmap[k] == ABS_GAS) has_gas = true;
                    if ((ac == ABS_GAS || !has_gas) && !is_init) {
                        int d = (je.value > 2000) ? 1 : 0;
                        if (d != rt_down) { rt_down = d; push_doom_key(d, KEY_FIRE); }
                    }
                } else if (ac == ABS_BRAKE) {
                    /* Left Trigger (LT) -> RUN */
                    if (!is_init) {
                        int d = (je.value > 2000) ? 1 : 0;
                        if (d != lt_down) { lt_down = d; push_doom_key(d, KEY_RSHIFT); }
                    }
                }
            } else if (t == JS_EVENT_BUTTON && !is_init) {
                uint16_t bc = (je.number < (KEY_MAX - BTN_MISC + 1)) ? btnmap[je.number] : 0;
                if (bc == BTN_SOUTH || bc == BTN_A || (!bc && je.number == 0)) {
                    push_doom_key(je.value, KEY_FIRE);
                } else if (bc == BTN_EAST || bc == BTN_B || bc == BTN_WEST || bc == BTN_X || (!bc && (je.number == 1 || je.number == 2))) {
                    push_doom_key(je.value, KEY_USE);
                } else if (bc == BTN_NORTH || bc == BTN_Y || (!bc && je.number == 3)) {
                    push_doom_key(je.value, KEY_TAB);
                } else if (bc == BTN_TL || (!bc && je.number == 4)) {
                    if (je.value) {
                        cur_wpn--; if (cur_wpn < 1) cur_wpn = 7;
                        push_doom_key(1, (unsigned char)('0' + cur_wpn));
                        push_doom_key(0, (unsigned char)('0' + cur_wpn));
                    }
                } else if (bc == BTN_TR || (!bc && je.number == 5)) {
                    if (je.value) {
                        cur_wpn++; if (cur_wpn > 7) cur_wpn = 1;
                        push_doom_key(1, (unsigned char)('0' + cur_wpn));
                        push_doom_key(0, (unsigned char)('0' + cur_wpn));
                    }
                }
                static bool st_h = false, sel_h = false;
                if (bc == BTN_START || (!bc && je.number == 7)) {
                    st_h = (je.value != 0);
                    if (st_h && sel_h) clean_exit();
                    push_doom_key(je.value, KEY_ENTER);
                } else if (bc == BTN_SELECT || bc == BTN_BACK || (!bc && je.number == 6)) {
                    sel_h = (je.value != 0);
                    if (st_h && sel_h) clean_exit();
                    push_doom_key(je.value, KEY_ESCAPE);
                }
            }
        }

        /* Continuous smooth FPS camera turning from Right Stick X */
        if (rx_val < -5000 || rx_val > 5000) {
            uint64_t now = now_ms();
            if (now - last_rx_ms >= 22ULL) {
                last_rx_ms = now;
                event_t mev;
                mev.type = ev_mouse;
                mev.data1 = g_mouse_btns;
                mev.data2 = (rx_val / 280);
                mev.data3 = 0;
                mev.data4 = 0;
                D_PostEvent(&mev);
            }
        }
    }
}

void DG_Init(void)
{
    g_t0_ms = now_ms();

    g_fb_fd = open("/dev/fb0", O_RDWR);
    if (g_fb_fd >= 0) {
        struct fb_fix_screeninfo finfo;
        if (ioctl(g_fb_fd, FBIOGET_FSCREENINFO, &finfo) == 0) {
            g_fb_stride_px = (int)(finfo.line_length / 2);
            g_fb_size = (size_t)finfo.smem_len;
        } else {
            g_fb_stride_px = FB_W;
            g_fb_size = (size_t)(FB_W * FB_H * 2);
        }
        g_fb = (uint16_t *)mmap(NULL, g_fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, g_fb_fd, 0);
        if (g_fb == MAP_FAILED) g_fb = NULL;
    }

    for (int y = 0; y < VIEW_H; y++) {
        g_doom_y_lut[y] = (y * 200) / VIEW_H;
        if (g_doom_y_lut[y] >= 200) g_doom_y_lut[y] = 199;
    }

    /* Probe /dev/hanos_ppa for 256KB staging + PPA SRM 800x475 hardware fullscreen scaling */
    g_ppa_fd = open("/dev/hanos_ppa", O_RDWR);
    if (g_ppa_fd >= 0) {
        struct hanos_ppa_info pi;
        memset(&pi, 0, sizeof(pi));
        if (ioctl(g_ppa_fd, HANOS_PPA_IOC_INFO, &pi) == 0 && pi.buf_size >= (uint32_t)(320 * 200 * 2)) {
            void *m = mmap(NULL, pi.buf_size, PROT_READ | PROT_WRITE, MAP_SHARED, g_ppa_fd, 0);
            if (m != MAP_FAILED) {
                g_ppa_stage = (uint16_t *)m;
                g_ppa_stage_sz = pi.buf_size;
                g_ppa_srm_ok = true;
            }
        }
        if (!g_ppa_srm_ok) { close(g_ppa_fd); g_ppa_fd = -1; }
    }

    if (g_fb) {
        fb_fill_rect(0, 0, FB_W - 1, FB_H - 1, rgb565(9, 7, 9));
        if (!g_ppa_srm_ok) {
            fb_fill_rect(VIEW_X - 2, 0, VIEW_X - 1, FB_H - 1, rgb565(185, 28, 28));
            fb_fill_rect(VIEW_X + VIEW_W, 0, VIEW_X + VIEW_W + 1, FB_H - 1, rgb565(185, 28, 28));
            fb_fill_rect(VIEW_X, VIEW_Y, VIEW_X + VIEW_W - 1, VIEW_Y + VIEW_H - 1, 0x0000);
        }
    }

    g_touch_fd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
    if (g_touch_fd >= 0) {
        struct input_absinfo ax, ay;
        if (ioctl(g_touch_fd, EVIOCGABS(ABS_X), &ax) == 0 && ax.maximum > 0) g_abs_max_x = ax.maximum;
        if (ioctl(g_touch_fd, EVIOCGABS(ABS_Y), &ay) == 0 && ay.maximum > 0) g_abs_max_y = ay.maximum;
    }

    g_last_scan_ms = 0;
    poll_inputs();
}

void DG_DrawFrame(void)
{
    if (!g_fb || !DG_ScreenBuffer) return;

    if (g_ppa_srm_ok && g_ppa_stage) {
        /* ESP32-S31 PPA SRM hardware 800x475 fullscreen upscale (320x200 * 2.5 x 2.375) */
        memcpy(g_ppa_stage, DG_ScreenBuffer, 320 * 200 * 2);
        struct hanos_ppa_srm_req sr;
        memset(&sr, 0, sizeof(sr));
        sr.src_w = 320;
        sr.src_h = 200;
        sr.src_stride_px = 320;
        sr.dst_x = 0;
        sr.dst_y = 2;
        sr.scale_x_q4 = 0x28; /* 2.500x -> 800px exact */
        sr.scale_y_q4 = 0x26; /* 2.375x -> 475px */
        if (ioctl(g_ppa_fd, HANOS_PPA_IOC_SRM_FB, &sr) != 0) {
            g_ppa_srm_ok = false; /* fallback seamlessly if older driver */
        }
    }
    if (!g_ppa_srm_ok) {
        /* Zero-conversion full-height 640x480 RGB565 upscale (2x horizontal 32-bit writes + Y LUT) */
        const uint16_t *src = (const uint16_t *)DG_ScreenBuffer;
        for (int dy = 0; dy < VIEW_H; dy++) {
            uint32_t *dst = (uint32_t *)(g_fb + (VIEW_Y + dy) * g_fb_stride_px + VIEW_X);
            const uint16_t *srow = src + g_doom_y_lut[dy] * 320;
            for (int x = 0; x < 320; x++) {
                uint32_t p = srow[x];
                dst[x] = p | (p << 16);
            }
        }
    }
    poll_inputs();

    static uint32_t fcnt = 0;
    static uint64_t fwin = 0;
    fcnt++;
    uint64_t t = now_ms();
    if (fwin == 0) fwin = t;
    else if (t - fwin >= 2000ULL) {
        fprintf(stderr, "DOOM FPS: %u\n", (unsigned)((fcnt * 1000ULL) / (t - fwin)));
        fcnt = 0;
        fwin = t;
    }
}

void DG_SleepMs(uint32_t ms)
{
    if (ms > 0) usleep(ms * 1000U);
}

uint32_t DG_GetTicksMs(void)
{
    return (uint32_t)(now_ms() - g_t0_ms);
}

int DG_GetKey(int *pressed, unsigned char *doomKey)
{
    poll_inputs();
    if (g_kq_t == g_kq_h) return 0;
    *pressed = g_keyq[g_kq_t].pressed;
    *doomKey = g_keyq[g_kq_t].key;
    g_kq_t = (g_kq_t + 1) % KEYQ_SZ;
    return 1;
}

void DG_SetWindowTitle(const char *title)
{
    (void)title;
}

/* Custom compact doomgeneric_Create: saves 128 KB by allocating 16-bit RGB565 screen buffer */
pixel_t *DG_ScreenBuffer = NULL;
extern int myargc;
extern char **myargv;
void M_FindResponseFile(void);
void D_DoomMain(void);

void doomgeneric_Create(int argc, char **argv)
{
    myargc = argc;
    myargv = argv;
    M_FindResponseFile();
    DG_ScreenBuffer = (pixel_t *)malloc(DOOMGENERIC_RESX * DOOMGENERIC_RESY * 2);
    DG_Init();
    D_DoomMain();
}

int main(int argc, char **argv)
{
    static char *def_argv[] = {"doom", "-iwad", "doom1.wad", "-kb", "1440", "-gfxmode", "rgb565", NULL};
    if (argc <= 1) {
        doomgeneric_Create(7, def_argv);
    } else {
        doomgeneric_Create(argc, argv);
    }
    for (;;) {
        doomgeneric_Tick();
    }
    return 0;
}
