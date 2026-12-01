/***********************************************************************************************************************************
Windows replacement for sys/socket.h

Winsock functions report errors via WSAGetLastError() rather than errno and use SOCKET rather than int, so the functions used by
pgBackRest are wrapped to provide Posix semantics (see common/win32/socket.c). accept() is also the name of an interface member so
it is redirected with an object-like macro (see common/win32/port.h).
***********************************************************************************************************************************/
#ifndef COMMON_WIN32_INCLUDE_SYS_SOCKET_H
#define COMMON_WIN32_INCLUDE_SYS_SOCKET_H

#include <winsock2.h>
#include <ws2tcpip.h>

FN_EXTERN int win32Socket(int domain, int type, int protocol);
#define socket(domain, type, protocol)                              win32Socket(domain, type, protocol)

FN_EXTERN int win32Connect(int fd, const struct sockaddr *address, socklen_t addressSize);
#define connect(fd, address, addressSize)                           win32Connect(fd, address, (socklen_t)(addressSize))

FN_EXTERN int win32Bind(int fd, const struct sockaddr *address, socklen_t addressSize);
#define bind(fd, address, addressSize)                              win32Bind(fd, address, (socklen_t)(addressSize))

FN_EXTERN int win32Listen(int fd, int backlog);
#define listen(fd, backlog)                                         win32Listen(fd, backlog)

FN_EXTERN int win32Setsockopt(int fd, int level, int option, const void *value, socklen_t valueSize);
#define setsockopt(fd, level, option, value, valueSize)                                                                            \
    win32Setsockopt(fd, level, option, value, (socklen_t)(valueSize))

FN_EXTERN int win32Getsockopt(int fd, int level, int option, void *value, socklen_t *valueSize);
#define getsockopt(fd, level, option, value, valueSize)             win32Getsockopt(fd, level, option, value, valueSize)

// The address size is unsigned on Posix
FN_EXTERN int win32Accept(int fd, struct sockaddr *address, unsigned int *addressSize);
#define accept                                                      win32Accept

// Sizes are DWORD on Windows
#define getnameinfo(address, addressSize, host, hostSize, service, serviceSize, flags)                                             \
    getnameinfo(address, (socklen_t)(addressSize), host, (DWORD)(hostSize), service, (DWORD)(serviceSize), flags)

#endif
