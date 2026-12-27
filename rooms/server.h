/* The host's PSO server: newserv, downloaded from its own releases page (it
 * comes with PSO's quests and maps, so we don't ship it) into newserv/ in the
 * working folder. Windows only: newserv has no other ready-made builds. */
#ifndef PSO_ROOMS_SERVER_H
#define PSO_ROOMS_SERVER_H

#include <atomic>
#include <functional>
#include <string>

int server_have();      /* ROOM_SERVER_* */

/* Each of these returns what went wrong, for the player, or an empty string.
 * stop ends them early. */
std::string server_download(const std::atomic<bool> &stop, const std::function<void(int percent)> &progress);
std::string server_start(const std::atomic<bool> &stop, unsigned short &port);   /* returns once it answers */
bool server_running();
void server_stop();

#endif
