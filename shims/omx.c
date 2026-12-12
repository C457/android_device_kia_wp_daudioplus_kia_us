#define _GNU_SOURCE
#define LOG_TAG "TccOmxShim"

#include <dlfcn.h>
#include <errno.h>
#include <log/log.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/mman.h>

/*
 * Stock Telechips libOMX.TCC.base.so calls pthread_join() in
 * omx_base_component_ComponentDeInit() and then calls pthread_detach() on the
 * same already-joined pthread_t in omx_base_component_Destructor().
 * Android 8+ bionic aborts on invalid/retired pthread_t instead of returning
 * ESRCH. Track retired pthread_t handles inside omx@1.0-service so redundant
 * detach/join calls return ESRCH without aborting.
 */

#define RETIRED_RING_SIZE 256

typedef int (*pthread_create_fn)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
typedef int (*pthread_join_fn)(pthread_t, void **);
typedef int (*pthread_detach_fn)(pthread_t);
typedef void *(*mmap64_fn)(void *, size_t, int, int, int, off64_t);

static pthread_once_t resolve_once = PTHREAD_ONCE_INIT;
static pthread_create_fn real_pthread_create;
static pthread_join_fn real_pthread_join;
static pthread_detach_fn real_pthread_detach;
static mmap64_fn real_mmap64;

static pthread_mutex_t ring_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t retired_ring[RETIRED_RING_SIZE];
static size_t retired_head;
static int logged_skip;

__attribute__((constructor))
static void omx_shim_init(void) {
    ALOGI("Loaded Telechips OMX pthread + mmap32 shim");
}

struct start_ctx {
    void *(*start_routine)(void *);
    void *arg;
};

static void resolve_libc_pthreads(void) {
    void *libc = dlopen("libc.so", RTLD_NOW | RTLD_NOLOAD);
    if (!libc) {
        libc = RTLD_NEXT;
    }
    real_pthread_create = (pthread_create_fn)dlsym(libc, "pthread_create");
    real_pthread_join = (pthread_join_fn)dlsym(libc, "pthread_join");
    real_pthread_detach = (pthread_detach_fn)dlsym(libc, "pthread_detach");
    real_mmap64 = (mmap64_fn)dlsym(libc, "mmap64");
}

/*
 * Prebuilt KitKat Telechips OMX/VPU blobs (libOMX.TCC.VideoDec.so,
 * libOMX.TCC.VPUDec.so, libOMX.TCC.VPUEnc.so) pass 32-bit physical addresses
 * >= 0x80000000 (e.g. /dev/vpu_vdec 0xa8a80000, /dev/tmem 0xb8200000) to
 * mmap() via signed 32-bit off_t. Oreo bionic's mmap() sign-extends off_t to a
 * negative off64_t and rejects it with EINVAL. Zero-extend to unsigned 32-bit.
 */
void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset) {
    pthread_once(&resolve_once, resolve_libc_pthreads);
    if (!real_mmap64) {
        errno = ENOSYS;
        return MAP_FAILED;
    }
    return real_mmap64(addr, length, prot, flags, fd, (off64_t)(uint32_t)offset);
}

static void clear_retired_locked(pthread_t tid) {
    for (size_t i = 0; i < RETIRED_RING_SIZE; i++) {
        if (retired_ring[i] == tid) {
            retired_ring[i] = 0;
        }
    }
}

static int is_retired_locked(pthread_t tid) {
    for (size_t i = 0; i < RETIRED_RING_SIZE; i++) {
        if (retired_ring[i] == tid) {
            return 1;
        }
    }
    return 0;
}

static void mark_retired_locked(pthread_t tid) {
    if (!tid) return;
    if (is_retired_locked(tid)) return;
    retired_ring[retired_head] = tid;
    retired_head = (retired_head + 1) % RETIRED_RING_SIZE;
}

static void *thread_trampoline(void *arg) {
    struct start_ctx *ctx = (struct start_ctx *)arg;
    void *(*fn)(void *) = ctx->start_routine;
    void *fn_arg = ctx->arg;
    free(ctx);

    pthread_t self = pthread_self();
    pthread_mutex_lock(&ring_lock);
    clear_retired_locked(self);
    pthread_mutex_unlock(&ring_lock);

    return fn(fn_arg);
}

int pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                   void *(*start_routine)(void *), void *arg) {
    pthread_once(&resolve_once, resolve_libc_pthreads);
    if (!real_pthread_create) return ENOSYS;

    struct start_ctx *ctx = malloc(sizeof(*ctx));
    if (!ctx) return ENOMEM;
    ctx->start_routine = start_routine;
    ctx->arg = arg;

    int rc = real_pthread_create(thread, attr, thread_trampoline, ctx);
    if (rc != 0) {
        free(ctx);
        return rc;
    }

    if (thread && *thread) {
        pthread_mutex_lock(&ring_lock);
        clear_retired_locked(*thread);
        pthread_mutex_unlock(&ring_lock);
    }
    return 0;
}

int pthread_join(pthread_t thread, void **retval) {
    pthread_once(&resolve_once, resolve_libc_pthreads);
    if (!real_pthread_join) return ENOSYS;
    if (!thread) return ESRCH;

    pthread_mutex_lock(&ring_lock);
    int retired = is_retired_locked(thread);
    pthread_mutex_unlock(&ring_lock);
    if (retired) {
        return ESRCH;
    }

    int rc = real_pthread_join(thread, retval);
    if (rc == 0) {
        pthread_mutex_lock(&ring_lock);
        mark_retired_locked(thread);
        pthread_mutex_unlock(&ring_lock);
    }
    return rc;
}

int pthread_detach(pthread_t thread) {
    pthread_once(&resolve_once, resolve_libc_pthreads);
    if (!real_pthread_detach) return ENOSYS;
    if (!thread) return ESRCH;

    pthread_mutex_lock(&ring_lock);
    if (is_retired_locked(thread)) {
        int should_log = !logged_skip;
        logged_skip = 1;
        pthread_mutex_unlock(&ring_lock);
        if (should_log) {
            ALOGI("Skipped pthread_detach() on already-retired thread %p", (void *)thread);
        }
        return ESRCH;
    }
    mark_retired_locked(thread);
    pthread_mutex_unlock(&ring_lock);

    return real_pthread_detach(thread);
}
