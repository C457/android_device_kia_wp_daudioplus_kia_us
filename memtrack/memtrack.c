/*
 * Minimal Telechips TCC897x memtrack stub HAL.
 */

#include <errno.h>
#include <hardware/memtrack.h>

static int tcc_memtrack_init(const struct memtrack_module *module) {
    (void)module;
    return 0;
}

static int tcc_memtrack_get_memory(const struct memtrack_module *module,
                                   pid_t pid,
                                   int type,
                                   struct memtrack_record *records,
                                   size_t *num_records) {
    (void)module;
    (void)pid;
    (void)type;
    (void)records;
    if (num_records) {
        *num_records = 0;
    }
    return -ENODEV;
}

static struct hw_module_methods_t tcc_memtrack_module_methods = {
    .open = NULL,
};

struct memtrack_module HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = MEMTRACK_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = MEMTRACK_HARDWARE_MODULE_ID,
        .name = "Telechips TCC897x Memory Tracker Stub HAL",
        .author = "LineageOS",
        .methods = &tcc_memtrack_module_methods,
    },
    .init = tcc_memtrack_init,
    .getMemory = tcc_memtrack_get_memory,
};
