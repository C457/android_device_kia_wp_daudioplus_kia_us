#define LOG_TAG "TccHwcShim"

#include <errno.h>
#include <fcntl.h>
#include <hardware/gralloc.h>
#include <hardware/hwcomposer.h>
#include <log/log.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sync/sync.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define TCC_FB_UPDATE_LOCK 0x0402
#define TCC_PRIVATE_HANDLE_MAGIC 0x3141592
#define TCC_PRIVATE_HANDLE_NUM_FDS 1
#define TCC_PRIVATE_HANDLE_NUM_INTS 19
#define TCC_PRIV_FLAGS_FRAMEBUFFER 0x00000001

/*
 * Telechips TCC897x stock hwcomposer.tcc897x.so was compiled against a
 * 104-byte hwc_layer_1_t with 8 extra bytes between flags (+0x08) and
 * handle (+0x14), shifting handle and all following fields by +8 bytes
 * compared to AOSP's 96-byte 32-bit hwc_layer_1_t.
 */
typedef struct tcc_hwc_layer_1 {
    int32_t compositionType;
    uint32_t hints;
    uint32_t flags;
    uint32_t tcc_reserved[2];
    union {
        hwc_color_t backgroundColor;
        struct {
            buffer_handle_t handle;
            uint32_t transform;
            int32_t blending;
            union {
                hwc_rect_t sourceCropi;
                hwc_rect_t sourceCrop;
                hwc_frect_t sourceCropf;
            };
            hwc_rect_t displayFrame;
            hwc_region_t visibleRegionScreen;
            int acquireFenceFd;
            int releaseFenceFd;
            uint8_t planeAlpha;
            uint8_t _pad[3];
        };
    };
    uint32_t reserved[5];
} tcc_hwc_layer_1_t;

typedef struct tcc_hwc_display_contents_1 {
    int retireFenceFd;
    union {
        hwc_display_t dpy;
        buffer_handle_t outbuf;
    };
    union {
        hwc_surface_t sur;
        int outbufAcquireFenceFd;
    };
    uint32_t flags;
    size_t numHwLayers;
    tcc_hwc_layer_1_t hwLayers[0];
} tcc_hwc_display_contents_1_t;

_Static_assert(sizeof(tcc_hwc_layer_1_t) == 104, "TCC hwc_layer_1_t size must be 104");
_Static_assert(offsetof(tcc_hwc_layer_1_t, compositionType) == 0, "compositionType offset");
_Static_assert(offsetof(tcc_hwc_layer_1_t, hints) == 4, "hints offset");
_Static_assert(offsetof(tcc_hwc_layer_1_t, flags) == 8, "flags offset");
_Static_assert(offsetof(tcc_hwc_layer_1_t, handle) == 20, "handle offset");
_Static_assert(offsetof(tcc_hwc_layer_1_t, transform) == 24, "transform offset");
_Static_assert(offsetof(tcc_hwc_layer_1_t, blending) == 28, "blending offset");
_Static_assert(offsetof(tcc_hwc_layer_1_t, sourceCrop) == 32, "sourceCrop offset");
_Static_assert(offsetof(tcc_hwc_layer_1_t, displayFrame) == 48, "displayFrame offset");
_Static_assert(offsetof(tcc_hwc_layer_1_t, visibleRegionScreen) == 64, "visibleRegionScreen offset");
_Static_assert(offsetof(tcc_hwc_layer_1_t, acquireFenceFd) == 72, "acquireFenceFd offset");
_Static_assert(offsetof(tcc_hwc_layer_1_t, releaseFenceFd) == 76, "releaseFenceFd offset");
_Static_assert(offsetof(tcc_hwc_layer_1_t, planeAlpha) == 80, "planeAlpha offset");
_Static_assert(offsetof(tcc_hwc_display_contents_1_t, numHwLayers) == 16, "numHwLayers offset");
_Static_assert(offsetof(tcc_hwc_display_contents_1_t, hwLayers) == 20, "hwLayers offset");

static const hw_module_t *stock_module;
static hw_module_t proxy_module;
static pthread_mutex_t module_lock = PTHREAD_MUTEX_INITIALIZER;

struct display_scratch {
    tcc_hwc_display_contents_1_t *buf;
    size_t capacity;
};

struct hwc_wrapper {
    hwc_composer_device_1_t api;
    hwc_composer_device_1_t *real;
    framebuffer_device_t *fbdev;
    pthread_mutex_t lock;
    struct display_scratch scratch[HWC_NUM_DISPLAY_TYPES];
    int logged_ion_post;
};

static int is_tcc_framebuffer_handle(buffer_handle_t h) {
    if (!h) return 0;
    if (h->version != (int)sizeof(native_handle_t) ||
        h->numFds != TCC_PRIVATE_HANDLE_NUM_FDS ||
        h->numInts != TCC_PRIVATE_HANDLE_NUM_INTS) {
        return 0;
    }
    /* Offsets 0x18 (magic) and 0x1c (flags) map to data[3] and data[4]. */
    if (h->data[3] != TCC_PRIVATE_HANDLE_MAGIC) {
        return 0;
    }
    return (h->data[4] & TCC_PRIV_FLAGS_FRAMEBUFFER) != 0;
}

static tcc_hwc_display_contents_1_t *ensure_scratch(struct display_scratch *slot,
                                                    size_t num_layers) {
    if (!slot->buf || slot->capacity < num_layers) {
        size_t alloc_layers = num_layers ? num_layers : 1;
        size_t bytes = sizeof(tcc_hwc_display_contents_1_t) +
                       alloc_layers * sizeof(tcc_hwc_layer_1_t);
        tcc_hwc_display_contents_1_t *grown = realloc(slot->buf, bytes);
        if (!grown) return NULL;
        slot->buf = grown;
        slot->capacity = alloc_layers;
    }
    return slot->buf;
}

static void aosp_to_tcc_layer(const hwc_layer_1_t *src, tcc_hwc_layer_1_t *dst) {
    memset(dst, 0, sizeof(*dst));
    dst->compositionType = src->compositionType;
    dst->hints = src->hints;
    dst->flags = src->flags;
    if (src->compositionType == HWC_BACKGROUND) {
        dst->backgroundColor = src->backgroundColor;
    } else {
        dst->handle = src->handle;
        dst->transform = src->transform;
        dst->blending = src->blending;
        dst->sourceCropi = src->sourceCropi;
        dst->displayFrame = src->displayFrame;
        dst->visibleRegionScreen = src->visibleRegionScreen;
        dst->acquireFenceFd = src->acquireFenceFd;
        dst->releaseFenceFd = src->releaseFenceFd;
        dst->planeAlpha = src->planeAlpha;
    }
}

static int translate_displays_in(struct hwc_wrapper *w,
                                 size_t num_displays,
                                 hwc_display_contents_1_t **src_displays,
                                 tcc_hwc_display_contents_1_t **dst_displays) {
    size_t count = num_displays < HWC_NUM_DISPLAY_TYPES ? num_displays : HWC_NUM_DISPLAY_TYPES;
    for (size_t d = 0; d < num_displays; d++) {
        dst_displays[d] = NULL;
    }
    for (size_t d = 0; d < count; d++) {
        const hwc_display_contents_1_t *src = src_displays[d];
        if (!src) continue;
        tcc_hwc_display_contents_1_t *dst = ensure_scratch(&w->scratch[d], src->numHwLayers);
        if (!dst) return -ENOMEM;
        dst->retireFenceFd = src->retireFenceFd;
        dst->dpy = src->dpy;
        dst->sur = src->sur;
        dst->flags = src->flags;
        dst->numHwLayers = src->numHwLayers;
        for (size_t i = 0; i < src->numHwLayers; i++) {
            aosp_to_tcc_layer(&src->hwLayers[i], &dst->hwLayers[i]);
        }
        dst_displays[d] = dst;
    }
    return 0;
}

static int hwc_prepare(struct hwc_composer_device_1 *dev,
                       size_t num_displays,
                       hwc_display_contents_1_t **displays) {
    struct hwc_wrapper *w = (struct hwc_wrapper *)dev;
    tcc_hwc_display_contents_1_t *stack_lists[HWC_NUM_DISPLAY_TYPES];
    tcc_hwc_display_contents_1_t **tcc_lists = stack_lists;

    if (num_displays > HWC_NUM_DISPLAY_TYPES) {
        tcc_lists = calloc(num_displays, sizeof(*tcc_lists));
        if (!tcc_lists) return -ENOMEM;
    }

    pthread_mutex_lock(&w->lock);
    int err = translate_displays_in(w, num_displays, displays, tcc_lists);
    if (!err) {
        err = w->real->prepare(w->real, num_displays, (hwc_display_contents_1_t **)tcc_lists);
    }
    if (!err) {
        size_t count = num_displays < HWC_NUM_DISPLAY_TYPES ? num_displays : HWC_NUM_DISPLAY_TYPES;
        for (size_t d = 0; d < count; d++) {
            hwc_display_contents_1_t *dst = displays[d];
            const tcc_hwc_display_contents_1_t *src = tcc_lists[d];
            if (!dst || !src) continue;
            dst->flags = src->flags;
            for (size_t i = 0; i < dst->numHwLayers; i++) {
                dst->hwLayers[i].compositionType = src->hwLayers[i].compositionType;
                dst->hwLayers[i].hints = src->hwLayers[i].hints;
                dst->hwLayers[i].flags = src->hwLayers[i].flags;
            }
        }
    }
    pthread_mutex_unlock(&w->lock);

    if (tcc_lists != stack_lists) {
        free(tcc_lists);
    }
    return err;
}

static int hwc_set(struct hwc_composer_device_1 *dev,
                   size_t num_displays,
                   hwc_display_contents_1_t **displays) {
    struct hwc_wrapper *w = (struct hwc_wrapper *)dev;
    tcc_hwc_display_contents_1_t *stack_lists[HWC_NUM_DISPLAY_TYPES];
    tcc_hwc_display_contents_1_t **tcc_lists = stack_lists;

    if (num_displays > HWC_NUM_DISPLAY_TYPES) {
        tcc_lists = calloc(num_displays, sizeof(*tcc_lists));
        if (!tcc_lists) return -ENOMEM;
    }

    pthread_mutex_lock(&w->lock);
    int err = translate_displays_in(w, num_displays, displays, tcc_lists);
    if (!err) {
        /*
         * Stock hwcomposer's tc_update_fbTarget validates handle and pans fb0
         * to yoffset = handle->offset / stride (0 for ION handles) via
         * TCC_LCD_FBIOPUT_VSCREENINFO / FBIOPAN_DISPLAY, without copying from
         * ION. When libshim_gralloc redirects fbTarget to an ION buffer and
         * there is at least one HWC_FRAMEBUFFER layer (matching HWC's r9 > 0
         * branch into tc_update_fbTarget), wait on its acquire fence and copy
         * it into fb0 offset 0 via gralloc's fb_post(), then keep handle intact
         * so stock HWC still flushes fb0 and issues real sync/retire fences.
         */
        if (num_displays > HWC_DISPLAY_PRIMARY &&
            displays[HWC_DISPLAY_PRIMARY] &&
            tcc_lists[HWC_DISPLAY_PRIMARY] &&
            w->fbdev && w->fbdev->post) {
            hwc_display_contents_1_t *disp = displays[HWC_DISPLAY_PRIMARY];
            tcc_hwc_display_contents_1_t *tcc_disp = tcc_lists[HWC_DISPLAY_PRIMARY];
            int has_fb_comp = 0;
            for (size_t i = 0; i < disp->numHwLayers; i++) {
                const hwc_layer_1_t *l = &disp->hwLayers[i];
                if (!(l->flags & HWC_SKIP_LAYER) && l->handle &&
                    l->compositionType == HWC_FRAMEBUFFER) {
                    has_fb_comp = 1;
                    break;
                }
            }
            if (has_fb_comp) {
                for (size_t i = 0; i < disp->numHwLayers; i++) {
                    hwc_layer_1_t *layer = &disp->hwLayers[i];
                    if (layer->compositionType != HWC_FRAMEBUFFER_TARGET) continue;
                    if (!(layer->flags & HWC_SKIP_LAYER) &&
                        layer->handle && !is_tcc_framebuffer_handle(layer->handle)) {
                        if (layer->acquireFenceFd >= 0) {
                            sync_wait(layer->acquireFenceFd, 3000);
                            close(layer->acquireFenceFd);
                            layer->acquireFenceFd = -1;
                            tcc_disp->hwLayers[i].acquireFenceFd = -1;
                        }
                        int post_err = w->fbdev->post(w->fbdev, layer->handle);
                        if (post_err) {
                            ALOGE("fbdev->post failed for ION fbTarget: %d", post_err);
                        } else if (!w->logged_ion_post) {
                            ALOGI("Posted ION framebuffer target via gralloc fb_post()");
                            w->logged_ion_post = 1;
                        }
                    }
                    break;
                }
            }
        }

        err = w->real->set(w->real, num_displays, (hwc_display_contents_1_t **)tcc_lists);

        size_t count = num_displays < HWC_NUM_DISPLAY_TYPES ? num_displays : HWC_NUM_DISPLAY_TYPES;
        for (size_t d = 0; d < count; d++) {
            hwc_display_contents_1_t *dst = displays[d];
            const tcc_hwc_display_contents_1_t *src = tcc_lists[d];
            if (!dst || !src) continue;
            dst->retireFenceFd = src->retireFenceFd;
            for (size_t i = 0; i < dst->numHwLayers; i++) {
                dst->hwLayers[i].acquireFenceFd = src->hwLayers[i].acquireFenceFd;
                dst->hwLayers[i].releaseFenceFd = src->hwLayers[i].releaseFenceFd;
            }
        }
    }
    pthread_mutex_unlock(&w->lock);

    if (tcc_lists != stack_lists) {
        free(tcc_lists);
    }
    return err;
}

static int hwc_event_control(struct hwc_composer_device_1 *dev, int disp, int event, int enabled) {
    struct hwc_wrapper *w = (struct hwc_wrapper *)dev;
    return w->real->eventControl(w->real, disp, event, enabled);
}

static int hwc_blank(struct hwc_composer_device_1 *dev, int disp, int blank) {
    struct hwc_wrapper *w = (struct hwc_wrapper *)dev;
    return w->real->blank(w->real, disp, blank);
}

static int hwc_query(struct hwc_composer_device_1 *dev, int what, int *value) {
    struct hwc_wrapper *w = (struct hwc_wrapper *)dev;
    return w->real->query(w->real, what, value);
}

static void hwc_register_procs(struct hwc_composer_device_1 *dev, hwc_procs_t const *procs) {
    struct hwc_wrapper *w = (struct hwc_wrapper *)dev;
    w->real->registerProcs(w->real, procs);
}

static void hwc_dump(struct hwc_composer_device_1 *dev, char *buff, int buff_len) {
    struct hwc_wrapper *w = (struct hwc_wrapper *)dev;
    w->real->dump(w->real, buff, buff_len);
}

static int hwc_get_display_configs(struct hwc_composer_device_1 *dev,
                                   int disp,
                                   uint32_t *configs,
                                   size_t *num_configs) {
    struct hwc_wrapper *w = (struct hwc_wrapper *)dev;
    return w->real->getDisplayConfigs(w->real, disp, configs, num_configs);
}

static int hwc_get_display_attributes(struct hwc_composer_device_1 *dev,
                                      int disp,
                                      uint32_t config,
                                      const uint32_t *attributes,
                                      int32_t *values) {
    struct hwc_wrapper *w = (struct hwc_wrapper *)dev;
    return w->real->getDisplayAttributes(w->real, disp, config, attributes, values);
}

static int hwc_close(hw_device_t *dev) {
    struct hwc_wrapper *w = (struct hwc_wrapper *)dev;
    int result = w->real->common.close(&w->real->common);
    if (w->fbdev) {
        framebuffer_close(w->fbdev);
    }
    for (size_t d = 0; d < HWC_NUM_DISPLAY_TYPES; d++) {
        free(w->scratch[d].buf);
    }
    pthread_mutex_destroy(&w->lock);
    free(w);
    return result;
}

static void unlock_tcc_fb(void) {
    int fd = open("/dev/graphics/fb0", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        ALOGW("Failed to open /dev/graphics/fb0 for unlock: %s", strerror(errno));
        return;
    }
    int unlock = 0;
    if (ioctl(fd, TCC_FB_UPDATE_LOCK, &unlock) < 0) {
        ALOGW("TCC_FB_UPDATE_LOCK(0) failed: %s", strerror(errno));
    } else {
        ALOGI("Unlocked Telechips fb0 update lock");
    }
    close(fd);
}

static int open_device(const hw_module_t *module, const char *name, hw_device_t **out) {
    if (module != &proxy_module) return -EINVAL;
    if (strcmp(name, HWC_HARDWARE_COMPOSER) != 0) {
        return stock_module->methods->open(stock_module, name, out);
    }

    struct hwc_wrapper *w = calloc(1, sizeof(*w));
    if (!w) return -ENOMEM;

    int result = stock_module->methods->open(stock_module, name, (hw_device_t **)&w->real);
    if (result) {
        free(w);
        return result;
    }

    pthread_mutex_init(&w->lock, NULL);
    unlock_tcc_fb();

    const hw_module_t *gralloc_mod = NULL;
    if (hw_get_module_by_class(GRALLOC_HARDWARE_MODULE_ID, NULL, &gralloc_mod) == 0) {
        int fb_err = framebuffer_open(gralloc_mod, &w->fbdev);
        if (fb_err) {
            ALOGW("framebuffer_open failed (%d); ION fbTarget copy disabled", fb_err);
            w->fbdev = NULL;
        }
    } else {
        ALOGW("gralloc module unavailable; ION fbTarget copy disabled");
    }

    w->api = *w->real;
    w->api.common.close = hwc_close;
    if (w->real->prepare) w->api.prepare = hwc_prepare;
    if (w->real->set) w->api.set = hwc_set;
    if (w->real->eventControl) w->api.eventControl = hwc_event_control;
    if (w->real->blank) w->api.blank = hwc_blank;
    if (w->real->query) w->api.query = hwc_query;
    if (w->real->registerProcs) w->api.registerProcs = hwc_register_procs;
    if (w->real->dump) w->api.dump = hwc_dump;
    if (w->real->getDisplayConfigs) w->api.getDisplayConfigs = hwc_get_display_configs;
    if (w->real->getDisplayAttributes) w->api.getDisplayAttributes = hwc_get_display_attributes;

    ALOGI("Wrapped Telechips HWC1 (%#x) with 96B<->104B layer ABI shim", w->real->common.version);
    *out = &w->api.common;
    return 0;
}

int hw_get_module(const char *id, const hw_module_t **out) {
    static hw_module_methods_t methods = { .open = open_device };
    int result = hw_get_module_by_class(id, NULL, out);
    if (result || strcmp(id, HWC_HARDWARE_MODULE_ID) != 0) {
        return result;
    }

    pthread_mutex_lock(&module_lock);
    if (!stock_module) {
        stock_module = *out;
        proxy_module = *stock_module;
        proxy_module.methods = &methods;
    }
    if (*out == stock_module) {
        *out = &proxy_module;
    }
    pthread_mutex_unlock(&module_lock);
    return 0;
}
