// Kia V014 recovery sends SYS_CPU_ALIVE_C_RESP once per second.
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

static int send_alive(int fd)
{
    struct termios tty;
    // The V014 recovery frame is exactly eight fixed bytes and their XOR.
    uint8_t frame[] = {0xff, 0x8a, 0x01, 0x01, 0x01, 0x0f, 0x00, 0x01, 0};

    if (tcgetattr(fd, &tty) < 0)
        return -1;
    cfmakeraw(&tty);
    if (cfsetospeed(&tty, B115200) < 0 || cfsetispeed(&tty, B115200) < 0 ||
        tcsetattr(fd, TCSANOW, &tty) < 0)
        return -1;

    for (size_t i = 0; i < sizeof(frame) - 1; ++i)
        frame[sizeof(frame) - 1] ^= frame[i];

    size_t offset = 0;
    while (offset < sizeof(frame)) {
        ssize_t n = write(fd, frame + offset, sizeof(frame) - offset);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return -1;
        if (n == 0) {
            errno = EIO;
            return -1;
        }
        offset += n;
    }
    return tcdrain(fd);
}

int main(void)
{
    int logfd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    unsigned int sent = 0, failures = 0;

    for (;;) {
        int fd = open("/dev/ttyTCC2", O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (fd < 0 || send_alive(fd) < 0) {
            int error = errno;
            if (++failures == 1 || failures % 10 == 0)
                dprintf(logfd, "<3>tcc_micomd: UART2 failure %u: %s\n",
                        failures, strerror(error));
        } else {
            if (++sent == 1 || failures || sent % 30 == 0)
                dprintf(logfd, "<6>tcc_micomd: alive frames sent: %u\n", sent);
            failures = 0;
        }
        if (fd >= 0)
            close(fd);
        sleep(1);
    }
}
