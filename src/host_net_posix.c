/**
 * host_net.h on POSIX: not yet. Offline play needs no sockets, so startup
 * succeeds and every socket call fails with WSAENETDOWN. The real version
 * translates host_net.h's Winsock numbering (options, errors) to BSD sockets.
 */
#include "host_net.h"

#define WSAENETDOWN 10050

int  host_net_startup(void) { return 0; }
void host_net_cleanup(void) {}
int  host_net_last_error(void) { return WSAENETDOWN; }

host_socket host_net_socket(int af, int type, int protocol)
{
    (void)af; (void)type; (void)protocol;
    return HOST_NET_INVALID;
}

int host_net_close(host_socket s) { (void)s; return -1; }
int host_net_shutdown(host_socket s, int how) { (void)s; (void)how; return -1; }

int host_net_setsockopt(host_socket s, int level, int name, const void *val, int len)
{
    (void)s; (void)level; (void)name; (void)val; (void)len;
    return -1;
}

int host_net_getsockopt(host_socket s, int level, int name, void *val, int *len)
{
    (void)s; (void)level; (void)name; (void)val; (void)len;
    return -1;
}

int host_net_bind(host_socket s, const void *addr, int len) { (void)s; (void)addr; (void)len; return -1; }
int host_net_connect(host_socket s, const void *addr, int len) { (void)s; (void)addr; (void)len; return -1; }
int host_net_send(host_socket s, const void *buf, int len, int flags)
{
    (void)s; (void)buf; (void)len; (void)flags;
    return -1;
}

int host_net_recv(host_socket s, void *buf, int len, int flags)
{
    (void)s; (void)buf; (void)len; (void)flags;
    return -1;
}

int host_net_sendto(host_socket s, const void *buf, int len, int flags, const void *to, int tolen)
{
    (void)s; (void)buf; (void)len; (void)flags; (void)to; (void)tolen;
    return -1;
}

int host_net_recvfrom(host_socket s, void *buf, int len, int flags, void *from, int *fromlen)
{
    (void)s; (void)buf; (void)len; (void)flags; (void)from; (void)fromlen;
    return -1;
}

int host_net_select(const host_socket *socks, uint8_t *flags, int n, int64_t timeout_us)
{
    (void)socks; (void)flags; (void)n; (void)timeout_us;
    return -1;
}

int host_net_resolve_ipv4(const char *host, uint32_t *addr_be)
{
    (void)host; (void)addr_be;
    return -1;
}
