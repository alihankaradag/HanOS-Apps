/*
 * HanOS Native ES8389 + /dev/hanos_audio 16 kHz Stereo 8-Channel DOOM SFX Mixer
 */
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "doomtype.h"
#include "i_sound.h"
#include "w_wad.h"
#include "z_zone.h"

/* Minimal ioctl definitions matching kernel/hanos_audio/hanos_audio.h */
#define HANOS_AUDIO_MAGIC 'A'
struct hanos_audio_cfg { uint32_t sample_rate, channels, bits, flags; };
struct hanos_audio_buf { uint64_t data_ptr; uint32_t length; uint32_t written; };
#define HANOS_AUDIO_IOC_START _IOW(HANOS_AUDIO_MAGIC,  1, struct hanos_audio_cfg)
#define HANOS_AUDIO_IOC_STOP  _IO(HANOS_AUDIO_MAGIC,   2)
#define HANOS_AUDIO_IOC_WRITE _IOWR(HANOS_AUDIO_MAGIC, 3, struct hanos_audio_buf)
#define HANOS_AUDIO_IOC_PA    _IOW(HANOS_AUDIO_MAGIC,  4, uint32_t)

#define ES8389_ADDR 0x10
#define MIX_SR      16000U
#define MAX_CH      8
#define CHUNK_FR    400 /* 25 ms @ 16 kHz -> 1600 bytes stereo 16-bit */

/* Exported DOOM config vars expected by m_config.c / s_sound.c */
int snd_samplerate = 16000;
int snd_cachesize = 2 * 1024 * 1024;
int snd_maxslicetime_ms = 28;
char *snd_musiccmd = "";
int snd_musicdevice = SNDDEVICE_NONE;
int snd_sfxdevice = SNDDEVICE_SB;

typedef struct {
    const uint8_t *pcm;
    uint32_t len;
    uint32_t pos_fp;   /* 16.16 fixed point */
    uint32_t step_fp;  /* (rate << 16) / MIX_SR */
    int vol_l;         /* 0..127 */
    int vol_r;         /* 0..127 */
    bool active;
} mix_ch_t;

static mix_ch_t g_ch[MAX_CH];
static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_thr;
static volatile bool g_aud_run = false;
static bool g_aud_inited = false;
static int g_aud_fd = -1;
static int g_i2c_fd = -1;
static bool g_use_prefix = true;

static int es_wr(int fd, uint8_t reg, uint8_t val)
{
    uint8_t b[2] = { reg, val };
    return (write(fd, b, 2) == 2) ? 0 : -1;
}

static int es_rd(int fd, uint8_t reg, uint8_t *val)
{
    if (write(fd, &reg, 1) != 1) return -1;
    return (read(fd, val, 1) == 1) ? 0 : -1;
}

static int es_upd(int fd, uint8_t reg, uint8_t mask, uint8_t val)
{
    uint8_t cur = 0;
    if (es_rd(fd, reg, &cur) < 0) return -1;
    cur = (uint8_t)((cur & ~mask) | (val & mask));
    return es_wr(fd, reg, cur);
}

static int read_hanos_vol(void)
{
    int v = 78;
    FILE *f = fopen("/root/HanOS/audio_vol.cfg", "r");
    if (f) {
        int r = 0;
        if (fscanf(f, "%d", &r) == 1 && r >= 0 && r <= 100) v = r;
        fclose(f);
    }
    return v;
}

static bool es8389_start_16k(void)
{
    g_aud_fd = open("/dev/hanos_audio", O_RDWR);
    if (g_aud_fd < 0) return false;
    g_i2c_fd = open("/dev/i2c-0", O_RDWR);
    if (g_i2c_fd < 0) { close(g_aud_fd); g_aud_fd = -1; return false; }
    if (ioctl(g_i2c_fd, I2C_SLAVE_FORCE, ES8389_ADDR) < 0 &&
        ioctl(g_i2c_fd, I2C_SLAVE, ES8389_ADDR) < 0) {
        close(g_i2c_fd); g_i2c_fd = -1; close(g_aud_fd); g_aud_fd = -1;
        return false;
    }

    struct hanos_audio_cfg cfg = { MIX_SR, 2, 16, 0 };
    if (ioctl(g_aud_fd, HANOS_AUDIO_IOC_START, &cfg) < 0) {
        close(g_i2c_fd); g_i2c_fd = -1; close(g_aud_fd); g_aud_fd = -1;
        return false;
    }
    usleep(10000);

    int fd = g_i2c_fd;
    /* Verified crystal-clear Korvo-1 ES8389 16 kHz Ratio=64 init */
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
    es_upd(fd, 0x01, 0x01, 0x00);
    es_upd(fd, 0x02, 0xC0, 0x40);
    es_upd(fd, 0x02, 0x03, 0x00);

    /* 16 kHz Ratio=64 clock table */
    es_wr(fd, 0x04, 0x00); es_wr(fd, 0x05, 0x45); es_wr(fd, 0x06, 0x24); es_wr(fd, 0x07, 0xC0);
    es_wr(fd, 0x08, 0x01); es_wr(fd, 0x09, 0xD1); es_wr(fd, 0x0A, 0x90); es_upd(fd, 0x0F, 0xC0, 0x00);
    es_wr(fd, 0x11, 0x00); es_wr(fd, 0x21, 0x1F); es_wr(fd, 0x22, 0x7F); es_wr(fd, 0x26, 0xBF);
    es_upd(fd, 0x30, 0xC0, 0xC0); es_wr(fd, 0x41, 0xFF); es_wr(fd, 0x42, 0x7F);
    es_upd(fd, 0x43, 0x81, 0x00); es_upd(fd, 0xF0, 0x73, 0x12); es_wr(fd, 0xF1, 0x00);
    es_wr(fd, 0x16, 0x12); es_wr(fd, 0x18, 0x31); es_wr(fd, 0x19, 0x0E);

    es_upd(fd, 0x0C, 0xE0, 0x00);
    es_upd(fd, 0x20, 0xFC, 0x60);
    es_upd(fd, 0x40, 0xFC, 0x60);

    es_wr(fd, 0x4D, 0x00);
    es_upd(fd, 0x69, 0x20, 0x20);
    es_wr(fd, 0x61, 0xD9);
    es_wr(fd, 0x64, 0x8F);
    es_wr(fd, 0x10, 0xE4);
    es_wr(fd, 0x00, 0x01);
    es_wr(fd, 0x03, 0xC3);
    es_wr(fd, 0x24, 0x6A);
    es_wr(fd, 0x25, 0x0A);

    for (int w = 0; w < 20; w++) {
        uint8_t f1 = 0;
        if (es_rd(fd, 0xF1, &f1) == 0 && (f1 & 0x0F) == 0x0D) break;
        usleep(10000);
    }

    int pct = read_hanos_vol();
    uint8_t vreg = (pct <= 0) ? 0 : (uint8_t)(110 + (pct * 81) / 100);
    es_wr(fd, 0x48, (uint8_t)(95 << 1));
    es_wr(fd, 0x46, vreg);
    es_wr(fd, 0x47, vreg);
    es_upd(fd, 0x20, 0x03, 0x00);
    es_upd(fd, 0x40, 0x03, 0x00);

    uint32_t pa = 1;
    (void)ioctl(g_aud_fd, HANOS_AUDIO_IOC_PA, &pa);
    return true;
}

static void *mixer_thread(void *arg)
{
    (void)arg;
    int16_t out[CHUNK_FR * 2];
    while (g_aud_run) {
        pthread_mutex_lock(&g_mtx);
        for (int i = 0; i < CHUNK_FR; i++) {
            int32_t l = 0, r = 0;
            for (int c = 0; c < MAX_CH; c++) {
                if (!g_ch[c].active) continue;
                uint32_t idx = g_ch[c].pos_fp >> 16;
                if (idx >= g_ch[c].len) {
                    g_ch[c].active = false;
                    continue;
                }
                int32_t s = ((int32_t)g_ch[c].pcm[idx] - 128) * 2; /* -256..+254 */
                l += s * g_ch[c].vol_l;
                r += s * g_ch[c].vol_r;
                g_ch[c].pos_fp += g_ch[c].step_fp;
            }
            if (l > 32767) l = 32767; else if (l < -32768) l = -32768;
            if (r > 32767) r = 32767; else if (r < -32768) r = -32768;
            out[i * 2]     = (int16_t)l;
            out[i * 2 + 1] = (int16_t)r;
        }
        pthread_mutex_unlock(&g_mtx);

        uint32_t off = 0, total = sizeof(out);
        while (g_aud_run && off < total) {
            struct hanos_audio_buf req;
            req.data_ptr = (uint64_t)(uintptr_t)((uint8_t *)out + off);
            req.length = total - off;
            req.written = 0;
            if (ioctl(g_aud_fd, HANOS_AUDIO_IOC_WRITE, &req) < 0) {
                usleep(4000);
                break;
            }
            if (req.written == 0) usleep(4000);
            else off += req.written;
        }
    }
    return NULL;
}

static void calc_pan(int vol, int sep, int *vl, int *vr)
{
    if (vol < 0) vol = 0; if (vol > 127) vol = 127;
    if (sep < 0) sep = 0; if (sep > 255) sep = 255;
    *vl = (vol * (255 - sep)) / 255;
    *vr = (vol * sep) / 255;
    /* Keep strong mono presence on small speakers */
    *vl = (*vl * 2 + vol) / 3;
    *vr = (*vr * 2 + vol) / 3;
}

void I_InitSound(boolean use_sfx_prefix)
{
    g_use_prefix = use_sfx_prefix ? true : false;
    if (g_aud_inited) return;
    memset(g_ch, 0, sizeof(g_ch));
    if (!es8389_start_16k()) return;
    g_aud_inited = true;
    g_aud_run = true;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 32768);
    if (pthread_create(&g_thr, &attr, mixer_thread, NULL) != 0) {
        g_aud_run = false;
    }
    pthread_attr_destroy(&attr);
}

void I_ShutdownSound(void)
{
    if (!g_aud_inited) return;
    g_aud_run = false;
    pthread_join(g_thr, NULL);
    if (g_aud_fd >= 0) {
        uint32_t pa = 0;
        (void)ioctl(g_aud_fd, HANOS_AUDIO_IOC_PA, &pa);
        (void)ioctl(g_aud_fd, HANOS_AUDIO_IOC_STOP);
        close(g_aud_fd);
        g_aud_fd = -1;
    }
    if (g_i2c_fd >= 0) {
        close(g_i2c_fd);
        g_i2c_fd = -1;
    }
    g_aud_inited = false;
}

int I_GetSfxLumpNum(sfxinfo_t *sfxinfo)
{
    char namebuf[16];
    if (sfxinfo->link != NULL) sfxinfo = sfxinfo->link;
    if (g_use_prefix) snprintf(namebuf, sizeof(namebuf), "ds%s", sfxinfo->name);
    else snprintf(namebuf, sizeof(namebuf), "%s", sfxinfo->name);
    return W_CheckNumForName(namebuf);
}

void I_UpdateSound(void) {}

void I_UpdateSoundParams(int channel, int vol, int sep)
{
    if (!g_aud_inited || channel < 0 || channel >= MAX_CH) return;
    pthread_mutex_lock(&g_mtx);
    calc_pan(vol, sep, &g_ch[channel].vol_l, &g_ch[channel].vol_r);
    pthread_mutex_unlock(&g_mtx);
}

int I_StartSound(sfxinfo_t *sfxinfo, int channel, int vol, int sep)
{
    if (!g_aud_inited || !sfxinfo || channel < 0 || channel >= MAX_CH) return -1;
    int lump = sfxinfo->lumpnum;
    if (lump < 0) return -1;
    int lumplen = W_LumpLength(lump);
    if (lumplen <= 8) return -1;
    const uint8_t *data = (const uint8_t *)W_CacheLumpNum(lump, PU_STATIC);
    if (!data) return -1;
    /* DOOM DMX SFX header: u16 fmt(3), u16 rate(11025), u32 samples */
    uint16_t fmt = (uint16_t)(data[0] | (data[1] << 8));
    uint16_t rate = (uint16_t)(data[2] | (data[3] << 8));
    uint32_t nsamp = (uint32_t)data[4] | ((uint32_t)data[5] << 8) |
                     ((uint32_t)data[6] << 16) | ((uint32_t)data[7] << 24);
    if (fmt != 3 || rate < 4000 || rate > 48000) return -1;
    if (nsamp > (uint32_t)(lumplen - 8)) nsamp = (uint32_t)(lumplen - 8);
    if (nsamp <= 32) return -1;

    pthread_mutex_lock(&g_mtx);
    g_ch[channel].pcm = data + 8 + 16; /* skip 16-byte DMX pad */
    g_ch[channel].len = nsamp > 32 ? (nsamp - 32) : nsamp;
    g_ch[channel].pos_fp = 0;
    g_ch[channel].step_fp = ((uint32_t)rate << 16) / MIX_SR;
    calc_pan(vol, sep, &g_ch[channel].vol_l, &g_ch[channel].vol_r);
    g_ch[channel].active = true;
    pthread_mutex_unlock(&g_mtx);
    return channel;
}

void I_StopSound(int channel)
{
    if (!g_aud_inited || channel < 0 || channel >= MAX_CH) return;
    pthread_mutex_lock(&g_mtx);
    g_ch[channel].active = false;
    pthread_mutex_unlock(&g_mtx);
}

boolean I_SoundIsPlaying(int channel)
{
    if (!g_aud_inited || channel < 0 || channel >= MAX_CH) return false;
    return g_ch[channel].active;
}

void I_PrecacheSounds(sfxinfo_t *sounds, int num_sounds) { (void)sounds; (void)num_sounds; }
void I_BindSoundVariables(void) {}

/* Music stubs (keeps RAM & CPU 100% focused on SFX + 25 FPS rendering) */
void I_InitMusic(void) {}
void I_ShutdownMusic(void) {}
void I_SetMusicVolume(int volume) { (void)volume; }
void I_PauseSong(void) {}
void I_ResumeSong(void) {}
void *I_RegisterSong(void *data, int len) { (void)data; (void)len; return NULL; }
void I_UnRegisterSong(void *handle) { (void)handle; }
void I_PlaySong(void *handle, boolean looping) { (void)handle; (void)looping; }
void I_StopSong(void) {}
boolean I_MusicIsPlaying(void) { return false; }
