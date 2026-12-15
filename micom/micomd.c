// Android owns UART2 continuously. Recovery uses micom_watchdog.c instead.
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/rtc.h>
#include <linux/uinput.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/system_properties.h>
#include <sys/un.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#ifndef MICOM_UART
#define MICOM_UART "/dev/ttyTCC2"
#endif

#ifndef KEY_VOICECOMMAND
#define KEY_VOICECOMMAND 582
#endif

enum { HEADER = 8, MAX_PAYLOAD = 512, FRAME_CAPACITY = HEADER + MAX_PAYLOAD + 1 };

#define TCC_MICOM_TIME_SOCK_NAME "tcc_micom_gps_time"
#define TCC_MICOM_TIME_MAGIC     0x54434754U /* "TCGT" */
#define TCC_MICOM_BL_SOCK_NAME   "tcc_micom_backlight"
#define TCC_MICOM_BL_MAGIC       0x5443424CU /* "TCBL" */
#define CLOCK_MIN_VALID_EPOCH    1577836800LL /* 2020-01-01 00:00:00 UTC */
#define CLOCK_MAX_VALID_EPOCH    2147483647LL /* max 32-bit signed time_t (2038-01-19) */
#define CLOCK_SYNC_INTERVAL_MS   30000LL

struct tcc_gps_time_msg {
    uint32_t magic;
    uint64_t utc_ms;
    uint8_t  time_source;
    uint8_t  valid;
    uint16_t reserved;
} __attribute__((packed));

struct tcc_backlight_msg {
    uint32_t magic;
    uint8_t  brightness;
    uint8_t  reserved[3];
} __attribute__((packed));

struct clock_sync_state {
    int gps_synced;
    int force_send;
    int last_sent_min;
    int64_t next_tx_ms;
    unsigned int tx_count;
};

struct backlight_state {
    int last_on;
    int last_brightness;
    int manual_mode_sent;
};

static uint8_t checksum(const uint8_t *data, size_t len)
{
    uint8_t sum = 0;
    while (len--)
        sum ^= *data++;
    return sum;
}

static const uint16_t kSupportedKeys[] = {
    KEY_MUTE,
    KEY_VOLUMEDOWN,
    KEY_VOLUMEUP,
    KEY_POWER,
    KEY_MENU,
    KEY_BACK,
    KEY_NEXTSONG,
    KEY_PLAYPAUSE,
    KEY_PREVIOUSSONG,
    KEY_PHONE,
    KEY_HOMEPAGE,
    KEY_VOICECOMMAND,
};

/*
 * Map Kia K5 (DL3) MICOM scancode ((typecode << 4) | keycode_low) to a Linux
 * keycode understood by Android Generic.kl. Returns 0 for stubbed/unmapped keys.
 */
static uint16_t map_dl3_scancode(uint8_t scancode)
{
    switch (scancode) {
    /* Row 1 (typecode 0) */
    case 1:   return KEY_POWER;        /* POWER_AVN (left knob press) */
    case 2:   return 0;                /* SHORTCUT_MAP (stubbed for Maps hook) */
    case 3:   return 0;                /* SHORTCUT_NAVI (stubbed for Navi hook) */
    case 4:   return KEY_HOMEPAGE;     /* SHORTCUT_CUSTOM (star) -> Android HOME */

    /* Row 2 (typecode 1) */
    case 18:  return 0;                /* SHORTCUT_RADIO (stubbed for Radio app) */
    case 19:  return KEY_PLAYPAUSE;    /* SHORTCUT_MEDIA */
    case 20:  return KEY_PREVIOUSSONG; /* SEEK_DOWN */
    case 21:  return KEY_NEXTSONG;     /* SEEK_UP */
    case 22:  return KEY_MENU;         /* SHORTCUT_SETUP */

    /* Steering wheel (typecode 2) */
    case 33:  return KEY_POWER;        /* STB_POWER */
    case 34:  return KEY_NEXTSONG;     /* CHANNEL_UP */
    case 35:  return KEY_PREVIOUSSONG; /* CHANNEL_DOWN */
    case 36:  return 0;                /* SHORTCUT_MODE (stubbed) */
    case 37:  return KEY_MUTE;         /* MUTE */
    case 38:  return KEY_VOLUMEUP;     /* VOLUME_UP */
    case 39:  return KEY_VOLUMEDOWN;   /* VOLUME_DOWN */
    case 40:  return KEY_VOICECOMMAND; /* SHORTCUT_PTT -> VOICE_ASSIST */
    case 41:  return KEY_BACK;         /* ENDCALL -> BACK */
    case 42:  return KEY_PHONE;        /* CALL */

    default:  return 0;
    }
}

static int uinput_open_device(int logfd)
{
    int ufd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (ufd < 0) {
        dprintf(logfd, "<4>tcc_micomd: /dev/uinput open failed: %s\n", strerror(errno));
        return -1;
    }

    if (ioctl(ufd, UI_SET_EVBIT, EV_KEY) < 0 ||
        ioctl(ufd, UI_SET_EVBIT, EV_SYN) < 0) {
        dprintf(logfd, "<4>tcc_micomd: uinput UI_SET_EVBIT failed: %s\n", strerror(errno));
        close(ufd);
        return -1;
    }

    for (size_t i = 0; i < sizeof(kSupportedKeys) / sizeof(kSupportedKeys[0]); ++i) {
        if (ioctl(ufd, UI_SET_KEYBIT, kSupportedKeys[i]) < 0) {
            dprintf(logfd, "<4>tcc_micomd: uinput UI_SET_KEYBIT(%u) failed: %s\n",
                    kSupportedKeys[i], strerror(errno));
            close(ufd);
            return -1;
        }
    }

    struct uinput_user_dev udev;
    memset(&udev, 0, sizeof(udev));
    snprintf(udev.name, sizeof(udev.name), "daudio_dl3_keys");
    udev.id.bustype = BUS_VIRTUAL;
    udev.id.vendor = 0x1234;
    udev.id.product = 0x2345;
    udev.id.version = 1;

    if (write(ufd, &udev, sizeof(udev)) != (ssize_t)sizeof(udev) ||
        ioctl(ufd, UI_DEV_CREATE) < 0) {
        dprintf(logfd, "<4>tcc_micomd: uinput UI_DEV_CREATE failed: %s\n", strerror(errno));
        close(ufd);
        return -1;
    }

    dprintf(logfd, "<6>tcc_micomd: registered uinput device daudio_dl3_keys\n");
    return ufd;
}

static void uinput_emit_key(int ufd, uint16_t code, int32_t value)
{
    if (ufd < 0 || !code)
        return;

    struct input_event ev[2];
    memset(ev, 0, sizeof(ev));
    ev[0].type = EV_KEY;
    ev[0].code = code;
    ev[0].value = value;
    ev[1].type = EV_SYN;
    ev[1].code = SYN_REPORT;
    ev[1].value = 0;

    (void)write(ufd, ev, sizeof(ev));
}

static void handle_key_frame(int ufd, int logfd, const uint8_t *frame, size_t len)
{
    /*
     * Stock micomd key frame layout:
     *   frame[1] == 0x07, frame[2] == 0x84
     *   skip frame[4] == 0x87 && frame[5] in {2, 3, 11, 12} (stuck/swap/info_mkbd)
     *   frame[8] = typecode (0..7 push keys, 8 = volume rotary)
     *   frame[9] = (keycode_high << 4) | keycode_low
     */
    if (len < 3)
        return;
    if (frame[1] != 0x07 || frame[2] != 0x84)
        return;
    if (frame[4] == 0x87 &&
        (frame[5] == 2 || frame[5] == 3 || frame[5] == 11 || frame[5] == 12))
        return;

    uint8_t typecode = frame[8];
    uint8_t keycode_high = (uint8_t)(frame[9] >> 4);
    uint8_t keycode_low = (uint8_t)(frame[9] & 0x0f);

    if (typecode <= 7) {
        uint8_t scancode = (uint8_t)((typecode << 4) | keycode_low);
        uint16_t linux_key = map_dl3_scancode(scancode);
        dprintf(logfd, "<6>tcc_micomd: key type=%u code=%u state=%u scancode=%u -> key=%u\n",
                typecode, keycode_low, keycode_high, scancode, linux_key);
        if (linux_key && (keycode_high == 0 || keycode_high == 1))
            uinput_emit_key(ufd, linux_key, keycode_high);
        return;
    }

    if (typecode == 8 && (keycode_high == 0 || keycode_high == 1)) {
        /* Left rotary knob: 0 = CCW (volume down), 1 = CW (volume up). */
        uint16_t linux_key = (keycode_high == 1) ? KEY_VOLUMEUP : KEY_VOLUMEDOWN;
        unsigned int ticks = keycode_low ? keycode_low : 1;
        if (ticks > 8)
            ticks = 8;
        dprintf(logfd, "<6>tcc_micomd: rotary vol dir=%u ticks=%u -> key=%u\n",
                keycode_high, ticks, linux_key);
        for (unsigned int i = 0; i < ticks; ++i) {
            uinput_emit_key(ufd, linux_key, 1);
            uinput_emit_key(ufd, linux_key, 0);
        }
        return;
    }

    dprintf(logfd, "<6>tcc_micomd: unhandled key frame type=%u high=%u low=%u\n",
            typecode, keycode_high, keycode_low);
}

static int64_t monotonic_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
        return 0;
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int write_all(int fd, const uint8_t *data, size_t len)
{
    for (size_t pos = 0; pos < len;) {
        ssize_t n = write(fd, data + pos, len - pos);
        if (n < 0 && errno == EINTR)
            continue;
        if (n == 0)
            errno = EIO;
        if (n <= 0)
            return -1;
        pos += (size_t)n;
    }
    return 0;
}

static int send_periodic_alive(int fd)
{
    // V014 SYS_CPU_ALIVE_C_RESP: fixed 8-byte header + XOR (proven in recovery).
    uint8_t frame[] = {0xff, 0x8a, 0x01, 0x01, 0x01, 0x0f, 0x00, 0x01, 0};
    frame[sizeof(frame) - 1] = checksum(frame, sizeof(frame) - 1);
    return write_all(fd, frame, sizeof(frame));
}

static int send_boot_mode_req(int fd)
{
    /* SystemService.requestBootMode: 0x8a -> 0x01, cmd 0x01 0x01 */
    uint8_t frame[] = {0xff, 0x8a, 0x01, 0x01, 0x01, 0x01, 0x00, 0x01, 0};
    frame[sizeof(frame) - 1] = checksum(frame, sizeof(frame) - 1);
    return write_all(fd, frame, sizeof(frame));
}

static int send_variant_code_req(int fd)
{
    /* SystemService.requestVariantCode: 0x8a -> 0x01, cmd 0x01 0x17 */
    uint8_t frame[] = {0xff, 0x8a, 0x01, 0x01, 0x01, 0x17, 0x00, 0x01, 0};
    frame[sizeof(frame) - 1] = checksum(frame, sizeof(frame) - 1);
    return write_all(fd, frame, sizeof(frame));
}

static int reply_alive(int fd, uint8_t counter)
{
    // SYS_CPU_ALIVE_C_RESP: module 0x8a -> 1, one counter byte plus XOR.
    uint8_t reply[] = {0xff, 0x8a, 1, 1, 1, 0x0f, 0, 2, counter, 0};
    reply[sizeof(reply) - 1] = checksum(reply, sizeof(reply) - 1);
    return write_all(fd, reply, sizeof(reply));
}

static int prop_is_disabled(const char *name)
{
    char val[PROP_VALUE_MAX];
    if (__system_property_get(name, val) > 0 && val[0] == '0' && val[1] == '\0')
        return 1;
    return 0;
}

static int prop_is_enabled(const char *name)
{
    char val[PROP_VALUE_MAX];
    if (__system_property_get(name, val) > 0 && val[0] == '1' && val[1] == '\0')
        return 1;
    return 0;
}

static int prop_get_int(const char *name, int fallback)
{
    char val[PROP_VALUE_MAX];
    if (__system_property_get(name, val) <= 0)
        return fallback;
    char *end = NULL;
    long v = strtol(val, &end, 10);
    if (!end || end == val || *end != '\0')
        return fallback;
    return (int)v;
}

static int open_abstract_dgram_socket(const char *sock_name, int logfd)
{
    int sfd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (sfd < 0) {
        dprintf(logfd, "<4>tcc_micomd: @%s socket failed: %s\n", sock_name, strerror(errno));
        return -1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t name_len = strlen(sock_name);
    addr.sun_path[0] = '\0';
    memcpy(&addr.sun_path[1], sock_name, name_len);
    socklen_t addr_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + name_len);

    if (bind(sfd, (const struct sockaddr *)&addr, addr_len) < 0) {
        dprintf(logfd, "<4>tcc_micomd: @%s bind failed: %s\n", sock_name, strerror(errno));
        close(sfd);
        return -1;
    }

    dprintf(logfd, "<6>tcc_micomd: listening on @%s\n", sock_name);
    return sfd;
}

static int send_backlight_dimming_mode(int fd, uint8_t mode)
{
    /* VideoSetupService.setDim: 0x8c -> 0x08, cmd 0x08 0x01 (0=auto,1=day,2=night,3=manual) */
    uint8_t frame[] = {0xff, 0x8c, 0x08, 0x01, 0x08, 0x01, 0x00, 0x02, mode, 0};
    frame[sizeof(frame) - 1] = checksum(frame, sizeof(frame) - 1);
    return write_all(fd, frame, sizeof(frame));
}

static int send_backlight_rheostat(int fd, uint8_t on_off)
{
    /* VideoSetupService.setRheostatOnOff: 0x8c -> 0x08, cmd 0x08 0x0b (1=off, 2=on) */
    uint8_t frame[] = {0xff, 0x8c, 0x08, 0x01, 0x08, 0x0b, 0x00, 0x02, on_off, 0};
    frame[sizeof(frame) - 1] = checksum(frame, sizeof(frame) - 1);
    return write_all(fd, frame, sizeof(frame));
}

static int send_backlight_option(int fd, uint8_t option)
{
    /* VideoSetupService.setNewBrightnessSettingOption: 0x8c -> 0x08, cmd 0x08 0x18 (1=auto, 2=manual) */
    uint8_t frame[] = {0xff, 0x8c, 0x08, 0x01, 0x08, 0x18, 0x00, 0x02, option, 0};
    frame[sizeof(frame) - 1] = checksum(frame, sizeof(frame) - 1);
    return write_all(fd, frame, sizeof(frame));
}

static int send_backlight_power(int fd, uint8_t on_off)
{
    /* Stock lights.tcc897x.so set_backlight_state: 0x8c -> 0x08, cmd 0x08 0x02 */
    uint8_t frame[] = {0xff, 0x8c, 0x08, 0x01, 0x08, 0x02, 0x00, 0x02, on_off ? 1U : 0U, 0};
    frame[sizeof(frame) - 1] = checksum(frame, sizeof(frame) - 1);
    return write_all(fd, frame, sizeof(frame));
}

static int send_backlight_user_level(int fd, uint16_t level)
{
    /* VideoSetupService.setUserBrightness: 0x8c -> 0x08, cmd 0x08 0x1a, 2-byte BE (100..1000) */
    uint8_t frame[] = {
        0xff, 0x8c, 0x08, 0x01, 0x08, 0x1a, 0x00, 0x03,
        (uint8_t)(level >> 8), (uint8_t)(level & 0xffU), 0
    };
    frame[sizeof(frame) - 1] = checksum(frame, sizeof(frame) - 1);
    return write_all(fd, frame, sizeof(frame));
}

static int send_backlight_dimming_level(int fd, uint8_t mode, uint8_t level)
{
    /* VideoSetupService.requestDimmingBrightness: 0x8c -> 0x08, cmd 0x08 0x07, [mode, level] */
    uint8_t frame[] = {0xff, 0x8c, 0x08, 0x01, 0x08, 0x07, 0x00, 0x03, mode, level, 0};
    frame[sizeof(frame) - 1] = checksum(frame, sizeof(frame) - 1);
    return write_all(fd, frame, sizeof(frame));
}

static int handle_backlight_dgram(int fd, int bfd, int logfd, struct backlight_state *bs)
{
    struct tcc_backlight_msg msg;
    int latest = -1;
    for (;;) {
        ssize_t n = recv(bfd, &msg, sizeof(msg), MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == (ssize_t)sizeof(msg) && msg.magic == TCC_MICOM_BL_MAGIC)
            latest = (int)msg.brightness;
    }
    if (latest < 0 || latest == bs->last_brightness)
        return 0;

    int on = (latest > 0) ? 1 : 0;
    if (bs->last_on != on) {
        if (send_backlight_power(fd, (uint8_t)on) < 0)
            return -1;
        bs->last_on = on;
    }

    int mode = prop_get_int("persist.vendor.tcc.backlight.mode", 0);
    uint16_t user_level = 0;
    uint8_t dim_lvl = 0;

    if (on) {
        /*
         * Switch MICOM out of auto/rheostat brightness once so it honors
         * manual brightness frames (0x081a / 0x0807).
         */
        if (!bs->manual_mode_sent) {
            if (send_backlight_rheostat(fd, 1) < 0 ||
                send_backlight_option(fd, 2) < 0 ||
                send_backlight_dimming_mode(fd, 3) < 0)
                return -1;
            bs->manual_mode_sent = 1;
            dprintf(logfd, "<6>tcc_micomd: switched MICOM backlight to manual mode\n");
        }

        /*
         * persist.vendor.tcc.backlight.mode:
         *   0 (default): 0x081a user brightness (100..1000, step 10 — DL3 range)
         *   1:           0x0807 dimming brightness (1..20 for day & night)
         *   2:           send both
         */
        if (mode == 0 || mode == 2) {
            int max_lvl = prop_get_int("persist.vendor.tcc.backlight.max", 1000);
            int min_lvl = prop_get_int("persist.vendor.tcc.backlight.min", 100);
            if (max_lvl < 10 || max_lvl > 1000)
                max_lvl = 1000;
            if (min_lvl < 1 || min_lvl > max_lvl)
                min_lvl = (max_lvl >= 100) ? 100 : 1;
            int raw = min_lvl + (((latest * (max_lvl - min_lvl)) + 127) / 255);
            if (max_lvl >= 100)
                raw = ((raw + 5) / 10) * 10; /* DisplaySettings sends multiples of 10 */
            if (raw < min_lvl)
                raw = min_lvl;
            if (raw > max_lvl)
                raw = max_lvl;
            user_level = (uint16_t)raw;
            if (send_backlight_user_level(fd, user_level) < 0)
                return -1;
        }
        if (mode == 1 || mode == 2) {
            dim_lvl = (uint8_t)(((latest * 20) + 127) / 255);
            if (dim_lvl < 1)
                dim_lvl = 1;
            if (send_backlight_dimming_level(fd, 1, dim_lvl) < 0 ||
                send_backlight_dimming_level(fd, 2, dim_lvl) < 0)
                return -1;
        }
    }

    bs->last_brightness = latest;
    dprintf(logfd, "<6>tcc_micomd: backlight=%d on=%d mode=%d user=%u dim=%u\n",
            latest, on, mode, (unsigned)user_level, (unsigned)dim_lvl);
    return 0;
}

static void sync_rtc_utc(const struct tm *utc_tm, int logfd)
{
    int rfd = open("/dev/rtc0", O_RDWR | O_CLOEXEC);
    if (rfd < 0)
        return;

    struct rtc_time rt;
    memset(&rt, 0, sizeof(rt));
    rt.tm_sec = utc_tm->tm_sec;
    rt.tm_min = utc_tm->tm_min;
    rt.tm_hour = utc_tm->tm_hour;
    rt.tm_mday = utc_tm->tm_mday;
    rt.tm_mon = utc_tm->tm_mon;
    rt.tm_year = utc_tm->tm_year;
    rt.tm_wday = utc_tm->tm_wday;
    rt.tm_yday = utc_tm->tm_yday;
    rt.tm_isdst = 0;

    if (ioctl(rfd, RTC_SET_TIME, &rt) < 0)
        dprintf(logfd, "<4>tcc_micomd: RTC_SET_TIME failed: %s\n", strerror(errno));
    close(rfd);
}

static void handle_gps_time_dgram(int tfd, int logfd, struct clock_sync_state *cs)
{
    struct tcc_gps_time_msg msg;
    for (;;) {
        ssize_t n = recv(tfd, &msg, sizeof(msg), MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n != (ssize_t)sizeof(msg))
            continue;
        if (msg.magic != TCC_MICOM_TIME_MAGIC || !msg.valid)
            continue;

        int64_t gps_sec = (int64_t)(msg.utc_ms / 1000ULL);
        int64_t gps_nsec = (int64_t)(msg.utc_ms % 1000ULL) * 1000000LL;
        if (gps_sec < CLOCK_MIN_VALID_EPOCH || gps_sec > CLOCK_MAX_VALID_EPOCH)
            continue;

        struct timespec cur;
        int64_t diff_ms = 2000;
        if (clock_gettime(CLOCK_REALTIME, &cur) == 0) {
            int64_t cur_ms = (int64_t)cur.tv_sec * 1000LL + (int64_t)(cur.tv_nsec / 1000000L);
            diff_ms = (int64_t)msg.utc_ms - cur_ms;
            if (diff_ms < 0)
                diff_ms = -diff_ms;
        }

        if (diff_ms >= 2000) {
            struct timespec ts;
            ts.tv_sec = (time_t)gps_sec;
            ts.tv_nsec = (long)gps_nsec;
            if (clock_settime(CLOCK_REALTIME, &ts) == 0) {
                time_t t = (time_t)gps_sec;
                struct tm utc_tm;
                if (gmtime_r(&t, &utc_tm)) {
                    sync_rtc_utc(&utc_tm, logfd);
                    dprintf(logfd, "<6>tcc_micomd: synced system/RTC clock from GPS UTC %04d-%02d-%02d %02d:%02d:%02d\n",
                            utc_tm.tm_year + 1900, utc_tm.tm_mon + 1, utc_tm.tm_mday,
                            utc_tm.tm_hour, utc_tm.tm_min, utc_tm.tm_sec);
                }
            } else {
                dprintf(logfd, "<4>tcc_micomd: clock_settime failed: %s\n", strerror(errno));
            }
        }

        if (!cs->gps_synced || diff_ms >= 2000) {
            cs->gps_synced = 1;
            cs->force_send = 1;
        }
    }
}

static int send_cgw_utc_time(int fd, const struct tm *utc_tm)
{
    int year = utc_tm->tm_year + 1900;
    if (year < 2000 || year > 2099)
        return 0;

    /* TimePolicyService.sendGPSDateToCGWNew: 0x8a -> 0x01, cmd 0x01 0x60, 6-byte UTC */
    uint8_t frame[] = {
        0xff, 0x8a, 0x01, 0x01, 0x01, 0x60, 0x00, 0x07,
        (uint8_t)(year - 2000),
        (uint8_t)(utc_tm->tm_mon + 1),
        (uint8_t)utc_tm->tm_mday,
        (uint8_t)utc_tm->tm_hour,
        (uint8_t)utc_tm->tm_min,
        (uint8_t)utc_tm->tm_sec,
        0
    };
    frame[sizeof(frame) - 1] = checksum(frame, sizeof(frame) - 1);
    return write_all(fd, frame, sizeof(frame));
}

static int send_can_local_clock(int fd, const struct tm *loc_tm, int gps_synced)
{
    int year = loc_tm->tm_year + 1900;
    if (year < 2000 || year > 2199)
        return 0;

    uint8_t src = gps_synced ? 2U : 1U; /* 2 = GPS auto time, 1 = manual/system time */
    uint8_t fmt = prop_is_enabled("persist.vendor.tcc.clock.24h") ? 2U : 1U; /* 1=12h, 2=24h */
    uint8_t century = (year / 100 == 20) ? 1U : ((year / 100 == 21) ? 2U : 0U);
    uint8_t ampm = (fmt == 1U) ? ((loc_tm->tm_hour >= 12) ? 2U : 1U) : 0U;

    /* DATCService.sendTimer -> HU_DATC_CLOCK_C_REQ: 0xc2 -> 0x43, cmd 0x43 0x33, 11-byte local time */
    uint8_t frame[] = {
        0xff, 0xc2, 0x43, 0x00, 0x43, 0x33, 0x00, 0x0c,
        src,
        fmt,
        (uint8_t)loc_tm->tm_hour,
        (uint8_t)loc_tm->tm_min,
        (uint8_t)loc_tm->tm_sec,
        (uint8_t)(loc_tm->tm_mon + 1),
        century,
        (uint8_t)(year % 100),
        (uint8_t)loc_tm->tm_mday,
        ampm,
        src,
        0
    };
    frame[sizeof(frame) - 1] = checksum(frame, sizeof(frame) - 1);
    return write_all(fd, frame, sizeof(frame));
}

static int maybe_send_cluster_clock(int fd, int logfd, int64_t now_ms,
                                    struct clock_sync_state *cs)
{
    if (prop_is_disabled("persist.vendor.tcc.micom.clock_sync"))
        return 0;

    struct timespec rt;
    if (clock_gettime(CLOCK_REALTIME, &rt) < 0)
        return 0;
    int64_t now_sec64 = (int64_t)rt.tv_sec;
    if (now_sec64 < CLOCK_MIN_VALID_EPOCH || now_sec64 > CLOCK_MAX_VALID_EPOCH)
        return 0;

    /* Bionic tzset() dynamically reads persist.sys.timezone when TZ is unset. */
    tzset();
    time_t now_sec = rt.tv_sec;
    struct tm utc_tm, loc_tm;
    if (!gmtime_r(&now_sec, &utc_tm) || !localtime_r(&now_sec, &loc_tm))
        return 0;

    int minute_changed = (loc_tm.tm_min != cs->last_sent_min);
    if (!cs->force_send && !minute_changed && now_ms < cs->next_tx_ms)
        return 0;

    if (send_cgw_utc_time(fd, &utc_tm) < 0)
        return -1;
    if (send_can_local_clock(fd, &loc_tm, cs->gps_synced) < 0)
        return -1;

    cs->force_send = 0;
    cs->last_sent_min = loc_tm.tm_min;
    cs->next_tx_ms = now_ms + CLOCK_SYNC_INTERVAL_MS;
    if (++cs->tx_count == 1 || cs->tx_count % 60 == 0) {
        dprintf(logfd, "<6>tcc_micomd: cluster clock synced (count=%u, gps=%d, local=%04d-%02d-%02d %02d:%02d:%02d)\n",
                cs->tx_count, cs->gps_synced,
                loc_tm.tm_year + 1900, loc_tm.tm_mon + 1, loc_tm.tm_mday,
                loc_tm.tm_hour, loc_tm.tm_min, loc_tm.tm_sec);
    }
    return 0;
}

static int serve(int fd, int ufd, int tfd, int bfd, int logfd,
                 struct clock_sync_state *cs, struct backlight_state *bs)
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
    struct pollfd pfds[3];
    nfds_t nfds = 0;
    int idx_uart = (int)nfds;
    pfds[nfds].fd = fd;
    pfds[nfds++].events = POLLIN;
    int idx_time = -1;
    if (tfd >= 0) {
        idx_time = (int)nfds;
        pfds[nfds].fd = tfd;
        pfds[nfds++].events = POLLIN;
    }
    int idx_bl = -1;
    if (bfd >= 0) {
        idx_bl = (int)nfds;
        pfds[nfds].fd = bfd;
        pfds[nfds++].events = POLLIN;
    }

    uint8_t buf[FRAME_CAPACITY];
    size_t used = 0;
    unsigned int replies = 0;
    unsigned int periodic = 0;
    unsigned int rx_logged = 0;
    unsigned int raw_logged = 0;
    int64_t next_alive_ms = 0;
    int64_t partial_deadline_ms = 0;
    cs->force_send = 1;
    if (send_boot_mode_req(fd) < 0 || send_variant_code_req(fd) < 0)
        return -1;
    dprintf(logfd, "<6>tcc_micomd: sent boot_mode (0x0101) + variant_code (0x0117) req\n");
    for (;;) {
        int64_t now_ms = monotonic_ms();
        if (now_ms >= next_alive_ms) {
            if (send_periodic_alive(fd) < 0)
                return -1;
            if (++periodic == 1 || periodic % 60 == 0)
                dprintf(logfd, "<6>tcc_micomd: alive frames sent: %u\n", periodic);
            next_alive_ms = now_ms + 1000;
        }
        if (maybe_send_cluster_clock(fd, logfd, now_ms, cs) < 0)
            return -1;

        int timeout_ms = (int)(next_alive_ms - now_ms);
        if (timeout_ms < 0)
            timeout_ms = 0;
        if (used) {
            int partial_rem = (int)(partial_deadline_ms - now_ms);
            if (partial_rem < 0)
                partial_rem = 0;
            if (partial_rem < timeout_ms)
                timeout_ms = partial_rem;
        }

        for (nfds_t i = 0; i < nfds; ++i)
            pfds[i].revents = 0;
        int ready = poll(pfds, nfds, timeout_ms);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0)
            return -1;
        if (idx_time >= 0 && (pfds[idx_time].revents & POLLIN)) {
            handle_gps_time_dgram(tfd, logfd, cs);
            if (maybe_send_cluster_clock(fd, logfd, monotonic_ms(), cs) < 0)
                return -1;
        }
        if (idx_bl >= 0 && (pfds[idx_bl].revents & POLLIN)) {
            if (handle_backlight_dgram(fd, bfd, logfd, bs) < 0)
                return -1;
        }
        if (pfds[idx_uart].revents && !(pfds[idx_uart].revents & POLLIN)) {
            errno = EIO;
            return -1;
        }
        int uart_ready = (pfds[idx_uart].revents & POLLIN) != 0;
        if (uart_ready) {
            ssize_t n = read(fd, buf + used, sizeof(buf) - used);
            if (n < 0 && errno == EINTR)
                continue;
            if (n == 0)
                errno = EIO;
            if (n <= 0)
                return -1;
            if (raw_logged < 10) {
                ++raw_logged;
                char hex[96];
                size_t show = (size_t)n > 24 ? 24 : (size_t)n;
                size_t off = 0;
                for (size_t i = 0; i < show && off + 4 < sizeof(hex); ++i)
                    off += (size_t)snprintf(hex + off, sizeof(hex) - off, "%02x ", buf[used + i]);
                hex[off] = '\0';
                dprintf(logfd, "<6>tcc_micomd: raw rx (%zd): %s\n", n, hex);
            }
            used += (size_t)n;
            partial_deadline_ms = monotonic_ms() + 500;
        }

        int partial_expired = used && !uart_ready && monotonic_ms() >= partial_deadline_ms;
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
                if (!partial_expired)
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
                next_alive_ms = monotonic_ms() + 1000;
                if (++replies == 1 || replies % 100 == 0)
                    dprintf(logfd, "<6>tcc_micomd: CPU alive replies: %u\n", replies);
            } else if (frame[1] == 0x07 && frame[2] == 0x84) {
                handle_key_frame(ufd, logfd, frame, len);
            } else if (frame[1] == 0x08 && frame[2] == 0x8c) {
                dprintf(logfd, "<6>tcc_micomd: video rx %02x%02x len=%zu d0=%02x d1=%02x\n",
                        frame[4], frame[5], len,
                        (len > 1) ? frame[HEADER] : 0,
                        (len > 2) ? frame[HEADER + 1] : 0);
            } else if (rx_logged < 10) {
                ++rx_logged;
                dprintf(logfd, "<6>tcc_micomd: rx frame %02x %02x %02x %02x %02x %02x len=%zu\n",
                        frame[0], frame[1], frame[2], frame[3], frame[4], frame[5], len);
            }
            pos += HEADER + len;
        }
        used = partial_expired ? 0 : used - pos;
        if (used && pos)
            memmove(buf, buf + pos, used);
    }
}

int main(void)
{
    int logfd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    int ufd = uinput_open_device(logfd);
    int tfd = open_abstract_dgram_socket(TCC_MICOM_TIME_SOCK_NAME, logfd);
    int bfd = open_abstract_dgram_socket(TCC_MICOM_BL_SOCK_NAME, logfd);
    struct clock_sync_state cs;
    memset(&cs, 0, sizeof(cs));
    cs.last_sent_min = -1;
    struct backlight_state bs;
    memset(&bs, 0, sizeof(bs));
    bs.last_on = -1;
    bs.last_brightness = -1;
    for (;;) {
        if (ufd < 0)
            ufd = uinput_open_device(logfd);
        if (tfd < 0)
            tfd = open_abstract_dgram_socket(TCC_MICOM_TIME_SOCK_NAME, logfd);
        if (bfd < 0)
            bfd = open_abstract_dgram_socket(TCC_MICOM_BL_SOCK_NAME, logfd);
        int fd = open(MICOM_UART, O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (fd >= 0)
            serve(fd, ufd, tfd, bfd, logfd, &cs, &bs);
        int error = errno;
        if (fd >= 0)
            close(fd);
        dprintf(logfd, "<3>tcc_micomd: UART2: %s, retrying\n", strerror(error));
        sleep(1);
    }
}
