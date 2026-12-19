#include <switch.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include "yt_net.h"

static SslContext    ctx;
static SslConnection conn;
static int           fd = -1;
static bool          bsd_ok, ssl_ok, ctx_ok, conn_ok, tls_active;
static atomic_uint   last_rc;

uint32_t yt_result(void) { return last_rc; }
static uint64_t clock_ms(void) { return armTicksToNs(armGetSystemTick()) / 1000000ULL; }

static bool transfer(bool sending, void *data, size_t n) {
    uint8_t *p = (uint8_t *)data;
    uint64_t start = clock_ms();
    while (n && !yt_cancelled()) {
        if (tls_active) {
            u32 got = 0;
            Result rc = sending ? sslConnectionWrite(&conn, p, n, &got)
                                : sslConnectionRead(&conn, p, n, &got);
            if (R_FAILED(rc) || got == 0 || got > n || clock_ms() - start > 8000) {
                last_rc = rc;
                return false;
            }
            p += got;
            n -= got;
        } else {
            ssize_t got = sending ? send(fd, p, n, 0) : recv(fd, p, n, 0);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0 || (size_t)got > n || clock_ms() - start > 8000) {
                last_rc = (uint32_t)(got < 0 ? errno : 0);
                return false;
            }
            p += (size_t)got;
            n -= (size_t)got;
        }
    }
    return n == 0;
}

static bool receive(void *dst, size_t n)        { return transfer(false, dst, n); }
static bool transmit(const void *src, size_t n) { return transfer(true, (void *)src, n); }

static int pending(void) {
    if (tls_active) {
        s32 avail = 0;
        Result rc = sslConnectionPending(&conn, &avail);
        if (R_FAILED(rc)) { last_rc = rc; return -1; }
        if (avail > 0) return 1;
        u32 events = 0;
        rc = sslConnectionPoll(&conn, SslPollEvent_Read | SslPollEvent_Except, &events, 0);
        // Horizon OS nn::ssl returns ResultIoTimeout (0x19A7B) or WouldBlock (0x1987B) on idle timeout=0!
        if (rc == MAKERESULT(123, 204) || rc == MAKERESULT(123, 205)) return 0;
        if (R_FAILED(rc) || (events & SslPollEvent_Except)) { last_rc = rc; return -1; }
        return (events & SslPollEvent_Read) ? 1 : 0;
    } else {
        struct pollfd p = { .fd = fd, .events = POLLIN };
        int pr = poll(&p, 1, 0);
        if (pr < 0) {
            if (errno == EINTR) return 0;
            last_rc = (uint32_t)errno;
            return -1;
        }
        if (pr == 0) return 0;
        if (p.revents & (POLLERR | POLLNVAL)) { last_rc = EIO; return -1; }
        return (p.revents & (POLLIN | POLLHUP)) ? 1 : 0;
    }
}

const RtmpIo yt_io = { receive, transmit, pending, clock_ms, randomGet };

static bool dial(const struct addrinfo *addr) {
    fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) return false;
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return false;
    if (connect(fd, addr->ai_addr, addr->ai_addrlen) < 0) {
        if (errno != EINPROGRESS && errno != EWOULDBLOCK) return false;
        struct pollfd p = { .fd = fd, .events = POLLOUT };
        int err = 0;
        socklen_t len = sizeof err;
        if (poll(&p, 1, 6000) <= 0 || !(p.revents & POLLOUT) ||
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0 || err) {
            return false;
        }
    }
    if (fcntl(fd, F_SETFL, flags) != 0) return false;

    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    int sndbuf = 0x20000;
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);
    struct timeval tv = { .tv_sec = 6, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    return true;
}

int yt_connect(const char *host, uint16_t port, bool use_tls) {
    last_rc = 0;
    tls_active = false;
    if (!host || !host[0] || port == 0) return 11;

    SocketInitConfig cfg = *socketGetDefaultInitConfig();
    cfg.tcp_tx_buf_size     = 0x20000;
    cfg.tcp_rx_buf_size     = 0x4000;
    cfg.tcp_tx_buf_max_size = 0;
    cfg.tcp_rx_buf_max_size = 0;
    cfg.udp_tx_buf_size     = 0x2400;
    cfg.udp_rx_buf_size     = 0x4000;
    cfg.sb_efficiency       = 2;
    cfg.num_bsd_sessions    = 1;

#define NET(step, op) do { Result rc_ = (op); if (R_FAILED(rc_)) { last_rc = rc_; return step; } } while (0)
    NET(10, socketInitialize(&cfg));
    bsd_ok = true;

    char port_str[12];
    snprintf(port_str, sizeof port_str, "%u", (unsigned)port);
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *list = NULL;
    int dns = getaddrinfo(host, port_str, &hints, &list);
    if (dns || !list) { last_rc = (uint32_t)dns; return 11; }

    bool ready = dial(list);
    int e = errno;
    freeaddrinfo(list);
    if (!ready || yt_cancelled()) { last_rc = (uint32_t)e; return 12; }

    if (!use_tls) {
        return 0; // Plain RTMP over TCP ready!
    }

    NET(13, sslInitialize(1)); ssl_ok = true;
    NET(14, sslCreateContext(&ctx, SslVersion_TlsV12)); ctx_ok = true;
    NET(15, sslContextCreateConnection(&ctx, &conn)); conn_ok = true;
    NET(16, sslConnectionSetOption(&conn, SslOptionType_DoNotCloseSocket, true));
    int duplicate = socketSslConnectionSetSocketDescriptor(&conn, fd);
    if (duplicate >= 0) close(duplicate);
    else if (errno != ENOENT) { last_rc = socketGetLastResult(); return 16; }

    u32 hlen = (u32)(strlen(host) + 1);
    if (hlen > 0xFF) hlen = 0xFF;
    NET(17, sslConnectionSetHostName(&conn, host, hlen));
    NET(17, sslConnectionSetVerifyOption(&conn,
           SslVerifyOption_PeerCa | SslVerifyOption_HostName | SslVerifyOption_DateCheck));
    NET(18, sslConnectionSetIoTimeout(&conn, 6000));
    u32 size = 0, certs = 0;
    NET(19, sslConnectionDoHandshake(&conn, &size, &certs, NULL, 0));
    tls_active = true;
    return 0;
#undef NET
}

void yt_disconnect(void) {
    tls_active = false;
    if (conn_ok) sslConnectionClose(&conn);
    if (ctx_ok)  sslContextClose(&ctx);
    if (ssl_ok)  sslExit();
    if (fd >= 0) close(fd);
    if (bsd_ok)  socketExit();
    fd = -1;
    bsd_ok = ssl_ok = ctx_ok = conn_ok = false;
}
