/* Linux adapter for three WebSocket send functions. No Zephyr headers needed. */
#pragma once

#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BIT(n) (1u << (n))
#define HEXDUMP_SENT_PACKETS 0
#define LOG_HEXDUMP_DBG(...) ((void)0)
#define LOG_DBG(...) ((void)0)
#define NET_DBG(...) ((void)0)

#define net_msghdr msghdr
#define net_iovec iovec
#define zsock_pollfd pollfd
#define ZSOCK_MSG_DONTWAIT MSG_DONTWAIT
#define ZSOCK_POLLOUT POLLOUT
#define CONFIG_NET_SOCKET_MAX_SEND_WAIT 100
#define MAX_HEADER_LEN 14
#define k_malloc malloc
#define k_free free

/* Only unmasked server frames are exercised. Fail on unexpected use. */
static inline uint32_t sys_rand32_get(void)
{
    fputs("Masked frames are outside the scope of this adapter.\n", stderr);
    exit(2);
}

enum websocket_opcode {
    WEBSOCKET_OPCODE_CONTINUE = 0,
    WEBSOCKET_OPCODE_DATA_TEXT = 1,
    WEBSOCKET_OPCODE_DATA_BINARY = 2,
    WEBSOCKET_OPCODE_CLOSE = 8,
    WEBSOCKET_OPCODE_PING = 9,
    WEBSOCKET_OPCODE_PONG = 10
};

struct websocket_context {
    int real_sock;
    uint32_t masking_value;
    bool tx_broken;
    bool close_sent;
};

static struct websocket_context contexts[1];
enum { WS_FD = 42 };
#define PART_OF_ARRAY(a, p) ((p) == &(a)[0])
#define zvfs_get_fd_obj(fd, type, err) ((fd) == WS_FD ? &contexts[0] : NULL)

/* One simulated tick is a millisecond. Use a monotonic clock for socketpair. */
typedef int64_t k_ticks_t;
typedef struct { k_ticks_t ticks; } k_timeout_t;
typedef struct { k_ticks_t end; } k_timepoint_t;
#define SYS_FOREVER_MS (-1)
#define K_MSEC(ms) ((k_timeout_t){ .ticks = (ms) })
#define K_FOREVER K_MSEC(SYS_FOREVER_MS)
#define K_NO_WAIT K_MSEC(0)
#define K_TIMEOUT_EQ(a, b) ((a).ticks == (b).ticks)
#define k_ticks_to_ms_floor32(x) ((int32_t)(x))

static bool real_io;
static int64_t virtual_ms;

static void require(bool ok, const char *operation)
{
    if (!ok) {
        fprintf(stderr, "Adapter failure: %s (errno %d)\n", operation, errno);
        exit(2);
    }
}

static int64_t now_ms(void)
{
    if (!real_io)
        return virtual_ms;
    struct timespec ts;
    require(clock_gettime(CLOCK_MONOTONIC, &ts) == 0, "clock_gettime");
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

static inline k_timepoint_t sys_timepoint_calc(k_timeout_t timeout)
{
    return (k_timepoint_t){timeout.ticks < 0 ? -1 : now_ms() + timeout.ticks};
}

static inline k_timeout_t sys_timepoint_timeout(k_timepoint_t deadline)
{
    if (deadline.end < 0)
        return K_FOREVER;
    int64_t left = deadline.end - now_ms();
    return K_MSEC(left > 0 ? left : 0);
}

static inline bool sys_timepoint_expired(k_timepoint_t d)
{
    return K_TIMEOUT_EQ(sys_timepoint_timeout(d), K_NO_WAIT);
}

static inline void k_sleep(k_timeout_t delay)
{
    require(delay.ticks > 0, "positive sleep interval");
    if (real_io) {
        struct timespec ts = {delay.ticks / 1000, delay.ticks % 1000 * 1000000};
        require(nanosleep(&ts, NULL) == 0, "nanosleep");
    } else {
        virtual_ms += delay.ticks;
    }
}

static int zsock_sendmsg(int sock, const struct msghdr *msg, int flags);
static int zsock_poll(struct pollfd *fds, int count, int timeout);
