#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "../../sdk/hanos_sdk.h"

typedef struct {
    const hanos_sdk_t *sdk;
    void *status_lbl;
    void *out_lbl;
} i2c_state_t;

static const char *identify_korvo_dev(int addr)
{
    switch (addr) {
        case 0x10: return "ES8389 Audio Codec (Korvo-1)";
        case 0x14: return "Goodix GT1158 Touch Controller (kernel driver)";
        case 0x18: return "ES8311 Audio Codec";
        case 0x3c: return "OV3660 / SSD1306 OLED";
        case 0x48: return "ADS1115 / TMP102 Sensor";
        case 0x5d: return "Goodix GT911/GT1158 Touch (alt)";
        case 0x68: return "SC101IOT 1MP DVP Camera / MPU6050";
        case 0x76:
        case 0x77: return "BME280 / BMP280 Env Sensor";
        default:   return "Unknown I2C Peripheral";
    }
}

static void do_scan(void *ud)
{
    i2c_state_t *st = (i2c_state_t *)ud;
    char out[1536];
    size_t pos = 0;
    int found = 0;

    /* Use i2cdetect -y -r 0 via SDK so kernel-bound UU devices (GT1158) are also shown cleanly */
    char raw[1024] = {0};
    st->sdk->run_cmd("i2cdetect -y -r 0 2>&1", raw, sizeof(raw));

    pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "Bus: /dev/i2c-0 (GPIO0 SDA / GPIO1 SCL)\n\n");
    for (int addr = 0x08; addr <= 0x77; addr++) {
        char pat1[8], pat2[8];
        snprintf(pat1, sizeof(pat1), " %02x", addr);
        snprintf(pat2, sizeof(pat2), ":%02x", addr);
        if (strstr(raw, pat1) || strstr(raw, pat2)) {
            found++;
            pos += (size_t)snprintf(out + pos, sizeof(out) - pos,
                                    "  [0x%02X]  %s\n", addr, identify_korvo_dev(addr));
        }
    }
    /* Check kernel-claimed UU at 0x14 */
    if (strstr(raw, "UU")) {
        found++;
        pos += (size_t)snprintf(out + pos, sizeof(out) - pos,
                                "  [0x14]  %s (UU)\n", identify_korvo_dev(0x14));
    }

    if (found == 0) {
        snprintf(out + pos, sizeof(out) - pos, "  No I2C devices detected.\n");
    }

    char smsg[96];
    snprintf(smsg, sizeof(smsg), "Scan complete: %d device(s) on /dev/i2c-0", found);
    st->sdk->set_label_text(st->status_lbl, smsg);
    st->sdk->set_label_text(st->out_lbl, out);
}

uint32_t hanos_plugin_abi(void) { return HANOS_ABI_VERSION; }

void *hanos_plugin_open(const hanos_sdk_t *sdk, void *body, void *win_ctx, const char *app_dir)
{
    (void)win_ctx; (void)app_dir;
    i2c_state_t *st = (i2c_state_t *)calloc(1, sizeof(i2c_state_t));
    if (!st) return NULL;
    st->sdk = sdk;

    sdk->set_flex_col(body, 8);

    void *top = sdk->make_panel(body, -100, 34, 0xFFFFFFFFU, 0);
    sdk->set_pad(top, 0);
    sdk->set_flex_row(top, 8);

    void *bscan = sdk->make_btn(top, "Scan I2C0", 0x0F766E, 108, 30);
    sdk->add_click_cb(bscan, do_scan, st);
    st->status_lbl = sdk->make_label(top, "Ready", 0xF59E0B, 12);

    void *box = sdk->make_panel(body, -100, 224, 0x080607, 8);
    sdk->set_scrollable(box, true);
    st->out_lbl = sdk->make_label(box, "Scanning...", 0xF8FAFC, 12);
    sdk->set_size(st->out_lbl, -100, 200);

    do_scan(st);
    return st;
}

void hanos_plugin_close(void *state)
{
    if (state) free(state);
}
