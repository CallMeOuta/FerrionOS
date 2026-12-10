#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define TAG "gpu-probe-hostile"

#define IOC_NR(dir, type, nr, size) \
    ((unsigned long)(((unsigned long)(dir) << 30) | ((unsigned long)(size) << 16) | ((unsigned long)(type) << 8) | (nr)))
#define DRM_IOW(nr, t) IOC_NR(1, 'd', nr, sizeof(t))
#define DRM_IOWR(nr, t) IOC_NR(3, 'd', nr, sizeof(t))
#define SYNC_IOWR(nr, t) IOC_NR(3, '>', nr, sizeof(t))

#define DRM_CAP_SYNCOBJ 19
#define DRM_RDWR O_RDWR
#define PAGE_BYTES 4096UL
#define BLOB_OFFSET_SHIFT 40U

struct drm_get_cap {
    uint64_t capability;
    uint64_t value;
};

struct drm_gem_close {
    uint32_t handle;
    uint32_t pad;
};

struct drm_prime_handle {
    uint32_t handle;
    uint32_t flags;
    int32_t fd;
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

struct drm_mode_create_dumb {
    uint32_t height;
    uint32_t width;
    uint32_t bpp;
    uint32_t flags;
    uint32_t handle;
    uint32_t pitch;
    uint64_t size;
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

struct drm_mode_crtc {
    uint64_t set_connectors_ptr;
    uint32_t count_connectors;
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t x;
    uint32_t y;
    uint32_t gamma_size;
    uint32_t mode_valid;
    uint8_t mode[68];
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

struct drm_virtgpu_map {
    uint64_t offset;
    uint32_t handle;
    uint32_t pad;
};

struct drm_virtgpu_execbuffer_syncobj {
    uint32_t handle;
    uint32_t flags;
    uint64_t point;
};

struct drm_virtgpu_execbuffer {
    uint32_t flags;
    uint32_t size;
    uint64_t command;
    uint64_t bo_handles;
    uint32_t num_bo_handles;
    int32_t fence_fd;
    uint32_t ring_idx;
    uint32_t syncobj_stride;
    uint32_t num_in_syncobjs;
    uint32_t num_out_syncobjs;
    uint64_t in_syncobjs;
    uint64_t out_syncobjs;
};

struct drm_virtgpu_getparam {
    uint64_t param;
    uint64_t value;
};

struct drm_virtgpu_resource_info {
    uint32_t bo_handle;
    uint32_t res_handle;
    uint32_t size;
    uint32_t blob_mem;
};

struct drm_virtgpu_3d_wait {
    uint32_t handle;
    uint32_t flags;
};

struct drm_virtgpu_get_caps {
    uint32_t cap_set_id;
    uint32_t cap_set_ver;
    uint64_t addr;
    uint32_t size;
    uint32_t pad;
};

struct drm_virtgpu_resource_create_blob {
    uint32_t blob_mem;
    uint32_t blob_flags;
    uint32_t bo_handle;
    uint32_t res_handle;
    uint64_t size;
    uint32_t pad;
    uint32_t cmd_size;
    uint64_t cmd;
    uint64_t blob_id;
    uint32_t blob_hints;
    uint32_t pad2;
};

struct drm_virtgpu_context_set_param {
    uint64_t param;
    uint64_t value;
};

struct drm_virtgpu_context_init {
    uint32_t num_params;
    uint32_t pad;
    uint64_t ctx_set_params;
};

struct drm_syncobj_create {
    uint32_t handle;
    uint32_t flags;
};

struct drm_syncobj_destroy {
    uint32_t handle;
    uint32_t pad;
};

struct drm_syncobj_handle {
    uint32_t handle;
    uint32_t flags;
    int32_t fd;
    uint32_t pad;
    uint64_t point;
};

struct drm_syncobj_transfer {
    uint32_t src_handle;
    uint32_t dst_handle;
    uint64_t src_point;
    uint64_t dst_point;
    uint32_t flags;
    uint32_t pad;
};

struct drm_syncobj_wait {
    uint64_t handles;
    int64_t timeout_nsec;
    uint32_t count_handles;
    uint32_t flags;
    uint32_t first_signaled;
    uint32_t pad;
    uint64_t deadline_nsec;
};

struct drm_syncobj_timeline_wait {
    uint64_t handles;
    uint64_t points;
    int64_t timeout_nsec;
    uint32_t count_handles;
    uint32_t flags;
    uint32_t first_signaled;
    uint32_t pad;
    uint64_t deadline_nsec;
};

struct drm_syncobj_array {
    uint64_t handles;
    uint32_t count_handles;
    uint32_t pad;
};

struct drm_syncobj_timeline_array {
    uint64_t handles;
    uint64_t points;
    uint32_t count_handles;
    uint32_t flags;
};

struct sync_merge_data {
    char name[32];
    int32_t fd2;
    int32_t fence;
    uint32_t flags;
    uint32_t pad;
};

struct sync_fence_info {
    char obj_name[32];
    char driver_name[32];
    int32_t status;
    uint32_t flags;
    uint64_t timestamp_ns;
};

struct sync_file_info {
    char name[32];
    int32_t status;
    uint32_t flags;
    uint32_t num_fences;
    uint32_t pad;
    uint64_t sync_fence_info;
};

struct sync_set_deadline {
    uint64_t deadline_ns;
    uint64_t pad;
};

struct drm_mode_crtc_page_flip {
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t flags;
    uint32_t reserved;
    uint64_t user_data;
};

struct drm_mode_map_dumb {
    uint32_t handle;
    uint32_t pad;
    uint64_t offset;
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

#define DRM_IOCTL_GET_CAP DRM_IOWR(0x0c, struct drm_get_cap)
#define DRM_IOCTL_GEM_CLOSE DRM_IOW(0x09, struct drm_gem_close)
#define DRM_IOCTL_PRIME_HANDLE_TO_FD DRM_IOWR(0x2d, struct drm_prime_handle)
#define DRM_IOCTL_PRIME_FD_TO_HANDLE DRM_IOWR(0x2e, struct drm_prime_handle)
#define DRM_IOCTL_MODE_GETRESOURCES DRM_IOWR(0xa0, struct drm_mode_card_res)
#define DRM_IOCTL_MODE_SETCRTC DRM_IOWR(0xa2, struct drm_mode_crtc)
#define DRM_IOCTL_MODE_CURSOR DRM_IOWR(0xa3, struct drm_mode_cursor)
#define DRM_IOCTL_MODE_PAGE_FLIP DRM_IOWR(0xb0, struct drm_mode_crtc_page_flip)
#define DRM_IOCTL_MODE_CREATE_DUMB DRM_IOWR(0xb2, struct drm_mode_create_dumb)
#define DRM_IOCTL_MODE_MAP_DUMB DRM_IOWR(0xb3, struct drm_mode_map_dumb)
#define DRM_IOCTL_MODE_SETPLANE DRM_IOWR(0xb7, struct drm_mode_set_plane)
#define DRM_IOCTL_MODE_ADDFB2 DRM_IOWR(0xb8, struct drm_mode_fb_cmd2)
#define DRM_IOCTL_SYNCOBJ_CREATE DRM_IOWR(0xbf, struct drm_syncobj_create)
#define DRM_IOCTL_SYNCOBJ_DESTROY DRM_IOWR(0xc0, struct drm_syncobj_destroy)
#define DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD DRM_IOWR(0xc1, struct drm_syncobj_handle)
#define DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE DRM_IOWR(0xc2, struct drm_syncobj_handle)
#define DRM_IOCTL_SYNCOBJ_WAIT DRM_IOWR(0xc3, struct drm_syncobj_wait)
#define DRM_IOCTL_SYNCOBJ_RESET DRM_IOWR(0xc4, struct drm_syncobj_array)
#define DRM_IOCTL_SYNCOBJ_SIGNAL DRM_IOWR(0xc5, struct drm_syncobj_array)
#define DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT DRM_IOWR(0xca, struct drm_syncobj_timeline_wait)
#define DRM_IOCTL_SYNCOBJ_QUERY DRM_IOWR(0xcb, struct drm_syncobj_timeline_array)
#define DRM_IOCTL_SYNCOBJ_TRANSFER DRM_IOWR(0xcc, struct drm_syncobj_transfer)
#define DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL DRM_IOWR(0xcd, struct drm_syncobj_timeline_array)

#define DRM_IOCTL_VIRTGPU_MAP DRM_IOWR(0x41, struct drm_virtgpu_map)
#define DRM_IOCTL_VIRTGPU_EXECBUFFER DRM_IOWR(0x42, struct drm_virtgpu_execbuffer)
#define DRM_IOCTL_VIRTGPU_GETPARAM DRM_IOWR(0x43, struct drm_virtgpu_getparam)
#define DRM_IOCTL_VIRTGPU_RESOURCE_INFO DRM_IOWR(0x45, struct drm_virtgpu_resource_info)
#define DRM_IOCTL_VIRTGPU_WAIT DRM_IOWR(0x48, struct drm_virtgpu_3d_wait)
#define DRM_IOCTL_VIRTGPU_GET_CAPS DRM_IOWR(0x49, struct drm_virtgpu_get_caps)
#define DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB DRM_IOWR(0x4a, struct drm_virtgpu_resource_create_blob)
#define DRM_IOCTL_VIRTGPU_CONTEXT_INIT DRM_IOWR(0x4b, struct drm_virtgpu_context_init)

#define SYNC_IOC_MERGE SYNC_IOWR(3, struct sync_merge_data)
#define SYNC_IOC_FILE_INFO SYNC_IOWR(4, struct sync_file_info)
#define SYNC_IOC_SET_DEADLINE SYNC_IOWR(5, struct sync_set_deadline)

#define VIRTGPU_CONTEXT_PARAM_CAPSET_ID 1
#define VIRTGPU_CONTEXT_PARAM_NUM_RINGS 2
#define VIRTGPU_CONTEXT_PARAM_POLL_RINGS_MASK 3
#define VIRTGPU_CONTEXT_PARAM_DEBUG_NAME 4
#define VIRTGPU_BLOB_MEM_HOST3D 0x0002
#define VIRTGPU_BLOB_FLAG_USE_MAPPABLE 0x0001
#define VIRTGPU_BLOB_FLAG_USE_SHAREABLE 0x0002
#define VIRTGPU_BLOB_FLAG_USE_CROSS_DEVICE 0x0004
#define VIRTGPU_EXECBUF_FENCE_FD_IN 0x01
#define VIRTGPU_EXECBUF_FENCE_FD_OUT 0x02
#define VIRTGPU_EXECBUF_RING_IDX 0x04
#define DRM_SYNCOBJ_CREATE_SIGNALED (1U << 0)
#define DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE (1U << 0)
#define DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_TIMELINE (1U << 1)
#define DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE (1U << 0)
#define DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_TIMELINE (1U << 1)
#define CAPSET_VENUS 4

static int failures;
static int checks;

static void record_pass(const char *name)
{
    checks += 1;
    printf(TAG ": pass %s\n", name);
}

static void record_fail(const char *name, const char *detail)
{
    checks += 1;
    failures += 1;
    printf(TAG ": FAIL %s: %s\n", name, detail);
}

static void expect_err(const char *name, int rc, int expected1, int expected2)
{
    char buf[128];
    if (rc == 0) {
        record_fail(name, "unexpected success");
        return;
    }
    if (errno == expected1 || (expected2 != 0 && errno == expected2)) {
        record_pass(name);
        return;
    }
    snprintf(buf, sizeof(buf), "errno=%d (%s), expected %d/%d", errno, strerror(errno), expected1, expected2);
    record_fail(name, buf);
}

static int find_gpu_scheme(char *out, size_t out_len)
{
    DIR *dir = opendir("/scheme");
    if (!dir) {
        return -1;
    }
    struct dirent *ent;
    int found = -1;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "gpu.", 4) == 0) {
            snprintf(out, out_len, "/scheme/%s", ent->d_name);
            found = 0;
            break;
        }
    }
    closedir(dir);
    return found;
}

static int init_venus_ctx(int fd, const char *label)
{
    struct drm_virtgpu_context_set_param params[3];
    memset(params, 0, sizeof(params));
    params[0].param = VIRTGPU_CONTEXT_PARAM_CAPSET_ID;
    params[0].value = CAPSET_VENUS;
    params[1].param = VIRTGPU_CONTEXT_PARAM_NUM_RINGS;
    params[1].value = 64;
    params[2].param = VIRTGPU_CONTEXT_PARAM_DEBUG_NAME;
    params[2].value = (uint64_t)(uintptr_t)label;

    struct drm_virtgpu_context_init init;
    memset(&init, 0, sizeof(init));
    init.num_params = 3;
    init.ctx_set_params = (uint64_t)(uintptr_t)params;
    return ioctl(fd, DRM_IOCTL_VIRTGPU_CONTEXT_INIT, &init);
}

int main(void)
{
    char gpu_path[128];
    if (find_gpu_scheme(gpu_path, sizeof(gpu_path)) != 0) {
        printf(TAG ": FAIL open: no /scheme/gpu.* present\n");
        return 1;
    }

    char bad_sub[160];
    snprintf(bad_sub, sizeof(bad_sub), "%s/subpath", gpu_path);
    int bad_fd = open(bad_sub, O_RDWR);
    if (bad_fd >= 0) {
        close(bad_fd);
        record_fail("bad-subpath-open", "unexpectedly opened subpath");
    } else {
        expect_err("bad-subpath-open", -1, ENOENT, EINVAL);
    }

    int fd = open(gpu_path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        printf(TAG ": FAIL open %s: %s\n", gpu_path, strerror(errno));
        return 1;
    }
    record_pass("open-render-handle");

    {
        struct drm_virtgpu_resource_create_blob cb;
        memset(&cb, 0, sizeof(cb));
        cb.blob_mem = VIRTGPU_BLOB_MEM_HOST3D;
        cb.blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE;
        cb.size = PAGE_BYTES;
        expect_err("blob-before-ctx", ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb), EINVAL, 0);

        struct drm_virtgpu_execbuffer eb;
        memset(&eb, 0, sizeof(eb));
        expect_err("execbuf-before-ctx", ioctl(fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb), EINVAL, 0);

        struct drm_virtgpu_map mp;
        memset(&mp, 0, sizeof(mp));
        mp.handle = 0xdeadbeefU;
        expect_err("map-bad-handle", ioctl(fd, DRM_IOCTL_VIRTGPU_MAP, &mp), ENOENT, 0);

        struct drm_virtgpu_resource_info ri;
        memset(&ri, 0, sizeof(ri));
        ri.bo_handle = 0xdeadbeefU;
        expect_err("resinfo-bad-handle", ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &ri), ENOENT, 0);

        struct drm_virtgpu_3d_wait wt;
        memset(&wt, 0, sizeof(wt));
        wt.handle = 0;
        expect_err("wait-zero-handle", ioctl(fd, DRM_IOCTL_VIRTGPU_WAIT, &wt), ENOENT, 0);
        wt.handle = 1;
        wt.flags = 0x2;
        expect_err("wait-bad-flags", ioctl(fd, DRM_IOCTL_VIRTGPU_WAIT, &wt), EINVAL, 0);
    }

    {
        struct drm_get_cap cap;
        memset(&cap, 0, sizeof(cap));
        cap.capability = 0xffffffffffffffffULL;
        expect_err("getcap-overflow", ioctl(fd, DRM_IOCTL_GET_CAP, &cap), EINVAL, 0);
        cap.capability = 9999;
        expect_err("getcap-unknown", ioctl(fd, DRM_IOCTL_GET_CAP, &cap), EINVAL, 0);

        int val = 0;
        struct drm_virtgpu_getparam gp;
        memset(&gp, 0, sizeof(gp));
        gp.param = 9;
        gp.value = (uint64_t)(uintptr_t)&val;
        expect_err("getparam-blob-align", ioctl(fd, DRM_IOCTL_VIRTGPU_GETPARAM, &gp), ENOENT, 0);
        gp.param = 9999;
        expect_err("getparam-unknown", ioctl(fd, DRM_IOCTL_VIRTGPU_GETPARAM, &gp), EINVAL, 0);

        uint8_t capbuf[64];
        struct drm_virtgpu_get_caps gc;
        memset(&gc, 0, sizeof(gc));
        gc.cap_set_id = CAPSET_VENUS;
        gc.addr = (uint64_t)(uintptr_t)capbuf;
        gc.size = 0;
        expect_err("getcaps-zero-size", ioctl(fd, DRM_IOCTL_VIRTGPU_GET_CAPS, &gc), EINVAL, 0);
        gc.cap_set_id = 63;
        gc.size = sizeof(capbuf);
        expect_err("getcaps-bad-id", ioctl(fd, DRM_IOCTL_VIRTGPU_GET_CAPS, &gc), EINVAL, 0);
        gc.cap_set_id = CAPSET_VENUS;
        gc.cap_set_ver = 99;
        expect_err("getcaps-bad-ver", ioctl(fd, DRM_IOCTL_VIRTGPU_GET_CAPS, &gc), EINVAL, 0);
    }

    {
        struct drm_mode_card_res res;
        memset(&res, 0, sizeof(res));
        expect_err("kms-getresources-eacces", ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res), EACCES, 0);

        struct drm_mode_create_dumb dumb;
        memset(&dumb, 0, sizeof(dumb));
        dumb.width = 64;
        dumb.height = 64;
        dumb.bpp = 32;
        expect_err("kms-create-dumb-eacces", ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb), EACCES, 0);

        struct drm_mode_fb_cmd2 fb2;
        memset(&fb2, 0, sizeof(fb2));
        expect_err("kms-addfb2-eacces", ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &fb2), EACCES, 0);

        struct drm_mode_crtc crtc;
        memset(&crtc, 0, sizeof(crtc));
        expect_err("kms-setcrtc-eacces", ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &crtc), EACCES, 0);

        struct drm_mode_set_plane plane;
        memset(&plane, 0, sizeof(plane));
        expect_err("kms-setplane-eacces", ioctl(fd, DRM_IOCTL_MODE_SETPLANE, &plane), EACCES, 0);

        struct drm_mode_crtc_page_flip flip;
        memset(&flip, 0, sizeof(flip));
        expect_err("kms-page-flip-eacces", ioctl(fd, DRM_IOCTL_MODE_PAGE_FLIP, &flip), EACCES, 0);

        struct drm_mode_map_dumb md;
        memset(&md, 0, sizeof(md));
        expect_err("kms-map-dumb-eacces", ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &md), EACCES, 0);

        struct drm_mode_cursor cur;
        memset(&cur, 0, sizeof(cur));
        expect_err("kms-cursor-eacces", ioctl(fd, DRM_IOCTL_MODE_CURSOR, &cur), EACCES, 0);
    }

    {
        struct drm_virtgpu_context_set_param params[5];
        struct drm_virtgpu_context_init init;
        memset(params, 0, sizeof(params));
        memset(&init, 0, sizeof(init));
        init.num_params = 5;
        init.ctx_set_params = (uint64_t)(uintptr_t)params;
        expect_err("ctx-too-many-params", ioctl(fd, DRM_IOCTL_VIRTGPU_CONTEXT_INIT, &init), EINVAL, 0);

        init.num_params = 1;
        params[0].param = VIRTGPU_CONTEXT_PARAM_CAPSET_ID;
        params[0].value = 64;
        expect_err("ctx-bad-capset", ioctl(fd, DRM_IOCTL_VIRTGPU_CONTEXT_INIT, &init), EINVAL, 0);

        params[0].param = VIRTGPU_CONTEXT_PARAM_NUM_RINGS;
        params[0].value = 65;
        expect_err("ctx-too-many-rings", ioctl(fd, DRM_IOCTL_VIRTGPU_CONTEXT_INIT, &init), EINVAL, 0);

        params[0].param = VIRTGPU_CONTEXT_PARAM_POLL_RINGS_MASK;
        params[0].value = 1;
        expect_err("ctx-nonzero-poll-mask", ioctl(fd, DRM_IOCTL_VIRTGPU_CONTEXT_INIT, &init), EINVAL, 0);

        params[0].param = 0x9999;
        params[0].value = 0;
        expect_err("ctx-unknown-param", ioctl(fd, DRM_IOCTL_VIRTGPU_CONTEXT_INIT, &init), EINVAL, 0);

        init.num_params = 2;
        params[0].param = VIRTGPU_CONTEXT_PARAM_CAPSET_ID;
        params[0].value = CAPSET_VENUS;
        params[1].param = VIRTGPU_CONTEXT_PARAM_CAPSET_ID;
        params[1].value = CAPSET_VENUS;
        expect_err("ctx-dup-capset", ioctl(fd, DRM_IOCTL_VIRTGPU_CONTEXT_INIT, &init), EINVAL, 0);

        if (init_venus_ctx(fd, "hostile\x01\x7fprobe") != 0) {
            record_fail("ctx-valid-init", strerror(errno));
        } else {
            record_pass("ctx-valid-init");
        }
        expect_err("ctx-double-init", init_venus_ctx(fd, "hostile2"), EEXIST, 0);
    }

    uint32_t valid_bo = 0;
    uint64_t valid_off = 0;
    {
        struct drm_virtgpu_resource_create_blob cb;
        memset(&cb, 0, sizeof(cb));
        cb.blob_mem = VIRTGPU_BLOB_MEM_HOST3D;
        cb.blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE;
        cb.size = 0;
        expect_err("blob-zero-size", ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb), EINVAL, 0);

        cb.size = UINT64_MAX;
        expect_err("blob-u64max-size", ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb), EINVAL, ENOMEM);

        cb.size = (1ULL << BLOB_OFFSET_SHIFT) + PAGE_BYTES;
        expect_err("blob-over-offset-mask", ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb), EINVAL, ENOMEM);

        cb.size = 8ULL * 1024ULL * 1024ULL * 1024ULL;
        expect_err("blob-over-window", ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb), ENOMEM, EINVAL);

        cb.size = PAGE_BYTES;
        cb.pad = 1;
        expect_err("blob-nonzero-pad", ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb), EINVAL, 0);
        cb.pad = 0;
        cb.pad2 = 1;
        expect_err("blob-nonzero-pad2", ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb), EINVAL, 0);
        cb.pad2 = 0;

        cb.blob_flags = 0x80;
        expect_err("blob-bad-flags", ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb), EINVAL, 0);
        cb.blob_flags = VIRTGPU_BLOB_FLAG_USE_CROSS_DEVICE;
        expect_err("blob-cross-device-flag", ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb), EINVAL, 0);
        cb.blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE;
        cb.blob_hints = 0x2;
        expect_err("blob-bad-hints", ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb), EINVAL, 0);
        cb.blob_hints = 0;

        cb.blob_mem = 1;
        expect_err("blob-bad-mem", ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb), EINVAL, 0);
        cb.blob_mem = VIRTGPU_BLOB_MEM_HOST3D;

        uint8_t *big_cmd = calloc(1, 65537);
        if (big_cmd) {
            cb.cmd = (uint64_t)(uintptr_t)big_cmd;
            cb.cmd_size = 65537;
            expect_err("blob-oversized-cmd", ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb), EINVAL, 0);
            free(big_cmd);
        }
        cb.cmd = 0;
        cb.cmd_size = 0;

        cb.blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE | VIRTGPU_BLOB_FLAG_USE_SHAREABLE;
        cb.size = PAGE_BYTES;
        expect_err("blob-shareable-zero-id", ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb), EINVAL, 0);

        cb.blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE;
        cb.size = PAGE_BYTES;
        if (ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb) != 0) {
            record_fail("blob-valid-create", strerror(errno));
        } else {
            valid_bo = cb.bo_handle;
            record_pass("blob-valid-create");
        }
    }

    if (valid_bo != 0) {
        struct drm_virtgpu_map mp;
        memset(&mp, 0, sizeof(mp));
        mp.handle = valid_bo;
        if (ioctl(fd, DRM_IOCTL_VIRTGPU_MAP, &mp) != 0) {
            record_fail("blob-valid-map", strerror(errno));
        } else {
            valid_off = mp.offset;
            record_pass("blob-valid-map");

            void *p = mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)(valid_off | (1ULL << 63)));
            expect_err("mmap-highbit-offset", p == MAP_FAILED ? -1 : 0, EINVAL, 0);
            if (p != MAP_FAILED) munmap(p, PAGE_BYTES);

            p = mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)(valid_off + 1));
            expect_err("mmap-unaligned-offset", p == MAP_FAILED ? -1 : 0, EINVAL, 0);
            if (p != MAP_FAILED) munmap(p, PAGE_BYTES);

            p = mmap(NULL, PAGE_BYTES * 2, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)valid_off);
            expect_err("mmap-past-end", p == MAP_FAILED ? -1 : 0, EINVAL, 0);
            if (p != MAP_FAILED) munmap(p, PAGE_BYTES * 2);

            p = mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)(9999ULL << BLOB_OFFSET_SHIFT));
            expect_err("mmap-unknown-slot", p == MAP_FAILED ? -1 : 0, ENOENT, EINVAL);
            if (p != MAP_FAILED) munmap(p, PAGE_BYTES);
        }

        struct drm_prime_handle ph;
        memset(&ph, 0, sizeof(ph));
        ph.handle = valid_bo;
        ph.flags = 0x10;
        expect_err("prime-export-bad-flags", ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph), EINVAL, 0);

        memset(&ph, 0, sizeof(ph));
        ph.handle = valid_bo;
        ph.flags = 0;
        expect_err("prime-export-non-shareable", ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph), EINVAL, 0);

        int null_fd = open("/scheme/null", O_RDWR | O_CLOEXEC);
        if (null_fd >= 0) {
            struct drm_prime_handle imp_other;
            memset(&imp_other, 0, sizeof(imp_other));
            imp_other.fd = null_fd;
            expect_err("prime-import-other-scheme", ioctl(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &imp_other), EXDEV, EINVAL);
            close(null_fd);
        }

        struct drm_gem_close gc;
        memset(&gc, 0, sizeof(gc));
        gc.handle = valid_bo;
        gc.pad = 1;
        expect_err("gem-close-nonzero-pad", ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gc), EINVAL, 0);
        gc.pad = 0;
        if (ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gc) != 0) {
            record_fail("gem-close-valid", strerror(errno));
        } else {
            record_pass("gem-close-valid");
            expect_err("gem-close-double", ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gc), EINVAL, ENOENT);
            struct drm_virtgpu_map mp_after;
            memset(&mp_after, 0, sizeof(mp_after));
            mp_after.handle = valid_bo;
            expect_err("map-after-gem-close", ioctl(fd, DRM_IOCTL_VIRTGPU_MAP, &mp_after), ENOENT, 0);
        }
    }

    {
        struct drm_virtgpu_execbuffer eb;
        memset(&eb, 0, sizeof(eb));
        eb.flags = 0x80;
        expect_err("execbuf-bad-flags", ioctl(fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb), EINVAL, 0);

        memset(&eb, 0, sizeof(eb));
        eb.flags = VIRTGPU_EXECBUF_FENCE_FD_IN;
        eb.fence_fd = -1;
        expect_err("execbuf-bad-in-fence-neg1", ioctl(fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb), EBADF, EINVAL);

        int null_fd = open("/scheme/null", O_RDWR | O_CLOEXEC);
        if (null_fd >= 0) {
            eb.fence_fd = null_fd;
            expect_err("execbuf-in-fence-other-scheme", ioctl(fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb), EINVAL, EBADF);
            close(null_fd);
        }

        memset(&eb, 0, sizeof(eb));
        eb.flags = VIRTGPU_EXECBUF_RING_IDX;
        eb.ring_idx = 64;
        expect_err("execbuf-ring-oob", ioctl(fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb), EINVAL, 0);

        memset(&eb, 0, sizeof(eb));
        uint32_t bad_bo = 99999;
        eb.bo_handles = (uint64_t)(uintptr_t)&bad_bo;
        eb.num_bo_handles = 1;
        expect_err("execbuf-unknown-bo", ioctl(fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb), ENOENT, 0);

        memset(&eb, 0, sizeof(eb));
        struct drm_virtgpu_execbuffer_syncobj so;
        memset(&so, 0, sizeof(so));
        eb.in_syncobjs = (uint64_t)(uintptr_t)&so;
        eb.num_in_syncobjs = 1;
        eb.syncobj_stride = 4;
        expect_err("execbuf-bad-syncobj-stride", ioctl(fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb), EINVAL, 0);
    }

    {
        struct drm_syncobj_create sc;
        memset(&sc, 0, sizeof(sc));
        sc.flags = 0x2;
        expect_err("syncobj-create-bad-flags", ioctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &sc), EINVAL, 0);

        struct drm_syncobj_destroy sd;
        memset(&sd, 0, sizeof(sd));
        sd.handle = 1;
        sd.pad = 1;
        expect_err("syncobj-destroy-nonzero-pad", ioctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &sd), EINVAL, 0);
        sd.pad = 0;
        sd.handle = 99999;
        expect_err("syncobj-destroy-unknown", ioctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &sd), ENOENT, EINVAL);

        uint32_t h_arr[1] = { 99999 };
        struct drm_syncobj_array sa;
        memset(&sa, 0, sizeof(sa));
        sa.handles = (uint64_t)(uintptr_t)h_arr;
        sa.count_handles = 1;
        sa.pad = 1;
        expect_err("syncobj-reset-nonzero-pad", ioctl(fd, DRM_IOCTL_SYNCOBJ_RESET, &sa), EINVAL, 0);
        sa.pad = 0;
        expect_err("syncobj-signal-unknown", ioctl(fd, DRM_IOCTL_SYNCOBJ_SIGNAL, &sa), ENOENT, 0);

        struct drm_syncobj_transfer st;
        memset(&st, 0, sizeof(st));
        st.pad = 1;
        expect_err("syncobj-transfer-nonzero-pad", ioctl(fd, DRM_IOCTL_SYNCOBJ_TRANSFER, &st), EINVAL, 0);

        memset(&sc, 0, sizeof(sc));
        sc.flags = DRM_SYNCOBJ_CREATE_SIGNALED;
        if (ioctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &sc) != 0) {
            record_fail("syncobj-create-signaled", strerror(errno));
        } else {
            record_pass("syncobj-create-signaled");
            uint32_t sh = sc.handle;
            struct drm_syncobj_wait sw;
            memset(&sw, 0, sizeof(sw));
            sw.handles = (uint64_t)(uintptr_t)&sh;
            sw.count_handles = 1;
            sw.timeout_nsec = INT64_MAX - 1;
            if (ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &sw) != 0) {
                record_fail("syncobj-wait-huge-timeout-signaled", strerror(errno));
            } else {
                record_pass("syncobj-wait-huge-timeout-signaled");
            }

            struct drm_syncobj_handle sfh;
            memset(&sfh, 0, sizeof(sfh));
            sfh.handle = sh;
            sfh.flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_TIMELINE;
            sfh.fd = -1;
            expect_err("syncobj-import-timeline-no-sf", ioctl(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &sfh), EINVAL, EBADF);

            int null_fd = open("/scheme/null", O_RDWR | O_CLOEXEC);
            if (null_fd >= 0) {
                memset(&sfh, 0, sizeof(sfh));
                sfh.handle = sh;
                sfh.flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE;
                sfh.fd = null_fd;
                expect_err("syncobj-import-other-scheme", ioctl(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &sfh), EINVAL, EBADF);
                close(null_fd);
            }
        }
    }

    {
        int fd2 = open(gpu_path, O_RDWR | O_CLOEXEC);
        if (fd2 < 0) {
            record_fail("closed-table-open-fd2", strerror(errno));
        } else {
            int sf_fd = -1;
            uint32_t bo2 = 0;
            uint32_t so2 = 0;
            if (init_venus_ctx(fd2, "hostile-ephemeral") == 0) {
                struct drm_virtgpu_resource_create_blob cb2;
                memset(&cb2, 0, sizeof(cb2));
                cb2.blob_mem = VIRTGPU_BLOB_MEM_HOST3D;
                cb2.blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE;
                cb2.size = PAGE_BYTES;
                if (ioctl(fd2, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb2) == 0) {
                    bo2 = cb2.bo_handle;
                }
                struct drm_syncobj_create sc2;
                memset(&sc2, 0, sizeof(sc2));
                sc2.flags = DRM_SYNCOBJ_CREATE_SIGNALED;
                if (ioctl(fd2, DRM_IOCTL_SYNCOBJ_CREATE, &sc2) == 0) {
                    so2 = sc2.handle;
                    struct drm_syncobj_handle exp2;
                    memset(&exp2, 0, sizeof(exp2));
                    exp2.handle = so2;
                    exp2.flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE;
                    if (ioctl(fd2, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &exp2) == 0) {
                        sf_fd = exp2.fd;
                    }
                }
            }
            close(fd2);

            struct drm_virtgpu_execbuffer eb_closed;
            memset(&eb_closed, 0, sizeof(eb_closed));
            expect_err("ioctl-after-ctx-handle-closed", ioctl(fd2, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb_closed), EBADF, 0);

            if (bo2 != 0) {
                struct drm_virtgpu_map mp_stale;
                memset(&mp_stale, 0, sizeof(mp_stale));
                mp_stale.handle = bo2;
                expect_err("stale-bo-from-closed-ctx", ioctl(fd, DRM_IOCTL_VIRTGPU_MAP, &mp_stale), ENOENT, 0);
            }

            if (sf_fd < 0) {
                record_fail("syncfile-from-closed-table-export", "could not export sync file");
            } else {
                struct sync_file_info sfi;
                memset(&sfi, 0, sizeof(sfi));
                sfi.flags = 1;
                expect_err("syncfile-closed-table-bad-flags", ioctl(sf_fd, SYNC_IOC_FILE_INFO, &sfi), EINVAL, 0);

                memset(&sfi, 0, sizeof(sfi));
                sfi.pad = 1;
                expect_err("syncfile-closed-table-bad-pad", ioctl(sf_fd, SYNC_IOC_FILE_INFO, &sfi), EINVAL, 0);

                memset(&sfi, 0, sizeof(sfi));
                sfi.num_fences = 100;
                expect_err("syncfile-closed-table-null-ptr", ioctl(sf_fd, SYNC_IOC_FILE_INFO, &sfi), EFAULT, EINVAL);

                struct sync_fence_info *fence_buf = calloc(1025, sizeof(*fence_buf));
                if (fence_buf) {
                    memset(&sfi, 0, sizeof(sfi));
                    sfi.sync_fence_info = (uint64_t)(uintptr_t)fence_buf;
                    sfi.num_fences = 1025;
                    expect_err("syncfile-closed-table-over-max-fences", ioctl(sf_fd, SYNC_IOC_FILE_INFO, &sfi), EINVAL, 0);
                    free(fence_buf);
                }

                struct sync_set_deadline ssd;
                memset(&ssd, 0, sizeof(ssd));
                ssd.pad = 1;
                expect_err("syncfile-closed-table-deadline-pad", ioctl(sf_fd, SYNC_IOC_SET_DEADLINE, &ssd), EINVAL, 0);

                int null_fd = open("/scheme/null", O_RDWR | O_CLOEXEC);
                if (null_fd >= 0) {
                    struct sync_merge_data smd;
                    memset(&smd, 0, sizeof(smd));
                    snprintf(smd.name, sizeof(smd.name), "badmerge");
                    smd.fd2 = null_fd;
                    expect_err("syncfile-merge-other-scheme", ioctl(sf_fd, SYNC_IOC_MERGE, &smd), EINVAL, EBADF);
                    close(null_fd);
                }

                memset(&sfi, 0, sizeof(sfi));
                if (ioctl(sf_fd, SYNC_IOC_FILE_INFO, &sfi) != 0) {
                    record_fail("syncfile-from-closed-table-info", strerror(errno));
                } else {
                    record_pass("syncfile-from-closed-table-info");
                }

                struct drm_syncobj_create sc_dst;
                memset(&sc_dst, 0, sizeof(sc_dst));
                if (ioctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &sc_dst) == 0) {
                    struct drm_syncobj_handle imp_sf;
                    memset(&imp_sf, 0, sizeof(imp_sf));
                    imp_sf.handle = sc_dst.handle;
                    imp_sf.flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE;
                    imp_sf.fd = sf_fd;
                    if (ioctl(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &imp_sf) != 0) {
                        record_fail("syncfile-from-closed-table-import", strerror(errno));
                    } else {
                        record_pass("syncfile-from-closed-table-import");
                    }
                }
                close(sf_fd);
            }
        }
    }

    close(fd);

    int fd3 = open(gpu_path, O_RDWR | O_CLOEXEC);
    if (fd3 < 0 || init_venus_ctx(fd3, "hostile-recovery") != 0) {
        record_fail("fresh-handle-after-hostile", strerror(errno));
    } else {
        struct drm_virtgpu_resource_create_blob cb3;
        memset(&cb3, 0, sizeof(cb3));
        cb3.blob_mem = VIRTGPU_BLOB_MEM_HOST3D;
        cb3.blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE;
        cb3.size = PAGE_BYTES;
        if (ioctl(fd3, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb3) != 0) {
            record_fail("fresh-blob-after-hostile", strerror(errno));
        } else {
            record_pass("fresh-handle-and-blob-after-hostile");
        }
        close(fd3);
    }

    printf(TAG ": summary checks=%d failures=%d\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
