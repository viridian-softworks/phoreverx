/**
 * XNet shim: hand-written replacements for the XNet calls PSO makes.
 *
 * PSO's own code reaches XNet only through the exported thunks at the start
 * of the XNET section (each loads the XNet object from 0x599FEC and jumps to
 * its method). Every thunk PSO calls is replaced here, so XNet itself --
 * which needs a network card and Xbox Live's secure gateways -- never runs:
 *   - startup, cleanup and key registration just succeed;
 *   - XNetGetTitleXnAddr reports a made-up address that newserv accepts;
 *   - the Winsock-style socket calls go to the host's sockets (host_net.h).
 * The addresses are listed in config/manual_functions.json, so the
 * recompiler doesn't generate the originals. Notes: notes/plan.md, "Notes:
 * online via newserv".
 *
 * Guest sockets are small numbers (index + 1 into s_sock); Xbox SOCKETs and
 * fd_set entries are 32-bit, where a Win64 SOCKET is not.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "platform/xbox_winnt.h"     /* SRWLOCK: windows.h, or the SDK's */
#include "platform/win32_compat.h"  /* POSIX version of it */
#include "online_shim.h"
#include "host.h"
#include "host_net.h"
#include "rooms.h"

#define XS_INVALID      0xFFFFFFFFu /* INVALID_SOCKET */
#define XS_ERROR        0xFFFFFFFFu /* SOCKET_ERROR */
#define XS_MAX          64u         /* also FD_SETSIZE on the Xbox */
#define IPPROTO_VDP     0xFE        /* Xbox voice/data protocol over UDP */

/* Winsock error codes */
#define XS_EINVAL       10022
#define XS_EMFILE       10024
#define XS_ENOTSOCK     10038
#define XS_EOPNOTSUPP   10045

static host_socket s_sock[XS_MAX];      /* 0 = free slot */
static SRWLOCK s_lock = SRWLOCK_INIT;
static RECOMP_TLS int t_error;          /* what WSAGetLastError returns */

static void fail(int err) { t_error = err; }

static host_socket host_of(uint32_t gs)
{
    host_socket h = 0;

    if (gs - 1u < XS_MAX) {
        AcquireSRWLockShared(&s_lock);
        h = s_sock[gs - 1u];
        ReleaseSRWLockShared(&s_lock);
    }
    if (!h)
        fail(XS_ENOTSOCK);
    return h;
}

int pso_online(void)
{
    uint32_t i;
    int open = 0;

    AcquireSRWLockShared(&s_lock);
    for (i = 0; i < XS_MAX; i++)
        open |= s_sock[i] != 0;
    ReleaseSRWLockShared(&s_lock);
    return open;
}

/* Result of a host call that returns -1 on failure. */
static uint32_t host_result(int r)
{
    if (r < 0) {
        fail(host_net_last_error());
        return XS_ERROR;
    }
    return (uint32_t)r;
}

static void *guest(uint32_t va) { return va ? (void *)XBOX_PTR(va) : NULL; }

void online_server_address(uint32_t *ip_be, uint16_t *port)
{
    static uint32_t ip;
    static uint16_t p;
    static int done;

    if (!done) {
        const char *env = getenv("PSO_SERVER");
        char host[256];
        const char *colon;

        snprintf(host, sizeof host, "%s", env && *env ? env : "127.0.0.1:9500");
        colon = strrchr(host, ':');
        p = 9500;
        if (colon) {
            p = (uint16_t)atoi(colon + 1);
            host[colon - host] = 0;
        }
        if (host_net_resolve_ipv4(host, &ip) != 0) {
            fprintf(stderr, "[XNET] can't resolve PSO_SERVER \"%s\"; using 127.0.0.1\n", host);
            ip = 0x0100007Fu;   /* 127.0.0.1, network order */
        }
        fprintf(stderr, "[XNET] server %u.%u.%u.%u:%u\n",
                ip & 0xFF, (ip >> 8) & 0xFF, (ip >> 16) & 0xFF, ip >> 24, p);
        fflush(stderr);
        done = 1;
    }
    *ip_be = ip;
    *port = p;
}

/* ---- XNet ------------------------------------------------------------- */

/* XNetStartup(const XNetStartupParams *) */
void sub_003E5142(void) { shim_return(0, 4); }

/* XNetCleanup() */
void sub_003E5247(void) { shim_return(0, 0); }

/* WSAStartup(WORD version, WSADATA *) -- PSO only checks for 0. */
void sub_003E5159(void)
{
    int r = host_net_startup();

    if (r)
        fprintf(stderr, "[XNET] WSAStartup failed: %d\n", r);
    shim_return((uint32_t)r, 8);
}

/* WSACleanup() */
void sub_003E5254(void)
{
    host_net_cleanup();
    shim_return(0, 0);
}

/*
 * XNetGetTitleXnAddr(XNADDR *) -> DWORD flags. PSO spins until the result is
 * non-zero (not PENDING), then sends the 0x24-byte XNADDR in its login (9E),
 * where newserv reads it as XBNetworkLocation:
 *   +0x00 ina (local IP)    +0x04 inaOnline     +0x08 wPortOnline
 *   +0x0A abEnet[6] (MAC)   +0x10 abOnline[20]: SG address, SPI,
 *   +0x18 account ID (QWORD; newserv refuses 0), +0x20 reserved.
 * The account ID is the signed-in XUID, which is non-zero and fixed per
 * gamertag.
 */
void sub_003E4E11(void)
{
    uint32_t xna = SHIM_ARG(0);
    uint64_t xuid = online_logon_xuid();
    uint8_t *p = (uint8_t *)guest(xna);
    static const uint8_t mac_oui[3] = { 0x00, 0x50, 0xF2 };

    if (!xuid)
        xuid = 1;
    memset(p, 0, 0x24);
    MEM32(xna + 0x00) = 0x0100007Fu;            /* 127.0.0.1 */
    MEM32(xna + 0x04) = 0x0100007Fu;
    memcpy(p + 0x0A, mac_oui, 3);
    p[0x0D] = (uint8_t)(xuid >> 16);
    p[0x0E] = (uint8_t)(xuid >> 8);
    p[0x0F] = (uint8_t)xuid;
    MEM32(xna + 0x18) = (uint32_t)xuid;
    MEM32(xna + 0x1C) = (uint32_t)(xuid >> 32);
    /* ETHERNET | DHCP | GATEWAY | DNS | ONLINE */
    shim_return(0x02u | 0x08u | 0x20u | 0x40u | 0x80u, 4);
}

/* XNetRegisterKey(const XNKID *, const XNKEY *) */
void sub_003E4DC2(void) { shim_return(0, 8); }

/* XNetUnregisterKey(const XNKID *) */
void sub_003E4DCD(void) { shim_return(0, 4); }

/* XNetXnAddrToInAddr(const XNADDR *, const XNKID *, IN_ADDR *) -- only the
 * per-player (voice) path uses it. Not supported yet. */
void sub_003E4DD8(void)
{
    fprintf(stderr, "[XNET] XNetXnAddrToInAddr: not supported\n");
    shim_return(XS_EOPNOTSUPP, 12);
}

/* Probably XNetUnregisterInAddr(IN_ADDR) */
void sub_003E4F31(void) { shim_return(0, 4); }

/* XNetDnsLookup(const char *host, WSAEVENT, XNDNS **) -- PSO's server
 * address is a dotted IP, which never comes here. Not supported yet. */
void sub_003E4DEF(void)
{
    fprintf(stderr, "[XNET] XNetDnsLookup(\"%s\"): not supported\n",
            (const char *)guest(SHIM_ARG(0)));
    if (SHIM_ARG(2))
        MEM32(SHIM_ARG(2)) = 0;
    shim_return(XS_EOPNOTSUPP, 12);
}

/* XNetDnsRelease(XNDNS *) */
void sub_003E4E06(void) { shim_return(0, 4); }

/* XNetGetEthernetLinkStatus() (in .text, from XAPI). The real one asks the
 * kernel's PhyGetLinkState, which src/main.c's RECOMP_ETH_LINK=0 makes say
 * "no cable"; PSO's logon then stops with NO CONNECTION. */
void sub_0033BFA0(void)
{
    shim_return(0x01u | 0x02u | 0x08u, 0);      /* ACTIVE | 100MBPS | FULL_DUPLEX */
}

/* ---- Winsock ---------------------------------------------------------- */

/* socket(af, type, protocol) */
void sub_003E4E1C(void)
{
    int af = (int)SHIM_ARG(0), type = (int)SHIM_ARG(1), proto = (int)SHIM_ARG(2);
    host_socket h;
    uint32_t i, gs = XS_INVALID;

    if (proto == IPPROTO_VDP) {
        /* VDP is UDP with a voice/data split; only peer voice uses it. */
        fprintf(stderr, "[XNET] socket: VDP opened as plain UDP\n");
        proto = 17;
    }
    h = host_net_socket(af, type, proto);
    if (h == HOST_NET_INVALID) {
        fail(host_net_last_error());
    } else {
        AcquireSRWLockExclusive(&s_lock);
        for (i = 0; i < XS_MAX; i++)
            if (!s_sock[i]) {
                s_sock[i] = h;
                gs = i + 1u;
                break;
            }
        ReleaseSRWLockExclusive(&s_lock);
        if (gs == XS_INVALID) {
            host_net_close(h);
            fail(XS_EMFILE);
        }
    }
    fprintf(stderr, "[XNET] socket(%d, %d, %d) = %d\n", af, type, proto, (int)gs);
    fflush(stderr);
    shim_return(gs, 12);
}

/* closesocket(s) */
void sub_003E4E27(void)
{
    uint32_t gs = SHIM_ARG(0), r = XS_ERROR;
    host_socket h = host_of(gs);

    if (h) {
        AcquireSRWLockExclusive(&s_lock);
        s_sock[gs - 1u] = 0;
        ReleaseSRWLockExclusive(&s_lock);
        r = host_result(host_net_close(h));
        fprintf(stderr, "[XNET] closesocket(%u)\n", gs);
        fflush(stderr);
    }
    shim_return(r, 4);
}

/* shutdown(s, how) */
void sub_003E4E32(void)
{
    host_socket h = host_of(SHIM_ARG(0));

    shim_return(h ? host_result(host_net_shutdown(h, (int)SHIM_ARG(1))) : XS_ERROR, 8);
}

/* setsockopt(s, level, name, const char *val, int len) */
void sub_003E4E48(void)
{
    host_socket h = host_of(SHIM_ARG(0));

    shim_return(h ? host_result(host_net_setsockopt(h, (int)SHIM_ARG(1), (int)SHIM_ARG(2),
                                                    guest(SHIM_ARG(3)), (int)SHIM_ARG(4)))
                  : XS_ERROR, 0x14);
}

/* getsockopt(s, level, name, char *val, int *len) */
void sub_003E4E57(void)
{
    host_socket h = host_of(SHIM_ARG(0));
    uint32_t r = XS_ERROR;

    if (h) {
        int len = (int)MEM32(SHIM_ARG(4));
        r = host_result(host_net_getsockopt(h, (int)SHIM_ARG(1), (int)SHIM_ARG(2),
                                            guest(SHIM_ARG(3)), &len));
        if (r != XS_ERROR)
            MEM32(SHIM_ARG(4)) = (uint32_t)len;
    }
    shim_return(r, 0x14);
}

/* bind(s, const sockaddr *, int len) */
void sub_003E4E66(void)
{
    host_socket h = host_of(SHIM_ARG(0));

    shim_return(h ? host_result(host_net_bind(h, guest(SHIM_ARG(1)), (int)SHIM_ARG(2)))
                  : XS_ERROR, 12);
}

/* connect(s, const sockaddr *, int len) */
void sub_003E4E71(void)
{
    uint32_t gs = SHIM_ARG(0), sa = SHIM_ARG(1), r = XS_ERROR;
    host_socket h = host_of(gs);

    if (h) {
        /* In a room the server is behind a port on this PC, wherever PSO or the
         * server itself says it is. */
        unsigned short room = rooms_port();
        uint8_t to[16];

        memset(to, 0, sizeof to);
        memcpy(to, guest(sa), SHIM_ARG(2) < sizeof to ? SHIM_ARG(2) : sizeof to);
        if (room) {
            to[2] = (uint8_t)(room >> 8);
            to[3] = (uint8_t)room;
            to[4] = 127; to[5] = 0; to[6] = 0; to[7] = 1;
        }
        r = host_result(host_net_connect(h, to, sizeof to));
        fprintf(stderr, "[XNET] connect(%u, %u.%u.%u.%u:%u%s) = %d (error %d)\n", gs,
                to[4], to[5], to[6], to[7], (to[2] << 8) | to[3], room ? ", a room" : "", (int)r, r == XS_ERROR ? t_error : 0);
        fflush(stderr);
    }
    shim_return(r, 12);
}

/* send(s, const char *buf, int len, int flags) */
void sub_003E4ECE(void)
{
    host_socket h = host_of(SHIM_ARG(0));

    shim_return(h ? host_result(host_net_send(h, guest(SHIM_ARG(1)), (int)SHIM_ARG(2),
                                              (int)SHIM_ARG(3)))
                  : XS_ERROR, 0x10);
}

/* recv(s, char *buf, int len, int flags) */
void sub_003E4EA5(void)
{
    host_socket h = host_of(SHIM_ARG(0));

    shim_return(h ? host_result(host_net_recv(h, guest(SHIM_ARG(1)), (int)SHIM_ARG(2),
                                              (int)SHIM_ARG(3)))
                  : XS_ERROR, 0x10);
}

/* sendto(s, const char *buf, int len, int flags, const sockaddr *to, int tolen) */
void sub_003E4EE8(void)
{
    host_socket h = host_of(SHIM_ARG(0));

    shim_return(h ? host_result(host_net_sendto(h, guest(SHIM_ARG(1)), (int)SHIM_ARG(2),
                                                (int)SHIM_ARG(3), guest(SHIM_ARG(4)),
                                                (int)SHIM_ARG(5)))
                  : XS_ERROR, 0x18);
}

/* recvfrom(s, char *buf, int len, int flags, sockaddr *from, int *fromlen) */
void sub_003E4EBF(void)
{
    host_socket h = host_of(SHIM_ARG(0));
    uint32_t r = XS_ERROR, from = SHIM_ARG(4), plen = SHIM_ARG(5);

    if (h) {
        int len = plen ? (int)MEM32(plen) : 0;
        r = host_result(host_net_recvfrom(h, guest(SHIM_ARG(1)), (int)SHIM_ARG(2),
                                          (int)SHIM_ARG(3), guest(from), plen ? &len : NULL));
        if (r != XS_ERROR && plen)
            MEM32(plen) = (uint32_t)len;
    }
    shim_return(r, 0x18);
}

/*
 * select(nfds, fd_set *read, fd_set *write, fd_set *except, const timeval *)
 * A guest fd_set is { u_int fd_count; SOCKET fd_array[64]; } with 32-bit
 * SOCKETs; each set is rewritten to hold only the ready sockets.
 */
void sub_003E4E7C(void)
{
    static const uint8_t bit[3] = { HOST_NET_READ, HOST_NET_WRITE, HOST_NET_EXCEPT };
    uint32_t set[3] = { SHIM_ARG(1), SHIM_ARG(2), SHIM_ARG(3) }, tv = SHIM_ARG(4);
    uint32_t gsock[3 * XS_MAX];
    host_socket hsock[3 * XS_MAX];
    uint8_t want[3 * XS_MAX];
    int n = 0, i, k, r;
    int64_t timeout = -1;

    for (k = 0; k < 3; k++) {
        uint32_t count;

        if (!set[k])
            continue;
        count = MEM32(set[k]);
        if (count > XS_MAX) {
            fail(XS_EINVAL);
            shim_return(XS_ERROR, 0x14);
            return;
        }
        for (i = 0; i < (int)count; i++) {
            uint32_t gs = MEM32(set[k] + 4u + 4u * i);
            int j;

            for (j = 0; j < n && gsock[j] != gs; j++)
                ;
            if (j == n) {
                if (!(hsock[n] = host_of(gs))) {
                    shim_return(XS_ERROR, 0x14);
                    return;
                }
                gsock[n] = gs;
                want[n++] = 0;
            }
            want[j] |= bit[k];
        }
    }
    if (tv)
        timeout = (int64_t)MEM32(tv) * 1000000 + MEM32(tv + 4);
    r = host_net_select(hsock, want, n, timeout);
    if (r < 0) {
        fail(host_net_last_error());
        shim_return(XS_ERROR, 0x14);
        return;
    }
    for (k = 0; k < 3; k++) {
        uint32_t out = 0;

        if (!set[k])
            continue;
        for (i = 0; i < n; i++)
            if (want[i] & bit[k])
                MEM32(set[k] + 4u + 4u * out++) = gsock[i];
        MEM32(set[k]) = out;
    }
    shim_return((uint32_t)r, 0x14);
}

/* __WSAFDIsSet(SOCKET, fd_set *) -- the FD_ISSET macro; guest memory only. */
void sub_003E52E9(void)
{
    uint32_t gs = SHIM_ARG(0), set = SHIM_ARG(1), i, count = MEM32(set), r = 0;

    for (i = 0; i < count && i < XS_MAX; i++)
        if (MEM32(set + 4u + 4u * i) == gs)
            r = 1;
    shim_return(r, 8);
}

/* WSAGetLastError() */
void sub_003E52E4(void) { shim_return((uint32_t)t_error, 0); }
