/**
 * host_net.h on Winsock. The constants, error codes and sockaddr layout in
 * host_net.h are already Winsock's, so this is mostly a pass-through; only
 * select() needs translating, from per-socket flags to fd_sets.
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <string.h>
#include "host_net.h"

int host_net_startup(void)
{
    WSADATA wsa;
    return WSAStartup(MAKEWORD(2, 2), &wsa);
}

void host_net_cleanup(void) { WSACleanup(); }
int  host_net_last_error(void) { return WSAGetLastError(); }

host_socket host_net_socket(int af, int type, int protocol)
{
    SOCKET s = socket(af, type, protocol);
    return s == INVALID_SOCKET ? HOST_NET_INVALID : (host_socket)s;
}

int host_net_close(host_socket s) { return closesocket((SOCKET)s); }
int host_net_shutdown(host_socket s, int how) { return shutdown((SOCKET)s, how); }

int host_net_setsockopt(host_socket s, int level, int name, const void *val, int len)
{
    return setsockopt((SOCKET)s, level, name, (const char *)val, len);
}

int host_net_getsockopt(host_socket s, int level, int name, void *val, int *len)
{
    return getsockopt((SOCKET)s, level, name, (char *)val, len);
}

int host_net_bind(host_socket s, const void *addr, int len)
{
    return bind((SOCKET)s, (const struct sockaddr *)addr, len);
}

int host_net_connect(host_socket s, const void *addr, int len)
{
    return connect((SOCKET)s, (const struct sockaddr *)addr, len);
}

int host_net_send(host_socket s, const void *buf, int len, int flags)
{
    return send((SOCKET)s, (const char *)buf, len, flags);
}

int host_net_recv(host_socket s, void *buf, int len, int flags)
{
    return recv((SOCKET)s, (char *)buf, len, flags);
}

int host_net_sendto(host_socket s, const void *buf, int len, int flags,
                    const void *to, int tolen)
{
    return sendto((SOCKET)s, (const char *)buf, len, flags, (const struct sockaddr *)to, tolen);
}

int host_net_recvfrom(host_socket s, void *buf, int len, int flags,
                      void *from, int *fromlen)
{
    return recvfrom((SOCKET)s, (char *)buf, len, flags, (struct sockaddr *)from, fromlen);
}

int host_net_select(const host_socket *socks, uint8_t *flags, int n, int64_t timeout_us)
{
    fd_set r, w, e;
    struct timeval tv, *ptv = NULL;
    int i, ready;

    if (n > FD_SETSIZE) {
        WSASetLastError(WSAEINVAL);
        return -1;
    }
    FD_ZERO(&r); FD_ZERO(&w); FD_ZERO(&e);
    for (i = 0; i < n; i++) {
        if (flags[i] & HOST_NET_READ)   FD_SET((SOCKET)socks[i], &r);
        if (flags[i] & HOST_NET_WRITE)  FD_SET((SOCKET)socks[i], &w);
        if (flags[i] & HOST_NET_EXCEPT) FD_SET((SOCKET)socks[i], &e);
    }
    if (timeout_us >= 0) {
        tv.tv_sec  = (long)(timeout_us / 1000000);
        tv.tv_usec = (long)(timeout_us % 1000000);
        ptv = &tv;
    }
    ready = select(0, &r, &w, &e, ptv);
    if (ready < 0)
        return -1;
    for (i = 0; i < n; i++) {
        uint8_t got = 0;
        if (FD_ISSET((SOCKET)socks[i], &r)) got |= HOST_NET_READ;
        if (FD_ISSET((SOCKET)socks[i], &w)) got |= HOST_NET_WRITE;
        if (FD_ISSET((SOCKET)socks[i], &e)) got |= HOST_NET_EXCEPT;
        flags[i] = got;
    }
    return ready;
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
