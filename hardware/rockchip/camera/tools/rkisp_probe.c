/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// rkisp-probe: looks at the camera pipeline the ISP driver (rkisp3) built
// (on the board, as root): the media devices, their entities, links and
// formats -- what media-ctl -p prints, with the format of every pad -- and
// with --stream takes frames from an ISP while no 3A runs, to see that the
// chain sensor -> D-PHY -> CSI-2 host -> VICAP -> ISP -> mainpath delivers
// at all; --set puts image parameters (the ISP's V4L2 controls) in before.
//
//   rkisp-probe [--media NAME] [--stream [WxH]] [--sensor WxH] [--frames N]
//               [--write FILE] [--set NAME=VALUES]... [--params]
//
//   --media NAME    only this media device (by the driver's name, rkisp0,
//                   rkisp1, rkcif); default: all of /dev/media*
//   --stream [WxH]  on an ISP: link its input, ask for the frames at WxH
//                   (default 1920x1080) from rkisp3_mainpath, start it
//   --sensor WxH    the frame size asked from the ISP's sink, which reaches
//                   the sensor (default: leave what the driver set)
//   --set NAME=V,...
//                   an image parameter of the ISP by its control name
//                   (Black Level, White Balance Gains, Color Correction
//                   Matrix, Gamma Out, ...), before the stream starts; one
//                   value fills every element of an array
//   --set-live N NAME=V,...
//                   the same once frame N (counting from 0) has arrived:
//                   the frames after it show what a change while streaming
//                   does
//   --params        print the image parameters before and after the stream
//   --hold SEC      stay in STREAMON for SEC seconds before frames are
//                   taken, taking each frame meanwhile and printing its
//                   time since STREAMON and statistics ("hold:" lines): to
//                   look at the hardware from the shell meanwhile and to
//                   see what a write there does to the frames that follow
//   --hold-write SEC,SEC,...
//                   with --hold: the first frame at or after each time (seconds
//                   since STREAMON) is written to /data/local/tmp/hold-SEC.nv12
//   --dmabuf-chroma BYTES
//                   take the frames into buffers imported from a DMA heap
//                   (NV12M only): luma of its exact size plus 4096 bytes,
//                   chroma of BYTES, however large; the file then holds both
//                   buffers whole.  To see where the hardware really writes
//                   without a page fault stopping it: the write interface
//                   leaves some bytes past the end of a plane.
//   --dmabuf-luma BYTES
//                   with --dmabuf-chroma: the luma buffer of this size, when
//                   more than the format's is needed to see a write that
//                   runs past the luma plane
//   --prefill       fill every byte of the (mmap'ed) buffers with one value
//                   before the stream
//   --dump-buffers  with --prefill: after the stream, where each buffer no
//                   longer holds that value (256-byte blocks, as runs): what
//                   the hardware wrote and where
//   --controls      print every control of the mainpath node (the ISP's
//                   parameters and the sensor's) with range and value
//   --stats         print the mean luma, Cb and Cr of every frame (the
//                   lighting flickers indoors: compare frames of one stream
//                   around a --set-live, not single frames of two)
//   --write-raw     with --write: the buffers as they are (luma plane of its
//                   allocated size, then the chroma buffer whole), not the
//                   NV12 of exactly WxH that --write gives otherwise
//   --frames N      frames to take (default 5); --write FILE keeps the last

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/media.h>
#include <linux/media-bus-format.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>

#ifndef V4L2_CTRL_FLAG_NEXT_COMPOUND
#define V4L2_CTRL_FLAG_NEXT_COMPOUND 0x40000000
#endif
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

struct entity {
    struct media_entity_desc desc;
    struct media_pad_desc* pads;
    struct media_link_desc* links;
    int link_count;
};

struct media_dev {
    char node[16];
    struct media_device_info info;
    struct entity* entities;
    int count;
};

static void usage(void) {
    fprintf(stderr,
            "usage: rkisp-probe [--media NAME] [--stream [WxH]] [--sensor WxH] [--frames N]\n"
            "                   [--write FILE] [--set NAME=VALUES]... [--set-live N NAME=V,...]...\n"
            "                   [--params] [--hold SEC] [--hold-write SEC,SEC] [--dmabuf-chroma BYTES]\n"
            "                   [--write-raw]\n"
            "[--stats] [--controls]\n");
    exit(2);
}

/* ---- the image parameters: controls of the ISP, by their names ------------- */

/* The controls of the RK3588 ISP driver (V4L2_CID_USER_RKISP3_BASE). */
#define RKISP3_CID_BASE (V4L2_CID_USER_BASE + 0x1260)
#define RKISP3_CID_END (RKISP3_CID_BASE + 16)

#define MAX_SETTINGS 16
struct setting {
    int frame;  /* -1: before the stream */
    const char* text;
};
static struct setting g_settings[MAX_SETTINGS];
static int g_setting_count;
static int g_show_params;
static int g_hold_seconds;
static size_t g_luma_size;      /* --dmabuf-luma: how large the imported luma is */
static int g_prefill;           /* --prefill: every byte of the buffers before the stream */
static int g_dump_buffers;      /* --dump-buffers: what each buffer holds after it */
#define PREFILL_BYTE 0xa5
static double g_hold_write[32];
static int g_n_hold_write;
static int g_hold_written[32];
static size_t g_chroma_size;  /* imported buffers: the size of the chroma buffer */
static int g_raw_output;      /* --write-raw */
static int g_stats;           /* --stats */
static int g_show_controls;   /* --controls */
#define LUMA_MARGIN 4096        /* imported buffers: what the luma one gets beyond the format */

/* Every control of the device in id order: *id* comes back as the next one.
 * Returns 0, or -1 past the last. */
static int next_control(int fd, uint32_t* id, struct v4l2_query_ext_ctrl* q) {
    memset(q, 0, sizeof(*q));
    /* Without NEXT_COMPOUND the arrays are skipped. */
    q->id = *id | V4L2_CTRL_FLAG_NEXT_CTRL | V4L2_CTRL_FLAG_NEXT_COMPOUND;
    if (ioctl(fd, VIDIOC_QUERY_EXT_CTRL, q) < 0)
        return -1;
    *id = q->id;
    return 0;
}

static int find_control(int fd, const char* name, struct v4l2_query_ext_ctrl* found) {
    struct v4l2_query_ext_ctrl q;
    uint32_t id = 0;

    while (next_control(fd, &id, &q) == 0) {
        if (!strcasecmp((const char*)q.name, name)) {
            *found = q;
            return 0;
        }
    }
    return -1;
}

/* "16" or "16,16,16,16": as many values as the control has elements, the
 * last one given repeated. */
static int parse_values(const char* text, long* values, unsigned int n) {
    unsigned int i = 0;
    long last = 0;

    while (*text && i < n) {
        char* end;
        long v = strtol(text, &end, 0);
        if (end == text)
            return -EINVAL;
        last = v;
        values[i++] = v;
        text = end;
        if (*text == ',')
            text++;
    }
    if (*text)
        return -E2BIG;
    while (i < n)
        values[i++] = last;
    return 0;
}

static int set_control(int fd, const struct v4l2_query_ext_ctrl* q, const char* values) {
    enum { kMaxElems = 128 };
    long v[kMaxElems];
    int32_t s32v[kMaxElems];
    uint16_t u16v[kMaxElems];
    uint32_t u32v[kMaxElems];
    struct v4l2_ext_control ec;
    struct v4l2_ext_controls cs;
    unsigned int n = q->elems ? q->elems : 1, i;
    int ret;

    if (n > kMaxElems)
        return -E2BIG;
    ret = parse_values(values, v, n);
    if (ret < 0)
        return ret;
    for (i = 0; i < n; i++) {
        s32v[i] = v[i];
        u16v[i] = v[i];
        u32v[i] = v[i];
    }

    memset(&ec, 0, sizeof(ec));
    ec.id = q->id;
    switch (q->type) {
        case V4L2_CTRL_TYPE_INTEGER:
            /* A plain integer of one element travels in .value; the kernel
             * reads p_s32 only for an array. */
            if (n == 1) {
                ec.value = v[0];
                break;
            }
            ec.size = n * sizeof(s32v[0]);
            ec.p_s32 = s32v;
            break;
        case V4L2_CTRL_TYPE_INTEGER64:
            ec.value64 = v[0];
            break;
        case V4L2_CTRL_TYPE_U16:
            ec.size = n * sizeof(u16v[0]);
            ec.p_u16 = u16v;
            break;
        case V4L2_CTRL_TYPE_U32:
            ec.size = n * sizeof(u32v[0]);
            ec.p_u32 = u32v;
            break;
        default:
            ec.value = v[0];
    }
    memset(&cs, 0, sizeof(cs));
    cs.which = V4L2_CTRL_ID2WHICH(q->id);
    cs.count = 1;
    cs.controls = &ec;
    return ioctl(fd, VIDIOC_S_EXT_CTRLS, &cs) < 0 ? -errno : 0;
}

static void print_control(int fd, const struct v4l2_query_ext_ctrl* q) {
    enum { kMaxElems = 128 };
    int32_t s32[kMaxElems];
    uint16_t u16[kMaxElems];
    struct v4l2_ext_control ec;
    struct v4l2_ext_controls cs;
    unsigned int n = q->elems ? q->elems : 1, i;

    memset(&ec, 0, sizeof(ec));
    memset(s32, 0, sizeof(s32));
    memset(u16, 0, sizeof(u16));
    ec.id = q->id;
    if (q->type == V4L2_CTRL_TYPE_INTEGER && n > 1) {
        ec.size = n * sizeof(s32[0]);
        ec.p_s32 = s32;
    } else if (q->type == V4L2_CTRL_TYPE_U16) {
        ec.size = n * sizeof(u16[0]);
        ec.p_u16 = u16;
    }
    memset(&cs, 0, sizeof(cs));
    cs.which = V4L2_CTRL_ID2WHICH(q->id);
    cs.count = 1;
    cs.controls = &ec;
    if (ioctl(fd, VIDIOC_G_EXT_CTRLS, &cs) < 0) {
        printf("  %s: %s\n", q->name, strerror(errno));
        return;
    }
    printf("  %s = ", q->name);
    /* A long array by its ends. */
    for (i = 0; i < n; i++) {
        if (n > 8 && i == 4) {
            printf("... ");
            i = n - 4;
        }
        if (q->type == V4L2_CTRL_TYPE_INTEGER && n > 1)
            printf("%s%d", i ? ", " : "", s32[i]);
        else if (q->type == V4L2_CTRL_TYPE_U16)
            printf("%s%u", i ? ", " : "", u16[i]);
        else
            printf("%s%d", i ? ", " : "", ec.value);
    }
    printf("\n");
}

/* One "NAME=VALUES", by control name. */
static int apply_setting(int fd, const char* text) {
    char* name = strdup(text);
    char* values = strchr(name, '=');
    struct v4l2_query_ext_ctrl q;
    int ret = -EINVAL;

    if (values == NULL) {
        fprintf(stderr, "rkisp-probe: --set %s: no '='\n", text);
    } else {
        *values++ = 0;
        if (find_control(fd, name, &q) < 0) {
            fprintf(stderr, "rkisp-probe: --set %s: no such control\n", name);
            ret = -ENOENT;
        } else {
            ret = set_control(fd, &q, values);
        }
        if (ret < 0)
            fprintf(stderr, "rkisp-probe: --set %s=%s: %s\n", name, values, strerror(-ret));
        else
            printf("set %s = %s\n", name, values);
    }
    free(name);
    return ret;
}

/* The --set and --set-live options of one frame (-1: before the stream). */
static int apply_settings(int fd, int frame) {
    for (int i = 0; i < g_setting_count; i++) {
        int ret;

        if (g_settings[i].frame != frame)
            continue;
        if (frame >= 0)
            printf("frame %d: ", frame);
        ret = apply_setting(fd, g_settings[i].text);
        if (ret < 0)
            return ret;
    }
    return 0;
}

/* The ISP's parameters as the node holds them. */
static void print_params(int fd) {
    struct v4l2_query_ext_ctrl q;
    uint32_t id = 0;

    while (next_control(fd, &id, &q) == 0) {
        if (q.id >= RKISP3_CID_BASE && q.id < RKISP3_CID_END && !(q.flags & V4L2_CTRL_FLAG_DISABLED))
            print_control(fd, &q);
    }
}

static void print_controls(int fd) {
    struct v4l2_query_ext_ctrl q;
    uint32_t id = 0;
    int n = 0;

    while (next_control(fd, &id, &q) == 0) {
        if (q.flags & V4L2_CTRL_FLAG_DISABLED)
            continue;
        printf("control 0x%08x %s: type %u, %u elems, %lld..%lld step %llu default %lld = ",
               q.id, q.name, q.type, q.elems, (long long)q.minimum, (long long)q.maximum,
               (unsigned long long)q.step, (long long)(q.default_value));
        print_control(fd, &q);
        n++;
    }
    printf("%d controls\n", n);
}

static const char* bus_code_name(uint32_t code) {
    static char unknown[16];
    switch (code) {
        case MEDIA_BUS_FMT_SBGGR10_1X10: return "SBGGR10_1X10";
        case MEDIA_BUS_FMT_SGBRG10_1X10: return "SGBRG10_1X10";
        case MEDIA_BUS_FMT_SGRBG10_1X10: return "SGRBG10_1X10";
        case MEDIA_BUS_FMT_SRGGB10_1X10: return "SRGGB10_1X10";
        case MEDIA_BUS_FMT_SBGGR12_1X12: return "SBGGR12_1X12";
        case MEDIA_BUS_FMT_SGBRG12_1X12: return "SGBRG12_1X12";
        case MEDIA_BUS_FMT_SBGGR8_1X8: return "SBGGR8_1X8";
        default:
            snprintf(unknown, sizeof(unknown), "0x%04x", code);
            return unknown;
    }
}

static uint32_t fourcc(const char* code) {
    return (uint8_t)code[0] | (uint8_t)code[1] << 8 | (uint8_t)code[2] << 16 |
           (uint8_t)code[3] << 24;
}

static void fourcc_name(uint32_t pixelformat, char* out, size_t size) {
    snprintf(out, size, "%c%c%c%c", pixelformat & 0xff, (pixelformat >> 8) & 0xff,
             (pixelformat >> 16) & 0xff, (pixelformat >> 24) & 0xff);
}

static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

// ---- the media graph --------------------------------------------------------

static int load_media(struct media_dev* dev) {
    char path[32];
    snprintf(path, sizeof(path), "/dev/%s", dev->node);
    int fd = open(path, O_RDWR);
    if (fd < 0)
        return -1;
    memset(&dev->info, 0, sizeof(dev->info));
    if (ioctl(fd, MEDIA_IOC_DEVICE_INFO, &dev->info) < 0) {
        close(fd);
        return -1;
    }
    uint32_t id = 0;
    int n = 0;
    for (;;) {
        struct media_entity_desc desc;
        memset(&desc, 0, sizeof(desc));
        desc.id = id | MEDIA_ENT_ID_FLAG_NEXT;
        if (ioctl(fd, MEDIA_IOC_ENUM_ENTITIES, &desc) < 0)
            break;
        dev->entities = realloc(dev->entities, (n + 1) * sizeof(*dev->entities));
        struct entity* e = &dev->entities[n];
        memset(e, 0, sizeof(*e));
        e->desc = desc;
        e->pads = calloc(desc.pads ? desc.pads : 1, sizeof(*e->pads));
        e->links = calloc(desc.links ? desc.links : 1, sizeof(*e->links));
        struct media_links_enum links;
        memset(&links, 0, sizeof(links));
        links.entity = desc.id;
        links.pads = e->pads;
        links.links = e->links;
        if (ioctl(fd, MEDIA_IOC_ENUM_LINKS, &links) < 0)
            fprintf(stderr, "rkisp-probe: %s: %s: ENUM_LINKS: %s\n", dev->node, desc.name,
                    strerror(errno));
        else
            e->link_count = desc.links;
        n++;
        id = desc.id;
    }
    dev->count = n;
    close(fd);
    return 0;
}

static int media_fd(const struct media_dev* dev) {
    char path[32];
    snprintf(path, sizeof(path), "/dev/%s", dev->node);
    return open(path, O_RDWR);
}

static const struct entity* find_entity(const struct media_dev* dev, const char* name) {
    for (int i = 0; i < dev->count; i++) {
        if (!strcmp(dev->entities[i].desc.name, name))
            return &dev->entities[i];
    }
    return NULL;
}

static const struct entity* entity_by_id(const struct media_dev* dev, uint32_t id) {
    for (int i = 0; i < dev->count; i++) {
        if (dev->entities[i].desc.id == id)
            return &dev->entities[i];
    }
    return NULL;
}

// The device node of an entity: /dev/v4l-subdevN for a subdev, /dev/videoN
// for a video node (the minor numbers are in the entity's desc).
// The device node of an entity: the nodes carry a number of their type
// (video0, video1, v4l-subdev0, ...), which is not the minor number, so
// look for the node with the entity's device number.
static int open_entity_node(const struct media_dev* dev, const char* name, const char* prefix,
                            unsigned int type, int flags) {
    const struct entity* e = find_entity(dev, name);
    dev_t number;
    char path[32];
    struct stat st;
    int i;

    if (e == NULL || e->desc.type != type || (e->desc.flags & MEDIA_ENT_FL_DEFAULT))
        return -1;
    number = makedev(e->desc.dev.major, e->desc.dev.minor);
    for (i = 0; i < 64; i++) {
        snprintf(path, sizeof(path), "/dev/%s%d", prefix, i);
        if (stat(path, &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == number)
            return open(path, flags);
    }
    return -1;
}

static int open_subdev(const struct media_dev* dev, const char* name) {
    return open_entity_node(dev, name, "v4l-subdev", MEDIA_ENT_T_V4L2_SUBDEV, O_RDWR);
}

static int open_video(const struct media_dev* dev, const char* name) {
    return open_entity_node(dev, name, "video", MEDIA_ENT_T_V4L2_VIDEO, O_RDWR | O_NONBLOCK);
}

static void print_pad_formats(const struct media_dev* dev, const struct entity* e) {
    int fd;
    if (e->desc.type == MEDIA_ENT_T_V4L2_SUBDEV) {
        fd = open_subdev(dev, e->desc.name);
        if (fd < 0)
            return;
        for (int pad = 0; pad < (int)e->desc.pads; pad++) {
            struct v4l2_subdev_format fmt;
            memset(&fmt, 0, sizeof(fmt));
            fmt.pad = pad;
            fmt.which = V4L2_SUBDEV_FORMAT_ACTIVE;
            if (ioctl(fd, VIDIOC_SUBDEV_G_FMT, &fmt) == 0)
                printf("        format: %ux%u %s\n", fmt.format.width, fmt.format.height,
                       bus_code_name(fmt.format.code));
        }
    } else {
        fd = open_video(dev, e->desc.name);
        if (fd < 0)
            return;
        struct v4l2_format fmt;
        memset(&fmt, 0, sizeof(fmt));
        fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        if (ioctl(fd, VIDIOC_G_FMT, &fmt) == 0) {
            char name[8];
            fourcc_name(fmt.fmt.pix_mp.pixelformat, name, sizeof(name));
            printf("        format: %ux%u %s, %u planes\n", fmt.fmt.pix_mp.width,
                   fmt.fmt.pix_mp.height, name, fmt.fmt.pix_mp.num_planes);
        }
    }
    close(fd);
}

static void print_topology(const struct media_dev* dev) {
    printf("== %s: %s (driver %s, %d entities)\n", dev->node, dev->info.model, dev->info.driver,
           dev->count);
    for (int i = 0; i < dev->count; i++) {
        const struct entity* e = &dev->entities[i];
        const char* kind = e->desc.type == MEDIA_ENT_T_V4L2_SUBDEV      ? "subdev"
                           : e->desc.type == MEDIA_ENT_T_V4L2_VIDEO    ? "video"
                           : e->desc.type == MEDIA_ENT_F_CAM_SENSOR     ? "sensor"
                           : e->desc.type == MEDIA_ENT_F_VID_IF_BRIDGE ? "bridge"
                                                                        : "entity";
        printf("- %s (%u): type %s, %u pad%s, %u link%s\n", e->desc.name,
               e->desc.id & ~MEDIA_ENT_ID_FLAG_NEXT,
               kind, e->desc.pads, e->desc.pads == 1 ? "" : "s", e->desc.links,
               e->desc.links == 1 ? "" : "s");
        print_pad_formats(dev, e);
        for (int l = 0; l < e->link_count; l++) {
            const struct media_link_desc* link = &e->links[l];
            const struct entity* source = entity_by_id(dev, link->source.entity);
            const struct entity* sink = entity_by_id(dev, link->sink.entity);
            printf("    %s:%u -> %s:%u%s%s\n", source ? source->desc.name : "?",
                   link->source.index, sink ? sink->desc.name : "?", link->sink.index,
                   (link->flags & MEDIA_LNK_FL_ENABLED) ? " [ENABLED]" : "",
                   (link->flags & MEDIA_LNK_FL_IMMUTABLE) ? " [IMMUTABLE]" : "");
        }
    }
}

// Enables (or disables) the link from one entity's pad to another's.
static int setup_link(const struct media_dev* dev, const char* source, unsigned int source_pad,
                      const char* sink, unsigned int sink_pad, int enable) {
    const struct entity* s = find_entity(dev, source);
    const struct entity* t = find_entity(dev, sink);
    if (s == NULL || t == NULL)
        return -ENOENT;
    int fd = media_fd(dev);
    if (fd < 0)
        return -errno;
    struct media_link_desc link;
    memset(&link, 0, sizeof(link));
    link.source.entity = s->desc.id;
    link.source.index = source_pad;
    link.sink.entity = t->desc.id;
    link.sink.index = sink_pad;
    link.flags = enable ? MEDIA_LNK_FL_ENABLED : 0;
    int ret = ioctl(fd, MEDIA_IOC_SETUP_LINK, &link);
    int err = ret < 0 ? errno : 0;
    close(fd);
    if (ret < 0) {
        fprintf(stderr, "rkisp-probe: link %s:%u -> %s:%u: %s\n", source, source_pad, sink,
                sink_pad, strerror(err));
        return -err;
    }
    return 0;
}

static int set_sink_format(const struct media_dev* dev, const char* name, unsigned int pad,
                           uint32_t code, uint32_t* width, uint32_t* height) {
    int fd = open_subdev(dev, name);
    if (fd < 0)
        return -ENOENT;
    struct v4l2_subdev_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.pad = pad;
    fmt.which = V4L2_SUBDEV_FORMAT_ACTIVE;
    fmt.format.code = code;
    fmt.format.width = *width;
    fmt.format.height = *height;
    int ret = ioctl(fd, VIDIOC_SUBDEV_S_FMT, &fmt);
    int err = ret < 0 ? errno : 0;
    close(fd);
    if (ret == 0) {
        *width = fmt.format.width;
        *height = fmt.format.height;
    }
    return ret < 0 ? -err : 0;
}

// ---- frames from rkisp3_mainpath ---------------------------------------------

struct buffer {
    void* start[VIDEO_MAX_PLANES];
    size_t length[VIDEO_MAX_PLANES];
    int dmafd[VIDEO_MAX_PLANES];  /* imported (DMABUF): the buffer's fd, -1 otherwise */
};

// A DMA heap buffer: what the frames are taken into when their size should
// not be the format's (the kernel's <linux/dma-heap.h> is not in the NDK).
struct dma_heap_allocation_data {
    uint64_t len;
    uint32_t fd;
    uint32_t fd_flags;
};
#define DMA_HEAP_IOCTL_ALLOC _IOWR('H', 0x0, struct dma_heap_allocation_data)

static int alloc_heap_buffer(size_t size) {
    static const char* const heaps[] = {
        "/dev/dma_heap/system-uncached", "/dev/dma_heap/system",
        "/dev/dma_heap/system-dma32", "/dev/dma_heap/system-heap",
    };
    for (size_t i = 0; i < sizeof(heaps) / sizeof(heaps[0]); i++) {
        struct dma_heap_allocation_data alloc;
        int heap = open(heaps[i], O_RDWR | O_CLOEXEC);

        if (heap < 0)
            continue;
        memset(&alloc, 0, sizeof(alloc));
        alloc.len = size;
        if (ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &alloc) == 0) {
            close(heap);
            printf("dma heap %s: %zu bytes\n", heaps[i], size);
            return alloc.fd;
        }
        close(heap);
    }
    return -ENOENT;
}

// A plane's memory: mapped by the queue, or an imported buffer mapped here
// for the call (*mapped* says so to the caller).
static const void* plane_data(const struct buffer* buf, int p, int* mapped) {
    if (buf->start[p]) {
        *mapped = 0;
        return buf->start[p];
    }
    if (buf->dmafd[p] < 0)
        return NULL;
    void* data = mmap(NULL, buf->length[p], PROT_READ, MAP_SHARED, buf->dmafd[p], 0);
    if (data == MAP_FAILED)
        return NULL;
    *mapped = 1;
    return data;
}

static void plane_unmap(const void* data, const struct buffer* buf, int p, int mapped) {
    if (mapped && data)
        munmap((void*)data, buf->length[p]);
}

/* The NV12 of exactly the format's size: W x H luma, then W x H/2 chroma,
 * row by row from the planes (which may be larger and padded). */
static int write_nv12(const char* path, const struct v4l2_format* fmt, const struct buffer* buf) {
    const struct v4l2_pix_format_mplane* pixm = &fmt->fmt.pix_mp;
    size_t stride = pixm->plane_fmt[0].bytesperline;
    int mapped[2] = { 0, 0 };
    const void* data[2];
    FILE* out;
    int ret = 0;

    data[0] = plane_data(buf, 0, &mapped[0]);
    data[1] = plane_data(buf, 1, &mapped[1]);
    if (data[0] == NULL || data[1] == NULL) {
        ret = -errno;
        goto out;
    }
    out = fopen(path, "wb");
    if (out == NULL) {
        ret = -errno;
        goto out;
    }
    for (uint32_t row = 0; row < pixm->height; row++) {
        if (fwrite((const uint8_t*)data[0] + row * stride, 1, pixm->width, out) != pixm->width) {
            ret = -EIO;
            break;
        }
    }
    for (uint32_t row = 0; ret == 0 && row < pixm->height / 2; row++) {
        if (fwrite((const uint8_t*)data[1] + row * stride, 1, pixm->width, out) != pixm->width) {
            ret = -EIO;
            break;
        }
    }
    fclose(out);
out:
    plane_unmap(data[0], buf, 0, mapped[0]);
    plane_unmap(data[1], buf, 1, mapped[1]);
    return ret;
}

/* The buffers as they are. */
static int write_raw(const char* path, int planes, const struct buffer* buf,
                     const struct v4l2_buffer* vb) {
    FILE* out = fopen(path, "wb");
    if (out == NULL)
        return -errno;
    for (int p = 0; p < planes; p++) {
        /* An imported buffer goes out whole, whatever the plane's used
         * size: what lies beyond it is the point. */
        size_t used = vb->m.planes[p].bytesused;
        int mapped = 0;
        const void* data;

        if (buf->dmafd[p] >= 0)
            used = buf->length[p];
        data = plane_data(buf, p, &mapped);
        if (data == NULL || used == 0)
            continue;
        if (fwrite(data, 1, used, out) != used) {
            plane_unmap(data, buf, p, mapped);
            fclose(out);
            return -EIO;
        }
        plane_unmap(data, buf, p, mapped);
    }
    fclose(out);
    return 0;
}

static int write_frame(const char* path, int planes, const struct buffer* buf,
                       const struct v4l2_buffer* vb, const struct v4l2_format* fmt) {
    if (!g_raw_output && fmt->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE && planes == 2)
        return write_nv12(path, fmt, buf);
    return write_raw(path, planes, buf, vb);
}

/* The means of a frame's luma and of its two chroma components. */
static int frame_stats(const struct v4l2_format* fmt, const struct buffer* buf,
                       double* y, double* cb, double* cr) {
    const struct v4l2_pix_format_mplane* pixm = &fmt->fmt.pix_mp;
    size_t stride = pixm->plane_fmt[0].bytesperline;
    int mapped[2] = { 0, 0 };
    const uint8_t* data[2];
    unsigned long long sy = 0, scb = 0, scr = 0;

    data[0] = plane_data(buf, 0, &mapped[0]);
    data[1] = plane_data(buf, 1, &mapped[1]);
    if (data[0] == NULL || data[1] == NULL) {
        plane_unmap(data[0], buf, 0, mapped[0]);
        plane_unmap(data[1], buf, 1, mapped[1]);
        return -errno;
    }
    for (uint32_t row = 0; row < pixm->height; row++) {
        const uint8_t* line = data[0] + row * stride;
        for (uint32_t x = 0; x < pixm->width; x++)
            sy += line[x];
    }
    for (uint32_t row = 0; row < pixm->height / 2; row++) {
        const uint8_t* line = data[1] + row * stride;
        for (uint32_t x = 0; x < pixm->width; x += 2) {
            scb += line[x];
            scr += line[x + 1];
        }
    }
    *y = (double)sy / (pixm->width * pixm->height);
    *cb = (double)scb / (pixm->width * pixm->height / 4);
    *cr = (double)scr / (pixm->width * pixm->height / 4);
    plane_unmap(data[0], buf, 0, mapped[0]);
    plane_unmap(data[1], buf, 1, mapped[1]);
    return 0;
}

/* The luma levels of a frame: the 1, 50 and 99 percentiles. */
static int frame_y_levels(const struct v4l2_format* fmt, const struct buffer* buf,
                          int* p1, int* p50, int* p99) {
    const struct v4l2_pix_format_mplane* pixm = &fmt->fmt.pix_mp;
    size_t stride = pixm->plane_fmt[0].bytesperline;
    unsigned int hist[256] = {};
    int mapped = 0, out[3] = { 255, 255, 255 }, k = 0;
    unsigned long total = pixm->width * pixm->height, acc = 0;
    const int levels[3] = { 1, 50, 99 };
    const uint8_t* data = plane_data(buf, 0, &mapped);

    if (data != NULL) {
        for (uint32_t row = 0; row < pixm->height; row++) {
            const uint8_t* line = data + row * stride;
            for (uint32_t x = 0; x < pixm->width; x++)
                hist[line[x]]++;
        }
    }
    plane_unmap(data, buf, 0, mapped);
    if (data == NULL)
        return -errno;
    for (int v = 0; v < 256 && k < 3; v++) {
        acc += hist[v];
        while (k < 3 && acc * 100 >= total * levels[k])
            out[k++] = v;
    }
    *p1 = out[0];
    *p50 = out[1];
    *p99 = out[2];
    return 0;
}

/* Where a buffer no longer holds the prefill byte: the 256-byte blocks
 * that are not all PREFILL_BYTE, as runs.  What the hardware wrote, and
 * nothing else. */
static void dump_buffer(int index, int plane, const struct buffer* buf)
{
    const uint8_t* data = buf->start[plane];
    size_t len = buf->length[plane], i;
    size_t run_start = 0;
    int in_run = 0, runs = 0, blocks = 0, more = 0;

    printf("buffer %d plane %d, %zu bytes:", index, plane, len);
    for (i = 0; i + 255 < len; i += 256) {
        int pristine = 1;
        size_t k;

        for (k = 0; k < 256; k++) {
            if (data[i + k] != PREFILL_BYTE) {
                pristine = 0;
                break;
            }
        }
        if (!pristine && !in_run) {
            if (runs == 8)
                more = 1;
            run_start = i;
            in_run = 1;
            runs++;
        } else if (pristine && in_run) {
            if (runs <= 8)
                printf(" 0x%zx-0x%zx", run_start, i);
            in_run = 0;
        }
        blocks += !pristine;
    }
    if (in_run && runs <= 8)
        printf(" 0x%zx-0x%zx", run_start, (i > len ? len : i));
    printf("%s (%d written blocks)\n", more ? " ..." : "", blocks);
}

static int stream_test(const struct media_dev* dev, uint32_t width, uint32_t height,
                       uint32_t sensor_width, uint32_t sensor_height, int frames,
                       const char* write_path) {
    static const char* const kMainpath = "rkisp3_mainpath";
    const struct entity* isp = find_entity(dev, "rkisp3-isp-subdev");
    if (isp == NULL || find_entity(dev, kMainpath) == NULL) {
        fprintf(stderr, "rkisp-probe: %s is not an ISP media device\n", dev->info.model);
        return -EINVAL;
    }

    // What feeds the ISP subdev (its sink pad 0): the CSI-2 host.  The
    // kernel lists a link under its source entity only, so look through
    // them all for the one that ends at the ISP.
    uint32_t feeder = 0;
    unsigned int feeder_pad = 0;
    int linked = 0;
    for (int e = 0; e < dev->count; e++) {
        const struct entity* ent = &dev->entities[e];
        for (int l = 0; l < ent->link_count; l++) {
            const struct media_link_desc* link = &ent->links[l];
            if (link->sink.entity == isp->desc.id && link->sink.index == 0) {
                feeder = link->source.entity;
                feeder_pad = link->source.index;
                linked = (link->flags & MEDIA_LNK_FL_ENABLED) != 0;
            }
        }
    }
    if (feeder == 0) {
        fprintf(stderr, "rkisp-probe: nothing is linked to the ISP subdev's sink\n");
        return -ENOTCONN;
    }
    const struct entity* feeder_entity = entity_by_id(dev, feeder);
    printf("ISP input: %s:%u%s\n", feeder_entity ? feeder_entity->desc.name : "?", feeder_pad,
           linked ? " (already enabled)" : "");
    if (!linked &&
        setup_link(dev, feeder_entity->desc.name, feeder_pad, isp->desc.name, 0, 1) < 0)
        return -errno;

    // The ISP's output to the mainpath: its source pad linked to the
    // mainpath's sink pad.
    const struct entity* mainpath = find_entity(dev, kMainpath);
    for (int l = 0; l < mainpath->link_count; l++) {
        const struct media_link_desc* link = &mainpath->links[l];
        if (link->sink.entity == mainpath->desc.id && link->source.entity == isp->desc.id &&
            !(link->flags & MEDIA_LNK_FL_ENABLED)) {
            if (setup_link(dev, isp->desc.name, link->source.index, kMainpath, link->sink.index,
                           1) < 0)
                return -errno;
        }
    }

    uint32_t sw = sensor_width, sh = sensor_height;
    if (sw && sh) {
        int ret = set_sink_format(dev, isp->desc.name, 0, MEDIA_BUS_FMT_SBGGR10_1X10, &sw, &sh);
        if (ret < 0) {
            fprintf(stderr, "rkisp-probe: ISP sink format: %s\n", strerror(-ret));
            return ret;
        }
        printf("ISP sink asked %ux%u, got %ux%u\n", sensor_width, sensor_height, sw, sh);
    } else {
        struct v4l2_subdev_format fmt;
        int fd = open_subdev(dev, isp->desc.name);
        memset(&fmt, 0, sizeof(fmt));
        fmt.which = V4L2_SUBDEV_FORMAT_ACTIVE;
        ioctl(fd, VIDIOC_SUBDEV_G_FMT, &fmt);
        close(fd);
        printf("ISP sink: %ux%u %s\n", fmt.format.width, fmt.format.height,
               bus_code_name(fmt.format.code));
    }

    int fd = open_video(dev, kMainpath);
    if (fd < 0) {
        fprintf(stderr, "rkisp-probe: cannot open %s\n", kMainpath);
        return -errno;
    }
    struct v4l2_format fmt;
    int mplane = 1;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    fmt.fmt.pix_mp.width = width;
    fmt.fmt.pix_mp.height = height;
    fmt.fmt.pix_mp.pixelformat = fourcc("NM12");
    fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    if (ioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
        mplane = 0;
        memset(&fmt, 0, sizeof(fmt));
        fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        fmt.fmt.pix.width = width;
        fmt.fmt.pix.height = height;
        fmt.fmt.pix.pixelformat = fourcc("NV12");
        fmt.fmt.pix.field = V4L2_FIELD_NONE;
        if (ioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
            fprintf(stderr, "rkisp-probe: mainpath format: %s\n", strerror(errno));
            close(fd);
            return -errno;
        }
    }
    int sret = apply_settings(fd, -1);
    if (sret < 0) {
        close(fd);
        return sret;
    }
    if (g_show_params) {
        printf("parameters before the stream:\n");
        print_params(fd);
    }

    char name[8];
    int planes;
    if (mplane) {
        fourcc_name(fmt.fmt.pix_mp.pixelformat, name, sizeof(name));
        planes = fmt.fmt.pix_mp.num_planes;
        printf("mainpath: %ux%u %s, %d planes", fmt.fmt.pix_mp.width, fmt.fmt.pix_mp.height,
               name, planes);
        for (int p = 0; p < planes; p++)
            printf(", plane %d %u bytes", p, fmt.fmt.pix_mp.plane_fmt[p].sizeimage);
        printf("\n");
    } else {
        fourcc_name(fmt.fmt.pix.pixelformat, name, sizeof(name));
        planes = 1;
        printf("mainpath: %ux%u %s, %u bytes a frame\n", fmt.fmt.pix.width, fmt.fmt.pix.height,
               name, fmt.fmt.pix.sizeimage);
    }

    enum { kBuffers = 4 };
    /* Imported buffers: the format must be the two-plane one. */
    int dmabuf = g_chroma_size > 0;
    int count = kBuffers;

    if (dmabuf && (!mplane || planes != 2)) {
        fprintf(stderr, "rkisp-probe: --dmabuf-chroma needs the two-plane NV12M format\n");
        close(fd);
        return -EINVAL;
    }
    /* REQBUFS names the buffers; with imported ones it reserves slots
     * only, the memory comes with QBUF. */
    struct v4l2_requestbuffers req;

    memset(&req, 0, sizeof(req));
    req.count = kBuffers;
    req.type = fmt.type;
    req.memory = dmabuf ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP;
    if (ioctl(fd, VIDIOC_REQBUFS, &req) < 0) {
        fprintf(stderr, "rkisp-probe: REQBUFS: %s\n", strerror(errno));
        close(fd);
        return -errno;
    }
    if (req.count < 1) {
        fprintf(stderr, "rkisp-probe: no buffer granted\n");
        close(fd);
        return -ENOMEM;
    }
    count = req.count;
    struct buffer bufs[kBuffers];
    memset(bufs, 0, sizeof(bufs));
    for (int i = 0; i < count; i++) {
        struct v4l2_buffer vb;
        struct v4l2_plane planes_[VIDEO_MAX_PLANES];

        memset(&vb, 0, sizeof(vb));
        memset(planes_, 0, sizeof(planes_));
        for (int p = 0; p < VIDEO_MAX_PLANES; p++)
            bufs[i].dmafd[p] = -1;
        vb.index = i;
        vb.type = fmt.type;
        vb.memory = dmabuf ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP;
        vb.m.planes = planes_;
        vb.length = mplane ? planes : 0;
        if (dmabuf) {
            for (int p = 0; p < planes; p++) {
                /* Never below what the format asks of a buffer: the driver
                 * wants room past the chroma plane. */
                size_t size = p ? (g_chroma_size > fmt.fmt.pix_mp.plane_fmt[1].sizeimage
                                       ? g_chroma_size : fmt.fmt.pix_mp.plane_fmt[1].sizeimage)
                                : (g_luma_size > fmt.fmt.pix_mp.plane_fmt[0].sizeimage
                                       ? g_luma_size
                                       : fmt.fmt.pix_mp.plane_fmt[0].sizeimage + LUMA_MARGIN);

                bufs[i].dmafd[p] = alloc_heap_buffer(size);
                if (bufs[i].dmafd[p] < 0) {
                    fprintf(stderr, "rkisp-probe: no DMA heap gave %zu bytes\n", size);
                    close(fd);
                    return -ENOMEM;
                }
                bufs[i].length[p] = size;
                planes_[p].m.fd = bufs[i].dmafd[p];
            }
        } else {
            if (ioctl(fd, VIDIOC_QUERYBUF, &vb) < 0) {
                fprintf(stderr, "rkisp-probe: QUERYBUF %d: %s\n", i, strerror(errno));
                close(fd);
                return -errno;
            }
            for (int p = 0; p < planes; p++) {
                bufs[i].length[p] = mplane ? planes_[p].length : vb.length;
                bufs[i].start[p] = mmap(NULL, bufs[i].length[p], PROT_READ | PROT_WRITE, MAP_SHARED,
                                        fd, mplane ? planes_[p].m.mem_offset : vb.m.offset);
                if (bufs[i].start[p] == MAP_FAILED) {
                    fprintf(stderr, "rkisp-probe: mmap: %s\n", strerror(errno));
                    close(fd);
                    return -errno;
                }
            }
        }
        if (ioctl(fd, VIDIOC_QBUF, &vb) < 0) {
            fprintf(stderr, "rkisp-probe: QBUF %d: %s\n", i, strerror(errno));
            close(fd);
            return -errno;
        }
    }

    /* Every byte of the driver's buffers one value, so that whatever
     * differs afterwards was written by the hardware. */
    if (g_prefill && !dmabuf) {
        for (int i = 0; i < count; i++)
            for (int p = 0; p < planes; p++)
                if (bufs[i].start[p])
                    memset(bufs[i].start[p], PREFILL_BYTE, bufs[i].length[p]);
    }

    enum v4l2_buf_type type = fmt.type;
    double start = now_s();
    if (ioctl(fd, VIDIOC_STREAMON, &type) < 0) {
        fprintf(stderr, "rkisp-probe: STREAMON: %s\n", strerror(errno));
        close(fd);
        return -errno;
    }
    /* The hold: the stream runs meanwhile, and the shell can look at the
     * hardware.  The frames are taken and given back as they come, each
     * with its statistics, so a register write from the shell shows in the
     * frames that follow it (the line carries the time since STREAMON). */
    if (g_hold_seconds > 0) {
        printf("streaming, holding %d s (STREAMON at %.3f s monotonic)\n",
               g_hold_seconds, start);
        fflush(stdout);
        double until = now_s() + g_hold_seconds;
        while (now_s() < until) {
            struct v4l2_buffer vb;
            struct v4l2_plane planes_[VIDEO_MAX_PLANES];
            struct pollfd pfd = {fd, POLLIN, 0};
            if (poll(&pfd, 1, 1000) <= 0)
                continue;
            memset(&vb, 0, sizeof(vb));
            memset(planes_, 0, sizeof(planes_));
            vb.type = fmt.type;
            vb.memory = dmabuf ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP;
            vb.m.planes = planes_;
            vb.length = mplane ? planes : 0;
            if (ioctl(fd, VIDIOC_DQBUF, &vb) < 0)
                continue;
            double y, cb, cr;
            int have = frame_stats(&fmt, &bufs[vb.index], &y, &cb, &cr) == 0;
            printf("hold: sequence %u, %.1f ms", vb.sequence, (now_s() - start) * 1e3);
            if (have)
                printf(", Y %.1f Cb %.1f Cr %.1f", y, cb, cr);
            int p1, p50, p99;
            if (frame_y_levels(&fmt, &bufs[vb.index], &p1, &p50, &p99) == 0)
                printf(", p1 %d p50 %d p99 %d", p1, p50, p99);
            for (int i = 0; i < g_n_hold_write; i++) {
                if (!g_hold_written[i] && now_s() - start >= g_hold_write[i]) {
                    char path[96];
                    snprintf(path, sizeof(path), "/data/local/tmp/hold-%d.nv12",
                             (int)g_hold_write[i]);
                    int ret = write_frame(path, planes, &bufs[vb.index], &vb, &fmt);
                    printf(" (%s%s)", path, ret < 0 ? strerror(-ret) : "");
                    g_hold_written[i] = 1;
                }
            }
            printf("\n");
            fflush(stdout);
            if (dmabuf) {
                for (int p = 0; p < planes; p++)
                    planes_[p].m.fd = bufs[vb.index].dmafd[p];
            }
            if (ioctl(fd, VIDIOC_QBUF, &vb) < 0)
                break;
        }
    }

    int failures = 0;
    double first = 0, last = 0;
    for (int n = 0; n < frames; n++) {
        struct pollfd pfd = {fd, POLLIN, 0};
        int ret = poll(&pfd, 1, 3000);
        if (ret <= 0) {
            fprintf(stderr, "rkisp-probe: frame %d: no buffer within 3 s (%s)\n", n,
                    ret < 0 ? strerror(errno) : "timeout");
            failures++;
            break;
        }
        struct v4l2_buffer vb;
        struct v4l2_plane planes_[VIDEO_MAX_PLANES];
        memset(&vb, 0, sizeof(vb));
        memset(planes_, 0, sizeof(planes_));
        vb.type = fmt.type;
        vb.memory = dmabuf ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP;
        vb.m.planes = planes_;
        vb.length = mplane ? planes : 0;
        if (ioctl(fd, VIDIOC_DQBUF, &vb) < 0) {
            fprintf(stderr, "rkisp-probe: DQBUF: %s\n", strerror(errno));
            failures++;
            break;
        }
        double t = now_s();
        if (n == 0)
            first = t;
        last = t;
        printf("frame %d: sequence %u, buffer %u, %u bytes, %.1f ms%s\n", n, vb.sequence, vb.index,
               mplane ? planes_[0].bytesused : vb.bytesused, (t - start) * 1e3,
               (vb.flags & V4L2_BUF_FLAG_ERROR) ? " [ERROR]" : "");
        if (apply_settings(fd, n) < 0) {
            failures++;
            break;
        }
        if (g_stats) {
            double y, cb, cr;
            if (frame_stats(&fmt, &bufs[vb.index], &y, &cb, &cr) == 0)
                printf("stats %u: Y %.1f Cb %.1f Cr %.1f\n", vb.sequence, y, cb, cr);
        }
        if (write_path != NULL && n == frames - 1) {
            int wret = write_frame(write_path, planes, &bufs[vb.index], &vb, &fmt);
            if (wret < 0)
                fprintf(stderr, "rkisp-probe: %s: %s\n", write_path, strerror(-wret));
            else
                printf("last frame written to %s\n", write_path);
        }
        if (dmabuf) {
            for (int p = 0; p < planes; p++)
                planes_[p].m.fd = bufs[vb.index].dmafd[p];
        }
        if (ioctl(fd, VIDIOC_QBUF, &vb) < 0 && errno != ENODEV) {
            fprintf(stderr, "rkisp-probe: QBUF: %s\n", strerror(errno));
            break;
        }
    }
    if (ioctl(fd, VIDIOC_STREAMOFF, &type) < 0)
        fprintf(stderr, "rkisp-probe: STREAMOFF: %s\n", strerror(errno));
    if (g_dump_buffers && g_prefill) {
        printf("buffers after the stream (0x%02x was everywhere):\n", PREFILL_BYTE);
        for (int i = 0; i < count; i++)
            for (int p = 0; p < planes; p++)
                if (bufs[i].start[p])
                    dump_buffer(i, p, &bufs[i]);
    }
    for (int i = 0; i < count; i++) {
        for (int p = 0; p < planes; p++) {
            if (bufs[i].start[p])
                munmap(bufs[i].start[p], bufs[i].length[p]);
            if (bufs[i].dmafd[p] >= 0)
                close(bufs[i].dmafd[p]);
        }
    }
    if (g_show_params) {
        printf("parameters after the stream:\n");
        print_params(fd);
    }
    /* The sensor's controls are passed on when a stream first starts. */
    if (g_show_controls) {
        printf("controls after the stream:\n");
        print_controls(fd);
    }
    close(fd);
    if (frames > 1 && last > first)
        printf("%.1f frames a second over %d intervals\n", (frames - 1) / (last - first),
               frames - 1);
    return failures ? -EIO : 0;
}

int main(int argc, char** argv) {
    const char* wanted = NULL;
    const char* write_path = NULL;
    int want_stream = 0, frames = 5;
    uint32_t width = 1920, height = 1080, sensor_width = 0, sensor_height = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--media") && i + 1 < argc) {
            wanted = argv[++i];
        } else if (!strcmp(argv[i], "--stream")) {
            want_stream = 1;
            if (i + 1 < argc && sscanf(argv[i + 1], "%ux%u", &width, &height) == 2)
                i++;
        } else if (!strcmp(argv[i], "--sensor") && i + 1 < argc) {
            if (sscanf(argv[++i], "%ux%u", &sensor_width, &sensor_height) != 2)
                usage();
        } else if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
            frames = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--write") && i + 1 < argc) {
            write_path = argv[++i];
        } else if (!strcmp(argv[i], "--set") && i + 1 < argc) {
            if (g_setting_count == MAX_SETTINGS)
                usage();
            g_settings[g_setting_count].frame = -1;
            g_settings[g_setting_count++].text = argv[++i];
        } else if (!strcmp(argv[i], "--set-live") && i + 2 < argc) {
            int frame = atoi(argv[i + 1]);

            if (g_setting_count == MAX_SETTINGS || frame < 0)
                usage();
            g_settings[g_setting_count].frame = frame;
            g_settings[g_setting_count++].text = argv[i + 2];
            i += 2;
        } else if (!strcmp(argv[i], "--prefill")) {
            g_prefill = 1;
        } else if (!strcmp(argv[i], "--dump-buffers")) {
            g_dump_buffers = 1;
        } else if (!strcmp(argv[i], "--dmabuf-luma") && i + 1 < argc) {
            g_luma_size = strtoull(argv[++i], NULL, 0);
        } else if (!strcmp(argv[i], "--hold") && i + 1 < argc) {
            g_hold_seconds = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--hold-write") && i + 1 < argc) {
            for (char* t = strtok(argv[++i], ","); t && g_n_hold_write < 32;
                 t = strtok(NULL, ","))
                g_hold_write[g_n_hold_write++] = atof(t);
        } else if (!strcmp(argv[i], "--dmabuf-chroma") && i + 1 < argc) {
            g_chroma_size = strtoul(argv[++i], NULL, 0);
        } else if (!strcmp(argv[i], "--write-raw")) {
            g_raw_output = 1;
        } else if (!strcmp(argv[i], "--stats")) {
            g_stats = 1;
        } else if (!strcmp(argv[i], "--controls")) {
            g_show_controls = 1;
        } else if (!strcmp(argv[i], "--params")) {
            g_show_params = 1;
        } else {
            usage();
        }
    }

    struct media_dev devs[16];
    int count = 0;
    for (int i = 0; i < 16; i++) {
        struct media_dev* dev = &devs[count];
        memset(dev, 0, sizeof(*dev));
        snprintf(dev->node, sizeof(dev->node), "media%d", i);
        if (load_media(dev) < 0)
            continue;
        count++;
    }
    if (count == 0) {
        fprintf(stderr, "rkisp-probe: no media device\n");
        return 1;
    }
    int status = 0;
    for (int i = 0; i < count; i++) {
        struct media_dev* dev = &devs[i];
        if (wanted != NULL && strcmp(wanted, dev->info.model) &&
            strcmp(wanted, dev->node))
            continue;
        print_topology(dev);
        if (want_stream && !strncmp(dev->info.model, "rkisp", 5)) {
            printf("-- streaming from %s\n", dev->info.model);
            if (stream_test(dev, width, height, sensor_width, sensor_height, frames,
                            write_path) < 0)
                status = 1;
        }
    }
    return status;
}
