// Network of the simulated console: plain sockets of this PC. Built without the libnx headers, which bring their own.
#include "yt_net.h"
#include <arpa/inet.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int fd = -1;
static bool io_all(bool out, void *p, size_t n) {
    uint8_t *b = p;
    while (n && !yt_cancelled()) {
        ssize_t k = out ? send(fd, b, n, MSG_NOSIGNAL) : recv(fd, b, n, 0);
        if (k <= 0) return false;
        b += k; n -= (size_t)k;
    }
    return n == 0;
}
static bool rd_(void *p, size_t n) { return io_all(false, p, n); }
static bool wr_(const void *p, size_t n) { return io_all(true, (void *)p, n); }
static int pend(void) { struct pollfd p = { .fd = fd, .events = POLLIN }; return poll(&p, 1, 0); }
uint64_t sim_tick(void); // 19.2 MHz, simulated
static uint64_t clk(void) { return sim_tick() / 19200; }
static void rnd(void *p, size_t n) { memset(p, 0x5a, n); }
const RtmpIo yt_io = { rd_, wr_, pend, clk, rnd };
uint32_t yt_result(void) { return 0; }
void yt_disconnect(void) { if (fd >= 0) close(fd); fd = -1; }
int yt_connect(const char *host, uint16_t port_, bool tls) {
    (void)host; (void)tls;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port_), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    fd = socket(AF_INET, SOCK_STREAM, 0);
    int snd = 0x20000; // same send buffer as on the console
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &snd, sizeof snd);
    return connect(fd, (void *)&a, sizeof a) ? 12 : 0;
}
