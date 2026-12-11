/* tft.h — a small SPI display (ST7789) showing the video, cover-cropped, or the status screen. */
#ifndef MS_TFT_H
#define MS_TFT_H
#include <stdint.h>

/* Start: spec "WxH" (e.g. "320x170"), optionally "+X+Y" (offset in the controller's memory; default: centered
 * in its 320x240), flip = turned by 180 degrees. -1 if the display cannot be driven (no SPI, no GPIO). */
int tft_start(const char *spec, int flip);
/* 1 and the display's size if it is running */
int tft_size(int *w, int *h);
/* The status picture changed (XRGB8888, the display's size: screen.c draws it); shown whenever there is no video */
void tft_show_screen(const uint32_t *px, int w, int h);
/* Animation `slot` on that picture: n frames of fw x fh one after another, at x, y, frame_ms each; x < 0 = none.
 * The frames must stay valid. */
void tft_set_animation(int slot, const uint32_t *frames, int n, int fw, int fh, int x, int y, int frame_ms);

/* Video, from the decoder thread (hdmi.c). The ISP scales the decoder's buffer straight into RGB565. */
int tft_want_frame(void);   /* 1 if a frame is welcome now */
/* hand a decoded YUV420 buffer (dmabuf) to the ISP: 0 = it holds the buffer until tft_isp_done() says so */
int tft_submit(int dmabuf, uint32_t size, uint32_t buf_w, uint32_t buf_h, uint32_t bpl, uint32_t vis_w, uint32_t vis_h);
int tft_isp_fd(void);       /* to poll for POLLIN, -1 if none */
int tft_isp_done(void);     /* after POLLIN: 1 = the buffer handed over is free again */
void tft_isp_reset(void);   /* the decoder's buffers are going away: drop the one held */
#endif
