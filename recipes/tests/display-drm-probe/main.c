#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define TAG "display-drm-probe"
#define MAX_CONNECTORS 32U
#define MAX_MODES 64U
#define MAX_PROPS 32U
#define MAX_ENCODERS 16U
#define SENTINEL_TYPE 99U
#define SENTINEL_ID 77U
#define DRM_MODE_CONNECTOR_VIRTUAL 15U
#define DRM_MODE_CONNECTED 1U
#define DRM_MODE_PAGE_FLIP_EVENT 0x01U
#define DRM_EVENT_FLIP_COMPLETE 0x02U
#define MAX_FLIP_SEQ_COUNT 256U
#define MAX_FLIP_INTERVAL_MS 2000U
#define FLIP_POLL_TIMEOUT_MS 2000
#define MAX_FLIP_POLL_ROUNDS 16U

#define DRM_IOC(dir, nr, size) \
    ((unsigned long)(((unsigned long)(dir) << 30) | ((unsigned long)(size) << 16) | (0x64UL << 8) | (nr)))
#define DRM_IOWR(nr, type) DRM_IOC(3, nr, sizeof(type))

struct drm_event {
    uint32_t type;
    uint32_t length;
};

struct drm_event_vblank {
    struct drm_event base;
    uint64_t user_data;
    uint32_t tv_sec;
    uint32_t tv_usec;
    uint32_t sequence;
    uint32_t crtc_id;
};

struct drm_mode_card_res {
    uint64_t fb_id_ptr;
    uint64_t crtc_id_ptr;
    uint64_t connector_id_ptr;
    uint64_t encoder_id_ptr;
    uint32_t count_fbs;
    uint32_t count_crtcs;
    uint32_t count_connectors;
    uint32_t count_encoders;
    uint32_t min_width;
    uint32_t max_width;
    uint32_t min_height;
    uint32_t max_height;
};

struct drm_mode_modeinfo {
    uint32_t clock;
    uint16_t hdisplay, hsync_start, hsync_end, htotal, hskew;
    uint16_t vdisplay, vsync_start, vsync_end, vtotal, vscan;
    uint32_t vrefresh;
    uint32_t flags;
    uint32_t type;
    char name[32];
};

struct drm_mode_crtc {
    uint64_t set_connectors_ptr;
    uint32_t count_connectors;
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t x;
    uint32_t y;
    uint32_t gamma_size;
    uint32_t mode_valid;
    struct drm_mode_modeinfo mode;
};

struct drm_mode_get_encoder {
    uint32_t encoder_id;
    uint32_t encoder_type;
    uint32_t crtc_id;
    uint32_t possible_crtcs;
    uint32_t possible_clones;
};

struct drm_mode_get_connector {
    uint64_t encoders_ptr;
    uint64_t modes_ptr;
    uint64_t props_ptr;
    uint64_t prop_values_ptr;
    uint32_t count_modes;
    uint32_t count_props;
    uint32_t count_encoders;
    uint32_t encoder_id;
    uint32_t connector_id;
    uint32_t connector_type;
    uint32_t connector_type_id;
    uint32_t connection;
    uint32_t mm_width;
    uint32_t mm_height;
    uint32_t subpixel;
    uint32_t pad;
};

struct drm_mode_fb_cmd {
    uint32_t fb_id;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
    uint32_t depth;
    uint32_t handle;
};

struct drm_mode_crtc_page_flip {
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t flags;
    uint32_t reserved;
    uint64_t user_data;
};

struct drm_mode_create_dumb {
    uint32_t height;
    uint32_t width;
    uint32_t bpp;
    uint32_t flags;
    uint32_t handle;
    uint32_t pitch;
    uint64_t size;
};

struct drm_mode_destroy_dumb {
    uint32_t handle;
};

struct inputd_control_event {
    size_t kind;
    size_t data;
};

#define DRM_IOCTL_MODE_GETRESOURCES DRM_IOWR(0xa0, struct drm_mode_card_res)
#define DRM_IOCTL_MODE_SETCRTC DRM_IOWR(0xa2, struct drm_mode_crtc)
#define DRM_IOCTL_MODE_GETENCODER DRM_IOWR(0xa6, struct drm_mode_get_encoder)
#define DRM_IOCTL_MODE_GETCONNECTOR DRM_IOWR(0xa7, struct drm_mode_get_connector)
#define DRM_IOCTL_MODE_ADDFB DRM_IOWR(0xae, struct drm_mode_fb_cmd)
#define DRM_IOCTL_MODE_RMFB DRM_IOWR(0xaf, unsigned int)
#define DRM_IOCTL_MODE_PAGE_FLIP DRM_IOWR(0xb0, struct drm_mode_crtc_page_flip)
#define DRM_IOCTL_MODE_CREATE_DUMB DRM_IOWR(0xb2, struct drm_mode_create_dumb)
#define DRM_IOCTL_MODE_DESTROY_DUMB DRM_IOWR(0xb4, struct drm_mode_destroy_dumb)

extern ssize_t redox_fpath(int fd, void *buf, size_t count);

static const char *connector_type_prefix(uint32_t type)
{
    switch (type) {
    case 0: return "Unknown";
    case 1: return "VGA";
    case 2: return "DVI-I";
    case 3: return "DVI-D";
    case 4: return "DVI-A";
    case 5: return "Composite";
    case 6: return "SVIDEO";
    case 7: return "LVDS";
    case 8: return "Component";
    case 9: return "9PinDIN";
    case 10: return "DP";
    case 11: return "HDMI-A";
    case 12: return "HDMI-B";
    case 13: return "TV";
    case 14: return "eDP";
    case 15: return "Virtual";
    case 16: return "DSI";
    case 17: return "DPI";
    case 18: return "Writeback";
    case 19: return "SPI";
    case 20: return "USB";
    default: return "Invalid";
    }
}

static int activate_vt_from_drm_fd(int drm_fd)
{
    char path[256];
    ssize_t n = redox_fpath(drm_fd, path, sizeof path - 1);
    if (n <= 0)
        return -1;
    path[n] = '\0';
    const char *slash = strrchr(path, '/');
    if (!slash || slash[1] == '\0')
        return -1;
    char *end = NULL;
    unsigned long vt = strtoul(slash + 1, &end, 10);
    if (!end || *end != '\0')
        return -1;
    int ctrl = open("/scheme/input/control", O_WRONLY | O_CLOEXEC);
    if (ctrl < 0)
        return -1;
    struct inputd_control_event cmd = {.kind = 1, .data = (size_t)vt};
    ssize_t written = write(ctrl, &cmd, sizeof cmd);
    int saved = errno;
    close(ctrl);
    errno = saved;
    return written == (ssize_t)sizeof cmd ? 0 : -1;
}

static int create_dumb_fb(int drm_fd, uint32_t width, uint32_t height,
                          uint32_t *handle_out, uint32_t *fb_out)
{
    struct drm_mode_create_dumb dumb;
    memset(&dumb, 0, sizeof dumb);
    dumb.width = width;
    dumb.height = height;
    dumb.bpp = 32;
    if (ioctl(drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) < 0)
        return -1;
    struct drm_mode_fb_cmd fb;
    memset(&fb, 0, sizeof fb);
    fb.width = width;
    fb.height = height;
    fb.pitch = dumb.pitch;
    fb.bpp = 32;
    fb.depth = 24;
    fb.handle = dumb.handle;
    if (ioctl(drm_fd, DRM_IOCTL_MODE_ADDFB, &fb) < 0) {
        struct drm_mode_destroy_dumb destroy = {.handle = dumb.handle};
        ioctl(drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
        return -1;
    }
    *handle_out = dumb.handle;
    *fb_out = fb.fb_id;
    return 0;
}

static void destroy_dumb_fb(int drm_fd, uint32_t handle, uint32_t fb_id)
{
    if (fb_id != 0) {
        unsigned int id = fb_id;
        ioctl(drm_fd, DRM_IOCTL_MODE_RMFB, &id);
    }
    if (handle != 0) {
        struct drm_mode_destroy_dumb destroy = {.handle = handle};
        ioctl(drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
    }
}

static int wait_flip_event(int drm_fd, uint32_t crtc_id, struct drm_event_vblank *ev)
{
    for (uint32_t round = 0; round < MAX_FLIP_POLL_ROUNDS; round++) {
        struct pollfd pfd = {.fd = drm_fd, .events = POLLIN, .revents = 0};
        int pr = poll(&pfd, 1, FLIP_POLL_TIMEOUT_MS);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        if (pr == 0)
            return -ETIMEDOUT;
        if (!(pfd.revents & POLLIN))
            return -EIO;
        ssize_t n = read(drm_fd, ev, sizeof *ev);
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR)
                continue;
            return -errno;
        }
        if (n != (ssize_t)sizeof *ev)
            return -EIO;
        if (ev->base.type == DRM_EVENT_FLIP_COMPLETE && ev->crtc_id == crtc_id)
            return 0;
    }
    return -ETIMEDOUT;
}

static uint64_t mode_rate_mhz(const struct drm_mode_modeinfo *m)
{
    uint64_t denom = (uint64_t)m->htotal * (uint64_t)m->vtotal;
    if (m->clock == 0 || denom == 0)
        return 0;
    return ((uint64_t)m->clock * 1000000ULL + denom / 2ULL) / denom;
}

static int run_flip_seq(int drm_fd, const struct drm_mode_card_res *res,
                        const uint32_t *conns, const uint32_t *crtcs,
                        uint32_t flip_count, uint32_t interval_ms, int forced_mode_idx)
{
    if (activate_vt_from_drm_fd(drm_fd) < 0) {
        printf(TAG ": FAIL activate-vt: %s\n", strerror(errno));
        return 1;
    }

    uint32_t nconns = res->count_connectors > MAX_CONNECTORS ? MAX_CONNECTORS : res->count_connectors;
    uint32_t ncrtcs = res->count_crtcs > MAX_CONNECTORS ? MAX_CONNECTORS : res->count_crtcs;
    uint32_t conn_id = 0;
    uint32_t crtc_id = 0;
    uint32_t chosen_idx = 0;
    struct drm_mode_modeinfo chosen_mode;
    memset(&chosen_mode, 0, sizeof chosen_mode);
    int found = 0;

    for (uint32_t i = 0; i < nconns && !found; i++) {
        uint32_t c_encs[MAX_ENCODERS];
        struct drm_mode_modeinfo modes[MAX_MODES];
        uint32_t props[MAX_PROPS];
        uint64_t prop_vals[MAX_PROPS];
        struct drm_mode_get_connector full;
        memset(&full, 0, sizeof full);
        full.encoders_ptr = (uintptr_t)c_encs;
        full.modes_ptr = (uintptr_t)modes;
        full.props_ptr = (uintptr_t)props;
        full.prop_values_ptr = (uintptr_t)prop_vals;
        full.count_modes = MAX_MODES;
        full.count_props = MAX_PROPS;
        full.count_encoders = MAX_ENCODERS;
        full.connector_id = conns[i];
        if (ioctl(drm_fd, DRM_IOCTL_MODE_GETCONNECTOR, &full) < 0)
            continue;
        if (full.connection != DRM_MODE_CONNECTED || full.count_modes == 0 || full.count_encoders == 0)
            continue;
        uint32_t nmodes = full.count_modes > MAX_MODES ? MAX_MODES : full.count_modes;
        struct drm_mode_get_encoder enc;
        memset(&enc, 0, sizeof enc);
        enc.encoder_id = c_encs[0];
        if (ioctl(drm_fd, DRM_IOCTL_MODE_GETENCODER, &enc) < 0)
            continue;
        for (uint32_t c = 0; c < ncrtcs; c++) {
            if (enc.possible_crtcs & (1U << c)) {
                conn_id = conns[i];
                crtc_id = crtcs[c];
                if (forced_mode_idx >= 0 && (uint32_t)forced_mode_idx < nmodes) {
                    chosen_idx = (uint32_t)forced_mode_idx;
                } else {
                    uint16_t pref_w = modes[0].hdisplay;
                    uint16_t pref_h = modes[0].vdisplay;
                    uint64_t best_mhz = mode_rate_mhz(&modes[0]);
                    chosen_idx = 0;
                    for (uint32_t m = 1; m < nmodes; m++) {
                        if (modes[m].hdisplay == pref_w && modes[m].vdisplay == pref_h) {
                            uint64_t mhz = mode_rate_mhz(&modes[m]);
                            if (mhz > best_mhz) {
                                best_mhz = mhz;
                                chosen_idx = m;
                            }
                        }
                    }
                }
                chosen_mode = modes[chosen_idx];
                found = 1;
                break;
            }
        }
    }

    if (!found) {
        printf(TAG ": FAIL flip-seq-output: no connected output with CRTC\n");
        return 1;
    }

    printf("FLIP_MODE conn=%u crtc=%u idx=%u %ux%u clock=%u htotal=%u vtotal=%u vrefresh=%u\n",
           conn_id, crtc_id, chosen_idx,
           (unsigned)chosen_mode.hdisplay, (unsigned)chosen_mode.vdisplay,
           chosen_mode.clock, (unsigned)chosen_mode.htotal, (unsigned)chosen_mode.vtotal,
           chosen_mode.vrefresh);

    uint32_t h0 = 0, fb0 = 0, h1 = 0, fb1 = 0;
    if (create_dumb_fb(drm_fd, chosen_mode.hdisplay, chosen_mode.vdisplay, &h0, &fb0) < 0 ||
        create_dumb_fb(drm_fd, chosen_mode.hdisplay, chosen_mode.vdisplay, &h1, &fb1) < 0) {
        printf(TAG ": FAIL create-fb: %s\n", strerror(errno));
        destroy_dumb_fb(drm_fd, h1, fb1);
        destroy_dumb_fb(drm_fd, h0, fb0);
        return 1;
    }

    struct drm_mode_crtc set_crtc;
    memset(&set_crtc, 0, sizeof set_crtc);
    set_crtc.set_connectors_ptr = (uintptr_t)&conn_id;
    set_crtc.count_connectors = 1;
    set_crtc.crtc_id = crtc_id;
    set_crtc.fb_id = fb0;
    set_crtc.mode_valid = 1;
    set_crtc.mode = chosen_mode;
    if (ioctl(drm_fd, DRM_IOCTL_MODE_SETCRTC, &set_crtc) < 0) {
        printf(TAG ": FAIL set-crtc: %s\n", strerror(errno));
        destroy_dumb_fb(drm_fd, h1, fb1);
        destroy_dumb_fb(drm_fd, h0, fb0);
        return 1;
    }

    int rc = 0;
    for (uint32_t i = 0; i < flip_count; i++) {
        if (i > 0 && interval_ms > 0) {
            struct timespec ts;
            ts.tv_sec = (time_t)(interval_ms / 1000U);
            ts.tv_nsec = (long)((interval_ms % 1000U) * 1000000U);
            nanosleep(&ts, NULL);
        }
        struct drm_mode_crtc_page_flip flip;
        memset(&flip, 0, sizeof flip);
        flip.crtc_id = crtc_id;
        flip.fb_id = (i % 2U == 0U) ? fb1 : fb0;
        flip.flags = DRM_MODE_PAGE_FLIP_EVENT;
        flip.user_data = (uint64_t)(i + 1U);
        if (ioctl(drm_fd, DRM_IOCTL_MODE_PAGE_FLIP, &flip) < 0) {
            printf(TAG ": FAIL page-flip-%u: %s\n", i, strerror(errno));
            rc = 1;
            break;
        }
        struct drm_event_vblank ev;
        memset(&ev, 0, sizeof ev);
        int wr = wait_flip_event(drm_fd, crtc_id, &ev);
        if (wr < 0) {
            printf(TAG ": FAIL wait-flip-%u: %s\n", i, strerror(-wr));
            rc = 1;
            break;
        }
        printf("FLIP_SEQ idx=%u seq=%u tv_sec=%u tv_usec=%u\n",
               i, ev.sequence, ev.tv_sec, ev.tv_usec);
    }

    destroy_dumb_fb(drm_fd, h1, fb1);
    destroy_dumb_fb(drm_fd, h0, fb0);
    return rc;
}

int main(int argc, char **argv)
{
    int check_virtual = 0;
    uint32_t min_virtual = 2U;
    uint32_t flip_seq_count = 0U;
    uint32_t flip_interval_ms = 250U;
    int forced_mode_idx = -1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--check-virtual") == 0) {
            check_virtual = 1;
        } else if (strcmp(argv[i], "--min-virtual") == 0 && i + 1 < argc) {
            unsigned long val = strtoul(argv[++i], NULL, 10);
            if (val > MAX_CONNECTORS) {
                fprintf(stderr, TAG ": min-virtual exceeds %u\n", MAX_CONNECTORS);
                return 2;
            }
            min_virtual = (uint32_t)val;
        } else if (strcmp(argv[i], "--flip-seq") == 0 && i + 1 < argc) {
            unsigned long val = strtoul(argv[++i], NULL, 10);
            if (val == 0 || val > MAX_FLIP_SEQ_COUNT) {
                fprintf(stderr, TAG ": flip-seq must be 1..%u\n", MAX_FLIP_SEQ_COUNT);
                return 2;
            }
            flip_seq_count = (uint32_t)val;
        } else if (strcmp(argv[i], "--interval-ms") == 0 && i + 1 < argc) {
            unsigned long val = strtoul(argv[++i], NULL, 10);
            if (val > MAX_FLIP_INTERVAL_MS) {
                fprintf(stderr, TAG ": interval-ms exceeds %u\n", MAX_FLIP_INTERVAL_MS);
                return 2;
            }
            flip_interval_ms = (uint32_t)val;
        } else if (strcmp(argv[i], "--mode-idx") == 0 && i + 1 < argc) {
            unsigned long val = strtoul(argv[++i], NULL, 10);
            if (val >= MAX_MODES) {
                fprintf(stderr, TAG ": mode-idx exceeds %u\n", MAX_MODES - 1U);
                return 2;
            }
            forced_mode_idx = (int)val;
        }
    }

    setvbuf(stdout, NULL, _IOLBF, 0);

    int input_fd = open("/scheme/input/consumer", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (input_fd < 0) {
        printf(TAG ": FAIL open-consumer: %s\n", strerror(errno));
        printf(TAG ": FAIL\n");
        return 1;
    }
    int drm_fd = openat(input_fd, "display", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (drm_fd < 0) {
        printf(TAG ": FAIL open-display: %s\n", strerror(errno));
        close(input_fd);
        printf(TAG ": FAIL\n");
        return 1;
    }

    uint32_t fbs[MAX_CONNECTORS], crtcs[MAX_CONNECTORS], conns[MAX_CONNECTORS], encs[MAX_CONNECTORS];
    struct drm_mode_card_res res;
    memset(&res, 0, sizeof res);
    res.fb_id_ptr = (uintptr_t)fbs;
    res.crtc_id_ptr = (uintptr_t)crtcs;
    res.connector_id_ptr = (uintptr_t)conns;
    res.encoder_id_ptr = (uintptr_t)encs;
    res.count_fbs = MAX_CONNECTORS;
    res.count_crtcs = MAX_CONNECTORS;
    res.count_connectors = MAX_CONNECTORS;
    res.count_encoders = MAX_CONNECTORS;

    if (ioctl(drm_fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
        printf(TAG ": FAIL get-resources: %s\n", strerror(errno));
        close(drm_fd);
        close(input_fd);
        printf(TAG ": FAIL\n");
        return 1;
    }

    if (flip_seq_count > 0U) {
        int rc = run_flip_seq(drm_fd, &res, conns, crtcs, flip_seq_count, flip_interval_ms, forced_mode_idx);
        close(drm_fd);
        close(input_fd);
        printf(TAG ": %s\n", rc == 0 ? "PASS" : "FAIL");
        return rc;
    }

    uint32_t nconns = res.count_connectors;
    if (nconns > MAX_CONNECTORS)
        nconns = MAX_CONNECTORS;
    printf(TAG ": resources connectors=%u crtcs=%u encoders=%u\n",
           res.count_connectors, res.count_crtcs, res.count_encoders);

    int failures = 0;
    uint32_t virtual_count = 0;

    for (uint32_t i = 0; i < nconns; i++) {
        uint32_t c_encs[MAX_ENCODERS];
        struct drm_mode_modeinfo modes[MAX_MODES];
        uint32_t props[MAX_PROPS];
        uint64_t prop_vals[MAX_PROPS];

        struct drm_mode_get_connector probe;
        memset(&probe, 0, sizeof probe);
        probe.connector_id = conns[i];
        probe.connector_type = SENTINEL_TYPE;
        probe.connector_type_id = SENTINEL_ID;
        if (ioctl(drm_fd, DRM_IOCTL_MODE_GETCONNECTOR, &probe) < 0) {
            printf(TAG ": FAIL probe-conn-%u: %s\n", conns[i], strerror(errno));
            failures++;
            continue;
        }

        struct drm_mode_get_connector zero_req;
        memset(&zero_req, 0, sizeof zero_req);
        zero_req.connector_id = conns[i];
        zero_req.count_modes = 1;
        zero_req.modes_ptr = (uintptr_t)modes;
        if (ioctl(drm_fd, DRM_IOCTL_MODE_GETCONNECTOR, &zero_req) < 0) {
            printf(TAG ": FAIL zero-conn-%u: %s\n", conns[i], strerror(errno));
            failures++;
            continue;
        }

        struct drm_mode_get_connector full;
        memset(&full, 0, sizeof full);
        full.encoders_ptr = (uintptr_t)c_encs;
        full.modes_ptr = (uintptr_t)modes;
        full.props_ptr = (uintptr_t)props;
        full.prop_values_ptr = (uintptr_t)prop_vals;
        full.count_modes = MAX_MODES;
        full.count_props = MAX_PROPS;
        full.count_encoders = MAX_ENCODERS;
        full.connector_id = conns[i];
        full.connector_type = SENTINEL_TYPE;
        full.connector_type_id = SENTINEL_ID;
        if (ioctl(drm_fd, DRM_IOCTL_MODE_GETCONNECTOR, &full) < 0) {
            printf(TAG ": FAIL full-conn-%u: %s\n", conns[i], strerror(errno));
            failures++;
            continue;
        }

        printf("CONN id=%u probe_sentinel=(%u,%u) zero_req=(%u,%u) type=%u type_id=%u name=%s-%u status=%u mm=%ux%u modes=%u\n",
               conns[i],
               probe.connector_type, probe.connector_type_id,
               zero_req.connector_type, zero_req.connector_type_id,
               full.connector_type, full.connector_type_id,
               connector_type_prefix(full.connector_type), full.connector_type_id,
               full.connection, full.mm_width, full.mm_height, full.count_modes);

        uint32_t nmodes = full.count_modes;
        if (nmodes > MAX_MODES)
            nmodes = MAX_MODES;
        for (uint32_t m = 0; m < nmodes; m++) {
            char mname[33];
            memcpy(mname, modes[m].name, 32);
            mname[32] = '\0';
            printf("MODE conn=%u idx=%u %ux%u clock=%u htotal=%u vtotal=%u vrefresh=%u type=0x%x flags=0x%x name=%s\n",
                   conns[i], m,
                   (unsigned)modes[m].hdisplay, (unsigned)modes[m].vdisplay,
                   modes[m].clock, (unsigned)modes[m].htotal, (unsigned)modes[m].vtotal,
                   modes[m].vrefresh, modes[m].type, modes[m].flags, mname);
        }

        if (check_virtual) {
            if (probe.connector_type == SENTINEL_TYPE || probe.connector_type_id == SENTINEL_ID ||
                full.connector_type == SENTINEL_TYPE || full.connector_type_id == SENTINEL_ID) {
                printf(TAG ": FAIL conn-%u-sentinel: echoed (%u,%u)\n",
                       conns[i], full.connector_type, full.connector_type_id);
                failures++;
            } else if (probe.connector_type != full.connector_type ||
                       probe.connector_type_id != full.connector_type_id ||
                       zero_req.connector_type != full.connector_type ||
                       zero_req.connector_type_id != full.connector_type_id) {
                printf(TAG ": FAIL conn-%u-consistent: probe=(%u,%u) zero=(%u,%u) full=(%u,%u)\n",
                       conns[i],
                       probe.connector_type, probe.connector_type_id,
                       zero_req.connector_type, zero_req.connector_type_id,
                       full.connector_type, full.connector_type_id);
                failures++;
            } else if (full.connector_type != DRM_MODE_CONNECTOR_VIRTUAL) {
                printf(TAG ": FAIL conn-%u-type: got %u expected %u\n",
                       conns[i], full.connector_type, DRM_MODE_CONNECTOR_VIRTUAL);
                failures++;
            } else {
                virtual_count++;
                if (full.connector_type_id != virtual_count) {
                    printf(TAG ": FAIL conn-%u-type-id: got %u expected %u\n",
                           conns[i], full.connector_type_id, virtual_count);
                    failures++;
                } else {
                    printf(TAG ": pass conn-%u: Virtual-%u\n", conns[i], full.connector_type_id);
                }
            }
        }
    }

    if (check_virtual && virtual_count < min_virtual) {
        printf(TAG ": FAIL virtual-count: got %u expected >= %u\n", virtual_count, min_virtual);
        failures++;
    }

    close(drm_fd);
    close(input_fd);
    if (failures > 0) {
        printf(TAG ": FAIL\n");
        return 1;
    }
    printf(TAG ": PASS\n");
    return 0;
}
