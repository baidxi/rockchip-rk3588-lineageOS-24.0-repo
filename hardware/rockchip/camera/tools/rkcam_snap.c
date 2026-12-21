/*
 * rkcam_snap - capture raw frames from a V4L2 capture device
 *
 * Bring-up helper for the Rockchip RK3588 camera raw path: opens a V4L2
 * video capture node, streams a few buffers and stores frames to files.
 * While streaming it can write sensor registers over I2C, which is how the
 * exposure and gain of a sensor without V4L2 controls are characterised.
 *
 * Usage: rkcam-snap [options] [device] [out-file] [frames] [save-index]
 *   -d DEV          video node (default /dev/video0)
 *   -o FILE         output file; the saved frame, or with -a one file per
 *                   frame named FILE.NNNNNN (default /data/local/tmp/frame.raw)
 *   -n FRAMES       frames to capture (default 1)
 *   -s INDEX        index of the frame to save (default: the last one)
 *   -a              save every frame
 *   -t              time a pass over the mapped frame and over a heap copy
 *   -T              timing only: print every frame's timestamp, save nothing
 *   -Q              list the V4L2 controls of the node (the sensor's, passed on)
 *   -w WxH          format to request (VIDIOC_S_FMT) before streaming
 *   -b BUS:ADDR[:8] I2C bus and address of the sensor for -S and -G; the
 *                   trailing :8 selects 8-bit register addresses
 *   -S LIST         register writes "reg=val,reg=val,..." (hex or decimal),
 *                   applied once the third frame has arrived, i.e. after the
 *                   driver has programmed the sensor for streaming
 *   -G LIST         registers "reg,reg,..." to read and print with every
 *                   saved frame
 *   -c ID=VAL       V4L2 control to set before streaming (hex or decimal)
 * The sensor registers are written directly: the driver does not know about
 * it and reprograms them at the next stream start.
 */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define MAX_SETS 64
#define MAX_READS 32
#define MAX_CTRLS 16

static int xioctl(int fd, unsigned long req, void* arg) {
    int ret;

    do {
        ret = ioctl(fd, req, arg);
    } while (ret == -1 && errno == EINTR);
    return ret;
}

static void fourcc_str(unsigned int fcc, char out[5]) {
    out[0] = fcc & 0xff;
    out[1] = (fcc >> 8) & 0xff;
    out[2] = (fcc >> 16) & 0xff;
    out[3] = (fcc >> 24) & 0xff;
    out[4] = 0;
}

struct Sensor {
    int fd;
    unsigned int addr;
    int addr8; /* 8-bit register addresses instead of 16-bit */
    unsigned int set_reg[MAX_SETS], set_val[MAX_SETS];
    int n_set;
    unsigned int get_reg[MAX_READS];
    int n_get;
};

static int sensor_write(struct Sensor* s, unsigned int reg, unsigned int val) {
    unsigned char buf[3];
    struct i2c_msg msg;
    struct i2c_rdwr_ioctl_data xfer = {.msgs = &msg, .nmsgs = 1};
    int len;

    if (s->addr8) {
        buf[0] = reg & 0xff;
        buf[1] = val & 0xff;
        len = 2;
    } else {
        buf[0] = (reg >> 8) & 0xff;
        buf[1] = reg & 0xff;
        buf[2] = val & 0xff;
        len = 3;
    }
    msg.addr = s->addr;
    msg.flags = 0;
    msg.len = len;
    msg.buf = buf;
    return ioctl(s->fd, I2C_RDWR, &xfer) < 0 ? -1 : 0;
}

static int sensor_read(struct Sensor* s, unsigned int reg, unsigned int* val) {
    unsigned char wbuf[2], rbuf[1];
    struct i2c_msg msgs[2];
    struct i2c_rdwr_ioctl_data xfer = {.msgs = msgs, .nmsgs = 2};
    int alen;

    if (s->addr8) {
        wbuf[0] = reg & 0xff;
        alen = 1;
    } else {
        wbuf[0] = (reg >> 8) & 0xff;
        wbuf[1] = reg & 0xff;
        alen = 2;
    }
    msgs[0].addr = s->addr;
    msgs[0].flags = 0;
    msgs[0].len = alen;
    msgs[0].buf = wbuf;
    msgs[1].addr = s->addr;
    msgs[1].flags = I2C_M_RD;
    msgs[1].len = 1;
    msgs[1].buf = rbuf;
    if (ioctl(s->fd, I2C_RDWR, &xfer) < 0) return -1;
    *val = rbuf[0];
    return 0;
}

/* "0x3500=0x12,3501=0x34" */
static int parse_sets(char* list, unsigned int* regs, unsigned int* vals, int max, int with_val) {
    int n = 0;
    char* save = NULL;

    for (char* tok = strtok_r(list, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        if (n >= max) {
            fprintf(stderr, "too many entries in \"%s\"\n", list);
            return -1;
        }
        if (with_val) {
            char* eq = strchr(tok, '=');
            if (!eq) {
                fprintf(stderr, "bad entry \"%s\", expected reg=val\n", tok);
                return -1;
            }
            *eq = 0;
            vals[n] = strtoul(eq + 1, NULL, 0);
        }
        regs[n] = strtoul(tok, NULL, 0);
        n++;
    }
    return n;
}

static int open_sensor(struct Sensor* s, const char* spec) {
    char path[32];
    char* addr_str;
    char* width_str;

    memset(s, 0, sizeof(*s));
    s->fd = -1;
    int bus = atoi(spec);
    addr_str = strchr(spec, ':');
    if (!addr_str) {
        fprintf(stderr, "-b wants BUS:ADDR[:8]\n");
        return -1;
    }
    addr_str++;
    width_str = strchr(addr_str, ':');
    if (width_str) {
        *width_str++ = 0;
        s->addr8 = atoi(width_str) == 8;
    }
    s->addr = strtoul(addr_str, NULL, 0);
    snprintf(path, sizeof(path), "/dev/i2c-%d", bus);
    s->fd = open(path, O_RDWR);
    if (s->fd < 0) {
        fprintf(stderr, "open %s: %s\n", path, strerror(errno));
        return -1;
    }
    return 0;
}

static double now_ms(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

/* A pass over the samples, the cost of reading them. */
static unsigned long long sum_samples(const void* p, size_t bytes) {
    const unsigned char* c = p;
    unsigned long long sum = 0;

    for (size_t i = 0; i + 1 < bytes; i += 2) sum += c[i] | (c[i + 1] << 8);
    return sum;
}

/* Distribution of the 10-bit samples of a frame. */
static void print_stats(const unsigned char* p, size_t bytes) {
    static const int bins = 1024;
    unsigned int hist[bins];
    unsigned long long count = 0;
    unsigned int lo16 = 0xffff, hi16 = 0;

    memset(hist, 0, sizeof(hist));
    for (size_t i = 0; i + 1 < bytes; i += 2) {
        unsigned int raw = p[i] | (p[i + 1] << 8);
        unsigned int v = raw > 0x3ff ? 0x3ff : raw;

        hist[v]++;
        count++;
        if (raw < lo16) lo16 = raw;
        if (raw > hi16) hi16 = raw;
    }
    if (!count) return;
    printf("stats: samples=%llu raw16 range 0x%04x..0x%04x", count, lo16, hi16);
    static const unsigned int pct[] = {1, 10, 500, 900, 990, 999};
    static const char* const pct_name[] = {"p0.1", "p1", "p50", "p90", "p99", "p99.9"};
    unsigned long long acc = 0;
    size_t next = 0;
    for (int v = 0; v < bins && next < sizeof(pct) / sizeof(pct[0]); v++) {
        acc += hist[v];
        while (next < sizeof(pct) / sizeof(pct[0]) && acc >= (count * pct[next]) / 1000) {
            printf(" %s=%d", pct_name[next], v);
            next++;
        }
    }
    printf("\n");
}

int main(int argc, char** argv) {
    const char* dev = NULL;
    const char* out_path = NULL;
    int want_frames = -1, save_index = -1, save_all = 0, timing = 0, timestamps_only = 0;
    int list_controls = 0;
    int req_w = 0, req_h = 0;
    char* sensor_spec = NULL;
    char* set_list = NULL;
    char* get_list = NULL;
    unsigned int ctrl_id[MAX_CTRLS], ctrl_val[MAX_CTRLS];
    int n_ctrl = 0;
    int opt;

    while ((opt = getopt(argc, argv, "d:o:n:s:aw:b:S:G:c:tTQ")) != -1) {
        switch (opt) {
            case 'd': dev = optarg; break;
            case 'o': out_path = optarg; break;
            case 'n': want_frames = atoi(optarg); break;
            case 's': save_index = atoi(optarg); break;
            case 'a': save_all = 1; break;
            case 't': timing = 1; break;
            case 'T': timestamps_only = 1; break;
            case 'Q': list_controls = 1; break;
            case 'w':
                if (sscanf(optarg, "%dx%d", &req_w, &req_h) != 2) {
                    fprintf(stderr, "-w wants WxH\n");
                    return 1;
                }
                break;
            case 'b': sensor_spec = optarg; break;
            case 'S': set_list = optarg; break;
            case 'G': get_list = optarg; break;
            case 'c': {
                char* eq = strchr(optarg, '=');
                if (!eq || n_ctrl >= MAX_CTRLS) {
                    fprintf(stderr, "bad -c\n");
                    return 1;
                }
                *eq = 0;
                ctrl_id[n_ctrl] = strtoul(optarg, NULL, 0);
                ctrl_val[n_ctrl] = strtoul(eq + 1, NULL, 0);
                n_ctrl++;
                break;
            }
            default:
                fprintf(stderr,
                        "usage: %s [-d DEV] [-o FILE] [-n FRAMES] [-s INDEX] [-a] [-w WxH]\n"
                        "       [-b BUS:ADDR[:8] [-S reg=val,...] [-G reg,...]] [-c id=val]\n"
                        "       [device] [out-file] [frames] [save-index]\n",
                        argv[0]);
                return 1;
        }
    }
    /* The positional form of the first version. */
    for (int i = optind; i < argc; i++) {
        switch (i - optind) {
            case 0: dev = argv[i]; break;
            case 1: out_path = argv[i]; break;
            case 2: want_frames = atoi(argv[i]); break;
            case 3: save_index = atoi(argv[i]); break;
            default: break;
        }
    }
    if (!dev) dev = "/dev/video0";
    if (!out_path) out_path = "/data/local/tmp/frame.raw";
    if (want_frames < 0) want_frames = 1;
    if (want_frames < 1 || (save_index < -1 && !save_all)) {
        fprintf(stderr, "frames must be at least 1\n");
        return 1;
    }

    struct Sensor sensor;
    if (sensor_spec) {
        if (open_sensor(&sensor, sensor_spec)) return 1;
        if (set_list) {
            sensor.n_set = parse_sets(set_list, sensor.set_reg, sensor.set_val, MAX_SETS, 1);
            if (sensor.n_set < 0) return 1;
        }
        if (get_list) {
            sensor.n_get = parse_sets(get_list, sensor.get_reg, NULL, MAX_READS, 0);
            if (sensor.n_get < 0) return 1;
        }
    }

    struct v4l2_capability cap;
    struct v4l2_format fmt;
    struct v4l2_requestbuffers req;
    struct buffer {
        void* start;
        size_t length;
    }* bufs = NULL;
    FILE* out = NULL;
    int fd, i, ret = 1;
    unsigned int n_bufs, got = 0;

    fd = open(dev, O_RDWR | O_NONBLOCK);
    if (fd < 0) {
        fprintf(stderr, "open %s: %s\n", dev, strerror(errno));
        return 1;
    }

    memset(&cap, 0, sizeof(cap));
    if (xioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) {
        fprintf(stderr, "VIDIOC_QUERYCAP: %s\n", strerror(errno));
        goto out;
    }
    printf("driver=%s card=%s caps=0x%08x device_caps=0x%08x\n", cap.driver, cap.card,
           cap.capabilities, cap.device_caps);

    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(fd, VIDIOC_G_FMT, &fmt) < 0) {
        fprintf(stderr, "VIDIOC_G_FMT: %s\n", strerror(errno));
        goto out;
    }
    if (req_w > 0 && req_h > 0) {
        fmt.fmt.pix.width = req_w;
        fmt.fmt.pix.height = req_h;
        if (xioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
            fprintf(stderr, "VIDIOC_S_FMT %dx%d: %s\n", req_w, req_h, strerror(errno));
            goto out;
        }
    }
    {
        char fcc[5];

        fourcc_str(fmt.fmt.pix.pixelformat, fcc);
        printf("fmt: %ux%u '%s' (0x%08x) bpl=%u size=%u field=%u\n", fmt.fmt.pix.width,
               fmt.fmt.pix.height, fcc, fmt.fmt.pix.pixelformat, fmt.fmt.pix.bytesperline,
               fmt.fmt.pix.sizeimage, fmt.fmt.pix.field);
    }

    for (i = 0; i < n_ctrl; i++) {
        struct v4l2_control ctrl = {.id = ctrl_id[i], .value = (int)ctrl_val[i]};

        if (xioctl(fd, VIDIOC_S_CTRL, &ctrl) < 0)
            fprintf(stderr, "VIDIOC_S_CTRL 0x%x = %u: %s\n", ctrl_id[i], ctrl_val[i],
                    strerror(errno));
        else
            printf("ctrl 0x%x = %u\n", ctrl_id[i], ctrl_val[i]);
    }

    if (list_controls) {
        struct v4l2_queryctrl qc;

        memset(&qc, 0, sizeof(qc));
        for (qc.id = V4L2_CTRL_FLAG_NEXT_CTRL; ; qc.id |= V4L2_CTRL_FLAG_NEXT_CTRL) {
            struct v4l2_control ctrl;

            if (xioctl(fd, VIDIOC_QUERYCTRL, &qc) < 0)
                break;
            memset(&ctrl, 0, sizeof(ctrl));
            ctrl.id = qc.id;
            if (xioctl(fd, VIDIOC_G_CTRL, &ctrl) < 0)
                continue;
            printf("ctrl 0x%08x %-28s %d [%d .. %d/%d]%s%s\n", qc.id, qc.name, ctrl.value,
                   qc.minimum, qc.maximum, qc.step,
                   qc.flags & V4L2_CTRL_FLAG_READ_ONLY ? " ro" : "",
                   qc.type == V4L2_CTRL_TYPE_INTEGER64 ? " 64-bit" : "");
        }
    }

    memset(&req, 0, sizeof(req));
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    /* mapped through the CPU cache where the driver allows the hint: the
     * default mapping of this SoC's capture buffers is slow to read */
    req.flags = V4L2_MEMORY_FLAG_NON_COHERENT;
    if (xioctl(fd, VIDIOC_REQBUFS, &req) < 0) {
        req.flags = 0;
        if (xioctl(fd, VIDIOC_REQBUFS, &req) < 0) {
            fprintf(stderr, "VIDIOC_REQBUFS: %s\n", strerror(errno));
            goto out;
        }
    }
    n_bufs = req.count;
    printf("reqbufs: %u buffers\n", n_bufs);

    bufs = calloc(n_bufs, sizeof(*bufs));
    if (!bufs) goto out;
    for (i = 0; i < (int)n_bufs; i++) {
        struct v4l2_buffer buf;

        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (xioctl(fd, VIDIOC_QUERYBUF, &buf) < 0) {
            fprintf(stderr, "VIDIOC_QUERYBUF %d: %s\n", i, strerror(errno));
            goto out_unmap;
        }
        bufs[i].length = buf.length;
        bufs[i].start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, buf.m.offset);
        if (bufs[i].start == MAP_FAILED) {
            fprintf(stderr, "mmap %d: %s\n", i, strerror(errno));
            goto out_unmap;
        }
        if (xioctl(fd, VIDIOC_QBUF, &buf) < 0) {
            fprintf(stderr, "VIDIOC_QBUF %d: %s\n", i, strerror(errno));
            goto out_unmap;
        }
    }

    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(fd, VIDIOC_STREAMON, &type) < 0) {
        fprintf(stderr, "VIDIOC_STREAMON: %s\n", strerror(errno));
        goto out_unmap;
    }
    printf("streaming...\n");

    while (got < (unsigned int)want_frames) {
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        struct v4l2_buffer buf;
        int save;

        if (poll(&pfd, 1, 5000) <= 0) {
            fprintf(stderr, "timeout waiting for a frame\n");
            break;
        }
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        if (xioctl(fd, VIDIOC_DQBUF, &buf) < 0) {
            fprintf(stderr, "VIDIOC_DQBUF: %s\n", strerror(errno));
            break;
        }
        if (got == 3 && sensor.fd >= 0) {
            /* The driver has programmed the sensor by now. */
            for (i = 0; i < sensor.n_set; i++) {
                if (sensor_write(&sensor, sensor.set_reg[i], sensor.set_val[i]))
                    fprintf(stderr, "i2c write 0x%04x = 0x%02x: %s\n", sensor.set_reg[i],
                            sensor.set_val[i], strerror(errno));
            }
            if (sensor.n_set) printf("wrote %d sensor registers\n", sensor.n_set);
        }
        save = save_all || (save_index < 0 ? got + 1 == (unsigned int)want_frames
                                           : got == (unsigned int)save_index);
        if (timestamps_only) {
            printf("frame %u ts=%lld\n", got,
                   (long long)buf.timestamp.tv_sec * 1000000 + buf.timestamp.tv_usec);
            got++;
            if (xioctl(fd, VIDIOC_QBUF, &buf) < 0)
                fprintf(stderr, "VIDIOC_QBUF: %s\n", strerror(errno));
            continue;
        }
        if (save) {
            const unsigned char* p = bufs[buf.index].start;
            char path[512];

            if (save_all)
                snprintf(path, sizeof(path), "%s.%06u", out_path, got);
            else
                snprintf(path, sizeof(path), "%s", out_path);
            out = fopen(path, "wb");
            if (!out) {
                fprintf(stderr, "open %s: %s\n", path, strerror(errno));
                goto out_streamoff;
            }
            printf("frame %u: index=%u bytesused=%u sequence=%u ts=%lld\n", got, buf.index,
                   buf.bytesused, buf.sequence,
                   (long long)buf.timestamp.tv_sec * 1000000 + buf.timestamp.tv_usec);
            if (fwrite(bufs[buf.index].start, 1, buf.bytesused, out) != buf.bytesused)
                fprintf(stderr, "short write\n");
            fclose(out);
            out = NULL;
            print_stats(p, buf.bytesused);
            /* What reading the frame costs: through the V4L2 mapping, and
             * from a heap copy of it. */
            if (timing) {
                void* copy = malloc(buf.bytesused);
                double t0, t1, t2, t3;
                unsigned int ns = buf.bytesused / 2;
                volatile unsigned long long heap_sum, map_sum;

                (void)heap_sum;
                (void)map_sum;

                t0 = now_ms();
                memcpy(copy, p, buf.bytesused);
                t1 = now_ms();
                heap_sum = sum_samples(copy, buf.bytesused);
                t2 = now_ms();
                map_sum = sum_samples(p, buf.bytesused);
                t3 = now_ms();
                printf("timing: memcpy %.1f ms; pass over the heap copy %.1f ms (%.2f ns/sample);"
                       " over the mapping %.1f ms (%.2f ns/sample)\n",
                       t1 - t0, t2 - t1, (t2 - t1) * 1e6 / ns, t3 - t2, (t3 - t2) * 1e6 / ns);
                free(copy);
            }
            if (sensor.fd >= 0 && sensor.n_get) {
                printf("regs:");
                for (i = 0; i < sensor.n_get; i++) {
                    unsigned int val;

                    if (sensor_read(&sensor, sensor.get_reg[i], &val))
                        printf(" %04x=??", sensor.get_reg[i]);
                    else
                        printf(" %04x=%02x", sensor.get_reg[i], val);
                }
                printf("\n");
            }
        }
        got++;
        if (xioctl(fd, VIDIOC_QBUF, &buf) < 0) fprintf(stderr, "VIDIOC_QBUF: %s\n", strerror(errno));
    }

    ret = got ? 0 : 1;
out_streamoff:
    xioctl(fd, VIDIOC_STREAMOFF, &type);
out_unmap:
    for (i = 0; i < (int)n_bufs; i++) {
        if (bufs && bufs[i].start && bufs[i].start != MAP_FAILED)
            munmap(bufs[i].start, bufs[i].length);
    }
    free(bufs);
out:
    if (sensor.fd >= 0) close(sensor.fd);
    close(fd);
    return ret;
}
