/* What a host's entry point (host_win32.c) calls in main.c, in this order. */
#ifndef PSO_HOST_H
#define PSO_HOST_H

/* Set the runtime switches PSO needs, where the environment has not. Separate
 * from pso_boot because the SDK's SDL window reads them before it starts the
 * game on a thread of its own (xbox_HostWindowMain). */
void pso_set_defaults(void);

/* Load the XBE, bring up the runtime and run the game until it returns.
 * Takes nothing and returns the exit code, as xbox_HostWindowMain wants. */
int pso_boot(void);

/* 1 while the game has a socket open: it is online. Offline it opens none.
 * (xnet_shim.c) */
int pso_online(void);

/* 1 while the player is in an active gameplay session (Pioneer 2, Lab, field,
 * lobby, etc.) rather than at the title screen or main menus.
 * (recomp_manual.c) */
int pso_in_session(void);

#endif
