/**
 * host_net.h on POSIX sockets (Linux, Android). Families, socket types,
 * protocols, shutdown "how", MSG_OOB/MSG_PEEK and the sockaddr_in layout
 * are the same numbers as Winsock's there; socket options and error codes
 * are not, and are translated here.
 */
#define _GNU_SOURCE                     /* MSG_NOSIGNAL */
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include "host_net.h"

/* Winsock numbering, as the guest passes it */
#define WS_SOL_SOCKET    0xFFFF
#define WS_IPPROTO_TCP   6
#define WS_SO_LINGER     0x0080
#define WS_SO_DONTLINGER 0xFF7F         /* ~SO_LINGER */
#define WS_SO_SNDTIMEO   0x1005
#define WS_SO_RCVTIMEO   0x1006

/* SOL_SOCKET options that take an int on both sides. */
static const struct { int ws, posix; } s_int_opts[] = {
    { 0x0004, SO_REUSEADDR }, { 0x0008, SO_KEEPALIVE }, { 0x0010, SO_DONTROUTE },
    { 0x0020, SO_BROADCAST }, { 0x0100, SO_OOBINLINE }, { 0x1001, SO_SNDBUF },
    { 0x1002, SO_RCVBUF },    { 0x1007, SO_ERROR },     { 0x1008, SO_TYPE },
};

/* errno to Winsock. Most WSAE* codes are 10000 + the BSD errno, but Linux's
 * errno numbers past 34 differ from BSD's, so those are listed. */
static int wsa_error(int e)
{
    switch (e) {
    case EINTR:           return 10004;
    case EBADF:           return 10038; /* WSAENOTSOCK: what Winsock says of a bad handle */
    case EACCES:          return 10013;
    case EFAULT:          return 10014;
    case EINVAL:          return 10022;
    case EMFILE:          return 10024;
    case EAGAIN:          return 10035; /* EWOULDBLOCK */
    case EINPROGRESS:     return 10036;
    case EALREADY:        return 10037;
    case ENOTSOCK:        return 10038;
    case EDESTADDRREQ:    return 10039;
    case EMSGSIZE:        return 10040;
    case EPROTOTYPE:      return 10041;
    case ENOPROTOOPT:     return 10042;
    case EPROTONOSUPPORT: return 10043;
    case EOPNOTSUPP:      return 10045;
    case EAFNOSUPPORT:    return 10047;
    case EADDRINUSE:      return 10048;
    case EADDRNOTAVAIL:   return 10049;
    case ENETDOWN:        return 10050;
    case ENETUNREACH:     return 10051;
    case ENETRESET:       return 10052;
    case ECONNABORTED:    return 10053;
    case ECONNRESET:
    case EPIPE:           return 10054;
    case ENOBUFS:         return 10055;
    case EISCONN:         return 10056;
    case ENOTCONN:        return 10057;
    case ESHUTDOWN:       return 10058;
    case ETIMEDOUT:       return 10060;
    case ECONNREFUSED:    return 10061;
    case EHOSTDOWN:       return 10064;
    case EHOSTUNREACH:    return 10065;
    default:              return 10022;
    }
}

int  host_net_startup(void) { return 0; }
void host_net_cleanup(void) {}
int  host_net_last_error(void) { return wsa_error(errno); }

host_socket host_net_socket(int af, int type, int protocol)
{
    int fd = socket(af, type, protocol);

    if (fd == 0) {                      /* the shim reads handle 0 as "no socket" */
        int d = dup(fd);
        close(fd);
        fd = d;
    }
    return fd < 0 ? HOST_NET_INVALID : (host_socket)fd;
}

int host_net_close(host_socket s) { return close((int)s); }
int host_net_shutdown(host_socket s, int how) { return shutdown((int)s, how); }

/* The POSIX level and name for a Winsock int option, or 0 (errno set). */
static int int_option(int level, int name, int *plevel, int *pname)
{
    size_t i;

    if (level == WS_IPPROTO_TCP && name == TCP_NODELAY) {
        *plevel = IPPROTO_TCP;
        *pname = TCP_NODELAY;
        return 1;
    }
    if (level == WS_SOL_SOCKET)
        for (i = 0; i < sizeof s_int_opts / sizeof s_int_opts[0]; i++)
            if (s_int_opts[i].ws == name) {
                *plevel = SOL_SOCKET;
                *pname = s_int_opts[i].posix;
                return 1;
            }
    fprintf(stderr, "[NET] socket option level 0x%X name 0x%X not translated\n", level, name);
    errno = ENOPROTOOPT;
    return 0;
}

int host_net_setsockopt(host_socket s, int level, int name, const void *val, int len)
{
    int plevel, pname, v = 0;

    if (!val || len < 1) {
        errno = EFAULT;
        return -1;
    }
    if (level == WS_SOL_SOCKET && (name == WS_SO_SNDTIMEO || name == WS_SO_RCVTIMEO)) {
        unsigned ms = len >= 4 ? *(const unsigned *)val : 0;    /* a DWORD of ms */
        struct timeval tv = { (time_t)(ms / 1000), (suseconds_t)(ms % 1000) * 1000 };
        return setsockopt((int)s, SOL_SOCKET, name == WS_SO_SNDTIMEO ? SO_SNDTIMEO : SO_RCVTIMEO,
                          &tv, sizeof tv);
    }
    if (level == WS_SOL_SOCKET && name == WS_SO_LINGER) {
        const unsigned short *l = val;  /* u_short l_onoff, l_linger */
        struct linger pl;
        if (len < 4) {
            errno = EFAULT;
            return -1;
        }
        pl.l_onoff = l[0];
        pl.l_linger = l[1];
        return setsockopt((int)s, SOL_SOCKET, SO_LINGER, &pl, sizeof pl);
    }
    memcpy(&v, val, len < 4 ? (size_t)len : 4);
    if (level == WS_SOL_SOCKET && name == WS_SO_DONTLINGER) {
        struct linger pl = { !v, 0 };
        return setsockopt((int)s, SOL_SOCKET, SO_LINGER, &pl, sizeof pl);
    }
    if (!int_option(level, name, &plevel, &pname))
        return -1;
    return setsockopt((int)s, plevel, pname, &v, sizeof v);
}

int host_net_getsockopt(host_socket s, int level, int name, void *val, int *len)
{
    int plevel, pname, v = 0;
    socklen_t n = sizeof v;

    if (!val || !len) {
        errno = EFAULT;
        return -1;
    }
    if (level == WS_SOL_SOCKET && (name == WS_SO_SNDTIMEO || name == WS_SO_RCVTIMEO)) {
        struct timeval tv;
        n = sizeof tv;
        if (*len < 4) {
            errno = EFAULT;
            return -1;
        }
        if (getsockopt((int)s, SOL_SOCKET, name == WS_SO_SNDTIMEO ? SO_SNDTIMEO : SO_RCVTIMEO, &tv, &n) < 0)
            return -1;
        *(unsigned *)val = (unsigned)(tv.tv_sec * 1000 + tv.tv_usec / 1000);
        *len = 4;
        return 0;
    }
    if (level == WS_SOL_SOCKET && (name == WS_SO_LINGER || name == WS_SO_DONTLINGER)) {
        struct linger pl;
        n = sizeof pl;
        if (getsockopt((int)s, SOL_SOCKET, SO_LINGER, &pl, &n) < 0)
            return -1;
        if (name == WS_SO_DONTLINGER) {
            v = !pl.l_onoff;
        } else {
            unsigned short *l = val;
            if (*len < 4) {
                errno = EFAULT;
                return -1;
            }
            l[0] = (unsigned short)pl.l_onoff;
            l[1] = (unsigned short)pl.l_linger;
            *len = 4;
            return 0;
        }
    } else {
        if (!int_option(level, name, &plevel, &pname))
            return -1;
        if (getsockopt((int)s, plevel, pname, &v, &n) < 0)
            return -1;
        if (pname == SO_ERROR && plevel == SOL_SOCKET && v)
            v = wsa_error(v);
    }
    if (*len < 1) {
        errno = EFAULT;
        return -1;
    }
    if (*len > 4)
        *len = 4;
    memcpy(val, &v, (size_t)*len);
    return 0;
}

int host_net_bind(host_socket s, const void *addr, int len)
{
    return bind((int)s, (const struct sockaddr *)addr, (socklen_t)len);
}

int host_net_connect(host_socket s, const void *addr, int len)
{
    return connect((int)s, (const struct sockaddr *)addr, (socklen_t)len);
}

/* MSG_NOSIGNAL: a send on a closed connection fails with EPIPE, as Winsock's
 * does, instead of killing the process with SIGPIPE. */
int host_net_send(host_socket s, const void *buf, int len, int flags)
{
    return (int)send((int)s, buf, (size_t)len, flags | MSG_NOSIGNAL);
}

int host_net_recv(host_socket s, void *buf, int len, int flags)
{
    return (int)recv((int)s, buf, (size_t)len, flags);
}

int host_net_sendto(host_socket s, const void *buf, int len, int flags,
                    const void *to, int tolen)
{
    return (int)sendto((int)s, buf, (size_t)len, flags | MSG_NOSIGNAL,
                       (const struct sockaddr *)to, (socklen_t)tolen);
}

int host_net_recvfrom(host_socket s, void *buf, int len, int flags,
                      void *from, int *fromlen)
{
    socklen_t n = fromlen ? (socklen_t)*fromlen : 0;
    int r = (int)recvfrom((int)s, buf, (size_t)len, flags, (struct sockaddr *)from, fromlen ? &n : NULL);

    if (r >= 0 && fromlen)
        *fromlen = (int)n;
    return r;
}

/* poll() in place of Winsock's select(). A closed or failed connection reads
 * as readable (and writable, if asked), as select() reports it. */
int host_net_select(const host_socket *socks, uint8_t *flags, int n, int64_t timeout_us)
{
    struct pollfd stack[64], *p = n <= 64 ? stack : malloc((size_t)n * sizeof *p);
    int i, r, ready = 0;
    int ms = timeout_us < 0 ? -1 : (int)((timeout_us + 999) / 1000);

    if (!p) {
        errno = ENOBUFS;
        return -1;
    }
    for (i = 0; i < n; i++) {
        p[i].fd = (int)socks[i];
        p[i].events = (short)(((flags[i] & HOST_NET_READ) ? POLLIN : 0) |
                              ((flags[i] & HOST_NET_WRITE) ? POLLOUT : 0) |
                              ((flags[i] & HOST_NET_EXCEPT) ? POLLPRI : 0));
        p[i].revents = 0;
    }
    do
        r = poll(p, (nfds_t)n, ms);
    while (r < 0 && errno == EINTR);
    if (r >= 0)
        for (i = 0; i < n; i++) {
            short ev = p[i].revents;
            uint8_t got = 0;
            if ((flags[i] & HOST_NET_READ) && (ev & (POLLIN | POLLHUP | POLLERR))) got |= HOST_NET_READ;
            if ((flags[i] & HOST_NET_WRITE) && (ev & (POLLOUT | POLLERR))) got |= HOST_NET_WRITE;
            if ((flags[i] & HOST_NET_EXCEPT) && (ev & POLLPRI)) got |= HOST_NET_EXCEPT;
            if (ev & POLLNVAL) {        /* not a socket: fail as select() would */
                errno = EBADF;
                r = -1;
                break;
            }
            ready += (got & 1) + ((got >> 1) & 1) + ((got >> 2) & 1);
            flags[i] = got;
        }
    if (p != stack)
        free(p);
    return r < 0 ? -1 : ready;
}

int host_net_resolve_ipv4(const char *host, uint32_t *addr_be)
{
    struct addrinfo hints, *res = NULL;

    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res)
        return -1;
    *addr_be = ((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr;
    freeaddrinfo(res);
    return 0;
}
