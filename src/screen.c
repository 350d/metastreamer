/*
 * screen.c — the status screen: what the bridge is waiting for, as a row of steps (USB, goggles, air unit,
 * video), plus Wi-Fi and power. Drawn in software with the DJI OSD font and icons from assets/
 * (tools/gen-ui.py -> ui_assets.h), shown on HDMI under the video and served as /snapshot while there is no video.
 * The SPI display (tft.c) gets its own small version: the same font and icons at their size, fewer of them.
 */
#include "screen.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hdmi.h"
#include "jpeg.h"
#include "tft.h"
#include "ui_assets.h"

#define WHITE 0xFFFFFF
#define GREY 0x9A9A9A
#define DARK 0x5A5A5A
#define DARKER 0x333333
#define GREEN 0x00EE8B
#define ORANGE 0xEE8815
#define RED 0xF5222D

static uint32_t px[SCREEN_W * SCREEN_H];
static ScreenState cur;
static int drawn;
/* animations: frames of icons over the black background, played by HDMI in its own thread (hdmi_set_animation)
 * and by the splash; the JPEG shows the first frame */
typedef struct { const UiIcon *seq[32]; int n, ms, x, y; uint32_t *frames; } Anim;   /* x < 0: not on the screen */
static Anim anims[SCREEN_ANIMS], tanims[SCREEN_ANIMS];   /* the screen's; the SPI display's (smaller icons) */
static uint8_t *jpg; static size_t jpg_n; static int jpg_dirty = 1;
/* per row, the columns drawn on [ex0, ex1): what to clear before the next drawing, and all a copy needs to scale
 * (the rest is black). The ARM11 has no divide instruction: no divisions per pixel below. */
static uint16_t ex0[SCREEN_H], ex1[SCREEN_H];
/* where the drawing goes: the screen, or the SPI display's picture */
typedef struct { uint32_t *px; int w, h; uint16_t *ex0, *ex1; } Canvas;
static Canvas big = {px, SCREEN_W, SCREEN_H, ex0, ex1}, small, *cv = &big;

static void mark(int x, int y, int w, int h) {
    uint16_t *e0 = cv->ex0, *e1 = cv->ex1;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > cv->w) w = cv->w - x;
    if (y + h > cv->h) h = cv->h - y;
    for (int j = y; j < y + h && w > 0; j++) {
        if (e0[j] >= e1[j]) { e0[j] = x; e1[j] = x + w; continue; }
        if (x < e0[j]) e0[j] = x;
        if (x + w > e1[j]) e1[j] = x + w;
    }
}

static void blend(int x, int y, uint32_t rgb, unsigned a) {
    if (x < 0 || y < 0 || x >= cv->w || y >= cv->h || !a) return;
    uint32_t *d = &cv->px[y * cv->w + x];
    if (a >= 255) { *d = rgb; return; }
    uint32_t o = 0;
    for (int s = 0; s < 24; s += 8) {
        unsigned c = (rgb >> s & 255) * a + (*d >> s & 255) * (255 - a) + 128;
        o |= ((c + (c >> 8)) >> 8) << s;   /* c / 255, rounded */
    }
    *d = o;
}

static void rect(int x, int y, int w, int h, uint32_t rgb) {
    mark(x, y, w, h);
    for (int j = y; j < y + h; j++) for (int i = x; i < x + w; i++) blend(i, j, rgb, 255);
}

/* run-length pixels (count, then `size` bytes) into a w x h box at x, y */
static void icon(const UiIcon *ic, int x, int y) {
    const unsigned char *r = ic->rle;
    mark(x, y, ic->w, ic->h);
    for (int i = 0, n = ic->w * ic->h, cx = 0, cy = 0; i < n; r += 5)
        for (int k = 0; k < r[0]; k++, i++) {
            blend(x + cx, y + cy, (uint32_t)r[1] << 16 | r[2] << 8 | r[3], r[4]);
            if (++cx == ic->w) { cx = 0; cy++; }
        }
}

static const UiGlyph *glyph(const UiFont *f, unsigned char c) {
    return &f->g[(c < UI_FIRST || c > UI_LAST ? '?' : c) - UI_FIRST];
}

static int kern(const UiFont *f, char a, char b) {
    for (int i = 0; i < f->nkern; i++) if (f->kern[i][0] == a && f->kern[i][1] == b) return f->kern[i][2];
    return 0;
}

static int text_w(const UiFont *f, const char *s) {
    int w = 0;
    for (; *s; s++) w += glyph(f, (unsigned char)*s)->adv + kern(f, s[0], s[1]);
    return w;
}

/* left end of the text at x, baseline at y; returns where the next text would start */
static int text(const UiFont *f, int x, int y, const char *s, uint32_t rgb) {
    for (; *s; s++) {
        const UiGlyph *g = glyph(f, (unsigned char)*s);
        const unsigned char *r = g->rle;
        mark(x + g->x, y + g->y, g->w, g->h);
        for (int i = 0, n = g->w * g->h, cx = 0, cy = 0; i < n; r += 2)
            for (int k = 0; k < r[0]; k++, i++) {
                blend(x + g->x + cx, y + g->y + cy, rgb, r[1]);
                if (++cx == g->w) { cx = 0; cy++; }
            }
        x += g->adv + kern(f, s[0], s[1]);
    }
    return x;
}

static void text_c(const UiFont *f, int cx, int y, const char *s, uint32_t rgb) { text(f, cx - text_w(f, s) / 2, y, s, rgb); }

static void clear(void) {   /* what the last drawing left */
    for (int y = 0; y < cv->h; y++)
        if (cv->ex0[y] < cv->ex1[y]) memset(&cv->px[y * cv->w + cv->ex0[y]], 0, (cv->ex1[y] - cv->ex0[y]) * 4);
    memset(cv->ex0, 0, cv->h * sizeof(uint16_t)); memset(cv->ex1, 0, cv->h * sizeof(uint16_t));
}

static const char *const title[] = {"NO GOGGLES", "CONNECTING", "NO SIGNAL", "NO VIDEO"};

static void draw(const ScreenState *s) {
    clear();
    for (int a = 0; a < SCREEN_ANIMS; a++) anims[a].x = -1;
    static const char *const hint[] = {
        "TURN ON THE GOGGLES AND CONNECT THE PI TO THEIR USB PORT",
        "REGISTERING WITH THE GOGGLES",
        "TURN ON THE AIR UNIT",
        "WAITING FOR VIDEO FROM THE GOGGLES"};
    static const char *const step[] = {"SYSTEM", "USB", "GOGGLES", "AIR UNIT", "VIDEO"};
    int st = s->stage < STAGE_USB ? STAGE_USB : s->stage > STAGE_VIDEO ? STAGE_VIDEO : s->stage;

    /* grey until the goggles are registered */
    const UiIcon *g = s->reconnecting ? &UI_ICON_GLASSES_RED
                    : s->starting || st <= STAGE_GOGGLES ? &UI_ICON_GLASSES_GREY : &UI_ICON_GLASSES_WHITE;
    icon(g, (SCREEN_W - g->w) / 2, 380 - g->h);
    const char *t = s->starting ? "STARTING" : s->reconnecting ? "RECONNECTING" : title[st];
    const char *h = s->starting ? (s->boot_step[0] ? s->boot_step : "STARTING THE SYSTEM")
                  : s->reconnecting ? "THE GOGGLES STOPPED ANSWERING: RESTARTING USB" : hint[st];
    text_c(&UI_FONT_TITLE, SCREEN_W / 2, 500, t, WHITE);
    text_c(&UI_FONT_TEXT, SCREEN_W / 2, 570, h, GREY);

    /* steps: done, the one being waited for, still to come; lines between them */
    /* the line from the boot to the video: SYSTEM is the boot itself, its line fills as the init scripts finish */
    const int n = 5, y = 700, gap = 280, x0 = SCREEN_W / 2 - gap * (n - 1) / 2, len = gap - 68;
    int at = s->starting ? 0 : st + 1;   /* the step being waited for */
    for (int i = 0; i < n - 1; i++) {
        int x = x0 + i * gap + 34, done = i < at ? len : 0;
        if (s->starting && i == 0 && s->boot_total > 0)
            done = len * (s->boot_done > s->boot_total ? s->boot_total : s->boot_done) / s->boot_total;
        rect(x, y - 2, len, 4, DARKER);
        rect(x, y - 2, done, 4, GREEN);
    }
    for (int i = 0; i < n; i++) {
        int cx = x0 + i * gap;
        const UiIcon *ic = i < at ? &UI_ICON_STEP_DONE
                         : i > at ? &UI_ICON_STEP_PENDING
                         : s->reconnecting ? &UI_ICON_STEP_FAILED : anims[ANIM_LOADER].seq[0];
        icon(ic, cx - ic->w / 2, y - ic->h / 2);
        if (i == at && !s->reconnecting) { anims[ANIM_LOADER].x = cx - ic->w / 2; anims[ANIM_LOADER].y = y - ic->h / 2; }
        text_c(&UI_FONT_SMALL, cx, y + 70, step[i], i < at ? GREY : i > at ? DARK : WHITE);
    }

    if (s->undervoltage) {
        const UiIcon *w = s->undervoltage > 1 ? &UI_ICON_WARNING_RED : &UI_ICON_WARNING_ORANGE;
        const char *m = s->undervoltage > 1 ? "LOW VOLTAGE: THE POWER SUPPLY CANNOT KEEP UP"
                                            : "LOW VOLTAGE WAS DETECTED: CHECK THE POWER SUPPLY";
        int tw = text_w(&UI_FONT_SMALL, m), x = (SCREEN_W - tw - w->w - 16) / 2;
        icon(w, x, 880 - w->h / 2);
        text(&UI_FONT_SMALL, x + w->w + 16, 880 + 10, m, s->undervoltage > 1 ? RED : ORANGE);
    }

    /* bottom line: Wi-Fi and the address of the web page; the name on the right */
    static const UiIcon *const bars[4] = {&UI_ICON_WIFI0, &UI_ICON_WIFI1, &UI_ICON_WIFI2, &UI_ICON_WIFI3};
    const UiIcon *wi = s->wifi == WIFI_OFF ? &UI_ICON_WIFI_OFF : s->wifi == WIFI_ERROR ? &UI_ICON_WIFI_ERROR
                     : s->wifi == WIFI_SEARCHING ? anims[ANIM_WIFI].seq[0] : bars[s->wifi_level & 3];
    const int by = 1010;
    icon(wi, 60, by - 34);
    if (s->wifi == WIFI_SEARCHING) { anims[ANIM_WIFI].x = 60; anims[ANIM_WIFI].y = by - 34; }   /* bars going up and down */
    int tx = 60 + wi->w + 20;
    if (s->wifi == WIFI_OFF) text(&UI_FONT_SMALL, tx, by, "WI-FI OFF", GREY);
    else if (s->wifi == WIFI_SEARCHING) text(&UI_FONT_SMALL, tx, by, "WI-FI: CONNECTING", GREY);
    else if (s->wifi == WIFI_ERROR) {
        char m[sizeof(s->wifi_error) + 8];
        snprintf(m, sizeof(m), "WI-FI: %s", s->wifi_error);
        for (char *c = m; *c; c++) if ((unsigned char)*c < 32 || (unsigned char)*c > 126) *c = '?';
        text(&UI_FONT_SMALL, tx, by, m, RED);
    }
    else {
        char ssid[sizeof(s->ssid)];
        snprintf(ssid, sizeof(ssid), "%s", s->ssid);
        for (char *c = ssid; *c; c++) if ((unsigned char)*c < 32 || (unsigned char)*c > 126) *c = '?';
        tx = text(&UI_FONT_SMALL, tx, by, ssid, WHITE);
        text(&UI_FONT_SMALL, tx + 32, by, s->ip, GREY);
    }
    text(&UI_FONT_SMALL, SCREEN_W - 60 - text_w(&UI_FONT_SMALL, "METASTREAMER"), by, "METASTREAMER", DARK);
}

/* the SPI display: title, the steps, Wi-Fi and the address; icons and font at their size. Its animations
 * (positions in tax/tay) are played by tft.c. */
static int tax[SCREEN_ANIMS], tay[SCREEN_ANIMS];
static void draw_small(const ScreenState *s) {
    cv = &small;
    clear();
    for (int a = 0; a < SCREEN_ANIMS; a++) tax[a] = -1;
    int W = cv->w, H = cv->h, st = s->stage < STAGE_USB ? STAGE_USB : s->stage > STAGE_VIDEO ? STAGE_VIDEO : s->stage;
    /* the steps (as on the screen, without their names) span the width: the rest lines up with their ends */
    const int n = 5, y = 82;
    int gap = (W - 16 - UI_RING) / (n - 1);
    if (gap > 72) gap = 72;
    int x0 = W / 2 - gap * (n - 1) / 2, at = s->starting ? 0 : st + 1, len = gap - UI_RING - 8;
    int left = x0 - UI_RING / 2, right = x0 + gap * (n - 1) + (UI_RING + 1) / 2;

    const char *t = s->starting ? "STARTING" : s->reconnecting ? "RECONNECTING" : title[st];
    const UiFont *tf = text_w(&UI_FONT_TEXT, t) <= W - 8 ? &UI_FONT_TEXT : &UI_FONT_SMALL;
    const int ty = 38, cap = tf->size * 21 / 40;   /* baseline; capital height (21 of the font's 40 px) */
    text_c(tf, W / 2, ty, t, s->reconnecting ? RED : WHITE);
    if (s->undervoltage) {   /* at the right end, beside the title */
        const UiIcon *w = s->undervoltage > 1 ? &UI_ICON_WARNING_RED_S : &UI_ICON_WARNING_ORANGE_S;
        icon(w, right - w->w + (w->w - UI_RING) / 2, ty - cap / 2 - w->h / 2);
    }

    for (int i = 0; i < n - 1 && len > 0; i++) {
        int x = x0 + i * gap + UI_RING / 2 + 4, done = i < at ? len : 0;
        if (s->starting && i == 0 && s->boot_total > 0)
            done = len * (s->boot_done > s->boot_total ? s->boot_total : s->boot_done) / s->boot_total;
        rect(x, y - 2, len, 4, DARKER);
        rect(x, y - 2, done, 4, GREEN);
    }
    for (int i = 0; i < n; i++) {
        int cx = x0 + i * gap;
        const UiIcon *c = i < at ? &UI_ICON_STEP_DONE_S : i > at ? &UI_ICON_STEP_PENDING
                        : s->reconnecting ? &UI_ICON_STEP_FAILED_S : tanims[ANIM_LOADER].seq[0];
        icon(c, cx - c->w / 2, y - c->h / 2);
        if (i == at && !s->reconnecting) { tax[ANIM_LOADER] = cx - c->w / 2; tay[ANIM_LOADER] = y - c->h / 2; }
    }

    /* Wi-Fi: the icon under the first step, then the address (or what is wrong) */
    static const UiIcon *const bars[4] = {&UI_ICON_WIFI0_S, &UI_ICON_WIFI1_S, &UI_ICON_WIFI2_S, &UI_ICON_WIFI3_S};
    const UiIcon *wi = s->wifi == WIFI_OFF ? &UI_ICON_WIFI_OFF_S : s->wifi == WIFI_ERROR ? &UI_ICON_WIFI_ERROR_S
                     : s->wifi == WIFI_SEARCHING ? tanims[ANIM_WIFI].seq[0] : bars[s->wifi_level & 3];
    const int by = H - 22, scap = UI_FONT_SMALL.size * 21 / 40;
    int wx = left, wy = by - scap / 2 - wi->h / 2;
    icon(wi, wx, wy);
    if (s->wifi == WIFI_SEARCHING) { tax[ANIM_WIFI] = wx; tay[ANIM_WIFI] = wy; }
    char m[80];
    uint32_t col = GREY;
    if (s->wifi == WIFI_OFF) snprintf(m, sizeof(m), "WI-FI OFF");
    else if (s->wifi == WIFI_SEARCHING) snprintf(m, sizeof(m), "CONNECTING");
    else if (s->wifi == WIFI_ERROR) { snprintf(m, sizeof(m), "%s", s->wifi_error); col = RED; }
    else { snprintf(m, sizeof(m), "%s", s->ip); col = WHITE; }
    for (char *c = m; *c; c++) if ((unsigned char)*c < 32 || (unsigned char)*c > 126) *c = '?';
    int tx = wx + wi->w + 10;
    for (size_t k = strlen(m); k > 0 && tx + text_w(&UI_FONT_SMALL, m) > right; ) m[--k] = 0;   /* what fits */
    text(&UI_FONT_SMALL, tx, by, m, col);
    cv = &big;
}

/* the sequences, and their frames over the black background (before the first drawing: px is still black) */
static void anim_seqs(Anim *set, const UiIcon *const *wifi) {
    Anim *l = &set[ANIM_LOADER], *w = &set[ANIM_WIFI];
    l->n = UI_LOADER_FRAMES > 32 ? 32 : UI_LOADER_FRAMES; l->ms = 40;
    for (int k = 0; k < l->n; k++) l->seq[k] = UI_LOADER[k];
    w->ms = 250;   /* 0 1 2 3 2 1 ... */
    for (int k = 0; k < UI_WIFI_SEARCH_FRAMES; k++) w->seq[w->n++] = wifi[k];
    for (int k = UI_WIFI_SEARCH_FRAMES - 2; k > 0 && w->n < 32; k--) w->seq[w->n++] = wifi[k];
}

static void anims_init(void) {
    anim_seqs(anims, UI_WIFI_SEARCH);
    anim_seqs(tanims, UI_WIFI_SEARCH_S);
    for (int a = 0; a < 2 * SCREEN_ANIMS; a++) {
        Anim *an = a < SCREEN_ANIMS ? &anims[a] : &tanims[a - SCREEN_ANIMS];
        an->x = -1;
        int fw = an->seq[0]->w, fh = an->seq[0]->h;
        if (!(an->frames = calloc((size_t)an->n * fw * fh, 4))) continue;
        for (int k = 0; k < an->n; k++) {
            for (int y = 0; y < fh; y++) memset(px + y * SCREEN_W, 0, fw * 4);
            icon(an->seq[k], 0, 0);
            for (int y = 0; y < fh; y++) memcpy(an->frames + ((size_t)k * fh + y) * fw, px + y * SCREEN_W, fw * 4);
        }
    }
}

void screen_update(const ScreenState *s) {
    if (drawn && !memcmp(s, &cur, sizeof(cur))) return;
    if (!drawn) anims_init();
    cur = *s; drawn = 1;
    draw(s);
    jpg_dirty = 1;
    for (int a = 0; a < SCREEN_ANIMS; a++) {
        Anim *an = &anims[a];
        hdmi_set_animation(a, an->frames, an->n, an->seq[0]->w, an->seq[0]->h, an->frames ? an->x : -1, an->y, an->ms);
    }
    hdmi_show_screen(px, SCREEN_W, SCREEN_H);
    int tw, th;
    if (tft_size(&tw, &th)) {
        if (!small.px) {
            small = (Canvas){calloc((size_t)tw * th, 4), tw, th, calloc(th, 2), calloc(th, 2)};
            if (!small.px || !small.ex0 || !small.ex1) { free(small.px); small.px = NULL; return; }
        }
        draw_small(s);
        for (int a = 0; a < SCREEN_ANIMS; a++) {
            Anim *an = &tanims[a];
            tft_set_animation(a, an->frames, an->n, an->seq[0]->w, an->seq[0]->h, an->frames ? tax[a] : -1, tay[a], an->ms);
        }
        tft_show_screen(small.px, tw, th);
    }
}

int screen_anim_info(int a, int *n, int *ms) {
    if (a < 0 || a >= SCREEN_ANIMS || anims[a].x < 0) return 0;
    *n = anims[a].n; *ms = anims[a].ms;
    return 1;
}

int screen_anim_frame(int a, int k, int *x, int *y, int *w, int *h) {
    if (a < 0 || a >= SCREEN_ANIMS || anims[a].x < 0) return 0;
    Anim *an = &anims[a];
    const UiIcon *ic = an->seq[k % an->n];
    for (int j = 0; j < ic->h; j++) memset(&px[(an->y + j) * SCREEN_W + an->x], 0, ic->w * 4);
    icon(ic, an->x, an->y);
    *x = an->x; *y = an->y; *w = ic->w; *h = ic->h;
    return 1;
}

const uint8_t *screen_jpeg(size_t *n) {
    if (!drawn) { ScreenState s = {0}; screen_update(&s); }
    if (jpg_dirty) {
        free(jpg);
        jpg_n = jpeg_encode_xrgb(px, SCREEN_W, SCREEN_H, SCREEN_W, 85, &jpg);
        jpg_dirty = 0;
    }
    *n = jpg_n;
    return jpg;
}

const uint32_t *screen_pixels(void) { return px; }

void screen_extents(const uint16_t **x0, const uint16_t **x1) { *x0 = ex0; *x1 = ex1; }
