/***********************************************************************************************************************************
Windows Sockets

Winsock functions with Posix semantics, i.e. errors are reported in errno and sockets are ints. Sockets are never inherited by child
processes. A socket is a handle rather than a C runtime descriptor so sockets have their own IoRead/IoWrite drivers.
***********************************************************************************************************************************/
#include <build.h>

#include <sys/socket.h>

#include "common/debug.h"
#include "common/io/read.h"
#include "common/io/socket/common.h"
#include "common/io/write.h"
#include "common/log.h"
#include "common/type/object.h"
#include "common/win32/common.h"

// Use the Winsock functions that are redirected for the rest of the code base
#undef accept
#undef bind
#undef connect
#undef getsockopt
#undef listen
#undef setsockopt
#undef socket

/***********************************************************************************************************************************
Set errno from the last Winsock error and return -1
***********************************************************************************************************************************/
static int
win32SocketError(void)
{
    win32ErrorSet((unsigned long)WSAGetLastError());
    return -1;
}

/**********************************************************************************************************************************/
FN_EXTERN int
win32Socket(const int domain, const int type, const int protocol)
{
    const SOCKET result = WSASocketW(domain, type, protocol, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);

    if (result == INVALID_SOCKET)
        return win32SocketError();

    // Socket handles are 32-bit values on 64-bit Windows so they can be represented as an int
    return (int)result;
}

FN_EXTERN int
win32Connect(const int fd, const struct sockaddr *const address, const socklen_t addressSize)
{
    if (connect((SOCKET)fd, address, addressSize) == SOCKET_ERROR)
    {
        // A non-blocking connect that has not completed reports EINPROGRESS on Posix
        if (WSAGetLastError() == WSAEWOULDBLOCK)
        {
            errno = EINPROGRESS;
            return -1;
        }

        return win32SocketError();
    }

    return 0;
}

FN_EXTERN int
win32Accept(const int fd, struct sockaddr *const address, unsigned int *const addressSize)
{
    int addressSizeWin32 = (int)*addressSize;
    const SOCKET result = WSAAccept((SOCKET)fd, address, &addressSizeWin32, NULL, 0);

    if (result == INVALID_SOCKET)
        return win32SocketError();

    *addressSize = (unsigned int)addressSizeWin32;

    return (int)result;
}

FN_EXTERN int
win32Bind(const int fd, const struct sockaddr *const address, const socklen_t addressSize)
{
    return bind((SOCKET)fd, address, addressSize) == SOCKET_ERROR ? win32SocketError() : 0;
}

FN_EXTERN int
win32Listen(const int fd, const int backlog)
{
    return listen((SOCKET)fd, backlog) == SOCKET_ERROR ? win32SocketError() : 0;
}

FN_EXTERN int
win32Setsockopt(const int fd, const int level, const int option, const void *const value, const socklen_t valueSize)
{
    return setsockopt((SOCKET)fd, level, option, value, valueSize) == SOCKET_ERROR ? win32SocketError() : 0;
}

FN_EXTERN int
win32Getsockopt(const int fd, const int level, const int option, void *const value, socklen_t *const valueSize)
{
    if (getsockopt((SOCKET)fd, level, option, value, valueSize) == SOCKET_ERROR)
        return win32SocketError();

    // Report socket errors as errno values
    if (level == SOL_SOCKET && option == SO_ERROR && *(int *)value != 0)
    {
        const int errNo = errno;

        win32ErrorSet((unsigned long)*(int *)value);
        *(int *)value = errno;
        errno = errNo;
    }

    return 0;
}

/***********************************************************************************************************************************
Set non-blocking mode on a socket, which is the only flag that has any effect
***********************************************************************************************************************************/
FN_EXTERN int
win32Fcntl(const int fd, const int command, const int flags)
{
    if (command == F_SETFL && (flags & O_NONBLOCK))
    {
        u_long nonBlock = 1;
        return ioctlsocket((SOCKET)fd, (long)FIONBIO, &nonBlock) == SOCKET_ERROR ? win32SocketError() : 0;
    }

    return 0;
}

/***********************************************************************************************************************************
Wait for a socket to be ready. select() is used rather than WSAPoll() because WSAPoll() does not report failed connections on older
versions of Windows. A failed connection is reported as an exception, which is treated as ready so the caller will get the error.
***********************************************************************************************************************************/
FN_EXTERN bool
sckReady(const int fd, const bool read, const bool write, const TimeMSec timeout)
{
    ASSERT(read || write);

    fd_set readSet;
    fd_set writeSet;
    fd_set exceptSet;

    FD_ZERO(&readSet);
    FD_ZERO(&writeSet);
    FD_ZERO(&exceptSet);

    if (read)
        FD_SET((SOCKET)fd, &readSet);

    if (write)
    {
        FD_SET((SOCKET)fd, &writeSet);
        FD_SET((SOCKET)fd, &exceptSet);
    }

    struct timeval timeoutSelect =
    {
        .tv_sec = (long)(timeout / MSEC_PER_SEC),
        .tv_usec = (long)(timeout % MSEC_PER_SEC * 1000),
    };

    const int result = select(0, &readSet, &writeSet, &exceptSet, &timeoutSelect);

    if (result == SOCKET_ERROR)
    {
        win32SocketError();
        THROW_SYS_ERROR(KernelError, "unable to poll socket");
    }

    return result > 0;
}

/**********************************************************************************************************************************/
FN_EXTERN int
sckClose(const int fd)
{
    return closesocket((SOCKET)fd) == SOCKET_ERROR ? win32SocketError() : 0;
}

/***********************************************************************************************************************************
Socket I/O
***********************************************************************************************************************************/
typedef struct Win32SocketIo
{
    const String *name;                                             // Socket name for error messages
    int fd;                                                         // Socket
    TimeMSec timeout;                                               // Timeout for read/write operations
    bool eof;                                                       // Has the end of the stream been reached?
} Win32SocketIo;

#define FUNCTION_LOG_WIN32_SOCKET_IO_TYPE                                                                                          \
    Win32SocketIo *
#define FUNCTION_LOG_WIN32_SOCKET_IO_FORMAT(value, buffer, bufferSize)                                                             \
    objNameToLog(value, "Win32SocketIo", buffer, bufferSize)

static Win32SocketIo *
win32SocketIoNew(const String *const name, const int fd, const TimeMSec timeout)
{
    OBJ_NEW_BEGIN(Win32SocketIo, .childQty = MEM_CONTEXT_QTY_MAX)
    {
        *this = (Win32SocketIo){.name = strDup(name), .fd = fd, .timeout = timeout};
    }
    OBJ_NEW_END();

    return this;
}

/**********************************************************************************************************************************/
static bool
win32SocketReadReady(THIS_VOID, const bool error)
{
    THIS(Win32SocketIo);

    FUNCTION_LOG_BEGIN(logLevelTrace);
        FUNCTION_LOG_PARAM(WIN32_SOCKET_IO, this);
        FUNCTION_LOG_PARAM(BOOL, error);
    FUNCTION_LOG_END();

    ASSERT(this != NULL);

    const bool result = sckReady(this->fd, true, false, this->timeout);

    if (!result && error)
        THROW_FMT(FileReadError, "timeout after %" PRIu64 "ms waiting for read from '%s'", this->timeout, strZ(this->name));

    FUNCTION_LOG_RETURN(BOOL, result);
}

static size_t
win32SocketRead(THIS_VOID, Buffer *const buffer, const bool block)
{
    THIS(Win32SocketIo);

    FUNCTION_LOG_BEGIN(logLevelTrace);
        FUNCTION_LOG_PARAM(WIN32_SOCKET_IO, this);
        FUNCTION_LOG_PARAM(BUFFER, buffer);
        FUNCTION_LOG_PARAM(BOOL, block);
    FUNCTION_LOG_END();

    ASSERT(this != NULL);
    ASSERT(buffer != NULL);
    ASSERT(!bufFull(buffer));

    size_t result = 0;

    // If blocking keep reading until buffer is full or eof
    while (!this->eof)
    {
        win32SocketReadReady(this, true);

        const size_t size = bufRemains(buffer) > INT_MAX ? INT_MAX : bufRemains(buffer);
        const int actualBytes = recv((SOCKET)this->fd, (char *)bufRemainsPtr(buffer), (int)size, 0);

        if (actualBytes == SOCKET_ERROR)
        {
            // The socket was ready but the data is not available yet, e.g. a TLS record is incomplete
            if (WSAGetLastError() == WSAEWOULDBLOCK)
                continue;

            win32SocketError();
            THROW_SYS_ERROR_FMT(FileReadError, "unable to read from %s", strZ(this->name));
        }

        bufUsedInc(buffer, (size_t)actualBytes);
        result = (size_t)actualBytes;

        if (actualBytes == 0)
            this->eof = true;

        if (bufRemains(buffer) == 0 || !block)
            break;
    }

    FUNCTION_LOG_RETURN(SIZE, result);
}

static bool
win32SocketReadEof(THIS_VOID)
{
    THIS(Win32SocketIo);

    FUNCTION_TEST_BEGIN();
        FUNCTION_TEST_PARAM(WIN32_SOCKET_IO, this);
    FUNCTION_TEST_END();

    ASSERT(this != NULL);

    FUNCTION_TEST_RETURN(BOOL, this->eof);
}

static int
win32SocketFd(const THIS_VOID)
{
    THIS(const Win32SocketIo);

    FUNCTION_TEST_BEGIN();
        FUNCTION_TEST_PARAM(WIN32_SOCKET_IO, this);
    FUNCTION_TEST_END();

    ASSERT(this != NULL);

    FUNCTION_TEST_RETURN(INT, this->fd);
}

FN_EXTERN IoRead *
sckReadNewOpen(const String *const name, const int fd, const TimeMSec timeout)
{
    FUNCTION_LOG_BEGIN(logLevelTrace);
        FUNCTION_LOG_PARAM(STRING, name);
        FUNCTION_LOG_PARAM(INT, fd);
        FUNCTION_LOG_PARAM(TIME_MSEC, timeout);
    FUNCTION_LOG_END();

    IoRead *const result = ioReadNewP(
        win32SocketIoNew(name, fd, timeout), .block = true, .eof = win32SocketReadEof, .fd = win32SocketFd, .read = win32SocketRead,
        .ready = win32SocketReadReady);
    ioReadOpen(result);

    FUNCTION_LOG_RETURN(IO_READ, result);
}

/**********************************************************************************************************************************/
static bool
win32SocketWriteReady(THIS_VOID, const bool error)
{
    THIS(Win32SocketIo);

    FUNCTION_LOG_BEGIN(logLevelTrace);
        FUNCTION_LOG_PARAM(WIN32_SOCKET_IO, this);
        FUNCTION_LOG_PARAM(BOOL, error);
    FUNCTION_LOG_END();

    ASSERT(this != NULL);

    const bool result = sckReady(this->fd, false, true, this->timeout);

    if (!result && error)
        THROW_FMT(FileWriteError, "timeout after %" PRIu64 "ms waiting for write to '%s'", this->timeout, strZ(this->name));

    FUNCTION_LOG_RETURN(BOOL, result);
}

static void
win32SocketWrite(THIS_VOID, const Buffer *const buffer)
{
    THIS(Win32SocketIo);

    FUNCTION_LOG_BEGIN(logLevelTrace);
        FUNCTION_LOG_PARAM(WIN32_SOCKET_IO, this);
        FUNCTION_LOG_PARAM(BUFFER, buffer);
    FUNCTION_LOG_END();

    ASSERT(this != NULL);
    ASSERT(buffer != NULL);

    size_t written = 0;

    while (written < bufUsed(buffer))
    {
        const size_t size = bufUsed(buffer) - written > INT_MAX ? INT_MAX : bufUsed(buffer) - written;
        const int actualBytes = send((SOCKET)this->fd, (const char *)bufPtrConst(buffer) + written, (int)size, 0);

        if (actualBytes == SOCKET_ERROR)
        {
            // Wait for the socket to become writable when the send buffer is full (will throw on timeout)
            if (WSAGetLastError() == WSAEWOULDBLOCK)
            {
                win32SocketWriteReady(this, true);
                continue;
            }

            win32SocketError();
            THROW_SYS_ERROR_FMT(
                FileWriteError, "unable to finish write to %s (wrote %zu/%zu bytes)", strZ(this->name), written, bufUsed(buffer));
        }

        written += (size_t)actualBytes;
    }

    FUNCTION_LOG_RETURN_VOID();
}

FN_EXTERN IoWrite *
sckWriteNewOpen(const String *const name, const int fd, const TimeMSec timeout)
{
    FUNCTION_LOG_BEGIN(logLevelTrace);
        FUNCTION_LOG_PARAM(STRING, name);
        FUNCTION_LOG_PARAM(INT, fd);
        FUNCTION_LOG_PARAM(TIME_MSEC, timeout);
    FUNCTION_LOG_END();

    IoWrite *const result = ioWriteNewP(
        win32SocketIoNew(name, fd, timeout), .fd = win32SocketFd, .ready = win32SocketWriteReady, .write = win32SocketWrite);
    ioWriteOpen(result);

    FUNCTION_LOG_RETURN(IO_WRITE, result);
}
