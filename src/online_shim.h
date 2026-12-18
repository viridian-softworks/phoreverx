/**
 * Shared by the XOnline and XNet shims (xonline_shim.c, xnet_shim.c).
 *
 * The replacements are stdcall: arguments sit above the return address at
 * g_esp, and the callee pops both, so each replacement ends with
 * shim_return(result, bytes of arguments).
 */
#ifndef ONLINE_SHIM_H
#define ONLINE_SHIM_H

#include <stdint.h>
#include "gen/recomp_types.h"

#define SHIM_ARG(n) MEM32(g_esp + 4u + 4u * (n))

static inline void shim_return(uint32_t eax, uint32_t arg_bytes)
{
    g_eax = eax;
    g_esp += 4u + arg_bytes;
}

/* The server PSO connects to, as its Xbox Live title service: PSO_SERVER
 * ("host" or "host:port"), default 127.0.0.1:9500 (newserv's Xbox port).
 * Address in network byte order, port in host order. (xnet_shim.c) */
void online_server_address(uint32_t *ip_be, uint16_t *port);

/* XUID of the first signed-in user, 0 before XOnlineLogon. (xonline_shim.c) */
uint64_t online_logon_xuid(void);

#endif /* ONLINE_SHIM_H */
