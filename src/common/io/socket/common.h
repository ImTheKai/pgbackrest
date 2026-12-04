/***********************************************************************************************************************************
Socket Common Functions
***********************************************************************************************************************************/
#ifndef COMMON_IO_SOCKET_COMMON_H
#define COMMON_IO_SOCKET_COMMON_H

#include <netdb.h>
#include <unistd.h>

#include "common/io/fd.h"
#include "common/io/fdRead.h"
#include "common/io/fdWrite.h"
#include "common/time.h"
#include "common/type/string.h"

/***********************************************************************************************************************************
Functions
***********************************************************************************************************************************/
// Initialize settings for socket connections (some are used only for TCP)
FN_EXTERN void sckInit(bool block, bool keepAlive, int tcpKeepAliveCount, int tcpKeepAliveIdle, int tcpKeepAliveInterval);

// Set options on a socket
FN_EXTERN void sckOptionSet(int fd);

/***********************************************************************************************************************************
Sockets are file descriptors on Posix but handles on Windows, where they need their own functions (see common/win32/socket.c)
***********************************************************************************************************************************/
#ifdef _WIN32

// Wait until the socket is ready to read/write or timeout
FN_EXTERN bool sckReady(int fd, bool read, bool write, TimeMSec timeout);

// Close socket
FN_EXTERN int sckClose(int fd);

// Construct and open read/write interfaces for a socket
FN_EXTERN IoRead *sckReadNewOpen(const String *name, int fd, TimeMSec timeout);
FN_EXTERN IoWrite *sckWriteNewOpen(const String *name, int fd, TimeMSec timeout);

#else

FN_INLINE_ALWAYS bool
sckReady(const int fd, const bool read, const bool write, const TimeMSec timeout)
{
    return fdReady(fd, read, write, timeout);
}

FN_INLINE_ALWAYS int
sckClose(const int fd)
{
    return close(fd);
}

FN_INLINE_ALWAYS IoRead *
sckReadNewOpen(const String *const name, const int fd, const TimeMSec timeout)
{
    return ioFdReadNewOpen(name, fd, timeout);
}

FN_INLINE_ALWAYS IoWrite *
sckWriteNewOpen(const String *const name, const int fd, const TimeMSec timeout)
{
    return ioFdWriteNewOpen(name, fd, timeout);
}

#endif

#endif
