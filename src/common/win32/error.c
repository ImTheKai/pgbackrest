/***********************************************************************************************************************************
Windows Error Mapping

Map Windows and Winsock error codes to errno so callers can handle errors the same way on all platforms. Codes that are not mapped
become EINVAL, which callers treat as an unexpected error.
***********************************************************************************************************************************/
#include <build.h>

#include <winsock2.h>

/***********************************************************************************************************************************
Error map
***********************************************************************************************************************************/
static const struct
{
    DWORD error;                                                    // Windows error
    int errNo;                                                      // Equivalent errno
} win32ErrorMap[] =
{
    {ERROR_ACCESS_DENIED, EACCES},
    {ERROR_ALREADY_EXISTS, EEXIST},
    {ERROR_BAD_NETPATH, ENOENT},
    {ERROR_BAD_PATHNAME, ENOENT},
    {ERROR_BROKEN_PIPE, EPIPE},
    {ERROR_CANT_RESOLVE_FILENAME, ELOOP},
    {ERROR_DELETE_PENDING, ENOENT},
    {ERROR_DIRECTORY, ENOTDIR},
    {ERROR_DIR_NOT_EMPTY, ENOTEMPTY},
    {ERROR_DISK_FULL, ENOSPC},
    {ERROR_FILE_EXISTS, EEXIST},
    {ERROR_FILE_NOT_FOUND, ENOENT},
    {ERROR_FILENAME_EXCED_RANGE, ENAMETOOLONG},
    {ERROR_HANDLE_DISK_FULL, ENOSPC},
    {ERROR_INVALID_HANDLE, EBADF},
    {ERROR_INVALID_NAME, ENOENT},
    {ERROR_LOCK_VIOLATION, EACCES},
    {ERROR_NETNAME_DELETED, ENOENT},
    {ERROR_NOACCESS, EFAULT},
    {ERROR_NOT_ENOUGH_MEMORY, ENOMEM},
    {ERROR_NOT_SAME_DEVICE, EXDEV},
    {ERROR_NO_DATA, EPIPE},
    {ERROR_OUTOFMEMORY, ENOMEM},
    {ERROR_PATH_NOT_FOUND, ENOENT},
    {ERROR_PRIVILEGE_NOT_HELD, EPERM},
    {ERROR_SHARING_VIOLATION, EACCES},
    {ERROR_TOO_MANY_OPEN_FILES, EMFILE},
    {ERROR_WRITE_PROTECT, EROFS},
    {WSAEACCES, EACCES},
    {WSAEADDRINUSE, EADDRINUSE},
    {WSAEADDRNOTAVAIL, EADDRNOTAVAIL},
    {WSAEAFNOSUPPORT, EAFNOSUPPORT},
    {WSAEALREADY, EALREADY},
    {WSAECONNABORTED, ECONNABORTED},
    {WSAECONNREFUSED, ECONNREFUSED},
    {WSAECONNRESET, ECONNRESET},
    {WSAEHOSTUNREACH, EHOSTUNREACH},
    {WSAEINPROGRESS, EINPROGRESS},
    {WSAEINTR, EINTR},
    {WSAEISCONN, EISCONN},
    {WSAEMFILE, EMFILE},
    {WSAENETDOWN, ENETDOWN},
    {WSAENETRESET, ENETRESET},
    {WSAENETUNREACH, ENETUNREACH},
    {WSAENOBUFS, ENOBUFS},
    {WSAENOTCONN, ENOTCONN},
    {WSAENOTSOCK, ENOTSOCK},
    {WSAESHUTDOWN, EPIPE},
    {WSAETIMEDOUT, ETIMEDOUT},
    {WSAEWOULDBLOCK, EWOULDBLOCK},
};

/**********************************************************************************************************************************/
FN_EXTERN void
win32ErrorSet(const unsigned long error)
{
    for (size_t errorIdx = 0; errorIdx < sizeof(win32ErrorMap) / sizeof(win32ErrorMap[0]); errorIdx++)
    {
        if (win32ErrorMap[errorIdx].error == error)
        {
            errno = win32ErrorMap[errorIdx].errNo;
            return;
        }
    }

    errno = EINVAL;
}
