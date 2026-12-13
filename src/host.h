/* What a host's entry point (host_win32.c) calls, in this order. */
#ifndef PSO_HOST_H
#define PSO_HOST_H

/* Put the player's settings (pso.ini) in the environment, where it has not set
 * them already. In settings.c; the rest is in main.c. */
void pso_load_settings(void);

/* Set the runtime switches PSO needs, where the environment has not. Separate
 * from pso_boot because the SDK's SDL window reads them before it starts the
 * game on a thread of its own (xbox_HostWindowMain). */
void pso_set_defaults(void);

/* Load the XBE, bring up the runtime and run the game until it returns.
 * Takes nothing and returns the exit code, as xbox_HostWindowMain wants. */
int pso_boot(void);

#endif
