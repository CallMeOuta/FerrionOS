#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define TAG "display-drm-probe"
#define MAX_CONNECTORS 32U
#define MAX_PLANES 64U
#define MAX_MODES 64U
#define MAX_PROPS 32U
#define MAX_ENCODERS 16U
#define SENTINEL_TYPE 99U
#define SENTINEL_ID 77U
#define DRM_MODE_CONNECTOR_VIRTUAL 15U
#define DRM_MODE_CONNECTED 1U
#define DRM_MODE_PAGE_FLIP_EVENT 0x01U
#define DRM_EVENT_FLIP_COMPLETE 0x02U
#define DRM_CLIENT_CAP_UNIVERSAL_PLANES 2ULL
#define DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT 6ULL
#define DRM_MODE_CURSOR_BO 0x01U
#define DRM_MODE_CURSOR_MOVE 0x02U
#define MAX_FLIP_SEQ_COUNT 256U
#define MAX_FLIP_INTERVAL_MS 2000U
#define FLIP_POLL_TIMEOUT_MS 2000
#define MAX_FLIP_POLL_ROUNDS 16U
#define MAX_WAIT_POLLS 600U
#define MAX_DUMB_RETRY_POLLS 40U
#define MAX_CHURN_ITERS 20U
#define CURSOR_SIZE_PX 64U
#define CURSOR_POS_X 320
#define CURSOR_POS_Y 200
#define CURSOR_MAGENTA_ARGB 0xFFFF00FFU

#define DRM_IOC(dir, nr, size) \
    ((unsigned long)(((unsigned long)(dir) << 30) | ((unsigned long)(size) << 16) | (0x64UL << 8) | (nr)))
#define DRM_IOW(nr, type) DRM_IOC(1, nr, sizeof(type))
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

struct drm_mode_map_dumb {
    uint32_t handle;
    uint32_t pad;
    uint64_t offset;
};

struct drm_set_client_cap {
    uint64_t capability;
    uint64_t value;
};

struct drm_mode_cursor {
    uint32_t flags;
    uint32_t crtc_id;
    int32_t x;
    int32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t handle;
};

struct drm_mode_get_plane_res {
    uint64_t plane_id_ptr;
    uint32_t count_planes;
};

struct drm_mode_get_plane {
    uint32_t plane_id;
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t possible_crtcs;
    uint32_t gamma_size;
    uint32_t count_format_types;
    uint64_t format_type_ptr;
};

struct drm_mode_set_plane {
    uint32_t plane_id;
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t flags;
    int32_t crtc_x;
    int32_t crtc_y;
    uint32_t crtc_w;
    uint32_t crtc_h;
    uint32_t src_x;
    uint32_t src_y;
    uint32_t src_h;
    uint32_t src_w;
};

struct drm_mode_closefb {
    uint32_t fb_id;
    uint32_t pad;
};

#define DRM_CLOEXEC O_CLOEXEC
#define DRM_RDWR O_RDWR
#define DRM_FORMAT_XRGB8888 0x34325258U

struct drm_prime_handle {
    uint32_t handle;
    uint32_t flags;
    int32_t fd;
};

struct drm_mode_fb_cmd2 {
    uint32_t fb_id;
    uint32_t width;
    uint32_t height;
    uint32_t pixel_format;
    uint32_t flags;
    uint32_t handles[4];
    uint32_t pitches[4];
    uint32_t offsets[4];
    uint64_t modifier[4];
};

struct drm_gem_close {
    uint32_t handle;
    uint32_t pad;
};

struct inputd_control_event {
    size_t kind;
    size_t data;
};

#define DRM_IOCTL_GEM_CLOSE DRM_IOW(0x09, struct drm_gem_close)
#define DRM_IOCTL_SET_CLIENT_CAP DRM_IOW(0x0d, struct drm_set_client_cap)
#define DRM_IOCTL_PRIME_HANDLE_TO_FD DRM_IOWR(0x2d, struct drm_prime_handle)
#define DRM_IOCTL_PRIME_FD_TO_HANDLE DRM_IOWR(0x2e, struct drm_prime_handle)
#define DRM_IOCTL_MODE_GETRESOURCES DRM_IOWR(0xa0, struct drm_mode_card_res)
#define DRM_IOCTL_MODE_GETCRTC DRM_IOWR(0xa1, struct drm_mode_crtc)
#define DRM_IOCTL_MODE_SETCRTC DRM_IOWR(0xa2, struct drm_mode_crtc)
#define DRM_IOCTL_MODE_CURSOR DRM_IOW(0xa3, struct drm_mode_cursor)
#define DRM_IOCTL_MODE_GETENCODER DRM_IOWR(0xa6, struct drm_mode_get_encoder)
#define DRM_IOCTL_MODE_GETCONNECTOR DRM_IOWR(0xa7, struct drm_mode_get_connector)
#define DRM_IOCTL_MODE_GETFB DRM_IOWR(0xad, struct drm_mode_fb_cmd)
#define DRM_IOCTL_MODE_ADDFB DRM_IOWR(0xae, struct drm_mode_fb_cmd)
#define DRM_IOCTL_MODE_RMFB DRM_IOWR(0xaf, unsigned int)
#define DRM_IOCTL_MODE_PAGE_FLIP DRM_IOWR(0xb0, struct drm_mode_crtc_page_flip)
#define DRM_IOCTL_MODE_CREATE_DUMB DRM_IOWR(0xb2, struct drm_mode_create_dumb)
#define DRM_IOCTL_MODE_MAP_DUMB DRM_IOWR(0xb3, struct drm_mode_map_dumb)
#define DRM_IOCTL_MODE_DESTROY_DUMB DRM_IOWR(0xb4, struct drm_mode_destroy_dumb)
#define DRM_IOCTL_MODE_GETPLANERESOURCES DRM_IOWR(0xb5, struct drm_mode_get_plane_res)
#define DRM_IOCTL_MODE_GETPLANE DRM_IOWR(0xb6, struct drm_mode_get_plane)
#define DRM_IOCTL_MODE_SETPLANE DRM_IOWR(0xb7, struct drm_mode_set_plane)
#define DRM_IOCTL_MODE_ADDFB2 DRM_IOWR(0xb8, struct drm_mode_fb_cmd2)
#define DRM_IOCTL_MODE_GETFB2 DRM_IOWR(0xce, struct drm_mode_fb_cmd2)
#define DRM_IOCTL_MODE_CLOSEFB DRM_IOWR(0xd0, struct drm_mode_closefb)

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

static int activate_vt_from_drm_fd_out(int drm_fd, unsigned long *vt_out)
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
    if (written == (ssize_t)sizeof cmd) {
        if (vt_out)
            *vt_out = vt;
        return 0;
    }
    return -1;
}

static int activate_vt_from_drm_fd(int drm_fd)
{
    return activate_vt_from_drm_fd_out(drm_fd, NULL);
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

static int find_first_output(int drm_fd, const struct drm_mode_card_res *res,
                             const uint32_t *conns, const uint32_t *crtcs,
                             uint32_t *conn_out, uint32_t *crtc_out, uint32_t *crtc_idx_out,
                             struct drm_mode_modeinfo *mode_out)
{
    uint32_t nconns = res->count_connectors > MAX_CONNECTORS ? MAX_CONNECTORS : res->count_connectors;
    uint32_t ncrtcs = res->count_crtcs > MAX_CONNECTORS ? MAX_CONNECTORS : res->count_crtcs;
    for (uint32_t i = 0; i < nconns; i++) {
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
        struct drm_mode_get_encoder enc;
        memset(&enc, 0, sizeof enc);
        enc.encoder_id = c_encs[0];
        if (ioctl(drm_fd, DRM_IOCTL_MODE_GETENCODER, &enc) < 0)
            continue;
        for (uint32_t c = 0; c < ncrtcs; c++) {
            if (enc.possible_crtcs & (1U << c)) {
                *conn_out = conns[i];
                *crtc_out = crtcs[c];
                *crtc_idx_out = c;
                *mode_out = modes[0];
                return 0;
            }
        }
    }
    return -1;
}

static int query_planes(int drm_fd, uint32_t *planes_out, uint32_t *count_out)
{
    struct drm_mode_get_plane_res pres;
    memset(&pres, 0, sizeof pres);
    pres.plane_id_ptr = (uintptr_t)planes_out;
    pres.count_planes = MAX_PLANES;
    if (ioctl(drm_fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pres) < 0)
        return -1;
    uint32_t n = pres.count_planes > MAX_PLANES ? MAX_PLANES : pres.count_planes;
    *count_out = n;
    return 0;
}

static int query_plane_state(int drm_fd, uint32_t plane_id,
                             uint32_t *crtc_out, uint32_t *fb_out, uint32_t *possible_out)
{
    uint32_t fmts[16];
    struct drm_mode_get_plane gp;
    memset(&gp, 0, sizeof gp);
    gp.plane_id = plane_id;
    gp.count_format_types = 16;
    gp.format_type_ptr = (uintptr_t)fmts;
    if (ioctl(drm_fd, DRM_IOCTL_MODE_GETPLANE, &gp) < 0)
        return -1;
    if (crtc_out)
        *crtc_out = gp.crtc_id;
    if (fb_out)
        *fb_out = gp.fb_id;
    if (possible_out)
        *possible_out = gp.possible_crtcs;
    return 0;
}

static int wait_for_file(const char *path)
{
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 50000000L};
    for (uint32_t i = 0; i < MAX_WAIT_POLLS; i++) {
        if (access(path, F_OK) == 0)
            return 0;
        nanosleep(&ts, NULL);
    }
    return -1;
}

static int create_dumb_only(int drm_fd, uint32_t width, uint32_t height,
                            uint32_t *handle_out, uint32_t *pitch_out, uint64_t *size_out)
{
    struct drm_mode_create_dumb dumb;
    memset(&dumb, 0, sizeof dumb);
    dumb.width = width;
    dumb.height = height;
    dumb.bpp = 32;
    if (ioctl(drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) < 0)
        return -1;
    *handle_out = dumb.handle;
    if (pitch_out)
        *pitch_out = dumb.pitch;
    if (size_out)
        *size_out = dumb.size;
    return 0;
}

static int add_fb_for_dumb(int drm_fd, uint32_t width, uint32_t height,
                           uint32_t pitch, uint32_t handle, uint32_t *fb_out)
{
    struct drm_mode_fb_cmd fb;
    memset(&fb, 0, sizeof fb);
    fb.width = width;
    fb.height = height;
    fb.pitch = pitch;
    fb.bpp = 32;
    fb.depth = 24;
    fb.handle = handle;
    if (ioctl(drm_fd, DRM_IOCTL_MODE_ADDFB, &fb) < 0)
        return -1;
    *fb_out = fb.fb_id;
    return 0;
}

static int run_plane_release(int drm_fd, const struct drm_mode_card_res *res,
                             const uint32_t *conns, const uint32_t *crtcs,
                             uint32_t req_w, uint32_t req_h,
                             const char *wait_file, int run_churn)
{
    unsigned long vt = 0;
    if (activate_vt_from_drm_fd_out(drm_fd, &vt) < 0) {
        printf(TAG ": FAIL activate-vt: %s\n", strerror(errno));
        return 1;
    }
    uint32_t conn_id = 0, crtc_id = 0, crtc_idx = 0;
    struct drm_mode_modeinfo mode;
    memset(&mode, 0, sizeof mode);
    if (find_first_output(drm_fd, res, conns, crtcs, &conn_id, &crtc_id, &crtc_idx, &mode) < 0) {
        printf(TAG ": FAIL plane-release-output: no connected output\n");
        return 1;
    }
    uint32_t planes[MAX_PLANES];
    uint32_t nplanes = 0;
    if (query_planes(drm_fd, planes, &nplanes) < 0) {
        printf(TAG ": FAIL get-plane-res: %s\n", strerror(errno));
        return 1;
    }
    uint32_t primary_plane = 0;
    for (uint32_t i = 0; i < nplanes; i++) {
        uint32_t possible = 0;
        if (query_plane_state(drm_fd, planes[i], NULL, NULL, &possible) == 0 &&
            (possible & (1U << crtc_idx))) {
            primary_plane = planes[i];
            break;
        }
    }
    if (primary_plane == 0) {
        printf(TAG ": FAIL primary-plane: not found for crtc_idx=%u\n", crtc_idx);
        return 1;
    }

    uint32_t w = req_w > 0U ? req_w : (uint32_t)mode.hdisplay;
    uint32_t h = req_h > 0U ? req_h : (uint32_t)mode.vdisplay;
    printf("PLANE_RELEASE_READY vt=%lu conn=%u crtc=%u primary_plane=%u buf=%ux%u\n",
           vt, conn_id, crtc_id, primary_plane, w, h);

    if (wait_file && wait_for_file(wait_file) < 0) {
        printf(TAG ": FAIL wait-file: timeout waiting for %s\n", wait_file);
        return 1;
    }

    uint32_t h1 = 0, p1 = 0, fb1 = 0;
    uint64_t s1 = 0;
    int got_h1 = 0;
    struct timespec retry_ts = {.tv_sec = 0, .tv_nsec = 50000000L};
    for (uint32_t attempt = 0; attempt < MAX_DUMB_RETRY_POLLS; attempt++) {
        if (create_dumb_only(drm_fd, w, h, &h1, &p1, &s1) == 0) {
            got_h1 = 1;
            break;
        }
        if (errno != ENOMEM)
            break;
        nanosleep(&retry_ts, NULL);
    }
    if (!got_h1) {
        printf(TAG ": FAIL create-dumb1: %s\n", strerror(errno));
        return 1;
    }
    if (add_fb_for_dumb(drm_fd, w, h, p1, h1, &fb1) < 0) {
        printf(TAG ": FAIL add-fb1: %s\n", strerror(errno));
        destroy_dumb_fb(drm_fd, h1, 0);
        return 1;
    }

    uint32_t h2 = 0, p2 = 0;
    uint64_t s2 = 0;
    if (create_dumb_only(drm_fd, w, h, &h2, &p2, &s2) < 0) {
        printf(TAG ": FAIL create-dumb2: %s\n", strerror(errno));
        destroy_dumb_fb(drm_fd, h1, fb1);
        return 1;
    }
    printf("PLANE_RELEASE_ALLOC h1=%u fb1=%u size1=%llu h2=%u size2=%llu\n",
           h1, fb1, (unsigned long long)s1, h2, (unsigned long long)s2);

    int failures = 0;

    struct drm_mode_crtc sc;
    memset(&sc, 0, sizeof sc);
    sc.set_connectors_ptr = (uintptr_t)&conn_id;
    sc.count_connectors = 1;
    sc.crtc_id = crtc_id;
    sc.fb_id = fb1;
    sc.mode_valid = 1;
    sc.mode = mode;
    if (ioctl(drm_fd, DRM_IOCTL_MODE_SETCRTC, &sc) < 0) {
        printf(TAG ": FAIL setcrtc-fb1: %s\n", strerror(errno));
        destroy_dumb_fb(drm_fd, h2, 0);
        destroy_dumb_fb(drm_fd, h1, fb1);
        return 1;
    }

    sc.fb_id = 0;
    if (ioctl(drm_fd, DRM_IOCTL_MODE_SETCRTC, &sc) < 0) {
        printf(TAG ": FAIL setcrtc-clear: %s\n", strerror(errno));
        destroy_dumb_fb(drm_fd, h2, 0);
        destroy_dumb_fb(drm_fd, h1, fb1);
        return 1;
    }
    destroy_dumb_fb(drm_fd, h1, fb1);
    h1 = 0;
    fb1 = 0;

    struct drm_mode_crtc gc;
    memset(&gc, 0, sizeof gc);
    gc.crtc_id = crtc_id;
    uint32_t gc_fb = 999999U;
    if (ioctl(drm_fd, DRM_IOCTL_MODE_GETCRTC, &gc) == 0)
        gc_fb = gc.fb_id;
    uint32_t gp_crtc = 999999U, gp_fb = 999999U;
    query_plane_state(drm_fd, primary_plane, &gp_crtc, &gp_fb, NULL);

    uint32_t h3 = 0, p3 = 0;
    int dumb3_ok = 0;
    int dumb3_err = 0;
    if (create_dumb_only(drm_fd, w, h, &h3, &p3, NULL) == 0) {
        dumb3_ok = 1;
    } else {
        dumb3_err = errno;
    }
    printf("PLANE_RELEASE_SETCRTC getcrtc_fb=%u getplane_fb=%u dumb3_ok=%d dumb3_errno=%d\n",
           gc_fb, gp_fb, dumb3_ok, dumb3_err);
    if (gc_fb != 0 || gp_fb != 0 || !dumb3_ok)
        failures++;

    uint32_t sp_h = dumb3_ok ? h3 : h2;
    uint32_t sp_p = dumb3_ok ? p3 : p2;
    uint32_t sp_fb = 0;
    int sp_ok = 0;
    int sp_err = 0;
    uint32_t sp_gc_fb = 999999U, sp_gp_fb = 999999U;
    if (add_fb_for_dumb(drm_fd, w, h, sp_p, sp_h, &sp_fb) == 0) {
        sc.fb_id = sp_fb;
        if (ioctl(drm_fd, DRM_IOCTL_MODE_SETCRTC, &sc) == 0) {
            struct drm_mode_set_plane sp;
            memset(&sp, 0, sizeof sp);
            sp.plane_id = primary_plane;
            sp.crtc_id = crtc_id;
            sp.fb_id = 0;
            if (ioctl(drm_fd, DRM_IOCTL_MODE_SETPLANE, &sp) == 0) {
                destroy_dumb_fb(drm_fd, sp_h, sp_fb);
                if (dumb3_ok)
                    h3 = 0;
                else
                    h2 = 0;
                memset(&gc, 0, sizeof gc);
                gc.crtc_id = crtc_id;
                if (ioctl(drm_fd, DRM_IOCTL_MODE_GETCRTC, &gc) == 0)
                    sp_gc_fb = gc.fb_id;
                query_plane_state(drm_fd, primary_plane, NULL, &sp_gp_fb, NULL);
                uint32_t h4 = 0, p4 = 0;
                if (create_dumb_only(drm_fd, w, h, &h4, &p4, NULL) == 0) {
                    sp_ok = 1;
                    destroy_dumb_fb(drm_fd, h4, 0);
                } else {
                    sp_err = errno;
                }
            } else {
                sp_err = errno;
                destroy_dumb_fb(drm_fd, 0, sp_fb);
            }
        } else {
            sp_err = errno;
            destroy_dumb_fb(drm_fd, 0, sp_fb);
        }
    } else {
        sp_err = errno;
    }
    printf("PLANE_RELEASE_SETPLANE getcrtc_fb=%u getplane_fb=%u dumb4_ok=%d dumb4_errno=%d\n",
           sp_gc_fb, sp_gp_fb, sp_ok, sp_err);
    if (sp_gc_fb != 0 || sp_gp_fb != 0 || !sp_ok)
        failures++;

    if (run_churn && h2 != 0) {
        uint32_t ok_iters = 0;
        int first_err = 0;
        for (uint32_t i = 0; i < MAX_CHURN_ITERS; i++) {
            uint32_t th = 0;
            if (create_dumb_only(drm_fd, w, h, &th, NULL, NULL) == 0) {
                ok_iters++;
                destroy_dumb_fb(drm_fd, th, 0);
            } else {
                if (first_err == 0)
                    first_err = errno;
                break;
            }
        }
        printf("PLANE_RELEASE_CHURN ok=%u/%u first_errno=%d\n",
               ok_iters, MAX_CHURN_ITERS, first_err);
        if (ok_iters != MAX_CHURN_ITERS)
            failures++;
    }

    destroy_dumb_fb(drm_fd, h3, 0);
    destroy_dumb_fb(drm_fd, h2, 0);
    return failures == 0 ? 0 : 1;
}

static int run_cursor_vt_leak(int drm_fd, const struct drm_mode_card_res *res,
                              const uint32_t *conns, const uint32_t *crtcs,
                              const char *check_file)
{
    unsigned long vt = 0;
    if (activate_vt_from_drm_fd_out(drm_fd, &vt) < 0) {
        printf(TAG ": FAIL activate-vt: %s\n", strerror(errno));
        return 1;
    }
    uint32_t conn_id = 0, crtc_id = 0, crtc_idx = 0;
    struct drm_mode_modeinfo mode;
    memset(&mode, 0, sizeof mode);
    if (find_first_output(drm_fd, res, conns, crtcs, &conn_id, &crtc_id, &crtc_idx, &mode) < 0) {
        printf(TAG ": FAIL cursor-vt-output: no connected output\n");
        return 1;
    }

    uint32_t primary_planes[MAX_PLANES];
    uint32_t nprimary = 0;
    if (query_planes(drm_fd, primary_planes, &nprimary) < 0) {
        printf(TAG ": FAIL get-primary-planes: %s\n", strerror(errno));
        return 1;
    }
    uint32_t primary_id = 0;
    for (uint32_t i = 0; i < nprimary; i++) {
        uint32_t possible = 0;
        if (query_plane_state(drm_fd, primary_planes[i], NULL, NULL, &possible) == 0 &&
            (possible & (1U << crtc_idx))) {
            primary_id = primary_planes[i];
            break;
        }
    }

    struct drm_set_client_cap cap = {.capability = DRM_CLIENT_CAP_UNIVERSAL_PLANES, .value = 1};
    if (ioctl(drm_fd, DRM_IOCTL_SET_CLIENT_CAP, &cap) < 0) {
        printf(TAG ": FAIL cap-universal-planes: %s\n", strerror(errno));
        return 1;
    }
    cap.capability = DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT;
    cap.value = 1;
    if (ioctl(drm_fd, DRM_IOCTL_SET_CLIENT_CAP, &cap) < 0) {
        printf(TAG ": FAIL cap-cursor-hotspot: %s\n", strerror(errno));
        return 1;
    }

    uint32_t all_planes[MAX_PLANES];
    uint32_t nall = 0;
    if (query_planes(drm_fd, all_planes, &nall) < 0) {
        printf(TAG ": FAIL get-all-planes: %s\n", strerror(errno));
        return 1;
    }
    uint32_t cursor_plane = 0;
    for (uint32_t i = 0; i < nall; i++) {
        if (all_planes[i] == primary_id)
            continue;
        uint32_t possible = 0;
        if (query_plane_state(drm_fd, all_planes[i], NULL, NULL, &possible) == 0 &&
            (possible & (1U << crtc_idx))) {
            cursor_plane = all_planes[i];
            break;
        }
    }
    if (cursor_plane == 0) {
        printf(TAG ": FAIL cursor-plane: not found for crtc_idx=%u\n", crtc_idx);
        return 1;
    }

    uint32_t bg_h = 0, bg_fb = 0;
    if (create_dumb_fb(drm_fd, mode.hdisplay, mode.vdisplay, &bg_h, &bg_fb) < 0) {
        printf(TAG ": FAIL create-bg-fb: %s\n", strerror(errno));
        return 1;
    }
    struct drm_mode_crtc sc;
    memset(&sc, 0, sizeof sc);
    sc.set_connectors_ptr = (uintptr_t)&conn_id;
    sc.count_connectors = 1;
    sc.crtc_id = crtc_id;
    sc.fb_id = bg_fb;
    sc.mode_valid = 1;
    sc.mode = mode;
    if (ioctl(drm_fd, DRM_IOCTL_MODE_SETCRTC, &sc) < 0) {
        printf(TAG ": FAIL setcrtc-bg: %s\n", strerror(errno));
        destroy_dumb_fb(drm_fd, bg_h, bg_fb);
        return 1;
    }

    uint32_t cur_h = 0, cur_pitch = 0;
    uint64_t cur_size = 0;
    if (create_dumb_only(drm_fd, CURSOR_SIZE_PX, CURSOR_SIZE_PX, &cur_h, &cur_pitch, &cur_size) < 0) {
        printf(TAG ": FAIL create-cursor-dumb: %s\n", strerror(errno));
        destroy_dumb_fb(drm_fd, bg_h, bg_fb);
        return 1;
    }
    struct drm_mode_map_dumb md;
    memset(&md, 0, sizeof md);
    md.handle = cur_h;
    if (ioctl(drm_fd, DRM_IOCTL_MODE_MAP_DUMB, &md) < 0) {
        printf(TAG ": FAIL map-cursor-dumb: %s\n", strerror(errno));
        destroy_dumb_fb(drm_fd, cur_h, 0);
        destroy_dumb_fb(drm_fd, bg_h, bg_fb);
        return 1;
    }
    void *cur_map = mmap(NULL, (size_t)cur_size, PROT_READ | PROT_WRITE, MAP_SHARED, drm_fd, (off_t)md.offset);
    if (cur_map == MAP_FAILED) {
        printf(TAG ": FAIL mmap-cursor: %s\n", strerror(errno));
        destroy_dumb_fb(drm_fd, cur_h, 0);
        destroy_dumb_fb(drm_fd, bg_h, bg_fb);
        return 1;
    }
    uint32_t *px = (uint32_t *)cur_map;
    size_t n_px = (size_t)cur_size / 4U;
    for (size_t i = 0; i < n_px; i++)
        px[i] = CURSOR_MAGENTA_ARGB;
    munmap(cur_map, (size_t)cur_size);

    struct drm_mode_cursor cur;
    memset(&cur, 0, sizeof cur);
    cur.flags = DRM_MODE_CURSOR_BO | DRM_MODE_CURSOR_MOVE;
    cur.crtc_id = crtc_id;
    cur.x = CURSOR_POS_X;
    cur.y = CURSOR_POS_Y;
    cur.width = CURSOR_SIZE_PX;
    cur.height = CURSOR_SIZE_PX;
    cur.handle = cur_h;
    if (ioctl(drm_fd, DRM_IOCTL_MODE_CURSOR, &cur) < 0) {
        printf(TAG ": FAIL set-cursor: %s\n", strerror(errno));
        destroy_dumb_fb(drm_fd, cur_h, 0);
        destroy_dumb_fb(drm_fd, bg_h, bg_fb);
        return 1;
    }

    uint32_t vt3_crtc = 0, vt3_fb = 0;
    query_plane_state(drm_fd, cursor_plane, &vt3_crtc, &vt3_fb, NULL);
    printf("CURSOR_VT3 vt=%lu plane=%u crtc=%u fb=%u pos=(%d,%d)\n",
           vt, cursor_plane, vt3_crtc, vt3_fb, CURSOR_POS_X, CURSOR_POS_Y);
    printf("CURSOR_READY_VT3\n");

    const char *path = check_file ? check_file : "/tmp/cursor-vt-check";
    if (wait_for_file(path) < 0) {
        printf(TAG ": FAIL wait-cursor-check: timeout waiting for %s\n", path);
        destroy_dumb_fb(drm_fd, cur_h, 0);
        destroy_dumb_fb(drm_fd, bg_h, bg_fb);
        return 1;
    }

    uint32_t vt2_crtc = 999999U, vt2_fb = 999999U;
    query_plane_state(drm_fd, cursor_plane, &vt2_crtc, &vt2_fb, NULL);
    printf("CURSOR_VT2 plane=%u crtc=%u fb=%u\n", cursor_plane, vt2_crtc, vt2_fb);

    if (wait_for_file("/tmp/cursor-vt-restore") < 0) {
        printf(TAG ": FAIL wait-cursor-restore: timeout waiting for /tmp/cursor-vt-restore\n");
        destroy_dumb_fb(drm_fd, cur_h, 0);
        destroy_dumb_fb(drm_fd, bg_h, bg_fb);
        return 1;
    }

    uint32_t vt4_crtc = 999999U, vt4_fb = 999999U;
    query_plane_state(drm_fd, cursor_plane, &vt4_crtc, &vt4_fb, NULL);
    printf("CURSOR_VT4_RESTORED plane=%u crtc=%u fb=%u\n", cursor_plane, vt4_crtc, vt4_fb);

    destroy_dumb_fb(drm_fd, cur_h, 0);
    destroy_dumb_fb(drm_fd, bg_h, bg_fb);
    return (vt3_crtc == crtc_id && vt3_fb != 0 && vt2_crtc == 0 && vt2_fb == 0 &&
            vt4_crtc == crtc_id && vt4_fb == vt3_fb) ? 0 : 1;
}

static int run_new_vt_planes(int drm_a, const struct drm_mode_card_res *res,
                             const uint32_t *conns, const uint32_t *crtcs)
{
    unsigned long vt_a = 0;
    if (activate_vt_from_drm_fd_out(drm_a, &vt_a) < 0) {
        printf(TAG ": FAIL activate-vt-a: %s\n", strerror(errno));
        return 1;
    }
    uint32_t conn_id = 0, crtc_id = 0, crtc_idx = 0;
    struct drm_mode_modeinfo mode;
    memset(&mode, 0, sizeof mode);
    if (find_first_output(drm_a, res, conns, crtcs, &conn_id, &crtc_id, &crtc_idx, &mode) < 0) {
        printf(TAG ": FAIL new-vt-output: no connected output\n");
        return 1;
    }
    uint32_t planes[MAX_PLANES];
    uint32_t nplanes = 0;
    if (query_planes(drm_a, planes, &nplanes) < 0) {
        printf(TAG ": FAIL get-plane-res: %s\n", strerror(errno));
        return 1;
    }
    uint32_t primary_plane = 0;
    for (uint32_t i = 0; i < nplanes; i++) {
        uint32_t possible = 0;
        if (query_plane_state(drm_a, planes[i], NULL, NULL, &possible) == 0 &&
            (possible & (1U << crtc_idx))) {
            primary_plane = planes[i];
            break;
        }
    }
    if (primary_plane == 0) {
        printf(TAG ": FAIL primary-plane: not found\n");
        return 1;
    }

    uint32_t h_a = 0, p_a = 0, fb_a = 0;
    uint64_t s_a = 0;
    if (create_dumb_only(drm_a, mode.hdisplay, mode.vdisplay, &h_a, &p_a, &s_a) < 0) {
        printf(TAG ": FAIL create-dumb-a: %s\n", strerror(errno));
        return 1;
    }
    if (add_fb_for_dumb(drm_a, mode.hdisplay, mode.vdisplay, p_a, h_a, &fb_a) < 0) {
        printf(TAG ": FAIL add-fb-a: %s\n", strerror(errno));
        destroy_dumb_fb(drm_a, h_a, 0);
        return 1;
    }
    struct drm_mode_crtc sc;
    memset(&sc, 0, sizeof sc);
    sc.set_connectors_ptr = (uintptr_t)&conn_id;
    sc.count_connectors = 1;
    sc.crtc_id = crtc_id;
    sc.fb_id = fb_a;
    sc.mode_valid = 1;
    sc.mode = mode;
    if (ioctl(drm_a, DRM_IOCTL_MODE_SETCRTC, &sc) < 0) {
        printf(TAG ": FAIL setcrtc-a: %s\n", strerror(errno));
        destroy_dumb_fb(drm_a, h_a, fb_a);
        return 1;
    }

    struct drm_mode_crtc gc;
    memset(&gc, 0, sizeof gc);
    gc.crtc_id = crtc_id;
    uint32_t a_gc = 999999U, a_gp = 999999U;
    if (ioctl(drm_a, DRM_IOCTL_MODE_GETCRTC, &gc) == 0)
        a_gc = gc.fb_id;
    query_plane_state(drm_a, primary_plane, NULL, &a_gp, NULL);
    printf("NEW_VT_A vt=%lu crtc=%u plane=%u fb_a=%u getcrtc=%u getplane=%u\n",
           vt_a, crtc_id, primary_plane, fb_a, a_gc, a_gp);

    int input_b = open("/scheme/input/consumer", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (input_b < 0) {
        printf(TAG ": FAIL open-consumer-b: %s\n", strerror(errno));
        destroy_dumb_fb(drm_a, h_a, fb_a);
        return 1;
    }
    int drm_b = openat(input_b, "display", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (drm_b < 0) {
        printf(TAG ": FAIL open-display-b: %s\n", strerror(errno));
        close(input_b);
        destroy_dumb_fb(drm_a, h_a, fb_a);
        return 1;
    }
    unsigned long vt_b = 0;
    if (activate_vt_from_drm_fd_out(drm_b, &vt_b) < 0) {
        printf(TAG ": FAIL activate-vt-b: %s\n", strerror(errno));
        close(drm_b);
        close(input_b);
        destroy_dumb_fb(drm_a, h_a, fb_a);
        return 1;
    }
    struct timespec settle_ts = {.tv_sec = 0, .tv_nsec = 300000000L};
    nanosleep(&settle_ts, NULL);

    memset(&gc, 0, sizeof gc);
    gc.crtc_id = crtc_id;
    uint32_t b_gc = 999999U, b_gp = 999999U;
    if (ioctl(drm_b, DRM_IOCTL_MODE_GETCRTC, &gc) == 0)
        b_gc = gc.fb_id;
    query_plane_state(drm_b, primary_plane, NULL, &b_gp, NULL);
    printf("NEW_VT_B vt=%lu getcrtc=%u getplane=%u\n", vt_b, b_gc, b_gp);

    if (activate_vt_from_drm_fd(drm_a) < 0) {
        printf(TAG ": FAIL activate-vt-a-back: %s\n", strerror(errno));
        close(drm_b);
        close(input_b);
        destroy_dumb_fb(drm_a, h_a, fb_a);
        return 1;
    }
    nanosleep(&settle_ts, NULL);

    memset(&gc, 0, sizeof gc);
    gc.crtc_id = crtc_id;
    uint32_t ab_gc = 999999U, ab_gp = 999999U;
    if (ioctl(drm_a, DRM_IOCTL_MODE_GETCRTC, &gc) == 0)
        ab_gc = gc.fb_id;
    query_plane_state(drm_a, primary_plane, NULL, &ab_gp, NULL);
    printf("NEW_VT_A_BACK getcrtc=%u getplane=%u\n", ab_gc, ab_gp);

    close(drm_b);
    close(input_b);
    destroy_dumb_fb(drm_a, h_a, fb_a);
    return (a_gc == fb_a && a_gp == fb_a && b_gc == 0 && b_gp == 0 &&
            ab_gc == fb_a && ab_gp == fb_a) ? 0 : 1;
}

static int run_closefb_alloc(int drm_a, const struct drm_mode_card_res *res,
                             const uint32_t *conns, const uint32_t *crtcs,
                             uint32_t req_w, uint32_t req_h, const char *wait_file)
{
    unsigned long vt_a = 0;
    if (activate_vt_from_drm_fd_out(drm_a, &vt_a) < 0) {
        printf(TAG ": FAIL activate-vt-a: %s\n", strerror(errno));
        return 1;
    }
    uint32_t conn_id = 0, crtc_id = 0, crtc_idx = 0;
    struct drm_mode_modeinfo mode;
    memset(&mode, 0, sizeof mode);
    if (find_first_output(drm_a, res, conns, crtcs, &conn_id, &crtc_id, &crtc_idx, &mode) < 0) {
        printf(TAG ": FAIL closefb-output: no connected output\n");
        return 1;
    }
    uint32_t w = req_w > 0U ? req_w : 6400U;
    uint32_t h = req_h > 0U ? req_h : 4096U;
    printf("CLOSEFB_ALLOC_READY vt=%lu crtc=%u buf=%ux%u\n", vt_a, crtc_id, w, h);

    if (wait_file && wait_for_file(wait_file) < 0) {
        printf(TAG ": FAIL wait-file: %s\n", wait_file);
        return 1;
    }

    uint32_t h1 = 0, p1 = 0, fb1 = 0;
    uint64_t s1 = 0;
    if (create_dumb_only(drm_a, w, h, &h1, &p1, &s1) < 0) {
        printf(TAG ": FAIL create-dumb1: %s\n", strerror(errno));
        return 1;
    }
    if (add_fb_for_dumb(drm_a, w, h, p1, h1, &fb1) < 0) {
        printf(TAG ": FAIL add-fb1: %s\n", strerror(errno));
        destroy_dumb_fb(drm_a, h1, 0);
        return 1;
    }
    uint32_t h2 = 0, p2 = 0;
    uint64_t s2 = 0;
    if (create_dumb_only(drm_a, w, h, &h2, &p2, &s2) < 0) {
        printf(TAG ": FAIL create-dumb2: %s\n", strerror(errno));
        destroy_dumb_fb(drm_a, h1, fb1);
        return 1;
    }

    struct drm_mode_crtc sc;
    memset(&sc, 0, sizeof sc);
    sc.set_connectors_ptr = (uintptr_t)&conn_id;
    sc.count_connectors = 1;
    sc.crtc_id = crtc_id;
    sc.fb_id = fb1;
    sc.mode_valid = 1;
    sc.mode = mode;
    if (ioctl(drm_a, DRM_IOCTL_MODE_SETCRTC, &sc) < 0) {
        printf(TAG ": FAIL setcrtc-fb1: %s\n", strerror(errno));
        destroy_dumb_fb(drm_a, h2, 0);
        destroy_dumb_fb(drm_a, h1, fb1);
        return 1;
    }

    int input_b = open("/scheme/input/consumer", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    int drm_b = input_b >= 0 ? openat(input_b, "display", O_RDWR | O_NONBLOCK | O_CLOEXEC) : -1;
    if (input_b < 0 || drm_b < 0) {
        printf(TAG ": FAIL open-vt-b: %s\n", strerror(errno));
        if (drm_b >= 0)
            close(drm_b);
        if (input_b >= 0)
            close(input_b);
        destroy_dumb_fb(drm_a, h2, 0);
        destroy_dumb_fb(drm_a, h1, fb1);
        return 1;
    }

    sc.fb_id = 0;
    if (ioctl(drm_a, DRM_IOCTL_MODE_SETCRTC, &sc) < 0) {
        printf(TAG ": FAIL setcrtc-clear: %s\n", strerror(errno));
        close(drm_b);
        close(input_b);
        destroy_dumb_fb(drm_a, h2, 0);
        destroy_dumb_fb(drm_a, h1, fb1);
        return 1;
    }

    struct drm_mode_closefb cfb = {.fb_id = fb1, .pad = 0};
    int closefb_rc = ioctl(drm_a, DRM_IOCTL_MODE_CLOSEFB, &cfb);
    int closefb_err = closefb_rc < 0 ? errno : 0;
    destroy_dumb_fb(drm_a, h1, 0);

    uint32_t h3 = 0;
    int dumb3_ok = 0;
    int dumb3_err = 0;
    if (create_dumb_only(drm_a, w, h, &h3, NULL, NULL) == 0) {
        dumb3_ok = 1;
        destroy_dumb_fb(drm_a, h3, 0);
    } else {
        dumb3_err = errno;
    }
    printf("CLOSEFB_ALLOC_RESULT fb1=%u size1=%llu size2=%llu closefb_rc=%d closefb_errno=%d dumb3_ok=%d dumb3_errno=%d\n",
           fb1, (unsigned long long)s1, (unsigned long long)s2,
           closefb_rc, closefb_err, dumb3_ok, dumb3_err);

    close(drm_b);
    close(input_b);
    destroy_dumb_fb(drm_a, h2, 0);
    return (closefb_rc == 0 && dumb3_ok == 1) ? 0 : 1;
}

static int map_dumb_buffer(int drm_fd, uint32_t handle, uint64_t size, uint64_t *out_off, uint32_t **out_ptr)
{
    struct drm_mode_map_dumb map_req;
    memset(&map_req, 0, sizeof map_req);
    map_req.handle = handle;
    if (ioctl(drm_fd, DRM_IOCTL_MODE_MAP_DUMB, &map_req) < 0)
        return -errno;
    void *p = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, drm_fd, (off_t)map_req.offset);
    if (p == MAP_FAILED)
        return -errno;
    if (out_off)
        *out_off = map_req.offset;
    *out_ptr = (uint32_t *)p;
    return 0;
}

static int close_dumb_handle(int drm_fd, uint32_t handle, int use_gem_close)
{
    if (use_gem_close) {
        struct drm_gem_close req;
        memset(&req, 0, sizeof req);
        req.handle = handle;
        return ioctl(drm_fd, DRM_IOCTL_GEM_CLOSE, &req);
    }
    struct drm_mode_destroy_dumb req;
    memset(&req, 0, sizeof req);
    req.handle = handle;
    return ioctl(drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &req);
}

static int run_split_munmap_small(int drm_fd, int use_gem_close)
{
    uint32_t h = 0;
    uint64_t sz = 0;
    uint64_t off = 0;
    uint32_t *p = NULL;
    if (create_dumb_only(drm_fd, 64U, 48U, &h, NULL, &sz) < 0 || sz != 12288ULL)
        return 1;
    if (map_dumb_buffer(drm_fd, h, sz, &off, &p) < 0) {
        destroy_dumb_fb(drm_fd, h, 0);
        return 1;
    }
    p[0] = 0x10101010u;
    p[1024] = 0x20202020u;
    p[2048] = 0x30303030u;
    if (close_dumb_handle(drm_fd, h, use_gem_close) < 0) {
        munmap(p, (size_t)sz);
        return 1;
    }
    if (munmap((uint8_t *)p + 4096U, 4096U) != 0)
        return 1;
    if (p[0] != 0x10101010u || p[2048] != 0x30303030u)
        return 1;
    void *remap = mmap(NULL, 4096U, PROT_READ | PROT_WRITE, MAP_SHARED, drm_fd, (off_t)off);
    int remap_ok = (remap == MAP_FAILED && errno == ENOENT);
    if (remap != MAP_FAILED)
        munmap(remap, 4096U);
    if (munmap((uint8_t *)p, 4096U) != 0)
        return 1;
    if (p[2048] != 0x30303030u)
        return 1;
    if (munmap((uint8_t *)p + 8192U, 4096U) != 0)
        return 1;
    return remap_ok ? 0 : 1;
}

static int run_dumb_map_lifetime(int drm_fd, uint32_t req_w, uint32_t req_h)
{
    int split_destroy_ok = (run_split_munmap_small(drm_fd, 0) == 0);
    int split_gem_ok = (run_split_munmap_small(drm_fd, 1) == 0);

    if (req_w > 0U && req_h > 0U) {
        uint32_t h1 = 0, h2 = 0, h3 = 0;
        uint64_t s1 = 0, s2 = 0, off1 = 0;
        uint32_t *p1 = NULL, *p2 = NULL;

        if (create_dumb_only(drm_fd, req_w, req_h, &h1, NULL, &s1) < 0 ||
            map_dumb_buffer(drm_fd, h1, s1, NULL, &p1) < 0) {
            if (h1) destroy_dumb_fb(drm_fd, h1, 0);
            return 1;
        }
        p1[0] = 0x11111111u;
        p1[(size_t)(s1 / 4U) - 1U] = 0x22222222u;
        if (create_dumb_only(drm_fd, req_w, req_h, &h2, NULL, &s2) < 0 ||
            map_dumb_buffer(drm_fd, h2, s2, NULL, &p2) < 0) {
            munmap(p1, (size_t)s1);
            destroy_dumb_fb(drm_fd, h1, 0);
            if (h2) destroy_dumb_fb(drm_fd, h2, 0);
            return 1;
        }
        p2[0] = 0x33333333u;
        munmap(p1, (size_t)s1);
        munmap(p2, (size_t)s2);
        destroy_dumb_fb(drm_fd, h1, 0);
        destroy_dumb_fb(drm_fd, h2, 0);
        int unmap_then_destroy_ok = 0;
        if (create_dumb_only(drm_fd, req_w, req_h, &h3, NULL, NULL) == 0) {
            unmap_then_destroy_ok = 1;
            destroy_dumb_fb(drm_fd, h3, 0);
        }

        h1 = h2 = h3 = 0;
        p1 = p2 = NULL;
        if (create_dumb_only(drm_fd, req_w, req_h, &h1, NULL, &s1) < 0 ||
            map_dumb_buffer(drm_fd, h1, s1, &off1, &p1) < 0)
            return 1;
        if (create_dumb_only(drm_fd, req_w, req_h, &h2, NULL, &s2) < 0 ||
            map_dumb_buffer(drm_fd, h2, s2, NULL, &p2) < 0) {
            munmap(p1, (size_t)s1);
            destroy_dumb_fb(drm_fd, h1, 0);
            return 1;
        }
        p1[0] = 0xaaaa0001u;
        p2[0] = 0xbbbb0002u;
        if (close_dumb_handle(drm_fd, h1, 0) < 0 || close_dumb_handle(drm_fd, h2, 0) < 0) {
            munmap(p1, (size_t)s1);
            munmap(p2, (size_t)s2);
            return 1;
        }
        void *remap = mmap(NULL, 4096U, PROT_READ | PROT_WRITE, MAP_SHARED, drm_fd, (off_t)off1);
        int remap_closed_enoent = (remap == MAP_FAILED && errno == ENOENT);
        if (remap != MAP_FAILED)
            munmap(remap, 4096U);
        int double_destroy_enoent = (close_dumb_handle(drm_fd, h1, 0) < 0 && errno == ENOENT);

        int third_while_mapped_enomem = (create_dumb_only(drm_fd, req_w, req_h, &h3, NULL, NULL) < 0 && errno == ENOMEM);
        if (h3) {
            destroy_dumb_fb(drm_fd, h3, 0);
            h3 = 0;
        }

        size_t chunk = ((size_t)s1 / 3U) & ~(size_t)4095U;
        size_t tail = (size_t)s1 - chunk * 2U;
        int mid_unmap_ok = (munmap((uint8_t *)p1 + chunk, chunk) == 0);
        int third_after_mid_enomem = (create_dumb_only(drm_fd, req_w, req_h, &h3, NULL, NULL) < 0 && errno == ENOMEM);
        if (h3) {
            destroy_dumb_fb(drm_fd, h3, 0);
            h3 = 0;
        }
        int first_unmap_ok = (munmap((uint8_t *)p1, chunk) == 0);
        int third_after_first_enomem = (create_dumb_only(drm_fd, req_w, req_h, &h3, NULL, NULL) < 0 && errno == ENOMEM);
        if (h3) {
            destroy_dumb_fb(drm_fd, h3, 0);
            h3 = 0;
        }
        int last_unmap_ok = (munmap((uint8_t *)p1 + chunk * 2U, tail) == 0);
        int third_after_last_ok = 0;
        if (create_dumb_only(drm_fd, req_w, req_h, &h3, NULL, NULL) == 0) {
            third_after_last_ok = 1;
            destroy_dumb_fb(drm_fd, h3, 0);
        }
        munmap(p2, (size_t)s2);
        int destroy_then_unmap_ok = 0;
        if (create_dumb_only(drm_fd, req_w, req_h, &h3, NULL, NULL) == 0) {
            destroy_then_unmap_ok = 1;
            destroy_dumb_fb(drm_fd, h3, 0);
        }

        printf("DUMB_LIFETIME_VIRTIO unmap_then_destroy=%d destroy_then_unmap=%d remap_closed_enoent=%d "
               "double_destroy_enoent=%d third_while_mapped_enomem=%d split_mid_enomem=%d "
               "split_first_enomem=%d split_last_freed=%d split_small_destroy=%d split_small_gem=%d\n",
               unmap_then_destroy_ok, destroy_then_unmap_ok, remap_closed_enoent,
               double_destroy_enoent, third_while_mapped_enomem,
               (mid_unmap_ok && third_after_mid_enomem) ? 1 : 0,
               (first_unmap_ok && third_after_first_enomem) ? 1 : 0,
               (last_unmap_ok && third_after_last_ok) ? 1 : 0,
               split_destroy_ok, split_gem_ok);
        return (unmap_then_destroy_ok && destroy_then_unmap_ok && remap_closed_enoent &&
                double_destroy_enoent && third_while_mapped_enomem &&
                mid_unmap_ok && third_after_mid_enomem &&
                first_unmap_ok && third_after_first_enomem &&
                last_unmap_ok && third_after_last_ok &&
                split_destroy_ok && split_gem_ok) ? 0 : 1;
    }

    int input_b = open("/scheme/input/consumer", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (input_b < 0)
        return 1;
    int drm_b = openat(input_b, "display", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (drm_b < 0) {
        close(input_b);
        return 1;
    }

    uint32_t h1 = 0;
    uint64_t s1 = 0;
    uint32_t *p1 = NULL;
    if (create_dumb_only(drm_fd, 64U, 64U, &h1, NULL, &s1) < 0 ||
        map_dumb_buffer(drm_fd, h1, s1, NULL, &p1) < 0) {
        if (h1) destroy_dumb_fb(drm_fd, h1, 0);
        close(drm_b);
        close(input_b);
        return 1;
    }
    size_t words = (size_t)(s1 / 4U);
    for (size_t i = 0; i < words; i++)
        p1[i] = 0x11223344u;
    int drc = close_dumb_handle(drm_fd, h1, 0);
    int b_ok = 1;
    for (int k = 0; k < 8; k++) {
        uint32_t hb = 0;
        uint64_t sb = 0;
        uint32_t *pb = NULL;
        if (create_dumb_only(drm_b, 64U, 64U, &hb, NULL, &sb) < 0 ||
            map_dumb_buffer(drm_b, hb, sb, NULL, &pb) < 0) {
            if (hb) destroy_dumb_fb(drm_b, hb, 0);
            b_ok = 0;
            break;
        }
        pb[0] = 0xdead0000u | (uint32_t)k;
        pb[(size_t)(sb / 4U) - 1U] = 0x55667788u;
        munmap(pb, (size_t)sb);
        destroy_dumb_fb(drm_b, hb, 0);
    }
    size_t preserved = 0;
    for (size_t i = 0; i < words; i++) {
        if (p1[i] == 0x11223344u)
            preserved++;
    }
    munmap(p1, (size_t)s1);
    close(drm_b);
    close(input_b);

    printf("DUMB_LIFETIME_VESAD destroy_rc=%d other_allocs_ok=%d preserved=%zu expected=%zu split_small_destroy=%d split_small_gem=%d\n",
           drc, b_ok, preserved, words, split_destroy_ok, split_gem_ok);
    return (drc == 0 && b_ok && preserved == words && split_destroy_ok && split_gem_ok) ? 0 : 1;
}

static int check_ro_dumb_access(
    int fd,
    uint32_t handle,
    uint64_t size,
    volatile uint32_t *owner_ptr,
    uint32_t marker
)
{
    struct drm_mode_map_dumb map;
    memset(&map, 0, sizeof map);
    map.handle = handle;
    if (ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map) < 0)
        return 0;

    void *ro = mmap(NULL, (size_t)size, PROT_READ, MAP_SHARED, fd, (off_t)map.offset);
    if (ro == MAP_FAILED)
        return 0;
    uint32_t ro_px = *(volatile uint32_t *)ro;
    munmap(ro, (size_t)size);
    if (ro_px != marker)
        return 0;

    errno = 0;
    void *rw = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)map.offset);
    int rw_denied = (rw == MAP_FAILED && errno == EACCES);
    if (rw != MAP_FAILED)
        munmap(rw, (size_t)size);

    struct drm_prime_handle reexp;
    memset(&reexp, 0, sizeof reexp);
    reexp.handle = handle;
    reexp.flags = DRM_CLOEXEC | DRM_RDWR;
    reexp.fd = -1;
    errno = 0;
    int reexp_denied = (ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &reexp) < 0 && errno == EACCES);
    if (reexp.fd >= 0)
        close(reexp.fd);

    return (rw_denied && reexp_denied && owner_ptr[0] == marker) ? 1 : 0;
}

static int check_rw_dumb_access(
    int fd,
    uint32_t handle,
    uint64_t size,
    volatile uint32_t *owner_ptr,
    uint32_t initial,
    uint32_t updated
)
{
    struct drm_mode_map_dumb map;
    memset(&map, 0, sizeof map);
    map.handle = handle;
    if (ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map) < 0)
        return 0;

    void *rw = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)map.offset);
    if (rw == MAP_FAILED)
        return 0;
    volatile uint32_t *p = (volatile uint32_t *)rw;
    int read_ok = (p[0] == initial);
    p[0] = updated;
    int write_ok = (owner_ptr[0] == updated);
    munmap(rw, (size_t)size);
    return (read_ok && write_ok) ? 1 : 0;
}

static int run_fb_handle_access(int drm_fd)
{
    char fpath_buf[256];
    ssize_t plen = redox_fpath(drm_fd, fpath_buf, sizeof fpath_buf - 1U);
    if (plen <= 0 || (size_t)plen >= sizeof fpath_buf)
        return 1;
    fpath_buf[plen] = '\0';

    int input_other = open("/scheme/input/consumer", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (input_other < 0)
        return 1;
    int drm_other = openat(input_other, "display", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (drm_other < 0) {
        close(input_other);
        return 1;
    }
    int drm_same = open(fpath_buf, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (drm_same < 0) {
        close(drm_other);
        close(input_other);
        return 1;
    }

    uint32_t h_owner = 0, pitch = 0;
    uint64_t size = 0;
    uint32_t *owner_ptr = NULL;
    if (create_dumb_only(drm_fd, 64U, 64U, &h_owner, &pitch, &size) < 0 ||
        map_dumb_buffer(drm_fd, h_owner, size, NULL, &owner_ptr) < 0) {
        close(drm_same);
        close(drm_other);
        close(input_other);
        return 1;
    }

    const uint32_t marker = 0x11223344U;
    size_t words = (size_t)(size / 4U);
    for (size_t i = 0; i < words; i++)
        owner_ptr[i] = marker;

    struct drm_mode_fb_cmd fb1;
    memset(&fb1, 0, sizeof fb1);
    fb1.width = 64U;
    fb1.height = 64U;
    fb1.pitch = pitch;
    fb1.bpp = 32U;
    fb1.depth = 24U;
    fb1.handle = h_owner;
    if (ioctl(drm_fd, DRM_IOCTL_MODE_ADDFB, &fb1) < 0) {
        munmap(owner_ptr, (size_t)size);
        destroy_dumb_fb(drm_fd, h_owner, 0);
        close(drm_same);
        close(drm_other);
        close(input_other);
        return 1;
    }

    struct drm_mode_fb_cmd2 fb2;
    memset(&fb2, 0, sizeof fb2);
    fb2.width = 64U;
    fb2.height = 64U;
    fb2.pixel_format = DRM_FORMAT_XRGB8888;
    fb2.handles[0] = h_owner;
    fb2.pitches[0] = pitch;
    if (ioctl(drm_fd, DRM_IOCTL_MODE_ADDFB2, &fb2) < 0) {
        munmap(owner_ptr, (size_t)size);
        destroy_dumb_fb(drm_fd, h_owner, fb1.fb_id);
        close(drm_same);
        close(drm_other);
        close(input_other);
        return 1;
    }

    int owner_getfb_ok = 0;
    struct drm_mode_fb_cmd g1;
    memset(&g1, 0, sizeof g1);
    g1.fb_id = fb1.fb_id;
    if (ioctl(drm_fd, DRM_IOCTL_MODE_GETFB, &g1) == 0 && g1.handle != 0U) {
        owner_getfb_ok = check_rw_dumb_access(drm_fd, g1.handle, size, owner_ptr, marker, 0x55667788U);
        close_dumb_handle(drm_fd, g1.handle, 0);
    }

    owner_ptr[0] = marker;
    int owner_getfb2_ok = 0;
    struct drm_mode_fb_cmd2 g2;
    memset(&g2, 0, sizeof g2);
    g2.fb_id = fb2.fb_id;
    if (ioctl(drm_fd, DRM_IOCTL_MODE_GETFB2, &g2) == 0 && g2.handles[0] != 0U) {
        owner_getfb2_ok = check_rw_dumb_access(drm_fd, g2.handles[0], size, owner_ptr, marker, 0x99aabbccU);
        close_dumb_handle(drm_fd, g2.handles[0], 0);
    }

    struct drm_mode_fb_cmd o1;
    memset(&o1, 0, sizeof o1);
    o1.fb_id = fb1.fb_id;
    errno = 0;
    int other_vt_getfb_enoent = (ioctl(drm_other, DRM_IOCTL_MODE_GETFB, &o1) < 0 && errno == ENOENT);

    struct drm_mode_fb_cmd2 o2;
    memset(&o2, 0, sizeof o2);
    o2.fb_id = fb2.fb_id;
    errno = 0;
    int other_vt_getfb2_enoent = (ioctl(drm_other, DRM_IOCTL_MODE_GETFB2, &o2) < 0 && errno == ENOENT);

    struct drm_mode_fb_cmd s1;
    memset(&s1, 0, sizeof s1);
    s1.fb_id = fb1.fb_id;
    errno = 0;
    int same_vt_getfb_enoent = (ioctl(drm_same, DRM_IOCTL_MODE_GETFB, &s1) < 0 && errno == ENOENT);

    struct drm_mode_fb_cmd2 s2;
    memset(&s2, 0, sizeof s2);
    s2.fb_id = fb2.fb_id;
    errno = 0;
    int same_vt_getfb2_enoent = (ioctl(drm_same, DRM_IOCTL_MODE_GETFB2, &s2) < 0 && errno == ENOENT);

    owner_ptr[0] = marker;
    int ro_direct_ok = 0;
    int ro_getfb_ok = 0;
    int ro_getfb2_ok = 0;

    struct drm_prime_handle exp;
    memset(&exp, 0, sizeof exp);
    exp.handle = h_owner;
    exp.flags = DRM_CLOEXEC;
    exp.fd = -1;
    if (ioctl(drm_fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &exp) == 0 && exp.fd >= 0) {
        struct drm_prime_handle imp;
        memset(&imp, 0, sizeof imp);
        imp.fd = exp.fd;
        imp.flags = 0;
        if (ioctl(drm_other, DRM_IOCTL_PRIME_FD_TO_HANDLE, &imp) == 0 && imp.handle != 0U) {
            ro_direct_ok = check_ro_dumb_access(drm_other, imp.handle, size, owner_ptr, marker);

            struct drm_mode_fb_cmd ifb1;
            memset(&ifb1, 0, sizeof ifb1);
            ifb1.width = 64U;
            ifb1.height = 64U;
            ifb1.pitch = pitch;
            ifb1.bpp = 32U;
            ifb1.depth = 24U;
            ifb1.handle = imp.handle;
            if (ioctl(drm_other, DRM_IOCTL_MODE_ADDFB, &ifb1) == 0) {
                struct drm_mode_fb_cmd ig1;
                memset(&ig1, 0, sizeof ig1);
                ig1.fb_id = ifb1.fb_id;
                if (ioctl(drm_other, DRM_IOCTL_MODE_GETFB, &ig1) == 0 && ig1.handle != 0U) {
                    ro_getfb_ok = check_ro_dumb_access(drm_other, ig1.handle, size, owner_ptr, marker);
                    close_dumb_handle(drm_other, ig1.handle, 0);
                }
                unsigned int rmid = ifb1.fb_id;
                ioctl(drm_other, DRM_IOCTL_MODE_RMFB, &rmid);
            }

            struct drm_mode_fb_cmd2 ifb2;
            memset(&ifb2, 0, sizeof ifb2);
            ifb2.width = 64U;
            ifb2.height = 64U;
            ifb2.pixel_format = DRM_FORMAT_XRGB8888;
            ifb2.handles[0] = imp.handle;
            ifb2.pitches[0] = pitch;
            if (ioctl(drm_other, DRM_IOCTL_MODE_ADDFB2, &ifb2) == 0) {
                struct drm_mode_fb_cmd2 ig2;
                memset(&ig2, 0, sizeof ig2);
                ig2.fb_id = ifb2.fb_id;
                if (ioctl(drm_other, DRM_IOCTL_MODE_GETFB2, &ig2) == 0 && ig2.handles[0] != 0U) {
                    ro_getfb2_ok = check_ro_dumb_access(drm_other, ig2.handles[0], size, owner_ptr, marker);
                    close_dumb_handle(drm_other, ig2.handles[0], 0);
                }
                unsigned int rmid = ifb2.fb_id;
                ioctl(drm_other, DRM_IOCTL_MODE_RMFB, &rmid);
            }

            close_dumb_handle(drm_other, imp.handle, 0);
        }
        close(exp.fd);
    }

    unsigned int rm2 = fb2.fb_id;
    ioctl(drm_fd, DRM_IOCTL_MODE_RMFB, &rm2);
    munmap(owner_ptr, (size_t)size);
    destroy_dumb_fb(drm_fd, h_owner, fb1.fb_id);
    close(drm_same);
    close(drm_other);
    close(input_other);

    printf("FB_HANDLE_ACCESS owner_getfb=%d owner_getfb2=%d other_vt_getfb_enoent=%d "
           "other_vt_getfb2_enoent=%d same_vt_getfb_enoent=%d same_vt_getfb2_enoent=%d "
           "ro_direct=%d ro_getfb=%d ro_getfb2=%d\n",
           owner_getfb_ok, owner_getfb2_ok,
           other_vt_getfb_enoent, other_vt_getfb2_enoent,
           same_vt_getfb_enoent, same_vt_getfb2_enoent,
           ro_direct_ok, ro_getfb_ok, ro_getfb2_ok);

    return (owner_getfb_ok && owner_getfb2_ok &&
            other_vt_getfb_enoent && other_vt_getfb2_enoent &&
            same_vt_getfb_enoent && same_vt_getfb2_enoent &&
            ro_direct_ok && ro_getfb_ok && ro_getfb2_ok) ? 0 : 1;
}

int main(int argc, char **argv)
{
    int check_virtual = 0;
    uint32_t min_virtual = 2U;
    uint32_t flip_seq_count = 0U;
    uint32_t flip_interval_ms = 250U;
    int forced_mode_idx = -1;
    int plane_release = 0;
    int plane_churn = 0;
    uint32_t req_w = 0U;
    uint32_t req_h = 0U;
    const char *wait_file = NULL;
    int cursor_vt_leak = 0;
    int new_vt_planes = 0;
    int closefb_alloc = 0;
    int dumb_map_lifetime = 0;
    int fb_handle_access = 0;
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
        } else if (strcmp(argv[i], "--plane-release") == 0) {
            plane_release = 1;
        } else if (strcmp(argv[i], "--churn") == 0) {
            plane_churn = 1;
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            unsigned long val = strtoul(argv[++i], NULL, 10);
            if (val == 0 || val > 16384U) {
                fprintf(stderr, TAG ": width out of range\n");
                return 2;
            }
            req_w = (uint32_t)val;
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            unsigned long val = strtoul(argv[++i], NULL, 10);
            if (val == 0 || val > 16384U) {
                fprintf(stderr, TAG ": height out of range\n");
                return 2;
            }
            req_h = (uint32_t)val;
        } else if (strcmp(argv[i], "--wait-file") == 0 && i + 1 < argc) {
            wait_file = argv[++i];
        } else if (strcmp(argv[i], "--cursor-vt-leak") == 0) {
            cursor_vt_leak = 1;
        } else if (strcmp(argv[i], "--new-vt-planes") == 0) {
            new_vt_planes = 1;
        } else if (strcmp(argv[i], "--closefb-alloc") == 0) {
            closefb_alloc = 1;
        } else if (strcmp(argv[i], "--dumb-map-lifetime") == 0) {
            dumb_map_lifetime = 1;
        } else if (strcmp(argv[i], "--fb-handle-access") == 0) {
            fb_handle_access = 1;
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

    if (plane_release) {
        int rc = run_plane_release(drm_fd, &res, conns, crtcs, req_w, req_h, wait_file, plane_churn);
        close(drm_fd);
        close(input_fd);
        printf(TAG ": %s\n", rc == 0 ? "PASS" : "FAIL");
        return rc;
    }

    if (cursor_vt_leak) {
        int rc = run_cursor_vt_leak(drm_fd, &res, conns, crtcs, wait_file);
        close(drm_fd);
        close(input_fd);
        printf(TAG ": %s\n", rc == 0 ? "PASS" : "FAIL");
        return rc;
    }

    if (new_vt_planes) {
        int rc = run_new_vt_planes(drm_fd, &res, conns, crtcs);
        close(drm_fd);
        close(input_fd);
        printf(TAG ": %s\n", rc == 0 ? "PASS" : "FAIL");
        return rc;
    }

    if (closefb_alloc) {
        int rc = run_closefb_alloc(drm_fd, &res, conns, crtcs, req_w, req_h, wait_file);
        close(drm_fd);
        close(input_fd);
        printf(TAG ": %s\n", rc == 0 ? "PASS" : "FAIL");
        return rc;
    }

    if (dumb_map_lifetime) {
        int rc = run_dumb_map_lifetime(drm_fd, req_w, req_h);
        close(drm_fd);
        close(input_fd);
        printf(TAG ": %s\n", rc == 0 ? "PASS" : "FAIL");
        return rc;
    }

    if (fb_handle_access) {
        int rc = run_fb_handle_access(drm_fd);
        close(drm_fd);
        close(input_fd);
        printf(TAG ": %s\n", rc == 0 ? "PASS" : "FAIL");
        return rc;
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
