/* The few differences between Winsock and POSIX sockets. */
#ifndef PSO_ROOMS_NET_H
#define PSO_ROOMS_NET_H

#include <string.h>
#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
#define SOCK_NONE INVALID_SOCKET
#define sock_close closesocket
#define SHUT_RDWR SD_BOTH
#define MSG_NOSIGNAL 0
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int sock_t;
#define SOCK_NONE (-1)
#define sock_close ::close
#endif

static inline sockaddr_in loopback(unsigned short port)
{
    sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}

static inline sock_t connect_local(unsigned short port)
{
    const sockaddr_in to = loopback(port);
    const int yes = 1;
    sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == SOCK_NONE)
        return s;
    if (connect(s, (const sockaddr *)&to, sizeof to) != 0) {
        sock_close(s);
        return SOCK_NONE;
    }
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&yes, sizeof yes);
    return s;
}

/* On port, or any free one with 0; the port it got is in *port. */
static inline sock_t listen_local(unsigned short *port)
{
    sockaddr_in at = loopback(*port);
    socklen_t len = sizeof at;
    sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == SOCK_NONE)
        return s;
    if (bind(s, (const sockaddr *)&at, sizeof at) != 0 || listen(s, 8) != 0
        || getsockname(s, (sockaddr *)&at, &len) != 0) {
        sock_close(s);
        return SOCK_NONE;
    }
    *port = ntohs(at.sin_port);
    return s;
}

#endif
