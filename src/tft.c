/*
 * tft.c — a small SPI display (ST7789, such as the 1.9" 320x170 IPS): the video, scaled to fill it (cropped, not
 * stretched), or the status screen when there is no video.
 * Wiring: SPI0 as /dev/spidev0.0 (SCLK GPIO 11, MOSI GPIO 10, CE0 GPIO 8), DC GPIO 24, RESET GPIO 25,
 * backlight GPIO 18 (lit once the first picture is on the display; GPIO 0-27 drive 16 mA, the most they can: the
 * backlight pin of many modules feeds the LEDs through a resistor only, and dims at the default 8 mA).
 * The ISP (bcm2835-codec-isp, V4L2 M2M) reads the decoder's buffer directly (dmabuf), crops and scales it and
 * converts it to RGB565. A thread sends the pictures over SPI as fast as the bus allows; a frame is offered to
 * the ISP only when the one before it was taken for sending, so the decoder never waits for the display.
 */
#include "tft.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/gpio.h>
#include <linux/spi/spidev.h>
#include <linux/videodev2.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define PIN_DC 24
#define PIN_RST 25
#define PIN_BL 18
#define SPI_HZ 66666667   /* the Pi divides its core clock (400 MHz) by an even number: 66.7 MHz, a little above the 62.5 the controller is specified for */
#define T_OUT V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE
#define T_CAP V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE

static int W, H, X0, Y0, madctl, started;
static int spi = -1, lines = -1;
static size_t chunk = 4096;   /* spidev's largest transfer (its bufsiz) */

static int xioctl(int fd, unsigned long req, void *arg) {
    int r;
    do r = ioctl(fd, req, arg); while (r < 0 && errno == EINTR);
    return r;
}

static double now_s(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec / 1e9; }

/* ---------------- the panel ---------------- */
enum { L_DC, L_RST, L_BL };   /* bits of the GPIO line request */

static void pin(int line, int v) {
    struct gpio_v2_line_values lv = {.bits = (uint64_t)(v != 0) << line, .mask = 1ull << line};
    xioctl(lines, GPIO_V2_LINE_SET_VALUES_IOCTL, &lv);
}

static int gpio_open(void) {
    int fd = open("/dev/gpiochip0", O_RDWR | O_CLOEXEC);
    if (fd < 0) return -1;
    struct gpio_v2_line_request r = {.offsets = {PIN_DC, PIN_RST, PIN_BL}, .num_lines = 3};
    r.config.flags = GPIO_V2_LINE_FLAG_OUTPUT;   /* all low: in reset, backlight off */
    snprintf(r.consumer, sizeof(r.consumer), "metastreamer-tft");
    int ok = xioctl(fd, GPIO_V2_GET_LINE_IOCTL, &r) == 0;
    close(fd);
    if (!ok) return -1;
    lines = r.fd;
    return 0;
}

/* GPIO 0-27 at 16 mA (the pads register of the BCM283x, its address from the device tree) */
static void gpio_drive_max(void) {
    uint32_t r[4] = {0};
    FILE *f = fopen("/proc/device-tree/soc/ranges", "rb");
    if (!f) return;
    size_t n = fread(r, 4, 4, f);
    fclose(f);
    if (n < 3) return;
    uint32_t base = __builtin_bswap32(r[1]) ? __builtin_bswap32(r[1]) : __builtin_bswap32(r[2]);   /* Pi 4: 2-cell address */
    int fd = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
    if (fd < 0) { perror("[tft] /dev/mem (GPIO drive stays 8 mA)"); return; }
    volatile uint32_t *pads = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, base + 0x100000);
    close(fd);
    if (pads == MAP_FAILED) { perror("[tft] pads (GPIO drive stays 8 mA)"); return; }
    pads[0x2C / 4] = 0x5A000000 | (pads[0x2C / 4] & 0x18) | 7;   /* password, keep slew and hysteresis, 16 mA */
    munmap((void *)pads, 4096);
}

static int spi_write(const void *p, size_t n) {
    const uint8_t *b = p;
    while (n) {
        size_t k = n < chunk ? n : chunk;
        struct spi_ioc_transfer t = {.tx_buf = (uintptr_t)b, .len = (uint32_t)k, .speed_hz = SPI_HZ, .bits_per_word = 8};
        if (xioctl(spi, SPI_IOC_MESSAGE(1), &t) < 0) return -1;
        b += k; n -= k;
    }
    return 0;
}

static int cmd(uint8_t c, const void *d, size_t n) {
    pin(L_DC, 0);
    if (spi_write(&c, 1) < 0) return -1;
    pin(L_DC, 1);
    return n ? spi_write(d, n) : 0;
}

static int panel_init(void) {
    pin(L_RST, 1); usleep(5000); pin(L_RST, 0); usleep(20000); pin(L_RST, 1); usleep(120000);
    if (cmd(0x01, NULL, 0) < 0) return -1;   /* software reset */
    usleep(150000);
    cmd(0x11, NULL, 0);                      /* out of sleep */
    usleep(120000);
    uint8_t v = 0x55; cmd(0x3A, &v, 1);      /* 16 bits per pixel */
    v = (uint8_t)madctl; cmd(0x36, &v, 1);   /* landscape */
    cmd(0x21, NULL, 0);                      /* IPS panels show the colours inverted otherwise */
    cmd(0x13, NULL, 0);                      /* normal display mode */
    return cmd(0x29, NULL, 0);               /* display on */
}

/* px: w x h at x, y, RGB565 big-endian */
static int panel_rect(int x, int y, int w, int h, const uint16_t *px) {
    x += X0; y += Y0;
    uint8_t ca[4] = {x >> 8, x & 255, (x + w - 1) >> 8, (x + w - 1) & 255};
    uint8_t ra[4] = {y >> 8, y & 255, (y + h - 1) >> 8, (y + h - 1) & 255};
    if (cmd(0x2A, ca, 4) < 0 || cmd(0x2B, ra, 4) < 0) return -1;
    return cmd(0x2C, px, (size_t)w * h * 2);
}
static int panel_draw(const uint16_t *px) { return panel_rect(0, 0, W, H, px); }

/* ---------------- pictures for the sending thread ---------------- */
static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static uint16_t *vid, *out;   /* the newest video frame; the picture being sent */
static uint16_t *vid_tmp;     /* an animation frame */
static int vid_new;           /* vid holds a frame not taken yet */
static double vid_t = -10;    /* when the last video frame came */
static const uint32_t *scr; static int scr_w, scr_h; static unsigned scr_gen;
/* animations on the status picture (the loader, the Wi-Fi bars): frames of w x h XRGB, x < 0 = none */
#define NANIM 4
static struct { const uint32_t *f; int n, w, h, x, y, ms; double next; } an[NANIM];
static double copy_s; static unsigned long copies;   /* CPU time of the copies from the ISP (under m) */

static uint16_t rgb565be(unsigned r, unsigned g, unsigned b) {
    uint16_t v = (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | b >> 3);
    return (uint16_t)(v >> 8 | v << 8);
}

/* the status screen, scaled down to fill the display (area average) */
static void downscale(const uint32_t *s, int sw, int sh, uint16_t *d) {
    int cw = sw, ch = sh;
    if ((long)sw * H > (long)sh * W) cw = sh * W / H; else ch = sw * H / W;
    int x0 = (sw - cw) / 2, y0 = (sh - ch) / 2;
    for (int y = 0; y < H; y++) {
        int ya = y0 + y * ch / H, yb = y0 + (y + 1) * ch / H;
        if (yb <= ya) yb = ya + 1;
        for (int x = 0; x < W; x++) {
            int xa = x0 + x * cw / W, xb = x0 + (x + 1) * cw / W;
            if (xb <= xa) xb = xa + 1;
            unsigned r = 0, g = 0, b = 0, n = (unsigned)((yb - ya) * (xb - xa));
            for (int yy = ya; yy < yb; yy++)
                for (const uint32_t *p = s + (size_t)yy * sw + xa, *e = p + (xb - xa); p < e; p++) {
                    r += *p >> 16 & 255; g += *p >> 8 & 255; b += *p & 255;
                }
            d[y * W + x] = rgb565be(r / n, g / n, b / n);
        }
    }
}

static void *sender(void *arg) {
    (void)arg;
    if (panel_init() < 0) { fprintf(stderr, "[tft] the display does not answer\n"); started = 0; return NULL; }
    unsigned shown_gen = 0;
    int status_shown = 0, lit = 0;
    double sent_t = now_s(), busy = 0; unsigned long frames = 0;
    for (;;) {
        pthread_mutex_lock(&m);
        int anim_due = 0;
        for (;;) {
            if (vid_new) break;
            double t = now_s(), wait = 0.25;
            if (scr && (!status_shown || scr_gen != shown_gen) && t - vid_t > 1.0) break;
            if (status_shown && scr_gen == shown_gen)
                for (int a = 0; a < NANIM; a++)
                    if (an[a].f && an[a].x >= 0) {
                        if (an[a].next <= t) anim_due = 1;
                        else if (an[a].next - t < wait) wait = an[a].next - t;
                    }
            if (anim_due) break;
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
            long ns = ts.tv_nsec + (long)(wait * 1e9);
            ts.tv_sec += ns / 1000000000; ts.tv_nsec = ns % 1000000000;
            pthread_cond_timedwait(&cv, &m, &ts);
        }
        if (!vid_new && anim_due) {   /* the next frame of each animation that is due, in its own window */
            double t = now_s();
            for (int a = 0; a < NANIM; a++) {
                if (!an[a].f || an[a].x < 0 || an[a].next > t) continue;
                int k = (int)(t * 1000 / an[a].ms) % an[a].n, n = an[a].w * an[a].h;
                const uint32_t *f = an[a].f + (size_t)k * n;
                for (int i = 0; i < n; i++) vid_tmp[i] = rgb565be(f[i] >> 16 & 255, f[i] >> 8 & 255, f[i] & 255);
                an[a].next = t + an[a].ms / 1000.0;
                int x = an[a].x, y = an[a].y, w = an[a].w, h = an[a].h;
                pthread_mutex_unlock(&m);
                panel_rect(x, y, w, h, vid_tmp);
                pthread_mutex_lock(&m);
            }
            pthread_mutex_unlock(&m);
            continue;
        }
        if (vid_new) {
            uint16_t *t = vid; vid = out; out = t; vid_new = 0;
            pthread_mutex_unlock(&m);
            status_shown = 0; frames++;
        } else {
            const uint32_t *s = scr; int sw = scr_w, sh = scr_h; unsigned g = scr_gen;
            pthread_mutex_unlock(&m);
            downscale(s, sw, sh, out);
            status_shown = 1; shown_gen = g;
        }
        double t1 = now_s();
        if (panel_draw(out) < 0) { perror("[tft] spi"); usleep(500000); continue; }
        busy += now_s() - t1;
        if (!lit) { pin(L_BL, 1); lit = 1; }
        double t = now_s();
        if (frames && t - sent_t > 10) {
            pthread_mutex_lock(&m);
            double cp = copies ? copy_s * 1000 / copies : 0;
            copy_s = 0; copies = 0;
            pthread_mutex_unlock(&m);
            printf("[tft] %.1f fps, %.1f ms per picture on the bus, %.2f ms to copy one\n", frames / (t - sent_t), busy * 1000 / frames, cp);
            frames = 0; sent_t = t; busy = 0;
        }
    }
    return NULL;
}

int tft_size(int *w, int *h) { *w = W; *h = H; return started; }

void tft_set_animation(int slot, const uint32_t *frames, int n, int fw, int fh, int x, int y, int frame_ms) {
    if (!started || slot < 0 || slot >= NANIM) return;
    if (x >= 0 && (n < 1 || frame_ms < 1 || x + fw > W || y < 0 || y + fh > H || fw * fh > W * H)) x = -1;
    pthread_mutex_lock(&m);
    an[slot].f = frames; an[slot].n = n; an[slot].w = fw; an[slot].h = fh; an[slot].x = x; an[slot].y = y;
    an[slot].ms = frame_ms; an[slot].next = 0;
    pthread_mutex_unlock(&m);
}

void tft_show_screen(const uint32_t *px, int w, int h) {
    if (!started) return;
    pthread_mutex_lock(&m);
    scr = px; scr_w = w; scr_h = h; scr_gen++;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&m);
}

/* ---------------- ISP: the decoder's frame -> W x H RGB565 ---------------- */
static int ifd = -1, isp_failed, isp_in, isp_out;   /* isp_in: it holds the input; isp_out: a result is due */
static uint32_t cfg[5];
/* the ISP's result: in a buffer from the CMA heap if there is one (cached for the CPU, so the copy below is fast),
 * else one of its own (not cached: about 4 ms more per frame on a Pi Zero) */
static void *cmap; static uint32_t clen, cbpl, cw, ch; static int cfd = -1, cmem = V4L2_MEMORY_MMAP;

static void isp_close(void) {
    if (ifd >= 0) close(ifd);   /* returns the dmabuf it held */
    if (cmap) munmap(cmap, clen);
    if (cfd >= 0) close(cfd);
    ifd = cfd = -1; cmap = NULL; isp_in = isp_out = 0; memset(cfg, 0, sizeof(cfg));
}

static int isp_open(void) {
    char path[32];
    for (int n = 0; n < 64; n++) {
        snprintf(path, sizeof(path), "/dev/video%d", n);
        int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        struct v4l2_capability c = {0};
        if (xioctl(fd, VIDIOC_QUERYCAP, &c) == 0 && strstr((char *)c.card, "isp")) return fd;
        close(fd);
    }
    return -1;
}

static int isp_setup(uint32_t bw, uint32_t bh, uint32_t bpl, uint32_t vw, uint32_t vh) {
    uint32_t want[5] = {bw, bh, bpl, vw, vh};
    if (ifd >= 0 && !memcmp(cfg, want, sizeof(cfg))) return 0;
    isp_close();
    if ((ifd = isp_open()) < 0) { fprintf(stderr, "[tft] ISP not found\n"); return -1; }
    struct v4l2_format fo = {.type = T_OUT};
    fo.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_YUV420; fo.fmt.pix_mp.width = bw; fo.fmt.pix_mp.height = bh;
    fo.fmt.pix_mp.num_planes = 1; fo.fmt.pix_mp.plane_fmt[0].bytesperline = bpl;
    fo.fmt.pix_mp.plane_fmt[0].sizeimage = bpl * bh * 3 / 2;
    if (xioctl(ifd, VIDIOC_S_FMT, &fo) < 0) { perror("[tft] isp s_fmt out"); return -1; }
    /* cover: scaled whole (the ISP ignores the position of a crop) to just cover the display; the copy for the
     * display takes the middle. Only the decoder's padding rows (1088 -> 1080) are cropped. */
    uint32_t ow = (uint32_t)W, oh = (uint32_t)H;
    if ((uint64_t)vw * H > (uint64_t)vh * W) ow = (uint32_t)(((uint64_t)H * vw + vh - 1) / vh + 1) & ~1u;
    else oh = (uint32_t)(((uint64_t)W * vh + vw - 1) / vw + 1) & ~1u;
    struct v4l2_format fc = {.type = T_CAP};
    fc.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_RGB565; fc.fmt.pix_mp.width = ow; fc.fmt.pix_mp.height = oh;
    fc.fmt.pix_mp.num_planes = 1;
    if (xioctl(ifd, VIDIOC_S_FMT, &fc) < 0 || fc.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_RGB565) {
        perror("[tft] isp s_fmt cap"); return -1;
    }
    cw = fc.fmt.pix_mp.width; ch = fc.fmt.pix_mp.height; cbpl = fc.fmt.pix_mp.plane_fmt[0].bytesperline;
    if (cw < (uint32_t)W || ch < (uint32_t)H) { fprintf(stderr, "[tft] ISP gives %ux%u\n", cw, ch); return -1; }
    struct v4l2_selection sel = {.type = V4L2_BUF_TYPE_VIDEO_OUTPUT, .target = V4L2_SEL_TGT_CROP,
                                 .r = {.left = 0, .top = 0, .width = vw, .height = vh}};
    xioctl(ifd, VIDIOC_S_SELECTION, &sel);
    struct v4l2_requestbuffers ro = {.count = 1, .type = T_OUT, .memory = V4L2_MEMORY_DMABUF};
    if (xioctl(ifd, VIDIOC_REQBUFS, &ro) < 0) { perror("[tft] isp reqbufs"); return -1; }
    cmem = V4L2_MEMORY_MMAP;
    int hfd = open("/dev/dma_heap/linux,cma", O_RDWR | O_CLOEXEC);
    if (hfd >= 0) {
        struct dma_heap_allocation_data a = {.len = (fc.fmt.pix_mp.plane_fmt[0].sizeimage + 4095) & ~4095u,
                                             .fd_flags = O_RDWR | O_CLOEXEC};
        struct v4l2_requestbuffers rc = {.count = 1, .type = T_CAP, .memory = V4L2_MEMORY_DMABUF};
        if (xioctl(hfd, DMA_HEAP_IOCTL_ALLOC, &a) == 0) {
            cfd = (int)a.fd; clen = (uint32_t)a.len;
            cmap = mmap(NULL, clen, PROT_READ, MAP_SHARED, cfd, 0);
            if (cmap == MAP_FAILED || xioctl(ifd, VIDIOC_REQBUFS, &rc) < 0 || !rc.count) {
                if (cmap != MAP_FAILED) munmap(cmap, clen);
                cmap = NULL; close(cfd); cfd = -1;
            } else cmem = V4L2_MEMORY_DMABUF;
        }
        close(hfd);
    }
    if (cmem == V4L2_MEMORY_MMAP) {
        struct v4l2_requestbuffers rc = {.count = 1, .type = T_CAP, .memory = V4L2_MEMORY_MMAP};
        if (xioctl(ifd, VIDIOC_REQBUFS, &rc) < 0 || !rc.count) { perror("[tft] isp reqbufs"); return -1; }
        struct v4l2_plane pl[1] = {{0}};
        struct v4l2_buffer b = {.type = T_CAP, .memory = V4L2_MEMORY_MMAP, .index = 0, .m.planes = pl, .length = 1};
        if (xioctl(ifd, VIDIOC_QUERYBUF, &b) < 0) { perror("[tft] isp querybuf"); return -1; }
        cmap = mmap(NULL, pl[0].length, PROT_READ, MAP_SHARED, ifd, pl[0].m.mem_offset);
        if (cmap == MAP_FAILED) { cmap = NULL; perror("[tft] isp mmap"); return -1; }
        clen = pl[0].length;
    }
    int t = T_OUT, tc = T_CAP;
    if (xioctl(ifd, VIDIOC_STREAMON, &t) < 0 || xioctl(ifd, VIDIOC_STREAMON, &tc) < 0) { perror("[tft] isp streamon"); return -1; }
    memcpy(cfg, want, sizeof(cfg));
    printf("[tft] ISP: %ux%u -> %ux%u RGB565 (%s), the middle %dx%d shown\n", vw, vh, cw, ch,
           cmem == V4L2_MEMORY_DMABUF ? "CMA heap" : "its own buffer", W, H);
    return 0;
}

/* At most 30 frames a second (every other one of a 60 fps stream): each costs the Pi Zero about 1% of its CPU,
 * and at 60 the decoder falls behind (the video gets late, on HDMI too). A frame not sent yet is replaced by a
 * newer one. */
#define MIN_GAP 0.022   /* between 1 and 2 frames of 60 fps, so the jitter of 30 fps passes */
static double last_sub;
int tft_want_frame(void) {
    return started && !isp_failed && !isp_in && !isp_out && now_s() - last_sub >= MIN_GAP;
}

int tft_submit(int dmabuf, uint32_t size, uint32_t bw, uint32_t bh, uint32_t bpl, uint32_t vw, uint32_t vh) {
    if (isp_setup(bw, bh, bpl, vw, vh) < 0) {
        isp_close(); isp_failed = 1;
        fprintf(stderr, "[tft] no video on the display, status screen only\n");
        return -1;
    }
    struct v4l2_plane cp[1] = {{0}};
    if (cmem == V4L2_MEMORY_DMABUF) { cp[0].m.fd = cfd; cp[0].length = clen; }
    struct v4l2_buffer cb = {.type = T_CAP, .memory = cmem, .index = 0, .m.planes = cp, .length = 1};
    if (xioctl(ifd, VIDIOC_QBUF, &cb) < 0) { perror("[tft] isp qbuf cap"); return -1; }
    struct v4l2_plane pl[1] = {{0}};
    pl[0].m.fd = dmabuf; pl[0].length = size; pl[0].bytesused = bpl * bh * 3 / 2;
    struct v4l2_buffer b = {.type = T_OUT, .memory = V4L2_MEMORY_DMABUF, .index = 0, .m.planes = pl, .length = 1};
    if (xioctl(ifd, VIDIOC_QBUF, &b) < 0) {
        perror("[tft] isp qbuf");
        isp_close();   /* takes the capture buffer back too */
        return -1;
    }
    isp_in = isp_out = 1;
    last_sub = now_s();
    return 0;
}

int tft_isp_fd(void) { return isp_in || isp_out ? ifd : -1; }

int tft_isp_done(void) {
    if (isp_out) {
        struct v4l2_plane pl[1] = {{0}};
        struct v4l2_buffer b = {.type = T_CAP, .memory = cmem, .m.planes = pl, .length = 1};
        if (xioctl(ifd, VIDIOC_DQBUF, &b) == 0) {
            isp_out = 0;
            struct dma_buf_sync sy = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
            if (cfd >= 0) xioctl(cfd, DMA_BUF_IOCTL_SYNC, &sy);
            if (pl[0].bytesused && !(b.flags & V4L2_BUF_FLAG_ERROR)) {
                const uint8_t *src = (const uint8_t *)cmap + (size_t)(ch - (uint32_t)H) / 2 * cbpl + (size_t)(cw - (uint32_t)W) / 2 * 2;
                struct timespec c0, c1; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c0);
                pthread_mutex_lock(&m);
                /* each row in one block, then the bytes of two pixels swapped at a time */
                for (int y = 0; y < H; y++) {
                    uint32_t *d = (uint32_t *)(vid + (size_t)y * W);
                    memcpy(d, src + (size_t)y * cbpl, (size_t)W * 2);
                    for (int x = 0; x < W / 2; x++) d[x] = (d[x] & 0x00FF00FF) << 8 | (d[x] >> 8 & 0x00FF00FF);
                }
                vid_new = 1; vid_t = now_s(); clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c1);
                copy_s += (c1.tv_sec - c0.tv_sec) + (c1.tv_nsec - c0.tv_nsec) / 1e9; copies++;
                pthread_cond_signal(&cv);
                pthread_mutex_unlock(&m);
            }
            sy.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
            if (cfd >= 0) xioctl(cfd, DMA_BUF_IOCTL_SYNC, &sy);
        }
    }
    if (isp_in) {
        struct v4l2_plane pl[1] = {{0}};
        struct v4l2_buffer b = {.type = T_OUT, .memory = V4L2_MEMORY_DMABUF, .m.planes = pl, .length = 1};
        if (xioctl(ifd, VIDIOC_DQBUF, &b) == 0) { isp_in = 0; return 1; }
    }
    return 0;
}

void tft_isp_reset(void) { isp_close(); }

/* ---------------- start ---------------- */
int tft_start(const char *spec, int flip) {
    unsigned w, h, x = 0, y = 0;
    int n = sscanf(spec, "%ux%u+%u+%u", &w, &h, &x, &y);
    if (n != 2 && n != 4) return -1;
    if (n == 2) { x = w < 320 ? (320 - w) / 2 : 0; y = h < 240 ? (240 - h) / 2 : 0; }
    W = (int)w; H = (int)h; X0 = (int)x; Y0 = (int)y;
    madctl = flip ? 0xA0 : 0x60;   /* row/column exchange (landscape) + mirror */
    if ((spi = open("/dev/spidev0.0", O_RDWR | O_CLOEXEC)) < 0) { perror("[tft] /dev/spidev0.0"); return -1; }
    uint8_t mode = SPI_MODE_0; uint32_t hz = SPI_HZ;
    xioctl(spi, SPI_IOC_WR_MODE, &mode);
    xioctl(spi, SPI_IOC_WR_MAX_SPEED_HZ, &hz);
    FILE *f = fopen("/sys/module/spidev/parameters/bufsiz", "r");
    if (f) { unsigned long b; if (fscanf(f, "%lu", &b) == 1 && b >= 64) chunk = b; fclose(f); }
    gpio_drive_max();
    if (gpio_open() < 0) { perror("[tft] GPIO"); close(spi); spi = -1; return -1; }
    vid = calloc((size_t)W * H, 2); out = calloc((size_t)W * H, 2); vid_tmp = calloc((size_t)W * H, 2);
    if (!vid || !out || !vid_tmp) return -1;
    started = 1;
    pthread_t t;
    if (pthread_create(&t, NULL, sender, NULL) != 0) { started = 0; return -1; }
    pthread_detach(t);
    printf("[tft] %dx%d at %d,%d%s, SPI %u MHz\n", W, H, X0, Y0, flip ? ", turned" : "", SPI_HZ / 1000000);
    return 0;
}
