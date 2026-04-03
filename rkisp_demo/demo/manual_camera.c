/*
 * manual_camera.c
 * Simplified V4L2 camera capture + HDMI preview
 * Based on rkisp_demo.c
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
#include <linux/videodev2.h>

#include "drmDsp.h"
#include "display.h"
#include "rga.h"


#define CLEAR(x) memset(&(x), 0, sizeof(x))

#define BUFFER_COUNT 3

static int g_fd = -1;
static int g_running = 1;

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
        return -1;
    }

    if (!(cap.capabilities & (V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_VIDEO_CAPTURE_MPLANE))) {
        fprintf(stderr, "%s is not a video capture device\n", dev_name);
        close(g_fd);
        return -1;
    }

    if (!(cap.capabilities & V4L2_CAP_STREAMING)) {
        fprintf(stderr, "%s does not support streaming I/O\n", dev_name);
        close(g_fd);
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

static void mainloop(const char *dev_name, int width, int height,
                    int pixelformat, int frame_count,
                    enum v4l2_buf_type buf_type)
{
    struct v4l2_buffer buf;
    struct v4l2_plane  planes[1];
    int disp_width  = (width  > 1920) ? 1920 : width;
    int disp_height = (height > 1080) ? 1080 : height;

    (void)pixelformat;
    (void)dev_name;

    printf("Entering capture loop (Ctrl+C to quit)...\n");

    while (g_running && (frame_count == -1 || frame_count-- > 0)) {
        fd_set fds;
        struct timeval tv;

        FD_ZERO(&fds);
        FD_SET(g_fd, &fds);

        tv.tv_sec  = 2;
        tv.tv_usec = 0;

        int r = select(g_fd + 1, &fds, NULL, NULL, &tv);
        if (r < 0) {
            if (errno == EINTR) continue;
            fprintf(stderr, "select error: %s\n", strerror(errno));
            break;
        }
        if (r == 0) {
            fprintf(stderr, "select timeout\n");
            continue;
        }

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
        int bytesused = (buf_type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
                        ? buf.m.planes[0].bytesused : buf.bytesused;

        /* Display frame via DRM */
        drmDspFrame(width, height, disp_width, disp_height,
                    g_buffers[idx].export_fd,
                    g_buffers[idx].start,
                    DRM_FORMAT_NV12);

        if (xioctl(g_fd, VIDIOC_QBUF, &buf) < 0) {
            fprintf(stderr, "VIDIOC_QBUF failed\n");
            break;
        }

        static unsigned int frame_num = 0;
        if ((frame_num % 30) == 0) {
            printf("Frame %u (bytesused=%d)\n", frame_num, bytesused);
        }
        frame_num++;
    }

    printf("Capture loop ended.\n");
}

static void usage(const char *prog)
{
    printf("Usage: %s [options]\n"
           "Options:\n"
           "  -d, --device   VIDEO_DEVICE   Video device (default: /dev/video0)\n"
           "  -w, --width    WIDTH          Frame width (default: 1920)\n"
           "  -h, --height   HEIGHT         Frame height (default: 1080)\n"
           "  -f, --format   FMT            Pixel format, e.g. NV12 (default: NV12)\n"
           "  -c, --count    COUNT           Number of frames (-1 = infinite, default: -1)\n"
           "  --hdmi                         Display to HDMI (default)\n"
           "  --dsi                          Display to DSI\n"
           "  --help                         Show this help\n",
           prog);
}

int main(int argc, char **argv)
{
    const char *dev_name   = "/dev/video0";
    int          width     = 1920;
    int          height    = 1080;
    int          pixelformat = V4L2_PIX_FMT_NV12;
    int          frame_count = -1;
    int          display_to_hdmi = 1;
    int          crtc_num   = 0;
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
        } else if (strcmp(argv[i], "--hdmi") == 0) {
            display_to_hdmi = 1;
            crtc_num = 0;
        } else if (strcmp(argv[i], "--dsi") == 0) {
            display_to_hdmi = 0;
            crtc_num = 1;
        } else if (strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        }
    }

    printf("manual_camera: device=%s %dx%d fmt=%.4s count=%d display=%s\n",
           dev_name, width, height, (char *)&pixelformat,
           frame_count, display_to_hdmi ? "HDMI" : "DSI");

    /* Install signal handlers */
    signal(SIGINT,  signal_handler);
    signal(SIGTERM, signal_handler);

    /* Open V4L2 device */
    if (open_device(dev_name) < 0)
        return EXIT_FAILURE;

    /* Set format */
    buf_type = init_format(width, height, pixelformat);
    if (buf_type < 0)
        goto cleanup;

    /* Init DMA buffers */
    if (init_mmap(buf_type) < 0)
        goto cleanup;

    /* Init DRM display */
    if (initDrmDsp(crtc_num) < 0) {
        fprintf(stderr, "DRM init failed, continuing without display\n");
    }

    /* Start streaming */
    if (start_capturing(buf_type) < 0)
        goto cleanup;

    /* Capture & display loop */
    mainloop(dev_name, width, height, pixelformat, frame_count, buf_type);

    /* Stop streaming */
    stop_capturing(buf_type);

    /* Cleanup */
    uninit_device();
    deInitDrmDsp();
    close_device();

    printf("Done.\n");
    return EXIT_SUCCESS;

cleanup:
    uninit_device();
    close_device();
    return EXIT_FAILURE;
}
