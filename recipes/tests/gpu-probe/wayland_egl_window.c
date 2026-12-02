#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-client.h>
#include <wayland-egl.h>
#include "xdg-shell-client-protocol.h"

enum {
    WAYLAND_EGL_DEFAULT_WIDTH = 256,
    WAYLAND_EGL_DEFAULT_HEIGHT = 256,
    WAYLAND_EGL_DEFAULT_FRAMES = 24,
    WAYLAND_EGL_MAX_FRAMES = 128,
    WAYLAND_EGL_MAX_CONFIGURE_ROUNDS = 64,
};

struct wl_probe_state {
    struct wl_compositor *compositor;
    struct xdg_wm_base *wm_base;
    int dmabuf_global;
    uint32_t dmabuf_version;
    int configured;
    int width;
    int height;
};

static void
registry_handle_global(void *data, struct wl_registry *registry,
                       uint32_t name, const char *interface, uint32_t version)
{
    struct wl_probe_state *state = data;
    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        uint32_t bind_ver = version < 4 ? version : 4;
        state->compositor = wl_registry_bind(registry, name, &wl_compositor_interface, bind_ver);
    } else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
        uint32_t bind_ver = version < 2 ? version : 2;
        state->wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface, bind_ver);
    } else if (strcmp(interface, "zwp_linux_dmabuf_v1") == 0) {
        state->dmabuf_global = 1;
        state->dmabuf_version = version;
    }
}

static void
registry_handle_global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)data;
    (void)registry;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_handle_global,
    .global_remove = registry_handle_global_remove,
};

static void
wm_base_handle_ping(void *data, struct xdg_wm_base *wm_base, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
    .ping = wm_base_handle_ping,
};

static void
xdg_surface_handle_configure(void *data, struct xdg_surface *xdg_surface, uint32_t serial)
{
    struct wl_probe_state *state = data;
    xdg_surface_ack_configure(xdg_surface, serial);
    state->configured = 1;
}

static const struct xdg_surface_listener xdg_surface_listener = {
    .configure = xdg_surface_handle_configure,
};

static void
xdg_toplevel_handle_configure(void *data, struct xdg_toplevel *toplevel,
                              int32_t width, int32_t height, struct wl_array *states)
{
    struct wl_probe_state *state = data;
    (void)toplevel;
    (void)states;
    if (width > 0 && height > 0) {
        state->width = width;
        state->height = height;
    }
}

static void
xdg_toplevel_handle_close(void *data, struct xdg_toplevel *toplevel)
{
    (void)data;
    (void)toplevel;
}

static const struct xdg_toplevel_listener xdg_toplevel_listener = {
    .configure = xdg_toplevel_handle_configure,
    .close = xdg_toplevel_handle_close,
};

static int
query_device_software(EGLDisplay display)
{
    PFNEGLQUERYDISPLAYATTRIBEXTPROC query_display_attrib =
        (PFNEGLQUERYDISPLAYATTRIBEXTPROC)eglGetProcAddress("eglQueryDisplayAttribEXT");
    PFNEGLQUERYDEVICESTRINGEXTPROC query_device_string =
        (PFNEGLQUERYDEVICESTRINGEXTPROC)eglGetProcAddress("eglQueryDeviceStringEXT");
    if (!query_display_attrib || !query_device_string) {
        return -1;
    }
    EGLAttrib device_attrib = 0;
    if (!query_display_attrib(display, EGL_DEVICE_EXT, &device_attrib)) {
        return -1;
    }
    EGLDeviceEXT device = (EGLDeviceEXT)device_attrib;
    if (device == EGL_NO_DEVICE_EXT) {
        return -1;
    }
    const char *exts = query_device_string(device, EGL_EXTENSIONS);
    if (!exts) {
        return -1;
    }
    return strstr(exts, "EGL_MESA_device_software") != NULL ? 1 : 0;
}

int
wayland_egl_window(int frame_count)
{
    if (frame_count <= 0) {
        frame_count = WAYLAND_EGL_DEFAULT_FRAMES;
    }
    if (frame_count > WAYLAND_EGL_MAX_FRAMES) {
        fprintf(stderr, "GPU_ERROR frames %d exceeds max %d\n",
                frame_count, WAYLAND_EGL_MAX_FRAMES);
        return 1;
    }

    struct wl_display *wl = wl_display_connect(NULL);
    if (!wl) {
        fputs("GPU_ERROR wl_display_connect failed\n", stderr);
        return 1;
    }

    struct wl_probe_state state;
    memset(&state, 0, sizeof(state));
    state.width = WAYLAND_EGL_DEFAULT_WIDTH;
    state.height = WAYLAND_EGL_DEFAULT_HEIGHT;

    struct wl_registry *registry = wl_display_get_registry(wl);
    if (!registry) {
        fputs("GPU_ERROR wl_display_get_registry failed\n", stderr);
        wl_display_disconnect(wl);
        return 1;
    }
    wl_registry_add_listener(registry, &registry_listener, &state);
    if (wl_display_roundtrip(wl) < 0) {
        fputs("GPU_ERROR initial wl_display_roundtrip failed\n", stderr);
        wl_registry_destroy(registry);
        wl_display_disconnect(wl);
        return 1;
    }

    if (!state.compositor || !state.wm_base) {
        fputs("GPU_ERROR missing wl_compositor or xdg_wm_base\n", stderr);
        if (state.wm_base)
            xdg_wm_base_destroy(state.wm_base);
        if (state.compositor)
            wl_compositor_destroy(state.compositor);
        wl_registry_destroy(registry);
        wl_display_disconnect(wl);
        return 1;
    }
    xdg_wm_base_add_listener(state.wm_base, &wm_base_listener, &state);

    struct wl_surface *wl_surface = wl_compositor_create_surface(state.compositor);
    struct xdg_surface *xdg_surface = wl_surface
        ? xdg_wm_base_get_xdg_surface(state.wm_base, wl_surface)
        : NULL;
    struct xdg_toplevel *xdg_toplevel = xdg_surface
        ? xdg_surface_get_toplevel(xdg_surface)
        : NULL;
    if (!wl_surface || !xdg_surface || !xdg_toplevel) {
        fputs("GPU_ERROR failed to create xdg_toplevel\n", stderr);
        if (xdg_toplevel)
            xdg_toplevel_destroy(xdg_toplevel);
        if (xdg_surface)
            xdg_surface_destroy(xdg_surface);
        if (wl_surface)
            wl_surface_destroy(wl_surface);
        xdg_wm_base_destroy(state.wm_base);
        wl_compositor_destroy(state.compositor);
        wl_registry_destroy(registry);
        wl_display_disconnect(wl);
        return 1;
    }

    xdg_surface_add_listener(xdg_surface, &xdg_surface_listener, &state);
    xdg_toplevel_add_listener(xdg_toplevel, &xdg_toplevel_listener, &state);
    xdg_toplevel_set_app_id(xdg_toplevel, "gpu-probe-wayland-egl");
    xdg_toplevel_set_title(xdg_toplevel, "gpu-probe-wayland-egl");
    wl_surface_commit(wl_surface);

    for (int i = 0; i < WAYLAND_EGL_MAX_CONFIGURE_ROUNDS && !state.configured; i++) {
        if (wl_display_dispatch(wl) < 0) {
            break;
        }
    }
    if (!state.configured) {
        fputs("GPU_ERROR xdg_surface configure timed out\n", stderr);
        xdg_toplevel_destroy(xdg_toplevel);
        xdg_surface_destroy(xdg_surface);
        wl_surface_destroy(wl_surface);
        xdg_wm_base_destroy(state.wm_base);
        wl_compositor_destroy(state.compositor);
        wl_registry_destroy(registry);
        wl_display_disconnect(wl);
        return 1;
    }
    assert(state.width > 0 && state.height > 0);

    EGLDisplay display = eglGetDisplay((EGLNativeDisplayType)wl);
    int get_display_ok = display != EGL_NO_DISPLAY ? 1 : 0;
    printf("GPU_WAYLAND_EGL_WINDOW_PROBE get_display_ok=%d dmabuf_global=%d dmabuf_version=%u\n",
           get_display_ok, state.dmabuf_global, state.dmabuf_version);
    if (display == EGL_NO_DISPLAY) {
        display = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, wl, NULL);
    }
    EGLint major = 0, minor = 0;
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, &major, &minor)) {
        fprintf(stderr, "GPU_ERROR wayland EGL initialize failed: %#x\n", eglGetError());
        xdg_toplevel_destroy(xdg_toplevel);
        xdg_surface_destroy(xdg_surface);
        wl_surface_destroy(wl_surface);
        xdg_wm_base_destroy(state.wm_base);
        wl_compositor_destroy(state.compositor);
        wl_registry_destroy(registry);
        wl_display_disconnect(wl);
        return 1;
    }

    int device_software = query_device_software(display);
    const char *vendor = eglQueryString(display, EGL_VENDOR);
    const EGLint config_attrs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig config;
    EGLint count = 0;
    if (!eglBindAPI(EGL_OPENGL_API) ||
        !eglChooseConfig(display, config_attrs, &config, 1, &count) ||
        count != 1) {
        fprintf(stderr, "GPU_ERROR wayland EGL window config failed: %#x\n", eglGetError());
        eglTerminate(display);
        xdg_toplevel_destroy(xdg_toplevel);
        xdg_surface_destroy(xdg_surface);
        wl_surface_destroy(wl_surface);
        xdg_wm_base_destroy(state.wm_base);
        wl_compositor_destroy(state.compositor);
        wl_registry_destroy(registry);
        wl_display_disconnect(wl);
        return 1;
    }

    struct wl_egl_window *egl_win = wl_egl_window_create(wl_surface, state.width, state.height);
    if (!egl_win) {
        fputs("GPU_ERROR wl_egl_window_create failed\n", stderr);
        eglTerminate(display);
        xdg_toplevel_destroy(xdg_toplevel);
        xdg_surface_destroy(xdg_surface);
        wl_surface_destroy(wl_surface);
        xdg_wm_base_destroy(state.wm_base);
        wl_compositor_destroy(state.compositor);
        wl_registry_destroy(registry);
        wl_display_disconnect(wl);
        return 1;
    }

    EGLSurface surface = eglCreateWindowSurface(display, config, (EGLNativeWindowType)egl_win, NULL);
    EGLContext context = surface != EGL_NO_SURFACE
        ? eglCreateContext(display, config, EGL_NO_CONTEXT, NULL)
        : EGL_NO_CONTEXT;
    if (surface == EGL_NO_SURFACE || context == EGL_NO_CONTEXT ||
        !eglMakeCurrent(display, surface, surface, context)) {
        fprintf(stderr, "GPU_ERROR wayland EGL window surface/context failed: %#x\n", eglGetError());
        if (context != EGL_NO_CONTEXT)
            eglDestroyContext(display, context);
        if (surface != EGL_NO_SURFACE)
            eglDestroySurface(display, surface);
        wl_egl_window_destroy(egl_win);
        eglTerminate(display);
        xdg_toplevel_destroy(xdg_toplevel);
        xdg_surface_destroy(xdg_surface);
        wl_surface_destroy(wl_surface);
        xdg_wm_base_destroy(state.wm_base);
        wl_compositor_destroy(state.compositor);
        wl_registry_destroy(registry);
        wl_display_disconnect(wl);
        return 1;
    }

    const char *renderer = (const char *)glGetString(GL_RENDERER);
    const char *gl_version = (const char *)glGetString(GL_VERSION);
    static const unsigned char clear_rgba[4] = {0x22, 0x88, 0xcc, 0xff};
    unsigned char pixel[4] = {0, 0, 0, 0};
    int swap_ok = 1;

    glViewport(0, 0, state.width, state.height);
    glDisable(GL_DITHER);
    for (int f = 0; f < frame_count; f++) {
        glClearColor(clear_rgba[0] / 255.0f, clear_rgba[1] / 255.0f,
                     clear_rgba[2] / 255.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        if (f == 0) {
            glFinish();
            glReadPixels(state.width / 2, state.height / 2, 1, 1,
                         GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        }
        if (!eglSwapBuffers(display, surface)) {
            fprintf(stderr, "GPU_ERROR eglSwapBuffers failed on frame %d: %#x\n", f, eglGetError());
            swap_ok = 0;
            break;
        }
        wl_display_dispatch_pending(wl);
        if (wl_display_roundtrip(wl) < 0) {
            fprintf(stderr, "GPU_ERROR wl_display_roundtrip failed on frame %d\n", f);
            swap_ok = 0;
            break;
        }
    }

    printf("GPU_WAYLAND_EGL_WINDOW egl=%d.%d vendor=\"%s\" renderer=\"%s\" gl_version=\"%s\" device_software=%d frames=%d size=%dx%d readback=%u,%u,%u,%u\n",
           major, minor,
           vendor ? vendor : "",
           renderer ? renderer : "",
           gl_version ? gl_version : "",
           device_software,
           frame_count,
           state.width, state.height,
           pixel[0], pixel[1], pixel[2], pixel[3]);

    eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(display, context);
    eglDestroySurface(display, surface);
    wl_egl_window_destroy(egl_win);
    eglTerminate(display);
    xdg_toplevel_destroy(xdg_toplevel);
    xdg_surface_destroy(xdg_surface);
    wl_surface_destroy(wl_surface);
    xdg_wm_base_destroy(state.wm_base);
    wl_compositor_destroy(state.compositor);
    wl_registry_destroy(registry);
    wl_display_disconnect(wl);

    if (!swap_ok || !renderer || renderer[0] == '\0' || memcmp(pixel, clear_rgba, 4) != 0) {
        return 1;
    }
    puts("GPU_WAYLAND_EGL_WINDOW_OK");
    return 0;
}
