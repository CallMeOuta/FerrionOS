#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define TAG "gpu-probe-quota"
#define PAGE_BYTES 4096ULL
#define CHUNK_BYTES (64ULL * 1024ULL * 1024ULL)
#define CHUNK_MIB 64
#define MAX_HANDLES_PER_UID 64
#define MAX_CONTEXTS_PER_UID 32
#define MAX_BLOB_MIB_PER_HANDLE 512
#define MAX_BLOB_MIB_PER_UID 1024
#define MAX_HOLD_BLOBS 64
#define MAX_HOLD_HANDLES 96
#define MAX_SCRUB_CHECK_FD 64
#define CAPSET_VENUS 4

#define IOC_NR(dir, type, nr, size) \
    ((unsigned long)(((unsigned long)(dir) << 30) | ((unsigned long)(size) << 16) | ((unsigned long)(type) << 8) | (nr)))
#define DRM_IOW(nr, t) IOC_NR(1, 'd', nr, sizeof(t))
#define DRM_IOWR(nr, t) IOC_NR(3, 'd', nr, sizeof(t))

struct drm_gem_close {
    uint32_t handle;
    uint32_t pad;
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

struct drm_virtgpu_map {
    uint64_t offset;
    uint32_t handle;
    uint32_t pad;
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

#define DRM_IOCTL_GEM_CLOSE DRM_IOW(0x09, struct drm_gem_close)
#define DRM_IOCTL_VIRTGPU_MAP DRM_IOWR(0x41, struct drm_virtgpu_map)
#define DRM_IOCTL_VIRTGPU_EXECBUFFER DRM_IOWR(0x42, struct drm_virtgpu_execbuffer)
#define DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB DRM_IOWR(0x4a, struct drm_virtgpu_resource_create_blob)
#define DRM_IOCTL_VIRTGPU_CONTEXT_INIT DRM_IOWR(0x4b, struct drm_virtgpu_context_init)
#define DRM_IOCTL_MODE_GETRESOURCES DRM_IOWR(0xa0, struct drm_mode_card_res)

#define VIRTGPU_CONTEXT_PARAM_CAPSET_ID 1
#define VIRTGPU_CONTEXT_PARAM_NUM_RINGS 2
#define VIRTGPU_CONTEXT_PARAM_DEBUG_NAME 4
#define VIRTGPU_BLOB_MEM_HOST3D 0x0002
#define VIRTGPU_BLOB_FLAG_USE_MAPPABLE 0x0001
#define VIRTGPU_EXECBUF_RING_IDX 0x04

static int find_scheme_prefix(const char *prefix, char *out, size_t out_len)
{
    DIR *dir = opendir("/scheme");
    if (!dir) {
        return -1;
    }
    size_t plen = strlen(prefix);
    struct dirent *ent;
    int found = -1;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, prefix, plen) == 0) {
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

static int create_and_map_blob(int fd, uint64_t size, uint32_t *out_bo, void **out_ptr)
{
    struct drm_virtgpu_resource_create_blob cb;
    memset(&cb, 0, sizeof(cb));
    cb.blob_mem = VIRTGPU_BLOB_MEM_HOST3D;
    cb.blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE;
    cb.size = size;
    if (ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb) != 0) {
        return -1;
    }
    if (out_bo) {
        *out_bo = cb.bo_handle;
    }
    if (out_ptr) {
        struct drm_virtgpu_map mp;
        memset(&mp, 0, sizeof(mp));
        mp.handle = cb.bo_handle;
        if (ioctl(fd, DRM_IOCTL_VIRTGPU_MAP, &mp) != 0) {
            int saved = errno;
            struct drm_gem_close gc = {.handle = cb.bo_handle, .pad = 0};
            ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gc);
            errno = saved;
            return -1;
        }
        void *p = mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)mp.offset);
        if (p == MAP_FAILED) {
            int saved = errno;
            struct drm_gem_close gc = {.handle = cb.bo_handle, .pad = 0};
            ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gc);
            errno = saved;
            return -1;
        }
        *out_ptr = p;
    }
    return 0;
}

static int run_handle_and_uid_checks(const char *gpu_path, const char *mode_name)
{
    int fds[MAX_HOLD_HANDLES];
    for (int i = 0; i < MAX_HOLD_HANDLES; i++) {
        fds[i] = -1;
    }
    void *maps[MAX_HOLD_BLOBS];
    int map_count = 0;

    fds[0] = open(gpu_path, O_RDWR | O_CLOEXEC);
    if (fds[0] < 0 || init_venus_ctx(fds[0], "quota-h0") != 0) {
        printf(TAG ": FAIL %s-open-h0: %s\n", mode_name, strerror(errno));
        return 1;
    }
    int chunks_per_handle = MAX_BLOB_MIB_PER_HANDLE / CHUNK_MIB;
    for (int i = 0; i < chunks_per_handle; i++) {
        void *p = NULL;
        if (create_and_map_blob(fds[0], CHUNK_BYTES, NULL, &p) != 0) {
            printf(TAG ": FAIL %s-h0-chunk-%d: %s\n", mode_name, i, strerror(errno));
            return 1;
        }
        maps[map_count++] = p;
    }
    void *p_extra = NULL;
    if (create_and_map_blob(fds[0], CHUNK_BYTES, NULL, &p_extra) == 0 || errno != ENOMEM) {
        printf(TAG ": FAIL %s-handle-cap: expected ENOMEM at %d MiB, got errno=%d\n",
               mode_name, MAX_BLOB_MIB_PER_HANDLE, errno);
        return 1;
    }
    printf(TAG ": pass %s-handle-cap: ENOMEM above %d MiB\n", mode_name, MAX_BLOB_MIB_PER_HANDLE);

    fds[1] = open(gpu_path, O_RDWR | O_CLOEXEC);
    if (fds[1] < 0 || init_venus_ctx(fds[1], "quota-h1") != 0) {
        printf(TAG ": FAIL %s-open-h1: %s\n", mode_name, strerror(errno));
        return 1;
    }
    for (int i = 0; i < chunks_per_handle; i++) {
        void *p = NULL;
        if (create_and_map_blob(fds[1], CHUNK_BYTES, NULL, &p) != 0) {
            printf(TAG ": FAIL %s-h1-chunk-%d: %s\n", mode_name, i, strerror(errno));
            return 1;
        }
        maps[map_count++] = p;
    }

    fds[2] = open(gpu_path, O_RDWR | O_CLOEXEC);
    if (fds[2] < 0 || init_venus_ctx(fds[2], "quota-h2") != 0) {
        printf(TAG ": FAIL %s-open-h2: %s\n", mode_name, strerror(errno));
        return 1;
    }
    if (create_and_map_blob(fds[2], CHUNK_BYTES, NULL, &p_extra) == 0 || errno != ENOMEM) {
        printf(TAG ": FAIL %s-uid-blob-cap: expected ENOMEM at %d MiB, got errno=%d\n",
               mode_name, MAX_BLOB_MIB_PER_UID, errno);
        return 1;
    }
    printf(TAG ": pass %s-uid-blob-cap: ENOMEM above %d MiB\n", mode_name, MAX_BLOB_MIB_PER_UID);

    for (int i = 0; i < map_count; i++) {
        munmap(maps[i], PAGE_BYTES);
    }
    for (int i = 0; i < 3; i++) {
        close(fds[i]);
        fds[i] = -1;
    }

    int ctx_opened = 0;
    for (int i = 0; i < MAX_CONTEXTS_PER_UID; i++) {
        fds[i] = open(gpu_path, O_RDWR | O_CLOEXEC);
        if (fds[i] < 0 || init_venus_ctx(fds[i], "quota-ctx") != 0) {
            printf(TAG ": FAIL %s-ctx-%d: %s\n", mode_name, i, strerror(errno));
            return 1;
        }
        ctx_opened++;
    }
    fds[ctx_opened] = open(gpu_path, O_RDWR | O_CLOEXEC);
    if (fds[ctx_opened] < 0) {
        printf(TAG ": FAIL %s-ctx-extra-open: %s\n", mode_name, strerror(errno));
        return 1;
    }
    if (init_venus_ctx(fds[ctx_opened], "quota-ctx-over") == 0 || errno != ENOMEM) {
        printf(TAG ": FAIL %s-uid-ctx-cap: expected ENOMEM at %d ctx, got errno=%d\n",
               mode_name, MAX_CONTEXTS_PER_UID, errno);
        return 1;
    }
    printf(TAG ": pass %s-uid-ctx-cap: ENOMEM above %d contexts\n", mode_name, MAX_CONTEXTS_PER_UID);
    ctx_opened++;

    for (int i = ctx_opened; i < MAX_HANDLES_PER_UID; i++) {
        fds[i] = open(gpu_path, O_RDWR | O_CLOEXEC);
        if (fds[i] < 0) {
            printf(TAG ": FAIL %s-handle-%d: %s\n", mode_name, i, strerror(errno));
            return 1;
        }
    }
    int over_fd = open(gpu_path, O_RDWR | O_CLOEXEC);
    if (over_fd >= 0 || errno != ENOMEM) {
        printf(TAG ": FAIL %s-uid-handle-cap: expected ENOMEM at %d handles, got fd=%d errno=%d\n",
               mode_name, MAX_HANDLES_PER_UID, over_fd, errno);
        if (over_fd >= 0) {
            close(over_fd);
        }
        return 1;
    }
    printf(TAG ": pass %s-uid-handle-cap: ENOMEM above %d handles\n", mode_name, MAX_HANDLES_PER_UID);

    for (int i = 0; i < MAX_HANDLES_PER_UID; i++) {
        if (fds[i] >= 0) {
            close(fds[i]);
        }
    }
    printf(TAG ": PASS %s\n", mode_name);
    return 0;
}

static int mode_user_spoof(const char *gpu_path)
{
    if (setuid(1000) != 0) {
        printf(TAG ": FAIL user-spoof-setuid: %s\n", strerror(errno));
        return 1;
    }
    char disp_scheme[300];
    if (find_scheme_prefix("display.virtio-gpu", disp_scheme, sizeof(disp_scheme)) != 0) {
        printf(TAG ": FAIL user-spoof-find-display: no display.virtio-gpu\n");
        return 1;
    }
    char disp_path[320];
    snprintf(disp_path, sizeof(disp_path), "%s/1", disp_scheme);
    int dfd = open(disp_path, O_RDWR | O_CLOEXEC);
    if (dfd < 0) {
        printf(TAG ": FAIL user-spoof-open-display: %s\n", strerror(errno));
        return 1;
    }
    struct drm_mode_card_res res;
    memset(&res, 0, sizeof(res));
    if (ioctl(dfd, DRM_IOCTL_MODE_GETRESOURCES, &res) != 0) {
        printf(TAG ": FAIL user-spoof-getresources: %s\n", strerror(errno));
        close(dfd);
        return 1;
    }
    printf(TAG ": pass user-spoof-schemeroot-display: uid=%u opened %s\n", (unsigned)getuid(), disp_path);
    int rc = run_handle_and_uid_checks(gpu_path, "user-spoof");
    close(dfd);
    return rc;
}

static int mode_spawned_client(const char *gpu_path, const char *out_path)
{
    FILE *out = out_path ? fopen(out_path, "w") : stdout;
    if (!out) {
        return 1;
    }
    int failed = 0;
    const char *env = getenv("FERRION_INPUT_CONSUMER_FD");
    if (env != NULL) {
        fprintf(out, TAG ": FAIL spawned-env: FERRION_INPUT_CONSUMER_FD=%s\n", env);
        failed = 1;
    } else {
        fprintf(out, TAG ": pass spawned-env: FERRION_INPUT_CONSUMER_FD absent\n");
    }
    int leaked_fd = -1;
    int out_fd = fileno(out);
    for (int fd = 3; fd < MAX_SCRUB_CHECK_FD; fd++) {
        if (fd == out_fd) {
            continue;
        }
        if (fcntl(fd, F_GETFD) >= 0) {
            leaked_fd = fd;
            break;
        }
    }
    if (leaked_fd >= 0) {
        fprintf(out, TAG ": FAIL spawned-fds: inherited fd=%d\n", leaked_fd);
        failed = 1;
    } else {
        fprintf(out, TAG ": pass spawned-fds: no inherited fds 3..%d\n", MAX_SCRUB_CHECK_FD - 1);
    }

    int gfd = open(gpu_path, O_RDWR | O_CLOEXEC);
    if (gfd < 0 || init_venus_ctx(gfd, "spawned-quota") != 0) {
        fprintf(out, TAG ": FAIL spawned-gpu-open: %s\n", strerror(errno));
        failed = 1;
    } else {
        void *maps[MAX_HOLD_BLOBS];
        int map_count = 0;
        int chunks = MAX_BLOB_MIB_PER_HANDLE / CHUNK_MIB;
        for (int i = 0; i < chunks; i++) {
            void *p = NULL;
            if (create_and_map_blob(gfd, CHUNK_BYTES, NULL, &p) != 0) {
                fprintf(out, TAG ": FAIL spawned-chunk-%d: %s\n", i, strerror(errno));
                failed = 1;
                break;
            }
            maps[map_count++] = p;
        }
        if (!failed) {
            void *extra = NULL;
            if (create_and_map_blob(gfd, CHUNK_BYTES, NULL, &extra) == 0 || errno != ENOMEM) {
                fprintf(out, TAG ": FAIL spawned-no-reserve: expected ENOMEM above %d MiB, got errno=%d\n",
                        MAX_BLOB_MIB_PER_HANDLE, errno);
                failed = 1;
            } else {
                fprintf(out, TAG ": pass spawned-no-reserve: ENOMEM above %d MiB\n", MAX_BLOB_MIB_PER_HANDLE);
            }
        }
        for (int i = 0; i < map_count; i++) {
            munmap(maps[i], PAGE_BYTES);
        }
        close(gfd);
    }
    fprintf(out, TAG ": %s spawned-client\n", failed ? "FAIL" : "PASS");
    fflush(out);
    if (out != stdout) {
        fclose(out);
    }
    return failed;
}

static int mode_exhaust_hold(const char *gpu_path, int uid, int target_mib, const char *ready_file)
{
    if (uid > 0 && setuid((uid_t)uid) != 0) {
        printf(TAG ": FAIL exhaust-setuid-%d: %s\n", uid, strerror(errno));
        return 1;
    }
    int chunks_needed = target_mib / CHUNK_MIB;
    int chunks_per_handle = MAX_BLOB_MIB_PER_HANDLE / CHUNK_MIB;
    int handles_needed = (chunks_needed + chunks_per_handle - 1) / chunks_per_handle;
    if (handles_needed > MAX_HOLD_HANDLES || chunks_needed > MAX_HOLD_BLOBS) {
        printf(TAG ": FAIL exhaust-bounds: target_mib=%d\n", target_mib);
        return 1;
    }
    int fds[MAX_HOLD_HANDLES];
    void *maps[MAX_HOLD_BLOBS];
    int map_count = 0;
    int held_mib = 0;
    for (int h = 0; h < handles_needed; h++) {
        fds[h] = open(gpu_path, O_RDWR | O_CLOEXEC);
        if (fds[h] < 0 || init_venus_ctx(fds[h], "quota-hold") != 0) {
            printf(TAG ": FAIL exhaust-open-uid%d-h%d: %s\n", uid, h, strerror(errno));
            return 1;
        }
        int want = chunks_needed - map_count;
        if (want > chunks_per_handle) {
            want = chunks_per_handle;
        }
        for (int c = 0; c < want; c++) {
            void *p = NULL;
            if (create_and_map_blob(fds[h], CHUNK_BYTES, NULL, &p) != 0) {
                printf(TAG ": FAIL exhaust-alloc-uid%d-chunk%d: %s\n", uid, map_count, strerror(errno));
                return 1;
            }
            maps[map_count++] = p;
            held_mib += CHUNK_MIB;
        }
    }
    FILE *rf = fopen(ready_file, "w");
    if (rf) {
        fprintf(rf, "READY pid=%d uid=%d held_mib=%d\n", (int)getpid(), uid, held_mib);
        fclose(rf);
    }
    for (int s = 0; s < 600; s++) {
        sleep(1);
    }
    for (int i = 0; i < map_count; i++) {
        munmap(maps[i], PAGE_BYTES);
    }
    for (int h = 0; h < handles_needed; h++) {
        close(fds[h]);
    }
    return 0;
}

static int mode_expect_oom(const char *gpu_path, int uid)
{
    if (uid > 0 && setuid((uid_t)uid) != 0) {
        printf(TAG ": FAIL expect-oom-setuid-%d: %s\n", uid, strerror(errno));
        return 1;
    }
    int fd = open(gpu_path, O_RDWR | O_CLOEXEC);
    if (fd < 0 || init_venus_ctx(fd, "quota-oom-check") != 0) {
        printf(TAG ": FAIL expect-oom-open: %s\n", strerror(errno));
        return 1;
    }
    void *p = NULL;
    int rc = create_and_map_blob(fd, CHUNK_BYTES, NULL, &p);
    int saved = errno;
    if (rc == 0) {
        munmap(p, PAGE_BYTES);
        close(fd);
        printf(TAG ": FAIL expect-oom-uid%d: allocation unexpectedly succeeded\n", uid);
        return 1;
    }
    close(fd);
    if (saved != ENOMEM) {
        printf(TAG ": FAIL expect-oom-uid%d: expected ENOMEM, got errno=%d (%s)\n",
               uid, saved, strerror(saved));
        return 1;
    }
    printf(TAG ": PASS expect-oom-uid%d: shared pool exhausted (ENOMEM)\n", uid);
    return 0;
}

static int mode_exhaust_once(const char *gpu_path, int uid)
{
    if (uid > 0 && setuid((uid_t)uid) != 0) {
        printf(TAG ": FAIL exhaust-once-setuid-%d: %s\n", uid, strerror(errno));
        return 1;
    }
    return run_handle_and_uid_checks(gpu_path, "post-kill-refund");
}

struct flood_args {
    int fd;
    int count;
    int failed;
    int err;
};

static void *flood_worker(void *arg)
{
    struct flood_args *fa = arg;
    for (int i = 0; i < fa->count; i++) {
        struct drm_virtgpu_execbuffer eb;
        memset(&eb, 0, sizeof(eb));
        eb.flags = VIRTGPU_EXECBUF_RING_IDX;
        eb.ring_idx = 0;
        if (ioctl(fa->fd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb) != 0) {
            fa->failed = 1;
            fa->err = errno;
            return NULL;
        }
    }
    return NULL;
}

static int mode_flood(const char *gpu_path, int uid, int count)
{
    if (uid > 0 && setuid((uid_t)uid) != 0) {
        printf(TAG ": FAIL flood-setuid-%d: %s\n", uid, strerror(errno));
        return 1;
    }
    if (count < 64 || count > 2048) {
        count = 256;
    }
    int fd0 = open(gpu_path, O_RDWR | O_CLOEXEC);
    int fd1 = open(gpu_path, O_RDWR | O_CLOEXEC);
    if (fd0 < 0 || fd1 < 0 || init_venus_ctx(fd0, "quota-flood-0") != 0 || init_venus_ctx(fd1, "quota-flood-1") != 0) {
        printf(TAG ": FAIL flood-open: %s\n", strerror(errno));
        return 1;
    }
    struct flood_args a0 = {.fd = fd0, .count = count, .failed = 0, .err = 0};
    struct flood_args a1 = {.fd = fd1, .count = count, .failed = 0, .err = 0};
    pthread_t t0, t1;
    if (pthread_create(&t0, NULL, flood_worker, &a0) != 0 || pthread_create(&t1, NULL, flood_worker, &a1) != 0) {
        printf(TAG ": FAIL flood-pthread\n");
        return 1;
    }
    pthread_join(t0, NULL);
    pthread_join(t1, NULL);
    close(fd0);
    close(fd1);
    if (a0.failed || a1.failed) {
        printf(TAG ": FAIL flood: submit error err0=%d err1=%d\n", a0.err, a1.err);
        return 1;
    }
    printf(TAG ": PASS flood: completed %d submits across 2 handles with 0 errors\n", count * 2);
    return 0;
}

int main(int argc, char **argv)
{
    char gpu_path[300];
    if (find_scheme_prefix("gpu.", gpu_path, sizeof(gpu_path)) != 0) {
        printf(TAG ": FAIL open: no /scheme/gpu.* present\n");
        return 1;
    }
    if (argc < 2) {
        printf(TAG ": FAIL usage: need mode\n");
        return 1;
    }
    if (strcmp(argv[1], "--user-spoof") == 0) {
        return mode_user_spoof(gpu_path);
    }
    if (strcmp(argv[1], "--spawned-client") == 0) {
        const char *out_path = argc >= 3 ? argv[2] : NULL;
        return mode_spawned_client(gpu_path, out_path);
    }
    if (strcmp(argv[1], "--exhaust-hold") == 0 && argc >= 5) {
        return mode_exhaust_hold(gpu_path, atoi(argv[2]), atoi(argv[3]), argv[4]);
    }
    if (strcmp(argv[1], "--expect-oom") == 0 && argc >= 3) {
        return mode_expect_oom(gpu_path, atoi(argv[2]));
    }
    if (strcmp(argv[1], "--exhaust-once") == 0 && argc >= 3) {
        return mode_exhaust_once(gpu_path, atoi(argv[2]));
    }
    if (strcmp(argv[1], "--flood") == 0 && argc >= 4) {
        return mode_flood(gpu_path, atoi(argv[2]), atoi(argv[3]));
    }
    printf(TAG ": FAIL unknown mode %s\n", argv[1]);
    return 1;
}
