// macOS/Linux port: the part of <winsock2.h> the telemetry senders use, as BSD sockets
#pragma once
#include <windows.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

typedef int SOCKET;
#define INVALID_SOCKET (-1)
#define SOCKET_ERROR (-1)
typedef unsigned long u_long;
typedef struct WSAData { WORD wVersion, wHighVersion; char szDescription[257], szSystemStatus[129]; } WSADATA;
inline int WSAStartup(WORD, WSADATA* d) {
    if (d) *d = WSADATA{};
    return 0;
}
inline int WSACleanup() { return 0; }
inline int WSAGetLastError() { return errno; }
inline int closesocket(SOCKET s) { return ::close(s); }
// FIONBIO only (non-blocking on or off)
inline int ioctlsocket(SOCKET s, long cmd, u_long* arg) {
    int v = int(*arg);
    return ::ioctl(s, (unsigned long)cmd, &v);
}
// Winsock takes the address sizes as int*
inline int getsockname(SOCKET s, sockaddr* a, int* len) {
    socklen_t n = socklen_t(*len);
    int r = ::getsockname(s, a, &n);
    *len = int(n);
    return r;
}
inline int getpeername(SOCKET s, sockaddr* a, int* len) {
    socklen_t n = socklen_t(*len);
    int r = ::getpeername(s, a, &n);
    *len = int(n);
    return r;
}
inline int recvfrom(SOCKET s, char* buf, int n, int flags, sockaddr* from, int* len) {
    socklen_t l = socklen_t(*len);
    int r = int(::recvfrom(s, buf, size_t(n), flags, from, &l));
    *len = int(l);
    return r;
}
