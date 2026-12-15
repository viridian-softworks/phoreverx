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
#include <stdlib.h>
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
 * This reports the player's gamertags instead, from PSO_GAMERTAGS ("XUID
 * gamertag;XUID gamertag", written by frontend/gamertags.c from gamertags.ini
 * in the save folder). With none, as in a --play or headless run before any
 * gamertag is made, it reports one test
 * account, so PSO still doesn't leave for the dashboard. Layout of the 0x70-byte record, from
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
    const char *p = getenv("PSO_GAMERTAGS");
    uint32_t n = 0;

    if (!p || !*p)
        p = "0009000000000001 Test";
    memset(u, 0, XO_USER_SIZE * XO_MAX_USERS);
    while (*p && n < XO_MAX_USERS) {
        uint32_t at = users + n * XO_USER_SIZE;
        char *end;
        const unsigned long long xuid = strtoull(p, &end, 16);
        const char *name = end + (*end == ' ');
        const size_t len = strcspn(name, ";");

        MEM32(at + 0x00) = (uint32_t)xuid;
        MEM32(at + 0x04) = (uint32_t)(xuid >> 32);
        memcpy(u + n * XO_USER_SIZE + 0x0C, name, len < 15 ? len : 15);   /* stays 0-ended */
        memcpy(u + n * XO_USER_SIZE + 0x24, "xbox.com", 9);
        memcpy(u + n * XO_USER_SIZE + 0x38, "PASSPORT.NET", 13);
        fprintf(stderr, "[XO] XOnlineGetUsers: %016llX \"%.*s\"\n", xuid, (int)len, name);
        n++;
        p = name + len;
        p += *p == ';';
    }
    MEM32(pcount) = n;
    fflush(stderr);

    g_eax = 0;                                  /* S_OK */
    g_esp += 12;                                /* ret 8 */
}
