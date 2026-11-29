#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define EGL_EGLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#define GL_GLEXT_PROTOTYPES
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#define IOC_NR(dir, type, nr, size) \
    ((unsigned long)(((unsigned long)(dir) << 30) | ((unsigned long)(size) << 16) | \
                     ((unsigned long)(type) << 8) | (nr)))
#define DRM_IOWR(nr, t) IOC_NR(3, 'd', nr, sizeof(t))

#define DRM_SYNCOBJ_CREATE_SIGNALED (1U << 0)
#define DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE (1U << 0)
#define DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_TIMELINE (1U << 1)

struct drm_syncobj_create_req {
    uint32_t handle;
    uint32_t flags;
};

struct drm_syncobj_destroy_req {
    uint32_t handle;
    uint32_t pad;
};

struct drm_syncobj_handle_req {
    uint32_t handle;
    uint32_t flags;
    int32_t fd;
    uint32_t pad;
    uint64_t point;
};

struct drm_syncobj_timeline_array_req {
    uint64_t handles;
    uint64_t points;
    uint32_t count_handles;
    uint32_t flags;
};

#define DRM_IOCTL_SYNCOBJ_CREATE DRM_IOWR(0xbf, struct drm_syncobj_create_req)
#define DRM_IOCTL_SYNCOBJ_DESTROY DRM_IOWR(0xc0, struct drm_syncobj_destroy_req)
#define DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD DRM_IOWR(0xc1, struct drm_syncobj_handle_req)
#define DRM_IOCTL_SYNCOBJ_QUERY DRM_IOWR(0xcb, struct drm_syncobj_timeline_array_req)
#define DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL DRM_IOWR(0xcd, struct drm_syncobj_timeline_array_req)

enum {
    WL_DISPLAY_ID = 1,
    WL_DISPLAY_SYNC_OP = 0,
    WL_DISPLAY_GET_REGISTRY_OP = 1,
    WL_DISPLAY_ERROR_EV = 0,
    WL_DISPLAY_DELETE_ID_EV = 1,
    WL_DISPLAY_ERROR_NO_MEMORY = 2,
    DMABUF_PARAMS_ERROR_OUT_OF_BOUNDS = 6,

    WL_REGISTRY_BIND_OP = 0,
    WL_REGISTRY_GLOBAL_EV = 0,

    WL_CALLBACK_DONE_EV = 0,

    WL_COMPOSITOR_CREATE_SURFACE_OP = 0,

    WL_SURFACE_DESTROY_OP = 0,
    WL_SURFACE_ATTACH_OP = 1,
    WL_SURFACE_DAMAGE_OP = 2,
    WL_SURFACE_FRAME_OP = 3,
    WL_SURFACE_COMMIT_OP = 6,

    WL_BUFFER_DESTROY_OP = 0,

    XDG_WM_BASE_GET_XDG_SURFACE_OP = 2,
    XDG_WM_BASE_PONG_OP = 3,
    XDG_WM_BASE_PING_EV = 0,

    XDG_SURFACE_GET_TOPLEVEL_OP = 1,
    XDG_SURFACE_ACK_CONFIGURE_OP = 4,
    XDG_SURFACE_CONFIGURE_EV = 0,

    XDG_TOPLEVEL_SET_TITLE_OP = 2,
    XDG_TOPLEVEL_SET_APP_ID_OP = 3,

    DMABUF_CREATE_PARAMS_OP = 1,
    DMABUF_FORMAT_EV = 0,
    DMABUF_MODIFIER_EV = 1,

    PARAMS_DESTROY_OP = 0,
    PARAMS_ADD_OP = 1,
    PARAMS_CREATE_OP = 2,
    PARAMS_CREATED_EV = 0,
    PARAMS_FAILED_EV = 1,

    SYNCOBJ_MGR_GET_SURFACE_OP = 1,
    SYNCOBJ_MGR_IMPORT_TIMELINE_OP = 2,

    SYNCOBJ_SURF_SET_ACQUIRE_OP = 1,
    SYNCOBJ_SURF_SET_RELEASE_OP = 2,

    DRM_FORMAT_XRGB8888 = 0x34325258U,
    DRM_FORMAT_ARGB8888 = 0x34325241U,
    GBM_USE_SCANOUT = 1U << 0,
    GBM_USE_RENDERING = 1U << 2,

    SURF_W = 320,
    SURF_H = 240,
    MAX_WIRE_BYTES = 65536,
    MAX_MSG_BYTES = 4096,
    MAX_SCHEME_ENTRIES = 4096,
    MAX_EVENTS = 8192,
    MAX_DMABUF_BOUND_TEST = 65,
    MAX_WAITER_BOUND_COMMITS = 5,
    MAX_CTL_POLLS = 6000,
    MAX_QUERY_POLLS = 2000,
    IO_TIMEOUT_MS = 10000,
    PATH_LIMIT = 108,
};

struct wl_conn {
    int fd;
    uint32_t next_id;
    uint8_t rx[MAX_WIRE_BYTES];
    size_t rx_len;

    uint32_t registry_id;
    uint32_t compositor_name;
    uint32_t compositor_ver;
    uint32_t xdg_wm_base_name;
    uint32_t xdg_wm_base_ver;
    uint32_t dmabuf_name;
    uint32_t dmabuf_ver;
    uint32_t syncobj_name;
    uint32_t syncobj_ver;

    uint32_t compositor_id;
    uint32_t xdg_wm_base_id;
    uint32_t dmabuf_id;
    uint32_t syncobj_id;

    bool saw_linear_xrgb;
    bool saw_linear_argb;

    bool got_error;
    uint32_t error_obj;
    uint32_t error_code;
    char error_msg[256];
    bool disconnected;

    uint32_t watch_cb_id;
    bool watch_cb_done;

    uint32_t watch_frame_id;
    bool watch_frame_done;

    uint32_t watch_xdg_surf_id;
    bool got_xdg_configure;
    uint32_t xdg_configure_serial;

    uint32_t watch_params_id;
    bool params_done;
    bool params_ok;
    uint32_t params_buffer_id;
};

struct gpu_ctx {
    int render_fd;
    struct gbm_device *gbm;
    EGLDisplay egl_dpy;
    EGLContext egl_ctx;
    PFNEGLCREATEIMAGEKHRPROC create_image;
    PFNEGLDESTROYIMAGEKHRPROC destroy_image;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target_tex;
};

struct gpu_buf {
    struct gbm_bo *bo;
    int dmabuf_fd;
    uint32_t stride;
    uint32_t offset;
    uint64_t modifier;
    uint32_t wl_buffer_id;
};

static uint32_t read_u32(const uint8_t *buf)
{
    uint32_t v = 0;
    memcpy(&v, buf, sizeof(v));
    return v;
}

static void write_u32(uint8_t *buf, uint32_t v)
{
    memcpy(buf, &v, sizeof(v));
}

static uint64_t monotonic_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static int send_msg(struct wl_conn *c, const uint8_t *buf, size_t len, int pass_fd)
{
    assert(len > 0 && len <= MAX_MSG_BYTES);
    struct iovec iov;
    iov.iov_base = (void *)buf;
    iov.iov_len = len;
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    union {
        char buf[CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
    } ctrl;
    if (pass_fd >= 0) {
        memset(&ctrl, 0, sizeof(ctrl));
        msg.msg_control = ctrl.buf;
        msg.msg_controllen = sizeof(ctrl.buf);
        struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
        assert(cm != NULL);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &pass_fd, sizeof(int));
    }
    for (int tries = 0; tries < 64; tries++) {
        ssize_t n = sendmsg(c->fd, &msg, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EPIPE || errno == ECONNRESET) {
                c->disconnected = true;
            }
            return -1;
        }
        if ((size_t)n != len) {
            return -1;
        }
        return 0;
    }
    return -1;
}

static size_t append_str(uint8_t *dst, size_t off, const char *s)
{
    size_t slen = strlen(s) + 1;
    size_t padded = (slen + 3U) & ~3U;
    assert(off + 4U + padded <= MAX_MSG_BYTES);
    write_u32(dst + off, (uint32_t)slen);
    memset(dst + off + 4U, 0, padded);
    memcpy(dst + off + 4U, s, slen);
    return off + 4U + padded;
}

static int send_simple(struct wl_conn *c, uint32_t obj, uint16_t op, const uint32_t *args,
                       size_t nargs, int pass_fd)
{
    uint8_t buf[MAX_MSG_BYTES];
    size_t len = 8U + nargs * 4U;
    assert(len <= MAX_MSG_BYTES);
    write_u32(buf, obj);
    write_u32(buf + 4U, ((uint32_t)len << 16) | op);
    for (size_t i = 0; i < nargs; i++) {
        write_u32(buf + 8U + i * 4U, args[i]);
    }
    return send_msg(c, buf, len, pass_fd);
}

static int send_bind(struct wl_conn *c, uint32_t name, const char *iface, uint32_t ver,
                     uint32_t new_id)
{
    uint8_t buf[MAX_MSG_BYTES];
    size_t off = 8U;
    write_u32(buf + off, name);
    off += 4U;
    off = append_str(buf, off, iface);
    write_u32(buf + off, ver);
    off += 4U;
    write_u32(buf + off, new_id);
    off += 4U;
    write_u32(buf, c->registry_id);
    write_u32(buf + 4U, ((uint32_t)off << 16) | WL_REGISTRY_BIND_OP);
    return send_msg(c, buf, off, -1);
}

static int send_str_req(struct wl_conn *c, uint32_t obj, uint16_t op, const char *s)
{
    uint8_t buf[MAX_MSG_BYTES];
    size_t off = append_str(buf, 8U, s);
    write_u32(buf, obj);
    write_u32(buf + 4U, ((uint32_t)off << 16) | op);
    return send_msg(c, buf, off, -1);
}

static void handle_event(struct wl_conn *c, uint32_t obj, uint16_t op, const uint8_t *body,
                         size_t body_len)
{
    if (obj == WL_DISPLAY_ID && op == WL_DISPLAY_ERROR_EV && body_len >= 12U) {
        c->got_error = true;
        c->error_obj = read_u32(body);
        c->error_code = read_u32(body + 4U);
        uint32_t slen = read_u32(body + 8U);
        if (slen > 0 && 12U + slen <= body_len) {
            size_t copy = slen < sizeof(c->error_msg) ? slen : sizeof(c->error_msg) - 1U;
            memcpy(c->error_msg, body + 12U, copy);
            c->error_msg[copy] = '\0';
        }
        return;
    }
    if (obj == c->registry_id && op == WL_REGISTRY_GLOBAL_EV && body_len >= 12U) {
        uint32_t name = read_u32(body);
        uint32_t slen = read_u32(body + 4U);
        size_t padded = (slen + 3U) & ~3U;
        if (slen == 0 || 8U + padded + 4U > body_len) {
            return;
        }
        const char *iface = (const char *)(body + 8U);
        uint32_t ver = read_u32(body + 8U + padded);
        if (strcmp(iface, "wl_compositor") == 0) {
            c->compositor_name = name;
            c->compositor_ver = ver;
        } else if (strcmp(iface, "xdg_wm_base") == 0) {
            c->xdg_wm_base_name = name;
            c->xdg_wm_base_ver = ver;
        } else if (strcmp(iface, "zwp_linux_dmabuf_v1") == 0) {
            c->dmabuf_name = name;
            c->dmabuf_ver = ver;
        } else if (strcmp(iface, "wp_linux_drm_syncobj_manager_v1") == 0) {
            c->syncobj_name = name;
            c->syncobj_ver = ver;
        }
        return;
    }
    if (c->dmabuf_id != 0 && obj == c->dmabuf_id && op == DMABUF_MODIFIER_EV && body_len >= 12U) {
        uint32_t fmt = read_u32(body);
        uint32_t mod_hi = read_u32(body + 4U);
        uint32_t mod_lo = read_u32(body + 8U);
        uint64_t mod = ((uint64_t)mod_hi << 32) | mod_lo;
        if (mod == 0ULL && fmt == DRM_FORMAT_XRGB8888) {
            c->saw_linear_xrgb = true;
        }
        if (mod == 0ULL && fmt == DRM_FORMAT_ARGB8888) {
            c->saw_linear_argb = true;
        }
        return;
    }
    if (c->xdg_wm_base_id != 0 && obj == c->xdg_wm_base_id && op == XDG_WM_BASE_PING_EV &&
        body_len >= 4U) {
        uint32_t serial = read_u32(body);
        (void)send_simple(c, c->xdg_wm_base_id, XDG_WM_BASE_PONG_OP, &serial, 1U, -1);
        return;
    }
    if (c->watch_xdg_surf_id != 0 && obj == c->watch_xdg_surf_id &&
        op == XDG_SURFACE_CONFIGURE_EV && body_len >= 4U) {
        c->xdg_configure_serial = read_u32(body);
        c->got_xdg_configure = true;
        return;
    }
    if (c->watch_cb_id != 0 && obj == c->watch_cb_id && op == WL_CALLBACK_DONE_EV) {
        c->watch_cb_done = true;
        return;
    }
    if (c->watch_frame_id != 0 && obj == c->watch_frame_id && op == WL_CALLBACK_DONE_EV) {
        c->watch_frame_done = true;
        return;
    }
    if (c->watch_params_id != 0 && obj == c->watch_params_id) {
        if (op == PARAMS_CREATED_EV && body_len >= 4U) {
            c->params_done = true;
            c->params_ok = true;
            c->params_buffer_id = read_u32(body);
        } else if (op == PARAMS_FAILED_EV) {
            c->params_done = true;
            c->params_ok = false;
            c->params_buffer_id = 0;
        }
    }
}

static int drain_events(struct wl_conn *c, int timeout_ms)
{
    struct pollfd pfd;
    pfd.fd = c->fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr < 0) {
        if (errno == EINTR) {
            return 0;
        }
        return -1;
    }
    if (pr == 0) {
        return 0;
    }
    if (pfd.revents & (POLLIN | POLLHUP | POLLERR)) {
        if (c->rx_len >= MAX_WIRE_BYTES) {
            return -1;
        }
        ssize_t n = recv(c->fd, c->rx + c->rx_len, MAX_WIRE_BYTES - c->rx_len, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                return 0;
            }
            c->disconnected = true;
            return -1;
        }
        if (n == 0) {
            c->disconnected = true;
            return 1;
        }
        c->rx_len += (size_t)n;
        size_t pos = 0;
        for (int iter = 0; iter < MAX_EVENTS && pos + 8U <= c->rx_len; iter++) {
            uint32_t obj = read_u32(c->rx + pos);
            uint32_t word = read_u32(c->rx + pos + 4U);
            uint16_t op = (uint16_t)(word & 0xffffU);
            size_t mlen = (size_t)(word >> 16);
            if (mlen < 8U || mlen > MAX_MSG_BYTES) {
                return -1;
            }
            if (pos + mlen > c->rx_len) {
                break;
            }
            handle_event(c, obj, op, c->rx + pos + 8U, mlen - 8U);
            pos += mlen;
        }
        if (pos > 0) {
            memmove(c->rx, c->rx + pos, c->rx_len - pos);
            c->rx_len -= pos;
        }
    }
    return 1;
}

static int wl_roundtrip(struct wl_conn *c, int timeout_ms)
{
    uint32_t cb = c->next_id++;
    c->watch_cb_id = cb;
    c->watch_cb_done = false;
    if (send_simple(c, WL_DISPLAY_ID, WL_DISPLAY_SYNC_OP, &cb, 1U, -1) != 0) {
        return -1;
    }
    uint64_t deadline = monotonic_ms() + (uint64_t)timeout_ms;
    for (int i = 0; i < MAX_EVENTS; i++) {
        if (c->watch_cb_done) {
            return 0;
        }
        if (c->got_error || c->disconnected) {
            return -1;
        }
        uint64_t now = monotonic_ms();
        if (now >= deadline) {
            return -1;
        }
        int rem = (int)(deadline - now);
        if (rem > 50) {
            rem = 50;
        }
        if (drain_events(c, rem) < 0) {
            return -1;
        }
    }
    return -1;
}

static int wl_connect_saved(struct wl_conn *c, const char *runtime_dir, const char *display_name)
{
    memset(c, 0, sizeof(*c));
    c->fd = -1;
    c->next_id = 2;
    if (!runtime_dir || !runtime_dir[0] || !display_name || !display_name[0]) {
        fprintf(stderr, "gpu-dmabuf-client: missing XDG_RUNTIME_DIR or WAYLAND_DISPLAY\n");
        return -1;
    }
    char path[PATH_LIMIT];
    int plen = snprintf(path, sizeof(path), "%s/%s", runtime_dir, display_name);
    if (plen <= 0 || (size_t)plen >= sizeof(path)) {
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, (size_t)plen + 1U);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        perror("connect");
        close(fd);
        return -1;
    }
    c->fd = fd;
    c->registry_id = c->next_id++;
    if (send_simple(c, WL_DISPLAY_ID, WL_DISPLAY_GET_REGISTRY_OP, &c->registry_id, 1U, -1) != 0) {
        close(fd);
        c->fd = -1;
        return -1;
    }
    if (wl_roundtrip(c, IO_TIMEOUT_MS) != 0) {
        close(fd);
        c->fd = -1;
        return -1;
    }
    return 0;
}

static int wl_bind_gpu_globals(struct wl_conn *c)
{
    if (c->compositor_name == 0 || c->xdg_wm_base_name == 0) {
        fprintf(stderr, "gpu-dmabuf-client: missing wl_compositor or xdg_wm_base\n");
        return -1;
    }
    if (c->dmabuf_name == 0) {
        fprintf(stderr, "gpu-dmabuf-client: zwp_linux_dmabuf_v1 not advertised\n");
        return -1;
    }
    if (c->syncobj_name == 0) {
        fprintf(stderr, "gpu-dmabuf-client: wp_linux_drm_syncobj_manager_v1 not advertised\n");
        return -1;
    }
    c->compositor_id = c->next_id++;
    c->xdg_wm_base_id = c->next_id++;
    c->dmabuf_id = c->next_id++;
    c->syncobj_id = c->next_id++;
    uint32_t dmabuf_ver = c->dmabuf_ver < 3U ? c->dmabuf_ver : 3U;
    uint32_t comp_ver = c->compositor_ver < 4U ? c->compositor_ver : 4U;
    uint32_t xdg_ver = c->xdg_wm_base_ver < 2U ? c->xdg_wm_base_ver : 2U;
    if (send_bind(c, c->compositor_name, "wl_compositor", comp_ver, c->compositor_id) != 0 ||
        send_bind(c, c->xdg_wm_base_name, "xdg_wm_base", xdg_ver, c->xdg_wm_base_id) != 0 ||
        send_bind(c, c->dmabuf_name, "zwp_linux_dmabuf_v1", dmabuf_ver, c->dmabuf_id) != 0 ||
        send_bind(c, c->syncobj_name, "wp_linux_drm_syncobj_manager_v1", 1U, c->syncobj_id) != 0) {
        return -1;
    }
    if (wl_roundtrip(c, IO_TIMEOUT_MS) != 0) {
        return -1;
    }
    if (!c->saw_linear_xrgb && !c->saw_linear_argb) {
        fprintf(stderr, "gpu-dmabuf-client: LINEAR XRGB8888/ARGB8888 not advertised\n");
        return -1;
    }
    return 0;
}

static int find_render_path(char *out, size_t size)
{
    DIR *dir = opendir("/scheme");
    if (!dir) {
        return -1;
    }
    char best[128];
    best[0] = '\0';
    struct dirent *ent;
    for (unsigned i = 0; i < MAX_SCHEME_ENTRIES && (ent = readdir(dir)) != NULL; i++) {
        if (strncmp(ent->d_name, "gpu.", 4U) == 0 && strlen(ent->d_name) < sizeof(best)) {
            if (!best[0] || strcmp(ent->d_name, best) < 0) {
                strcpy(best, ent->d_name);
            }
        }
    }
    closedir(dir);
    if (!best[0]) {
        return -1;
    }
    int n = snprintf(out, size, "/scheme/%s", best);
    return (n > 0 && (size_t)n < size) ? 0 : -1;
}

static int gpu_init(struct gpu_ctx *g)
{
    memset(g, 0, sizeof(*g));
    g->render_fd = -1;
    g->egl_dpy = EGL_NO_DISPLAY;
    g->egl_ctx = EGL_NO_CONTEXT;
    char path[160];
    if (find_render_path(path, sizeof(path)) != 0) {
        fprintf(stderr, "gpu-dmabuf-client: no /scheme/gpu.* render device\n");
        return -1;
    }
    g->render_fd = open(path, O_RDWR | O_CLOEXEC);
    if (g->render_fd < 0) {
        perror("open render");
        return -1;
    }
    g->gbm = gbm_create_device(g->render_fd);
    if (!g->gbm) {
        fprintf(stderr, "gpu-dmabuf-client: gbm_create_device failed errno=%d\n", errno);
        close(g->render_fd);
        g->render_fd = -1;
        return -1;
    }
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_dpy =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    if (get_dpy) {
        g->egl_dpy = get_dpy(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    } else {
        g->egl_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    }
    EGLint major = 0;
    EGLint minor = 0;
    if (g->egl_dpy == EGL_NO_DISPLAY || !eglInitialize(g->egl_dpy, &major, &minor)) {
        fprintf(stderr, "gpu-dmabuf-client: eglInitialize failed err=0x%x\n", eglGetError());
        return -1;
    }
    if (!eglBindAPI(EGL_OPENGL_ES_API)) {
        fprintf(stderr, "gpu-dmabuf-client: eglBindAPI failed\n");
        return -1;
    }
    const EGLint cfg_attrs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_NONE,
    };
    EGLConfig cfg = NULL;
    EGLint ncfg = 0;
    if (!eglChooseConfig(g->egl_dpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg < 1) {
        cfg = EGL_NO_CONFIG_KHR;
    }
    const EGLint ctx_attrs[] = {
        EGL_CONTEXT_CLIENT_VERSION, 2,
        EGL_NONE,
    };
    g->egl_ctx = eglCreateContext(g->egl_dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (g->egl_ctx == EGL_NO_CONTEXT) {
        fprintf(stderr, "gpu-dmabuf-client: eglCreateContext failed err=0x%x\n", eglGetError());
        return -1;
    }
    if (!eglMakeCurrent(g->egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g->egl_ctx)) {
        fprintf(stderr, "gpu-dmabuf-client: eglMakeCurrent failed err=0x%x\n", eglGetError());
        return -1;
    }
    g->create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    g->destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    g->image_target_tex =
        (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    if (!g->create_image || !g->destroy_image || !g->image_target_tex) {
        fprintf(stderr, "gpu-dmabuf-client: missing EGL dmabuf image entry points\n");
        return -1;
    }
    return 0;
}

static void gpu_cleanup(struct gpu_ctx *g)
{
    if (g->egl_dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(g->egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (g->egl_ctx != EGL_NO_CONTEXT) {
            eglDestroyContext(g->egl_dpy, g->egl_ctx);
        }
        eglTerminate(g->egl_dpy);
    }
    if (g->gbm) {
        gbm_device_destroy(g->gbm);
    }
    if (g->render_fd >= 0) {
        close(g->render_fd);
    }
}

static int gpu_alloc_and_fill(struct gpu_ctx *g, struct gpu_buf *b, uint32_t w, uint32_t h,
                              float r, float gr, float bl)
{
    memset(b, 0, sizeof(*b));
    b->dmabuf_fd = -1;
    uint64_t mod = 0ULL;
    b->bo = gbm_bo_create_with_modifiers2(g->gbm, w, h, DRM_FORMAT_XRGB8888, &mod, 1U,
                                          GBM_USE_SCANOUT | GBM_USE_RENDERING);
    if (!b->bo) {
        fprintf(stderr, "gpu-dmabuf-client: gbm_bo_create failed errno=%d\n", errno);
        return -1;
    }
    b->stride = gbm_bo_get_stride(b->bo);
    b->offset = gbm_bo_get_offset(b->bo, 0);
    b->modifier = gbm_bo_get_modifier(b->bo);
    b->dmabuf_fd = gbm_bo_get_fd(b->bo);
    if (b->dmabuf_fd < 0 || b->modifier != 0ULL) {
        fprintf(stderr, "gpu-dmabuf-client: gbm_bo_get_fd failed or non-linear\n");
        return -1;
    }
    const EGLint img_attrs[] = {
        EGL_WIDTH, (EGLint)w,
        EGL_HEIGHT, (EGLint)h,
        EGL_LINUX_DRM_FOURCC_EXT, (EGLint)DRM_FORMAT_XRGB8888,
        EGL_DMA_BUF_PLANE0_FD_EXT, b->dmabuf_fd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, (EGLint)b->offset,
        EGL_DMA_BUF_PLANE0_PITCH_EXT, (EGLint)b->stride,
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, 0,
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, 0,
        EGL_NONE,
    };
    EGLImageKHR img = g->create_image(g->egl_dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL,
                                      img_attrs);
    if (img == EGL_NO_IMAGE_KHR) {
        fprintf(stderr, "gpu-dmabuf-client: eglCreateImageKHR failed err=0x%x\n", eglGetError());
        return -1;
    }
    GLuint tex = 0;
    GLuint fbo = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    g->image_target_tex(GL_TEXTURE_2D, img);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    GLenum fbo_status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (fbo_status != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "gpu-dmabuf-client: FBO incomplete 0x%x\n", (unsigned)fbo_status);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &tex);
        g->destroy_image(g->egl_dpy, img);
        return -1;
    }
    glViewport(0, 0, (GLsizei)w, (GLsizei)h);
    glClearColor(r, gr, bl, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &tex);
    g->destroy_image(g->egl_dpy, img);
    return 0;
}

static void gpu_buf_free(struct gpu_buf *b)
{
    if (b->dmabuf_fd >= 0) {
        close(b->dmabuf_fd);
        b->dmabuf_fd = -1;
    }
    if (b->bo) {
        gbm_bo_destroy(b->bo);
        b->bo = NULL;
    }
}

static int wl_import_dmabuf(struct wl_conn *c, const struct gpu_buf *b, uint32_t w, uint32_t h,
                            bool *out_ok, uint32_t *out_buf_id)
{
    uint32_t params_id = c->next_id++;
    if (send_simple(c, c->dmabuf_id, DMABUF_CREATE_PARAMS_OP, &params_id, 1U, -1) != 0) {
        return -1;
    }
    uint32_t add_args[5] = {
        0U,
        b->offset,
        b->stride,
        (uint32_t)(b->modifier >> 32),
        (uint32_t)(b->modifier & 0xffffffffU),
    };
    if (send_simple(c, params_id, PARAMS_ADD_OP, add_args, 5U, b->dmabuf_fd) != 0) {
        return -1;
    }
    c->watch_params_id = params_id;
    c->params_done = false;
    c->params_ok = false;
    c->params_buffer_id = 0;
    uint32_t create_args[4] = {w, h, DRM_FORMAT_XRGB8888, 0U};
    if (send_simple(c, params_id, PARAMS_CREATE_OP, create_args, 4U, -1) != 0) {
        return -1;
    }
    uint64_t deadline = monotonic_ms() + IO_TIMEOUT_MS;
    for (int i = 0; i < MAX_EVENTS; i++) {
        if (c->params_done) {
            break;
        }
        if (c->got_error || c->disconnected) {
            return -1;
        }
        uint64_t now = monotonic_ms();
        if (now >= deadline) {
            return -1;
        }
        int rem = (int)(deadline - now);
        if (rem > 50) {
            rem = 50;
        }
        if (drain_events(c, rem) < 0) {
            return -1;
        }
    }
    (void)send_simple(c, params_id, PARAMS_DESTROY_OP, NULL, 0U, -1);
    if (!c->params_done) {
        return -1;
    }
    *out_ok = c->params_ok;
    *out_buf_id = c->params_buffer_id;
    return 0;
}

static int syncobj_create(int render_fd, uint32_t *out_handle)
{
    struct drm_syncobj_create_req req;
    memset(&req, 0, sizeof(req));
    if (ioctl(render_fd, DRM_IOCTL_SYNCOBJ_CREATE, &req) != 0) {
        perror("DRM_IOCTL_SYNCOBJ_CREATE");
        return -1;
    }
    *out_handle = req.handle;
    return 0;
}

static int syncobj_export_fd(int render_fd, uint32_t handle, int *out_fd)
{
    struct drm_syncobj_handle_req req;
    memset(&req, 0, sizeof(req));
    req.handle = handle;
    if (ioctl(render_fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &req) != 0) {
        perror("DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD");
        return -1;
    }
    *out_fd = req.fd;
    return 0;
}

static int syncobj_signal_point(int render_fd, uint32_t handle, uint64_t point)
{
    struct drm_syncobj_timeline_array_req req;
    memset(&req, 0, sizeof(req));
    req.handles = (uint64_t)(uintptr_t)&handle;
    req.points = (uint64_t)(uintptr_t)&point;
    req.count_handles = 1U;
    if (ioctl(render_fd, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, &req) != 0) {
        perror("DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL");
        return -1;
    }
    return 0;
}

static int syncobj_query_point(int render_fd, uint32_t handle, uint64_t *out_point)
{
    uint64_t pt = 0;
    struct drm_syncobj_timeline_array_req req;
    memset(&req, 0, sizeof(req));
    req.handles = (uint64_t)(uintptr_t)&handle;
    req.points = (uint64_t)(uintptr_t)&pt;
    req.count_handles = 1U;
    if (ioctl(render_fd, DRM_IOCTL_SYNCOBJ_QUERY, &req) != 0) {
        perror("DRM_IOCTL_SYNCOBJ_QUERY");
        return -1;
    }
    *out_point = pt;
    return 0;
}

static int wait_release_point(int render_fd, uint32_t handle, uint64_t want_point)
{
    for (int i = 0; i < MAX_QUERY_POLLS; i++) {
        uint64_t pt = 0;
        if (syncobj_query_point(render_fd, handle, &pt) != 0) {
            return -1;
        }
        if (pt >= want_point) {
            return 0;
        }
        sleep_ms(5);
    }
    return -1;
}

static int create_mapped_toplevel(struct wl_conn *c, const char *title, const char *app_id,
                                  uint32_t *out_surface, uint32_t *out_xdg_surface,
                                  uint32_t *out_toplevel, uint32_t *out_syncobj_surface)
{
    uint32_t surf = c->next_id++;
    uint32_t xsurf = c->next_id++;
    uint32_t top = c->next_id++;
    uint32_t ssurf = c->next_id++;
    if (send_simple(c, c->compositor_id, WL_COMPOSITOR_CREATE_SURFACE_OP, &surf, 1U, -1) != 0) {
        return -1;
    }
    uint32_t xargs[2] = {xsurf, surf};
    if (send_simple(c, c->xdg_wm_base_id, XDG_WM_BASE_GET_XDG_SURFACE_OP, xargs, 2U, -1) != 0) {
        return -1;
    }
    if (send_simple(c, xsurf, XDG_SURFACE_GET_TOPLEVEL_OP, &top, 1U, -1) != 0) {
        return -1;
    }
    if (send_str_req(c, top, XDG_TOPLEVEL_SET_TITLE_OP, title) != 0 ||
        send_str_req(c, top, XDG_TOPLEVEL_SET_APP_ID_OP, app_id) != 0) {
        return -1;
    }
    uint32_t sargs[2] = {ssurf, surf};
    if (send_simple(c, c->syncobj_id, SYNCOBJ_MGR_GET_SURFACE_OP, sargs, 2U, -1) != 0) {
        return -1;
    }
    c->watch_xdg_surf_id = xsurf;
    c->got_xdg_configure = false;
    if (send_simple(c, surf, WL_SURFACE_COMMIT_OP, NULL, 0U, -1) != 0) {
        return -1;
    }
    uint64_t deadline = monotonic_ms() + IO_TIMEOUT_MS;
    for (int i = 0; i < MAX_EVENTS; i++) {
        if (c->got_xdg_configure) {
            break;
        }
        if (c->got_error || c->disconnected) {
            return -1;
        }
        uint64_t now = monotonic_ms();
        if (now >= deadline) {
            return -1;
        }
        int rem = (int)(deadline - now);
        if (rem > 50) {
            rem = 50;
        }
        if (drain_events(c, rem) < 0) {
            return -1;
        }
    }
    if (!c->got_xdg_configure) {
        return -1;
    }
    if (send_simple(c, xsurf, XDG_SURFACE_ACK_CONFIGURE_OP, &c->xdg_configure_serial, 1U, -1) !=
        0) {
        return -1;
    }
    *out_surface = surf;
    *out_xdg_surface = xsurf;
    *out_toplevel = top;
    *out_syncobj_surface = ssurf;
    return 0;
}

static int commit_explicit_frame(struct wl_conn *c, uint32_t surf, uint32_t ssurf,
                                 uint32_t buf_id, uint32_t acq_tl_id, uint64_t acq_pt,
                                 uint32_t rel_tl_id, uint64_t rel_pt, bool request_frame)
{
    uint32_t attach_args[3] = {buf_id, 0U, 0U};
    uint32_t damage_args[4] = {0U, 0U, SURF_W, SURF_H};
    uint32_t acq_args[3] = {
        acq_tl_id,
        (uint32_t)(acq_pt >> 32),
        (uint32_t)(acq_pt & 0xffffffffU),
    };
    uint32_t rel_args[3] = {
        rel_tl_id,
        (uint32_t)(rel_pt >> 32),
        (uint32_t)(rel_pt & 0xffffffffU),
    };
    if (send_simple(c, surf, WL_SURFACE_ATTACH_OP, attach_args, 3U, -1) != 0 ||
        send_simple(c, surf, WL_SURFACE_DAMAGE_OP, damage_args, 4U, -1) != 0 ||
        send_simple(c, ssurf, SYNCOBJ_SURF_SET_ACQUIRE_OP, acq_args, 3U, -1) != 0 ||
        send_simple(c, ssurf, SYNCOBJ_SURF_SET_RELEASE_OP, rel_args, 3U, -1) != 0) {
        return -1;
    }
    if (request_frame) {
        uint32_t cb = c->next_id++;
        c->watch_frame_id = cb;
        c->watch_frame_done = false;
        if (send_simple(c, surf, WL_SURFACE_FRAME_OP, &cb, 1U, -1) != 0) {
            return -1;
        }
    }
    return send_simple(c, surf, WL_SURFACE_COMMIT_OP, NULL, 0U, -1);
}

static int wait_frame_done(struct wl_conn *c, int timeout_ms)
{
    uint64_t deadline = monotonic_ms() + (uint64_t)timeout_ms;
    for (int i = 0; i < MAX_EVENTS; i++) {
        if (c->watch_frame_done) {
            return 0;
        }
        if (c->got_error || c->disconnected) {
            return -1;
        }
        uint64_t now = monotonic_ms();
        if (now >= deadline) {
            return -1;
        }
        int rem = (int)(deadline - now);
        if (rem > 50) {
            rem = 50;
        }
        if (drain_events(c, rem) < 0) {
            return -1;
        }
    }
    return -1;
}

static void write_state(const char *path, const char *line)
{
    if (!path || !path[0]) {
        return;
    }
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) {
        return;
    }
    fprintf(f, "%s\n", line);
    fclose(f);
    rename(tmp, path);
}

static int wait_ctl(struct wl_conn *c, const char *ctl_path, const char *want, bool forbid_frame)
{
    for (int i = 0; i < MAX_CTL_POLLS; i++) {
        (void)drain_events(c, 10);
        if (c->got_error || c->disconnected) {
            return -1;
        }
        if (forbid_frame && c->watch_frame_done) {
            fprintf(stderr, "gpu-dmabuf-client: stalled commit completed prematurely\n");
            return -1;
        }
        FILE *f = fopen(ctl_path, "r");
        if (f) {
            char buf[64];
            if (fgets(buf, (int)sizeof(buf), f) != NULL) {
                buf[strcspn(buf, "\r\n")] = '\0';
                if (strcmp(buf, want) == 0) {
                    fclose(f);
                    return 0;
                }
            }
            fclose(f);
        }
    }
    return -1;
}

static int import_syncobj_timeline(struct wl_conn *c, int render_fd, uint32_t *out_handle,
                                   uint32_t *out_wl_id)
{
    uint32_t handle = 0;
    int tl_fd = -1;
    if (syncobj_create(render_fd, &handle) != 0) {
        return -1;
    }
    if (syncobj_export_fd(render_fd, handle, &tl_fd) != 0) {
        return -1;
    }
    uint32_t wl_id = c->next_id++;
    int rc = send_simple(c, c->syncobj_id, SYNCOBJ_MGR_IMPORT_TIMELINE_OP, &wl_id, 1U, tl_fd);
    close(tl_fd);
    if (rc != 0) {
        return -1;
    }
    *out_handle = handle;
    *out_wl_id = wl_id;
    return 0;
}

static int run_check_absent(const char *runtime_dir, const char *display_name)
{
    struct wl_conn c;
    if (wl_connect_saved(&c, runtime_dir, display_name) != 0) {
        return 1;
    }
    int rc = 0;
    if (c.dmabuf_name != 0) {
        fprintf(stderr, "gpu-dmabuf-client: FAIL zwp_linux_dmabuf_v1 advertised on llvmpipe\n");
        rc = 1;
    }
    if (c.syncobj_name != 0) {
        fprintf(stderr, "gpu-dmabuf-client: FAIL wp_linux_drm_syncobj_manager_v1 advertised on llvmpipe\n");
        rc = 1;
    }
    if (rc == 0) {
        printf("gpu-dmabuf-client: pass check-absent\n");
    }
    close(c.fd);
    return rc;
}

static int run_surface_a(const char *runtime_dir, const char *display_name, const char *ctl_path,
                         const char *state_path)
{
    struct gpu_ctx g;
    if (gpu_init(&g) != 0) {
        return 1;
    }
    struct wl_conn c;
    if (wl_connect_saved(&c, runtime_dir, display_name) != 0 || wl_bind_gpu_globals(&c) != 0) {
        gpu_cleanup(&g);
        return 1;
    }
    const float colors[4][3] = {
        {1.0f, 32.0f / 255.0f, 32.0f / 255.0f},
        {32.0f / 255.0f, 1.0f, 32.0f / 255.0f},
        {32.0f / 255.0f, 1.0f, 1.0f},
        {1.0f, 32.0f / 255.0f, 1.0f},
    };
    struct gpu_buf bufs[4];
    for (int i = 0; i < 4; i++) {
        if (gpu_alloc_and_fill(&g, &bufs[i], SURF_W, SURF_H, colors[i][0], colors[i][1],
                               colors[i][2]) != 0) {
            return 1;
        }
        bool ok = false;
        if (wl_import_dmabuf(&c, &bufs[i], SURF_W, SURF_H, &ok, &bufs[i].wl_buffer_id) != 0 ||
            !ok) {
            fprintf(stderr, "gpu-dmabuf-client: surface-a dmabuf import %d failed\n", i);
            return 1;
        }
    }
    uint32_t acq_h = 0, acq_id = 0, rel_h = 0, rel_id = 0;
    if (import_syncobj_timeline(&c, g.render_fd, &acq_h, &acq_id) != 0 ||
        import_syncobj_timeline(&c, g.render_fd, &rel_h, &rel_id) != 0) {
        return 1;
    }
    uint32_t surf = 0, xsurf = 0, top = 0, ssurf = 0;
    if (create_mapped_toplevel(&c, "dmabuf-a", "gpu-dmabuf-a", &surf, &xsurf, &top, &ssurf) != 0) {
        return 1;
    }
    const char *ctl_cmds[4] = {NULL, "step2", "step3", "step4"};
    for (int step = 0; step < 4; step++) {
        if (ctl_cmds[step] != NULL && wait_ctl(&c, ctl_path, ctl_cmds[step], false) != 0) {
            fprintf(stderr, "gpu-dmabuf-client: surface-a failed waiting for %s\n", ctl_cmds[step]);
            return 1;
        }
        uint64_t acq_pt = (uint64_t)(step * 2 + 1);
        uint64_t rel_pt = (uint64_t)(step * 2 + 2);
        if (syncobj_signal_point(g.render_fd, acq_h, acq_pt) != 0) {
            return 1;
        }
        if (commit_explicit_frame(&c, surf, ssurf, bufs[step].wl_buffer_id, acq_id, acq_pt, rel_id,
                                  rel_pt, true) != 0) {
            return 1;
        }
        if (wait_frame_done(&c, IO_TIMEOUT_MS) != 0) {
            fprintf(stderr, "gpu-dmabuf-client: surface-a frame %d timed out\n", step + 1);
            return 1;
        }
        if (step > 0) {
            uint64_t prev_rel = (uint64_t)((step - 1) * 2 + 2);
            if (wait_release_point(g.render_fd, rel_h, prev_rel) != 0) {
                fprintf(stderr, "gpu-dmabuf-client: surface-a prev release %llu not signaled\n",
                        (unsigned long long)prev_rel);
                return 1;
            }
        }
        uint64_t cur_rel = 0;
        if (syncobj_query_point(g.render_fd, rel_h, &cur_rel) != 0) {
            return 1;
        }
        if (cur_rel >= rel_pt) {
            fprintf(stderr,
                    "gpu-dmabuf-client: surface-a current release %llu signaled early (got %llu)\n",
                    (unsigned long long)rel_pt, (unsigned long long)cur_rel);
            return 1;
        }
        char msg[64];
        snprintf(msg, sizeof(msg), "READY frame=%d", step + 1);
        write_state(state_path, msg);
    }
    (void)wait_ctl(&c, ctl_path, "quit", false);
    for (int i = 0; i < 4; i++) {
        (void)send_simple(&c, bufs[i].wl_buffer_id, WL_BUFFER_DESTROY_OP, NULL, 0U, -1);
        gpu_buf_free(&bufs[i]);
    }
    (void)wl_roundtrip(&c, 2000);
    close(c.fd);
    gpu_cleanup(&g);
    return 0;
}

static int run_surface_b(const char *runtime_dir, const char *display_name, const char *ctl_path,
                         const char *state_path)
{
    struct gpu_ctx g;
    if (gpu_init(&g) != 0) {
        return 1;
    }
    struct wl_conn c;
    if (wl_connect_saved(&c, runtime_dir, display_name) != 0 || wl_bind_gpu_globals(&c) != 0) {
        gpu_cleanup(&g);
        return 1;
    }
    struct gpu_buf bufs[2];
    if (gpu_alloc_and_fill(&g, &bufs[0], SURF_W, SURF_H, 32.0f / 255.0f, 64.0f / 255.0f, 1.0f) !=
            0 ||
        gpu_alloc_and_fill(&g, &bufs[1], SURF_W, SURF_H, 1.0f, 224.0f / 255.0f, 32.0f / 255.0f) !=
            0) {
        return 1;
    }
    for (int i = 0; i < 2; i++) {
        bool ok = false;
        if (wl_import_dmabuf(&c, &bufs[i], SURF_W, SURF_H, &ok, &bufs[i].wl_buffer_id) != 0 ||
            !ok) {
            fprintf(stderr, "gpu-dmabuf-client: surface-b dmabuf import %d failed\n", i);
            return 1;
        }
    }
    uint32_t acq_h = 0, acq_id = 0, rel_h = 0, rel_id = 0;
    if (import_syncobj_timeline(&c, g.render_fd, &acq_h, &acq_id) != 0 ||
        import_syncobj_timeline(&c, g.render_fd, &rel_h, &rel_id) != 0) {
        return 1;
    }
    uint32_t surf = 0, xsurf = 0, top = 0, ssurf = 0;
    if (create_mapped_toplevel(&c, "dmabuf-b", "gpu-dmabuf-b", &surf, &xsurf, &top, &ssurf) != 0) {
        return 1;
    }
    if (syncobj_signal_point(g.render_fd, acq_h, 1ULL) != 0 ||
        commit_explicit_frame(&c, surf, ssurf, bufs[0].wl_buffer_id, acq_id, 1ULL, rel_id, 2ULL,
                              true) != 0 ||
        wait_frame_done(&c, IO_TIMEOUT_MS) != 0) {
        return 1;
    }
    uint64_t rel_pt = 0;
    if (syncobj_query_point(g.render_fd, rel_h, &rel_pt) != 0 || rel_pt >= 2ULL) {
        fprintf(stderr, "gpu-dmabuf-client: surface-b frame 1 release signaled early\n");
        return 1;
    }
    write_state(state_path, "READY frame=1");
    if (wait_ctl(&c, ctl_path, "stall", false) != 0) {
        return 1;
    }
    if (commit_explicit_frame(&c, surf, ssurf, bufs[1].wl_buffer_id, acq_id, 3ULL, rel_id, 4ULL,
                              true) != 0) {
        return 1;
    }
    if (wl_roundtrip(&c, IO_TIMEOUT_MS) != 0) {
        return 1;
    }
    write_state(state_path, "STALLED frame=2");
    if (wait_ctl(&c, ctl_path, "unblock", true) != 0) {
        return 1;
    }
    if (syncobj_query_point(g.render_fd, rel_h, &rel_pt) != 0 || rel_pt >= 2ULL) {
        fprintf(stderr, "gpu-dmabuf-client: surface-b frame 1 released while frame 2 stalled\n");
        return 1;
    }
    if (syncobj_signal_point(g.render_fd, acq_h, 3ULL) != 0) {
        return 1;
    }
    if (wait_frame_done(&c, IO_TIMEOUT_MS) != 0) {
        fprintf(stderr, "gpu-dmabuf-client: surface-b frame 2 did not unblock\n");
        return 1;
    }
    if (wait_release_point(g.render_fd, rel_h, 2ULL) != 0) {
        fprintf(stderr, "gpu-dmabuf-client: surface-b frame 1 release not signaled after unblock\n");
        return 1;
    }
    if (syncobj_query_point(g.render_fd, rel_h, &rel_pt) != 0 || rel_pt >= 4ULL) {
        fprintf(stderr, "gpu-dmabuf-client: surface-b frame 2 release signaled early\n");
        return 1;
    }
    write_state(state_path, "UNBLOCKED frame=2");
    (void)wait_ctl(&c, ctl_path, "quit", false);
    for (int i = 0; i < 2; i++) {
        (void)send_simple(&c, bufs[i].wl_buffer_id, WL_BUFFER_DESTROY_OP, NULL, 0U, -1);
        gpu_buf_free(&bufs[i]);
    }
    (void)wl_roundtrip(&c, 2000);
    close(c.fd);
    gpu_cleanup(&g);
    return 0;
}

static int run_test_bad_import(const char *runtime_dir, const char *display_name)
{
    struct gpu_ctx g;
    if (gpu_init(&g) != 0) {
        return 1;
    }
    struct wl_conn c;
    if (wl_connect_saved(&c, runtime_dir, display_name) != 0 || wl_bind_gpu_globals(&c) != 0) {
        gpu_cleanup(&g);
        return 1;
    }
    struct gpu_buf b;
    if (gpu_alloc_and_fill(&g, &b, 64U, 64U, 0.4f, 0.6f, 0.8f) != 0) {
        close(c.fd);
        gpu_cleanup(&g);
        return 1;
    }

    int pfd[2] = {-1, -1};
    if (pipe(pfd) != 0) {
        gpu_buf_free(&b);
        close(c.fd);
        gpu_cleanup(&g);
        return 1;
    }
    struct gpu_buf non_dmabuf = b;
    non_dmabuf.dmabuf_fd = pfd[0];
    bool ok_non = true;
    uint32_t id_non = 0;
    int rc_non = wl_import_dmabuf(&c, &non_dmabuf, 64U, 64U, &ok_non, &id_non);
    close(pfd[0]);
    close(pfd[1]);
    if (rc_non != 0 || ok_non) {
        fprintf(stderr, "gpu-dmabuf-client: FAIL non-dmabuf fd rc=%d ok=%d\n", rc_non, (int)ok_non);
        gpu_buf_free(&b);
        close(c.fd);
        gpu_cleanup(&g);
        return 1;
    }

    struct gpu_buf bad_stride = b;
    bad_stride.stride = 16U;
    bool ok_stride = true;
    uint32_t id_stride = 0;
    int rc_stride = wl_import_dmabuf(&c, &bad_stride, 64U, 64U, &ok_stride, &id_stride);
    if (rc_stride != 0 || ok_stride) {
        fprintf(stderr, "gpu-dmabuf-client: FAIL bad-stride rc=%d ok=%d\n", rc_stride,
                (int)ok_stride);
        gpu_buf_free(&b);
        close(c.fd);
        gpu_cleanup(&g);
        return 1;
    }

    bool ok_good = false;
    uint32_t id_good = 0;
    if (wl_import_dmabuf(&c, &b, 64U, 64U, &ok_good, &id_good) != 0 || !ok_good || id_good == 0) {
        fprintf(stderr, "gpu-dmabuf-client: FAIL good import after failed imports failed\n");
        gpu_buf_free(&b);
        close(c.fd);
        gpu_cleanup(&g);
        return 1;
    }
    (void)send_simple(&c, id_good, WL_BUFFER_DESTROY_OP, NULL, 0U, -1);
    (void)wl_roundtrip(&c, 2000);

    struct gpu_buf bad_offset = b;
    bad_offset.offset = 16U * 1024U * 1024U;
    bool ok_off = true;
    uint32_t id_off = 0;
    int rc_off = wl_import_dmabuf(&c, &bad_offset, 64U, 64U, &ok_off, &id_off);
    close(c.fd);
    if (rc_off == 0 || !c.got_error || c.error_code != DMABUF_PARAMS_ERROR_OUT_OF_BOUNDS) {
        fprintf(stderr, "gpu-dmabuf-client: FAIL bad-offset rc=%d err=%d code=%u msg=%s\n", rc_off,
                (int)c.got_error, c.error_code, c.error_msg);
        gpu_buf_free(&b);
        gpu_cleanup(&g);
        return 1;
    }

    struct wl_conn c2;
    if (wl_connect_saved(&c2, runtime_dir, display_name) != 0 || wl_bind_gpu_globals(&c2) != 0) {
        fprintf(stderr, "gpu-dmabuf-client: FAIL reconnect after bad-offset error\n");
        gpu_buf_free(&b);
        gpu_cleanup(&g);
        return 1;
    }
    bool ok_after = false;
    uint32_t id_after = 0;
    if (wl_import_dmabuf(&c2, &b, 64U, 64U, &ok_after, &id_after) != 0 || !ok_after ||
        id_after == 0) {
        fprintf(stderr, "gpu-dmabuf-client: FAIL good import on fresh conn after bad-offset\n");
        gpu_buf_free(&b);
        close(c2.fd);
        gpu_cleanup(&g);
        return 1;
    }
    (void)send_simple(&c2, id_after, WL_BUFFER_DESTROY_OP, NULL, 0U, -1);
    (void)wl_roundtrip(&c2, 2000);
    printf("gpu-dmabuf-client: pass bad-import (non-dmabuf+bad-stride failed, bad-offset OutOfBounds; good import ok)\n");
    gpu_buf_free(&b);
    close(c2.fd);
    gpu_cleanup(&g);
    return 0;
}

static int run_test_dmabuf_bound(const char *runtime_dir, const char *display_name)
{
    struct gpu_ctx g;
    if (gpu_init(&g) != 0) {
        return 1;
    }
    struct wl_conn c;
    if (wl_connect_saved(&c, runtime_dir, display_name) != 0 || wl_bind_gpu_globals(&c) != 0) {
        gpu_cleanup(&g);
        return 1;
    }
    struct gpu_buf b;
    if (gpu_alloc_and_fill(&g, &b, 64U, 64U, 0.5f, 0.5f, 0.5f) != 0) {
        return 1;
    }
    uint32_t ids[MAX_DMABUF_BOUND_TEST];
    memset(ids, 0, sizeof(ids));
    for (int i = 0; i < 64; i++) {
        bool ok = false;
        if (wl_import_dmabuf(&c, &b, 64U, 64U, &ok, &ids[i]) != 0 || !ok || ids[i] == 0) {
            fprintf(stderr, "gpu-dmabuf-client: dmabuf-bound import %d unexpectedly failed\n", i);
            return 1;
        }
    }
    bool ok65 = true;
    uint32_t id65 = 0;
    if (wl_import_dmabuf(&c, &b, 64U, 64U, &ok65, &id65) != 0) {
        fprintf(stderr, "gpu-dmabuf-client: dmabuf-bound 65th import disconnected\n");
        return 1;
    }
    if (ok65) {
        fprintf(stderr, "gpu-dmabuf-client: FAIL 65th dmabuf import succeeded past bound\n");
        return 1;
    }
    if (send_simple(&c, ids[0], WL_BUFFER_DESTROY_OP, NULL, 0U, -1) != 0 ||
        wl_roundtrip(&c, IO_TIMEOUT_MS) != 0) {
        return 1;
    }
    bool ok_after = false;
    uint32_t id_after = 0;
    if (wl_import_dmabuf(&c, &b, 64U, 64U, &ok_after, &id_after) != 0 || !ok_after) {
        fprintf(stderr, "gpu-dmabuf-client: FAIL import after destroy did not recover\n");
        return 1;
    }
    (void)send_simple(&c, id_after, WL_BUFFER_DESTROY_OP, NULL, 0U, -1);
    for (int i = 1; i < 64; i++) {
        (void)send_simple(&c, ids[i], WL_BUFFER_DESTROY_OP, NULL, 0U, -1);
    }
    (void)wl_roundtrip(&c, 2000);
    printf("gpu-dmabuf-client: pass dmabuf-bound (64 ok, 65th failed, destroy+retry ok)\n");
    gpu_buf_free(&b);
    close(c.fd);
    gpu_cleanup(&g);
    return 0;
}

static int run_test_waiter_bound(const char *runtime_dir, const char *display_name)
{
    struct gpu_ctx g;
    if (gpu_init(&g) != 0) {
        return 1;
    }
    struct wl_conn c;
    if (wl_connect_saved(&c, runtime_dir, display_name) != 0 || wl_bind_gpu_globals(&c) != 0) {
        gpu_cleanup(&g);
        return 1;
    }
    struct gpu_buf b;
    if (gpu_alloc_and_fill(&g, &b, SURF_W, SURF_H, 0.2f, 0.2f, 0.2f) != 0) {
        return 1;
    }
    bool ok = false;
    if (wl_import_dmabuf(&c, &b, SURF_W, SURF_H, &ok, &b.wl_buffer_id) != 0 || !ok) {
        return 1;
    }
    uint32_t acq_h = 0, acq_id = 0, rel_h = 0, rel_id = 0;
    if (import_syncobj_timeline(&c, g.render_fd, &acq_h, &acq_id) != 0 ||
        import_syncobj_timeline(&c, g.render_fd, &rel_h, &rel_id) != 0) {
        return 1;
    }
    uint32_t surf = 0, xsurf = 0, top = 0, ssurf = 0;
    if (create_mapped_toplevel(&c, "dmabuf-wbound", "gpu-dmabuf-wbound", &surf, &xsurf, &top,
                               &ssurf) != 0) {
        return 1;
    }
    if (syncobj_signal_point(g.render_fd, acq_h, 1ULL) != 0 ||
        commit_explicit_frame(&c, surf, ssurf, b.wl_buffer_id, acq_id, 1ULL, rel_id, 2ULL, true) !=
            0 ||
        wait_frame_done(&c, IO_TIMEOUT_MS) != 0) {
        return 1;
    }
    for (int i = 0; i < MAX_WAITER_BOUND_COMMITS; i++) {
        uint64_t acq_pt = (uint64_t)(i * 2 + 3);
        uint64_t rel_pt = (uint64_t)(i * 2 + 4);
        (void)commit_explicit_frame(&c, surf, ssurf, b.wl_buffer_id, acq_id, acq_pt, rel_id, rel_pt,
                                    false);
    }
    uint64_t deadline = monotonic_ms() + IO_TIMEOUT_MS;
    for (int i = 0; i < MAX_EVENTS; i++) {
        if (c.got_error || c.disconnected) {
            break;
        }
        uint64_t now = monotonic_ms();
        if (now >= deadline) {
            break;
        }
        int rem = (int)(deadline - now);
        if (rem > 50) {
            rem = 50;
        }
        if (drain_events(&c, rem) < 0) {
            break;
        }
    }
    gpu_buf_free(&b);
    close(c.fd);
    gpu_cleanup(&g);
    if (!c.got_error || c.error_code != WL_DISPLAY_ERROR_NO_MEMORY) {
        fprintf(stderr, "gpu-dmabuf-client: FAIL waiter-bound got_error=%d code=%u msg=%s\n",
                (int)c.got_error, c.error_code, c.error_msg);
        return 1;
    }
    printf("gpu-dmabuf-client: pass waiter-bound (5th blocked commit -> NoMemory)\n");
    return 0;
}

static int run_test_kill_mid_wait(const char *runtime_dir, const char *display_name,
                                  const char *state_path)
{
    struct gpu_ctx g;
    if (gpu_init(&g) != 0) {
        return 1;
    }
    struct wl_conn c;
    if (wl_connect_saved(&c, runtime_dir, display_name) != 0 || wl_bind_gpu_globals(&c) != 0) {
        gpu_cleanup(&g);
        return 1;
    }
    struct gpu_buf b;
    if (gpu_alloc_and_fill(&g, &b, SURF_W, SURF_H, 0.3f, 0.3f, 0.3f) != 0) {
        return 1;
    }
    bool ok = false;
    if (wl_import_dmabuf(&c, &b, SURF_W, SURF_H, &ok, &b.wl_buffer_id) != 0 || !ok) {
        return 1;
    }
    uint32_t acq_h = 0, acq_id = 0, rel_h = 0, rel_id = 0;
    if (import_syncobj_timeline(&c, g.render_fd, &acq_h, &acq_id) != 0 ||
        import_syncobj_timeline(&c, g.render_fd, &rel_h, &rel_id) != 0) {
        return 1;
    }
    uint32_t surf = 0, xsurf = 0, top = 0, ssurf = 0;
    if (create_mapped_toplevel(&c, "dmabuf-kill", "gpu-dmabuf-kill", &surf, &xsurf, &top, &ssurf) !=
        0) {
        return 1;
    }
    if (syncobj_signal_point(g.render_fd, acq_h, 1ULL) != 0 ||
        commit_explicit_frame(&c, surf, ssurf, b.wl_buffer_id, acq_id, 1ULL, rel_id, 2ULL, true) !=
            0 ||
        wait_frame_done(&c, IO_TIMEOUT_MS) != 0) {
        return 1;
    }
    if (commit_explicit_frame(&c, surf, ssurf, b.wl_buffer_id, acq_id, 3ULL, rel_id, 4ULL, false) !=
            0 ||
        commit_explicit_frame(&c, surf, ssurf, b.wl_buffer_id, acq_id, 5ULL, rel_id, 6ULL, false) !=
            0) {
        return 1;
    }
    if (wl_roundtrip(&c, IO_TIMEOUT_MS) != 0) {
        return 1;
    }
    write_state(state_path, "WAITING_FOR_KILL");
    for (int i = 0; i < MAX_CTL_POLLS; i++) {
        sleep_ms(50);
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *runtime_env = getenv("XDG_RUNTIME_DIR");
    const char *display_env = getenv("WAYLAND_DISPLAY");
    char runtime_dir[128] = {0};
    char display_name[64] = {0};
    if (runtime_env) {
        snprintf(runtime_dir, sizeof(runtime_dir), "%s", runtime_env);
    }
    if (display_env) {
        snprintf(display_name, sizeof(display_name), "%s", display_env);
    }
    unsetenv("WAYLAND_DISPLAY");

    const char *mode = NULL;
    const char *ctl_path = NULL;
    const char *state_path = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--check-absent") == 0 ||
            strcmp(argv[i], "--test-bad-import") == 0 ||
            strcmp(argv[i], "--test-dmabuf-bound") == 0 ||
            strcmp(argv[i], "--test-waiter-bound") == 0 ||
            strcmp(argv[i], "--test-kill-mid-wait") == 0) {
            mode = argv[i];
        } else if (strcmp(argv[i], "--role") == 0 && i + 1 < argc) {
            mode = argv[++i];
        } else if (strcmp(argv[i], "--ctl") == 0 && i + 1 < argc) {
            ctl_path = argv[++i];
        } else if (strcmp(argv[i], "--state") == 0 && i + 1 < argc) {
            state_path = argv[++i];
        }
    }
    if (!mode) {
        fprintf(stderr, "gpu-dmabuf-client: missing mode\n");
        return 2;
    }
    if (strcmp(mode, "--check-absent") == 0) {
        return run_check_absent(runtime_dir, display_name);
    }
    if (strcmp(mode, "surface-a") == 0) {
        return run_surface_a(runtime_dir, display_name, ctl_path, state_path);
    }
    if (strcmp(mode, "surface-b") == 0) {
        return run_surface_b(runtime_dir, display_name, ctl_path, state_path);
    }
    if (strcmp(mode, "--test-bad-import") == 0) {
        return run_test_bad_import(runtime_dir, display_name);
    }
    if (strcmp(mode, "--test-dmabuf-bound") == 0) {
        return run_test_dmabuf_bound(runtime_dir, display_name);
    }
    if (strcmp(mode, "--test-waiter-bound") == 0) {
        return run_test_waiter_bound(runtime_dir, display_name);
    }
    if (strcmp(mode, "--test-kill-mid-wait") == 0) {
        return run_test_kill_mid_wait(runtime_dir, display_name, state_path);
    }
    fprintf(stderr, "gpu-dmabuf-client: unknown mode %s\n", mode);
    return 2;
}
