// Android owns UART2 continuously. Recovery uses micom_watchdog.c instead.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#ifndef MICOM_UART
#define MICOM_UART "/dev/ttyTCC2"
#endif

enum { HEADER = 8, MAX_PAYLOAD = 512, FRAME_CAPACITY = HEADER + MAX_PAYLOAD + 1 };

static uint8_t checksum(const uint8_t *data, size_t len)
{
    uint8_t sum = 0;
    while (len--)
        sum ^= *data++;
    return sum;
}

static int reply_alive(int fd, uint8_t counter)
{
    // SYS_CPU_ALIVE_C_RESP: module 0x8a -> 1, one counter byte plus XOR.
    uint8_t reply[] = {0xff, 0x8a, 1, 1, 1, 0x0f, 0, 2, counter, 0};
    reply[sizeof(reply) - 1] = checksum(reply, sizeof(reply) - 1);
    for (size_t pos = 0; pos < sizeof(reply);) {
        ssize_t n = write(fd, reply + pos, sizeof(reply) - pos);
        if (n < 0 && errno == EINTR)
            continue;
        if (n == 0)
            errno = EIO;
        if (n <= 0)
            return -1;
        pos += n;
    }
    return 0;
}

static int serve(int fd, int logfd)
{
    struct termios tty;
    if (tcgetattr(fd, &tty) < 0)
        return -1;
    cfmakeraw(&tty);
    tty.c_cflag &= ~(CSTOPB | CRTSCTS);
    tty.c_cflag |= CLOCAL | CREAD;
    tty.c_cc[VMIN] = 1;
    tty.c_cc[VTIME] = 0;
    if (cfsetispeed(&tty, B115200) < 0 || cfsetospeed(&tty, B115200) < 0 ||
        tcsetattr(fd, TCSANOW, &tty) < 0)
        return -1;

    static const uint8_t alive[] = {0xff, 1, 0x8a, 1, 0x81, 0x0f};
    struct pollfd uart = {.fd = fd, .events = POLLIN};
    uint8_t buf[FRAME_CAPACITY];
    size_t used = 0;
    unsigned int replies = 0;
    for (;;) {
        // A partial frame cannot hold up the next request across an idle gap.
        int ready = poll(&uart, 1, used ? 500 : -1);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0)
            return -1;
        if (ready && !(uart.revents & POLLIN)) {
            errno = EIO;
            return -1;
        }
        if (ready) {
            ssize_t n = read(fd, buf + used, sizeof(buf) - used);
            if (n < 0 && errno == EINTR)
                continue;
            if (n == 0)
                errno = EIO;
            if (n <= 0)
                return -1;
            used += n;
        }

        size_t pos = 0;
        while (pos < used) {
            if (buf[pos] != 0xff) {
                ++pos;
                continue;
            }
            size_t left = used - pos;
            if (left < HEADER)
                break;
            const uint8_t *frame = buf + pos;
            // Big-endian length includes the checksum, excluding the header.
            size_t len = ((size_t)frame[6] << 8) | frame[7];
            if (!len || len > MAX_PAYLOAD + 1) {
                ++pos;
                continue;
            }
            if (left < HEADER + len) {
                if (ready)
                    break;
                ++pos;
                continue;
            }
            if (checksum(frame, HEADER + len)) {
                ++pos;
                continue;
            }
            if (!memcmp(frame, alive, sizeof(alive))) {
                if (reply_alive(fd, replies % 100) < 0)
                    return -1;
                if (++replies == 1 || replies % 100 == 0)
                    dprintf(logfd, "<6>tcc_micomd: CPU alive replies: %u\n", replies);
            }
            pos += HEADER + len;
        }
        used = ready ? used - pos : 0;
        if (used && pos)
            memmove(buf, buf + pos, used);
    }
}

int main(void)
{
    int logfd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    for (;;) {
        int fd = open(MICOM_UART, O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (fd >= 0)
            serve(fd, logfd);
        int error = errno;
        if (fd >= 0)
            close(fd);
        dprintf(logfd, "<3>tcc_micomd: UART2: %s, retrying\n", strerror(error));
        sleep(1);
    }
}
