#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#define FB_W 800
#define FB_H 480
#define FB_BYTES (FB_W * FB_H * 2)
#define HANOS_INPUT_PORT 17700

typedef struct __attribute__((packed)) {
    uint8_t magic; /* 'H' */
    uint8_t type;  /* 1=move, 2=btn, 3=wheel, 4=key */
    int16_t x;
    int16_t y;
    int16_t arg1;
    int16_t arg2;
} hanos_remote_pkt_t;

static volatile sig_atomic_t g_run = 1;
static uint16_t *g_fb = NULL;
#define RLE_MAX_U16 (96 * 1024) /* 192 KB buffer (typical desktop frame is 20-45 KB) */
static uint16_t *g_rle_buf = NULL;
static int g_udp_fd = -1;
static struct sockaddr_in g_udp_dst;
static char g_pin[16] = "0607";

static void on_sig(int s) { (void)s; g_run = 0; }

static const char INDEX_HTML[] =
"<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>HanDesk — ESP32-S31 Remote Desktop</title><style>"
"*{box-sizing:border-box;margin:0;padding:0}body{background:#090709;color:#f8fafc;font-family:system-ui,sans-serif;display:flex;flex-direction:column;align-items:center;min-height:100vh;padding:12px}"
".bar{width:100%;max-width:820px;display:flex;justify-content:space-between;align-items:center;background:#151013;border:1px solid #7f1d1d;border-radius:12px;padding:10px 14px;margin-bottom:10px;gap:10px;flex-wrap:wrap}"
".brand{font-weight:700;color:#f59e0b;letter-spacing:.5px}.brand span{color:#dc2626}"
".stat{font-size:12px;color:#a1a1aa}button,select,input{background:#1d1619;color:#f8fafc;border:1px solid #452730;border-radius:8px;padding:6px 10px;font-size:13px}"
"button{cursor:pointer;background:#b91c1c;border-color:#dc2626;font-weight:600}button:hover{background:#dc2626}"
"button.sec{background:#1d1619;border-color:#452730}"
".wrap{position:relative;border:2px solid #7f1d1d;border-radius:10px;overflow:hidden;box-shadow:0 12px 40px rgba(0,0,0,.7);background:#000}"
"canvas{display:block;width:800px;height:480px;max-width:96vw;height:auto;cursor:crosshair;touch-action:none}"
".gate{position:fixed;inset:0;background:rgba(9,7,9,.94);display:flex;align-items:center;justify-content:center;z-index:20}"
".card{background:#151013;border:2px solid #b91c1c;border-radius:14px;padding:24px;width:300px;text-align:center}"
".card h2{color:#f59e0b;margin-bottom:8px}.card p{font-size:13px;color:#a1a1aa;margin-bottom:14px}"
".card input{width:100%;text-align:center;font-size:22px;letter-spacing:6px;margin-bottom:12px}"
"</style></head><body>"
"<div class='gate' id='gate'><div class='card'><h2>HanDesk Remote</h2>"
"<p>Enter 4-digit PIN shown on ESP32-S31 HanDesk window</p>"
"<input id='pin' maxlength='8' value='' placeholder='PIN' autofocus>"
"<button onclick='unlock()' style='width:100%;padding:10px'>Connect to HanOS</button>"
"<div id='gerr' style='color:#ef4444;font-size:12px;margin-top:8px'></div></div></div>"
"<div class='bar'><div class='brand'><span>HAN</span>DESK &bull; ESP32-S31 Linux</div>"
"<div class='stat' id='stat'>Disconnected</div><div style='display:flex;gap:6px;align-items:center'>"
"<select id='qual'><option value='1'>Full 800x480</option><option value='2' selected>Fast 400x240</option></select>"
"<button class='sec' onclick='window.open(\"http://\"+location.hostname+\":8088\",\"_blank\")'>Web Drop (:8088)</button>"
"<button class='sec' onclick='sendEv(4,0,0,27,0)'>ESC</button>"
"<button class='sec' onclick='paused=!paused;this.textContent=paused?\"Resume\":\"Pause\"'>Pause</button>"
"</div></div>"
"<div class='wrap'><canvas id='cv' width='800' height='480' tabindex='0'></canvas></div>"
"<script>"
"const cv=document.getElementById('cv'),ctx=cv.getContext('2d'),stat=document.getElementById('stat'),qual=document.getElementById('qual');"
"let PIN='',paused=false,fps=0,fc=0,ft=performance.now(),lastKB=0,lastMove=0;"
"const off=document.createElement('canvas'),octx=off.getContext('2d');"
"document.getElementById('pin').addEventListener('keydown',e=>{if(e.key==='Enter')unlock();});"
"async function unlock(){"
"  PIN=document.getElementById('pin').value.trim();"
"  const r=await fetch('/fb?pin='+encodeURIComponent(PIN)+'&q=2');"
"  if(!r.ok){document.getElementById('gerr').textContent='Invalid PIN';return;}"
"  document.getElementById('gate').style.display='none';cv.focus();loop();"
"}"
"function sendEv(t,x,y,a,b){if(!PIN)return;fetch(`/ev?pin=${encodeURIComponent(PIN)}&t=${t}&x=${x|0}&y=${y|0}&a=${a|0}&b=${b|0}`).catch(()=>{});}"
"function xy(e){const r=cv.getBoundingClientRect();return [Math.round((e.clientX-r.left)*800/r.width),Math.round((e.clientY-r.top)*480/r.height)];}"
"cv.addEventListener('contextmenu',e=>e.preventDefault());"
"cv.addEventListener('mousemove',e=>{const n=performance.now();if(n-lastMove<45)return;lastMove=n;const[x,y]=xy(e);sendEv(1,x,y,0,0);});"
"cv.addEventListener('mousedown',e=>{cv.focus();const[x,y]=xy(e);sendEv(2,x,y,e.button===2?1:0,1);});"
"cv.addEventListener('mouseup',e=>{const[x,y]=xy(e);sendEv(2,x,y,e.button===2?1:0,0);});"
"cv.addEventListener('wheel',e=>{e.preventDefault();const[x,y]=xy(e);sendEv(3,x,y,e.deltaY<0?1:-1,0);},{passive:false});"
"window.addEventListener('keydown',e=>{if(!PIN||document.getElementById('gate').style.display!=='none')return;"
"  let k=0;if(e.key==='Enter')k=10;else if(e.key==='Backspace')k=8;else if(e.key==='Escape')k=27;else if(e.key.length===1)k=e.key.charCodeAt(0);"
"  if(k){e.preventDefault();sendEv(4,0,0,k,0);}});"
"async function loop(){"
"  while(true){"
"    if(paused){await new Promise(r=>setTimeout(r,150));continue;}"
"    try{"
"      const r=await fetch('/fb?pin='+encodeURIComponent(PIN)+'&q='+qual.value);"
"      if(!r.ok){await new Promise(r=>setTimeout(r,300));continue;}"
"      const ab=await r.arrayBuffer();lastKB=(ab.byteLength/1024).toFixed(1);"
"      const u16=new Uint16Array(ab);if(u16[0]!==0x4448)continue;"
"      const w=u16[1],h=u16[2];"
"      if(off.width!==w||off.height!==h){off.width=w;off.height=h;}"
"      const id=octx.createImageData(w,h),dst=new Uint32Array(id.data.buffer);"
"      let p=0,tot=w*h;"
"      for(let i=4;i+1<u16.length&&p<tot;i+=2){"
"        const cnt=u16[i],px=u16[i+1];"
"        const R=((px>>8)&0xF8)|((px>>13)&7),G=((px>>3)&0xFC)|((px>>9)&3),B=((px<<3)&0xF8)|((px>>2)&7);"
"        const rgba=(0xFF000000|(B<<16)|(G<<8)|R)>>>0;"
"        let end=p+cnt;if(end>tot)end=tot;while(p<end)dst[p++]=rgba;"
"      }"
"      octx.putImageData(id,0,0);ctx.imageSmoothingEnabled=false;ctx.drawImage(off,0,0,800,480);"
"      fc++;const now=performance.now();if(now-ft>=1000){fps=Math.round(fc*1000/(now-ft));fc=0;ft=now;}"
"      stat.textContent=`LIVE ${w}x${h} | ${fps} FPS | ${lastKB} KB/frame`;"
"    }catch(e){stat.textContent='Reconnecting...';await new Promise(r=>setTimeout(r,400));}"
"  }"
"}"
"</script></body></html>";

static int send_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static bool query_param(const char *qs, const char *key, char *out, size_t out_sz)
{
    size_t klen = strlen(key);
    const char *p = qs;
    while (p && *p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            p += klen + 1;
            size_t i = 0;
            while (*p && *p != '&' && *p != ' ' && i + 1 < out_sz) {
                out[i++] = *p++;
            }
            out[i] = '\0';
            return true;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return false;
}

static size_t encode_fb_rle(int step)
{
    uint16_t w = (uint16_t)(FB_W / step);
    uint16_t h = (uint16_t)(FB_H / step);
    g_rle_buf[0] = 0x4448; /* 'H','D' */
    g_rle_buf[1] = w;
    g_rle_buf[2] = h;
    g_rle_buf[3] = 0;

    size_t out_i = 4;
    uint16_t run_px = g_fb[0];
    uint16_t run_len = 0;

    for (int y = 0; y < FB_H; y += step) {
        const uint16_t *row = g_fb + y * FB_W;
        for (int x = 0; x < FB_W; x += step) {
            uint16_t px = row[x];
            if (px == run_px && run_len < 65535U) {
                run_len++;
            } else {
                if (run_len > 0) {
                    if (out_i + 2 >= RLE_MAX_U16) return out_i * sizeof(uint16_t);
                    g_rle_buf[out_i++] = run_len;
                    g_rle_buf[out_i++] = run_px;
                }
                run_px = px;
                run_len = 1;
            }
        }
    }
    if (run_len > 0 && out_i + 2 < RLE_MAX_U16) {
        g_rle_buf[out_i++] = run_len;
        g_rle_buf[out_i++] = run_px;
    }
    return out_i * sizeof(uint16_t);
}

static void handle_client(int cfd)
{
    int one = 1;
    setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char req[1024];
    ssize_t r = recv(cfd, req, sizeof(req) - 1, 0);
    if (r <= 0) return;
    req[r] = '\0';

    char method[8] = {0}, uri[256] = {0};
    if (sscanf(req, "%7s %255s", method, uri) != 2) return;

    const char *qs = strchr(uri, '?');
    if (qs) qs++;

    if (strcmp(uri, "/") == 0 || strncmp(uri, "/index", 6) == 0) {
        char hdr[256];
        size_t blen = sizeof(INDEX_HTML) - 1;
        int hlen = snprintf(hdr, sizeof(hdr),
                            "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                            "Content-Length: %zu\r\nConnection: close\r\n\r\n", blen);
        send_all(cfd, hdr, (size_t)hlen);
        send_all(cfd, INDEX_HTML, blen);
        return;
    }

    char pin[16] = {0};
    if (!qs || !query_param(qs, "pin", pin, sizeof(pin)) || strcmp(pin, g_pin) != 0) {
        const char *unauth = "HTTP/1.1 403 Forbidden\r\nContent-Length: 9\r\nConnection: close\r\n\r\nBad PIN\r\n";
        send_all(cfd, unauth, strlen(unauth));
        return;
    }

    if (strncmp(uri, "/fb", 3) == 0) {
        char qstr[8] = "2";
        query_param(qs, "q", qstr, sizeof(qstr));
        int step = (atoi(qstr) == 1) ? 1 : 2;
        size_t blen = encode_fb_rle(step);
        char hdr[256];
        int hlen = snprintf(hdr, sizeof(hdr),
                            "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                            "Cache-Control: no-store\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                            blen);
        send_all(cfd, hdr, (size_t)hlen);
        send_all(cfd, g_rle_buf, blen);
    } else if (strncmp(uri, "/ev", 3) == 0) {
        char tv_s[16] = "0", xs[16] = "0", ys[16] = "0", as[16] = "0", bs[16] = "0";
        query_param(qs, "t", tv_s, sizeof(tv_s));
        query_param(qs, "x", xs, sizeof(xs));
        query_param(qs, "y", ys, sizeof(ys));
        query_param(qs, "a", as, sizeof(as));
        query_param(qs, "b", bs, sizeof(bs));
        hanos_remote_pkt_t pkt = {
            .magic = 0x48,
            .type  = (uint8_t)atoi(tv_s),
            .x     = (int16_t)atoi(xs),
            .y     = (int16_t)atoi(ys),
            .arg1  = (int16_t)atoi(as),
            .arg2  = (int16_t)atoi(bs),
        };
        sendto(g_udp_fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)&g_udp_dst, sizeof(g_udp_dst));
        const char *ok = "HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n";
        send_all(cfd, ok, strlen(ok));
    } else {
        const char *nf = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send_all(cfd, nf, strlen(nf));
    }
}

int main(int argc, char **argv)
{
    int port = 8080;
    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], "--pin") == 0) snprintf(g_pin, sizeof(g_pin), "%s", argv[i + 1]);
        else if (strcmp(argv[i], "--port") == 0) port = atoi(argv[i + 1]);
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    int fbfd = open("/dev/fb0", O_RDONLY);
    if (fbfd < 0) { perror("open /dev/fb0"); return 1; }
    g_fb = (uint16_t *)mmap(NULL, FB_BYTES, PROT_READ, MAP_SHARED, fbfd, 0);
    if (g_fb == MAP_FAILED) { perror("mmap /dev/fb0"); return 1; }

    /* 192 KB RLE output buffer (saves >1.3 MB RAM on ESP32-S31!) */
    g_rle_buf = (uint16_t *)malloc(RLE_MAX_U16 * sizeof(uint16_t));
    if (!g_rle_buf) { perror("malloc rle"); return 1; }

    g_udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&g_udp_dst, 0, sizeof(g_udp_dst));
    g_udp_dst.sin_family = AF_INET;
    g_udp_dst.sin_port = htons(HANOS_INPUT_PORT);
    g_udp_dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    int sfd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    sin.sin_addr.s_addr = INADDR_ANY;
    if (bind(sfd, (struct sockaddr *)&sin, sizeof(sin)) != 0 || listen(sfd, 8) != 0) {
        perror("bind/listen");
        return 1;
    }

    printf("handeskd listening on :%d (PIN=%s)\n", port, g_pin);
    fflush(stdout);

    while (g_run) {
        int cfd = accept(sfd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        handle_client(cfd);
        close(cfd);
    }

    close(sfd);
    close(g_udp_fd);
    free(g_rle_buf);
    munmap(g_fb, FB_BYTES);
    close(fbfd);
    return 0;
}
