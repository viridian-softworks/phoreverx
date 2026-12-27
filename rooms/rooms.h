/* Rooms: co-op with friends by a room code. The host's game runs a PSO server
 * (newserv) on its own PC; a friend's game reaches it through a WebRTC data
 * channel, straight from one PC to the other. The two find each other through
 * public WebTorrent trackers, which see neither the code nor the addresses.
 * Plain C, all of it callable from any thread. notes/plan.md, "Notes: rooms". */
#ifndef PSO_ROOMS_H
#define PSO_ROOMS_H

#ifdef __cplusplus
extern "C" {
#endif

#define ROOM_CODE_LEN 8
#define ROOM_FRIENDS 3          /* a PSO team is four */

enum RoomState {
    ROOM_OFF,
    ROOM_PREPARING,             /* host: getting or starting the server */
    ROOM_WAITING,               /* host: open; friend: looking for the host */
    ROOM_LINKED,                /* friend: linked with the host */
    ROOM_FAILED                 /* over; text says why */
};

typedef struct RoomStatus {
    int state, hosting;
    char code[ROOM_CODE_LEN + 1];
    char text[200];             /* for the player */
    int percent;                /* of the download, or -1 */
    int friends;                /* host: how many are linked */
    char names[ROOM_FRIENDS][16];   /* theirs; for a friend, names[0] is the host's */
} RoomStatus;

enum { ROOM_SERVER_NONE, ROOM_SERVER_MISSING, ROOM_SERVER_READY };

/* The window calls through this, so that it builds without the library
 * (frontend_test and the setup program). */
typedef struct RoomsApi {
    /* Whether this device can host: not at all, after a download, or now. */
    int  (*server)(void);
    /* name: the player's, for the other side's screen. Ends the room before, if any.
     * host() downloads the server first if it is missing: ask the player before. */
    void (*host)(const char *name);
    void (*join)(const char *code, const char *name);
    void (*leave)(void);
    void (*status)(RoomStatus *out);
    /* What was typed as a code: capitals, without spaces and dashes. 0: not a code. */
    int  (*read_code)(const char *typed, char out[ROOM_CODE_LEN + 1]);
} RoomsApi;

extern const RoomsApi g_rooms;

/* The port on 127.0.0.1 that PSO's connections go to while in a room, or 0. */
unsigned short rooms_port(void);

/* Before the program ends in an orderly way: out of the room, and waits for it. */
void rooms_end(void);

/* PSO_ROOM, for runs without a window: "host", with the code in the log, or a code to join. */
void rooms_from_env(void);

#ifdef __cplusplus
}
#endif
#endif
