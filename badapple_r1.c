/*
 * badapple_r1.c — Bad Apple player for the HiBy R1 Pro (Ingenic X1600E,
 *                 MIPS32r2 little-endian, Linux 4.4, 480x800 portrait
 *                 RGB565 panel, 64 MB RAM).
 *
 * Plays an A/V pair produced by pack.py:
 *   <name>.vid — 1 bit/pixel RLE video (v1 = sequential, v2 = indexed)
 *   <name>.pcm — raw s16le PCM, mono or stereo
 *
 * Properties:
 *   - No external libraries, only libc + pthread. Video goes directly
 *     to /dev/fb0 via ioctls, audio to /dev/snd/pcmC*D*p via raw ALSA
 *     ioctls (tinyalsa semantics). Statically linked, runs standalone.
 *   - The panel is natively 480x800 portrait; the picture is rotated
 *     90 degrees in software into a logical 800x480 landscape screen.
 *     4:3 video is scaled into the largest fitting window, the rest of
 *     the screen is filled with bars.
 *   - A/V sync is derived from the ALSA hardware position (hw_ptr), so
 *     picture and sound never drift apart.
 *   - Friendly to 64 MB of RAM: .vid is mmap()ed (pages are pulled from
 *     the SD card on demand and can be dropped under memory pressure),
 *     .pcm is streamed by a reader thread into a 2 MB ring buffer.
 *     Neither file is ever loaded into RAM as a whole.
 *
 * Driver quirks this code works around (kernel 4.4, hiby-sound-card):
 *   - After HW_PARAMS/SW_PARAMS the stream is in SETUP state; an
 *     explicit PREPARE ioctl is required before the first write,
 *     otherwise WRITEI_FRAMES returns -EBADFD and no sound is produced.
 *   - snd_pcm_sw_params() returns -EINVAL when avail_min is 0, so a
 *     zeroed sw_params struct gets every configuration rejected.
 *   - The CS43131 "Left"/"Right" volume controls use an inverted scale:
 *     raw 0 = 0 dB (loudest), larger values attenuate (down to ~-127 dB).
 *
 * Cross build (static, for the player):
 *   mipsel-linux-gnu-gcc -O2 -march=mips32r2 -static \
 *       -o badapple_r1 badapple_r1.c -lpthread -lm
 *
 * Host simulator (no hardware needed; dumps PPM frames and sim_out.pcm):
 *   gcc -DBA_HOST_SIM -O2 -o badapple_sim badapple_r1.c -lpthread -lm
 *
 * Run on the player (files on the SD card):
 *   ./badapple_r1 /mnt/sd_0/badapple.vid
 *   (the .pcm file is looked up next to the .vid; see --help)
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <pthread.h>
#include <math.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>

#ifdef BA_RS_UNITTEST
/* resampler unit test: needs neither fb nor ALSA */
#undef BA_HOST_SIM
#include <sound/asound.h>
int main(void);
#endif

#include <linux/fb.h>
#include <sound/asound.h>   /* uapi: SNDRV_PCM_IOCTL_*, snd_pcm_hw_params ... */

#define BA_UNUSED(x) (void)(x)

/* ===== 0. small utilities ===== */

static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "badapple_r1: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    exit(1);
}

static void info(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[ba] ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

static int64_t now_usec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void sleep_us(int64_t us)
{
    struct timespec ts;
    if (us < 0) us = 0;
    ts.tv_sec = (time_t)(us / 1000000);
    ts.tv_nsec = (long)(us % 1000000) * 1000;
    nanosleep(&ts, NULL);
}

/* ===== 1. options ===== */

typedef struct {
    const char *vid_path;
    const char *pcm_path;
    const char *fb_path;
    const char *pcm_dev;      /* NULL = auto-detect in /dev/snd */
    unsigned    rate;         /* PCM file sample rate */
    unsigned    channels;     /* PCM file channels */
    int         volume;       /* 0..100 (software volume) */
    int         loop;
    int         nosound;
    int         rot_mode;     /* -1 auto, 0 none, 1 CW, 2 CCW */
    int         bar_white;
    int         selftest;
    int         list_audio;   /* list audio devices and exit */
    int         no_mixer;     /* do not touch the ALSA mixer */
    const char *ctl_set;      /* --ctl NAME=VALUE: set and exit */
    int         hwvol;        /* mixer volume, % (0 = leave as is) */
    const char *vol_polarity; /* control scale: auto|normal|inverted */
    size_t      prebuffer;    /* ring fill level before playback start */
    /* host simulator only: */
#ifdef BA_HOST_SIM
    unsigned    sim_w, sim_h;
    const char *dump_dir;
#endif
} Opts;

static Opts g_opt = {
    .fb_path      = "/dev/fb0",
    .rate         = 48000,
    .channels     = 2,
    .volume       = 40,       /* software volume, % (0..100) */
    .rot_mode     = -1,
    .hwvol        = 100,
    .vol_polarity = "auto",
    .prebuffer    = 512 * 1024,
};

/* ===== 2. .vid format: mmap loading + RLE decoder =====
 *
 * v1 (magic "V1D\0"): 20-byte header, then RLE frames back to back.
 * v2 (magic "V2D\0"): 20-byte header + (nframes+1) uint32 LE frame
 * offsets, then RLE frames. v2 starts instantly (the index is prebuilt
 * by pack.py); for v1 the index is built with a single RLE pass (fast
 * enough: a few hundred ms for the full Bad Apple on an X1000-class CPU).
 *
 * The file is never read into RAM as a whole: it is mapped with
 * mmap(PROT_READ, MAP_PRIVATE). Pages are faulted in from the SD card
 * on demand and can be evicted by the kernel, so a .vid of any size
 * plays fine on a 64 MB device. */

#define VID_HDR 20   /* "V?D\0" + w + h + fps + nframes, all uint32 LE */

typedef struct {
    uint32_t  w, h, fps, nframes;
    uint8_t  *data;       /* whole file, mapped */
    size_t    size;
    uint32_t *frame_off;  /* nframes+1 RLE block offsets */
    int       fd;         /* kept open while the mapping lives */
} Vid;

static Vid g_vid;

/* Skip one RLE frame without decoding; returns the end offset. */
static size_t vid_skip_frame(const Vid *v, size_t pos, size_t need)
{
    while (need > 0) {
        uint8_t c = v->data[pos++];
        size_t cnt;
        if (c == 0x00) {                 /* long run: 00 hi lo val */
            cnt = ((size_t)v->data[pos] << 8) | v->data[pos + 1];
            pos += 3;                    /* hi, lo, val */
        } else {                         /* short run: cnt val */
            cnt = c;
            pos += 1;                    /* val */
        }
        need -= cnt;
    }
    return pos;
}

static void vid_load(const char *path)
{
    Vid *v = &g_vid;
    v->fd = open(path, O_RDONLY);
    if (v->fd < 0) die("cannot open %s: %s", path, strerror(errno));
    struct stat st;
    if (fstat(v->fd, &st) != 0) die("fstat %s: %s", path, strerror(errno));
    v->size = (size_t)st.st_size;

    v->data = mmap(NULL, v->size, PROT_READ, MAP_PRIVATE, v->fd, 0);
    if (v->data == MAP_FAILED)
        die("mmap %s (%zu bytes): %s", path, v->size, strerror(errno));

    if (v->size < VID_HDR || memcmp(v->data, "V", 1) != 0 ||
        (v->data[1] != '1' && v->data[1] != '2') ||
        v->data[2] != 'D' || v->data[3] != 0)
        die("%s: not a .vid file (bad V1D\\0/V2D\\0 magic)", path);
    int ver = v->data[1] - '0';
    memcpy(&v->w,       v->data + 4,  4);
    memcpy(&v->h,       v->data + 8,  4);
    memcpy(&v->fps,     v->data + 12, 4);
    memcpy(&v->nframes, v->data + 16, 4);
    if (v->w == 0 || v->w > 2048 || v->h == 0 || v->h > 2048 ||
        v->fps == 0 || v->fps > 120 || v->nframes == 0)
        die("%s: bad header %ux%u@%u, %u frames",
            path, v->w, v->h, v->fps, v->nframes);

    size_t stride = (v->w + 7) / 8;
    size_t need   = stride * v->h;        /* bytes per unpacked frame */

    if (ver == 2) {
        /* index taken from the file: nframes+1 offsets right after the
         * header; validate monotonicity/bounds and spot-check the first
         * and last frames to catch a broken file early */
        size_t idx_bytes = sizeof(uint32_t) * ((size_t)v->nframes + 1);
        if (v->size < VID_HDR + idx_bytes)
            die("%s: frame index truncated", path);
        v->frame_off = malloc(idx_bytes);
        if (!v->frame_off) die("out of memory for the frame index");
        memcpy(v->frame_off, v->data + VID_HDR, idx_bytes);
        for (uint32_t f = 0; f <= v->nframes; f++) {
            uint32_t o = v->frame_off[f];
            if (o < (uint32_t)(VID_HDR + idx_bytes) || o > v->size ||
                (f > 0 && o < v->frame_off[f - 1]))
                die("%s: broken index (frame %u, offset %u)", path, f, o);
        }
        if (vid_skip_frame(v, v->frame_off[0], need) != v->frame_off[1])
            die("%s: frame 0 does not match the index", path);
        if (vid_skip_frame(v, v->frame_off[v->nframes - 1], need)
            != v->frame_off[v->nframes])
            die("%s: last frame does not match the index", path);
    } else {
        /* v1: build the index with one sequential RLE pass (pages are
         * read in order, mmap faults them in; only the offset array
         * needs RAM, 4 bytes per frame) */
        v->frame_off = malloc(sizeof(uint32_t) * ((size_t)v->nframes + 1));
        if (!v->frame_off) die("out of memory for the frame index");
        size_t pos = VID_HDR;
        for (uint32_t f = 0; f < v->nframes; f++) {
            if (pos > 0xFFFFFFFFu) die("%s: file too large", path);
            v->frame_off[f] = (uint32_t)pos;
            size_t remaining = need;
            while (remaining > 0) {
                if (pos + 2 > v->size) die("%s: frame %u truncated", path, f);
                uint8_t c = v->data[pos++];
                size_t cnt;
                if (c == 0x00) {            /* long run: 00 hi lo val */
                    if (pos + 3 > v->size)
                        die("%s: frame %u truncated (long)", path, f);
                    cnt = ((size_t)v->data[pos] << 8) | v->data[pos + 1];
                    pos += 3;               /* hi, lo, val */
                } else {                    /* short run: cnt val */
                    cnt = c;
                    if (pos >= v->size)
                        die("%s: frame %u truncated (short)", path, f);
                    pos += 1;               /* val */
                }
                if (cnt == 0 || cnt > remaining)
                    die("%s: frame %u corrupt (run=%zu, left=%zu)",
                        path, f, cnt, remaining);
                remaining -= cnt;
            }
        }
        v->frame_off[v->nframes] = (uint32_t)pos;
    }

    size_t avg = (v->nframes > 1)
        ? (v->frame_off[v->nframes] - v->frame_off[0]) / v->nframes : 0;
    info("video: %ux%u @ %u fps, %u frames, %.2f MB (v%d), ~%zu B/frame",
         v->w, v->h, v->fps, v->nframes,
         v->size / 1048576.0, ver, avg);
}

/* Decode frame f into dst (stride*h bytes, 1 = white, MSB first). */
static void vid_decode_frame(uint32_t f, uint8_t *dst)
{
    const Vid *v = &g_vid;
    size_t stride = (v->w + 7) / 8;
    size_t need   = stride * v->h;
    size_t pos    = v->frame_off[f];
    size_t out    = 0;
    while (out < need) {
        uint8_t c = v->data[pos++];
        size_t cnt;
        uint8_t val;
        if (c == 0x00) {
            cnt = ((size_t)v->data[pos] << 8) | v->data[pos + 1];
            val = v->data[pos + 2];
            pos += 3;
        } else {
            cnt = c;
            val = v->data[pos++];
        }
        memset(dst + out, val, cnt);
        out += cnt;
    }
}

/* ===== 3. framebuffer ===== */

typedef struct {
    int      fd;
    struct fb_fix_screeninfo fix;
    struct fb_var_screeninfo var;
    uint8_t *mm;
    size_t   mm_len;
    uint32_t xres, yres;
    uint32_t black16, white16, bar16;
    int      rot;              /* 0 none, 1 CW, 2 CCW */
} Fb;

static Fb g_fb;

static uint32_t rgb565(uint32_t r, uint32_t g, uint32_t b,
                       const struct fb_var_screeninfo *var)
{
    return ((((r >> (8 - var->red.length))   << var->red.offset) |
             ((g >> (8 - var->green.length)) << var->green.offset) |
             ((b >> (8 - var->blue.length))  << var->blue.offset)) & 0xFFFFu);
}

#ifndef BA_HOST_SIM
static void fb_open(const char *path)
{
    Fb *fb = &g_fb;
    fb->fd = open(path, O_RDWR);
    if (fb->fd < 0) die("cannot open %s: %s (permissions?)",
                        path, strerror(errno));
    if (ioctl(fb->fd, FBIOGET_FSCREENINFO, &fb->fix) != 0)
        die("FBIOGET_FSCREENINFO: %s", strerror(errno));
    if (ioctl(fb->fd, FBIOGET_VSCREENINFO, &fb->var) != 0)
        die("FBIOGET_VSCREENINFO: %s", strerror(errno));

    fb->xres = fb->var.xres;
    fb->yres = fb->var.yres;
    info("fb: %ux%u, %u bpp, line_length=%u, smem=%u, id=\"%s\"",
         fb->xres, fb->yres, fb->var.bits_per_pixel,
         fb->fix.line_length, fb->fix.smem_len, fb->fix.id);

    if (fb->var.bits_per_pixel != 16)
        die("expected a 16 bpp fb, got %u bpp", fb->var.bits_per_pixel);
    if (fb->fix.line_length < fb->xres * 2)
        die("strange line_length=%u for xres=%u", fb->fix.line_length, fb->xres);

    fb->mm_len = fb->fix.smem_len;
    if (fb->mm_len < (size_t)fb->fix.line_length * fb->yres)
        fb->mm_len = (size_t)fb->fix.line_length * fb->yres;
    fb->mm = mmap(NULL, fb->mm_len, PROT_READ | PROT_WRITE, MAP_SHARED, fb->fd, 0);
    if (fb->mm == MAP_FAILED) die("mmap fb: %s", strerror(errno));

    if (g_opt.rot_mode >= 0) fb->rot = g_opt.rot_mode;
    else fb->rot = (fb->xres < fb->yres) ? 1 : 0;   /* auto: portrait -> CW */

    if (fb->rot)
        info("fb is portrait -> rotate %s, logical screen %ux%u",
             fb->rot == 1 ? "90 deg CW" : "90 deg CCW", fb->yres, fb->xres);
}
#endif /* !BA_HOST_SIM */

/* ===== 4. render: 1bpp -> RGB565, scaling, bars, rotation =====
 *
 * Logical (landscape) screen is LW x LH. The 4:3 video is scaled to the
 * largest window preserving the aspect ratio: vw x vh at (vx, vy), the
 * rest is the bar color. Lookup tables: row_map[LH] maps each logical
 * row to a source row; sx_byte[LW]/sx_mask[LW] map each logical column
 * to a source byte and bit mask. UINT32_MAX / mask 0 means "bar". */

typedef struct {
    uint32_t LW, LH;
    uint32_t vx, vy, vw, vh;
    uint32_t *row_map;    /* [LH] */
    uint32_t *sx_byte;    /* [LW] */
    uint8_t  *sx_mask;    /* [LW] */
} Render;

static Render g_rend;

static void render_setup(void)
{
    Render *r = &g_rend;
    const Fb *fb = &g_fb;
    const Vid *v = &g_vid;

    r->LW = fb->rot ? fb->yres : fb->xres;
    r->LH = fb->rot ? fb->xres : fb->yres;

    /* 4:3 window: fit by height first, then by width */
    r->vh = r->LH;
    r->vw = r->vh * 4 / 3;
    if (r->vw > r->LW) {
        r->vw = r->LW;
        r->vh = r->vw * 3 / 4;
    }
    r->vx = (r->LW - r->vw) / 2;
    r->vy = (r->LH - r->vh) / 2;
    info("render: screen %ux%u, video window %ux%u @ (%u,%u)%s",
         r->LW, r->LH, r->vw, r->vh, r->vx, r->vy,
         (r->vw != v->w || r->vh != v->h) ? " (scaled)" : " (1:1)");

    r->row_map = malloc(sizeof(uint32_t) * r->LH);
    r->sx_byte = malloc(sizeof(uint32_t) * r->LW);
    r->sx_mask = malloc(r->LW);
    if (!r->row_map || !r->sx_byte || !r->sx_mask)
        die("out of memory for render tables");

    for (uint32_t y = 0; y < r->LH; y++) {
        if (y < r->vy || y >= r->vy + r->vh) r->row_map[y] = UINT32_MAX;
        else r->row_map[y] = (y - r->vy) * v->h / r->vh;
    }
    for (uint32_t x = 0; x < r->LW; x++) {
        if (x < r->vx || x >= r->vx + r->vw) {
            r->sx_byte[x] = UINT32_MAX;
            r->sx_mask[x] = 0;
        } else {
            uint32_t sx = (x - r->vx) * v->w / r->vw;
            r->sx_byte[x] = sx >> 3;
            r->sx_mask[x] = (uint8_t)(0x80u >> (sx & 7));
        }
    }
}

/* Draw one frame (bits, stride = (w+7)/8) to the fb. Bars are redrawn
 * every frame. */
static void render_frame(const uint8_t *bits, uint32_t stride)
{
    Render *r = &g_rend;
    const Fb *fb = &g_fb;
    const uint16_t black = (uint16_t)fb->black16;
    const uint16_t white = (uint16_t)fb->white16;
    const uint16_t bar   = (uint16_t)fb->bar16;
    const uint32_t LL    = fb->fix.line_length;

    if (!fb->rot) {
        /* direct render: logical row y == fb row */
        for (uint32_t y = 0; y < r->LH; y++) {
            uint16_t *d = (uint16_t *)(fb->mm + (size_t)y * LL);
            uint32_t sy = r->row_map[y];
            if (sy == UINT32_MAX) {
                for (uint32_t x = 0; x < fb->xres; x++) d[x] = bar;
                continue;
            }
            const uint8_t *srow = bits + (size_t)sy * stride;
            for (uint32_t x = 0; x < r->LW; x++) {
                uint32_t bi = r->sx_byte[x];
                d[x] = (bi == UINT32_MAX) ? bar
                     : ((srow[bi] & r->sx_mask[x]) ? white : black);
            }
        }
        return;
    }

    /* Rotated: fb row fy == logical column x_log, fb column fx ==
     * logical row y_log.
     *   CW:  x_log = LW-1-fy, y_log = fx
     *   CCW: x_log = fy,      y_log = LH-1-fx */
    const int cw = (fb->rot == 1);
    for (uint32_t fy = 0; fy < fb->yres; fy++) {
        uint16_t *d = (uint16_t *)(fb->mm + (size_t)fy * LL);
        uint32_t x_log = cw ? (r->LW - 1 - fy) : fy;
        uint32_t bi = r->sx_byte[x_log];
        if (bi == UINT32_MAX) {          /* whole column is a bar */
            for (uint32_t fx = 0; fx < fb->xres; fx++) d[fx] = bar;
            continue;
        }
        const uint8_t m = r->sx_mask[x_log];
        for (uint32_t fx = 0; fx < fb->xres; fx++) {
            uint32_t y_log = cw ? fx : (r->LH - 1 - fx);
            uint32_t sy = r->row_map[y_log];
            d[fx] = (sy == UINT32_MAX) ? bar
                 : ((bits[(size_t)sy * stride + bi] & m) ? white : black);
        }
    }
}

/* ===== 5. PCM ring buffer + SD reader thread ===== */

typedef struct {
    uint8_t *buf;
    size_t   cap;              /* power of two */
    size_t   mask;
    size_t   wpos, rpos;       /* monotonic byte counters */
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    int      eof;              /* source exhausted (and not looping) */
} Ring;

static Ring      g_ring;
static int       g_pcm_fd = -1;
static off_t     g_pcm_size;
static pthread_t g_reader_th;

static size_t ring_used(const Ring *r)  { return r->wpos - r->rpos; }
static size_t ring_space(const Ring *r) { return r->cap - ring_used(r); }

static void ring_init(Ring *r, size_t cap_pow2)
{
    r->cap = cap_pow2;
    r->mask = cap_pow2 - 1;
    r->buf = malloc(cap_pow2);
    if (!r->buf) die("out of memory for the %zu-byte ring buffer", cap_pow2);
    r->wpos = r->rpos = 0;
    r->eof = 0;
    pthread_mutex_init(&r->mu, NULL);
    pthread_cond_init(&r->cv, NULL);
}

/* Put data into the ring (blocks while there is no space). */
static void ring_put(Ring *r, const uint8_t *src, size_t n)
{
    while (n > 0) {
        pthread_mutex_lock(&r->mu);
        size_t space = ring_space(r);
        if (space == 0) {
            pthread_cond_wait(&r->cv, &r->mu);
            pthread_mutex_unlock(&r->mu);
            continue;
        }
        size_t take = n < space ? n : space;
        size_t w = r->wpos & r->mask;
        size_t first = r->cap - w;
        if (first > take) first = take;
        memcpy(r->buf + w, src, first);
        if (take > first) memcpy(r->buf, src + first, take - first);
        r->wpos += take;
        pthread_cond_broadcast(&r->cv);
        pthread_mutex_unlock(&r->mu);
        src += take;
        n   -= take;
    }
}

/* Get up to n bytes without blocking; returns the amount taken. */
static size_t ring_get(Ring *r, uint8_t *dst, size_t n)
{
    pthread_mutex_lock(&r->mu);
    size_t have = ring_used(r);
    size_t take = n < have ? n : have;
    size_t rd = r->rpos & r->mask;
    size_t first = r->cap - rd;
    if (first > take) first = take;
    memcpy(dst, r->buf + rd, first);
    if (take > first) memcpy(dst + first, r->buf, take - first);
    r->rpos += take;
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
    return take;
}

/* Reader: file -> ring. With --loop it seeks back to 0 and continues. */
static void *reader_thread(void *arg)
{
    BA_UNUSED(arg);
    uint8_t tmp[64 * 1024];
    for (;;) {
        ssize_t r = read(g_pcm_fd, tmp, sizeof(tmp));
        if (r > 0) {
            ring_put(&g_ring, tmp, (size_t)r);
            continue;
        }
        if (r < 0 && errno == EINTR) continue;
        if (g_opt.loop) {
            lseek(g_pcm_fd, 0, SEEK_SET);
            sleep_us(20000);
            continue;
        }
        pthread_mutex_lock(&g_ring.mu);
        g_ring.eof = 1;
        pthread_cond_broadcast(&g_ring.cv);
        pthread_mutex_unlock(&g_ring.mu);
        break;
    }
    return NULL;
}

/* ===== 6. audio output =====
 *
 * The real backend talks to ALSA via ioctls (tinyalsa-style); the sim
 * backend is timer-driven (host build without hardware). The common
 * audio_thread takes a period from the ring, applies software volume
 * and hands it to the backend. The playback position (frames since the
 * start) is kept in g_played_frames. */

static volatile int64_t g_played_frames;   /* audio position, frames */
static volatile int     g_audio_done;      /* sound finished (not looping) */
static volatile int     g_run = 1;

typedef struct {
    int  (*open)(unsigned rate, unsigned ch);
    int  (*pump)(void);                  /* one period: ring -> output */
    void (*close)(void);
    snd_pcm_uframes_t period_frames;     /* frames per period */
    size_t            chunk_bytes;       /* bytes per period */
    uint8_t          *chunk;             /* single-period buffer */
} AudioOut;

static AudioOut g_audio;
static pthread_t g_audio_th;

/* Software volume, used by both backends. */
static void apply_volume(uint8_t *buf, size_t bytes, int vol)
{
    if (vol >= 100) return;
    int32_t scale = vol * 32768 / 100;
    size_t n = bytes / 2;
    int16_t *s = (int16_t *)buf;
    for (size_t i = 0; i < n; i++) {
        int32_t v = ((int32_t)s[i] * scale) >> 15;
        if (v > 32767) v = 32767;
        else if (v < -32768) v = -32768;
        s[i] = (int16_t)v;
    }
}

/* ---- 6a. real ALSA backend ---- */

#ifndef BA_HOST_SIM

/* snd_pcm_hw_params helpers (struct and constants from uapi asound.h) */

static int param_is_mask(int p)
{
    return p >= SNDRV_PCM_HW_PARAM_FIRST_MASK && p <= SNDRV_PCM_HW_PARAM_LAST_MASK;
}

static struct snd_mask *param_mask(struct snd_pcm_hw_params *p, int n)
{
    return &p->masks[n - SNDRV_PCM_HW_PARAM_FIRST_MASK];
}

static struct snd_interval *param_int(struct snd_pcm_hw_params *p, int n)
{
    return &p->intervals[n - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
}

static void param_init(struct snd_pcm_hw_params *p)
{
    memset(p, 0, sizeof(*p));
    for (int n = SNDRV_PCM_HW_PARAM_FIRST_MASK; n <= SNDRV_PCM_HW_PARAM_LAST_MASK; n++) {
        struct snd_mask *m = param_mask(p, n);
        m->bits[0] = ~0u;
        m->bits[1] = ~0u;
    }
    for (int n = SNDRV_PCM_HW_PARAM_FIRST_INTERVAL;
         n <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; n++) {
        struct snd_interval *i = param_int(p, n);
        i->min = 0;
        i->max = ~0u;
    }
    p->rmask = ~0u;
    p->cmask = 0;
    p->info = ~0u;
}

static void param_set_mask(struct snd_pcm_hw_params *p, int n, unsigned bit)
{
    if (!param_is_mask(n) || bit >= SNDRV_MASK_MAX) return;
    struct snd_mask *m = param_mask(p, n);
    m->bits[0] = 0;
    m->bits[1] = 0;
    m->bits[bit >> 5] |= 1u << (bit & 31);
}

/* Is the format bit set in the mask? (for --list-audio diagnostics) */
static int snd_mask_test(const struct snd_mask *m, unsigned bit)
{
    if (bit >= SNDRV_MASK_MAX) return 0;
    return (m->bits[bit >> 5] >> (bit & 31)) & 1;
}

static void param_set_int(struct snd_pcm_hw_params *p, int n, unsigned val)
{
    if (param_is_mask(n)) return;
    struct snd_interval *i = param_int(p, n);
    i->min = val;
    i->max = val;
    i->integer = 1;
}

static unsigned param_get_int(struct snd_pcm_hw_params *p, int n)
{
    if (param_is_mask(n)) return 0;
    struct snd_interval *i = param_int(p, n);
    /* after HW_PARAMS the parameter is resolved: integer flag or [x,x] */
    if (i->integer || i->min == i->max) return i->max;
    return 0;
}

/* ALSA context */
static struct {
    int fd;
    int64_t  restart_base;     /* position correction across xrun restarts */
    snd_pcm_uframes_t last_hw; /* monotonic hw_ptr guard */
    /* configuration the device actually accepted */
    unsigned hw_rate;          /* 0 = same as the file (no conversion) */
    unsigned hw_ch;
    unsigned hw_format;        /* SNDRV_PCM_FORMAT_* (S16/S24/S32/S24_3LE) */
    unsigned hw_frame_bytes;   /* bytes per frame (all channels) */
    /* streaming file->hardware resampler (when configs differ) */
    int16_t *rs_buf;           /* input frame queue (RS_CAP) */
    uint32_t rs_len, rs_head;  /* frames queued / first unconsumed */
    uint32_t rs_frac;          /* 20.20: fraction toward the next input frame */
    uint32_t rs_step;          /* 20.20: frac increment per output frame */
    int16_t  rs_prev[2];       /* last consumed frame (for interpolation) */
} A;

/* Hardware parameter negotiation, sequenced like tinyalsa pcm_open:
 * issue SNDRV_PCM_IOCTL_HW_PARAMS right away without a preceding
 * HW_REFINE. period_size is requested as a ">= period" interval (the
 * kernel narrows it to the driver's limits), channels/rate/format as
 * exact values; the format is tried in order S16_LE -> S24_LE -> S32_LE
 * -> S24_3LE (a CS43131 in hw mode may refuse to give 16 bits).
 * Returns 0 plus the actual parameters (read back from the kernel's
 * reply), or -1 when no combination fits; *err_out gets the errno of
 * the first (primary) combination. */
static const struct { unsigned fmt; const char *nm; } hw_fmt_try[] = {
    { SNDRV_PCM_FORMAT_S16_LE,  "S16_LE"  },
    { SNDRV_PCM_FORMAT_S24_LE,  "S24_LE"  },
    { SNDRV_PCM_FORMAT_S32_LE,  "S32_LE"  },
    { SNDRV_PCM_FORMAT_S24_3LE, "S24_3LE" },
};
static int alsa_negotiate(int fd, unsigned file_rate, unsigned file_ch,
                          snd_pcm_uframes_t period, unsigned count,
                          struct snd_pcm_hw_params *hp, int *err_out)
{
    /* channels: as in the file first, then the neighbours */
    static const unsigned ch_try[] = { 0 /* as in the file */, 2, 1 };
    /* rates: the exact one first, then common neighbours (X1600 codecs
     * usually accept only 48 kHz and reject 44100 outright) */
    unsigned rtry[5];
    size_t nr = 0;
    rtry[nr++] = file_rate;
    if (file_rate != 48000) rtry[nr++] = 48000;
    if (file_rate != 44100) rtry[nr++] = 44100;
    if (file_rate != 32000) rtry[nr++] = 32000;
    if (file_rate != 24000) rtry[nr++] = 24000;

    if (err_out) *err_out = 0;
    for (size_t fi = 0; fi < sizeof(hw_fmt_try) / sizeof(hw_fmt_try[0]); fi++) {
      for (size_t ci = 0; ci < sizeof(ch_try) / sizeof(ch_try[0]); ci++) {
        unsigned ch = ch_try[ci] ? ch_try[ci] : file_ch;
        for (size_t ri = 0; ri < nr; ri++) {
            struct snd_pcm_hw_params t;
            param_init(&t);
            param_set_mask(&t, SNDRV_PCM_HW_PARAM_ACCESS,
                           SNDRV_PCM_ACCESS_RW_INTERLEAVED);
            param_set_mask(&t, SNDRV_PCM_HW_PARAM_SUBFORMAT,
                           SNDRV_PCM_SUBFORMAT_STD);
            param_set_mask(&t, SNDRV_PCM_HW_PARAM_FORMAT, hw_fmt_try[fi].fmt);
            /* period_size: [period, MAX] integer — like tinyalsa's
             * param_set_min; the kernel narrows it to the driver limits */
            struct snd_interval *ips =
                param_int(&t, SNDRV_PCM_HW_PARAM_PERIOD_SIZE);
            ips->min = (unsigned)period;
            ips->integer = 1;
            param_set_int(&t, SNDRV_PCM_HW_PARAM_PERIODS, count);
            param_set_int(&t, SNDRV_PCM_HW_PARAM_CHANNELS, ch);
            param_set_int(&t, SNDRV_PCM_HW_PARAM_RATE, rtry[ri]);
            errno = 0;
            if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &t) < 0) {
                if (err_out && !*err_out) *err_out = errno ? errno : EINVAL;
                continue;
            }
            /* actual values after the kernel narrowed them */
            unsigned got_ps = param_get_int(&t, SNDRV_PCM_HW_PARAM_PERIOD_SIZE);
            unsigned got_pc = param_get_int(&t, SNDRV_PCM_HW_PARAM_PERIODS);
            unsigned got_rt = param_get_int(&t, SNDRV_PCM_HW_PARAM_RATE);
            unsigned got_ch = param_get_int(&t, SNDRV_PCM_HW_PARAM_CHANNELS);
            if (!got_ps || !got_pc || !got_rt || !got_ch) continue;
            *hp = t;
            A.hw_rate   = got_rt;
            A.hw_ch     = got_ch;
            A.hw_format = hw_fmt_try[fi].fmt;
            return 0;
        }
      }
    }
    return -1;
}

/* Configure the device with a specific period; 0 = success. */
static int alsa_configure(int fd, unsigned rate, unsigned ch,
                          snd_pcm_uframes_t period, unsigned count)
{
    struct snd_pcm_hw_params hp;
    int nego_err = 0;
    if (alsa_negotiate(fd, rate, ch, period, count, &hp, &nego_err) != 0) {
        info("pcm: HW_PARAMS p=%lu/%u: %s — no format/channel/rate "
             "combination fits",
             (unsigned long)period, count,
             nego_err ? strerror(nego_err) : "no match");
        return -1;
    }

    snd_pcm_uframes_t ps = param_get_int(&hp, SNDRV_PCM_HW_PARAM_PERIOD_SIZE);
    unsigned pc = param_get_int(&hp, SNDRV_PCM_HW_PARAM_PERIODS);
    if (ps == 0 || pc == 0) {
        info("pcm: kernel returned an empty period/count (ps=%lu pc=%u)",
             (unsigned long)ps, pc);
        return -1;
    }

    struct snd_pcm_sw_params sp;
    memset(&sp, 0, sizeof(sp));
    sp.tstamp_mode = SNDRV_PCM_TSTAMP_ENABLE;
    sp.period_step = 1;
    /* avail_min must be non-zero: the 4.4 kernel rejects 0 with -EINVAL */
    sp.avail_min   = ps;
    sp.xfer_align  = ps / 2 ? ps / 2 : 1;      /* ignored by newer kernels */
    sp.start_threshold = ps * pc / 2 ? ps * pc / 2 : 1;  /* start at half buffer */
    sp.stop_threshold  = ps * pc;              /* drained -> xrun */
    if (ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sp) < 0) {
        info("pcm: SW_PARAMS: %s", strerror(errno));
        return -1;
    }

    /* bytes per hardware sample, by format */
    static const unsigned sample_bits[] = {
        [SNDRV_PCM_FORMAT_S16_LE] = 2, [SNDRV_PCM_FORMAT_S24_LE] = 4,
        [SNDRV_PCM_FORMAT_S32_LE] = 4, [SNDRV_PCM_FORMAT_S24_3LE] = 3,
    };
    unsigned sb = (A.hw_format < sizeof(sample_bits) / sizeof(sample_bits[0]))
                  ? sample_bits[A.hw_format] : 0;
    if (sb == 0) return -1;

    g_audio.period_frames = ps;
    A.hw_frame_bytes      = (size_t)ps * A.hw_ch * sb;
    g_audio.chunk_bytes   = A.hw_frame_bytes;

    /* The stream must be moved to PREPARED before the first write:
     * after HW_PARAMS it is in SETUP, and the kernel accepts writes
     * only in PREPARED/RUNNING/PAUSED (tinyalsa does this inside
     * pcm_write()). Playback autostarts when start_threshold is
     * reached. */
    if (ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0) {
        info("pcm: PREPARE: %s", strerror(errno));
        return -1;
    }
    return 0;
}

/* Diagnostics: HW_REFINE with fully open parameters — the kernel
 * narrows them to the driver's limits; print what the hardware can do. */
static void alsa_dump_caps(int fd)
{
    struct snd_pcm_hw_params t;
    param_init(&t);
    if (ioctl(fd, SNDRV_PCM_IOCTL_HW_REFINE, &t) < 0) {
        info("caps: HW_REFINE: %s", strerror(errno));
        return;
    }
    struct snd_interval *rt = param_int(&t, SNDRV_PCM_HW_PARAM_RATE);
    struct snd_interval *ch = param_int(&t, SNDRV_PCM_HW_PARAM_CHANNELS);
    struct snd_interval *ps = param_int(&t, SNDRV_PCM_HW_PARAM_PERIOD_SIZE);
    struct snd_interval *pc = param_int(&t, SNDRV_PCM_HW_PARAM_PERIODS);
    struct snd_mask      *fm = param_mask(&t, SNDRV_PCM_HW_PARAM_FORMAT);
    static const struct { unsigned fmt; const char *nm; } known[] = {
        { SNDRV_PCM_FORMAT_S16_LE,  "S16_LE"  },
        { SNDRV_PCM_FORMAT_S24_LE,  "S24_LE"  },
        { SNDRV_PCM_FORMAT_S32_LE,  "S32_LE"  },
        { SNDRV_PCM_FORMAT_S24_3LE, "S24_3LE" },
        { SNDRV_PCM_FORMAT_S16_BE,  "S16_BE"  },
        { SNDRV_PCM_FORMAT_U8,      "U8"      },
        { SNDRV_PCM_FORMAT_S8,      "S8"      },
        { SNDRV_PCM_FORMAT_U16_LE,  "U16_LE"  },
    };
    char fmts[128];
    size_t n = 0;
    fmts[0] = 0;
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        if (snd_mask_test(fm, known[i].fmt) && n + 10 < sizeof(fmts)) {
            n += (size_t)snprintf(fmts + n, sizeof(fmts) - n, "%s ", known[i].nm);
        }
    }
    info("caps: rate %u..%u Hz, channels %u..%u, period_size %u..%u, "
         "periods %u..%u, formats: %s",
         rt->min, rt->max, ch->min, ch->max, ps->min, ps->max,
         pc->min, pc->max, n ? fmts : "(none known)");
}

/* Resampler and period assembly (implemented further below). */
#define RS_CAP 512   /* input frames in the resampler queue */
static void rs_reset(void);

/* Format name for logs. */
static const char *fmt_name(unsigned fmt)
{
    switch (fmt) {
    case SNDRV_PCM_FORMAT_S16_LE:  return "S16_LE";
    case SNDRV_PCM_FORMAT_S24_LE:  return "S24_LE";
    case SNDRV_PCM_FORMAT_S32_LE:  return "S32_LE";
    case SNDRV_PCM_FORMAT_S24_3LE: return "S24_3LE";
    default: return "?";
    }
}

/* Enumerate devices and configurations; 0 = success. */
static int alsa_open_impl(unsigned rate, unsigned ch)
{
    char path[300];
    const char *cand[8];
    int ncand = 0;

    if (g_opt.pcm_dev) {
        cand[ncand++] = g_opt.pcm_dev;
    } else {
        cand[ncand++] = "/dev/snd/pcmC0D0p";
        cand[ncand++] = "/dev/snd/pcmC0D1p";
        DIR *d = opendir("/dev/snd");
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)) != NULL && ncand < 8) {
                int card, devn;
                if (sscanf(e->d_name, "pcmC%dD%dp", &card, &devn) == 2) {
                    snprintf(path, sizeof(path), "/dev/snd/%s", e->d_name);
                    int dup = 0;
                    for (int k = 0; k < ncand; k++)
                        if (!strcmp(cand[k], path)) dup = 1;
                    if (!dup) cand[ncand++] = strdup(path);
                }
            }
            closedir(d);
        }
    }

    /* mplayer-like order: a ~500 ms buffer with a ~100 ms period first
     * (tolerates a slow supplier), then shorter variants */
    struct { snd_pcm_uframes_t p; unsigned c; } tries[] = {
        { rate / 10, 5 }, { 1024, 4 }, { 512, 4 }, { 2048, 4 },
        { 256, 8 }, { 4096, 2 },
    };
    const size_t ntries = sizeof(tries) / sizeof(tries[0]);

    for (int k = 0; k < ncand; k++) {
        int fd = open(cand[k], O_RDWR);
        if (fd < 0) {
            info("pcm %s: %s", cand[k], strerror(errno));
            continue;
        }
        int ok = 0;
        for (size_t t = 0; t < ntries && !ok; t++)
            ok = alsa_configure(fd, rate, ch, tries[t].p, tries[t].c) == 0;
        if (!ok) {
            info("pcm %s: every configuration rejected — driver caps:",
                 cand[k]);
            alsa_dump_caps(fd);
            close(fd);
            continue;
        }
        A.fd = fd;
        A.restart_base = 0;
        A.last_hw = 0;
        g_audio.chunk = malloc(g_audio.chunk_bytes);
        if (!g_audio.chunk) die("out of memory for the %zu-byte period",
                                g_audio.chunk_bytes);
        if (A.hw_rate != g_opt.rate || A.hw_ch != g_opt.channels ||
            A.hw_format != SNDRV_PCM_FORMAT_S16_LE) {
            /* resampler: step = file_rate / hw_rate in 20.20 */
            A.rs_buf = malloc(RS_CAP * 2 * 2);  /* up to 2 channels */
            if (!A.rs_buf) die("out of memory for the resampler");
            A.rs_step = (uint32_t)(((uint64_t)rate << 20) / A.hw_rate);
            rs_reset();
            info("pcm: %s, file %u Hz/%u ch -> hardware %u Hz/%u ch %s "
                 "(converter), period %lu frames, buffer %zu B",
                 cand[k], rate, ch, A.hw_rate, A.hw_ch,
                 fmt_name(A.hw_format),
                 (unsigned long)g_audio.period_frames,
                 g_audio.chunk_bytes);
        } else {
            info("pcm: %s, %u Hz, %u ch, period %lu frames, buffer %zu B",
                 cand[k], rate, ch,
                 (unsigned long)g_audio.period_frames,
                 g_audio.chunk_bytes);
        }
        return 0;
    }
    return -1;
}

/* ---- streaming file->hardware resampler, linear, 20.20 fixed point ----
 * A queue of input frames (file rate) plus the previous frame. For each
 * output frame: out = prev + (cur - prev) * frac; when frac overflows,
 * cur becomes prev and leaves the queue. 44.1 <-> 48 kHz is close to a
 * 1:1 ratio, so a single step per output frame is enough. Channels:
 * 1 -> 2 duplicates, 2 -> 1 averages. */

static void rs_reset(void)
{
    A.rs_len = A.rs_head = 0;
    A.rs_frac = 0;
    A.rs_prev[0] = A.rs_prev[1] = 0;
}

/* Next output frame (A.hw_ch samples); 1 = produced, 0 = EOF, -1 = empty. */
static int rs_next_frame(int16_t *out)
{
    const unsigned in_ch  = g_opt.channels;
    const unsigned out_ch = A.hw_ch;
    const int32_t  frac   = (int32_t)(A.rs_frac & 0xFFFFFu);

    for (;;) {
        if (A.rs_head < A.rs_len) break;          /* a frame is queued */
        if (A.rs_head != 0) {                     /* compaction */
            memmove(A.rs_buf, A.rs_buf + (size_t)A.rs_head * in_ch * 2,
                    (A.rs_len - A.rs_head) * in_ch * 2);
            A.rs_len -= A.rs_head;
            A.rs_head = 0;
            if (A.rs_len > 0) break;
        }
        uint8_t tmp[RS_CAP * 4];
        size_t want = sizeof(tmp) - sizeof(tmp) % (in_ch * 2);
        size_t got = ring_get(&g_ring, tmp, want);
        if (got == 0) return g_ring.eof ? 0 : -1;
        size_t frames = got / (in_ch * 2);
        memcpy(A.rs_buf, tmp, frames * in_ch * 2);
        A.rs_len  = frames;
        A.rs_head = 0;
    }

    const int16_t *cur = A.rs_buf + (size_t)A.rs_head * in_ch;
    for (unsigned c = 0; c < out_ch; c++) {
        int32_t p, n;
        if (in_ch == out_ch) { p = A.rs_prev[c]; n = cur[c]; }
        else if (in_ch == 1) { p = A.rs_prev[0]; n = cur[0]; }
        else { p = ((int32_t)A.rs_prev[0] + A.rs_prev[1]) / 2;
               n = ((int32_t)cur[0] + cur[1]) / 2; }
        out[c] = (int16_t)(p + (((n - p) * frac) >> 20));
    }

    A.rs_frac += A.rs_step;
    while (A.rs_frac >= (1u << 20)) {
        A.rs_frac -= (1u << 20);
        for (unsigned c = 0; c < in_ch && c < 2; c++) A.rs_prev[c] = cur[c];
        if (in_ch == 1) A.rs_prev[1] = A.rs_prev[0];
        A.rs_head++;
        if (A.rs_head >= A.rs_len) break;   /* queue exhausted */
        cur = A.rs_buf + (size_t)A.rs_head * in_ch;
    }
    return 1;
}

/* Assemble a hardware period from the ring (directly or through the
 * resampler); returns hardware frames ready, 0 = EOF, -1 = no data yet.
 * The output is S16 in the temporary chunk16 buffer; it is converted
 * to hw_format before writing to the device (see alsa_pump). */
static int alsa_fill_chunk(int16_t *chunk16, snd_pcm_uframes_t frames)
{
    const size_t frame_in  = (size_t)g_opt.channels * 2;
    if (A.hw_rate == g_opt.rate && A.hw_ch == g_opt.channels) {
        size_t need = (size_t)frames * frame_in;
        size_t got  = ring_get(&g_ring, (uint8_t *)chunk16, need);
        if (got < need) {
            if (g_ring.eof) {
                memset((uint8_t *)chunk16 + got, 0, need - got);
                return (int)(got / frame_in);
            }
            return -1;
        }
        return (int)frames;
    }
    snd_pcm_uframes_t made = 0;
    while (made < frames) {
        int rc = rs_next_frame(chunk16 + made * A.hw_ch);
        if (rc <= 0) {
            if (made > 0) return (int)made;
            return (rc == 0 && g_ring.eof) ? 0 : -1;
        }
        made++;
    }
    return (int)frames;
}

/* Convert S16 frames to the hardware format (plughw emulation).
 * Input: chunk16 (frames * hw_ch S16 samples), output goes to out. */
static void alsa_convert_s16(const int16_t *in, uint8_t *out,
                             snd_pcm_uframes_t frames)
{
    size_t n = (size_t)frames * A.hw_ch;
    switch (A.hw_format) {
    case SNDRV_PCM_FORMAT_S16_LE:
        memcpy(out, in, n * 2);
        break;
    case SNDRV_PCM_FORMAT_S24_LE:   /* 4 bytes, value in the high 24 bits */
        for (size_t i = 0; i < n; i++) {
            uint32_t v = (uint32_t)(int32_t)in[i] << 16;
            memcpy(out + i * 4, &v, 4);
        }
        break;
    case SNDRV_PCM_FORMAT_S32_LE:
        for (size_t i = 0; i < n; i++) {
            uint32_t v = (uint32_t)(int32_t)in[i] << 16;
            memcpy(out + i * 4, &v, 4);
        }
        break;
    case SNDRV_PCM_FORMAT_S24_3LE: { /* 3 bytes LE, highest = sign */
        for (size_t i = 0; i < n; i++) {
            uint32_t v = (uint32_t)(int32_t)in[i] << 8;  /* s16 -> s24 */
            out[i * 3]     = (uint8_t)(v & 0xFF);
            out[i * 3 + 1] = (uint8_t)((v >> 8) & 0xFF);
            out[i * 3 + 2] = (uint8_t)((v >> 16) & 0xFF);
        }
        break;
    }
    default:
        break;
    }
}

/* Hardware position in frames (uncorrected). */
static snd_pcm_uframes_t alsa_hw_ptr(void)
{
    struct snd_pcm_status st;
    memset(&st, 0, sizeof(st));
    if (ioctl(A.fd, SNDRV_PCM_IOCTL_STATUS, &st) < 0)
        return A.last_hw;
    return st.hw_ptr;
}

/* ---- ALSA mixer: unmute the output and set the volume ----
 *
 * Typical controls on Ingenic/HiBy codecs: "Playback Switch" +
 * "Playback Volume", or a single "Volume". Enumerate all elements and
 * touch only those that look like output controls. */

static int mixer_open_ctl(int *fd)
{
    *fd = open("/dev/snd/controlC0", O_RDWR);
    if (*fd < 0) *fd = open("/dev/snd/controlC1", O_RDWR);
    return *fd >= 0 ? 0 : -1;
}

static void mixer_dump_items(int ctl)
{
    struct snd_ctl_elem_list lst;
    memset(&lst, 0, sizeof(lst));
    if (ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_LIST, &lst) < 0 || lst.count == 0)
        return;
    if (lst.count > 128) lst.count = 128;
    static struct snd_ctl_elem_id ids[128];
    lst.pids = ids;
    lst.space = lst.count;
    if (ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_LIST, &lst) < 0)
        return;
    for (unsigned i = 0; i < lst.used; i++) {
        struct snd_ctl_elem_info ei;
        memset(&ei, 0, sizeof(ei));
        ei.id = ids[i];
        if (ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_INFO, &ei) < 0) continue;
        /* current value — makes mutes and zero volumes visible at once */
        struct snd_ctl_elem_value ev;
        memset(&ev, 0, sizeof(ev));
        ev.id = ids[i];
        int have_val = ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_READ, &ev) == 0;
        info("  ctl: \"%s\" (%s%s, %s)", ids[i].name,
             (ei.access & SNDRV_CTL_ELEM_ACCESS_READ)  ? "R" : "-",
             (ei.access & SNDRV_CTL_ELEM_ACCESS_WRITE) ? "W" : "-",
             ei.type == SNDRV_CTL_ELEM_TYPE_BOOLEAN ? "switch" :
             ei.type == SNDRV_CTL_ELEM_TYPE_INTEGER  ? "integer" :
             ei.type == SNDRV_CTL_ELEM_TYPE_ENUMERATED ? "enum" : "other");
        if (have_val) {
            if (ei.type == SNDRV_CTL_ELEM_TYPE_BOOLEAN) {
                info("    now: %s", ev.value.integer.value[0] ? "ON" : "OFF");
            } else if (ei.type == SNDRV_CTL_ELEM_TYPE_INTEGER) {
                info("    now: %ld..%ld (of %ld..%ld)",
                     ev.value.integer.value[0],
                     ev.value.integer.value[ei.count > 1 ? 1 : 0],
                     ei.value.integer.min, ei.value.integer.max);
            } else if (ei.type == SNDRV_CTL_ELEM_TYPE_ENUMERATED) {
                unsigned it = ev.value.enumerated.item[0];
                struct snd_ctl_elem_info e2;
                memset(&e2, 0, sizeof(e2));
                e2.id = ids[i];
                e2.value.enumerated.item = it;
                if (ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_INFO, &e2) == 0)
                    info("    now: item %u = \"%s\"", it,
                         e2.value.enumerated.name);
            }
        }
        if (ei.type == SNDRV_CTL_ELEM_TYPE_ENUMERATED && ei.count > 0) {
            /* list the enum variants (often the output modes) */
            for (unsigned it = 0; it < ei.value.enumerated.items && it < 8; it++) {
                struct snd_ctl_elem_info e2;
                memset(&e2, 0, sizeof(e2));
                e2.id = ids[i];
                e2.value.enumerated.item = it;
                if (ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_INFO, &e2) == 0)
                    info("    item %u: \"%s\"", it, e2.value.enumerated.name);
            }
        }
    }
}

/* Raise the output: unmute, enable PCM mode, set the volume.
 * Semantics tuned for the CS43131 driver (hiby-sound-card, as shown by
 * --list-audio):
 *   - "Mute Output", "Soft Mute", ...Mute...  — switch, 0 = sound on
 *   - "DOP_EN" (DSD over PCM) — switch, 0 = plain PCM (what we play)
 *   - "Left/Right Playback Volume", ...Volume... — integer, min..max
 *   - "Output Port Switch" and other port enums are LEFT ALONE
 *     (otherwise we would switch away from the active jack) */

/* The volume scale of the CS43131 (hiby-sound-card) is inverted:
 * raw 0 = 0 dB (loudest), larger values attenuate down to ~-127 dB.
 * --vol-polarity selects or overrides the interpretation. */
static int mixer_volume_inverted(const char *nm, const char *mode)
{
    if (mode) {
        if (!strcmp(mode, "normal"))   return 0;
        if (!strcmp(mode, "inverted")) return 1;
    }
    return !strcmp(nm, "Left") || !strcmp(nm, "Right") ||
           strstr(nm, "Volume") != NULL;
}

static void mixer_setup(int verbose)
{
    if (g_opt.no_mixer) return;
    int ctl;
    if (mixer_open_ctl(&ctl) != 0) {
        info("mixer: /dev/snd/controlC* not opened (%s) — check the "
             "volume manually", strerror(errno));
        return;
    }
    struct snd_ctl_elem_list lst;
    memset(&lst, 0, sizeof(lst));
    if (ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_LIST, &lst) < 0) {
        close(ctl);
        return;
    }
    if (lst.count > 128) lst.count = 128;
    static struct snd_ctl_elem_id ids[128];
    lst.pids = ids;
    lst.space = lst.count;
    if (ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_LIST, &lst) < 0) {
        close(ctl);
        return;
    }

    int n_sw = 0, n_vol = 0;
    char volbuf[224];          /* short report: name=value for the log */
    size_t vlen = 0;
    int vol_trunc = 0;
    volbuf[0] = 0;
    for (unsigned i = 0; i < lst.used; i++) {
        struct snd_ctl_elem_info ei;
        memset(&ei, 0, sizeof(ei));
        ei.id = ids[i];
        if (ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_INFO, &ei) < 0) continue;
        if (!(ei.access & SNDRV_CTL_ELEM_ACCESS_WRITE)) continue;
        const char *nm = (const char *)ids[i].name;

        int is_mute = ei.type == SNDRV_CTL_ELEM_TYPE_BOOLEAN && strstr(nm, "Mute");
        int is_dop  = ei.type == SNDRV_CTL_ELEM_TYPE_BOOLEAN && strstr(nm, "DOP");
        /* the volume controls are named plainly "Left" and "Right" on
         * the CS43131, so match more than just the "Volume" part */
        int is_vol  = ei.type == SNDRV_CTL_ELEM_TYPE_INTEGER &&
                      (strstr(nm, "Volume") || !strcmp(nm, "Left") ||
                       !strcmp(nm, "Right"));
        if (!is_mute && !is_dop && !is_vol) continue;

        struct snd_ctl_elem_value ev;
        memset(&ev, 0, sizeof(ev));
        ev.id = ids[i];
        if (ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_READ, &ev) < 0) continue;

        if (is_mute || is_dop) {
            /* 0 = mute off / DOP off (we play plain PCM) */
            for (unsigned k = 0; k < ei.count && k < 128; k++)
                ev.value.integer.value[k] = 0;
            if (ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_WRITE, &ev) == 0) {
                n_sw++;
                if (verbose) info("mixer: \"%s\" -> off", nm);
            }
        } else {
            if (g_opt.hwvol <= 0) continue;   /* 0 = leave the level alone */
            long vmin = ei.value.integer.min, vmax = ei.value.integer.max;
            if (vmax <= vmin) continue;
            /* inverted scale: 100% volume = raw 0
             * (see mixer_volume_inverted) */
            int inv = mixer_volume_inverted(nm, g_opt.vol_polarity);
            long target = inv
                ? vmin + (vmax - vmin) * (100 - g_opt.hwvol) / 100
                : vmin + (vmax - vmin) * g_opt.hwvol / 100;
            for (unsigned k = 0; k < ei.count && k < 128; k++)
                ev.value.integer.value[k] = target;
            if (ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_WRITE, &ev) == 0) {
                n_vol++;
                if (verbose)
                    info("mixer: \"%s\" -> %ld/%ld (%d%%%s)",
                         nm, target, vmax, g_opt.hwvol,
                         inv ? ", 0 = louder" : "");
                if (!vol_trunc) {
                    int wr = snprintf(volbuf + vlen,
                                      sizeof(volbuf) - vlen,
                                      "%s\"%s\"=%ld", vlen ? " " : "",
                                      nm, target);
                    if (wr < 0 || (size_t)wr >= sizeof(volbuf) - vlen)
                        vol_trunc = 1;
                    else
                        vlen += (size_t)wr;
                }
            }
        }
    }
    close(ctl);
    if (n_vol > 0)
        info("mixer: unmuted %d, volume %d%% in %d controls: %s",
             n_sw, g_opt.hwvol, n_vol, vol_trunc ? "..." : volbuf);
    else
        info("mixer: unmuted %d, no volume controls found "
             "(see --list-audio)", n_sw);
}

/* ---- --ctl NAME=VALUE: set one control and exit ----
 * VALUE: on/off/1/0 for switches; a number or N% for integers; an item
 * name or number for enums. The control name is case-sensitive, exactly
 * as printed by --list-audio. */
static int ctl_set_one(const char *name, const char *val)
{
    int ctl;
    if (mixer_open_ctl(&ctl) != 0) {
        info("mixer: /dev/snd/controlC* not opened (%s)", strerror(errno));
        return 1;
    }
    struct snd_ctl_elem_list lst;
    memset(&lst, 0, sizeof(lst));
    if (ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_LIST, &lst) < 0) { close(ctl); return 1; }
    if (lst.count > 128) lst.count = 128;
    static struct snd_ctl_elem_id ids[128];
    lst.pids = ids;
    lst.space = lst.count;
    if (ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_LIST, &lst) < 0) { close(ctl); return 1; }

    for (unsigned i = 0; i < lst.used; i++) {
        if (strcmp((const char *)ids[i].name, name) != 0) continue;
        struct snd_ctl_elem_info ei;
        memset(&ei, 0, sizeof(ei));
        ei.id = ids[i];
        if (ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_INFO, &ei) < 0) break;
        if (!(ei.access & SNDRV_CTL_ELEM_ACCESS_WRITE)) {
            info("\"%s\": read-only", name);
            break;
        }
        struct snd_ctl_elem_value ev;
        memset(&ev, 0, sizeof(ev));
        ev.id = ids[i];

        if (ei.type == SNDRV_CTL_ELEM_TYPE_BOOLEAN) {
            int on = (!strcmp(val, "on") || !strcmp(val, "1") ||
                      !strcmp(val, "true") || !strcmp(val, "yes"));
            for (unsigned k = 0; k < ei.count && k < 128; k++)
                ev.value.integer.value[k] = on;
            if (ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_WRITE, &ev) == 0) {
                info("\"%s\" -> %s", name, on ? "on" : "off");
                close(ctl);
                return 0;
            }
        } else if (ei.type == SNDRV_CTL_ELEM_TYPE_INTEGER) {
            long vmin = ei.value.integer.min, vmax = ei.value.integer.max;
            long v;
            char *end = NULL;
            v = strtol(val, &end, 10);
            if (end && *end == '%' && end > val && v >= 0 && v <= 100)
                v = vmin + (vmax - vmin) * v / 100;  /* percent of range */
            if (v < vmin) v = vmin;
            if (v > vmax) v = vmax;
            for (unsigned k = 0; k < ei.count && k < 128; k++)
                ev.value.integer.value[k] = v;
            if (ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_WRITE, &ev) == 0) {
                info("\"%s\" -> %ld (range %ld..%ld)", name, v, vmin, vmax);
                close(ctl);
                return 0;
            }
        } else if (ei.type == SNDRV_CTL_ELEM_TYPE_ENUMERATED) {
            unsigned item = 0;
            char *end = NULL;
            item = (unsigned)strtoul(val, &end, 10);
            if (end == val) {   /* not a number — look the item up by name */
                int found = -1;
                for (unsigned it = 0; it < ei.value.enumerated.items; it++) {
                    struct snd_ctl_elem_info e2;
                    memset(&e2, 0, sizeof(e2));
                    e2.id = ids[i];
                    e2.value.enumerated.item = it;
                    if (ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_INFO, &e2) == 0 &&
                        strcmp(e2.value.enumerated.name, val) == 0) {
                        found = (int)it;
                        break;
                    }
                }
                if (found < 0) {
                    info("\"%s\": item \"%s\" not found", name, val);
                    break;
                }
                item = (unsigned)found;
            }
            if (item >= ei.value.enumerated.items) {
                info("\"%s\": no item %u (of %u)", name, item,
                     ei.value.enumerated.items);
                break;
            }
            ev.value.enumerated.item[0] = item;
            if (ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_WRITE, &ev) == 0) {
                struct snd_ctl_elem_info e2;
                memset(&e2, 0, sizeof(e2));
                e2.id = ids[i];
                e2.value.enumerated.item = item;
                if (ioctl(ctl, SNDRV_CTL_IOCTL_ELEM_INFO, &e2) == 0)
                    info("\"%s\" -> item %u = \"%s\"", name, item,
                         e2.value.enumerated.name);
                close(ctl);
                return 0;
            }
        } else {
            info("\"%s\": unsupported type", name);
        }
        break;
    }
    close(ctl);
    info("control \"%s\" not found or not writable (see --list-audio)", name);
    return 1;
}

/* ---- audio device listing (--list-audio diagnostics) ---- */

static void list_audio_devices(void)
{
    info("=== /dev/snd ===");
    DIR *d = opendir("/dev/snd");
    if (!d) {
        info("no /dev/snd: %s", strerror(errno));
        return;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, "pcm", 3) == 0)
            info("  %s", e->d_name);
    }
    closedir(d);

    /* per playback device: name and supported rates */
    char path[300];
    d = opendir("/dev/snd");
    while ((e = readdir(d)) != NULL) {
        int card, devn;
        if (sscanf(e->d_name, "pcmC%dD%dp", &card, &devn) != 2) continue;
        snprintf(path, sizeof(path), "/dev/snd/%s", e->d_name);
        int fd = open(path, O_RDWR);
        if (fd < 0) {
            info("%s: cannot open (%s)", path, strerror(errno));
            continue;
        }
        struct snd_pcm_info pi;
        memset(&pi, 0, sizeof(pi));
        if (ioctl(fd, SNDRV_PCM_IOCTL_INFO, &pi) == 0)
            info("%s: \"%s\"", path, pi.name);
        /* rates/channels/formats actually supported */
        struct snd_pcm_hw_params hp;
        param_init(&hp);
        if (ioctl(fd, SNDRV_PCM_IOCTL_HW_REFINE, &hp) == 0) {
            struct snd_interval *r =
                param_int(&hp, SNDRV_PCM_HW_PARAM_RATE);
            struct snd_interval *c =
                param_int(&hp, SNDRV_PCM_HW_PARAM_CHANNELS);
            info("  rates %u..%u, channels %u..%u",
                 r->min, r->max, c->min, c->max);
            struct snd_mask *fm = param_mask(&hp, SNDRV_PCM_HW_PARAM_FORMAT);
            info("  formats: S16_LE %s, S24_LE %s, S32_LE %s, S24_3LE %s",
                 snd_mask_test(fm, SNDRV_PCM_FORMAT_S16_LE)  ? "yes" : "NO",
                 snd_mask_test(fm, SNDRV_PCM_FORMAT_S24_LE)  ? "yes" : "NO",
                 snd_mask_test(fm, SNDRV_PCM_FORMAT_S32_LE)  ? "yes" : "NO",
                 snd_mask_test(fm, SNDRV_PCM_FORMAT_S24_3LE) ? "yes" : "NO");
        }
        close(fd);
    }
    closedir(d);

    /* mixer */
    info("=== mixer ===");
    int ctl;
    if (mixer_open_ctl(&ctl) == 0) {
        struct snd_ctl_card_info ci;
        memset(&ci, 0, sizeof(ci));
        if (ioctl(ctl, SNDRV_CTL_IOCTL_CARD_INFO, &ci) == 0)
            info("card: \"%s\"", ci.name);
        mixer_dump_items(ctl);
        close(ctl);
    } else {
        info("mixer not opened: %s", strerror(errno));
    }
}

#endif /* !BA_HOST_SIM */

#ifndef BA_HOST_SIM
/* One step of the audio pipeline: assemble a period from the ring and
 * hand it to the device. Returns 1 = period sent, 0 = source
 * exhausted, -1 = no data yet (normal), -2 = output error (logged). */
static int alsa_pump(void)
{
    /* S16 period buffer: as many frames as the hardware chunk */
    static int16_t *chunk16;
    static snd_pcm_uframes_t allocated;
    if (g_audio.period_frames != allocated) {
        free(chunk16);
        chunk16 = malloc((size_t)g_audio.period_frames * A.hw_ch * 2);
        if (!chunk16) die("out of memory for the S16 period");
        allocated = g_audio.period_frames;
    }
    int made = alsa_fill_chunk(chunk16, g_audio.period_frames);
    if (made < 0) return -1;              /* no data yet (wait) */
    apply_volume((uint8_t *)chunk16, (size_t)made * A.hw_ch * 2, g_opt.volume);
    if (A.hw_format != SNDRV_PCM_FORMAT_S16_LE)
        alsa_convert_s16(chunk16, g_audio.chunk, (snd_pcm_uframes_t)made);
    else
        memcpy(g_audio.chunk, chunk16, (size_t)made * A.hw_ch * 2);
    if (made > 0) {
        size_t frame_hw = (A.hw_format == SNDRV_PCM_FORMAT_S24_3LE) ? 3 : 4;
        if (A.hw_format == SNDRV_PCM_FORMAT_S16_LE) frame_hw = 2;
        size_t off = 0;
        snd_pcm_uframes_t frames = (snd_pcm_uframes_t)made;
        int werr_retries = 0;         /* consecutive write failures */
        static int setup_logged = 0;  /* one-time hint for the log */
        while (frames > 0) {
            struct snd_xferi xf;
            memset(&xf, 0, sizeof(xf));
            xf.buf = (void *)(g_audio.chunk + off);
            xf.frames = frames;
            if (ioctl(A.fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &xf) < 0) {
                int werr = errno;     /* the ioctl below clobbers errno */
                /* EBADFD (stream not prepared) is recovered from the
                 * same way as an xrun */
                if (werr == EPIPE || werr == ESTRPIPE || werr == EBADFD) {
                    snd_pcm_uframes_t h1 = alsa_hw_ptr();
                    ioctl(A.fd, SNDRV_PCM_IOCTL_PREPARE);
                    snd_pcm_uframes_t h2 = alsa_hw_ptr();
                    if (h1 > h2) A.restart_base += (int64_t)(h1 - h2);
                    if (werr == EBADFD) {
                        if (!setup_logged) {
                            setup_logged = 1;
                            info("pcm: stream was not PREPARED — PREPARE "
                                 "issued, writing continues");
                        }
                    } else {
                        info("xrun: recovered (hw %lu -> %lu)",
                             (unsigned long)h1, (unsigned long)h2);
                    }
                    if (++werr_retries > 10) {
                        info("pcm: write keeps failing (%s) after %d "
                             "recovery attempts", strerror(werr),
                             werr_retries);
                        return -2;    /* output error, not "no data" */
                    }
                    continue;
                }
                if (werr == EAGAIN) { sleep_us(1000); continue; }
                info("pcm WRITEI: %s — audio output broken", strerror(werr));
                return -2;            /* output error, not "no data" */
            }
            if (xf.result == 0) { sleep_us(1000); continue; }
            off    += (size_t)xf.result * A.hw_ch * frame_hw;
            frames -= xf.result;
            werr_retries = 0;
        }
    }
    /* content position: hardware frames played * (file_rate/hw_rate) */
    if (A.hw_rate == g_opt.rate) {
        snd_pcm_uframes_t hw = alsa_hw_ptr();
        if ((int64_t)hw + A.restart_base > g_played_frames)
            g_played_frames = (int64_t)hw + A.restart_base;
    } else {
        /* while resampling, the file position = output position * ratio;
         * restart_base carries the xrun restart correction */
        snd_pcm_uframes_t hw = alsa_hw_ptr();
        int64_t p = A.restart_base + (int64_t)hw;
        p = p * (int64_t)g_opt.rate / (int64_t)A.hw_rate;
        if (p > g_played_frames) g_played_frames = p;
    }
    return made == 0 ? 0 : 1;
}

static void alsa_close_impl(void)
{
    if (A.fd >= 0) {
        close(A.fd);
        A.fd = -1;
    }
    free(g_audio.chunk);
    g_audio.chunk = NULL;
}

#endif /* !BA_HOST_SIM */

/* ---- 6b. sim backend: timer-paced playback, PCM dump ---- */

#ifdef BA_HOST_SIM

static struct {
    unsigned rate, channels;
    int64_t consumed;    /* frames "played" */
    int64_t t0_us;       /* timing origin */
    FILE   *dump;        /* raw s16 to a file (audio checking) */
} S;

static int sim_open_impl(unsigned rate, unsigned ch)
{
    S.rate = rate;
    S.channels = ch;
    S.consumed = 0;
    S.t0_us = now_usec();
    S.dump = NULL;
    g_audio.period_frames = 1024;
    /* test hook: emulate the hardware period of the R1
     * (BA_SIM_PERIOD=4800 -> 100 ms audio position granularity) */
    const char *sp = getenv("BA_SIM_PERIOD");
    if (sp) {
        int pf = atoi(sp);
        if (pf > 0 && pf <= 65536)
            g_audio.period_frames = (snd_pcm_uframes_t)pf;
    }
    g_audio.chunk_bytes = g_audio.period_frames * (size_t)ch * 2;
    g_audio.chunk = malloc(g_audio.chunk_bytes);
    if (!g_audio.chunk) die("sim: out of memory for the period");
    if (g_opt.dump_dir) {
        char p[1024];
        snprintf(p, sizeof(p), "%s/sim_out.pcm", g_opt.dump_dir);
        S.dump = fopen(p, "wb");
        if (S.dump)
            info("sim pcm: dumping audio to %s", p);
    }
    info("sim pcm: %u Hz, %u ch, period %lu frames (timer-driven)",
         rate, ch, (unsigned long)g_audio.period_frames);
    return 0;
}

static int sim_pump(void)
{
    /* pace: wait until the "hardware" reaches the end of this period */
    int64_t target = S.t0_us +
        (int64_t)((double)(S.consumed + (double)g_audio.period_frames)
                  / S.rate * 1e6);
    int64_t now;
    while ((now = now_usec()) < target)
        sleep_us(target - now);
    size_t need = g_audio.chunk_bytes;
    size_t got = ring_get(&g_ring, g_audio.chunk, need);
    if (got < need) {
        if (!g_ring.eof) return -1;           /* no data yet */
        memset(g_audio.chunk + got, 0, need - got);
    }
    apply_volume(g_audio.chunk, need, g_opt.volume);
    if (S.dump)
        fwrite(g_audio.chunk, need, 1, S.dump);
    S.consumed += (int64_t)(need / (S.channels * 2));
    g_played_frames = S.consumed;
    if (g_ring.eof && got == 0) return 0;     /* source exhausted */
    return 1;
}

static void sim_close(void)
{
    if (S.dump) { fclose(S.dump); S.dump = NULL; }
    free(g_audio.chunk);
    g_audio.chunk = NULL;
}

#endif /* BA_HOST_SIM */

/* ---- 6c. common audio thread ---- */

static void *audio_thread(void *arg)
{
    BA_UNUSED(arg);
    int n_werr = 0;                       /* consecutive output errors */

    while (g_run) {
        int rc = g_audio.pump();
        if (rc > 0) { n_werr = 0; continue; }     /* period sent */
        if (rc == 0) {                   /* source exhausted */
            g_audio_done = 1;
            break;
        }
        /* rc == -1: no data yet (normal, sleep and retry);
         * rc == -2: output error — logged, also retried */
        if (rc == -2 && (n_werr++ == 0 || n_werr % 600 == 0))
            info("audio: output stalled, %d consecutive attempts — "
                 "details above", n_werr);
        pthread_mutex_lock(&g_ring.mu);
        int eof = g_ring.eof;
        pthread_mutex_unlock(&g_ring.mu);
        if (eof && ring_used(&g_ring) == 0) {
            g_audio_done = 1;
            break;
        }
        sleep_us(5000);
    }
    return NULL;
}

/* ===== 7. host-sim: PPM frame dump ===== */

#ifdef BA_HOST_SIM
static void sim_dump_ppm(uint32_t frameno)
{
    if (!g_opt.dump_dir) return;
    char path[1024];
    snprintf(path, sizeof(path), "%s/frame_%05u.ppm", g_opt.dump_dir, frameno);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%u %u\n255\n", g_fb.xres, g_fb.yres);
    for (uint32_t y = 0; y < g_fb.yres; y++) {
        const uint16_t *row =
            (const uint16_t *)(g_fb.mm + (size_t)y * g_fb.fix.line_length);
        for (uint32_t x = 0; x < g_fb.xres; x++) {
            uint16_t p = row[x];
            uint8_t rgb[3];
            rgb[0] = (uint8_t)(((p >> g_fb.var.red.offset)   & 0x1F) * 255 / 31);
            rgb[1] = (uint8_t)(((p >> g_fb.var.green.offset) & 0x3F) * 255 / 63);
            rgb[2] = (uint8_t)(((p >> g_fb.var.blue.offset)  & 0x1F) * 255 / 31);
            fwrite(rgb, 1, 3, f);
        }
    }
    fclose(f);
}
#endif

/* ===== 8. main ===== */

#ifdef BA_RS_UNITTEST
/* ---- resampler unit test (host): 44100 -> 48000 and back ---- */
int main(void)
{
    /* set up the ring and parameters as in a real run */
    g_opt.rate = 44100; g_opt.channels = 2;
    A.hw_rate = 48000;   A.hw_ch = 2;
    ring_init(&g_ring, 1 << 16);
    A.rs_buf = malloc(RS_CAP * 2 * 2);
    A.rs_step = (uint32_t)(((uint64_t)44100 << 20) / 48000);
    rs_reset();

    /* 440 Hz stereo sine, 2 s, fed into the ring in 1000-frame chunks */
    const int N_IN = 44100 * 2;
    int16_t *inbuf = malloc((size_t)N_IN * 4);
    for (int i = 0; i < N_IN; i++) {
        int16_t v = (int16_t)(20000.0 * sin(2.0 * M_PI * 440.0 * i / 44100.0));
        inbuf[i * 2] = v;
        inbuf[i * 2 + 1] = v;
    }
    size_t fed = 0;
    int16_t out[2];
    int64_t produced = 0;
    int prev_sample = 0, zeros = 0;
    double first_zero_t = -1, last_zero_t = -1;
    int max_abs = 0;
    while (produced < 96000) {
        if (ring_space(&g_ring) >= 4000 && fed < (size_t)N_IN * 4) {
            size_t take = 4000;
            if (fed + take > (size_t)N_IN * 4) take = (size_t)N_IN * 4 - fed;
            ring_put(&g_ring, (uint8_t *)inbuf + fed, take);
            fed += take;
        }
        int rc = rs_next_frame(out);
        if (rc <= 0) break;
        if (produced >= 4800) {           /* skip the ramp-up */
            int v = out[0];
            if (v > max_abs) max_abs = v;
            if (v == 0 || (prev_sample < 0 && v > 0)) {
                if (first_zero_t < 0) first_zero_t = produced;
                last_zero_t = produced;
                zeros++;
            }
        }
        prev_sample = out[0];
        produced++;
    }
    double dur = produced / 48000.0;
    double freq = (zeros - 1) / ((last_zero_t - first_zero_t) / 48000.0);
    printf("resample 44100->48000: frames %lld (%.3f s), transitions %d, "
           "frequency %.1f Hz, max %d\n",
           (long long)produced, dur, zeros, freq, max_abs);
    int ok = (produced >= 95900 && produced <= 96100) &&
             (freq > 437.0 && freq < 443.0) && max_abs > 15000;
    printf(ok ? "RS TEST OK\n" : "RS TEST FAIL\n");

    /* the other direction: 48000 -> 44100 */
    g_opt.rate = 48000; g_opt.channels = 2;
    A.hw_rate = 44100;   A.hw_ch = 2;
    A.rs_step = (uint32_t)(((uint64_t)48000 << 20) / 44100);
    rs_reset();
    ring_init(&g_ring, 1 << 16);
    const int N_IN2 = 48000 * 2;
    int16_t *inbuf2 = malloc((size_t)N_IN2 * 4);
    for (int i = 0; i < N_IN2; i++) {
        int16_t v = (int16_t)(20000.0 * sin(2.0 * M_PI * 440.0 * i / 48000.0));
        inbuf2[i * 2] = v;
        inbuf2[i * 2 + 1] = v;
    }
    fed = 0; produced = 0; zeros = 0; prev_sample = 0;
    first_zero_t = last_zero_t = -1; max_abs = 0;
    while (produced < 88200) {
        if (ring_space(&g_ring) >= 4000 && fed < (size_t)N_IN2 * 4) {
            size_t take = 4000;
            if (fed + take > (size_t)N_IN2 * 4) take = (size_t)N_IN2 * 4 - fed;
            ring_put(&g_ring, (uint8_t *)inbuf2 + fed, take);
            fed += take;
        }
        int rc = rs_next_frame(out);
        if (rc <= 0) break;
        if (produced >= 4410) {
            int v = out[0];
            if (v > max_abs) max_abs = v;
            if (v == 0 || (prev_sample < 0 && v > 0)) {
                if (first_zero_t < 0) first_zero_t = produced;
                last_zero_t = produced;
                zeros++;
            }
        }
        prev_sample = out[0];
        produced++;
    }
    double freq2 = (zeros - 1) / ((last_zero_t - first_zero_t) / 44100.0);
    printf("resample 48000->44100: frames %lld (%.3f s), transitions %d, "
           "frequency %.1f Hz, max %d\n",
           (long long)produced, produced / 44100.0, zeros, freq2, max_abs);
    int ok2 = (produced >= 88100 && produced <= 88300) &&
              (freq2 > 437.0 && freq2 < 443.0) && max_abs > 15000;
    printf(ok2 ? "RS TEST OK\n" : "RS TEST FAIL\n");
    return (ok && ok2) ? 0 : 1;
}

#else /* !BA_RS_UNITTEST */

static void usage(void)
{
    fprintf(stderr,
        "badapple_r1 — Bad Apple for the HiBy R1 Pro (X1600E)\n"
        "usage: badapple_r1 <file.vid> [file.pcm] [options]\n"
        "  (without an explicit .pcm, <file>.pcm is looked up next to the .vid)\n"
        "options:\n"
        "  --fb PATH        framebuffer (default /dev/fb0)\n"
        "  --pcm-dev PATH   ALSA device (default: auto-detect in /dev/snd)\n"
        "  --rate N         PCM file sample rate, Hz (default 48000)\n"
        "  --ch N           channels in the PCM file (default 2)\n"
        "  --volume N       software volume 0..100 (default 40; 100 = maximum)\n"
        "  --loop           loop playback\n"
        "  --nosound        no sound (clock-based sync)\n"
        "  --rot N          rotation: 0 none, 1 CW (auto for portrait fb), 2 CCW\n"
        "  --bar-white      white side bars instead of black\n"
        "  --prebuffer KB   PCM prebuffer before start, KB (default 512)\n"
        "  --selftest       only validate the .vid (index + all frames)\n"
        "  --list-audio     list audio devices/mixer and exit\n"
        "  --no-mixer       do not touch the ALSA mixer (no unmute)\n"
        "  --hwvol N        hardware (mixer) volume 0..100 (default 100;\n"
        "                   0 = leave the level as is)\n"
        "  --vol-polarity M control scale: auto (default; Left/Right and\n"
        "                   *Volume* are inverted: 0 = loudest), normal\n"
        "                   (bigger = louder), inverted (bigger = quieter)\n"
        "  --ctl NAME=VALUE set one mixer control and exit\n"
        "                   (values: on/off, number, N%%, enum item name)\n"
#ifdef BA_HOST_SIM
        "  --sim-w/--sim-h N  virtual fb size (sim build only)\n"
        "  --dump-dir DIR     where to write PPM frames and sim_out.pcm\n"
#endif
    );
    exit(2);
}

int main(int argc, char **argv)
{
    /* --- argument parsing --- */
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-') {
            if (!g_opt.vid_path) g_opt.vid_path = a;
            else if (!g_opt.pcm_path) g_opt.pcm_path = a;
            else usage();
            continue;
        }
        if      (!strcmp(a, "--fb"))        g_opt.fb_path = argv[++i];
        else if (!strcmp(a, "--pcm-dev"))   g_opt.pcm_dev = argv[++i];
        else if (!strcmp(a, "--rate"))      g_opt.rate = (unsigned)atoi(argv[++i]);
        else if (!strcmp(a, "--ch"))        g_opt.channels = (unsigned)atoi(argv[++i]);
        else if (!strcmp(a, "--volume"))    g_opt.volume = atoi(argv[++i]);
        else if (!strcmp(a, "--loop"))      g_opt.loop = 1;
        else if (!strcmp(a, "--nosound"))   g_opt.nosound = 1;
        else if (!strcmp(a, "--rot"))       g_opt.rot_mode = atoi(argv[++i]);
        else if (!strcmp(a, "--bar-white")) g_opt.bar_white = 1;
        else if (!strcmp(a, "--selftest"))  g_opt.selftest = 1;
        else if (!strcmp(a, "--list-audio")) g_opt.list_audio = 1;
        else if (!strcmp(a, "--no-mixer"))  g_opt.no_mixer = 1;
        else if (!strcmp(a, "--hwvol"))     g_opt.hwvol = atoi(argv[++i]);
        else if (!strcmp(a, "--vol-polarity")) g_opt.vol_polarity = argv[++i];
        else if (!strcmp(a, "--ctl"))       g_opt.ctl_set = argv[++i];
        else if (!strcmp(a, "--prebuffer")) g_opt.prebuffer = (size_t)atol(argv[++i]) * 1024;
#ifdef BA_HOST_SIM
        else if (!strcmp(a, "--sim-w"))     g_opt.sim_w = (unsigned)atoi(argv[++i]);
        else if (!strcmp(a, "--sim-h"))     g_opt.sim_h = (unsigned)atoi(argv[++i]);
        else if (!strcmp(a, "--dump-dir"))  g_opt.dump_dir = argv[++i];
#endif
        else usage();
    }
    if (!g_opt.vid_path && !g_opt.list_audio && !g_opt.ctl_set) usage();
    if (g_opt.channels != 1 && g_opt.channels != 2) die("--ch must be 1 or 2");
    if (g_opt.volume < 0 || g_opt.volume > 100) die("--volume 0..100");
    if (g_opt.hwvol < 0 || g_opt.hwvol > 100) die("--hwvol 0..100");
    if (strcmp(g_opt.vol_polarity, "auto") &&
        strcmp(g_opt.vol_polarity, "normal") &&
        strcmp(g_opt.vol_polarity, "inverted"))
        die("--vol-polarity: auto | normal | inverted");
    if (g_opt.rate < 8000 || g_opt.rate > 192000) die("strange --rate %u", g_opt.rate);
    info("software volume %d%% (0..100; 100 = maximum) — use --volume N",
         g_opt.volume);

#ifdef BA_HOST_SIM
    /* the simulator needs no sound devices */
#else
    if (g_opt.list_audio) {
        list_audio_devices();
        return 0;
    }
    if (g_opt.ctl_set) {
        char name[64];
        const char *eq = strchr(g_opt.ctl_set, '=');
        if (!eq || eq == g_opt.ctl_set || !eq[1])
            die("--ctl expects NAME=VALUE, e.g. --ctl \"Mute Output=off\"");
        size_t nl = (size_t)(eq - g_opt.ctl_set);
        if (nl >= sizeof(name)) nl = sizeof(name) - 1;
        memcpy(name, g_opt.ctl_set, nl);
        name[nl] = 0;
        return ctl_set_one(name, eq + 1);
    }
#endif

    if (!g_opt.pcm_path) {
        static char buf[1024];
        snprintf(buf, sizeof(buf), "%s", g_opt.vid_path);
        size_t l = strlen(buf);
        if (l > 4 && !strcmp(buf + l - 4, ".vid")) strcpy(buf + l - 4, ".pcm");
        else snprintf(buf + l, sizeof(buf) - l, ".pcm");
        g_opt.pcm_path = buf;
    }

    /* --- video --- */
    vid_load(g_opt.vid_path);
    uint32_t stride = (g_vid.w + 7) / 8;
    uint8_t *bits = malloc((size_t)stride * g_vid.h);
    if (!bits) die("out of memory for a frame");

    if (g_opt.selftest) {
        /* validate the file without playing: index + all frames + timing */
        size_t need = (size_t)stride * g_vid.h;
        int64_t t_start = now_usec();
        for (uint32_t f = 0; f < g_vid.nframes; f++)
            vid_decode_frame(f, bits);
        int64_t ms = (now_usec() - t_start) / 1000;
        size_t idx_ok = 1;
        for (uint32_t f = 0; f + 1 < g_vid.nframes && idx_ok; f++)
            if (vid_skip_frame(&g_vid, g_vid.frame_off[f], need)
                != g_vid.frame_off[f + 1])
                idx_ok = 0;
        info("selftest: %u frames decoded in %lld ms (%.2f ms/frame)",
             g_vid.nframes, (long long)ms,
             (double)ms / g_vid.nframes);
        info("selftest: index %s", idx_ok ? "OK" : "MISMATCH");
        if (!idx_ok) die("selftest FAILED");
        info("selftest OK");
        free(bits);
        return 0;
    }

    /* --- framebuffer --- */
#ifdef BA_HOST_SIM
    if (!g_opt.sim_w || !g_opt.sim_h) { g_opt.sim_w = 480; g_opt.sim_h = 800; }
    g_fb.fd = -1;
    g_fb.xres = g_opt.sim_w;
    g_fb.yres = g_opt.sim_h;
    g_fb.var.bits_per_pixel = 16;
    g_fb.var.red.offset = 11;   g_fb.var.red.length = 5;
    g_fb.var.green.offset = 5;  g_fb.var.green.length = 6;
    g_fb.var.blue.offset = 0;   g_fb.var.blue.length = 5;
    g_fb.fix.line_length = g_fb.xres * 2;
    g_fb.fix.smem_len = g_fb.xres * g_fb.yres * 2;
    g_fb.mm = calloc(1, g_fb.fix.smem_len);
    if (!g_fb.mm) die("sim: out of memory for the %ux%u fb",
                      g_fb.xres, g_fb.yres);
    if (g_opt.rot_mode >= 0) g_fb.rot = g_opt.rot_mode;
    else g_fb.rot = (g_fb.xres < g_fb.yres) ? 1 : 0;
    info("sim fb: %ux%u rot=%d", g_fb.xres, g_fb.yres, g_fb.rot);
#else
    fb_open(g_opt.fb_path);
#endif
    g_fb.black16 = rgb565(0, 0, 0, &g_fb.var);
    g_fb.white16 = rgb565(255, 255, 255, &g_fb.var);
    g_fb.bar16 = g_opt.bar_white ? g_fb.white16 : g_fb.black16;

    render_setup();

    /* --- audio --- */
    int have_audio = !g_opt.nosound;
    if (have_audio) {
        g_pcm_fd = open(g_opt.pcm_path, O_RDONLY);
        if (g_pcm_fd < 0) {
            info("no audio: %s: %s", g_opt.pcm_path, strerror(errno));
            have_audio = 0;
        }
    }
    if (have_audio) {
        struct stat st;
        fstat(g_pcm_fd, &st);
        g_pcm_size = st.st_size;
        double dur = (double)g_pcm_size / (g_opt.rate * 2.0 * g_opt.channels);
        info("pcm: %lld bytes = %.2f s (%u Hz, %u ch)",
             (long long)g_pcm_size, dur, g_opt.rate, g_opt.channels);

#ifdef BA_HOST_SIM
        g_audio.open  = sim_open_impl;
        g_audio.pump  = sim_pump;
        g_audio.close = sim_close;
#else
        g_audio.open  = alsa_open_impl;
        g_audio.pump  = alsa_pump;
        g_audio.close = alsa_close_impl;
#endif
        if (g_audio.open(g_opt.rate, g_opt.channels) != 0) {
            info("audio output not opened — playing without sound");
            have_audio = 0;
        }
#ifndef BA_HOST_SIM
        else {
            mixer_setup(1);   /* unmute the output, set the volume (verbose) */
        }
#endif
    }
    if (!have_audio) g_opt.nosound = 1;

    if (!g_opt.nosound) {
        ring_init(&g_ring, 2 * 1024 * 1024);
        if (pthread_create(&g_reader_th, NULL, reader_thread, NULL) != 0)
            die("cannot create the PCM reader thread");

        /* prebuffering: wait for the fill level (or EOF), 30 s max */
        int64_t deadline = now_usec() + 30000000;
        for (;;) {
            pthread_mutex_lock(&g_ring.mu);
            size_t used = ring_used(&g_ring);
            int eof = g_ring.eof;
            pthread_mutex_unlock(&g_ring.mu);
            if (used >= g_opt.prebuffer || eof || now_usec() > deadline) break;
            sleep_us(20000);
        }
        info("prebuffer: %zu KB", ring_used(&g_ring) / 1024);
    }

    /* --- main loop: frame number = audio position --- */
    const double vid_dur = (double)g_vid.nframes / g_vid.fps;
    int64_t t0 = now_usec();
    double clock_base = -1.0;    /* content position when the clock was set */
    int64_t clock_at  = 0;       /* the moment (usec) the clock was set      */
    uint32_t last_f = UINT32_MAX;

    vid_decode_frame(0, bits);
    render_frame(bits, stride);
#ifdef BA_HOST_SIM
    sim_dump_ppm(0);
#endif
    last_f = 0;
    uint32_t n_shown = 1;      /* distinct frames drawn */

    if (!g_opt.nosound &&
        pthread_create(&g_audio_th, NULL, audio_thread, NULL) != 0)
        die("cannot create the audio thread");

    for (;;) {
        double t;   /* content position, seconds */
        if (!g_opt.nosound) {
            /* g_played_frames is updated by the audio thread once per
             * period (4800 frames = 100 ms on the R1); without
             * smoothing the frames would jump in groups of 3-4 (looks
             * like a halved fps). Below, the position is extrapolated
             * between measurements with the monotonic clock. */
            static int64_t ap_seen = -1, ap_wall = 0, ap_stall = 0;
            static int     ap_started = 0;
            int64_t fpos = g_played_frames;
            int64_t wnow = now_usec();
            double ap;
            if (fpos <= 0) {
                /* sound not started yet (start_threshold not reached):
                 * position 0, do not run ahead on wall clock */
                ap = 0;
                ap_seen = 0; ap_wall = wnow; ap_stall = wnow;
            } else if (!ap_started || ap_seen < 0) {
                /* first measurement — anchor right in it */
                ap_started = 1;
                ap_seen = fpos; ap_wall = wnow; ap_stall = wnow;
                ap = (double)fpos;              /* frames */
            } else {
                if (fpos != ap_seen) {
                    /* fold a new measurement in SMOOTHLY: shift the
                     * anchor so the position does not jump at the
                     * measurement; 25% of the accumulated divergence is
                     * absorbed (inter-measurement noise of 1-3 ms stays
                     * below frame boundaries, a real drift converges
                     * within fractions of a second) */
                    double P = (double)ap_seen +
                        (double)(wnow - ap_wall) * (double)g_opt.rate / 1e6;
                    double corr = (P - (double)fpos) * 0.25;
                    double lim = (double)g_opt.rate / 10;   /* ±100 ms */
                    if (corr > lim) corr = lim;
                    if (corr < -lim) corr = -lim;
                    ap_seen = fpos;
                    ap_wall = wnow - (int64_t)(corr * 1e6 / (double)g_opt.rate);
                    ap_stall = wnow;
                }
                ap = (double)ap_seen +
                     (double)(wnow - ap_wall) * (double)g_opt.rate / 1e6;
                /* sound stalled (no update for >250 ms — underrun, slow
                 * SD): do not run more than 150 ms past the measurement */
                if (wnow - ap_stall > 250000) {
                    double ap_max = (double)fpos / (double)g_opt.rate + 0.150;
                    if (ap > ap_max) ap = ap_max;
                }
            }
            /* frames -> seconds (t below is content seconds) */
            ap = ap / (double)g_opt.rate;
            if (ap < 0) ap = 0;
            if (g_audio_done && !g_opt.loop) {
                /* sound ended before the video — continue on the clock
                 * from the position where the sound stopped */
                if (clock_base < 0) {
                    clock_base = ap;
                    clock_at  = now_usec();
                }
                t = clock_base + (now_usec() - clock_at) * 1e-6;
            } else {
                t = g_opt.loop ? fmod(ap, vid_dur) : ap;
            }
        } else {
            t = (now_usec() - t0) * 1e-6;
            if (g_opt.loop) t = fmod(t, vid_dur);
        }

        uint32_t f = (uint32_t)(t * g_vid.fps);
        if (f >= g_vid.nframes) {
            if (g_opt.loop) {
                f %= g_vid.nframes;
            } else {
                /* video finished; if the sound is still playing, wait
                 * up to 2 s */
                int64_t until = now_usec() + 2000000;
                while (!g_audio_done && !g_opt.nosound && now_usec() < until)
                    sleep_us(50000);
                break;
            }
        }
        if (f != last_f) {
            vid_decode_frame(f, bits);
            render_frame(bits, stride);
#ifdef BA_HOST_SIM
            sim_dump_ppm(f);
#endif
            last_f = f;
            n_shown++;
        }
        /* sleep until the next frame (by content position, not "blind"
         * 1 ms: on a slow CPU extra wakeups eat a whole timeslice) */
        {
            double next_t = ((double)f + 1.0) / g_vid.fps;
            double cur_t  = t;
            if (next_t > cur_t) {
                int64_t us = (int64_t)((next_t - cur_t) * 1e6);
                if (us > 100000) us = 100000;
                sleep_us(us);
            } else {
                sleep_us(1000);   /* already behind — minimal sleep */
            }
        }
    }

    /* --- shutdown --- */
    g_run = 0;
    double wall = (now_usec() - t0) * 1e-6;
    info("done: frame %u of %u, %u distinct frames drawn in %.1f s "
         "(~%.1f fps)",
         last_f + 1, g_vid.nframes, n_shown, wall,
         wall > 0.5 ? (double)n_shown / wall : 0.0);
    if (!g_opt.nosound) {
        pthread_join(g_reader_th, NULL);
        pthread_join(g_audio_th, NULL);
        g_audio.close();
    }
    return 0;
}
#endif /* BA_RS_UNITTEST */
