#ifndef HANOS_SDK_H
#define HANOS_SDK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HANOS_ABI_VERSION 1U

typedef void (*hanos_cb_t)(void *user_data);

typedef struct hanos_sdk_s {
    uint32_t abi_version;
    uint32_t struct_size;
    const char *os_version;

    /* Layout & Theme Widgets */
    void *(*make_btn)(void *parent, const char *txt, uint32_t bg_hex, int w, int h);
    void *(*make_label)(void *parent, const char *txt, uint32_t color_hex, int font_px);
    void *(*make_panel)(void *parent, int w, int h, uint32_t bg_hex, int radius);
    void *(*make_textarea)(void *parent, int w, int h, const char *placeholder);
    void  (*set_flex_col)(void *obj, int pad_row);
    void  (*set_flex_row)(void *obj, int pad_col);
    void  (*set_size)(void *obj, int w, int h);
    void  (*set_pad)(void *obj, int pad);
    void  (*set_scrollable)(void *obj, bool en);
    void  (*set_text_align)(void *lbl, int align);

    /* Widget Mutation & Events */
    void  (*set_label_text)(void *lbl, const char *txt);
    void  (*set_btn_color)(void *btn, uint32_t bg_hex);
    const char *(*get_ta_text)(void *ta);
    void  (*set_ta_text)(void *ta, const char *txt);
    void  (*add_click_cb)(void *obj, hanos_cb_t cb, void *user_data);
    void  (*clear_children)(void *obj);

    /* On-screen Keyboard, Timers, System Helpers */
    void  (*show_keyboard)(void *ta);
    void  (*hide_keyboard)(void);
    void *(*create_timer)(hanos_cb_t cb, uint32_t period_ms, void *user_data);
    void  (*delete_timer)(void *timer);
    void  (*set_window_title)(void *win_ctx, const char *title);
    void  (*close_window)(void *win_ctx);
    void  (*get_ip)(char *buf, size_t len);
    int   (*run_cmd)(const char *cmd, char *out_buf, size_t out_len);
} hanos_sdk_t;

#endif /* HANOS_SDK_H */
