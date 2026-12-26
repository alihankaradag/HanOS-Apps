/*
 * HanOS Native Linux /dev/fb0 + ES8389 16 kHz APU + Touch/Keyboard/Gamepad Game Boy Emulator
 * Powered by Peanut-GB (MIT) + minigb_apu
 */
#define _GNU_SOURCE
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

#define AUDIO_SAMPLE_RATE 16000
#define MINIGB_APU_AUDIO_FORMAT_S16SYS
#include "minigb_apu.h"

static struct minigb_apu_ctx g_apu;

static uint8_t audio_read(const uint16_t addr)
{
    return minigb_apu_audio_read(&g_apu, addr);
}

static void audio_write(const uint16_t addr, const uint8_t val)
{
    minigb_apu_audio_write(&g_apu, addr, val);
}

#define ENABLE_LCD   1
#define ENABLE_SOUND 1
#define PEANUT_GB_HIGH_LCD_ACCURACY 0
#include "peanut_gb.h"

/* HanOS ES8389 Audio driver ioctls */
#define HANOS_AUDIO_MAGIC 'A'
struct hanos_audio_cfg { uint32_t sample_rate, channels, bits, flags; };
struct hanos_audio_buf { uint64_t data_ptr; uint32_t length; uint32_t written; };
#define HANOS_AUDIO_IOC_START _IOW(HANOS_AUDIO_MAGIC,  1, struct hanos_audio_cfg)
#define HANOS_AUDIO_IOC_STOP  _IO(HANOS_AUDIO_MAGIC,   2)
#define HANOS_AUDIO_IOC_WRITE _IOWR(HANOS_AUDIO_MAGIC, 3, struct hanos_audio_buf)
#define HANOS_AUDIO_IOC_PA    _IOW(HANOS_AUDIO_MAGIC,  4, uint32_t)

#define ES8389_ADDR  0x10
#define FB_W         800
#define FB_H         480
#define VIEW_W       480  /* 160 * 3 */
#define VIEW_H       432  /* 144 * 3 */
#define VIEW_X       160  /* (800 - 480) / 2 */
#define VIEW_Y       0
#define BAR_Y        434

static int       g_fb_fd = -1;
static uint16_t *g_fb = NULL;
static int       g_fb_stride_px = FB_W;
static size_t    g_fb_size = 0;

static int       g_touch_fd = -1;
static int       g_abs_max_x = FB_W - 1;
static int       g_abs_max_y = FB_H - 1;
static int       g_tx = 0, g_ty = 0;
static int       g_tdown = 0;

#define MAX_KBDS 8
static int       g_kbd_fds[MAX_KBDS] = {-1,-1,-1,-1,-1,-1,-1,-1};
static int       g_kbd_ev[MAX_KBDS]  = {-1,-1,-1,-1,-1,-1,-1,-1};
static int       g_js_fd = -1;
static uint64_t  g_last_scan_ms = 0;

static uint8_t   g_touch_mask = 0;
static uint8_t   g_kbd_mask = 0;
static uint8_t   g_js_mask = 0;
static int       g_active_tbtn = -1;
static volatile bool g_exit_req = false;
static int       g_pal_idx = 0;

/* ROM & Cart RAM */
static uint8_t  *g_rom = NULL;
static size_t    g_rom_sz = 0;
static uint8_t  *g_cram = NULL;
static size_t    g_cram_sz = 0;
static char      g_save_path[320] = {0};

/* Audio thread ring buffer (stereo int16 pairs) */
#define AUD_RB_SZ   8192U
#define AUD_RB_MASK (AUD_RB_SZ - 1U)
static int       g_aud_fd = -1;
static int       g_i2c_fd = -1;
static int16_t   g_aud_rb[AUD_RB_SZ];
static volatile uint32_t g_rb_w = 0;
static volatile uint32_t g_rb_r = 0;
static pthread_t g_aud_thr;
static volatile int g_aud_run = 0;

static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

/* 4 selectable retro palettes (DMG Olive, Pocket Gray, Amber Gold, GBC Crisp) */
static uint16_t g_pals[4][3][4];

static void init_palettes(void)
{
    /* 0: Classic DMG Olive Green */
    uint16_t dmg[4] = { rgb565(224,248,208), rgb565(136,192,112), rgb565(52,104,86), rgb565(8,24,32) };
    /* 1: Game Boy Pocket Crisp Gray */
    uint16_t pkt[4] = { rgb565(242,245,238), rgb565(168,176,164), rgb565(86,92,84), rgb565(18,20,18) };
    /* 2: Warm HanOS Amber */
    uint16_t amb[4] = { rgb565(255,240,192), rgb565(235,160,64), rgb565(145,55,35), rgb565(24,10,14) };
    /* 3: Super Game Boy / GBC Multi-layer (BG / OBJ0 / OBJ1) */
    uint16_t gbc_bg[4] = { rgb565(248,248,224), rgb565(120,200,140), rgb565(40,104,136), rgb565(16,20,40) };
    uint16_t gbc_o0[4] = { rgb565(255,255,255), rgb565(255,190,80),  rgb565(220,60,60),  rgb565(32,12,24) };
    uint16_t gbc_o1[4] = { rgb565(255,255,255), rgb565(110,210,255), rgb565(60,90,220),  rgb565(16,18,48) };

    for (int l = 0; l < 3; l++) {
        for (int s = 0; s < 4; s++) {
            g_pals[0][l][s] = dmg[s];
            g_pals[1][l][s] = pkt[s];
            g_pals[2][l][s] = amb[s];
        }
    }
    for (int s = 0; s < 4; s++) {
        g_pals[3][0][s] = gbc_o0[s];
        g_pals[3][1][s] = gbc_o1[s];
        g_pals[3][2][s] = gbc_bg[s];
    }
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

/* Minimal 5x7 font */
static const uint8_t *glyph5x7(char c)
{
    if (c >= 'a' && c <= 'z') c = (char)(c - 32);
    static const uint8_t tbl[][7] = {
        {0,0,0,0,0,0,0},
        {0x02,0x04,0x08,0x10,0x08,0x04,0x02}, /* < */
        {0x08,0x04,0x02,0x01,0x02,0x04,0x08}, /* > */
        {0x04,0x0E,0x15,0x04,0x04,0x04,0x04}, /* ^ */
        {0x04,0x04,0x04,0x04,0x15,0x0E,0x04}, /* v */
        {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}, /* A */
        {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}, /* B */
        {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}, /* C */
        {0x1E,0x11,0x11,0x11,0x11,0x11,0x1E}, /* D */
        {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}, /* E */
        {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}, /* F */
        {0x0E,0x11,0x10,0x17,0x11,0x11,0x0E}, /* G */
        {0x11,0x11,0x11,0x1F,0x11,0x11,0x11}, /* H */
        {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}, /* I */
        {0x07,0x02,0x02,0x02,0x12,0x12,0x0C}, /* J */
        {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, /* K */
        {0x10,0x10,0x10,0x10,0x10,0x10,0x1F}, /* L */
        {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}, /* M */
        {0x11,0x19,0x15,0x13,0x11,0x11,0x11}, /* N */
        {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}, /* O */
        {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}, /* P */
        {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}, /* Q */
        {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}, /* R */
        {0x0E,0x11,0x10,0x0E,0x01,0x11,0x0E}, /* S */
        {0x1F,0x04,0x04,0x04,0x04,0x04,0x04}, /* T */
        {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}, /* U */
        {0x11,0x11,0x11,0x11,0x11,0x0A,0x04}, /* V */
        {0x11,0x11,0x11,0x15,0x15,0x1B,0x11}, /* W */
        {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}, /* X */
        {0x11,0x11,0x0A,0x04,0x04,0x04,0x04}, /* Y */
        {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}, /* Z */
        {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, /* 0 */
        {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}, /* 1 */
        {0x0E,0x11,0x01,0x06,0x08,0x10,0x1F}, /* 2 */
        {0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E}, /* 3 */
        {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, /* 4 */
        {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}, /* 5 */
        {0x0E,0x10,0x1E,0x11,0x11,0x11,0x0E}, /* 6 */
        {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}, /* 7 */
        {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, /* 8 */
        {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}, /* 9 */
        {0,0,0,0,0,0x0C,0x0C},                /* . */
        {0,0,0,0x1F,0,0,0},                   /* - */
        {0,0,0x0C,0,0x0C,0,0},                /* : */
        {0x01,0x02,0x04,0x08,0x10,0,0},       /* / */
    };
    if (c == '<') return tbl[1];
    if (c == '>') return tbl[2];
    if (c == '^') return tbl[3];
    if (c == 'v' || c == 'V') return (c == 'v') ? tbl[4] : tbl[26];
    if (c >= 'A' && c <= 'Z') return tbl[5 + (c - 'A')];
    if (c >= '0' && c <= '9') return tbl[31 + (c - '0')];
    if (c == '.') return tbl[41];
    if (c == '-' || c == '_') return tbl[42];
    if (c == ':') return tbl[43];
    if (c == '/') return tbl[44];
    return tbl[0];
}

static void fb_fill_rect(int x1, int y1, int x2, int y2, uint16_t col)
{
    if (!g_fb) return;
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 >= FB_W) x2 = FB_W - 1;
    if (y2 >= FB_H) y2 = FB_H - 1;
    for (int y = y1; y <= y2; y++) {
        uint16_t *row = g_fb + y * g_fb_stride_px;
        for (int x = x1; x <= x2; x++) row[x] = col;
    }
}

static void fb_draw_text_2x(int cx, int cy, const char *s, uint16_t col)
{
    int n = (int)strlen(s);
    int x0 = cx - (n * 12) / 2;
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

static void fb_draw_text_left(int x0, int y0, const char *s, uint16_t col)
{
    int n = (int)strlen(s);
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

typedef struct {
    int x1, y1, x2, y2;
    const char *label;
    uint16_t bg;
    uint16_t border;
    uint8_t mask;
    uint8_t special; /* 1=exit, 2=palette */
} tbtn_t;

static const tbtn_t g_tbtns[10] = {
    {  8, BAR_Y,  80, BAR_Y + 42, "<",    0x2104, 0x630C, JOYPAD_LEFT,   0},
    { 86, BAR_Y, 158, BAR_Y + 42, "^",    0x2104, 0x630C, JOYPAD_UP,     0},
    {164, BAR_Y, 236, BAR_Y + 42, "v",    0x2104, 0x630C, JOYPAD_DOWN,   0},
    {242, BAR_Y, 314, BAR_Y + 42, ">",    0x2104, 0x630C, JOYPAD_RIGHT,  0},
    {326, BAR_Y, 398, BAR_Y + 42, "SEL",  0x18E3, 0x528A, JOYPAD_SELECT, 0},
    {404, BAR_Y, 476, BAR_Y + 42, "ST",   0x18E3, 0x528A, JOYPAD_START,  0},
    {488, BAR_Y, 560, BAR_Y + 42, "B",    0x8808, 0xE198, JOYPAD_B,      0},
    {566, BAR_Y, 638, BAR_Y + 42, "A",    0xA00A, 0xF81F, JOYPAD_A,      0},
    {648, BAR_Y, 714, BAR_Y + 42, "COL",  0x1A66, 0x3E72, 0,             2},
    {720, BAR_Y, 792, BAR_Y + 42, "EXIT", 0x5000, 0xD800, 0,             1},
};

static void draw_touch_bar(int hi)
{
    for (int i = 0; i < 10; i++) {
        const tbtn_t *b = &g_tbtns[i];
        uint16_t bg = (i == hi) ? b->border : b->bg;
        fb_fill_rect(b->x1, b->y1, b->x2, b->y2, b->border);
        fb_fill_rect(b->x1 + 2, b->y1 + 2, b->x2 - 2, b->y2 - 2, bg);
        fb_draw_text_2x((b->x1 + b->x2) / 2, (b->y1 + b->y2) / 2, b->label, 0xFFFF);
    }
}

/* ==================== ES8389 AUDIO THREAD ==================== */
static void es_w(uint8_t reg, uint8_t val)
{
    if (g_i2c_fd < 0) return;
    uint8_t b[2] = { reg, val };
    (void)write(g_i2c_fd, b, 2);
}

static void *aud_thread_fn(void *arg)
{
    (void)arg;
    int16_t chunk[512]; /* 256 stereo frames = 16 ms */
    while (g_aud_run) {
        uint32_t w = __atomic_load_n(&g_rb_w, __ATOMIC_ACQUIRE);
        uint32_t r = __atomic_load_n(&g_rb_r, __ATOMIC_RELAXED);
        uint32_t avail = w - r;
        if (avail < 512U) {
            usleep(2500);
            continue;
        }
        for (uint32_t i = 0; i < 512U; i++) {
            chunk[i] = g_aud_rb[(r + i) & AUD_RB_MASK];
        }
        __atomic_store_n(&g_rb_r, r + 512U, __ATOMIC_RELEASE);
        struct hanos_audio_buf ab = {
            .data_ptr = (uint64_t)(uintptr_t)chunk,
            .length   = (uint32_t)sizeof(chunk),
            .written  = 0,
        };
        if (g_aud_fd >= 0) ioctl(g_aud_fd, HANOS_AUDIO_IOC_WRITE, &ab);
    }
    return NULL;
}

static void gb_audio_init(void)
{
    minigb_apu_audio_init(&g_apu);
    g_aud_fd = open("/dev/hanos_audio", O_RDWR);
    if (g_aud_fd < 0) return;
    struct hanos_audio_cfg cfg = { .sample_rate = AUDIO_SAMPLE_RATE, .channels = 2, .bits = 16, .flags = 0 };
    if (ioctl(g_aud_fd, HANOS_AUDIO_IOC_START, &cfg) < 0) {
        close(g_aud_fd); g_aud_fd = -1; return;
    }
    g_i2c_fd = open("/dev/i2c-0", O_RDWR);
    if (g_i2c_fd >= 0 && ioctl(g_i2c_fd, I2C_SLAVE_FORCE, ES8389_ADDR) == 0) {
        es_w(0x00, 0x00); usleep(5000);
        es_w(0x20, 0x05); es_w(0x22, 0x00); es_w(0x23, 0x00); es_w(0x24, 0x00);
        es_w(0x70, 0x04); es_w(0x71, 0x00); es_w(0x72, 0x00); es_w(0x73, 0x80);
        es_w(0x01, 0x7F); es_w(0x02, 0x03); es_w(0x03, 0x03); es_w(0x04, 0x00);
        es_w(0x05, 0x00); es_w(0x06, 0x00); es_w(0x07, 0x00); es_w(0x08, 0x00);
        es_w(0x09, 0x01); es_w(0x0A, 0x01); es_w(0x0B, 0x00);
        es_w(0x40, 0x00); es_w(0x41, 0x02); es_w(0x42, 0x00); es_w(0x43, 0x00);
        es_w(0x44, 0x00); es_w(0x45, 0x08); es_w(0x46, 0x00); es_w(0x47, 0x00);
        es_w(0x48, 0x00); es_w(0x49, 0x00); es_w(0x4A, 0x00);
        es_w(0x60, 0x00); es_w(0x61, 0x00); es_w(0x62, 0x00);
        es_w(0x21, 0x00); es_w(0x60, 0x20); es_w(0x60, 0x00);
        es_w(0x64, 0xB8); es_w(0x65, 0xB8);
    }
    uint32_t pa = 1;
    ioctl(g_aud_fd, HANOS_AUDIO_IOC_PA, &pa);
    g_rb_w = g_rb_r = 0;
    g_aud_run = 1;
    pthread_create(&g_aud_thr, NULL, aud_thread_fn, NULL);
}

static void gb_audio_shutdown(void)
{
    if (g_aud_run) {
        g_aud_run = 0;
        pthread_join(g_aud_thr, NULL);
    }
    if (g_aud_fd >= 0) {
        uint32_t pa = 0;
        ioctl(g_aud_fd, HANOS_AUDIO_IOC_PA, &pa);
        ioctl(g_aud_fd, HANOS_AUDIO_IOC_STOP);
        close(g_aud_fd); g_aud_fd = -1;
    }
    if (g_i2c_fd >= 0) { close(g_i2c_fd); g_i2c_fd = -1; }
}

static void gb_audio_push_frame(void)
{
    if (g_aud_fd < 0 || !g_aud_run) return;
    static int16_t tmp[AUDIO_SAMPLES_TOTAL + 16];
    minigb_apu_audio_callback(&g_apu, tmp);
    uint32_t w = __atomic_load_n(&g_rb_w, __ATOMIC_RELAXED);
    uint32_t r = __atomic_load_n(&g_rb_r, __ATOMIC_ACQUIRE);
    if ((w - r) + AUDIO_SAMPLES_TOTAL > AUD_RB_SZ) return;
    for (unsigned i = 0; i < AUDIO_SAMPLES_TOTAL; i++) {
        g_aud_rb[(w + i) & AUD_RB_MASK] = (int16_t)(tmp[i] >> 1);
    }
    __atomic_store_n(&g_rb_w, w + AUDIO_SAMPLES_TOTAL, __ATOMIC_RELEASE);
}

/* ==================== PEANUT-GB CALLBACKS ==================== */
static uint8_t gb_rom_read_cb(struct gb_s *gb, const uint_fast32_t addr)
{
    (void)gb;
    return (addr < g_rom_sz) ? g_rom[addr] : 0xFF;
}

static uint8_t gb_cram_read_cb(struct gb_s *gb, const uint_fast32_t addr)
{
    (void)gb;
    return (g_cram && addr < g_cram_sz) ? g_cram[addr] : 0xFF;
}

static void gb_cram_write_cb(struct gb_s *gb, const uint_fast32_t addr, const uint8_t val)
{
    (void)gb;
    if (g_cram && addr < g_cram_sz) g_cram[addr] = val;
}

static void gb_error_cb(struct gb_s *gb, const enum gb_error_e err, const uint16_t val)
{
    (void)gb;
    fprintf(stderr, "Peanut-GB error %d @ 0x%04x\n", (int)err, val);
}

static void gb_lcd_draw_line(struct gb_s *gb, const uint8_t *pixels, const uint_fast8_t line)
{
    (void)gb;
    if (!g_fb || line >= LCD_HEIGHT) return;
    const uint16_t (*pal)[4] = g_pals[g_pal_idx & 3];
    static uint16_t linebuf[VIEW_W];

    for (int x = 0; x < LCD_WIDTH; x++) {
        uint8_t px = pixels[x];
        uint8_t layer = (px & 0x30) >> 4;
        if (layer > 2) layer = 2;
        uint16_t c = pal[layer][px & 3];
        int dx = x * 3;
        linebuf[dx]     = c;
        linebuf[dx + 1] = c;
        linebuf[dx + 2] = c;
    }

    int dy = VIEW_Y + line * 3;
    memcpy(g_fb + (dy + 0) * g_fb_stride_px + VIEW_X, linebuf, VIEW_W * 2);
    memcpy(g_fb + (dy + 1) * g_fb_stride_px + VIEW_X, linebuf, VIEW_W * 2);
    memcpy(g_fb + (dy + 2) * g_fb_stride_px + VIEW_X, linebuf, VIEW_W * 2);
}

/* ==================== INPUT HANDLING ==================== */
static bool test_bit_ul(const unsigned long *arr, int bit)
{
    return (arr[bit / (8 * sizeof(unsigned long))] & (1UL << (bit % (8 * sizeof(unsigned long))))) != 0;
}

static void scan_inputs_hotplug(void)
{
    uint64_t t = now_ms();
    if (g_last_scan_ms != 0 && (t - g_last_scan_ms) < 1200ULL) return;
    g_last_scan_ms = t;

    for (int idx = 1; idx <= 15; idx++) {
        bool already = false;
        for (int k = 0; k < MAX_KBDS; k++) {
            if (g_kbd_fds[k] >= 0 && g_kbd_ev[k] == idx) { already = true; break; }
        }
        if (already) continue;
        char p[32];
        snprintf(p, sizeof(p), "/dev/input/event%d", idx);
        int fd = open(p, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;
        unsigned long evb[2] = {0};
        unsigned long kb[(KEY_MAX / (8 * sizeof(unsigned long))) + 2];
        memset(kb, 0, sizeof(kb));
        bool used = false;
        if (ioctl(fd, EVIOCGBIT(0, sizeof(evb)), evb) >= 0 &&
            test_bit_ul(evb, EV_KEY) &&
            ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(kb)), kb) >= 0 &&
            test_bit_ul(kb, KEY_A) && test_bit_ul(kb, KEY_ENTER)) {
            for (int s = 0; s < MAX_KBDS; s++) {
                if (g_kbd_fds[s] < 0) { g_kbd_fds[s] = fd; g_kbd_ev[s] = idx; used = true; break; }
            }
        }
        if (!used) close(fd);
    }
    if (g_js_fd < 0) g_js_fd = open("/dev/input/js0", O_RDONLY | O_NONBLOCK);
}

static void poll_inputs(struct gb_s *gb)
{
    scan_inputs_hotplug();

    /* Touch */
    if (g_touch_fd >= 0) {
        struct input_event ev;
        bool chg = false;
        while (read(g_touch_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == EV_ABS) {
                if (ev.code == ABS_X || ev.code == ABS_MT_POSITION_X) {
                    g_tx = (g_abs_max_x > 0) ? (ev.value * (FB_W - 1)) / g_abs_max_x : ev.value;
                    chg = true;
                } else if (ev.code == ABS_Y || ev.code == ABS_MT_POSITION_Y) {
                    g_ty = (g_abs_max_y > 0) ? (ev.value * (FB_H - 1)) / g_abs_max_y : ev.value;
                    chg = true;
                } else if (ev.code == ABS_MT_TRACKING_ID) {
                    g_tdown = (ev.value >= 0); chg = true;
                }
            } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
                g_tdown = (ev.value != 0); chg = true;
            }
        }
        if (chg) {
            int hit = -1;
            if (g_tdown) {
                for (int i = 0; i < 10; i++) {
                    if (g_tx >= g_tbtns[i].x1 && g_tx <= g_tbtns[i].x2 &&
                        g_ty >= g_tbtns[i].y1 && g_ty <= g_tbtns[i].y2) { hit = i; break; }
                }
            }
            if (hit != g_active_tbtn) {
                g_active_tbtn = hit;
                g_touch_mask = 0;
                if (hit >= 0) {
                    if (g_tbtns[hit].special == 1) g_exit_req = true;
                    else if (g_tbtns[hit].special == 2) g_pal_idx = (g_pal_idx + 1) & 3;
                    else g_touch_mask = g_tbtns[hit].mask;
                }
                draw_touch_bar(g_active_tbtn);
            }
        }
    }

    /* Keyboards */
    for (int i = 0; i < MAX_KBDS; i++) {
        if (g_kbd_fds[i] < 0) continue;
        struct input_event ev;
        for (;;) {
            ssize_t n = read(g_kbd_fds[i], &ev, sizeof(ev));
            if (n == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_KEY && (ev.value == 0 || ev.value == 1)) {
                    if (ev.code == KEY_ESC && ev.value == 1) { g_exit_req = true; continue; }
                    if (ev.code == KEY_C && ev.value == 1) { g_pal_idx = (g_pal_idx + 1) & 3; continue; }
                    uint8_t m = 0;
                    switch (ev.code) {
                        case KEY_UP: case KEY_W: m = JOYPAD_UP; break;
                        case KEY_DOWN: case KEY_S: m = JOYPAD_DOWN; break;
                        case KEY_LEFT: case KEY_A: m = JOYPAD_LEFT; break;
                        case KEY_RIGHT: case KEY_D: m = JOYPAD_RIGHT; break;
                        case KEY_Z: case KEY_J: case KEY_SPACE: m = JOYPAD_A; break;
                        case KEY_X: case KEY_K: case KEY_LEFTCTRL: m = JOYPAD_B; break;
                        case KEY_ENTER: m = JOYPAD_START; break;
                        case KEY_RIGHTSHIFT: case KEY_LEFTSHIFT: case KEY_TAB: m = JOYPAD_SELECT; break;
                        default: break;
                    }
                    if (m) {
                        if (ev.value) g_kbd_mask |= m;
                        else g_kbd_mask &= (uint8_t)~m;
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

    /* Gamepad (/dev/input/js0) */
    if (g_js_fd >= 0) {
        struct js_event je;
        for (;;) {
            ssize_t n = read(g_js_fd, &je, sizeof(je));
            if (n != (ssize_t)sizeof(je)) {
                if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
                    close(g_js_fd); g_js_fd = -1; g_js_mask = 0;
                }
                break;
            }
            if (je.type & JS_EVENT_INIT) continue;
            uint8_t t = je.type & ~JS_EVENT_INIT;
            if (t == JS_EVENT_AXIS) {
                if (je.number == 0 || je.number == 6) {
                    g_js_mask &= (uint8_t)~(JOYPAD_LEFT | JOYPAD_RIGHT);
                    if (je.value < -12000) g_js_mask |= JOYPAD_LEFT;
                    else if (je.value > 12000) g_js_mask |= JOYPAD_RIGHT;
                } else if (je.number == 1 || je.number == 7) {
                    g_js_mask &= (uint8_t)~(JOYPAD_UP | JOYPAD_DOWN);
                    if (je.value < -12000) g_js_mask |= JOYPAD_UP;
                    else if (je.value > 12000) g_js_mask |= JOYPAD_DOWN;
                }
            } else if (t == JS_EVENT_BUTTON) {
                if (je.number == 3 && je.value) { g_pal_idx = (g_pal_idx + 1) & 3; continue; }
                if (je.number == 8 && je.value) { g_exit_req = true; continue; }
                uint8_t m = 0;
                if (je.number == 0) m = JOYPAD_A;
                else if (je.number == 1 || je.number == 2) m = JOYPAD_B;
                else if (je.number == 6) m = JOYPAD_SELECT;
                else if (je.number == 7) m = JOYPAD_START;
                if (m) {
                    if (je.value) g_js_mask |= m;
                    else g_js_mask &= (uint8_t)~m;
                }
            }
        }
    }

    /* Peanut-GB joypad is active-low (0 = pressed, 1 = released) */
    uint8_t pressed = g_touch_mask | g_kbd_mask | g_js_mask;
    gb->direct.joypad = (uint8_t)(~pressed);
}

/* ==================== ROM PICKER (32 ROMS) ==================== */
typedef struct { char name[64]; char path[256]; } rom_entry_t;

static int scan_gb_roms(rom_entry_t *list, int max_n)
{
    static const char *dirs[] = {
        "/root/Games/GB", "/root/HanOS/apps/gameboy", "/root/Downloads", "/root/Desktop"
    };
    int cnt = 0;
    for (int d = 0; d < 4 && cnt < max_n; d++) {
        DIR *dp = opendir(dirs[d]);
        if (!dp) continue;
        struct dirent *de;
        while ((de = readdir(dp)) != NULL && cnt < max_n) {
            size_t len = strlen(de->d_name);
            if (len < 4) continue;
            bool ok = (strcasecmp(de->d_name + len - 3, ".gb") == 0) ||
                      (len >= 5 && strcasecmp(de->d_name + len - 4, ".gbc") == 0);
            if (!ok) continue;
            /* Deduplicate by name */
            bool dup = false;
            for (int k = 0; k < cnt; k++) {
                if (strcasecmp(list[k].name, de->d_name) == 0) { dup = true; break; }
            }
            if (dup) continue;
            snprintf(list[cnt].name, sizeof(list[cnt].name), "%s", de->d_name);
            snprintf(list[cnt].path, sizeof(list[cnt].path), "%s/%s", dirs[d], de->d_name);
            cnt++;
        }
        closedir(dp);
    }
    return cnt;
}

static bool pick_rom_ui(char *out_path, size_t out_sz)
{
    rom_entry_t roms[32];
    int cnt = scan_gb_roms(roms, 32);
    if (cnt == 0) return false;
    if (cnt == 1) {
        snprintf(out_path, out_sz, "%s", roms[0].path);
        return true;
    }

    int sel = 0, top = 0, visible = 7;
    bool dirty = true;
    int prev_touch = 0;

    for (;;) {
        scan_inputs_hotplug();
        if (dirty) {
            dirty = false;
            fb_fill_rect(0, 0, FB_W - 1, FB_H - 1, rgb565(12, 10, 18));
            fb_fill_rect(40, 18, 760, 62, rgb565(67, 56, 202));
            fb_draw_text_2x(400, 40, "HANOS GAME BOY - SELECT ROM", 0xFFFF);

            if (sel < top) top = sel;
            if (sel >= top + visible) top = sel - visible + 1;

            for (int i = 0; i < visible && (top + i) < cnt; i++) {
                int idx = top + i;
                int y = 78 + i * 48;
                bool is_s = (idx == sel);
                fb_fill_rect(50, y, 750, y + 40, is_s ? rgb565(99, 102, 241) : rgb565(26, 22, 34));
                fb_fill_rect(52, y + 2, 748, y + 38, is_s ? rgb565(49, 46, 129) : rgb565(20, 17, 26));
                char label[48];
                snprintf(label, sizeof(label), "%c %s", is_s ? '>' : ' ', roms[idx].name);
                fb_draw_text_left(68, y + 13, label, is_s ? rgb565(250, 204, 21) : 0xFFFF);
            }

            fb_fill_rect(50, 424, 210, 468, rgb565(22, 163, 74));
            fb_draw_text_2x(130, 446, "PLAY", 0xFFFF);
            fb_fill_rect(590, 424, 750, 468, rgb565(185, 28, 28));
            fb_draw_text_2x(670, 446, "EXIT", 0xFFFF);
            fb_draw_text_2x(400, 446, "WEB DROP: /ROOT/GAMES/GB", rgb565(160, 160, 180));
        }

        /* Touch */
        if (g_touch_fd >= 0) {
            struct input_event ev;
            while (read(g_touch_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_ABS) {
                    if (ev.code == ABS_X || ev.code == ABS_MT_POSITION_X)
                        g_tx = (g_abs_max_x > 0) ? (ev.value * (FB_W - 1)) / g_abs_max_x : ev.value;
                    else if (ev.code == ABS_Y || ev.code == ABS_MT_POSITION_Y)
                        g_ty = (g_abs_max_y > 0) ? (ev.value * (FB_H - 1)) / g_abs_max_y : ev.value;
                    else if (ev.code == ABS_MT_TRACKING_ID) g_tdown = (ev.value >= 0);
                } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
                    g_tdown = (ev.value != 0);
                }
            }
            if (g_tdown && !prev_touch) {
                if (g_ty >= 424 && g_ty <= 468) {
                    if (g_tx >= 50 && g_tx <= 210) { snprintf(out_path, out_sz, "%s", roms[sel].path); return true; }
                    if (g_tx >= 590 && g_tx <= 750) return false;
                }
                for (int i = 0; i < visible && (top + i) < cnt; i++) {
                    int y = 78 + i * 48;
                    if (g_ty >= y && g_ty <= y + 40 && g_tx >= 50 && g_tx <= 750) {
                        if (sel == top + i) { snprintf(out_path, out_sz, "%s", roms[sel].path); return true; }
                        sel = top + i; dirty = true; break;
                    }
                }
            }
            prev_touch = g_tdown;
        }

        /* Keyboard */
        for (int i = 0; i < MAX_KBDS; i++) {
            if (g_kbd_fds[i] < 0) continue;
            struct input_event ev;
            while (read(g_kbd_fds[i], &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_KEY && ev.value == 1) {
                    if (ev.code == KEY_ESC) return false;
                    if (ev.code == KEY_UP || ev.code == KEY_W) { if (sel > 0) { sel--; dirty = true; } }
                    else if (ev.code == KEY_DOWN || ev.code == KEY_S) { if (sel + 1 < cnt) { sel++; dirty = true; } }
                    else if (ev.code == KEY_ENTER || ev.code == KEY_SPACE || ev.code == KEY_Z) {
                        snprintf(out_path, out_sz, "%s", roms[sel].path); return true;
                    }
                }
            }
        }

        /* Gamepad */
        if (g_js_fd >= 0) {
            struct js_event je;
            while (read(g_js_fd, &je, sizeof(je)) == (ssize_t)sizeof(je)) {
                if (je.type & JS_EVENT_INIT) continue;
                uint8_t t = je.type & ~JS_EVENT_INIT;
                if (t == JS_EVENT_AXIS && (je.number == 1 || je.number == 7)) {
                    if (je.value < -15000 && sel > 0) { sel--; dirty = true; }
                    else if (je.value > 15000 && sel + 1 < cnt) { sel++; dirty = true; }
                } else if (t == JS_EVENT_BUTTON && je.value == 1) {
                    if (je.number == 0 || je.number == 7) { snprintf(out_path, out_sz, "%s", roms[sel].path); return true; }
                    if (je.number == 1 || je.number == 6) return false;
                }
            }
        }

        usleep(16000);
    }
}

int main(int argc, char **argv)
{
    init_palettes();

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

    g_touch_fd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
    if (g_touch_fd >= 0) {
        struct input_absinfo ax, ay;
        if (ioctl(g_touch_fd, EVIOCGABS(ABS_X), &ax) == 0 && ax.maximum > 0) g_abs_max_x = ax.maximum;
        if (ioctl(g_touch_fd, EVIOCGABS(ABS_Y), &ay) == 0 && ay.maximum > 0) g_abs_max_y = ay.maximum;
    }

    char rom_path[320] = {0};
    if (argc > 1 && argv[1][0]) {
        snprintf(rom_path, sizeof(rom_path), "%s", argv[1]);
    } else if (!pick_rom_ui(rom_path, sizeof(rom_path))) {
        return 0;
    }

    FILE *rf = fopen(rom_path, "rb");
    if (!rf) { fprintf(stderr, "Cannot open ROM: %s\n", rom_path); return 1; }
    fseek(rf, 0, SEEK_END);
    long rsz = ftell(rf);
    fseek(rf, 0, SEEK_SET);
    if (rsz <= 0 || rsz > 4 * 1024 * 1024) { fclose(rf); return 1; }
    g_rom = (uint8_t *)malloc((size_t)rsz);
    if (!g_rom) { fclose(rf); return 1; }
    g_rom_sz = fread(g_rom, 1, (size_t)rsz, rf);
    fclose(rf);

    struct gb_s gb;
    enum gb_init_error_e ret = gb_init(&gb, gb_rom_read_cb, gb_cram_read_cb, gb_cram_write_cb, gb_error_cb, NULL);
    if (ret != GB_INIT_NO_ERROR) {
        fprintf(stderr, "gb_init failed: %d\n", (int)ret);
        free(g_rom);
        return 1;
    }

    g_cram_sz = gb_get_save_size(&gb);
    if (g_cram_sz > 0) {
        g_cram = (uint8_t *)calloc(1, g_cram_sz);
        snprintf(g_save_path, sizeof(g_save_path), "%s.sav", rom_path);
        FILE *sf = fopen(g_save_path, "rb");
        if (sf) { (void)fread(g_cram, 1, g_cram_sz, sf); fclose(sf); }
    }

    gb_init_lcd(&gb, gb_lcd_draw_line);
    gb_audio_init();

    /* Draw frame bezel & touch controls */
    fb_fill_rect(0, 0, FB_W - 1, FB_H - 1, rgb565(12, 10, 18));
    fb_fill_rect(VIEW_X - 4, 0, VIEW_X - 1, VIEW_H - 1, rgb565(79, 70, 229));
    fb_fill_rect(VIEW_X + VIEW_W, 0, VIEW_X + VIEW_W + 3, VIEW_H - 1, rgb565(79, 70, 229));
    fb_draw_text_2x(80, 190, "GAME", rgb565(165, 180, 252));
    fb_draw_text_2x(80, 214, "BOY",  rgb565(250, 204, 21));
    fb_draw_text_2x(720, 190, "C:PAL", rgb565(148, 163, 184));
    fb_draw_text_2x(720, 214, "ESC",   rgb565(148, 163, 184));
    draw_touch_bar(-1);

    struct timespec next_t;
    clock_gettime(CLOCK_MONOTONIC, &next_t);
    const long FRAME_NS = 16742706L; /* 59.7275 Hz authentic DMG refresh */

    while (!g_exit_req) {
        poll_inputs(&gb);
        gb_run_frame(&gb);
        gb_audio_push_frame();

        next_t.tv_nsec += FRAME_NS;
        if (next_t.tv_nsec >= 1000000000L) {
            next_t.tv_nsec -= 1000000000L;
            next_t.tv_sec += 1;
        }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next_t, NULL);
    }

    /* Save battery-backed SRAM on clean exit */
    if (g_cram && g_cram_sz > 0 && g_save_path[0]) {
        FILE *sf = fopen(g_save_path, "wb");
        if (sf) { fwrite(g_cram, 1, g_cram_sz, sf); fclose(sf); }
    }

    gb_audio_shutdown();
    if (g_cram) free(g_cram);
    free(g_rom);
    if (g_fb) munmap(g_fb, g_fb_size);
    if (g_fb_fd >= 0) close(g_fb_fd);
    return 0;
}
