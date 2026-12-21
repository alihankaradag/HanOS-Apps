#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../../sdk/hanos_sdk.h"

typedef struct {
    const hanos_sdk_t *sdk;
    void *status_lbl;
    void *url_lbl;
    void *pin_lbl;
    void *toggle_btn;
    void *timer;
    char app_dir[128];
    char pin[16];
    bool running;
} desk_state_t;

static bool check_daemon_running(desk_state_t *st)
{
    char out[64] = {0};
    st->sdk->run_cmd("pidof handeskd 2>/dev/null", out, sizeof(out));
    return (out[0] >= '0' && out[0] <= '9');
}

static void refresh_ui(desk_state_t *st)
{
    st->running = check_daemon_running(st);
    char ip[48] = "0.0.0.0";
    st->sdk->get_ip(ip, sizeof(ip));

    char ubuf[96];
    snprintf(ubuf, sizeof(ubuf), "http://%s:8080", ip);
    st->sdk->set_label_text(st->url_lbl, ubuf);

    char pbuf[48];
    snprintf(pbuf, sizeof(pbuf), "PIN:  %s", st->pin);
    st->sdk->set_label_text(st->pin_lbl, pbuf);

    if (st->running) {
        st->sdk->set_label_text(st->status_lbl, "STATUS: ONLINE - Open URL in PC/Phone browser");
        st->sdk->set_btn_color(st->toggle_btn, 0x166534);
    } else {
        st->sdk->set_label_text(st->status_lbl, "STATUS: STOPPED - Tap Start to share desktop");
        st->sdk->set_btn_color(st->toggle_btn, 0xB91C1C);
    }
}

static void on_timer(void *ud) { refresh_ui((desk_state_t *)ud); }

static void start_daemon(desk_state_t *st)
{
    char cmd[480];
    snprintf(cmd, sizeof(cmd),
             "nft list chain inet filter input 2>/dev/null | grep -q 'dport 8080' || nft insert rule inet filter input tcp dport 8080 accept 2>/dev/null; "
             "killall handeskd 2>/dev/null; nohup '%s/handeskd' --pin '%s' --port 8080 </dev/null >/tmp/handeskd.log 2>&1 &",
             st->app_dir, st->pin);
    st->sdk->run_cmd(cmd, NULL, 0);
}

static void on_toggle_click(void *ud)
{
    desk_state_t *st = (desk_state_t *)ud;
    if (check_daemon_running(st)) {
        st->sdk->run_cmd("killall handeskd 2>/dev/null", NULL, 0);
    } else {
        start_daemon(st);
    }
    refresh_ui(st);
}

static void on_new_pin_click(void *ud)
{
    desk_state_t *st = (desk_state_t *)ud;
    unsigned int p = 1000U + ((unsigned int)time(NULL) * 7919U + (unsigned int)rand()) % 9000U;
    snprintf(st->pin, sizeof(st->pin), "%04u", p);
    if (check_daemon_running(st)) {
        start_daemon(st);
    }
    refresh_ui(st);
}

uint32_t hanos_plugin_abi(void) { return HANOS_ABI_VERSION; }

void *hanos_plugin_open(const hanos_sdk_t *sdk, void *body, void *win_ctx, const char *app_dir)
{
    (void)win_ctx;
    desk_state_t *st = (desk_state_t *)calloc(1, sizeof(desk_state_t));
    if (!st) return NULL;
    st->sdk = sdk;
    snprintf(st->app_dir, sizeof(st->app_dir), "%s", app_dir ? app_dir : "/root/HanOS/apps/handesk");
    strcpy(st->pin, "0607");

    sdk->set_flex_col(body, 8);

    void *hero = sdk->make_panel(body, -100, 128, 0x080607, 10);
    sdk->set_flex_col(hero, 6);

    void *hdr = sdk->make_label(hero, "HanDesk Remote Desktop", 0xDC2626, 16);
    sdk->set_size(hdr, -100, 22);
    sdk->set_text_align(hdr, 1);

    st->url_lbl = sdk->make_label(hero, "http://0.0.0.0:8080", 0x38BDF8, 16);
    sdk->set_size(st->url_lbl, -100, 22);
    sdk->set_text_align(st->url_lbl, 1);

    st->pin_lbl = sdk->make_label(hero, "PIN:  0607", 0xF59E0B, 24);
    sdk->set_size(st->pin_lbl, -100, 32);
    sdk->set_text_align(st->pin_lbl, 1);

    st->status_lbl = sdk->make_label(body, "Checking service...", 0xA1A1AA, 12);
    sdk->set_size(st->status_lbl, -100, 20);
    sdk->set_text_align(st->status_lbl, 1);

    void *brow = sdk->make_panel(body, -100, 42, 0xFFFFFFFFU, 0);
    sdk->set_pad(brow, 0);
    sdk->set_flex_row(brow, 10);

    st->toggle_btn = sdk->make_btn(brow, "Start / Stop", 0xB91C1C, 180, 36);
    sdk->add_click_cb(st->toggle_btn, on_toggle_click, st);

    void *bpin = sdk->make_btn(brow, "New PIN", 0x1D1619, 120, 36);
    sdk->add_click_cb(bpin, on_new_pin_click, st);

    /* Auto-start HanDesk daemon when user opens the app */
    if (!check_daemon_running(st)) {
        start_daemon(st);
    }
    refresh_ui(st);
    st->timer = sdk->create_timer(on_timer, 1500, st);
    return st;
}

void hanos_plugin_close(void *state)
{
    desk_state_t *st = (desk_state_t *)state;
    if (!st) return;
    if (st->timer) st->sdk->delete_timer(st->timer);
    free(st);
}
