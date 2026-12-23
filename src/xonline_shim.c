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
#include "kernel/xbox_memory_layout.h"  /* xbox_HeapAlloc */
#include "online_shim.h"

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

/* ======================================================================
 * Signed-in Xbox Live, faked for newserv.
 *
 * PSO's own Live code (0x29C000-0x2A1400) runs unchanged; these replace the
 * XOnline API thunks it calls (the XONLINE section, from 0x3CBD80), so the
 * real XOnline -- Kerberos, security gateways, Live's servers -- never runs.
 * The logon succeeds at once, every service is authorized (which also passes
 * the Hunter's License check), the title service 0x4D53004A is newserv, and
 * friends, mute list, offerings and invites are empty. Calls from menus that
 * would need real Live data fail with E_FAIL. The flow each fake satisfies is
 * in notes/plan.md ("PSO's Live module").
 * ====================================================================== */

#define XO_TITLE_ID         0x4D53004Au
#define XO_LOGON_USERS      4u
#define S_FALSE_            1u
#define E_FAIL_             0x80004005u
#define XONLINETASK_S_RUNNING   0u
#define XONLINETASK_S_SUCCESS       0x001500F0u
#define XONLINETASK_S_RESULTS_AVAIL 0x001500F1u
#define XONLINETASK_S_RUNNING_IDLE  0x001500F2u
#define XONLINE_S_LOGON_CONNECTION_ESTABLISHED 0x001510F0u

/* Task handles: never dereferenced by PSO, only passed back to us. */
enum { TASK_LOGON = 1, TASK_MUTELIST_STARTUP, TASK_MUTELIST_GET, TASK_FRIENDS_STARTUP,
       TASK_FRIENDS_ENUM, TASK_OFFERING_ENUM, TASK_STRING_VERIFY };
#define TASK_HANDLE(kind)   (0x7A5C0000u | (kind))

static uint32_t s_logon_users;      /* guest copy, 4 x XONLINE_USER */
static uint64_t s_logon_xuid;
static int s_friends_reported, s_friends_finishing;

uint64_t online_logon_xuid(void) { return s_logon_xuid; }

static uint32_t new_task(uint32_t phandle, uint32_t kind)
{
    if (phandle)
        MEM32(phandle) = TASK_HANDLE(kind);
    return 0;   /* S_OK */
}

static void xo_unsupported(const char *what, uint32_t arg_bytes)
{
    fprintf(stderr, "[XO] %s: not supported\n", what);
    fflush(stderr);
    shim_return(E_FAIL_, arg_bytes);
}

/* XOnlineStartup(const XONLINE_STARTUP_PARAMS *) */
void sub_003CC1F9(void) { shim_return(0, 4); }

/* XOnlineCleanup() */
void sub_003CC2DA(void) { shim_return(0, 0); }

/*
 * XOnlineTaskContinue(task). 0 means still running; PSO treats anything else
 * as finished and then closes the task. The logon task stays open for the
 * session. Friends enumeration reports its (empty) list once, then keeps
 * running, as PSO reads the list each time it reports results.
 *
 * Leaving online play (0x29F6A0) spins until the friends startup task is idle
 * and then, after XOnlineFriendsEnumerateFinish, until the enumeration has
 * succeeded. Any other answer leaves PSO on a black screen for good.
 */
void sub_003CBD80(void)
{
    uint32_t task = SHIM_ARG(0), r = XONLINETASK_S_RESULTS_AVAIL;

    if (task == TASK_HANDLE(TASK_LOGON))
        r = XONLINE_S_LOGON_CONNECTION_ESTABLISHED;
    else if (task == TASK_HANDLE(TASK_FRIENDS_STARTUP))
        r = XONLINETASK_S_RUNNING_IDLE;
    else if (task == TASK_HANDLE(TASK_FRIENDS_ENUM)) {
        r = s_friends_finishing ? XONLINETASK_S_SUCCESS
            : s_friends_reported ? XONLINETASK_S_RUNNING : XONLINETASK_S_RESULTS_AVAIL;
        s_friends_reported = 1;
    }
    shim_return(r, 4);
}

/* XOnlineTaskClose(task) */
void sub_003CBD8B(void) { shim_return(0, 4); }

/* XOnlineLogon(const XONLINE_USER *users, const DWORD *services, DWORD count,
 *              HANDLE event, XONLINETASK_HANDLE *task) */
void sub_003CBDA1(void)
{
    uint32_t users = SHIM_ARG(0), i;

    if (!s_logon_users)
        s_logon_users = xbox_HeapAlloc(XO_USER_SIZE * XO_LOGON_USERS, 16);
    memcpy((void *)XBOX_PTR(s_logon_users), (const void *)XBOX_PTR(users),
           XO_USER_SIZE * XO_LOGON_USERS);
    s_logon_xuid = 0;
    for (i = 0; i < XO_LOGON_USERS; i++) {
        uint32_t u = s_logon_users + i * XO_USER_SIZE;
        uint64_t xuid = MEM32(u) | ((uint64_t)MEM32(u + 4) << 32);

        MEM32(u + 0x6C) = 0;            /* this user's logon HRESULT: S_OK */
        if (xuid && !s_logon_xuid)
            s_logon_xuid = xuid;
    }
    fprintf(stderr, "[XO] XOnlineLogon: %016llX \"%.15s\"\n",
            (unsigned long long)s_logon_xuid,
            (const char *)XBOX_PTR(s_logon_users) + 0x0C);
    fflush(stderr);
    shim_return(new_task(SHIM_ARG(4), TASK_LOGON), 0x14);
}

/* XOnlineLogonTaskGetResults(task) -- PSO asks every frame; anything but
 * "connection established" shows a lost/kicked message. */
void sub_003CBDB0(void) { shim_return(XONLINE_S_LOGON_CONNECTION_ESTABLISHED, 4); }

/* XOnlineGetLogonUsers() -> XONLINE_USER[4] */
void sub_003CBDBB(void)
{
    if (!s_logon_users) {
        s_logon_users = xbox_HeapAlloc(XO_USER_SIZE * XO_LOGON_USERS, 16);
        memset((void *)XBOX_PTR(s_logon_users), 0, XO_USER_SIZE * XO_LOGON_USERS);
    }
    shim_return(s_logon_users, 0);
}

/* XOnlineGetServiceInfo(DWORD service, XONLINE_SERVICE_INFO *info)
 * info: +0 service ID, +4 IN_ADDR, +8 WORD port (host order). */
void sub_003CBDC6(void)
{
    uint32_t id = SHIM_ARG(0), info = SHIM_ARG(1), ip;
    uint16_t port;

    online_server_address(&ip, &port);
    MEM32(info + 0) = id;
    MEM32(info + 4) = ip;
    MEM16(info + 8) = port;
    MEM16(info + 10) = 0;
    if (id == XO_TITLE_ID) {
        fprintf(stderr, "[XO] XOnlineGetServiceInfo: title service -> server\n");
        fflush(stderr);
    }
    shim_return(0, 8);
}

/* XOnlineNotificationSetState(user, flags, XNKID, cbState, pbState) */
void sub_003CBE86(void) { shim_return(0, 0x18); }

/* Probably XOnlineNotificationIsPending(user, type) -> BOOL */
void sub_003CBEB9(void) { shim_return(0, 8); }

/* XOnlineMutelistStartup(event, &task) */
void sub_003CBF9A(void) { shim_return(new_task(SHIM_ARG(1), TASK_MUTELIST_STARTUP), 8); }

/* XOnlineMutelistGet(user, max, event, &task, XONLINE_MUTELISTUSER *, DWORD *count) */
void sub_003CBF8B(void)
{
    if (SHIM_ARG(5))
        MEM32(SHIM_ARG(5)) = 0;
    shim_return(new_task(SHIM_ARG(3), TASK_MUTELIST_GET), 0x18);
}

/* XOnlineMutelistAdd / Remove(user, XUID) */
void sub_003CBFA5(void) { shim_return(0, 0x10); }
void sub_003CBFC7(void) { shim_return(0, 0x10); }

/* XOnlineFriendsStartup(event, &task) */
void sub_003CBEC4(void) { shim_return(new_task(SHIM_ARG(1), TASK_FRIENDS_STARTUP), 8); }

/* XOnlineFriendsEnumerate(user, event, &task) */
void sub_003CBECF(void)
{
    s_friends_reported = s_friends_finishing = 0;
    shim_return(new_task(SHIM_ARG(2), TASK_FRIENDS_ENUM), 0xC);
}

/* XOnlineFriendsGetLatest(user, max, XONLINE_FRIEND *) -> count */
void sub_003CBEE5(void) { shim_return(0, 0xC); }

/* XOnlineFriendsEnumerateFinish(task) */
void sub_003CBEDA(void) { s_friends_finishing = 1; shim_return(0, 4); }

/* XOnlineFriendsGetAcceptedGameInvite(XONLINE_ACCEPTED_GAMEINVITE *) -- none */
void sub_003CBF80(void) { shim_return(S_FALSE_, 4); }

/* Title ID -> BOOL "same title" (two of them, from the friends code) */
void sub_003CBE70(void) { shim_return(SHIM_ARG(0) == XO_TITLE_ID, 4); }
void sub_003CBE7B(void) { shim_return(SHIM_ARG(0) == XO_TITLE_ID, 4); }

/* XOnlineOfferingEnumerateMaxSize(params, cbTitleData) -> buffer size */
void sub_003CBE65(void) { shim_return(0x100, 8); }

/* XOnlineOfferingEnumerate(user, params, buf, cb, event, &task) */
void sub_003CBE4B(void) { shim_return(new_task(SHIM_ARG(5), TASK_OFFERING_ENUM), 0x18); }

/* XOnlineOfferingEnumerateGetResults(task, &offerings, &count, &more) -- none */
void sub_003CBE5A(void)
{
    uint32_t i;

    for (i = 1; i <= 3; i++)
        if (SHIM_ARG(i))
            MEM32(SHIM_ARG(i)) = 0;
    shim_return(0, 0x10);
}

/* XOnlineOfferingDetailsMaxSize(cbTitleData) -> buffer size */
void sub_003CBE35(void) { shim_return(0x100, 4); }

/* Probably XOnlineStringVerify(strings, event, &task) -- the character name
 * check before connecting; every name passes. */
void sub_003CC019(void) { shim_return(new_task(SHIM_ARG(2), TASK_STRING_VERIFY), 0xC); }

/* Need real Live data; there are no offerings or friends to act on. */
void sub_003CBDFD(void) { xo_unsupported("XOnlineOfferingDetails", 0x24); }
void sub_003CBE2A(void) { xo_unsupported("XOnlineOfferingDetailsGetResults", 8); }
void sub_003CBE40(void) { xo_unsupported("XOnlineOfferingPriceFormat", 0x10); }
void sub_003CBDDC(void) { xo_unsupported("XOnlineOfferingPurchase", 0x14); }
void sub_003CBEF0(void) { xo_unsupported("friends title name (0x3CBEF0)", 0x10); }
void sub_003CBEFB(void) { xo_unsupported("friends action 0x3CBEFB", 8); }
void sub_003CBF06(void) { xo_unsupported("friends action 0x3CBF06", 0x10); }
void sub_003CBF28(void) { xo_unsupported("friends game invite 0x3CBF28", 0x14); }
void sub_003CBF49(void) { xo_unsupported("friends game invite 0x3CBF49", 0x14); }
void sub_003CBF6A(void) { xo_unsupported("friends action 0x3CBF6A", 0xC); }
void sub_003CBF75(void) { xo_unsupported("friends action 0x3CBF75", 0xC); }
void sub_003CBFE9(void) { xo_unsupported("task 0x3CBFE9", 0x20); }
void sub_003CBEAA(void) { xo_unsupported("task 0x3CBEAA", 0x14); }
/* Probably XOnlineLaunchNewImage to the online dashboard: must not launch. */
void sub_003CBDD1(void) { xo_unsupported("launch online dashboard (0x3CBDD1)", 4); }
