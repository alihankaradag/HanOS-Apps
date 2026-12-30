/*
 * HanOS Native Linux /dev/fb0 + ES8389 16 kHz APU + Touch/Keyboard/Gamepad OSD for Nofrendo NES
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/i2c-dev.h>
#include <linux/input.h>
#include <linux/joystick.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#undef bool
#undef true
#undef false

#include <noftypes.h>
#include <bitmap.h>
#include <event.h>
#include <gui.h>
#include <log.h>
#include <nes.h>
#include <nes_pal.h>
#include <nesinput.h>
#include <nofconfig.h>
#include <nofrendo.h>
#include <osd.h>

/* Audio driver ioctls */
#define HANOS_AUDIO_MAGIC 'A'
struct hanos_audio_cfg { uint32_t sample_rate, channels, bits, flags; };
struct hanos_audio_buf { uint64_t data_ptr; uint32_t length; uint32_t written; };
#define HANOS_AUDIO_IOC_START _IOW(HANOS_AUDIO_MAGIC,  1, struct hanos_audio_cfg)
#define HANOS_AUDIO_IOC_STOP  _IO(HANOS_AUDIO_MAGIC,   2)
#define HANOS_AUDIO_IOC_WRITE _IOWR(HANOS_AUDIO_MAGIC, 3, struct hanos_audio_buf)
#define HANOS_AUDIO_IOC_PA    _IOW(HANOS_AUDIO_MAGIC,  4, uint32_t)

#define ES8389_ADDR  0x10
#define NES_SR       16000U
#define FB_W         800
#define FB_H         480
#define VIEW_W       512
#define VIEW_H       476  /* Clean full-height 224 visible NTSC/PAL NES lines (no bottom touch bar!) */
#define VIEW_X       144
#define VIEW_Y       2
#define BAR_Y        480

/* Bitmask of NES 8 buttons */
#define BTN_UP     (1 << 0)
#define BTN_DOWN   (1 << 1)
#define BTN_LEFT   (1 << 2)
#define BTN_RIGHT  (1 << 3)
#define BTN_A      (1 << 4)
#define BTN_B      (1 << 5)
#define BTN_SELECT (1 << 6)
#define BTN_START  (1 << 7)

static int       g_fb_fd = -1;
static uint16_t *g_fb = NULL;
static int       g_fb_stride_px = FB_W;
static size_t    g_fb_size = 0;

/* ESP32-S31 PPA SRM hardware scaler (/dev/hanos_ppa) -> true 800x476 edge-to-edge fullscreen! */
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
static int       g_ppa_srm_ok = 0;

static int       g_touch_fd = -1;
static int       g_abs_max_x = FB_W - 1;
static int       g_abs_max_y = FB_H - 1;
static int       g_tx = 0, g_ty = 0;
static int       g_tdown = 0;

#define MAX_NES_KBDS 8
static int       g_kbd_fds[MAX_NES_KBDS] = {-1,-1,-1,-1,-1,-1,-1,-1};
static int       g_kbd_ev[MAX_NES_KBDS]  = {-1,-1,-1,-1,-1,-1,-1,-1};
static int       g_js_fd = -1;
static int       g_js2_fd = -1;
static uint64_t  g_last_scan_ms = 0;

static uint64_t nes_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static int       g_touch_mask = 0;
static int       g_kbd_mask = 0;
static int       g_js_mask = 0;
static int       g_js2_mask = 0;
static int       g_prev_mask = 0;
static int       g_prev_p2_mask = 0;
static int       g_active_tbtn = -1;

static uint32_t  g_pal_pair[256];
static uint8_t  *g_rom_data = NULL;
static size_t    g_rom_size = 0;

/* Audio state (threaded ring-buffer -> zero DMA underrun & soft anti-clipping) */
#define AUD_RB_SZ    4096U
#define AUD_RB_MASK  (AUD_RB_SZ - 1U)
static int       g_aud_fd = -1;
static int       g_i2c_fd = -1;
static void    (*g_audio_cb)(void *buffer, int length) = NULL;
static int16_t   g_aud_mono[320];
static int16_t   g_aud_rb[AUD_RB_SZ];
static volatile uint32_t g_rb_w = 0;
static volatile uint32_t g_rb_r = 0;
static pthread_t g_aud_thr;
static volatile int g_aud_run = 0;
static int       g_y_lut[VIEW_H];

/* 60Hz Timer thread */
static pthread_t g_tmr_thr;
static volatile int g_tmr_run = 0;
static void (*g_tmr_fn)(void) = NULL;
static int g_tmr_hz = 60;

char configfilename[] = "na";

static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

typedef struct {
    int x1, y1, x2, y2;
    const char *label;
    uint16_t bg;
    uint16_t border;
    int mask;
    int is_exit;
} tbtn_t;

static const tbtn_t g_tbtns[9] = {
    { 10, BAR_Y + 2,  88, BAR_Y + 44, "<",    0x2104, 0x630C, BTN_LEFT,   0},
    { 94, BAR_Y + 2, 172, BAR_Y + 44, "^",    0x2104, 0x630C, BTN_UP,     0},
    {178, BAR_Y + 2, 256, BAR_Y + 44, "v",    0x2104, 0x630C, BTN_DOWN,   0},
    {262, BAR_Y + 2, 340, BAR_Y + 44, ">",    0x2104, 0x630C, BTN_RIGHT,  0},
    {354, BAR_Y + 2, 434, BAR_Y + 44, "SEL",  0x18E3, 0x528A, BTN_SELECT, 0},
    {440, BAR_Y + 2, 520, BAR_Y + 44, "ST",   0x18E3, 0x528A, BTN_START,  0},
    {534, BAR_Y + 2, 616, BAR_Y + 44, "B",    0xA000, 0xF800, BTN_B,      0},
    {622, BAR_Y + 2, 704, BAR_Y + 44, "A",    0xC800, 0xFB20, BTN_A,      0},
    {714, BAR_Y + 2, 790, BAR_Y + 44, "EXIT", 0x5000, 0xD800, 0,          1},
};

/* Minimal 5x7 font for touch buttons & ROM picker */
static const uint8_t *glyph5x7(char c)
{
    if (c >= 'a' && c <= 'z') c = (char)(c - 32);
    static const uint8_t tbl[][7] = {
        /* 0: space */ {0,0,0,0,0,0,0},
        /* 1: < */ {0x02,0x04,0x08,0x10,0x08,0x04,0x02},
        /* 2: > */ {0x08,0x04,0x02,0x01,0x02,0x04,0x08},
        /* 3: ^ */ {0x04,0x0E,0x15,0x04,0x04,0x04,0x04},
        /* 4: v */ {0x04,0x04,0x04,0x04,0x15,0x0E,0x04},
        /* 5: A */ {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11},
        /* 6: B */ {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E},
        /* 7: C */ {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E},
        /* 8: D */ {0x1E,0x11,0x11,0x11,0x11,0x11,0x1E},
        /* 9: E */ {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F},
        /*10: F */ {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10},
        /*11: G */ {0x0E,0x11,0x10,0x17,0x11,0x11,0x0E},
        /*12: H */ {0x11,0x11,0x11,0x1F,0x11,0x11,0x11},
        /*13: I */ {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E},
        /*14: J */ {0x07,0x02,0x02,0x02,0x12,0x12,0x0C},
        /*15: K */ {0x11,0x12,0x14,0x18,0x14,0x12,0x11},
        /*16: L */ {0x10,0x10,0x10,0x10,0x10,0x10,0x1F},
        /*17: M */ {0x11,0x1B,0x15,0x15,0x11,0x11,0x11},
        /*18: N */ {0x11,0x19,0x15,0x13,0x11,0x11,0x11},
        /*19: O */ {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E},
        /*20: P */ {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10},
        /*21: Q */ {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D},
        /*22: R */ {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11},
        /*23: S */ {0x0E,0x11,0x10,0x0E,0x01,0x11,0x0E},
        /*24: T */ {0x1F,0x04,0x04,0x04,0x04,0x04,0x04},
        /*25: U */ {0x11,0x11,0x11,0x11,0x11,0x11,0x0E},
        /*26: V */ {0x11,0x11,0x11,0x11,0x11,0x0A,0x04},
        /*27: W */ {0x11,0x11,0x11,0x15,0x15,0x1B,0x11},
        /*28: X */ {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11},
        /*29: Y */ {0x11,0x11,0x0A,0x04,0x04,0x04,0x04},
        /*30: Z */ {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F},
        /*31: 0 */ {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E},
        /*32: 1 */ {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},
        /*33: 2 */ {0x0E,0x11,0x01,0x06,0x08,0x10,0x1F},
        /*34: 3 */ {0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E},
        /*35: 4 */ {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02},
        /*36: 5 */ {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},
        /*37: 6 */ {0x0E,0x10,0x1E,0x11,0x11,0x11,0x0E},
        /*38: 7 */ {0x1F,0x01,0x02,0x04,0x08,0x08,0x08},
        /*39: 8 */ {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E},
        /*40: 9 */ {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C},
        /*41: . */ {0,0,0,0,0,0x0C,0x0C},
        /*42: - */ {0,0,0,0x1F,0,0,0},
        /*43: / */ {0x01,0x02,0x02,0x04,0x08,0x08,0x10},
        /*44: : */ {0,0x0C,0x0C,0,0x0C,0x0C,0},
        /*45: _ */ {0,0,0,0,0,0,0x1F},
    };
    if (c == '<') return tbl[1];
    if (c == '>') return tbl[2];
    if (c == '^') return tbl[3];
    if (c == 'v' || c == 'V') return (c == 'v') ? tbl[4] : tbl[26];
    if (c >= 'A' && c <= 'Z') return tbl[5 + (c - 'A')];
    if (c >= '0' && c <= '9') return tbl[31 + (c - '0')];
    if (c == '.') return tbl[41];
    if (c == '-') return tbl[42];
    if (c == '/') return tbl[43];
    if (c == ':') return tbl[44];
    if (c == '_') return tbl[45];
    return tbl[0];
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

static void fb_draw_text(int x0, int y0, const char *s, uint16_t col, int sc)
{
    int n = (int)strlen(s);
    for (int i = 0; i < n; i++) {
        const uint8_t *g = glyph5x7(s[i]);
        for (int r = 0; r < 7; r++) {
            for (int c = 0; c < 5; c++) {
                if ((g[r] >> (4 - c)) & 1) {
                    fb_fill_rect(x0 + i * (6 * sc) + c * sc, y0 + r * sc,
                                 x0 + i * (6 * sc) + c * sc + sc - 1, y0 + r * sc + sc - 1, col);
                }
            }
        }
    }
}

static void fb_draw_text_center(int cx, int cy, const char *s, uint16_t col, int sc)
{
    int n = (int)strlen(s);
    int w = n * 6 * sc - sc;
    fb_draw_text(cx - w / 2, cy - (7 * sc) / 2, s, col, sc);
}

static void draw_touch_bar(int hi)
{
    for (int i = 0; i < 9; i++) {
        const tbtn_t *b = &g_tbtns[i];
        uint16_t bg = (i == hi) ? b->border : b->bg;
        fb_fill_rect(b->x1, b->y1, b->x2, b->y2, b->border);
        fb_fill_rect(b->x1 + 2, b->y1 + 2, b->x2 - 2, b->y2 - 2, bg);
        fb_draw_text_center((b->x1 + b->x2) / 2, (b->y1 + b->y2) / 2, b->label, 0xFFFF, 2);
    }
}

static int es_wr(int fd, uint8_t reg, uint8_t val) { uint8_t b[2] = {reg, val}; return (write(fd, b, 2) == 2) ? 0 : -1; }
static int es_rd(int fd, uint8_t reg, uint8_t *v) { if (write(fd, &reg, 1) != 1) return -1; return (read(fd, v, 1) == 1) ? 0 : -1; }
static int es_upd(int fd, uint8_t reg, uint8_t m, uint8_t v) { uint8_t c = 0; if (es_rd(fd, reg, &c) < 0) return -1; return es_wr(fd, reg, (uint8_t)((c & ~m) | (v & m))); }

static void *audio_thread_fn(void *arg)
{
    (void)arg;
    int16_t mono[320];
    int16_t stereo[320 * 2];
    while (g_aud_run && g_aud_fd >= 0) {
        if (g_audio_cb) {
            g_audio_cb(mono, 320);
            for (int i = 0; i < 320; i++) {
                int16_t s = mono[i];
                stereo[i * 2]     = s;
                stereo[i * 2 + 1] = s;
            }
        } else {
            memset(stereo, 0, sizeof(stereo));
        }
        struct hanos_audio_buf req;
        req.data_ptr = (uint64_t)(uintptr_t)stereo;
        req.length   = (uint32_t)sizeof(stereo);
        req.written  = 0;
        if (ioctl(g_aud_fd, HANOS_AUDIO_IOC_WRITE, &req) < 0) {
            usleep(10000);
        }
    }
    return NULL;
}

static void audio_init_hw(void)
{
    g_aud_fd = open("/dev/hanos_audio", O_RDWR);
    if (g_aud_fd < 0) return;
    g_i2c_fd = open("/dev/i2c-0", O_RDWR);
    if (g_i2c_fd < 0) { close(g_aud_fd); g_aud_fd = -1; return; }
    if (ioctl(g_i2c_fd, I2C_SLAVE_FORCE, ES8389_ADDR) < 0 &&
        ioctl(g_i2c_fd, I2C_SLAVE, ES8389_ADDR) < 0) {
        close(g_i2c_fd); g_i2c_fd = -1; close(g_aud_fd); g_aud_fd = -1; return;
    }
    struct hanos_audio_cfg cfg = { NES_SR, 2, 16, 0 };
    if (ioctl(g_aud_fd, HANOS_AUDIO_IOC_START, &cfg) < 0) {
        close(g_i2c_fd); g_i2c_fd = -1; close(g_aud_fd); g_aud_fd = -1; return;
    }
    usleep(10000);
    int fd = g_i2c_fd;
    es_wr(fd, 0xF3, 0x00); es_wr(fd, 0x00, 0x7E); es_wr(fd, 0xF3, 0x38);
    es_wr(fd, 0x24, 0x64); es_wr(fd, 0x25, 0x04); es_wr(fd, 0x45, 0x03);
    es_wr(fd, 0x60, 0x2A); es_wr(fd, 0x61, 0xC9); es_wr(fd, 0x62, 0x4F);
    es_wr(fd, 0x63, 0x06); es_wr(fd, 0x6B, 0x00); es_wr(fd, 0x6D, 0x16);
    es_wr(fd, 0x6E, 0xAA); es_wr(fd, 0x6F, 0x66); es_wr(fd, 0x70, 0x99);
    es_wr(fd, 0x23, 0x00); es_wr(fd, 0x72, 0x10); es_wr(fd, 0x73, 0x10);
    es_wr(fd, 0x10, 0xC4); es_wr(fd, 0x01, 0x08); es_wr(fd, 0xF1, 0x00);
    es_wr(fd, 0x12, 0x01); es_wr(fd, 0x13, 0x01); es_wr(fd, 0x14, 0x01); es_wr(fd, 0x15, 0x01);
    es_wr(fd, 0x16, 0x35); es_wr(fd, 0x17, 0x09); es_wr(fd, 0x18, 0x91); es_wr(fd, 0x19, 0x28);
    es_wr(fd, 0x1A, 0x01); es_wr(fd, 0x1B, 0x01); es_wr(fd, 0x1C, 0x11);
    es_wr(fd, 0x2A, 0x00); es_wr(fd, 0xF0, 0x12); es_wr(fd, 0x02, 0x00);
    es_wr(fd, 0x0B, 0x04); es_wr(fd, 0x0C, 0x01); es_wr(fd, 0x0D, 0x00); es_wr(fd, 0x0F, 0x10);
    es_wr(fd, 0x2F, 0xC0); es_wr(fd, 0x30, 0xF4); es_wr(fd, 0x31, 0x00);
    es_wr(fd, 0x44, 0x00); es_wr(fd, 0x43, 0x10); es_wr(fd, 0x49, 0x0F); es_wr(fd, 0x4C, 0xC0);
    es_wr(fd, 0x00, 0x00); es_wr(fd, 0x03, 0xC1); es_wr(fd, 0x00, 0x01); es_wr(fd, 0x4D, 0x00);
    es_wr(fd, 0x20, 0x60); es_wr(fd, 0x40, 0x60);
    es_upd(fd, 0x01, 0x01, 0x00); es_upd(fd, 0x02, 0xC0, 0x40); es_upd(fd, 0x02, 0x03, 0x00);
    es_wr(fd, 0x04, 0x00); es_wr(fd, 0x05, 0x45); es_wr(fd, 0x06, 0x24); es_wr(fd, 0x07, 0xC0);
    es_wr(fd, 0x08, 0x01); es_wr(fd, 0x09, 0xD1); es_wr(fd, 0x0A, 0x90); es_upd(fd, 0x0F, 0xC0, 0x00);
    es_wr(fd, 0x11, 0x00); es_wr(fd, 0x21, 0x1F); es_wr(fd, 0x22, 0x7F); es_wr(fd, 0x26, 0xBF);
    es_upd(fd, 0x30, 0xC0, 0xC0); es_wr(fd, 0x41, 0xFF); es_wr(fd, 0x42, 0x7F);
    es_upd(fd, 0x43, 0x81, 0x00); es_upd(fd, 0xF0, 0x73, 0x12); es_wr(fd, 0xF1, 0x00);
    es_wr(fd, 0x16, 0x12); es_wr(fd, 0x18, 0x31); es_wr(fd, 0x19, 0x0E);
    es_upd(fd, 0x0C, 0xE0, 0x00); es_upd(fd, 0x20, 0xFC, 0x60); es_upd(fd, 0x40, 0xFC, 0x60);
    es_wr(fd, 0x4D, 0x00); es_upd(fd, 0x69, 0x20, 0x20);
    es_wr(fd, 0x61, 0xD9); es_wr(fd, 0x64, 0x8F); es_wr(fd, 0x10, 0xE4);
    es_wr(fd, 0x00, 0x01); es_wr(fd, 0x03, 0xC3); es_wr(fd, 0x24, 0x6A); es_wr(fd, 0x25, 0x0A);
    for (int w = 0; w < 20; w++) { uint8_t f1 = 0; if (es_rd(fd, 0xF1, &f1) == 0 && (f1 & 0x0F) == 0x0D) break; usleep(10000); }
    int pct = 75;
    FILE *vf = fopen("/root/HanOS/audio_vol.cfg", "r");
    if (vf) { int r = 0; if (fscanf(vf, "%d", &r) == 1 && r >= 0 && r <= 100) pct = r; fclose(vf); }
    uint8_t vreg = (pct <= 0) ? 0 : (uint8_t)(110 + (pct * 81) / 100);
    es_wr(fd, 0x48, (uint8_t)(95 << 1)); es_wr(fd, 0x46, vreg); es_wr(fd, 0x47, vreg);
    es_upd(fd, 0x20, 0x03, 0x00); es_upd(fd, 0x40, 0x03, 0x00);
    uint32_t pa = 1; (void)ioctl(g_aud_fd, HANOS_AUDIO_IOC_PA, &pa);

    g_rb_w = g_rb_r = 0;
    g_aud_run = 1;
    pthread_attr_t aa;
    pthread_attr_init(&aa);
    pthread_attr_setstacksize(&aa, 24576);
    if (pthread_create(&g_aud_thr, &aa, audio_thread_fn, NULL) != 0) g_aud_run = 0;
    pthread_attr_destroy(&aa);
}

static void audio_stop_hw(void)
{
    if (g_aud_run) {
        g_aud_run = 0;
        pthread_join(g_aud_thr, NULL);
    }
    if (g_aud_fd >= 0) {
        uint32_t pa = 0;
        (void)ioctl(g_aud_fd, HANOS_AUDIO_IOC_PA, &pa);
        (void)ioctl(g_aud_fd, HANOS_AUDIO_IOC_STOP);
        close(g_aud_fd); g_aud_fd = -1;
    }
    if (g_i2c_fd >= 0) { close(g_i2c_fd); g_i2c_fd = -1; }
}

static void clean_exit(void)
{
    g_tmr_run = 0;
    audio_stop_hw();
    exit(0);
}

static int test_bit_ul(const unsigned long *arr, int bit)
{
    return (arr[bit / (8 * sizeof(unsigned long))] & (1UL << (bit % (8 * sizeof(unsigned long))))) != 0;
}

static void rescan_hotplug_inputs(int force)
{
    uint64_t now = nes_now_ms();
    if (!force && g_last_scan_ms != 0 && (now - g_last_scan_ms) < 1200ULL) return;
    g_last_scan_ms = now;

    for (int idx = 1; idx <= 15; idx++) {
        int already = 0;
        for (int s = 0; s < MAX_NES_KBDS; s++) {
            if (g_kbd_fds[s] >= 0 && g_kbd_ev[s] == idx) { already = 1; break; }
        }
        if (already) continue;
        char p[32]; snprintf(p, sizeof(p), "/dev/input/event%d", idx);
        int fd = open(p, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;
        unsigned long evb[2] = {0}, kb[(KEY_MAX / (8 * sizeof(unsigned long))) + 2];
        memset(kb, 0, sizeof(kb));
        int used = 0;
        if (ioctl(fd, EVIOCGBIT(0, sizeof(evb)), evb) >= 0 && test_bit_ul(evb, EV_KEY) &&
            ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(kb)), kb) >= 0 &&
            test_bit_ul(kb, KEY_A) && test_bit_ul(kb, KEY_ENTER)) {
            for (int s = 0; s < MAX_NES_KBDS; s++) {
                if (g_kbd_fds[s] < 0) { g_kbd_fds[s] = fd; g_kbd_ev[s] = idx; used = 1; break; }
            }
        }
        if (!used) close(fd);
    }
    if (g_js_fd < 0) g_js_fd = open("/dev/input/js0", O_RDONLY | O_NONBLOCK);
    if (g_js2_fd < 0) g_js2_fd = open("/dev/input/js1", O_RDONLY | O_NONBLOCK);
}

static void init_fb_and_inputs(void)
{
    if (!g_fb) {
        g_fb_fd = open("/dev/fb0", O_RDWR);
        if (g_fb_fd >= 0) {
            struct fb_fix_screeninfo finfo;
            if (ioctl(g_fb_fd, FBIOGET_FSCREENINFO, &finfo) == 0) {
                g_fb_stride_px = (int)(finfo.line_length / 2);
                g_fb_size = (size_t)finfo.smem_len;
            } else {
                g_fb_stride_px = FB_W; g_fb_size = FB_W * FB_H * 2;
            }
            g_fb = (uint16_t *)mmap(NULL, g_fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, g_fb_fd, 0);
            if (g_fb == MAP_FAILED) g_fb = NULL;
        }
    }
    if (g_touch_fd < 0) {
        g_touch_fd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
        if (g_touch_fd >= 0) {
            struct input_absinfo ax, ay;
            if (ioctl(g_touch_fd, EVIOCGABS(ABS_X), &ax) == 0 && ax.maximum > 0) g_abs_max_x = ax.maximum;
            if (ioctl(g_touch_fd, EVIOCGABS(ABS_Y), &ay) == 0 && ay.maximum > 0) g_abs_max_y = ay.maximum;
        }
    }
    rescan_hotplug_inputs(1);
}

/* ==================== BUILT-IN RETRO NES ROM PICKER ==================== */
static int pick_rom_interactive(char *out_path, size_t out_sz)
{
    char paths[32][256];
    char names[32][64];
    int cnt = 0;

    mkdir("/root/Games", 0755);
    mkdir("/root/Games/NES", 0755);

    static const char *dirs[4] = {"/root/Games/NES", "/root/Downloads", "/root/Desktop", "/root/HanOS/apps/nes"};
    for (int d = 0; d < 4 && cnt < 32; d++) {
        DIR *dp = opendir(dirs[d]);
        if (!dp) continue;
        struct dirent *e;
        while ((e = readdir(dp)) != NULL && cnt < 32) {
            size_t len = strlen(e->d_name);
            if (len > 4 && strcasecmp(e->d_name + len - 4, ".nes") == 0) {
                snprintf(paths[cnt], sizeof(paths[cnt]), "%s/%s", dirs[d], e->d_name);
                snprintf(names[cnt], sizeof(names[cnt]), "%.48s", e->d_name);
                char *dot = strrchr(names[cnt], '.');
                if (dot) *dot = '\0';
                cnt++;
            }
        }
        closedir(dp);
    }

    if (cnt == 1) {
        snprintf(out_path, out_sz, "%s", paths[0]);
        return 1;
    }

    int sel = 0;
    int scroll_off = 0;
    int prev_sel = -1;
    int prev_off = -1;
    int js_ay_latch = 0;

    /* Draw static chrome ONCE (eliminates full-screen flicker!) */
    fb_fill_rect(0, 0, FB_W - 1, FB_H - 1, rgb565(10, 8, 12));
    fb_fill_rect(24, 16, FB_W - 25, 62, rgb565(185, 28, 28));
    fb_draw_text_center(FB_W / 2, 39, "HANOS RETRO NES - SELECT ROM", 0xFFFF, 2);
    if (cnt == 0) {
        fb_draw_text_center(FB_W / 2, 200, "NO .NES ROMS FOUND", rgb565(245, 158, 11), 2);
        fb_draw_text_center(FB_W / 2, 244, "DROP .NES FILES TO /ROOT/GAMES/NES", 0xFFFF, 2);
    }
    fb_fill_rect(48, 412, 560, 464, rgb565(24, 19, 28));
    fb_draw_text(62, 431, "P1: XBOX PAD  |  P2: KEYBOARD", rgb565(180, 180, 190), 2);
    fb_fill_rect(610, 412, 752, 464, rgb565(185, 28, 28));
    fb_draw_text_center(681, 438, "EXIT", 0xFFFF, 2);

    for (;;) {
        if (cnt > 0) {
            if (sel < scroll_off) scroll_off = sel;
            if (sel >= scroll_off + 6) scroll_off = sel - 5;
        }
        int vis = cnt - scroll_off;
        if (vis > 6) vis = 6;

        /* Redraw only changed ROM rows -> zero flicker, supports up to 32 ROMs with scrolling */
        if (cnt > 0 && (sel != prev_sel || scroll_off != prev_off)) {
            int full_list = (scroll_off != prev_off || prev_sel < 0);
            for (int r = 0; r < 6; r++) {
                int idx = scroll_off + r;
                if (!full_list && idx != sel && idx != prev_sel) continue;
                int y1 = 82 + r * 52, y2 = y1 + 42;
                if (idx >= cnt) {
                    fb_fill_rect(48, y1, FB_W - 49, y2, rgb565(10, 8, 12));
                } else {
                    uint16_t bdr = (idx == sel) ? rgb565(245, 158, 11) : rgb565(64, 52, 68);
                    uint16_t bg  = (idx == sel) ? rgb565(60, 20, 28)   : rgb565(24, 19, 28);
                    fb_fill_rect(48, y1, FB_W - 49, y2, bdr);
                    fb_fill_rect(50, y1 + 2, FB_W - 51, y2 - 2, bg);
                    fb_draw_text(68, y1 + 14, names[idx], 0xFFFF, 2);
                }
            }
            prev_sel = sel;
            prev_off = scroll_off;
        }

        if (g_touch_fd >= 0) {
            struct input_event ev;
            while (read(g_touch_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_ABS) {
                    if (ev.code == ABS_X || ev.code == ABS_MT_POSITION_X) g_tx = (ev.value * (FB_W - 1)) / g_abs_max_x;
                    else if (ev.code == ABS_Y || ev.code == ABS_MT_POSITION_Y) g_ty = (ev.value * (FB_H - 1)) / g_abs_max_y;
                    else if (ev.code == ABS_MT_TRACKING_ID && ev.value < 0) {
                        if (g_tx >= 610 && g_ty >= 412) return 0;
                        for (int r = 0; r < vis; r++) {
                            if (g_ty >= 82 + r * 52 && g_ty <= 124 + r * 52) {
                                snprintf(out_path, out_sz, "%s", paths[scroll_off + r]);
                                return 1;
                            }
                        }
                    }
                } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH && ev.value == 0) {
                    if (g_tx >= 610 && g_ty >= 412) return 0;
                    for (int r = 0; r < vis; r++) {
                        if (g_ty >= 82 + r * 52 && g_ty <= 124 + r * 52) {
                            snprintf(out_path, out_sz, "%s", paths[scroll_off + r]);
                            return 1;
                        }
                    }
                }
            }
        }
        rescan_hotplug_inputs(0);
        for (int k = 0; k < MAX_NES_KBDS; k++) {
            if (g_kbd_fds[k] < 0) continue;
            struct input_event ev;
            for (;;) {
                ssize_t n = read(g_kbd_fds[k], &ev, sizeof(ev));
                if (n == (ssize_t)sizeof(ev)) {
                    if (ev.type == EV_KEY && ev.value == 1) {
                        if (ev.code == KEY_ESC) return 0;
                        if (ev.code == KEY_UP && cnt > 0) sel = (sel + cnt - 1) % cnt;
                        if (ev.code == KEY_DOWN && cnt > 0) sel = (sel + 1) % cnt;
                        if ((ev.code == KEY_ENTER || ev.code == KEY_SPACE) && cnt > 0) {
                            snprintf(out_path, out_sz, "%s", paths[sel]);
                            return 1;
                        }
                    }
                } else {
                    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
                        close(g_kbd_fds[k]); g_kbd_fds[k] = -1; g_kbd_ev[k] = -1;
                    }
                    break;
                }
            }
        }
        /* Xbox / USB / BT Gamepad navigation in ROM picker */
        if (g_js_fd >= 0) {
            struct js_event je;
            for (;;) {
                ssize_t n = read(g_js_fd, &je, sizeof(je));
                if (n != (ssize_t)sizeof(je)) {
                    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
                        close(g_js_fd); g_js_fd = -1;
                    }
                    break;
                }
                uint8_t t = je.type & ~JS_EVENT_INIT;
                if (t == JS_EVENT_AXIS && (je.number == 1 || je.number == 7)) {
                    if (je.value < -15000 && js_ay_latch != -1 && cnt > 0) {
                        js_ay_latch = -1;
                        sel = (sel + cnt - 1) % cnt;
                    } else if (je.value > 15000 && js_ay_latch != 1 && cnt > 0) {
                        js_ay_latch = 1;
                        sel = (sel + 1) % cnt;
                    } else if (je.value > -7000 && je.value < 7000) {
                        js_ay_latch = 0;
                    }
                } else if (t == JS_EVENT_BUTTON && je.value == 1) {
                    if ((je.number == 0 || je.number == 7) && cnt > 0) {
                        snprintf(out_path, out_sz, "%s", paths[sel]);
                        return 1;
                    }
                    if (je.number == 6) return 0;
                }
            }
        }
        usleep(16000);
    }
}

/* ==================== NOFRENDO OSD CALLBACKS ==================== */
char *osd_getromdata(void) { return (char *)g_rom_data; }

static void *timer_thread_fn(void *arg)
{
    (void)arg;
    long period_ns = (g_tmr_hz > 0) ? (1000000000L / g_tmr_hz) : 16666667L;
    struct timespec next_ts;
    clock_gettime(CLOCK_MONOTONIC, &next_ts);
    while (g_tmr_run) {
        next_ts.tv_nsec += period_ns;
        while (next_ts.tv_nsec >= 1000000000L) {
            next_ts.tv_nsec -= 1000000000L;
            next_ts.tv_sec++;
        }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next_ts, NULL);
        if (g_tmr_fn) g_tmr_fn();
    }
    return NULL;
}

int osd_installtimer(int frequency, void *func, int funcsize, void *counter, int countersize)
{
    (void)funcsize; (void)counter; (void)countersize;
    g_tmr_hz = frequency > 0 ? frequency : 60;
    g_tmr_fn = (void (*)(void))func;
    g_tmr_run = 1;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 16384);
    pthread_create(&g_tmr_thr, &a, timer_thread_fn, NULL);
    pthread_attr_destroy(&a);
    return 0;
}

void osd_setsound(void (*playfunc)(void *buffer, int length)) { g_audio_cb = playfunc; }
void osd_getsoundinfo(sndinfo_t *info) { info->sample_rate = (int)NES_SR; info->bps = 16; }

static bitmap_t *g_nes_bmp = NULL;
static uint8_t   g_dummy_fb[4];

static int  vid_init_fn(int w, int h) { (void)w; (void)h; return 0; }
static void vid_shut_fn(void) {}
static int  vid_mode_fn(int w, int h) { (void)w; (void)h; return 0; }
static void vid_clr_fn(uint8 c) { (void)c; }

static void vid_set_pal(rgb_t *pal)
{
    for (int i = 0; i < 256; i++) {
        uint32_t c = ((uint32_t)(pal[i].r >> 3) << 11) |
                     ((uint32_t)(pal[i].g >> 2) << 5)  |
                     ((uint32_t)(pal[i].b >> 3));
        g_pal_pair[i] = c | (c << 16);
    }
}

static bitmap_t *vid_lock_fn(void)
{
    g_nes_bmp = bmp_createhw(g_dummy_fb, 256, NES_VISIBLE_HEIGHT, 256);
    return g_nes_bmp;
}

static void vid_free_fn(int n, rect_t *r)
{
    (void)n; (void)r;
    bmp_destroy(&g_nes_bmp);
}

static void vid_blit_fn(bitmap_t *bmp, int n, rect_t *r)
{
    (void)n; (void)r;
    if (!g_fb || !bmp) return;

    if (g_ppa_srm_ok && g_ppa_stage) {
        /* Convert 256x224 visible NES frame into cached PPA staging -> hardware SRM 800x476! */
        const uint32_t *pal = g_pal_pair;
        uint16_t *dst = g_ppa_stage;
        for (int sy = 8; sy < 232; sy++) {
            const uint8_t *srow = bmp->line[sy];
            for (int x = 0; x < 256; x += 4) {
                dst[x]     = (uint16_t)pal[srow[x]];
                dst[x + 1] = (uint16_t)pal[srow[x + 1]];
                dst[x + 2] = (uint16_t)pal[srow[x + 2]];
                dst[x + 3] = (uint16_t)pal[srow[x + 3]];
            }
            dst += 256;
        }
        struct hanos_ppa_srm_req sr;
        memset(&sr, 0, sizeof(sr));
        sr.src_w = 256;
        sr.src_h = 224;
        sr.src_stride_px = 256;
        sr.dst_x = 0;
        sr.dst_y = 2;
        sr.scale_x_q4 = 0x32; /* 3.125x -> 800px EXACT! */
        sr.scale_y_q4 = 0x22; /* 2.125x -> 476px EXACT! */
        if (ioctl(g_ppa_fd, HANOS_PPA_IOC_SRM_FB, &sr) == 0)
            return;
        g_ppa_srm_ok = 0; /* fallback seamlessly if older driver */
    }

    /* Fast L1-cached row buffer: zero PSRAM read-back, unrolled palette lookup -> 512x476 */
    uint32_t row_buf[256];
    const uint32_t *pal = g_pal_pair;
    int prev_sy = -1;
    uint16_t *fb_row = g_fb + VIEW_Y * g_fb_stride_px + VIEW_X;
    for (int dy = 0; dy < VIEW_H; dy++) {
        int sy = g_y_lut[dy];
        if (sy != prev_sy) {
            const uint8_t *srow = bmp->line[sy];
            for (int x = 0; x < 256; x += 4) {
                row_buf[x]     = pal[srow[x]];
                row_buf[x + 1] = pal[srow[x + 1]];
                row_buf[x + 2] = pal[srow[x + 2]];
                row_buf[x + 3] = pal[srow[x + 3]];
            }
            prev_sy = sy;
        }
        memcpy(fb_row, row_buf, VIEW_W * 2);
        fb_row += g_fb_stride_px;
    }
}

static viddriver_t g_hanos_vid = {
    "HanOS FB0", vid_init_fn, vid_shut_fn, vid_mode_fn, vid_set_pal,
    vid_clr_fn, vid_lock_fn, vid_free_fn, vid_blit_fn, 0
};

void osd_getvideoinfo(vidinfo_t *info)
{
    info->default_width = 256;
    info->default_height = NES_VISIBLE_HEIGHT;
    info->driver = &g_hanos_vid;
}

void osd_togglefullscreen(int code) { (void)code; }

void osd_getinput(void)
{
    /* 1. Touch Bar */
    if (g_touch_fd >= 0) {
        struct input_event ev;
        int chg = 0;
        while (read(g_touch_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == EV_ABS) {
                if (ev.code == ABS_X || ev.code == ABS_MT_POSITION_X) { g_tx = (ev.value * (FB_W - 1)) / g_abs_max_x; chg = 1; }
                else if (ev.code == ABS_Y || ev.code == ABS_MT_POSITION_Y) { g_ty = (ev.value * (FB_H - 1)) / g_abs_max_y; chg = 1; }
                else if (ev.code == ABS_MT_TRACKING_ID) { g_tdown = (ev.value >= 0); chg = 1; }
            } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
                g_tdown = (ev.value != 0); chg = 1;
            }
        }
        if (chg && g_tdown) {
            /* Clean Fullscreen mode: no bottom touch bar; double-tap top-right corner exits if no keyboard */
            if (g_tx >= FB_W - 72 && g_ty <= 64) {
                static uint64_t last_exit_tap = 0;
                uint64_t now = nes_now_ms();
                if (last_exit_tap && (now - last_exit_tap) < 500ULL) clean_exit();
                last_exit_tap = now;
            }
        }
    }

    rescan_hotplug_inputs(0);

    /* 2. Keyboard (USB + BT hotplug, up to 8 evdev devices) */
    for (int i = 0; i < MAX_NES_KBDS; i++) {
        if (g_kbd_fds[i] < 0) continue;
        struct input_event ev;
        for (;;) {
            ssize_t n = read(g_kbd_fds[i], &ev, sizeof(ev));
            if (n == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_KEY && (ev.value == 0 || ev.value == 1)) {
                    if (ev.code == KEY_ESC && ev.value == 1) clean_exit();
                    int bit = 0;
                    switch (ev.code) {
                        case KEY_UP:    case KEY_W: bit = BTN_UP; break;
                        case KEY_DOWN:  case KEY_S: bit = BTN_DOWN; break;
                        case KEY_LEFT:  case KEY_A: bit = BTN_LEFT; break;
                        case KEY_RIGHT: case KEY_D: bit = BTN_RIGHT; break;
                        case KEY_Z: case KEY_SPACE: case KEY_J: bit = BTN_A; break;
                        case KEY_X: case KEY_LEFTCTRL: case KEY_K: bit = BTN_B; break;
                        case KEY_ENTER: case KEY_KPENTER: bit = BTN_START; break;
                        case KEY_RIGHTSHIFT: case KEY_TAB: bit = BTN_SELECT; break;
                        default: break;
                    }
                    if (bit) {
                        if (ev.value) g_kbd_mask |= bit;
                        else g_kbd_mask &= ~bit;
                    }
                }
            } else {
                if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
                    close(g_kbd_fds[i]); g_kbd_fds[i] = -1; g_kbd_ev[i] = -1;
                }
                break;
            }
        }
    }

    /* 3. USB/BT Gamepad 1 (/dev/input/js0 -> Player 1) & Gamepad 2 (/dev/input/js1 -> Player 2) */
    int *js_fds[2] = {&g_js_fd, &g_js2_fd};
    int *js_masks[2] = {&g_js_mask, &g_js2_mask};
    for (int p = 0; p < 2; p++) {
        int fd = *js_fds[p];
        if (fd < 0) continue;
        struct js_event je;
        for (;;) {
            ssize_t n = read(fd, &je, sizeof(je));
            if (n != (ssize_t)sizeof(je)) {
                if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
                    close(fd); *js_fds[p] = -1; *js_masks[p] = 0;
                }
                break;
            }
            uint8_t t = je.type & ~JS_EVENT_INIT;
            if (t == JS_EVENT_AXIS) {
                if (je.number == 0 || je.number == 6) {
                    *js_masks[p] &= ~(BTN_LEFT | BTN_RIGHT);
                    if (je.value < -15000) *js_masks[p] |= BTN_LEFT;
                    else if (je.value > 15000) *js_masks[p] |= BTN_RIGHT;
                } else if (je.number == 1 || je.number == 7) {
                    *js_masks[p] &= ~(BTN_UP | BTN_DOWN);
                    if (je.value < -15000) *js_masks[p] |= BTN_UP;
                    else if (je.value > 15000) *js_masks[p] |= BTN_DOWN;
                }
            } else if (t == JS_EVENT_BUTTON) {
                int bit = 0;
                if (je.number == 0 || je.number == 3) bit = BTN_A;       /* Xbox A / Y = Jump/Fire */
                else if (je.number == 1 || je.number == 2) bit = BTN_B;  /* Xbox B / X = Run/Fire */
                else if (je.number == 7) bit = BTN_START;
                else if (je.number == 6) bit = BTN_SELECT;
                if (bit) {
                    if (je.value) *js_masks[p] |= bit;
                    else *js_masks[p] &= ~bit;
                }
                if (p == 0 && ((*js_masks[0]) & (BTN_START | BTN_SELECT)) == (BTN_START | BTN_SELECT)) clean_exit();
            }
        }
    }

    /* Smart 2-Player Routing:
     * - When Gamepad 1 (Xbox) is connected: P1 = Xbox + Touch, P2 = Keyboard (+ Gamepad 2)
     * - When no Gamepad is connected:       P1 = Keyboard + Touch, P2 = Gamepad 2 */
    int cur_p1 = (g_js_fd >= 0) ? (g_touch_mask | g_js_mask) : (g_touch_mask | g_kbd_mask);
    int cur_p2 = (g_js_fd >= 0) ? (g_kbd_mask | g_js2_mask)  : g_js2_mask;

    int diff1 = cur_p1 ^ g_prev_mask;
    if (diff1) {
        static const struct { int mask; int ev; } map1[8] = {
            {BTN_UP, event_joypad1_up}, {BTN_DOWN, event_joypad1_down},
            {BTN_LEFT, event_joypad1_left}, {BTN_RIGHT, event_joypad1_right},
            {BTN_A, event_joypad1_a}, {BTN_B, event_joypad1_b},
            {BTN_SELECT, event_joypad1_select}, {BTN_START, event_joypad1_start},
        };
        for (int i = 0; i < 8; i++) {
            if (diff1 & map1[i].mask) {
                event_t evh = event_get(map1[i].ev);
                if (evh) evh((cur_p1 & map1[i].mask) ? INP_STATE_MAKE : INP_STATE_BREAK);
            }
        }
        g_prev_mask = cur_p1;
    }

    int diff2 = cur_p2 ^ g_prev_p2_mask;
    if (diff2) {
        static const struct { int mask; int ev; } map2[8] = {
            {BTN_UP, event_joypad2_up}, {BTN_DOWN, event_joypad2_down},
            {BTN_LEFT, event_joypad2_left}, {BTN_RIGHT, event_joypad2_right},
            {BTN_A, event_joypad2_a}, {BTN_B, event_joypad2_b},
            {BTN_SELECT, event_joypad2_select}, {BTN_START, event_joypad2_start},
        };
        for (int i = 0; i < 8; i++) {
            if (diff2 & map2[i].mask) {
                event_t evh = event_get(map2[i].ev);
                if (evh) evh((cur_p2 & map2[i].mask) ? INP_STATE_MAKE : INP_STATE_BREAK);
            }
        }
        g_prev_p2_mask = cur_p2;
    }
}

void osd_getmouse(int *x, int *y, int *b) { (void)x; (void)y; (void)b; }
void osd_fullname(char *full, const char *sh) { strncpy(full, sh, PATH_MAX); }
char *osd_newextension(char *s, char *ext) { (void)ext; return s; }
int osd_makesnapname(char *fn, int len) { (void)fn; (void)len; return -1; }

int osd_init(void)
{
    init_fb_and_inputs();
    for (int dy = 0; dy < VIEW_H; dy++) {
        g_y_lut[dy] = 8 + (dy * 224) / VIEW_H;
        if (g_y_lut[dy] >= NES_VISIBLE_HEIGHT) g_y_lut[dy] = NES_VISIBLE_HEIGHT - 1;
    }
    /* Probe /dev/hanos_ppa for PPA SRM 800x476 edge-to-edge fullscreen scaling */
    if (g_ppa_fd < 0) {
        g_ppa_fd = open("/dev/hanos_ppa", O_RDWR);
        if (g_ppa_fd >= 0) {
            struct hanos_ppa_info pi;
            memset(&pi, 0, sizeof(pi));
            if (ioctl(g_ppa_fd, HANOS_PPA_IOC_INFO, &pi) == 0 && pi.buf_size >= (uint32_t)(256 * 224 * 2)) {
                void *m = mmap(NULL, pi.buf_size, PROT_READ | PROT_WRITE, MAP_SHARED, g_ppa_fd, 0);
                if (m != MAP_FAILED) {
                    g_ppa_stage = (uint16_t *)m;
                    g_ppa_srm_ok = 1;
                }
            }
            if (!g_ppa_srm_ok) { close(g_ppa_fd); g_ppa_fd = -1; }
        }
    }

    if (g_fb) {
        fb_fill_rect(0, 0, FB_W - 1, FB_H - 1, rgb565(9, 7, 9));
        if (!g_ppa_srm_ok) {
            fb_fill_rect(VIEW_X - 2, VIEW_Y - 2, VIEW_X + VIEW_W + 1, VIEW_Y + VIEW_H + 1, rgb565(220, 38, 38));
            fb_fill_rect(VIEW_X, VIEW_Y, VIEW_X + VIEW_W - 1, VIEW_Y + VIEW_H - 1, 0x0000);
        }
    }
    audio_init_hw();
    return 0;
}

void osd_shutdown(void)
{
    g_tmr_run = 0;
    audio_stop_hw();
}

int osd_main(int argc, char *argv[])
{
    (void)argc; (void)argv;
    config.filename = configfilename;
    return main_loop("rom", system_autodetect);
}

int main(int argc, char **argv)
{
    init_fb_and_inputs();
    char rom_path[256] = {0};
    if (argc >= 2 && argv[1][0]) {
        snprintf(rom_path, sizeof(rom_path), "%s", argv[1]);
    } else if (!pick_rom_interactive(rom_path, sizeof(rom_path))) {
        return 0;
    }

    FILE *f = fopen(rom_path, "rb");
    if (!f) return 1;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 16 || sz > 2 * 1024 * 1024) { fclose(f); return 1; }
    g_rom_data = (uint8_t *)malloc((size_t)sz);
    if (!g_rom_data) { fclose(f); return 1; }
    g_rom_size = fread(g_rom_data, 1, (size_t)sz, f);
    fclose(f);

    return nofrendo_main(argc, argv);
}
