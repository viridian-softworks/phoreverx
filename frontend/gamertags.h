/* The player's gamertags, the Xbox Live accounts PSO lists, and the save folder
 * they are kept in with the GAME DATA: <folder>\gamertags.ini, one
 * "XUID = gamertag" line each, beside the UDATA folder. Together they can be
 * copied or synced to another PC. The game reads both from the environment
 * (src/xonline_shim.c, and the SDK's RECOMP_SAVE_DIR). Windows only, as the
 * window is. */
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

/* pso.ini's [Saves] Folder, from settings_load. 0: not that entry. */
int save_folder_read(const char *section, const char *key, const char *value);

/* The gamertags in the save folder; after pso.ini is read. */
void gamertags_load(void);

int gamertag_count(void);
const Gamertag *gamertag_get(int i);

/* A new one, with a new XUID, saved in gamertags.ini. NULL, or what is wrong. */
const char *gamertag_add(const char *name);

/* For good: nothing can make its XUID again. 0 if gamertags.ini can't be written. */
int gamertag_delete(int i);

/* The save folder, UTF-8: the chosen one, or the SDK's own. */
const char *save_folder(void);

/* Keep the saves in another folder from now on. One with none gets a copy of
 * the saves here (nothing is moved or merged), and *copied says so. NULL, or
 * what went wrong. Before the game starts: the SDK reads it once. */
const char *save_folder_change(const char *path, int *copied);

/* The gamertags and the save folder, into the environment for the game. One
 * already there when the program started wins. */
void gamertags_export(void);

#ifdef __cplusplus
}
#endif
#endif
