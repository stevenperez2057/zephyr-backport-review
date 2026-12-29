/* Compile the actual send path between our adapter and behavioral checks. */
#define _POSIX_C_SOURCE 200809L
#include "host.h"
#include "send_path.inc"

#define CHECK(expr) do {                                                    \
    if (!(expr)) {                                                          \
        fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #expr);           \
        return false;                                                       \
    }                                                                       \
} while (0)

/* A script entry is a byte count or a negative errno. A poll without a
 * scripted wakeup consumes the remaining timeout. No sleeps in unit tests. */
static struct {
    int writes[8], wakes[8], waits[8];
    unsigned sends, polls, blocking;
    uint8_t wire[128];
    size_t used;
} io;

static int zsock_sendmsg(int sock, const struct msghdr *msg, int flags)
{
    require(io.sends < ARRAY_SIZE(io.writes), "unexpected send loop");
    int step = io.writes[io.sends++];
    if (!(flags & MSG_DONTWAIT))
        io.blocking++;
    if (real_io)
        return (int)sendmsg(sock, msg, flags | MSG_NOSIGNAL);
    if (step < 0) {
        errno = -step;
        return -1;
    }

    size_t left = (size_t)step;
    for (size_t i = 0; i < msg->msg_iovlen && left; ++i) {
        const struct iovec *v = &msg->msg_iov[i];
        size_t n = left < v->iov_len ? left : v->iov_len;
        require(io.used + n <= sizeof(io.wire), "scripted frame is too long");
        if (n)
            memcpy(io.wire + io.used, v->iov_base, n);
        io.used += n;
        left -= n;
    }
    require(!left, "script accepted more bytes than offered");
    return step;
}

static int zsock_poll(struct pollfd *fds, int count, int timeout)
{
    require(count == 1 && fds->events == POLLOUT, "poll arguments");
    require(io.polls < ARRAY_SIZE(io.waits), "unexpected poll loop");
    unsigned index = io.polls++;
    io.waits[index] = timeout;
    if (real_io)
        return poll(fds, (nfds_t)count, timeout);
    int wake = io.wakes[index];
    if (wake > 0 && (timeout < 0 || wake <= timeout)) {
        virtual_ms += wake;
        fds->revents = POLLOUT;
        return 1;
    }
    require(timeout >= 0, "infinite mock wait without a wakeup");
    virtual_ms += timeout;
    return 0;
}

static int send_frame(int timeout_ms)
{
    static const uint8_t payload[] = {'a', 'b', 'c'};
    return websocket_send_msg(WS_FD, payload, sizeof(payload),
                              WEBSOCKET_OPCODE_DATA_BINARY, false, true, timeout_ms);
}

static bool short_writes(void)
{
    /* Split the two-byte header and cross from header into payload. */
    io.writes[0] = 1;
    io.writes[1] = 2;
    io.writes[2] = 2;
    const uint8_t expected[] = {0x82, 3, 'a', 'b', 'c'};
    CHECK(send_frame(40) == 3);
    CHECK(io.sends == 3 && io.used == sizeof(expected));
    CHECK(memcmp(io.wire, expected, sizeof(expected)) == 0);
    return true;
}

static bool remaining_budget(void)
{
    io.writes[0] = io.writes[1] = -EAGAIN;
    io.wakes[0] = 15;
    CHECK(send_frame(40) == -ETIMEDOUT);
    CHECK(io.polls == 2 && io.waits[0] == 40 && io.waits[1] == 25);
    CHECK(virtual_ms == 40);
    return true;
}

static bool zero_wait_retry(void)
{
    io.writes[0] = -EAGAIN;
    io.writes[1] = 5;
    CHECK(send_frame(0) == -ETIMEDOUT);
    CHECK(io.blocking == 0 && io.used == 0 && virtual_ms == 0);
    CHECK(send_frame(40) == 3 && io.used == 5);
    return true;
}

static bool partial_frame(void)
{
    io.writes[0] = 1;
    io.writes[1] = -EAGAIN;
    io.writes[2] = 5;
    CHECK(send_frame(0) == -ETIMEDOUT && io.used == 1);
    CHECK(send_frame(40) == -EPIPE);
    CHECK(io.sends == 2 && io.used == 1);
    return true;
}

static bool temporary_buffer_shortage(void)
{
    io.writes[0] = -ENOBUFS;
    io.writes[1] = 5;
    CHECK(send_frame(40) == 3);
    CHECK(io.sends == 2 && io.polls == 0 && virtual_ms == 10);
    return true;
}

static bool timed_out_frame(void)
{
    io.writes[0] = -EAGAIN;
    io.writes[1] = 5;
    CHECK(send_frame(40) == -ETIMEDOUT && virtual_ms == 40);
    CHECK(send_frame(40) == -EPIPE);
    CHECK(io.sends == 1);
    return true;
}

static bool full_local_socket(void)
{
    /* No IP or external peer. The kernel enforces a longer socket timeout.
     * Fill the queue without changing the socket's blocking mode. */
    int fd[2];
    require(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0, "socketpair");
    int limit = 8192;
    require(setsockopt(fd[0], SOL_SOCKET, SO_SNDBUF, &limit, sizeof(limit)) == 0,
            "SO_SNDBUF");
    struct timeval tv = {.tv_usec = 350000};
    require(setsockopt(fd[0], SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) == 0,
            "SO_SNDTIMEO");
    char buf[1024] = {0};
    size_t filled = 0;
    ssize_t n;
    while ((n = send(fd[0], buf, sizeof(buf), MSG_DONTWAIT | MSG_NOSIGNAL)) > 0) {
        filled += (size_t)n;
        require(filled < 1024 * 1024, "socket did not fill");
    }
    require(filled && n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK),
            "socket should be full");
    contexts[0].real_sock = fd[0];
    real_io = true;
    int64_t start = now_ms();
    int rc = send_frame(40);
    int64_t elapsed = now_ms() - start;
    close(fd[0]);
    close(fd[1]);
    printf("SOCKET %lld %u %d %d\n", (long long)elapsed, io.blocking, io.waits[0], rc);
    /* Timing is diagnostic. Check how the deadline was enforced without
     * making a slow CI machine fail on a wall-clock threshold. */
    CHECK(rc == -ETIMEDOUT && io.sends == 1 && io.polls == 1);
    CHECK(io.waits[0] >= 0 && io.waits[0] <= 40);
    CHECK(io.blocking == 0);
    return true;
}

int main(void)
{
    const struct { const char *name; bool (*run)(void); } cases[] = {
        {"short_writes", short_writes},
        {"remaining_budget", remaining_budget},
        {"zero_wait_retry", zero_wait_retry},
        {"partial_frame", partial_frame},
        {"temporary_buffer_shortage", temporary_buffer_shortage},
        {"timed_out_frame", timed_out_frame},
        {"full_local_socket", full_local_socket},
    };
    bool ok = true;
    for (size_t i = 0; i < ARRAY_SIZE(cases); ++i) {
        memset(&io, 0, sizeof(io));
        memset(contexts, 0, sizeof(contexts));
        virtual_ms = 0;
        real_io = false;
        bool passed = cases[i].run();
        printf("CASE %s %s\n", cases[i].name, passed ? "PASS" : "FAIL");
        ok = ok && passed;
    }
    return ok ? 0 : 1;
}
