#include <stddef.h>
#include <stdint.h>
#include <sys/ioctl.h>

// Telechips 32-bit ABI from drivers/staging/android/uapi/ion.h.
struct ion_phys_data {
    int32_t handle;
    uint32_t paddr;
    uint32_t len;
};

#define ION_IOC_PHYS _IOWR('I', 8, struct ion_phys_data)

// The legacy HAL passes the ION handle ID in the second argument.
void *get_paddr_from_ion_buffer(int fd, int32_t handle)
{
    struct ion_phys_data data = { .handle = handle };

    if (ioctl(fd, ION_IOC_PHYS, &data) < 0)
        return NULL;

    return (void *)(uintptr_t)data.paddr;
}
