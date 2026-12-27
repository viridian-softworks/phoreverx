/* Rooms without the game, to test them:
 *
 *     rooms_test host             prints the code; runs newserv from newserv/ here
 *     rooms_test join <CODE>      prints the port to point PSO_SERVER at
 *
 * Ends when its input does. */
#include "rooms.h"
#include <stdio.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#define nap() Sleep(100)
static int input_over(void)
{
    DWORD n;
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    return GetFileType(in) == FILE_TYPE_PIPE && !PeekNamedPipe(in, NULL, 0, NULL, &n, NULL);
}
#else
#include <poll.h>
#include <unistd.h>
#define nap() usleep(100000)
static int input_over(void)
{
    struct pollfd p = { 0, POLLIN, 0 };
    char c;
    return poll(&p, 1, 0) > 0 && read(0, &c, 1) <= 0;
}
#endif

int main(int argc, char **argv)
{
    RoomStatus was, s;
    unsigned short port = 0;

    if (argc == 2 && !strcmp(argv[1], "host"))
        g_rooms.host("Host");
    else if (argc >= 3 && !strcmp(argv[1], "join"))
        g_rooms.join(argv[2], argc > 3 ? argv[3] : "Friend");
    else
        return fprintf(stderr, "rooms_test host | join <CODE> [name]\n"), 2;
    memset(&was, 0, sizeof was);
    while (!input_over()) {
        g_rooms.status(&s);
        if (memcmp(&s, &was, sizeof s) || port != rooms_port()) {
            port = rooms_port();
            printf("state %d code %s port %u percent %d friends %d [%s|%s|%s] %s\n", s.state, s.code, port, s.percent,
                   s.friends, s.names[0], s.names[1], s.names[2], s.text);
            fflush(stdout);
            was = s;
        }
        if (s.state == ROOM_FAILED || s.state == ROOM_OFF)
            break;
        nap();
    }
    rooms_end();
    return s.state == ROOM_FAILED;
}
