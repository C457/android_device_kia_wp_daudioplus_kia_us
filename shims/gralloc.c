#define LOG_TAG "TccGrallocShim"

#include <errno.h>
#include <hardware/gralloc.h>
#include <log/log.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TCC_PRIVATE_HANDLE_MAGIC 0x3141592
#define TCC_PRIVATE_HANDLE_NUM_FDS 1
#define TCC_PRIVATE_HANDLE_NUM_INTS 19
#define TCC_PRIV_FLAGS_FRAMEBUFFER 0x00000001

/*
 * Offsets in Telechips private_handle_t (92 bytes, numFds=1, numInts=19):
 *   data[0]  (+0x0c): share_fd  (-1 on stock FB handles)
 *   data[3]  (+0x18): magic     (0x3141592)
 *   data[4]  (+0x1c): flags     (bit 0 = PRIV_FLAGS_FRAMEBUFFER)
 *   data[12] (+0x3c): base      (fb0 mmap address + slot offset)
 *   data[17] (+0x50): fd        (dup'd /dev/graphics/fb0 fd)
 *   data[18] (+0x54): offset    (slot * frame_size)
 */
#define TCC_HND_SHARE_FD_IDX 0
#define TCC_HND_MAGIC_IDX 3
#define TCC_HND_FLAGS_IDX 4
#define TCC_HND_BASE_IDX 12
#define TCC_HND_FB_FD_IDX 17
#define TCC_HND_OFFSET_IDX 18

#define MAX_TRACKED_FB_SLOTS 16

/*
 * Both passthrough android.hardware.graphics.allocator@2.0-impl.so and
 * android.hardware.graphics.mapper@2.0-impl.so load this shim inside
 * SurfaceFlinger so they share the same tracked framebuffer slot table.
 */
static const gralloc_module_t *stock_module;
static gralloc_module_t proxy_module;
static pthread_mutex_t shim_mutex = PTHREAD_MUTEX_INITIALIZER;

struct allocator {
    alloc_device_t api;
    alloc_device_t *real;
    int refcount;
};

struct fb_slot {
    bool active;
    bool imported;
    bool alloc_released;
    struct allocator *owner;
    buffer_handle_t raw_hnd;
    int raw_share_fd;
    int base;
    int offset;
    buffer_handle_t cloned_hnd;
};

static struct fb_slot fb_slots[MAX_TRACKED_FB_SLOTS];
static bool logged_zero_copy;

static bool is_tcc_fb_handle(buffer_handle_t h) {
    if (!h) return false;
    if (h->version != (int)sizeof(native_handle_t) ||
        h->numFds != TCC_PRIVATE_HANDLE_NUM_FDS ||
        h->numInts != TCC_PRIVATE_HANDLE_NUM_INTS) {
        return false;
    }
    if (h->data[TCC_HND_MAGIC_IDX] != TCC_PRIVATE_HANDLE_MAGIC) {
        return false;
    }
    return (h->data[TCC_HND_FLAGS_IDX] & TCC_PRIV_FLAGS_FRAMEBUFFER) != 0;
}

static void release_allocator_locked(struct allocator *wrapper,
                                     alloc_device_t **close_real_out,
                                     struct allocator **free_wrapper_out) {
    wrapper->refcount--;
    if (wrapper->refcount == 0) {
        *close_real_out = wrapper->real;
        *free_wrapper_out = wrapper;
    }
}

static int allocate_ion_fallback(alloc_device_t *real, int width, int height,
                                 int format, int usage,
                                 buffer_handle_t *handle, int *stride) {
    usage &= ~(GRALLOC_USAGE_HW_FB | GRALLOC_USAGE_HW_2D);
    ALOGW("Falling back to ION for %dx%d framebuffer, usage %#x", width, height, usage);
    return real->alloc(real, width, height, format, usage, handle, stride);
}

static int allocate(alloc_device_t *dev, int width, int height, int format,
                    int usage, buffer_handle_t *handle, int *stride) {
    struct allocator *wrapper = (struct allocator *)dev;
    alloc_device_t *real = wrapper->real;

    if ((usage & GRALLOC_USAGE_HW_FB) == 0) {
        return real->alloc(real, width, height, format, usage, handle, stride);
    }

    int clean_usage = usage & ~GRALLOC_USAGE_HW_2D;
    buffer_handle_t raw = NULL;
    int out_stride = 0;
    int result = real->alloc(real, width, height, format, clean_usage, &raw, &out_stride);
    if (result != 0 || !raw) {
        ALOGW("Stock FB alloc failed (%d) for %dx%d, falling back to ION",
              result, width, height);
        return allocate_ion_fallback(real, width, height, format, usage, handle, stride);
    }

    if (!is_tcc_fb_handle(raw)) {
        /* Stock gralloc itself fell back to ION (e.g. single-buffered fb0). */
        *handle = raw;
        *stride = out_stride;
        return 0;
    }

    native_handle_t *mut = (native_handle_t *)raw;
    int fb_fd = mut->data[TCC_HND_FB_FD_IDX];
    if (fb_fd < 0) {
        ALOGE("Stock FB handle %p has invalid fb fd %d; falling back to ION", raw, fb_fd);
        real->free(real, raw);
        return allocate_ion_fallback(real, width, height, format, usage, handle, stride);
    }

    int share_fd = dup(fb_fd);
    if (share_fd < 0) {
        ALOGE("dup(fb_fd=%d) failed: %s; falling back to ION", fb_fd, strerror(errno));
        real->free(real, raw);
        return allocate_ion_fallback(real, width, height, format, usage, handle, stride);
    }

    pthread_mutex_lock(&shim_mutex);
    int slot_idx = -1;
    for (int i = 0; i < MAX_TRACKED_FB_SLOTS; i++) {
        if (!fb_slots[i].active) {
            slot_idx = i;
            break;
        }
    }
    if (slot_idx < 0) {
        pthread_mutex_unlock(&shim_mutex);
        ALOGE("Tracked FB slot table full (%d); falling back to ION", MAX_TRACKED_FB_SLOTS);
        close(share_fd);
        real->free(real, raw);
        return allocate_ion_fallback(real, width, height, format, usage, handle, stride);
    }

    /*
     * Stock FB handles set data[0] = -1, which breaks GrallocMapper's
     * native_handle_clone(). Populate data[0] with a valid dup'd fb0 fd
     * for the clone and hold the stock slot until unregisterBuffer().
     */
    mut->data[TCC_HND_SHARE_FD_IDX] = share_fd;
    fb_slots[slot_idx].active = true;
    fb_slots[slot_idx].imported = false;
    fb_slots[slot_idx].alloc_released = false;
    fb_slots[slot_idx].owner = wrapper;
    fb_slots[slot_idx].raw_hnd = raw;
    fb_slots[slot_idx].raw_share_fd = share_fd;
    fb_slots[slot_idx].base = mut->data[TCC_HND_BASE_IDX];
    fb_slots[slot_idx].offset = mut->data[TCC_HND_OFFSET_IDX];
    fb_slots[slot_idx].cloned_hnd = NULL;
    wrapper->refcount++;

    if (!logged_zero_copy) {
        logged_zero_copy = true;
        ALOGI("Allocated zero-copy fb0 slot (%dx%d stride=%d offset=%#x)",
              width, height, out_stride, fb_slots[slot_idx].offset);
    }
    pthread_mutex_unlock(&shim_mutex);

    *handle = raw;
    *stride = out_stride;
    return 0;
}

static int release(alloc_device_t *dev, buffer_handle_t handle) {
    struct allocator *wrapper = (struct allocator *)dev;
    alloc_device_t *real = wrapper->real;
    bool defer = false;
    int close_share_fd = -1;
    alloc_device_t *close_real = NULL;
    struct allocator *free_wrapper = NULL;

    pthread_mutex_lock(&shim_mutex);
    for (int i = 0; i < MAX_TRACKED_FB_SLOTS; i++) {
        if (fb_slots[i].active && fb_slots[i].raw_hnd == handle) {
            close_share_fd = fb_slots[i].raw_share_fd;
            fb_slots[i].raw_share_fd = -1;
            ((native_handle_t *)handle)->data[TCC_HND_SHARE_FD_IDX] = -1;

            if (fb_slots[i].imported) {
                /*
                 * Gralloc0Allocator::allocate() immediately calls free()
                 * after hidl_cb imports the cloned handle. Keep the stock
                 * FB slot reserved in bufferMask until unregisterBuffer().
                 */
                fb_slots[i].alloc_released = true;
                defer = true;
            } else {
                /* Allocation aborted before importBuffer(); free now. */
                fb_slots[i].active = false;
                release_allocator_locked(fb_slots[i].owner, &close_real, &free_wrapper);
            }
            break;
        }
    }
    pthread_mutex_unlock(&shim_mutex);

    if (close_share_fd >= 0) {
        close(close_share_fd);
    }
    if (defer) {
        return 0;
    }

    int result = real->free(real, handle);
    if (close_real) {
        gralloc_close(close_real);
        free(free_wrapper);
    }
    return result;
}

static void dump(alloc_device_t *dev, char *buf, int len) {
    alloc_device_t *real = ((struct allocator *)dev)->real;
    real->dump(real, buf, len);
}

static int close_device(hw_device_t *dev) {
    struct allocator *wrapper = (struct allocator *)dev;
    alloc_device_t *close_real = NULL;
    struct allocator *free_wrapper = NULL;

    pthread_mutex_lock(&shim_mutex);
    release_allocator_locked(wrapper, &close_real, &free_wrapper);
    pthread_mutex_unlock(&shim_mutex);

    if (close_real) {
        int result = gralloc_close(close_real);
        free(free_wrapper);
        return result;
    }
    return 0;
}

static int shim_register_buffer(const gralloc_module_t *module,
                                buffer_handle_t handle) {
    (void)module;
    if (is_tcc_fb_handle(handle)) {
        native_handle_t *mut = (native_handle_t *)handle;
        int cloned_fd = mut->data[TCC_HND_SHARE_FD_IDX];
        if (cloned_fd < 0) {
            ALOGE("Cannot import FB handle %p without cloned fb0 fd", handle);
            return -EINVAL;
        }
        /*
         * Point hnd->fd (+0x50) at the clone's own dup'd fb0 fd so Mali's
         * FBIOGET_FSCREENINFO uses an fd owned by this handle, and reset
         * share_fd (data[0]) to -1 so Mali skips its FB DMA_BUF probe and
         * wraps fb0 directly. shim_unregister_buffer() restores data[0]
         * before GrallocMapper::freeBuffer() calls native_handle_close().
         */
        mut->data[TCC_HND_FB_FD_IDX] = cloned_fd;
        mut->data[TCC_HND_SHARE_FD_IDX] = -1;

        pthread_mutex_lock(&shim_mutex);
        for (int i = 0; i < MAX_TRACKED_FB_SLOTS; i++) {
            if (fb_slots[i].active && !fb_slots[i].imported &&
                fb_slots[i].base == mut->data[TCC_HND_BASE_IDX] &&
                fb_slots[i].offset == mut->data[TCC_HND_OFFSET_IDX]) {
                fb_slots[i].imported = true;
                fb_slots[i].cloned_hnd = handle;
                break;
            }
        }
        pthread_mutex_unlock(&shim_mutex);
        return 0;
    }
    return stock_module->registerBuffer(stock_module, handle);
}

static int shim_unregister_buffer(const gralloc_module_t *module,
                                  buffer_handle_t handle) {
    (void)module;
    if (is_tcc_fb_handle(handle)) {
        native_handle_t *mut = (native_handle_t *)handle;
        buffer_handle_t raw_to_free = NULL;
        alloc_device_t *real_to_free = NULL;
        alloc_device_t *close_real = NULL;
        struct allocator *free_wrapper = NULL;

        /* Restore cloned fb0 fd to data[0] so native_handle_close() closes it. */
        if (mut->data[TCC_HND_SHARE_FD_IDX] < 0 &&
            mut->data[TCC_HND_FB_FD_IDX] >= 0) {
            mut->data[TCC_HND_SHARE_FD_IDX] = mut->data[TCC_HND_FB_FD_IDX];
        }

        pthread_mutex_lock(&shim_mutex);
        for (int i = 0; i < MAX_TRACKED_FB_SLOTS; i++) {
            if (fb_slots[i].active && fb_slots[i].cloned_hnd == handle) {
                if (fb_slots[i].alloc_released) {
                    raw_to_free = fb_slots[i].raw_hnd;
                    real_to_free = fb_slots[i].owner->real;
                    fb_slots[i].active = false;
                    release_allocator_locked(fb_slots[i].owner, &close_real, &free_wrapper);
                } else {
                    /*
                     * Unregistered before Gralloc0Allocator::allocate() called
                     * free() (e.g. importBuffer error path): let release() free it.
                     */
                    fb_slots[i].imported = false;
                    fb_slots[i].cloned_hnd = NULL;
                }
                break;
            }
        }
        pthread_mutex_unlock(&shim_mutex);

        if (raw_to_free && real_to_free) {
            real_to_free->free(real_to_free, raw_to_free);
        }
        if (close_real) {
            gralloc_close(close_real);
            free(free_wrapper);
        }
        return 0;
    }
    return stock_module->unregisterBuffer(stock_module, handle);
}

static int shim_lock(const gralloc_module_t *module, buffer_handle_t handle,
                     int usage, int l, int t, int w, int h, void **vaddr) {
    (void)module;
    return stock_module->lock(stock_module, handle, usage, l, t, w, h, vaddr);
}

static int shim_unlock(const gralloc_module_t *module, buffer_handle_t handle) {
    (void)module;
    return stock_module->unlock(stock_module, handle);
}

static int shim_perform(const gralloc_module_t *module, int operation, ...) {
    (void)module;
    (void)operation;
    return -ENOSYS;
}

static int shim_lock_ycbcr(const gralloc_module_t *module,
                           buffer_handle_t handle, int usage,
                           int l, int t, int w, int h,
                           struct android_ycbcr *ycbcr) {
    (void)module;
    return stock_module->lock_ycbcr(stock_module, handle, usage, l, t, w, h, ycbcr);
}

static int shim_lock_async(const gralloc_module_t *module,
                           buffer_handle_t handle, int usage,
                           int l, int t, int w, int h, void **vaddr,
                           int fence_fd) {
    (void)module;
    return stock_module->lockAsync(stock_module, handle, usage, l, t, w, h,
                                   vaddr, fence_fd);
}

static int shim_unlock_async(const gralloc_module_t *module,
                             buffer_handle_t handle, int *fence_fd) {
    (void)module;
    return stock_module->unlockAsync(stock_module, handle, fence_fd);
}

static int shim_lock_async_ycbcr(const gralloc_module_t *module,
                                 buffer_handle_t handle, int usage,
                                 int l, int t, int w, int h,
                                 struct android_ycbcr *ycbcr, int fence_fd) {
    (void)module;
    return stock_module->lockAsync_ycbcr(stock_module, handle, usage,
                                         l, t, w, h, ycbcr, fence_fd);
}

static int open_device(const hw_module_t *module, const char *name, hw_device_t **out) {
    if (module != &proxy_module.common) return -EINVAL;
    if (strcmp(name, GRALLOC_HARDWARE_GPU0) != 0)
        return stock_module->common.methods->open(&stock_module->common, name, out);

    struct allocator *wrapper = calloc(1, sizeof(*wrapper));
    if (!wrapper) return -ENOMEM;
    int result = gralloc_open(&stock_module->common, &wrapper->real);
    if (result) {
        free(wrapper);
        return result;
    }
    wrapper->api = *wrapper->real;
    wrapper->api.common.close = close_device;
    wrapper->api.alloc = allocate;
    wrapper->api.free = release;
    if (wrapper->real->dump) wrapper->api.dump = dump;
    wrapper->refcount = 1;
    *out = &wrapper->api.common;
    return 0;
}

int hw_get_module(const char *id, const hw_module_t **out) {
    static hw_module_methods_t methods = { .open = open_device };
    int result = hw_get_module_by_class(id, NULL, out);
    if (result || strcmp(id, GRALLOC_HARDWARE_MODULE_ID) != 0 ||
        ((*out)->module_api_version >> 8) != 0) {
        return result;
    }

    pthread_mutex_lock(&shim_mutex);
    if (!stock_module) {
        stock_module = (const gralloc_module_t *)(*out);
        proxy_module = *stock_module;
        proxy_module.common.methods = &methods;
        if (stock_module->registerBuffer) proxy_module.registerBuffer = shim_register_buffer;
        if (stock_module->unregisterBuffer) proxy_module.unregisterBuffer = shim_unregister_buffer;
        if (stock_module->lock) proxy_module.lock = shim_lock;
        if (stock_module->unlock) proxy_module.unlock = shim_unlock;
        if (stock_module->perform) proxy_module.perform = shim_perform;
        if (stock_module->lock_ycbcr) proxy_module.lock_ycbcr = shim_lock_ycbcr;
        if (stock_module->lockAsync) proxy_module.lockAsync = shim_lock_async;
        if (stock_module->unlockAsync) proxy_module.unlockAsync = shim_unlock_async;
        if (stock_module->lockAsync_ycbcr) proxy_module.lockAsync_ycbcr = shim_lock_async_ycbcr;
    }
    if (*out == &stock_module->common) {
        *out = &proxy_module.common;
    }
    pthread_mutex_unlock(&shim_mutex);
    return 0;
}
