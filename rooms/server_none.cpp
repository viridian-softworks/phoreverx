/* newserv has no ready-made builds but for Windows (and macOS): here, only joining. */
#include "rooms.h"
#include "server.h"

int server_have() { return ROOM_SERVER_NONE; }
std::string server_download(const std::atomic<bool> &, const std::function<void(int)> &) { return "Not here."; }
std::string server_start(const std::atomic<bool> &, unsigned short &) { return "This device can join rooms, but not host them."; }
bool server_running() { return false; }
void server_stop() {}
