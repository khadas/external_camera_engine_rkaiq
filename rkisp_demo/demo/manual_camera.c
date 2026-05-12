/*
 * manual_camera.c
 * Simplified V4L2 camera capture + HDMI preview + AWB/AE toggle
 * Based on rkisp_demo.c
 *
 * AWB/AE control: kill rkaiq_3A_server first, then run this program.
 *   killall rkaiq_3A_server
 *   ./manual_camera -d /dev/videoXX --rkaiq
 *
 * Order (same as rkisp_demo.c -r):
 *   1. open_device  (first!)
 *   2. preInit_scene
 *   3. rkaiq init/prepare/start
 *   4. start_capturing
 * This order is critical: ISP fires STREAM_START event only after VIDIOC_STREAMON,
 * and rkaiq_3A_server must release the /dev/video* node first.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/time.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <signal.h>
#include <time.h>
#include <termios.h>
#include <linux/videodev2.h>

#ifndef MANUAL_CAMERA_MODE
#define MANUAL_CAMERA_MODE 1
#endif

#define MANUAL_CAMERA_MODE_RKAIQ_ONLY       0
#define MANUAL_CAMERA_MODE_CAPTURE_DISPLAY  1

#if MANUAL_CAMERA_MODE != MANUAL_CAMERA_MODE_RKAIQ_ONLY && \
    MANUAL_CAMERA_MODE != MANUAL_CAMERA_MODE_CAPTURE_DISPLAY
#error "Unsupported MANUAL_CAMERA_MODE"
#endif

#if MANUAL_CAMERA_MODE == MANUAL_CAMERA_MODE_CAPTURE_DISPLAY
#include "drmDsp.h"
#endif
#include "uAPI2/rk_aiq_user_api2_ae.h"
#include "uAPI2/rk_aiq_user_api2_awb.h"
#include "uAPI2/rk_aiq_user_api2_imgproc.h"
#include "uAPI2/rk_aiq_user_api2_sysctl.h"

#define CLEAR(x) memset(&(x), 0, sizeof(x))

#define BUFFER_COUNT 3

typedef enum {
    AE_CTRL_MODE_AUTO = 0,
    AE_CTRL_MODE_MANUAL_SHUTTER,
    AE_CTRL_MODE_MANUAL_SHUTTER_ISO,
} ae_ctrl_mode_t;

typedef enum {
    AWB_CTRL_MODE_AUTO = 0,
    AWB_CTRL_MODE_MANUAL_PRESET,
} awb_ctrl_mode_t;

typedef struct {
    const char *name;
    rk_aiq_wb_gain_t gain;
} awb_preset_t;

typedef struct {
    expPwrLineFreq_t mode;
    const char *name;
} anti_flicker_mode_t;

typedef struct {
    opMode_t mode;
    short pos;
    rk_aiq_af_focusrange range;
    int range_valid;
} focus_state_t;

static int g_fd = -1;
static int g_running = 1;
static int g_snapshot_requested = 0;
static unsigned int g_snapshot_seq = 0;

/* AWB/AE module states */
static int g_ae_on = 1;
static int g_awb_on = 1;
static ae_ctrl_mode_t g_ae_mode = AE_CTRL_MODE_AUTO;
static awb_ctrl_mode_t g_awb_mode = AWB_CTRL_MODE_AUTO;
static int g_ae_lock_on = 0;
static int g_awb_lock_on = 0;
static focus_state_t g_focus_state = { OP_AUTO, 0, {0, 0}, 0 };
static unsigned int g_sharpness_level = 50;

/* rkaiq context - non-NULL when 3A server is not running and we own 3A */
static rk_aiq_sys_ctx_t *g_aiq_ctx = NULL;

static const float g_shutter_presets[] = {
    1.0f / 8000.0f,
    1.0f / 4000.0f,
    1.0f / 2000.0f,
    1.0f / 1000.0f,
    1.0f / 500.0f,
    1.0f / 250.0f,
    1.0f / 125.0f,
    1.0f / 60.0f,
    1.0f / 30.0f,
    1.0f / 15.0f,
    1.0f / 8.0f,
    1.0f / 4.0f,
};

static int g_shutter_idx = 7; /* default 1/60s */

static const int g_iso_presets[] = { 100, 200, 400, 800, 1600, 3200 };
static const float g_iso_gain_presets[] = { 1.0f, 2.0f, 4.0f, 8.0f, 16.0f, 32.0f };
static int g_iso_idx = 0; /* default ISO100 */

static const float g_ev_presets[] = {
    -2.0f, -1.5f, -1.0f, -0.5f, 0.0f, 0.5f, 1.0f, 1.5f, 2.0f,
};
static int g_ev_idx = 4; /* default EV 0 */

static const anti_flicker_mode_t g_anti_flicker_modes[] = {
    { EXP_PWR_LINE_FREQ_DIS,  "OFF" },
    { EXP_PWR_LINE_FREQ_50HZ, "50Hz" },
    { EXP_PWR_LINE_FREQ_60HZ, "60Hz" },
};
static int g_anti_flicker_idx = 0;

static const awb_preset_t g_awb_presets[] = {
    { "Incandescent", {2.10f, 1.00f, 1.00f, 1.55f} },
    { "Warm Fluor",   {1.75f, 1.00f, 1.00f, 1.75f} },
    { "Daylight",     {1.45f, 1.00f, 1.00f, 2.05f} },
    { "Cloudy",       {1.30f, 1.00f, 1.00f, 2.30f} },
    { "Shade",        {1.18f, 1.00f, 1.00f, 2.55f} },
};

static int g_awb_preset_idx = 2; /* default Daylight */

static int query_ae_info(
#if USE_NEWSTRUCT
    ae_api_queryInfo_t *query_info
#else
    Uapi_ExpQueryInfo_t *query_info
#endif
);
static int query_awb_info(rk_aiq_wb_querry_info_t *wb_info);
static int update_focus_state_from_aiq(void);
static int update_sharpness_state_from_aiq(void);
static void step_shutter(int delta);
static void step_iso(int delta);
static void step_ev(int delta);
static void cycle_anti_flicker(void);
static void step_sharpness(int delta);
static void toggle_ae_lock(void);
static void toggle_ae(void);
static void toggle_awb(void);
static void step_awb_preset(int delta);
static void toggle_awb_lock(void);
static void toggle_focus_mode(void);
static void step_focus_position(int delta);
static void oneshot_focus(void);
static void print_controls_help(void);
static void print_control_status(void);

struct buffer {
    void  *start;
    size_t length;
    int    export_fd;
};

static struct buffer *g_buffers;
static unsigned int   g_n_buffers;

static void errno_exit(const char *s)
{
    fprintf(stderr, "%s error %d, %s\n", s, errno, strerror(errno));
    exit(EXIT_FAILURE);
}

static int xioctl(int fd, int request, void *arg)
{
    int r;
    do {
        r = ioctl(fd, request, arg);
    } while (r == -1 && errno == EINTR);
    return r;
}

static void signal_handler(int signo)
{
    (void)signo;
    g_running = 0;
}

static void handle_keyboard_input(char ch)
{
    switch (ch) {
    case 'e': case 'E':
        toggle_ae();
        break;
    case '[':
        step_shutter(-1);
        break;
    case ']':
        step_shutter(1);
        break;
    case '-': case '_':
        step_iso(-1);
        break;
    case '=': case '+':
        step_iso(1);
        break;
    case 'j': case 'J':
        step_ev(-1);
        break;
    case 'k': case 'K':
        step_ev(1);
        break;
    case 'f': case 'F':
        cycle_anti_flicker();
        break;
    case 'r': case 'R':
        step_sharpness(-1);
        break;
    case 'y': case 'Y':
        step_sharpness(1);
        break;
    case 'l': case 'L':
        toggle_ae_lock();
        break;
    case 'w': case 'W':
        toggle_awb();
        break;
    case ',':
        step_awb_preset(-1);
        break;
    case '.':
        step_awb_preset(1);
        break;
    case 'o': case 'O':
        toggle_awb_lock();
        break;
    case 'x': case 'X':
        toggle_focus_mode();
        break;
    case 'n': case 'N':
        step_focus_position(-1);
        break;
    case 'm': case 'M':
        step_focus_position(1);
        break;
    case 't': case 'T':
        oneshot_focus();
        break;
    case 's': case 'S':
        g_snapshot_requested = 1;
        printf("Snapshot requested.\n");
        break;
    case 'p': case 'P':
        print_control_status();
        break;
    case 'h': case 'H':
        print_controls_help();
        break;
    case 'q': case 'Q':
        printf("Quit requested.\n");
        g_running = 0;
        break;
    default:
        break;
    }
}

static inline uint8_t clip_u8(int value)
{
    if (value < 0)
        return 0;
    if (value > 255)
        return 255;
    return (uint8_t)value;
}

static void nv12_to_rgb_pixel(const uint8_t *y_plane, const uint8_t *uv_plane,
                              int width, int x, int y,
                              uint8_t *r, uint8_t *g, uint8_t *b)
{
    int yy = y_plane[y * width + x];
    int uv_index = (y / 2) * width + (x & ~1);
    int u = uv_plane[uv_index] - 128;
    int v = uv_plane[uv_index + 1] - 128;
    int c = yy - 16;
    int d = u;
    int e = v;
    int rr, gg, bb;

    if (c < 0)
        c = 0;

    rr = (298 * c + 409 * e + 128) >> 8;
    gg = (298 * c - 100 * d - 208 * e + 128) >> 8;
    bb = (298 * c + 516 * d + 128) >> 8;

    *r = clip_u8(rr);
    *g = clip_u8(gg);
    *b = clip_u8(bb);
}

static void yuyv_to_rgb_pixel(const uint8_t *src, int width, int x, int y,
                              uint8_t *r, uint8_t *g, uint8_t *b)
{
    int row_stride = width * 2;
    int pair_offset = y * row_stride + (x & ~1) * 2;
    int yy = src[pair_offset + ((x & 1) ? 2 : 0)];
    int u = src[pair_offset + 1] - 128;
    int v = src[pair_offset + 3] - 128;
    int c = yy - 16;
    int d = u;
    int e = v;
    int rr, gg, bb;

    if (c < 0)
        c = 0;

    rr = (298 * c + 409 * e + 128) >> 8;
    gg = (298 * c - 100 * d - 208 * e + 128) >> 8;
    bb = (298 * c + 516 * d + 128) >> 8;

    *r = clip_u8(rr);
    *g = clip_u8(gg);
    *b = clip_u8(bb);
}

static int build_snapshot_path(char *path, size_t path_size, const char *ext)
{
    struct timespec ts;
    struct tm tm_now;

    if (clock_gettime(CLOCK_REALTIME, &ts) < 0)
        return -1;
    if (!localtime_r(&ts.tv_sec, &tm_now))
        return -1;

    return snprintf(path, path_size,
                    "/tmp/manual_camera_%04d%02d%02d_%02d%02d%02d_%03lu_%u.%s",
                    tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
                    tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec,
                    ts.tv_nsec / 1000000UL, g_snapshot_seq++, ext);
}

static int save_ppm_snapshot(const uint8_t *src, size_t bytesused,
                             int width, int height, int pixelformat,
                             const char *path)
{
    FILE *fp;
    uint8_t *rgb_row;

    if (pixelformat == V4L2_PIX_FMT_NV12) {
        size_t expected = (size_t)width * height * 3 / 2;
        if (bytesused < expected) {
            fprintf(stderr, "snapshot failed: NV12 frame too small (%zu < %zu)\n",
                    bytesused, expected);
            return -1;
        }
    } else if (pixelformat == V4L2_PIX_FMT_YUYV) {
        size_t expected = (size_t)width * height * 2;
        if (bytesused < expected) {
            fprintf(stderr, "snapshot failed: YUYV frame too small (%zu < %zu)\n",
                    bytesused, expected);
            return -1;
        }
    } else {
        fprintf(stderr, "snapshot failed: unsupported pixel format %.4s\n",
                (char *)&pixelformat);
        return -1;
    }

    fp = fopen(path, "wb");
    if (!fp) {
        fprintf(stderr, "snapshot failed: cannot open %s: %s\n",
                path, strerror(errno));
        return -1;
    }

    if (fprintf(fp, "P6\n%d %d\n255\n", width, height) < 0) {
        fprintf(stderr, "snapshot failed: cannot write header to %s\n", path);
        fclose(fp);
        return -1;
    }

    rgb_row = malloc((size_t)width * 3);
    if (!rgb_row) {
        fprintf(stderr, "snapshot failed: out of memory\n");
        fclose(fp);
        return -1;
    }

    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            uint8_t r, g, b;

            if (pixelformat == V4L2_PIX_FMT_NV12) {
                const uint8_t *y_plane = src;
                const uint8_t *uv_plane = src + (size_t)width * height;
                nv12_to_rgb_pixel(y_plane, uv_plane, width, x, y, &r, &g, &b);
            } else {
                yuyv_to_rgb_pixel(src, width, x, y, &r, &g, &b);
            }

            rgb_row[x * 3 + 0] = r;
            rgb_row[x * 3 + 1] = g;
            rgb_row[x * 3 + 2] = b;
        }

        if (fwrite(rgb_row, (size_t)width * 3, 1, fp) != 1) {
            fprintf(stderr, "snapshot failed: write error on %s\n", path);
            free(rgb_row);
            fclose(fp);
            return -1;
        }
    }

    free(rgb_row);
    if (fclose(fp) != 0) {
        fprintf(stderr, "snapshot failed: close error on %s\n", path);
        return -1;
    }

    return 0;
}

static int save_snapshot_frame(const void *frame, size_t bytesused,
                               int width, int height, int pixelformat)
{
    char path[256];

    if (build_snapshot_path(path, sizeof(path), "ppm") < 0 ||
        strlen(path) >= sizeof(path)) {
        fprintf(stderr, "snapshot failed: cannot build output path\n");
        return -1;
    }

    if (save_ppm_snapshot((const uint8_t *)frame, bytesused,
                          width, height, pixelformat, path) < 0)
        return -1;

    printf("Snapshot saved: %s\n", path);
    return 0;
}

static int open_device(const char *dev_name)
{
    struct v4l2_capability cap;

    g_fd = open(dev_name, O_RDWR | O_CLOEXEC);
    if (g_fd < 0) {
        fprintf(stderr, "Cannot open '%s': %d, %s\n", dev_name, errno, strerror(errno));
        return -1;
    }

    if (xioctl(g_fd, VIDIOC_QUERYCAP, &cap) < 0) {
        fprintf(stderr, "VIDIOC_QUERYCAP failed\n");
        close(g_fd);
        g_fd = -1;
        return -1;
    }

    if (!(cap.capabilities & (V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_VIDEO_CAPTURE_MPLANE))) {
        fprintf(stderr, "%s is not a video capture device\n", dev_name);
        close(g_fd);
        g_fd = -1;
        return -1;
    }

    if (!(cap.capabilities & V4L2_CAP_STREAMING)) {
        fprintf(stderr, "%s does not support streaming I/O\n", dev_name);
        close(g_fd);
        g_fd = -1;
        return -1;
    }

    printf("Opened device: %s (%s)\n", dev_name, cap.card);
    return 0;
}

static void close_device(void)
{
    if (g_fd >= 0) {
        close(g_fd);
        g_fd = -1;
    }
}

static int init_format(int width, int height, int pixelformat)
{
    struct v4l2_format fmt;
    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;

    /* Try MPLANE first */
    CLEAR(fmt);
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    fmt.fmt.pix_mp.width  = width;
    fmt.fmt.pix_mp.height = height;
    fmt.fmt.pix_mp.pixelformat = pixelformat;
    fmt.fmt.pix_mp.field  = V4L2_FIELD_INTERLACED;

    if (xioctl(g_fd, VIDIOC_S_FMT, &fmt) == 0) {
        printf("Using V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE: %dx%d, fmt %.4s\n",
               fmt.fmt.pix_mp.width, fmt.fmt.pix_mp.height,
               (char *)&fmt.fmt.pix_mp.pixelformat);
        return V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    }

    /* Fall back to non-MPLANE */
    type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    CLEAR(fmt);
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width  = width;
    fmt.fmt.pix.height = height;
    fmt.fmt.pix.pixelformat = pixelformat;
    fmt.fmt.pix.field  = V4L2_FIELD_INTERLACED;

    if (xioctl(g_fd, VIDIOC_S_FMT, &fmt) < 0) {
        fprintf(stderr, "VIDIOC_S_FMT failed\n");
        return -1;
    }

    printf("Using V4L2_BUF_TYPE_VIDEO_CAPTURE: %dx%d, fmt %.4s\n",
           fmt.fmt.pix.width, fmt.fmt.pix.height,
           (char *)&fmt.fmt.pix.pixelformat);
    return type;
}

static int init_mmap(enum v4l2_buf_type buf_type)
{
    struct v4l2_requestbuffers req;
    struct v4l2_exportbuffer   expbuf;
    unsigned int i;

    CLEAR(req);
    req.count  = BUFFER_COUNT;
    req.type   = buf_type;
    req.memory = V4L2_MEMORY_MMAP;

    if (xioctl(g_fd, VIDIOC_REQBUFS, &req) < 0) {
        fprintf(stderr, "VIDIOC_REQBUFS failed\n");
        return -1;
    }

    if (req.count < 2) {
        fprintf(stderr, "Insufficient buffer memory\n");
        return -1;
    }

    g_buffers = calloc(req.count, sizeof(struct buffer));
    if (!g_buffers) {
        fprintf(stderr, "Out of memory\n");
        return -1;
    }

    g_n_buffers = req.count;

    for (i = 0; i < g_n_buffers; ++i) {
        struct v4l2_buffer buf;
        struct v4l2_plane  planes[1];

        CLEAR(buf);
        CLEAR(planes);
        buf.type   = buf_type;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index  = i;

        if (buf_type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
            buf.m.planes = planes;
            buf.length   = 1;
        }

        if (xioctl(g_fd, VIDIOC_QUERYBUF, &buf) < 0) {
            fprintf(stderr, "VIDIOC_QUERYBUF failed\n");
            return -1;
        }

        if (buf_type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
            g_buffers[i].length = buf.m.planes[0].length;
            g_buffers[i].start  = mmap(NULL, buf.m.planes[0].length,
                                      PROT_READ | PROT_WRITE, MAP_SHARED,
                                      g_fd, buf.m.planes[0].m.mem_offset);
        } else {
            g_buffers[i].length = buf.length;
            g_buffers[i].start  = mmap(NULL, buf.length,
                                      PROT_READ | PROT_WRITE, MAP_SHARED,
                                      g_fd, buf.m.offset);
        }

        if (g_buffers[i].start == MAP_FAILED) {
            fprintf(stderr, "mmap failed\n");
            return -1;
        }

        /* Export DMA fd for DRM */
        CLEAR(expbuf);
        expbuf.type = buf_type;
        expbuf.index = i;
        expbuf.flags = O_CLOEXEC;
        if (xioctl(g_fd, VIDIOC_EXPBUF, &expbuf) < 0) {
            fprintf(stderr, "VIDIOC_EXPBUF failed\n");
            return -1;
        }
        g_buffers[i].export_fd = expbuf.fd;
        printf("Buffer %u: fd=%d, size=%zu\n", i, expbuf.fd, g_buffers[i].length);
    }

    return 0;
}

static int start_capturing(enum v4l2_buf_type buf_type)
{
    unsigned int i;
    struct v4l2_buffer buf;
    struct v4l2_plane  planes[1];

    for (i = 0; i < g_n_buffers; ++i) {
        CLEAR(buf);
        CLEAR(planes);
        buf.type   = buf_type;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index  = i;

        if (buf_type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
            buf.m.planes = planes;
            buf.length   = 1;
        }

        if (xioctl(g_fd, VIDIOC_QBUF, &buf) < 0) {
            fprintf(stderr, "VIDIOC_QBUF failed\n");
            return -1;
        }
    }

    if (xioctl(g_fd, VIDIOC_STREAMON, &buf_type) < 0) {
        fprintf(stderr, "VIDIOC_STREAMON failed\n");
        return -1;
    }

    printf("Stream ON\n");
    return 0;
}

static void stop_capturing(enum v4l2_buf_type buf_type)
{
    if (xioctl(g_fd, VIDIOC_STREAMOFF, &buf_type) < 0) {
        fprintf(stderr, "VIDIOC_STREAMOFF failed\n");
    }
}

static void uninit_device(void)
{
    unsigned int i;

    for (i = 0; i < g_n_buffers; ++i) {
        munmap(g_buffers[i].start, g_buffers[i].length);
        close(g_buffers[i].export_fd);
    }

    free(g_buffers);
    g_buffers   = NULL;
    g_n_buffers = 0;
}

static const char *ae_mode_name(void)
{
    switch (g_ae_mode) {
    case AE_CTRL_MODE_AUTO:
        return "AUTO";
    case AE_CTRL_MODE_MANUAL_SHUTTER:
        return "MANUAL-S";
    case AE_CTRL_MODE_MANUAL_SHUTTER_ISO:
        return "MANUAL-SI";
    default:
        return "UNKNOWN";
    }
}

static const char *awb_mode_name(void)
{
    return (g_awb_mode == AWB_CTRL_MODE_AUTO) ? "AUTO" : "MANUAL-P";
}

static void format_shutter(float sec, char *buf, size_t size)
{
    if (sec <= 0.0f) {
        snprintf(buf, size, "N/A");
        return;
    }

    if (sec >= 1.0f) {
        snprintf(buf, size, "%.2fs", sec);
        return;
    }

    snprintf(buf, size, "1/%.0f", 1.0f / sec);
}

static float current_shutter_value(void)
{
    return g_shutter_presets[g_shutter_idx];
}

static int current_iso_value(void)
{
    return g_iso_presets[g_iso_idx];
}

static float current_iso_gain_value(void)
{
    return g_iso_gain_presets[g_iso_idx];
}

static float current_ev_value(void)
{
    return g_ev_presets[g_ev_idx];
}

static const anti_flicker_mode_t *current_anti_flicker_mode(void)
{
    return &g_anti_flicker_modes[g_anti_flicker_idx];
}

static const awb_preset_t *current_awb_preset(void)
{
    return &g_awb_presets[g_awb_preset_idx];
}

static const char *focus_mode_name(opMode_t mode)
{
    switch (mode) {
    case OP_AUTO:
        return "AUTO";
    case OP_MANUAL:
        return "MANUAL";
    case OP_SEMI_AUTO:
        return "SEMI";
    default:
        return "UNKNOWN";
    }
}

static void print_control_status(void)
{
    char shutter_str[32];
    rk_aiq_wb_querry_info_t wb_info;
    int has_ae_info = 0;
    int has_wb_info = 0;
#if USE_NEWSTRUCT
    ae_api_queryInfo_t ae_info;
#else
    Uapi_ExpQueryInfo_t ae_info;
#endif

    if (g_aiq_ctx)
        update_sharpness_state_from_aiq();
    format_shutter(current_shutter_value(), shutter_str, sizeof(shutter_str));
    printf("[CTRL] AE=%s%s ISO=%s EV=%+.1f Sharp=%u AFlicker=%s AWB=%s%s awb_preset=%s AF=%s shutter=%s\n",
           ae_mode_name(),
           g_ae_lock_on ? "(LOCK)" : "",
           g_ae_mode == AE_CTRL_MODE_MANUAL_SHUTTER_ISO ? "MANUAL" : "AUTO",
           current_ev_value(),
           g_sharpness_level,
           current_anti_flicker_mode()->name,
           awb_mode_name(),
            g_awb_lock_on ? "(LOCK)" : "",
            current_awb_preset()->name,
           focus_mode_name(g_focus_state.mode),
           shutter_str);
    if (g_ae_mode == AE_CTRL_MODE_MANUAL_SHUTTER_ISO)
        printf("[CTRL] manual ISO=%d gain=%.1fx\n", current_iso_value(), current_iso_gain_value());
    if (update_focus_state_from_aiq() == 0 && g_focus_state.range_valid) {
        printf("[AF-REAL] mode=%s pos=%d range=[%d,%d]\n",
               focus_mode_name(g_focus_state.mode), g_focus_state.pos,
               g_focus_state.range.min_pos, g_focus_state.range.max_pos);
    }

    if (g_aiq_ctx) {
        if (query_ae_info(&ae_info) == 0)
            has_ae_info = 1;
        if (query_awb_info(&wb_info) == 0)
            has_wb_info = 1;
    }

    if (has_ae_info) {
        char real_shutter_str[32];
        float total_gain;

#if USE_NEWSTRUCT
        format_shutter(ae_info.linExpInfo.expParam.integration_time,
                       real_shutter_str, sizeof(real_shutter_str));
        total_gain = ae_info.linExpInfo.expParam.analog_gain *
                     ae_info.linExpInfo.expParam.isp_dgain;
        printf("[AE-REAL] shutter=%s again=%.3fx isp_dgain=%.3fx total=%.3fx iso=%d luma=%.2f converged=%s envLv=%.2f\n",
               real_shutter_str,
               ae_info.linExpInfo.expParam.analog_gain,
               ae_info.linExpInfo.expParam.isp_dgain,
               total_gain,
               ae_info.linExpInfo.expParam.iso,
               ae_info.linExpInfo.meanLuma,
               ae_info.isConverged ? "yes" : "no",
               ae_info.gblEnvLv);
#else
        format_shutter(ae_info.LinAeInfo.LinearExp.integration_time,
                       real_shutter_str, sizeof(real_shutter_str));
        total_gain = ae_info.LinAeInfo.LinearExp.analog_gain *
                     ae_info.LinAeInfo.LinearExp.isp_dgain;
        printf("[AE-REAL] shutter=%s again=%.3fx isp_dgain=%.3fx total=%.3fx iso=%d luma=%.2f converged=%s envLv=%.2f\n",
               real_shutter_str,
               ae_info.LinAeInfo.LinearExp.analog_gain,
               ae_info.LinAeInfo.LinearExp.isp_dgain,
               total_gain,
               ae_info.LinAeInfo.LinearExp.iso,
               ae_info.LinAeInfo.MeanLuma,
               ae_info.IsConverged ? "yes" : "no",
               ae_info.GlobalEnvLv);
#endif
    }

    if (has_wb_info) {
        printf("[AWB-REAL] gain=[%.3f %.3f %.3f %.3f] cct=%.0f cri=%.2f lv=%u converged=%s\n",
               wb_info.gain.rgain, wb_info.gain.grgain,
               wb_info.gain.gbgain, wb_info.gain.bgain,
               wb_info.cctGloabl.CCT, wb_info.cctGloabl.CCRI,
               wb_info.LVValue,
               wb_info.awbConverged ? "yes" : "no");
    }
}

static int get_ae_exp_attr(
#if USE_NEWSTRUCT
    ae_api_expSwAttr_t *exp_attr
#else
    Uapi_ExpSwAttrV2_t *exp_attr
#endif
)
{
    XCamReturn ret;

    if (!g_aiq_ctx)
        return -1;

    memset(exp_attr, 0, sizeof(*exp_attr));
    ret = rk_aiq_user_api2_ae_getExpSwAttr(g_aiq_ctx, exp_attr);
    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[AE] getExpSwAttr failed: %d\n", ret);
        return -1;
    }

    return 0;
}

static int set_ae_exp_attr(
#if USE_NEWSTRUCT
    const ae_api_expSwAttr_t *exp_attr
#else
    const Uapi_ExpSwAttrV2_t *exp_attr
#endif
)
{
    XCamReturn ret;

    if (!g_aiq_ctx)
        return -1;

    ret = rk_aiq_user_api2_ae_setExpSwAttr(g_aiq_ctx, *exp_attr);
    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[AE] setExpSwAttr failed: %d\n", ret);
        return -1;
    }

    return 0;
}

static int get_lin_exp_attr(
#if USE_NEWSTRUCT
    ae_api_linExpAttr_t *lin_exp_attr
#else
    Uapi_LinExpAttrV2_t *lin_exp_attr
#endif
)
{
    XCamReturn ret;

    if (!g_aiq_ctx)
        return -1;

    memset(lin_exp_attr, 0, sizeof(*lin_exp_attr));
    ret = rk_aiq_user_api2_ae_getLinExpAttr(g_aiq_ctx, lin_exp_attr);
    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[AE] getLinExpAttr failed: %d\n", ret);
        return -1;
    }

    return 0;
}

static int set_lin_exp_attr(
#if USE_NEWSTRUCT
    const ae_api_linExpAttr_t *lin_exp_attr
#else
    const Uapi_LinExpAttrV2_t *lin_exp_attr
#endif
)
{
    XCamReturn ret;

    if (!g_aiq_ctx)
        return -1;

    ret = rk_aiq_user_api2_ae_setLinExpAttr(g_aiq_ctx, *lin_exp_attr);
    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[AE] setLinExpAttr failed: %d\n", ret);
        return -1;
    }

    return 0;
}

static int query_ae_info(
#if USE_NEWSTRUCT
    ae_api_queryInfo_t *query_info
#else
    Uapi_ExpQueryInfo_t *query_info
#endif
)
{
    XCamReturn ret;

    if (!g_aiq_ctx || !query_info)
        return -1;

    memset(query_info, 0, sizeof(*query_info));
    ret = rk_aiq_user_api2_ae_queryExpResInfo(g_aiq_ctx, query_info);
    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[AE] queryExpResInfo failed: %d\n", ret);
        return -1;
    }

    return 0;
}

static int query_awb_info(rk_aiq_wb_querry_info_t *wb_info)
{
    XCamReturn ret;

    if (!g_aiq_ctx || !wb_info)
        return -1;

    memset(wb_info, 0, sizeof(*wb_info));
    ret = rk_aiq_user_api2_awb_QueryWBInfo(g_aiq_ctx, wb_info);
    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[AWB] QueryWBInfo failed: %d\n", ret);
        return -1;
    }

    return 0;
}

static int update_anti_flicker_state_from_aiq(void)
{
    expPwrLineFreq_t freq = EXP_PWR_LINE_FREQ_DIS;
    XCamReturn ret;
    size_t i;

    if (!g_aiq_ctx)
        return -1;

    ret = rk_aiq_uapi2_getExpPwrLineFreqMode(g_aiq_ctx, &freq);
    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[AE] getExpPwrLineFreqMode failed: %d\n", ret);
        return -1;
    }

    for (i = 0; i < sizeof(g_anti_flicker_modes) / sizeof(g_anti_flicker_modes[0]); ++i) {
        if (g_anti_flicker_modes[i].mode == freq) {
            g_anti_flicker_idx = (int)i;
            return 0;
        }
    }

    g_anti_flicker_idx = 0;
    return 0;
}

static int set_anti_flicker_mode(expPwrLineFreq_t freq)
{
    XCamReturn ret;

    if (!g_aiq_ctx)
        return -1;

    ret = rk_aiq_uapi2_setExpPwrLineFreqMode(g_aiq_ctx, freq);
    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[AE] setExpPwrLineFreqMode failed: %d\n", ret);
        return -1;
    }

    return update_anti_flicker_state_from_aiq();
}

static int update_sharpness_state_from_aiq(void)
{
    XCamReturn ret;
    unsigned int level = 0;

    if (!g_aiq_ctx)
        return -1;

    ret = rk_aiq_uapi2_getSharpness(g_aiq_ctx, &level);
    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[SHARP] getSharpness failed: %d\n", ret);
        return -1;
    }

    g_sharpness_level = level;
    return 0;
}

static int set_sharpness_level(unsigned int level)
{
    XCamReturn ret;

    if (!g_aiq_ctx)
        return -1;
    if (level > 100)
        level = 100;

    ret = rk_aiq_uapi2_setSharpness(g_aiq_ctx, level);
    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[SHARP] setSharpness failed: %d\n", ret);
        return -1;
    }

    g_sharpness_level = level;
    return 0;
}

static void step_sharpness(int delta)
{
    int new_level;

    if (!g_aiq_ctx) {
        printf("[3A] rkaiq not available\n");
        return;
    }

    if (update_sharpness_state_from_aiq() < 0)
        return;

    new_level = (int)g_sharpness_level + delta * 5;
    if (new_level < 0)
        new_level = 0;
    if (new_level > 100)
        new_level = 100;

    if ((unsigned int)new_level == g_sharpness_level) {
        printf("[SHARP] level already at %u\n", g_sharpness_level);
        return;
    }

    if (set_sharpness_level((unsigned int)new_level) < 0)
        return;

    printf("[SHARP] level=%u\n", g_sharpness_level);
}

static int update_focus_state_from_aiq(void)
{
    opMode_t mode = OP_AUTO;
    short pos = 0;
    rk_aiq_af_focusrange range;
    XCamReturn ret;

    if (!g_aiq_ctx)
        return -1;

    memset(&range, 0, sizeof(range));

    ret = rk_aiq_uapi2_getFocusMode(g_aiq_ctx, &mode);
    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[AF] getFocusMode failed: %d\n", ret);
        return -1;
    }

    ret = rk_aiq_uapi2_getFocusPosition(g_aiq_ctx, &pos);
    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[AF] getFocusPosition failed: %d\n", ret);
        return -1;
    }

    ret = rk_aiq_uapi2_getFocusRange(g_aiq_ctx, &range);
    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[AF] getFocusRange failed: %d\n", ret);
        g_focus_state.mode = mode;
        g_focus_state.pos = pos;
        g_focus_state.range_valid = 0;
        return -1;
    }

    g_focus_state.mode = mode;
    g_focus_state.pos = pos;
    g_focus_state.range = range;
    g_focus_state.range_valid = 1;
    return 0;
}

static int set_focus_mode(opMode_t mode)
{
    XCamReturn ret;

    if (!g_aiq_ctx)
        return -1;

    ret = rk_aiq_uapi2_setFocusMode(g_aiq_ctx, mode);
    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[AF] setFocusMode failed: %d\n", ret);
        return -1;
    }

    return update_focus_state_from_aiq();
}

static int update_ev_state_from_aiq(void)
{
#if USE_NEWSTRUCT
    ae_api_linExpAttr_t lin_exp_attr;
    float ev_bias;
#else
    Uapi_LinExpAttrV2_t lin_exp_attr;
    float ev_bias;
#endif
    size_t i;
    size_t nearest = 0;
    float best_diff;

    if (get_lin_exp_attr(&lin_exp_attr) < 0)
        return -1;

#if USE_NEWSTRUCT
    ev_bias = lin_exp_attr.sw_aeT_evBias_strg;
#else
    ev_bias = lin_exp_attr.Params.Evbias;
#endif

    best_diff = fabsf(ev_bias - g_ev_presets[0]);
    for (i = 1; i < sizeof(g_ev_presets) / sizeof(g_ev_presets[0]); ++i) {
        float diff = fabsf(ev_bias - g_ev_presets[i]);
        if (diff < best_diff) {
            best_diff = diff;
            nearest = i;
        }
    }

    g_ev_idx = (int)nearest;
    return 0;
}

static int apply_ev_bias(float ev_bias)
{
#if USE_NEWSTRUCT
    ae_api_linExpAttr_t lin_exp_attr;
#else
    Uapi_LinExpAttrV2_t lin_exp_attr;
#endif

    if (get_lin_exp_attr(&lin_exp_attr) < 0)
        return -1;

#if USE_NEWSTRUCT
    lin_exp_attr.sw_aeT_evBias_strg = ev_bias;
#else
    lin_exp_attr.Params.Evbias = ev_bias;
#endif

    if (set_lin_exp_attr(&lin_exp_attr) < 0)
        return -1;

    return 0;
}

static int update_ae_state_from_aiq(void)
{
#if USE_NEWSTRUCT
    ae_api_expSwAttr_t exp_attr;
#else
    Uapi_ExpSwAttrV2_t exp_attr;
#endif

    if (get_ae_exp_attr(&exp_attr) < 0)
        return -1;

#if USE_NEWSTRUCT
    g_ae_on = exp_attr.commCtrl.sw_aeT_opt_mode == RK_AIQ_OP_MODE_AUTO ? 1 : 0;
    if (exp_attr.commCtrl.sw_aeT_opt_mode == RK_AIQ_OP_MODE_MANUAL &&
        exp_attr.commCtrl.meCtrl.linMe.sw_aeT_manTime_en) {
        g_ae_mode = exp_attr.commCtrl.meCtrl.linMe.sw_aeT_manGain_en ?
            AE_CTRL_MODE_MANUAL_SHUTTER_ISO : AE_CTRL_MODE_MANUAL_SHUTTER;
    } else {
        g_ae_mode = AE_CTRL_MODE_AUTO;
    }
#else
    g_ae_on = exp_attr.AecOpType == RK_AIQ_OP_MODE_AUTO ? 1 : 0;
    if (exp_attr.AecOpType == RK_AIQ_OP_MODE_MANUAL &&
        exp_attr.stManual.LinearAE.ManualTimeEn) {
        g_ae_mode = exp_attr.stManual.LinearAE.ManualGainEn ?
            AE_CTRL_MODE_MANUAL_SHUTTER_ISO : AE_CTRL_MODE_MANUAL_SHUTTER;
    } else {
        g_ae_mode = AE_CTRL_MODE_AUTO;
    }
#endif

    return 0;
}

static int set_ae_lock_enabled(int on)
{
    XCamReturn ret;

    if (!g_aiq_ctx)
        return -1;

    ret = rk_aiq_uapi2_setAeLock(g_aiq_ctx, on ? true : false);
    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[AE] setAeLock failed: %d\n", ret);
        return -1;
    }

    g_ae_lock_on = on ? 1 : 0;
    return 0;
}

static int set_ae_enabled(int on)
{
#if USE_NEWSTRUCT
    ae_api_expSwAttr_t exp_attr;
#else
    Uapi_ExpSwAttrV2_t exp_attr;
#endif

    if (get_ae_exp_attr(&exp_attr) < 0)
        return -1;

#if USE_NEWSTRUCT
    exp_attr.commCtrl.sw_aeT_opt_mode = on ? RK_AIQ_OP_MODE_AUTO : RK_AIQ_OP_MODE_MANUAL;
    if (on) {
        exp_attr.commCtrl.meCtrl.linMe.sw_aeT_manTime_en = false;
        exp_attr.commCtrl.meCtrl.linMe.sw_aeT_manGain_en = false;
        exp_attr.commCtrl.meCtrl.linMe.sw_aeT_manIspDGain_en = false;
        exp_attr.commCtrl.meCtrl.hdrMe.sw_aeT_manTime_en = false;
        exp_attr.commCtrl.meCtrl.hdrMe.sw_aeT_manGain_en = false;
        exp_attr.commCtrl.meCtrl.hdrMe.sw_aeT_manIspDGain_en = false;
    }
#else
    exp_attr.AecOpType = on ? RK_AIQ_OP_MODE_AUTO : RK_AIQ_OP_MODE_MANUAL;
    if (on) {
        exp_attr.stManual.LinearAE.ManualTimeEn = false;
        exp_attr.stManual.LinearAE.ManualGainEn = false;
        exp_attr.stManual.LinearAE.ManualIspDgainEn = false;
        exp_attr.stManual.HdrAE.ManualTimeEn = false;
        exp_attr.stManual.HdrAE.ManualGainEn = false;
        exp_attr.stManual.HdrAE.ManualIspDgainEn = false;
    }
#endif

    if (set_ae_exp_attr(&exp_attr) < 0)
        return -1;

    g_ae_on = on ? 1 : 0;
    g_ae_mode = on ? AE_CTRL_MODE_AUTO : AE_CTRL_MODE_MANUAL_SHUTTER;
    if (!on)
        g_ae_lock_on = 0;
    return 0;
}

static int apply_manual_ae(float shutter_sec, int manual_gain, float gain_value)
{
#if USE_NEWSTRUCT
    ae_api_expSwAttr_t exp_attr;
#else
    Uapi_ExpSwAttrV2_t exp_attr;
#endif

    if (get_ae_exp_attr(&exp_attr) < 0)
        return -1;

#if USE_NEWSTRUCT
    exp_attr.commCtrl.sw_aeT_opt_mode = RK_AIQ_OP_MODE_MANUAL;
    exp_attr.commCtrl.meCtrl.linMe.sw_aeT_manTime_en = true;
    exp_attr.commCtrl.meCtrl.linMe.sw_aeT_manGain_en = manual_gain ? true : false;
    exp_attr.commCtrl.meCtrl.linMe.sw_aeT_manIspDGain_en = false;
    exp_attr.commCtrl.meCtrl.linMe.sw_aeT_manTime_val = shutter_sec;
    if (manual_gain)
        exp_attr.commCtrl.meCtrl.linMe.sw_aeT_manGain_val = gain_value;
    exp_attr.commCtrl.meCtrl.hdrMe.sw_aeT_manTime_en = true;
    exp_attr.commCtrl.meCtrl.hdrMe.sw_aeT_manGain_en = manual_gain ? true : false;
    exp_attr.commCtrl.meCtrl.hdrMe.sw_aeT_manIspDGain_en = false;
    exp_attr.commCtrl.meCtrl.hdrMe.sw_aeT_manTime_val[0] = shutter_sec;
    exp_attr.commCtrl.meCtrl.hdrMe.sw_aeT_manTime_val[1] = shutter_sec;
    exp_attr.commCtrl.meCtrl.hdrMe.sw_aeT_manTime_val[2] = shutter_sec;
    if (manual_gain) {
        exp_attr.commCtrl.meCtrl.hdrMe.sw_aeT_manGain_val[0] = gain_value;
        exp_attr.commCtrl.meCtrl.hdrMe.sw_aeT_manGain_val[1] = gain_value;
        exp_attr.commCtrl.meCtrl.hdrMe.sw_aeT_manGain_val[2] = gain_value;
    }
#else
    exp_attr.AecOpType = RK_AIQ_OP_MODE_MANUAL;
    exp_attr.stManual.LinearAE.ManualTimeEn = true;
    exp_attr.stManual.LinearAE.ManualGainEn = manual_gain ? true : false;
    exp_attr.stManual.LinearAE.ManualIspDgainEn = false;
    exp_attr.stManual.LinearAE.TimeValue = shutter_sec;
    if (manual_gain)
        exp_attr.stManual.LinearAE.GainValue = gain_value;
    exp_attr.stManual.HdrAE.ManualTimeEn = true;
    exp_attr.stManual.HdrAE.ManualGainEn = manual_gain ? true : false;
    exp_attr.stManual.HdrAE.ManualIspDgainEn = false;
    exp_attr.stManual.HdrAE.TimeValue[0] = shutter_sec;
    exp_attr.stManual.HdrAE.TimeValue[1] = shutter_sec;
    exp_attr.stManual.HdrAE.TimeValue[2] = shutter_sec;
    if (manual_gain) {
        exp_attr.stManual.HdrAE.GainValue[0] = gain_value;
        exp_attr.stManual.HdrAE.GainValue[1] = gain_value;
        exp_attr.stManual.HdrAE.GainValue[2] = gain_value;
    }
#endif

    if (set_ae_exp_attr(&exp_attr) < 0)
        return -1;

    if (g_ae_lock_on)
        g_ae_lock_on = 0;
    g_ae_on = 0;
    g_ae_mode = manual_gain ? AE_CTRL_MODE_MANUAL_SHUTTER_ISO : AE_CTRL_MODE_MANUAL_SHUTTER;
    return 0;
}

static void step_shutter(int delta)
{
    int new_idx;
    char shutter_str[32];

    if (!g_aiq_ctx) {
        printf("[3A] rkaiq not available\n");
        return;
    }

    new_idx = g_shutter_idx + delta;
    if (new_idx < 0)
        new_idx = 0;
    if (new_idx >= (int)(sizeof(g_shutter_presets) / sizeof(g_shutter_presets[0])))
        new_idx = (int)(sizeof(g_shutter_presets) / sizeof(g_shutter_presets[0])) - 1;

    if (new_idx == g_shutter_idx && g_ae_mode == AE_CTRL_MODE_MANUAL_SHUTTER) {
        format_shutter(current_shutter_value(), shutter_str, sizeof(shutter_str));
        printf("[AE] shutter already at %s\n", shutter_str);
        return;
    }

    g_shutter_idx = new_idx;
    if (apply_manual_ae(current_shutter_value(),
                        g_ae_mode == AE_CTRL_MODE_MANUAL_SHUTTER_ISO,
                        current_iso_gain_value()) < 0)
        return;

    format_shutter(current_shutter_value(), shutter_str, sizeof(shutter_str));
    printf("[AE] manual shutter = %s\n", shutter_str);
}

static void step_iso(int delta)
{
    int new_idx;

    if (!g_aiq_ctx) {
        printf("[3A] rkaiq not available\n");
        return;
    }

    new_idx = g_iso_idx + delta;
    if (new_idx < 0)
        new_idx = 0;
    if (new_idx >= (int)(sizeof(g_iso_presets) / sizeof(g_iso_presets[0])))
        new_idx = (int)(sizeof(g_iso_presets) / sizeof(g_iso_presets[0])) - 1;

    if (new_idx == g_iso_idx && g_ae_mode == AE_CTRL_MODE_MANUAL_SHUTTER_ISO) {
        printf("[AE] ISO already at %d\n", current_iso_value());
        return;
    }

    g_iso_idx = new_idx;
    if (apply_manual_ae(current_shutter_value(), 1, current_iso_gain_value()) < 0)
        return;

    printf("[AE] manual ISO = %d (gain %.1fx)\n",
           current_iso_value(), current_iso_gain_value());
}

static void step_ev(int delta)
{
    int new_idx;

    if (!g_aiq_ctx) {
        printf("[3A] rkaiq not available\n");
        return;
    }

    new_idx = g_ev_idx + delta;
    if (new_idx < 0)
        new_idx = 0;
    if (new_idx >= (int)(sizeof(g_ev_presets) / sizeof(g_ev_presets[0])))
        new_idx = (int)(sizeof(g_ev_presets) / sizeof(g_ev_presets[0])) - 1;

    if (new_idx == g_ev_idx) {
        printf("[AE] EV already at %+.1f\n", current_ev_value());
        return;
    }

    g_ev_idx = new_idx;
    if (apply_ev_bias(current_ev_value()) < 0)
        return;

    if (g_ae_mode == AE_CTRL_MODE_AUTO)
        printf("[AE] EV = %+.1f\n", current_ev_value());
    else
        printf("[AE] EV preset = %+.1f (takes effect when AE AUTO)\n", current_ev_value());
}

static void cycle_anti_flicker(void)
{
    int new_idx;

    if (!g_aiq_ctx) {
        printf("[3A] rkaiq not available\n");
        return;
    }

    new_idx = g_anti_flicker_idx + 1;
    if (new_idx >= (int)(sizeof(g_anti_flicker_modes) / sizeof(g_anti_flicker_modes[0])))
        new_idx = 0;

    if (set_anti_flicker_mode(g_anti_flicker_modes[new_idx].mode) < 0)
        return;

    printf("[AE] anti-flicker = %s\n", current_anti_flicker_mode()->name);
}

static void toggle_focus_mode(void)
{
    if (!g_aiq_ctx) {
        printf("[3A] rkaiq not available\n");
        return;
    }

    if (update_focus_state_from_aiq() < 0)
        return;

    if (g_focus_state.mode == OP_MANUAL) {
        if (set_focus_mode(OP_AUTO) < 0)
            return;
    } else {
        if (set_focus_mode(OP_MANUAL) < 0)
            return;
    }

    printf("[AF] %s\n", focus_mode_name(g_focus_state.mode));
}

static void step_focus_position(int delta)
{
    short new_pos;
    XCamReturn ret;

    if (!g_aiq_ctx) {
        printf("[3A] rkaiq not available\n");
        return;
    }

    if (update_focus_state_from_aiq() < 0)
        return;
    if (!g_focus_state.range_valid) {
        printf("[AF] focus range unavailable\n");
        return;
    }
    if (g_focus_state.mode != OP_MANUAL) {
        if (set_focus_mode(OP_MANUAL) < 0)
            return;
    }

    new_pos = g_focus_state.pos + delta;
    if (new_pos < g_focus_state.range.min_pos)
        new_pos = g_focus_state.range.min_pos;
    if (new_pos > g_focus_state.range.max_pos)
        new_pos = g_focus_state.range.max_pos;
    if (new_pos == g_focus_state.pos) {
        printf("[AF] focus already at %d\n", g_focus_state.pos);
        return;
    }

    ret = rk_aiq_uapi2_setFocusPosition(g_aiq_ctx, new_pos);
    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[AF] setFocusPosition failed: %d\n", ret);
        return;
    }

    if (update_focus_state_from_aiq() < 0)
        return;
    printf("[AF] manual focus pos=%d\n", g_focus_state.pos);
}

static void oneshot_focus(void)
{
    XCamReturn ret;

    if (!g_aiq_ctx) {
        printf("[3A] rkaiq not available\n");
        return;
    }

    ret = rk_aiq_uapi2_oneshotFocus(g_aiq_ctx);
    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[AF] oneshotFocus failed: %d\n", ret);
        return;
    }

    printf("[AF] oneshot trigger\n");
}

static int update_awb_state_from_aiq(void)
{
    opMode_t mode = OP_INVAL;
    XCamReturn ret;

    if (!g_aiq_ctx)
        return -1;

    ret = rk_aiq_uapi2_getWBMode(g_aiq_ctx, &mode);
    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[AWB] getWBMode failed: %d\n", ret);
        return -1;
    }

    g_awb_on = (mode == OP_AUTO) ? 1 : 0;
    g_awb_mode = g_awb_on ? AWB_CTRL_MODE_AUTO : AWB_CTRL_MODE_MANUAL_PRESET;
    return 0;
}

static int set_awb_enabled(int on)
{
    XCamReturn ret;

    if (!g_aiq_ctx)
        return -1;

    if (on) {
        ret = rk_aiq_uapi2_setWBMode(g_aiq_ctx, OP_AUTO);
        if (ret != XCAM_RETURN_NO_ERROR) {
            fprintf(stderr, "[AWB] setWBMode(AUTO) failed: %d\n", ret);
            return -1;
        }
        g_awb_on = 1;
        g_awb_mode = AWB_CTRL_MODE_AUTO;
        return 0;
    } else {
        rk_aiq_wb_gain_t gain;

        memset(&gain, 0, sizeof(gain));
        ret = rk_aiq_uapi2_getWBGain(g_aiq_ctx, &gain);
        if (ret != XCAM_RETURN_NO_ERROR) {
            fprintf(stderr, "[AWB] getWBGain failed: %d\n", ret);
            return -1;
        }

        ret = rk_aiq_uapi2_setWBMode(g_aiq_ctx, OP_MANUAL);
        if (ret != XCAM_RETURN_NO_ERROR) {
            fprintf(stderr, "[AWB] setWBMode(MANUAL) failed: %d\n", ret);
            return -1;
        }

        ret = rk_aiq_uapi2_setMWBGain(g_aiq_ctx, &gain);
        if (ret != XCAM_RETURN_NO_ERROR) {
            fprintf(stderr, "[AWB] setMWBGain failed: %d\n", ret);
            return -1;
        }
        g_awb_on = 0;
        g_awb_mode = AWB_CTRL_MODE_MANUAL_PRESET;
        g_awb_lock_on = 0;
        return 0;
    }
}

static int set_awb_lock_enabled(int on)
{
    XCamReturn ret;

    if (!g_aiq_ctx)
        return -1;

    if (on)
        ret = rk_aiq_user_api2_awb_Lock(g_aiq_ctx);
    else
        ret = rk_aiq_user_api2_awb_Unlock(g_aiq_ctx);

    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[AWB] %s failed: %d\n", on ? "Lock" : "Unlock", ret);
        return -1;
    }

    g_awb_lock_on = on ? 1 : 0;
    return 0;
}

static int apply_manual_awb_preset(const awb_preset_t *preset)
{
    XCamReturn ret;
    rk_aiq_wb_gain_t gain;

    if (!g_aiq_ctx || !preset)
        return -1;

    gain = preset->gain;

    ret = rk_aiq_uapi2_setWBMode(g_aiq_ctx, OP_MANUAL);
    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[AWB] setWBMode(MANUAL) failed: %d\n", ret);
        return -1;
    }

    ret = rk_aiq_uapi2_setMWBGain(g_aiq_ctx, &gain);
    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[AWB] setMWBGain failed: %d\n", ret);
        return -1;
    }

    g_awb_on = 0;
    g_awb_mode = AWB_CTRL_MODE_MANUAL_PRESET;
    g_awb_lock_on = 0;
    return 0;
}

static void step_awb_preset(int delta)
{
    int new_idx;

    if (!g_aiq_ctx) {
        printf("[3A] rkaiq not available\n");
        return;
    }

    new_idx = g_awb_preset_idx + delta;
    if (new_idx < 0)
        new_idx = 0;
    if (new_idx >= (int)(sizeof(g_awb_presets) / sizeof(g_awb_presets[0])))
        new_idx = (int)(sizeof(g_awb_presets) / sizeof(g_awb_presets[0])) - 1;

    if (new_idx == g_awb_preset_idx && g_awb_mode == AWB_CTRL_MODE_MANUAL_PRESET) {
        printf("[AWB] preset already at %s\n", current_awb_preset()->name);
        return;
    }

    g_awb_preset_idx = new_idx;
    if (apply_manual_awb_preset(current_awb_preset()) < 0)
        return;

    printf("[AWB] manual preset = %s\n", current_awb_preset()->name);
}

/* Toggle AE on/off via rkaiq uAPI */
static void toggle_ae(void)
{
    char shutter_str[32];

    if (!g_aiq_ctx) {
        printf("[3A] rkaiq not available\n");
        return;
    }

    if (update_ae_state_from_aiq() < 0)
        return;
    if (g_ae_mode == AE_CTRL_MODE_AUTO) {
        if (g_ae_lock_on && set_ae_lock_enabled(0) < 0)
            return;
        if (apply_manual_ae(current_shutter_value(), 0, current_iso_gain_value()) < 0)
            return;
        format_shutter(current_shutter_value(), shutter_str, sizeof(shutter_str));
        printf("[AE] MANUAL shutter=%s\n", shutter_str);
    } else {
        if (set_ae_enabled(1) < 0)
            return;
        printf("[AE] AUTO\n");
    }
}

static void toggle_ae_lock(void)
{
    if (!g_aiq_ctx) {
        printf("[3A] rkaiq not available\n");
        return;
    }

    if (update_ae_state_from_aiq() < 0)
        return;
    if (g_ae_mode != AE_CTRL_MODE_AUTO) {
        printf("[AE] lock only works in AE AUTO\n");
        return;
    }

    if (set_ae_lock_enabled(!g_ae_lock_on) < 0)
        return;

    printf("[AE] %s\n", g_ae_lock_on ? "LOCK" : "UNLOCK");
}

/* Toggle AWB on/off via rkaiq uAPI */
static void toggle_awb(void)
{
    if (!g_aiq_ctx) {
        printf("[3A] rkaiq not available\n");
        return;
    }

    if (update_awb_state_from_aiq() < 0)
        return;
    if (g_awb_mode == AWB_CTRL_MODE_AUTO) {
        if (g_awb_lock_on && set_awb_lock_enabled(0) < 0)
            return;
        if (apply_manual_awb_preset(current_awb_preset()) < 0)
            return;
        printf("[AWB] MANUAL preset=%s\n", current_awb_preset()->name);
    } else {
        if (set_awb_enabled(1) < 0)
            return;
        printf("[AWB] AUTO\n");
    }
}

static void toggle_awb_lock(void)
{
    if (!g_aiq_ctx) {
        printf("[3A] rkaiq not available\n");
        return;
    }

    if (update_awb_state_from_aiq() < 0)
        return;
    if (g_awb_mode != AWB_CTRL_MODE_AUTO) {
        printf("[AWB] lock only works in AWB AUTO\n");
        return;
    }

    if (set_awb_lock_enabled(!g_awb_lock_on) < 0)
        return;

    printf("[AWB] %s\n", g_awb_lock_on ? "LOCK" : "UNLOCK");
}

/* Init rkaiq 3A context.
 * Order MUST match rkisp_demo.c:
 *   1. open_device   (done before this call)
 *   2. preInit_scene
 *   3. init
 *   4. prepare
 *   5. start
 *
 * WARNING: rkaiq_3A_server must be killed before running this program.
 *   killall rkaiq_3A_server
 */
static int init_rkaiq(const char *dev_name, int width, int height)
{
    char sns_entity_name[64];
    rk_aiq_working_mode_t work_mode = RK_AIQ_WORKING_MODE_NORMAL;
    XCamReturn ret;

    strcpy(sns_entity_name, rk_aiq_uapi2_sysctl_getBindedSnsEntNmByVd(dev_name));
    if (!sns_entity_name[0]) {
        fprintf(stderr, "[3A] failed to get sensor entity name for %s\n", dev_name);
        return -1;
    }
    printf("[3A] sensor entity: %s\n", sns_entity_name);

    /* Step 1: preInit_scene (same as rkisp_demo.c -r) */
    ret = rk_aiq_uapi2_sysctl_preInit(sns_entity_name, work_mode, NULL);
    if (ret != XCAM_RETURN_NO_ERROR && ret != -1) {
        fprintf(stderr, "[3A] preInit failed: %d\n", ret);
        return -1;
    }

    /* Step 2: init - open the ISP pipeline for this sensor */
    g_aiq_ctx = rk_aiq_uapi2_sysctl_init(sns_entity_name, "/etc/iqfiles", NULL, NULL);
    if (!g_aiq_ctx) {
        fprintf(stderr, "[3A] failed to init rkaiq context\n");
        fprintf(stderr, "[3A] Is rkaiq_3A_server still running? run: killall rkaiq_3A_server\n");
        return -1;
    }

    /* Step 3: prepare - configure ISP for the given resolution */
    ret = rk_aiq_uapi2_sysctl_prepare(g_aiq_ctx, width, height, work_mode);
    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[3A] rk_aiq_uapi2_sysctl_prepare failed: %d\n", ret);
        rk_aiq_uapi2_sysctl_deinit(g_aiq_ctx);
        g_aiq_ctx = NULL;
        return -1;
    }

    /* Step 4: start - begin 3A algorithm processing.
     * This fires the STREAM_START event. If rkaiq_3A_server is still running,
     * it will race to handle this event, causing one side to hang.
     * Solution: kill rkaiq_3A_server before running. */
    ret = rk_aiq_uapi2_sysctl_start(g_aiq_ctx);
    if (ret != XCAM_RETURN_NO_ERROR) {
        fprintf(stderr, "[3A] rk_aiq_uapi2_sysctl_start failed: %d\n", ret);
        rk_aiq_uapi2_sysctl_deinit(g_aiq_ctx);
        g_aiq_ctx = NULL;
        return -1;
    }

    if (update_ae_state_from_aiq() < 0)
        g_ae_on = 1;
    if (update_ev_state_from_aiq() < 0)
        g_ev_idx = 4;
    if (update_anti_flicker_state_from_aiq() < 0)
        g_anti_flicker_idx = 0;
    update_focus_state_from_aiq();
    if (update_sharpness_state_from_aiq() < 0)
        g_sharpness_level = 50;
    if (update_awb_state_from_aiq() < 0)
        g_awb_on = 1;
    g_ae_lock_on = 0;
    g_awb_lock_on = 0;

    printf("[3A] initialized: AE=%s, AWB=%s\n",
           g_ae_on ? "ON" : "OFF", g_awb_on ? "ON" : "OFF");
    return 0;
}

static void deinit_rkaiq(void)
{
    if (g_aiq_ctx) {
        rk_aiq_uapi2_sysctl_stop(g_aiq_ctx, false);
        rk_aiq_uapi2_sysctl_deinit(g_aiq_ctx);
        g_aiq_ctx = NULL;
    }
}

static void print_controls_help(void)
{
    char shutter_str[32];

    format_shutter(current_shutter_value(), shutter_str, sizeof(shutter_str));
    printf("\n=== Interactive Controls ===\n");
    printf("  'e'  Toggle AE auto/manual shutter -- currently %s\n", ae_mode_name());
    printf("  '['  Shorter shutter -- current %s\n", shutter_str);
    printf("  ']'  Longer shutter  -- current %s\n", shutter_str);
    printf("  '-'  Lower ISO -- current %d\n", current_iso_value());
    printf("  '='  Higher ISO -- current %d\n", current_iso_value());
    printf("  'j'  Lower EV -- current %+.1f\n", current_ev_value());
    printf("  'k'  Higher EV -- current %+.1f\n", current_ev_value());
    printf("  'f'  Cycle anti-flicker -- current %s\n", current_anti_flicker_mode()->name);
    printf("  'r'  Lower sharpness -- current %u\n", g_sharpness_level);
    printf("  'y'  Higher sharpness -- current %u\n", g_sharpness_level);
    printf("  'l'  Toggle AE lock -- currently %s\n", g_ae_lock_on ? "LOCK" : "UNLOCK");
    printf("  'w'  Toggle AWB auto/manual preset -- currently %s\n", awb_mode_name());
    printf("  ','  Cooler AWB preset -- current %s\n", current_awb_preset()->name);
    printf("  '.'  Warmer AWB preset -- current %s\n", current_awb_preset()->name);
    printf("  'o'  Toggle AWB lock -- currently %s\n", g_awb_lock_on ? "LOCK" : "UNLOCK");
    printf("  'x'  Toggle AF auto/manual -- currently %s\n", focus_mode_name(g_focus_state.mode));
    printf("  'n'  Focus nearer -- current %d\n", g_focus_state.pos);
    printf("  'm'  Focus farther -- current %d\n", g_focus_state.pos);
    printf("  't'  Trigger one-shot AF\n");
    printf("  's'  Save current frame to /tmp as PPM image\n");
    printf("  'p'  Print current control status\n");
    printf("  'h'  Show this help\n");
    printf("  'q'  Quit\n");
    printf("===========================\n");
}

static int prepare_stdin(int *saved_flags, struct termios *saved_termios,
                         int *termios_ok)
{
    struct termios raw_termios;

    *saved_flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (*saved_flags < 0)
        return -1;
    if (fcntl(STDIN_FILENO, F_SETFL, *saved_flags | O_NONBLOCK) < 0)
        return -1;

    *termios_ok = 0;
    if (tcgetattr(STDIN_FILENO, saved_termios) == 0) {
        raw_termios = *saved_termios;
        raw_termios.c_lflag &= ~(ICANON | ECHO);
        raw_termios.c_cc[VMIN] = 0;
        raw_termios.c_cc[VTIME] = 0;
        if (tcsetattr(STDIN_FILENO, TCSANOW, &raw_termios) == 0)
            *termios_ok = 1;
    }

    return 0;
}

static void restore_stdin(int saved_flags, const struct termios *saved_termios,
                          int termios_ok)
{
    if (termios_ok)
        tcsetattr(STDIN_FILENO, TCSANOW, saved_termios);
    if (saved_flags >= 0)
        fcntl(STDIN_FILENO, F_SETFL, saved_flags);
}

static void control_loop_only(void)
{
    struct termios old_termios;
    int fd_flags = -1;
    int termios_ok = 0;

    if (prepare_stdin(&fd_flags, &old_termios, &termios_ok) < 0) {
        fprintf(stderr, "Failed to prepare stdin: %s\n", strerror(errno));
        return;
    }

    printf("Entering RKAIQ control loop (Ctrl+C or 'q' to quit)...\n");
    printf("Use gst-launch-1.0 or another app to preview the camera stream.\n");
    print_controls_help();
    print_control_status();

    while (g_running) {
        fd_set fds;
        struct timeval tv;

        FD_ZERO(&fds);
        FD_SET(STDIN_FILENO, &fds);

        tv.tv_sec = 1;
        tv.tv_usec = 0;

        if (select(STDIN_FILENO + 1, &fds, NULL, NULL, &tv) < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "select error: %s\n", strerror(errno));
            break;
        }

        if (!FD_ISSET(STDIN_FILENO, &fds))
            continue;

        while (g_running) {
            char ch;
            int n = read(STDIN_FILENO, &ch, 1);
            if (n == 1) {
                handle_keyboard_input(ch);
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                break;
            if (n < 0 && errno == EINTR)
                continue;
            break;
        }
    }

    restore_stdin(fd_flags, &old_termios, termios_ok);
    printf("Control loop ended.\n");
}

#if MANUAL_CAMERA_MODE == MANUAL_CAMERA_MODE_CAPTURE_DISPLAY
static void mainloop(const char *dev_name, int width, int height,
                    int pixelformat, int frame_count,
                    enum v4l2_buf_type buf_type)
{
    struct v4l2_buffer buf;
    struct v4l2_plane  planes[1];
    int disp_width  = (width  > 1920) ? 1920 : width;
    int disp_height = (height > 1080) ? 1080 : height;
    struct termios old_termios;
    int termios_ok = 0;
    int fd_flags = -1;

    (void)dev_name;

    if (prepare_stdin(&fd_flags, &old_termios, &termios_ok) < 0) {
        fprintf(stderr, "Failed to prepare stdin: %s\n", strerror(errno));
        return;
    }

    printf("Entering capture loop (Ctrl+C or 'q' to quit)...\n");
    printf("Press 'h' for interactive controls (AE/AWB/shutter).\n");
    print_controls_help();
    print_control_status();

    while (g_running && (frame_count == -1 || frame_count-- > 0)) {
        fd_set fds;
        struct timeval tv;

        FD_ZERO(&fds);
        FD_SET(g_fd, &fds);
        FD_SET(STDIN_FILENO, &fds);
        int maxfd = (g_fd > STDIN_FILENO) ? g_fd : STDIN_FILENO;

        tv.tv_sec  = 1;
        tv.tv_usec = 0;

        int r = select(maxfd + 1, &fds, NULL, NULL, &tv);
        if (r < 0) {
            if (errno == EINTR) continue;
            fprintf(stderr, "select error: %s\n", strerror(errno));
            break;
        }
        if (r == 0)
            continue;  /* timeout, no fd ready */

        /* Handle keyboard input */
        if (FD_ISSET(STDIN_FILENO, &fds)) {
            char ch;
            int n = read(STDIN_FILENO, &ch, 1);
            if (n == 1)
                handle_keyboard_input(ch);
        }

        /* Handle camera frame */
        if (!FD_ISSET(g_fd, &fds))
            continue;

        CLEAR(buf);
        CLEAR(planes);
        buf.type   = buf_type;
        buf.memory = V4L2_MEMORY_MMAP;

        if (buf_type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
            buf.m.planes = planes;
            buf.length   = 1;
        }

        if (xioctl(g_fd, VIDIOC_DQBUF, &buf) < 0) {
            if (errno == EIO) continue;
            fprintf(stderr, "VIDIOC_DQBUF failed\n");
            break;
        }

        unsigned int idx = buf.index;
        size_t bytesused = (buf_type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) ?
                           buf.m.planes[0].bytesused : buf.bytesused;

        if (g_snapshot_requested) {
            save_snapshot_frame(g_buffers[idx].start, bytesused,
                                width, height, pixelformat);
            g_snapshot_requested = 0;
        }

        /* Display frame via DRM */
        drmDspFrame(width, height, disp_width, disp_height,
                    g_buffers[idx].export_fd,
                    g_buffers[idx].start,
                    DRM_FORMAT_NV12);

        if (xioctl(g_fd, VIDIOC_QBUF, &buf) < 0) {
            fprintf(stderr, "VIDIOC_QBUF failed\n");
            break;
        }

    }

    /* Restore stdin flags */
    restore_stdin(fd_flags, &old_termios, termios_ok);
    printf("Capture loop ended.\n");
}
#endif

static void usage(const char *prog)
{
    printf("Usage: %s [options]\n"
           "Options:\n"
           "  -d, --device   VIDEO_DEVICE   Video device (default: /dev/video0)\n"
           "  -w, --width    WIDTH          Frame width (default: 1920)\n"
           "  -h, --height   HEIGHT         Frame height (default: 1080)\n"
           "  -f, --format   FMT            Pixel format, e.g. NV12 (default: NV12)\n"
           "  -c, --count    COUNT           Number of frames (-1 = infinite, default: -1)\n"
           "  --rkaiq                        Enable AWB/AE control via rkaiq\n"
           "                                 REQUIRES: killall rkaiq_3A_server first!\n"
           "  --help                         Show this help\n"
#if MANUAL_CAMERA_MODE == MANUAL_CAMERA_MODE_RKAIQ_ONLY
           "\nBuild mode:\n"
           "  RKAIQ-only control mode (no V4L2 capture, no DRM display)\n"
           "  Use gst-launch-1.0 or another app to preview the camera stream.\n"
#else
           "\nBuild mode:\n"
           "  Capture + DRM preview + RKAIQ control mode\n"
#endif
           "\nIMPORTANT: When using --rkaiq, you MUST kill the 3A daemon first:\n"
           "  killall rkaiq_3A_server\n"
           "  ./manual_camera -d /dev/videoXX --rkaiq\n"
           "\nInteractive controls (when running):\n"
           "  e  Toggle AE auto/manual shutter\n"
           "  [  Shorter shutter\n"
           "  ]  Longer shutter\n"
           "  -  Lower ISO\n"
           "  =  Higher ISO\n"
           "  j  Lower EV\n"
           "  k  Higher EV\n"
           "  f  Cycle anti-flicker (Off/50Hz/60Hz)\n"
           "  r  Lower sharpness\n"
           "  y  Higher sharpness\n"
           "  l  Toggle AE lock\n"
           "  w  Toggle AWB auto/manual preset\n"
           "  ,  Cooler AWB preset\n"
           "  .  Warmer AWB preset\n"
           "  o  Toggle AWB lock\n"
           "  x  Toggle AF auto/manual\n"
           "  n  Focus nearer\n"
           "  m  Focus farther\n"
           "  t  Trigger one-shot AF\n"
           "  s  Save current frame to /tmp as PPM image\n"
           "  p  Print current control status\n"
           "  h  Show controls help\n"
           "  q  Quit\n",
           prog);
}

int main(int argc, char **argv)
{
    const char *dev_name    = "/dev/video0";
    int          width      = 1920;
    int          height     = 1080;
    int          pixelformat = V4L2_PIX_FMT_NV12;
    int          frame_count = -1;
    int          crtc_num   = 0;
    int          enable_rkaiq = 0;
    enum v4l2_buf_type buf_type;

    /* Parse simple arguments */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 || strcmp(argv[i], "--device") == 0) {
            if (++i < argc) dev_name = argv[i];
        } else if (strcmp(argv[i], "-w") == 0 || strcmp(argv[i], "--width") == 0) {
            if (++i < argc) width = atoi(argv[i]);
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--height") == 0) {
            if (++i < argc) height = atoi(argv[i]);
        } else if (strcmp(argv[i], "-f") == 0 || strcmp(argv[i], "--format") == 0) {
            if (++i < argc) {
                if (strlen(argv[i]) >= 4)
                    pixelformat = v4l2_fourcc(argv[i][0], argv[i][1], argv[i][2], argv[i][3]);
            }
        } else if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--count") == 0) {
            if (++i < argc) frame_count = atoi(argv[i]);
        } else if (strcmp(argv[i], "--rkaiq") == 0) {
            enable_rkaiq = 1;
        } else if (strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        }
    }

    printf("manual_camera: device=%s %dx%d fmt=%.4s count=%d rkaiq=%s\n",
           dev_name, width, height, (char *)&pixelformat,
           frame_count, enable_rkaiq ? "enabled" : "disabled");
#if MANUAL_CAMERA_MODE == MANUAL_CAMERA_MODE_RKAIQ_ONLY
    printf("manual_camera build mode: RKAIQ-only control\n");
#else
    printf("manual_camera build mode: capture + DRM display + RKAIQ control\n");
#endif

    /* Install signal handlers */
    signal(SIGINT,  signal_handler);
    signal(SIGTERM, signal_handler);

    /* Init rkaiq 3A FIRST if requested.
     * Order: rkaiq init -> open_device -> init_format -> init_mmap -> start_capturing
     * This order matches rkisp_demo.c exactly (-r flag path).
     * IMPORTANT: killall rkaiq_3A_server before running with --rkaiq. */
    if (enable_rkaiq) {
        if (init_rkaiq(dev_name, width, height) < 0) {
            fprintf(stderr, "[3A] rkaiq init failed, continuing without 3A control\n");
            enable_rkaiq = 0;
        }
    } else {
        printf("[3A] rkaiq disabled (use --rkaiq to enable AWB/AE control)\n");
        printf("[3A] NOTE: when using --rkaiq, first run: killall rkaiq_3A_server\n");
    }

#if MANUAL_CAMERA_MODE == MANUAL_CAMERA_MODE_CAPTURE_DISPLAY
    /* Open V4L2 device (after rkaiq init, matching rkisp_demo.c order) */
    if (open_device(dev_name) < 0)
        goto cleanup;

    /* Set format */
    buf_type = init_format(width, height, pixelformat);
    if (buf_type < 0)
        goto cleanup_v4l2_close;

    /* Init DMA buffers */
    if (init_mmap(buf_type) < 0)
        goto cleanup_v4l2_close;

    /* Init DRM display */
    if (initDrmDsp(crtc_num) < 0)
        fprintf(stderr, "DRM init failed, continuing without display\n");

    /* Start streaming - this fires STREAM_START V4L2 event,
     * which the rkaiq engine (started in init_rkaiq) is listening for */
    if (start_capturing(buf_type) < 0)
        goto cleanup_capture;

    /* Capture & display loop */
    mainloop(dev_name, width, height, pixelformat, frame_count, buf_type);

    /* Stop streaming */
    stop_capturing(buf_type);

cleanup_capture:
    uninit_device();
    deInitDrmDsp();
cleanup_v4l2_close:
    close_device();
#else
    if (!enable_rkaiq) {
        fprintf(stderr, "RKAIQ-only mode requires --rkaiq\n");
        goto cleanup;
    }
    control_loop_only();
#endif

cleanup:
    deinit_rkaiq();
    printf("Done.\n");
    return EXIT_SUCCESS;
}
