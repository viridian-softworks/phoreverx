/* The save as snapshots: exported, imported, and in the sync folder, one that Syncthing, Dropbox or the like keeps the same on
 * the player's devices. The game always plays from its own save folder; only
 * whole snapshots of it (zips) go in the sync folder. notes/plan.md, "save
 * export, import and sync". */
#ifndef PSO_SAVESYNC_H
#define PSO_SAVESYNC_H

#include <cstdint>
#include <string>
#include <vector>

enum SyncResult {
    SYNC_OFF,       /* no sync folder; the message is empty, or what went wrong with the saves */
    SYNC_DONE,      /* the message says what was done, or why nothing was */
    SYNC_ASK,       /* devices' saves went separate ways: the player picks one of sync_choices() */
};

/* Before the game starts, and when a sync folder was chosen: loads a newer
 * save from the folder, or puts this device's there. It may have replaced
 * gamertags.ini too: gamertags_load() follows. */
SyncResult sync_start(std::string &message);

/* What to pick from, as "Deck, 2026-12-23 18:45". */
const std::vector<std::string> &sync_choices();
void sync_choose(int i, std::string &message);

/* As the program ends: a snapshot, if the save changed. saving: the window's
 * WindowGame.saving while the game still runs, or NULL. */
void sync_end(int (*saving)(void));

/* Why path (UTF-8) can't be the sync folder, or NULL. */
const char *sync_folder_wrong(const char *path);

/* A save as one file: a snapshot, as in the sync folder, so a save carried to a
 * device and back by hand counts as the same one there too. Messages are for the
 * player. Before the game starts. */
std::string save_about();               /* what save this device has */
int64_t save_last_saved();              /* Unix time of last character (or UDATA) save, 0 if none */
std::string save_last_saved_text();     /* player-facing "Last saved ..." text */
std::string save_export_name();
bool save_export(const std::string &to, std::string &message);  /* a file, or a folder for save_export_name() */

/* Whether path is a whole save, what it is, and what importing it would lose (or empty). */
bool save_import_check(const std::string &path, std::string &about, std::string &warning, std::string &message);
/* The one that was checked, in place of this device's, which becomes a backup. */
bool save_import(std::string &message);

/* From a save folder of the player's choice back to the usual one, taking the
 * save along. The save that was there becomes a backup. */
bool saves_to_usual_folder(std::string &message);

#endif
