/**
 * Host sockets for the XNet shim (src/xnet_shim.c).
 *
 * The shim forwards PSO's Winsock-style XNet calls here. Each platform
 * supplies its own implementation: host_net_win32.c (Winsock) today, a
 * POSIX one for Linux/Android later. The shim itself never includes a
 * socket header.
 *
 * Conventions, so the shim can pass guest values straight through:
 *   - Constants (address families, socket types, protocols, SOL_SOCKET and
 *     SO_* option numbers, shutdown "how") use the Winsock/Xbox numbering.
 *   - Error codes are Winsock numbers (WSAEWOULDBLOCK = 10035, ...).
 *   - Addresses are 16-byte sockaddr_in in Winsock layout: u16 family,
 *     u16 port (network order), u32 address (network order), 8 zero bytes.
 *   - Calls return what Winsock returns (-1 on failure); the error for the
 *     calling thread is then host_net_last_error().
 * A POSIX implementation translates all of these.
 */
#ifndef HOST_NET_H
#define HOST_NET_H

#include <stdint.h>

typedef intptr_t host_socket;
#define HOST_NET_INVALID ((host_socket)-1)

/* host_net_select() interest/readiness bits */
#define HOST_NET_READ   1u
#define HOST_NET_WRITE  2u
#define HOST_NET_EXCEPT 4u

int  host_net_startup(void);            /* 0, or an error code */
void host_net_cleanup(void);
int  host_net_last_error(void);

host_socket host_net_socket(int af, int type, int protocol);
int host_net_close(host_socket s);
int host_net_shutdown(host_socket s, int how);
int host_net_setsockopt(host_socket s, int level, int name, const void *val, int len);
int host_net_getsockopt(host_socket s, int level, int name, void *val, int *len);
int host_net_bind(host_socket s, const void *addr, int len);
int host_net_connect(host_socket s, const void *addr, int len);
int host_net_send(host_socket s, const void *buf, int len, int flags);
int host_net_recv(host_socket s, void *buf, int len, int flags);
int host_net_sendto(host_socket s, const void *buf, int len, int flags,
                    const void *to, int tolen);
int host_net_recvfrom(host_socket s, void *buf, int len, int flags,
                      void *from, int *fromlen);

/* Waits until one of the n sockets is ready. flags[i] holds the
 * HOST_NET_* bits wanted for socks[i] and comes back holding the bits that
 * are ready. timeout_us < 0 waits forever. Returns the number of
 * (socket, bit) pairs ready, 0 on timeout, -1 on failure. */
int host_net_select(const host_socket *socks, uint8_t *flags, int n, int64_t timeout_us);

/* Resolves a host name or dotted IPv4 address. 0 on success, with the
 * address in network byte order. */
int host_net_resolve_ipv4(const char *host, uint32_t *addr_be);

#endif /* HOST_NET_H */
