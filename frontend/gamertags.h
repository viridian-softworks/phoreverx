/* The player's gamertags, the Xbox Live accounts PSO lists, and the save folder
 * they are kept in with the GAME DATA: <folder>\gamertags.ini, one
 * "XUID = gamertag" line each, beside the UDATA folder. Together they can be
 * copied to another PC, or synced (savesync.h). The game reads both from the
 * environment (src/xonline_shim.c, and the SDK's RECOMP_SAVE_DIR). */
#ifndef PSO_GAMERTAGS_H
#define PSO_GAMERTAGS_H

#ifdef __cplusplus
extern "C" {
#endif

#define GAMERTAG_MAX   4        /* PSO's system file keeps 4 accounts */
#define GAMERTAG_LEN   15       /* as on Xbox Live */
#define GAMERTAG_ENV   "PSO_GAMERTAGS"  /* "XUID gamertag;XUID gamertag" */

typedef struct Gamertag {
    unsigned long long xuid;    /* GAME DATA and newserv know the player by this: never changes */
    char name[GAMERTAG_LEN + 1];
} Gamertag;

/* pso.ini's [Saves] Folder and SyncFolder, from settings_load. 0: not those. */
int save_folder_read(const char *section, const char *key, const char *value);

/* The gamertags in the save folder; after pso.ini is read. */
void gamertags_load(void);

int gamertag_count(void);
const Gamertag *gamertag_get(int i);

/* A new one, with a new XUID, saved in gamertags.ini. NULL, or what is wrong. */
const char *gamertag_add(const char *name);

/* For good: nothing can make its XUID again. 0 if gamertags.ini can't be written. */
int gamertag_delete(int i);

/* The save folder, UTF-8: RECOMP_SAVE_DIR's, one chosen in pso.ini (the settings
 * offered that before there was a sync folder), or the usual one, the SDK's own. */
const char *save_folder(void);
const char *save_folder_usual(void);
int save_folder_chosen(void);           /* 1: it is pso.ini's */
int save_folder_reset(void);            /* the usual one from now on. 0 if pso.ini can't be written */

/* The sync folder, UTF-8, or empty. With RECOMP_SAVE_DIR set, only RECOMP_SYNC_DIR
 * gives one: a test on a copy of the saves must not reach the player's. */
const char *sync_folder(void);
int sync_folder_set(const char *path);  /* empty: none. 0 if pso.ini can't be written */

/* The gamertags and the save folder, into the environment for the game. One
 * already there when the program started wins. */
void gamertags_export(void);

#ifdef __cplusplus
}
#endif
#endif
