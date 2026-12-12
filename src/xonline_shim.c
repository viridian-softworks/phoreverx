/**
 * XOnline shim: hand-written replacements for PSO's Xbox Live library code.
 *
 * Each function here is a replacement: its address is listed in
 * config/manual_functions.json, so the recompiler skips generating it and
 * every caller (direct calls and the dispatch table) reaches this version
 * instead. Adding or removing a function here means updating that list and
 * running a recompile pass, not just a build.
 */

#include <stdio.h>
#include <string.h>
#include "gen/recomp_types.h"

/* Size of one XONLINE_USER as XOnlineGetUsers hands it out, and the most it
 * returns (it clears 0x700 bytes of the caller's array before filling it). */
#define XO_USER_SIZE   0x70u
#define XO_MAX_USERS   16u

/*
 * XOnlineGetUsers -- CXo method behind the exported thunk at 0x003CBD96.
 * HRESULT __stdcall (this in ecx)(XONLINE_USER *pUsers, DWORD *pcUsers)
 *
 * The real one reads account records from the raw disk (Partition0 sectors,
 * index then one per account), checks each with an HMAC keyed by
 * XboxHDKey, decrypts it and copies it out; then the same for memory units.
 * Our partition image has no accounts, so it returned none, and PSO's
 * account poller (0x0029E2E0) left the count at zero. Past the title screen
 * PSO then called XLaunchNewImage(NULL, reason 7) and left for the online
 * dashboard's account signup.
 *
 * This reports one account instead. Layout of the 0x70-byte record, from
 * what the original writes (0x003CCDF5 copies the 0x6C-byte disk record and
 * clears +0x08 and +0x6C):
 *   +0x00  QWORD  XUID
 *   +0x08  DWORD  XUID flags          (cleared)
 *   +0x0C  CHAR   gamertag[16]
 *   +0x1C  DWORD  user options
 *   +0x20  BYTE   passcode[4]
 *   +0x24  CHAR   domain[20]
 *   +0x38  CHAR   Kerberos realm[24]
 *   +0x50  BYTE   key[16]             (decrypted)
 *   +0x60  ...    rest of the disk record
 *   +0x6C  DWORD                      (cleared)
 */
void sub_003CD1C1(void)
{
    uint32_t users  = MEM32(g_esp + 4);
    uint32_t pcount = MEM32(g_esp + 8);
    uint8_t *u = (uint8_t *)XBOX_PTR(users);

    memset(u, 0, XO_USER_SIZE * XO_MAX_USERS);
    MEM32(users + 0x00) = 0x00000001u;          /* XUID low  */
    MEM32(users + 0x04) = 0x00090000u;          /* XUID high */
    memcpy(u + 0x0C, "Hunter", 7);
    memcpy(u + 0x24, "xbox.com", 9);
    memcpy(u + 0x38, "PASSPORT.NET", 13);
    MEM32(pcount) = 1;

    fprintf(stderr, "[XO] XOnlineGetUsers -> 1 fake account (\"Hunter\")\n");
    fflush(stderr);

    g_eax = 0;                                  /* S_OK */
    g_esp += 12;                                /* ret 8 */
}
