/***********************************************************************************************************************************
Windows File and Path Functions

Posix file semantics on top of the Windows API. The important differences from the C runtime are:

- Files are opened with FILE_SHARE_DELETE so they can be removed or renamed while open, e.g. PostgreSQL can remove a relation while
  it is being backed up, and handles are never inherited by child processes.
- rename() replaces an existing file and unlink() removes the name immediately (Posix delete semantics).
- Junctions and symbolic links are reported as links. PostgreSQL uses junctions for tablespaces and pg_wal so symlink() creates a
  junction when the target is a path.
- Operations are retried when another process has the file open without sharing, which is common with antivirus software.
***********************************************************************************************************************************/
#include <build.h>

#include <ctype.h>
#include <stdarg.h>
#include <stddef.h>

#include "common/win32/common.h"

#include <winioctl.h>

/***********************************************************************************************************************************
Declarations that are missing from older SDK headers
***********************************************************************************************************************************/
#ifndef FILE_DISPOSITION_FLAG_POSIX_SEMANTICS
#define FILE_DISPOSITION_FLAG_DELETE                                0x00000001
#define FILE_DISPOSITION_FLAG_POSIX_SEMANTICS                       0x00000002
#define FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE             0x00000010
#endif

#ifndef SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE
#define SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE                0x2
#endif

#define WIN32_SYMLINK_FLAG_RELATIVE                                 0x1

// Reparse point data (from ntifs.h, which is part of the driver kit)
typedef struct Win32ReparseData
{
    ULONG tag;
    USHORT dataSize;
    USHORT reserved;

    union
    {
        struct
        {
            USHORT substituteNameOffset;
            USHORT substituteNameSize;
            USHORT printNameOffset;
            USHORT printNameSize;
            ULONG flags;
            WCHAR pathBuffer[1];
        } symbolicLink;

        struct
        {
            USHORT substituteNameOffset;
            USHORT substituteNameSize;
            USHORT printNameOffset;
            USHORT printNameSize;
            WCHAR pathBuffer[1];
        } mountPoint;
    };
} Win32ReparseData;

#define WIN32_REPARSE_HEADER_SIZE                                   offsetof(Win32ReparseData, mountPoint)
#define WIN32_REPARSE_SIZE_MAX                                      (16 * 1024)

// Prefixes for NT and long Win32 paths
#define WIN32_PATH_NT_PREFIX                                        L"\\??\\"
#define WIN32_PATH_LONG_PREFIX                                      L"\\\\?\\"
#define WIN32_PATH_PREFIX_SIZE                                      4

// Paths at least this long are given the long path prefix. CreateDirectory() limits paths to MAX_PATH - 12 (room for an 8.3 name).
#define WIN32_PATH_LONG_SIZE                                        (MAX_PATH - 12)

/***********************************************************************************************************************************
Path helpers
***********************************************************************************************************************************/
FN_EXTERN wchar_t *
win32PathW(const char *const path)
{
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    wchar_t *const pathW = size == 0 ? NULL : malloc((size_t)size * sizeof(wchar_t));

    if (pathW == NULL)
    {
        if (size == 0)
            win32Error();
        else
            errno = ENOMEM;

        return NULL;
    }

    MultiByteToWideChar(CP_UTF8, 0, path, -1, pathW, size);

    for (wchar_t *pathChar = pathW; *pathChar != L'\0'; pathChar++)
    {
        if (*pathChar == L'/')
            *pathChar = L'\\';
    }

    // Short paths and paths that are not absolute drive or UNC paths are used as is
    const bool drive = iswalpha(pathW[0]) && pathW[1] == L':' && pathW[2] == L'\\';
    const bool unc = pathW[0] == L'\\' && pathW[1] == L'\\' && pathW[2] != L'?' && pathW[2] != L'.';

    if ((size_t)size - 1 < WIN32_PATH_LONG_SIZE || (!drive && !unc))
        return pathW;

    // Long paths need the \\?\ prefix, which disables normalization, so normalize first (e.g. resolve ..)
    const DWORD fullSize = GetFullPathNameW(pathW, 0, NULL, NULL);
    wchar_t *const result = fullSize == 0 ? NULL : malloc((fullSize + WIN32_PATH_PREFIX_SIZE + 3) * sizeof(wchar_t));

    if (result == NULL)
    {
        if (fullSize == 0)
            win32Error();
        else
            errno = ENOMEM;
    }
    else
    {
        // A UNC path \\server\share becomes \\?\UNC\server\share. The path is written over the last character of the prefix to drop
        // one of its leading separators, so that character is restored afterwards.
        const size_t prefixSize = unc ? WIN32_PATH_PREFIX_SIZE + 3 : WIN32_PATH_PREFIX_SIZE;

        memcpy(result, unc ? WIN32_PATH_LONG_PREFIX L"UNC" : WIN32_PATH_LONG_PREFIX, prefixSize * sizeof(wchar_t));
        GetFullPathNameW(pathW, fullSize, result + prefixSize - (unc ? 1 : 0), NULL);

        if (unc)
            result[prefixSize - 1] = L'C';
    }

    free(pathW);

    return result;
}

FN_EXTERN ssize_t
win32PathUtf8(const wchar_t *const path, char *const buffer, const size_t size)
{
    const int result = WideCharToMultiByte(CP_UTF8, 0, path, -1, buffer, (int)(size > INT_MAX ? INT_MAX : size), NULL, NULL);

    if (result == 0)
    {
        errno = GetLastError() == ERROR_INSUFFICIENT_BUFFER ? ERANGE : EINVAL;
        return -1;
    }

    for (char *pathChar = buffer; *pathChar != '\0'; pathChar++)
    {
        if (*pathChar == '\\')
            *pathChar = '/';
    }

    return result - 1;
}

/**********************************************************************************************************************************/
FN_EXTERN bool
win32Retry(const DWORD error, unsigned int *const retry, const bool accessDenied)
{
    if ((error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION || (accessDenied && error == ERROR_ACCESS_DENIED)) &&
        *retry < 100)
    {
        Sleep(*retry < 10 ? 10 : 100);
        (*retry)++;

        return true;
    }

    return false;
}

/***********************************************************************************************************************************
Convert a FILETIME to a Unix epoch time
***********************************************************************************************************************************/
static time_t
win32FileTime(const FILETIME fileTime)
{
    const int64_t time = (int64_t)(((uint64_t)fileTime.dwHighDateTime << 32) | fileTime.dwLowDateTime);
    return (time_t)((time - INT64_C(116444736000000000)) / 10000000);
}

static FILETIME
win32FileTimeFromTime(const time_t time)
{
    const uint64_t fileTime = (uint64_t)((int64_t)time * 10000000 + INT64_C(116444736000000000));
    return (FILETIME){.dwLowDateTime = (DWORD)fileTime, .dwHighDateTime = (DWORD)(fileTime >> 32)};
}

/***********************************************************************************************************************************
Is the reparse point a link? Other reparse points, e.g. deduplicated or cloud files, behave like regular files and paths.
***********************************************************************************************************************************/
static bool
win32ReparseIsLink(const wchar_t *const pathW)
{
    WIN32_FIND_DATAW data;
    const HANDLE find = FindFirstFileExW(pathW, FindExInfoBasic, &data, FindExSearchNameMatch, NULL, 0);

    if (find == INVALID_HANDLE_VALUE)
        return false;

    FindClose(find);

    return data.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT || data.dwReserved0 == IO_REPARSE_TAG_SYMLINK;
}

/***********************************************************************************************************************************
open() with Posix semantics
***********************************************************************************************************************************/
FN_EXTERN int
open(const char *const path, const int flags, ...)
{
    int mode = 0;

    if (flags & O_CREAT)
    {
        va_list argList;
        va_start(argList, flags);
        mode = va_arg(argList, int);
        va_end(argList);
    }

    DWORD access;

    switch (flags & (O_RDONLY | O_WRONLY | O_RDWR))
    {
        case O_WRONLY:
            access = GENERIC_WRITE;
            break;

        case O_RDWR:
            access = GENERIC_READ | GENERIC_WRITE;
            break;

        default:
            access = GENERIC_READ;
            break;
    }

    // Append without write access so writes are atomically appended by the file system
    if (flags & O_APPEND)
        access = (access & ~(DWORD)GENERIC_WRITE) | (FILE_GENERIC_WRITE & ~(DWORD)FILE_WRITE_DATA);

    DWORD disposition;

    if (flags & O_CREAT)
        disposition = flags & O_EXCL ? CREATE_NEW : flags & O_TRUNC ? CREATE_ALWAYS : OPEN_ALWAYS;
    else
        disposition = flags & O_TRUNC ? TRUNCATE_EXISTING : OPEN_EXISTING;

    // Backup semantics allow paths to be opened (for fsync). Read-only files are always read sequentially.
    DWORD attribute = FILE_ATTRIBUTE_NORMAL | FILE_FLAG_BACKUP_SEMANTICS;

    if ((flags & (O_WRONLY | O_RDWR)) == 0)
        attribute |= FILE_FLAG_SEQUENTIAL_SCAN;

    if ((flags & O_CREAT) && !(mode & S_IWUSR))
        attribute |= FILE_ATTRIBUTE_READONLY;

    wchar_t *const pathW = win32PathW(path);

    if (pathW == NULL)
        return -1;

    HANDLE handle;
    unsigned int retry = 0;

    do
    {
        handle = CreateFileW(
            pathW, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, disposition, attribute, NULL);
    }
    while (handle == INVALID_HANDLE_VALUE && win32Retry(GetLastError(), &retry, false));

    free(pathW);

    if (handle == INVALID_HANDLE_VALUE)
        return win32Error();

    const int result = _open_osfhandle((intptr_t)handle, flags & O_APPEND);

    if (result == -1)
    {
        CloseHandle(handle);
        errno = EMFILE;
    }

    return result;
}

/**********************************************************************************************************************************/
static int
win32StatInternal(const char *const path, struct stat *const buffer, const bool followLink)
{
    wchar_t *const pathW = win32PathW(path);

    if (pathW == NULL)
        return -1;

    int result = -1;
    WIN32_FILE_ATTRIBUTE_DATA data;

    if (GetFileAttributesExW(pathW, GetFileExInfoStandard, &data))
    {
        bool link = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && win32ReparseIsLink(pathW);
        result = 0;

        // Get information about the link target
        if (link && followLink)
        {
            const HANDLE handle = CreateFileW(
                pathW, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS, NULL);
            BY_HANDLE_FILE_INFORMATION info;

            if (handle == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(handle, &info))
            {
                result = win32Error();
            }
            else
            {
                data.dwFileAttributes = info.dwFileAttributes;
                data.ftLastWriteTime = info.ftLastWriteTime;
                data.nFileSizeHigh = info.nFileSizeHigh;
                data.nFileSizeLow = info.nFileSizeLow;
                link = false;
            }

            if (handle != INVALID_HANDLE_VALUE)
                CloseHandle(handle);
        }

        if (result == 0)
        {
            *buffer = (struct stat){.st_uid = WIN32_ID, .st_gid = WIN32_ID};

            if (link)
                buffer->st_mode = S_IFLNK | 0777;
            else if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                buffer->st_mode = S_IFDIR | 0700;
            else
            {
                buffer->st_mode = S_IFREG | (data.dwFileAttributes & FILE_ATTRIBUTE_READONLY ? 0400 : 0600);
                buffer->st_size = (off_t)(((uint64_t)data.nFileSizeHigh << 32) | data.nFileSizeLow);
            }

            buffer->st_mtime = win32FileTime(data.ftLastWriteTime);
        }
    }
    else
        result = win32Error();

    free(pathW);

    return result;
}

FN_EXTERN int
stat(const char *const path, struct stat *const buffer)
{
    return win32StatInternal(path, buffer, true);
}

FN_EXTERN int
win32Lstat(const char *const path, struct stat *const buffer)
{
    return win32StatInternal(path, buffer, false);
}

/**********************************************************************************************************************************/
FN_EXTERN ssize_t
win32Readlink(const char *const path, char *const buffer, const size_t size)
{
    wchar_t *const pathW = win32PathW(path);

    if (pathW == NULL)
        return -1;

    const HANDLE handle = CreateFileW(
        pathW, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);

    free(pathW);

    if (handle == INVALID_HANDLE_VALUE)
        return win32Error();

    ssize_t result = -1;
    Win32ReparseData *const data = malloc(WIN32_REPARSE_SIZE_MAX);
    DWORD dataSize;

    if (data == NULL)
        errno = ENOMEM;
    else if (!DeviceIoControl(handle, FSCTL_GET_REPARSE_POINT, NULL, 0, data, WIN32_REPARSE_SIZE_MAX, &dataSize, NULL))
        win32Error();
    else if (data->tag != IO_REPARSE_TAG_MOUNT_POINT && data->tag != IO_REPARSE_TAG_SYMLINK)
        errno = EINVAL;
    else
    {
        // Get the target, which is stored without a terminator. Absolute targets are NT paths, e.g. \??\C:\path.
        const bool mountPoint = data->tag == IO_REPARSE_TAG_MOUNT_POINT;
        const size_t bufferOffset =
            mountPoint ? offsetof(Win32ReparseData, mountPoint.pathBuffer) : offsetof(Win32ReparseData, symbolicLink.pathBuffer);
        const size_t nameOffset = mountPoint ? data->mountPoint.substituteNameOffset : data->symbolicLink.substituteNameOffset;
        const size_t nameSize = mountPoint ? data->mountPoint.substituteNameSize : data->symbolicLink.substituteNameSize;

        // The name must be within the data returned
        if (dataSize < bufferOffset || nameOffset % sizeof(WCHAR) != 0 || nameSize % sizeof(WCHAR) != 0 ||
            nameOffset + nameSize > dataSize - bufferOffset)
        {
            errno = EINVAL;
            goto win32ReadlinkEnd;
        }

        const WCHAR *target = (const WCHAR *)((const unsigned char *)data + bufferOffset + nameOffset);
        size_t targetSize = nameSize / sizeof(WCHAR);

        if (targetSize >= WIN32_PATH_PREFIX_SIZE && wcsncmp(target, WIN32_PATH_NT_PREFIX, WIN32_PATH_PREFIX_SIZE) == 0)
        {
            target += WIN32_PATH_PREFIX_SIZE;
            targetSize -= WIN32_PATH_PREFIX_SIZE;
        }

        wchar_t *const targetZ = malloc((targetSize + 1) * sizeof(wchar_t));

        if (targetZ == NULL)
            errno = ENOMEM;
        else
        {
            memcpy(targetZ, target, targetSize * sizeof(wchar_t));
            targetZ[targetSize] = L'\0';

            // readlink() does not terminate the result so the terminator does not need to fit
            char *const targetUtf8 = malloc(targetSize * 3 + 1);

            if (targetUtf8 == NULL)
                errno = ENOMEM;
            else
            {
                result = win32PathUtf8(targetZ, targetUtf8, targetSize * 3 + 1);

                if (result != -1)
                {
                    if ((size_t)result > size)
                        result = (ssize_t)size;

                    memcpy(buffer, targetUtf8, (size_t)result);
                }

                free(targetUtf8);
            }

            free(targetZ);
        }
    }

win32ReadlinkEnd:
    free(data);
    CloseHandle(handle);

    return result;
}

/***********************************************************************************************************************************
Create a junction, which works like a symlink to a path but unlike a symbolic link does not require any privileges to create
***********************************************************************************************************************************/
static int
win32JunctionCreate(const wchar_t *const targetW, const wchar_t *const linkW)
{
    // Junction targets must be absolute and normalized
    const DWORD targetSize = GetFullPathNameW(targetW, 0, NULL, NULL);
    wchar_t *const target = targetSize == 0 ? NULL : malloc(targetSize * sizeof(wchar_t));

    if (target == NULL)
    {
        if (targetSize != 0)
            errno = ENOMEM;
        else
            win32Error();

        return -1;
    }

    if (GetFullPathNameW(targetW, targetSize, target, NULL) == 0)
    {
        free(target);
        return win32Error();
    }

    // Remove the long path prefix (if any) since the target will be stored as an NT path
    const wchar_t *const printName =
        wcsncmp(target, WIN32_PATH_LONG_PREFIX, WIN32_PATH_PREFIX_SIZE) == 0 ? target + WIN32_PATH_PREFIX_SIZE : target;
    const size_t printNameSize = wcslen(printName) * sizeof(wchar_t);
    const size_t substituteNameSize = WIN32_PATH_PREFIX_SIZE * sizeof(wchar_t) + printNameSize;
    const size_t dataSize =
        offsetof(Win32ReparseData, mountPoint.pathBuffer) + substituteNameSize + sizeof(wchar_t) + printNameSize + sizeof(wchar_t);
    int result = -1;

    if (dataSize > WIN32_REPARSE_SIZE_MAX)
        errno = ENAMETOOLONG;
    else if (!CreateDirectoryW(linkW, NULL))
        win32Error();
    else
    {
        const HANDLE handle = CreateFileW(
            linkW, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
        Win32ReparseData *const data = calloc(1, dataSize);

        if (handle == INVALID_HANDLE_VALUE)
            win32Error();
        else if (data == NULL)
            errno = ENOMEM;
        else
        {
            // Path buffer contains the substitute name (\??\target) and then the print name (target), each terminated
            data->tag = IO_REPARSE_TAG_MOUNT_POINT;
            data->dataSize = (USHORT)(dataSize - WIN32_REPARSE_HEADER_SIZE);
            data->mountPoint.substituteNameSize = (USHORT)substituteNameSize;
            data->mountPoint.printNameOffset = (USHORT)(substituteNameSize + sizeof(wchar_t));
            data->mountPoint.printNameSize = (USHORT)printNameSize;

            memcpy(data->mountPoint.pathBuffer, WIN32_PATH_NT_PREFIX, WIN32_PATH_PREFIX_SIZE * sizeof(wchar_t));
            memcpy(data->mountPoint.pathBuffer + WIN32_PATH_PREFIX_SIZE, printName, printNameSize);
            memcpy(
                data->mountPoint.pathBuffer + data->mountPoint.printNameOffset / sizeof(wchar_t), printName, printNameSize);

            DWORD returned;

            if (DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, data, (DWORD)dataSize, NULL, 0, &returned, NULL))
                result = 0;
            else
                win32Error();
        }

        free(data);

        if (handle != INVALID_HANDLE_VALUE)
            CloseHandle(handle);

        // Remove the path if the junction could not be created
        if (result == -1)
        {
            const int errNo = errno;
            RemoveDirectoryW(linkW);
            errno = errNo;
        }
    }

    free(target);

    return result;
}

/**********************************************************************************************************************************/
FN_EXTERN int
win32Symlink(const char *const target, const char *const link)
{
    wchar_t *const linkW = win32PathW(link);

    if (linkW == NULL)
        return -1;

    // A relative target is relative to the path containing the link
    wchar_t *targetW = NULL;
    const bool absolute =
        target[0] == '/' || target[0] == '\\' || (target[0] != '\0' && target[1] == ':' && (target[2] == '/' || target[2] == '\\'));

    if (absolute)
        targetW = win32PathW(target);
    else
    {
        const char *const linkPathEnd = strrchr(link, '/') > strrchr(link, '\\') ? strrchr(link, '/') : strrchr(link, '\\');
        const size_t linkPathSize = linkPathEnd == NULL ? 0 : (size_t)(linkPathEnd - link + 1);
        char *const targetFull = malloc(linkPathSize + strlen(target) + 1);

        if (targetFull == NULL)
            errno = ENOMEM;
        else
        {
            memcpy(targetFull, link, linkPathSize);
            memcpy(targetFull + linkPathSize, target, strlen(target) + 1);
            targetW = win32PathW(targetFull);
            free(targetFull);
        }
    }

    int result = -1;

    if (targetW != NULL)
    {
        // Link files with a symbolic link (this requires developer mode or the create symbolic link privilege) and paths with a
        // junction. A missing target is assumed to be a path since PostgreSQL only links paths.
        const DWORD attribute = GetFileAttributesW(targetW);

        if (attribute != INVALID_FILE_ATTRIBUTES && !(attribute & FILE_ATTRIBUTE_DIRECTORY))
        {
            wchar_t *const targetLinkW = win32PathW(target);

            if (targetLinkW != NULL)
            {
                result = CreateSymbolicLinkW(linkW, targetLinkW, SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE) ? 0 : win32Error();
                free(targetLinkW);
            }
        }
        else
            result = win32JunctionCreate(targetW, linkW);

        free(targetW);
    }

    free(linkW);

    return result;
}

/**********************************************************************************************************************************/
FN_EXTERN int
win32Link(const char *const target, const char *const link)
{
    wchar_t *const targetW = win32PathW(target);
    wchar_t *const linkW = targetW == NULL ? NULL : win32PathW(link);
    int result = -1;

    if (linkW != NULL)
        result = CreateHardLinkW(linkW, targetW, NULL) ? 0 : win32Error();

    free(targetW);
    free(linkW);

    return result;
}

/***********************************************************************************************************************************
Remove a file. Posix delete semantics remove the name immediately even if the file is open in another process (Windows 10 1709 and
NTFS) and otherwise the file is removed when the last handle is closed.
***********************************************************************************************************************************/
static bool
win32FileRemove(const wchar_t *const pathW, const DWORD attribute)
{
    const HANDLE handle = CreateFileW(
        pathW, DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);

    if (handle == INVALID_HANDLE_VALUE)
        return false;

    FILE_DISPOSITION_INFO_EX dispositionEx =
    {
        .Flags =
            FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS | FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE,
    };

    bool result = SetFileInformationByHandle(handle, FileDispositionInfoEx, &dispositionEx, sizeof(dispositionEx));

    // Fall back to classic delete semantics when Posix semantics are not supported, e.g. on FAT or ReFS
    if (!result && GetLastError() != ERROR_SHARING_VIOLATION && GetLastError() != ERROR_ACCESS_DENIED)
    {
        if (attribute & FILE_ATTRIBUTE_READONLY)
            SetFileAttributesW(pathW, attribute & ~(DWORD)FILE_ATTRIBUTE_READONLY);

        FILE_DISPOSITION_INFO disposition = {.DeleteFile = TRUE};
        result = SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition));
    }

    const DWORD error = GetLastError();
    CloseHandle(handle);
    SetLastError(error);

    return result;
}

FN_EXTERN int
win32Unlink(const char *const path)
{
    wchar_t *const pathW = win32PathW(path);

    if (pathW == NULL)
        return -1;

    int result = 0;
    const DWORD attribute = GetFileAttributesW(pathW);

    if (attribute == INVALID_FILE_ATTRIBUTES)
        result = win32Error();
    // A path cannot be unlinked unless it is a junction or a symbolic link to a path
    else if (attribute & FILE_ATTRIBUTE_DIRECTORY)
    {
        if (!(attribute & FILE_ATTRIBUTE_REPARSE_POINT))
        {
            errno = EISDIR;
            result = -1;
        }
        else if (!RemoveDirectoryW(pathW))
            result = win32Error();
    }
    else
    {
        unsigned int retry = 0;

        while (!win32FileRemove(pathW, attribute))
        {
            if (!win32Retry(GetLastError(), &retry, true))
            {
                result = win32Error();
                break;
            }
        }
    }

    free(pathW);

    return result;
}

/**********************************************************************************************************************************/
FN_EXTERN int
win32Rename(const char *const from, const char *const to)
{
    wchar_t *const fromW = win32PathW(from);
    wchar_t *const toW = fromW == NULL ? NULL : win32PathW(to);
    int result = -1;

    if (toW != NULL)
    {
        unsigned int retry = 0;
        bool moved;

        while (!(moved = MoveFileExW(fromW, toW, MOVEFILE_REPLACE_EXISTING)) && win32Retry(GetLastError(), &retry, true));

        result = moved ? 0 : win32Error();
    }

    free(fromW);
    free(toW);

    return result;
}

/**********************************************************************************************************************************/
FN_EXTERN int
win32Mkdir(const char *const path, const mode_t mode)
{
    (void)mode;                                                     // Windows has no path modes

    wchar_t *const pathW = win32PathW(path);

    if (pathW == NULL)
        return -1;

    int result = CreateDirectoryW(pathW, NULL) ? 0 : win32Error();

    // The root of a UNC share, e.g. \\server\share, cannot be created but exists when it can be accessed
    if (result == -1 && errno != EEXIST && pathW[0] == L'\\' && pathW[1] == L'\\' && pathW[2] != L'?')
    {
        const wchar_t *const share = wcschr(pathW + 2, L'\\');

        if (share != NULL && share[1] != L'\0' && wcschr(share + 1, L'\\') == NULL)
        {
            const DWORD attribute = GetFileAttributesW(pathW);

            if (attribute != INVALID_FILE_ATTRIBUTES && (attribute & FILE_ATTRIBUTE_DIRECTORY))
                errno = EEXIST;
        }
    }

    free(pathW);

    return result;
}

/**********************************************************************************************************************************/
FN_EXTERN int
win32Rmdir(const char *const path)
{
    wchar_t *const pathW = win32PathW(path);

    if (pathW == NULL)
        return -1;

    unsigned int retry = 0;
    int result = 0;

    while (!RemoveDirectoryW(pathW))
    {
        if (!win32Retry(GetLastError(), &retry, false))
        {
            result = win32Error();
            break;
        }
    }

    free(pathW);

    return result;
}

/**********************************************************************************************************************************/
FN_EXTERN int
win32Utime(const char *const path, const struct utimbuf *const time)
{
    wchar_t *const pathW = win32PathW(path);

    if (pathW == NULL)
        return -1;

    const HANDLE handle = CreateFileW(
        pathW, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, NULL);

    free(pathW);

    if (handle == INVALID_HANDLE_VALUE)
        return win32Error();

    const FILETIME accessTime = win32FileTimeFromTime(time->actime);
    const FILETIME modifiedTime = win32FileTimeFromTime(time->modtime);
    const int result = SetFileTime(handle, NULL, &accessTime, &modifiedTime) ? 0 : win32Error();

    CloseHandle(handle);

    return result;
}

/***********************************************************************************************************************************
Get the working directory with / as the separator and an upper case drive letter so it can be compared to configured paths
***********************************************************************************************************************************/
FN_EXTERN char *
win32Getcwd(char *const buffer, const size_t size)
{
    wchar_t *const pathW = _wgetcwd(NULL, 0);

    if (pathW == NULL)
        return NULL;

    const ssize_t result = win32PathUtf8(pathW, buffer, size);
    free(pathW);

    if (result == -1)
        return NULL;

    if (result >= 2 && buffer[1] == ':')
        buffer[0] = (char)toupper((unsigned char)buffer[0]);

    return buffer;
}

/**********************************************************************************************************************************/
FN_EXTERN int
win32Chdir(const char *const path)
{
    wchar_t *const pathW = win32PathW(path);

    if (pathW == NULL)
        return -1;

    const int result = _wchdir(pathW);

    free(pathW);

    return result;
}

/**********************************************************************************************************************************/
FN_EXTERN int
win32Fsync(const int fd)
{
    const HANDLE handle = (HANDLE)_get_osfhandle(fd);

    if (handle == INVALID_HANDLE_VALUE)
        return -1;

    if (FlushFileBuffers(handle))
        return 0;

    // Paths are opened read-only, which cannot be flushed, so open the path again with write access to flush its metadata. Without
    // write access there is nothing more to do (PostgreSQL also ignores this case on Windows).
    BY_HANDLE_FILE_INFORMATION info;
    wchar_t path[32768];

    if (!GetFileInformationByHandle(handle, &info) || !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        return win32Error();

    const DWORD pathSize = GetFinalPathNameByHandleW(handle, path, sizeof(path) / sizeof(wchar_t), FILE_NAME_NORMALIZED);

    if (pathSize == 0 || pathSize >= sizeof(path) / sizeof(wchar_t))
        return win32Error();

    const HANDLE handleWrite = CreateFileW(
        path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, NULL);

    if (handleWrite == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_ACCESS_DENIED ? 0 : win32Error();

    // Some file systems, e.g. network shares, do not support flushing a path
    int result = 0;

    if (!FlushFileBuffers(handleWrite) && GetLastError() != ERROR_INVALID_FUNCTION && GetLastError() != ERROR_NOT_SUPPORTED)
        result = win32Error();

    CloseHandle(handleWrite);

    return result;
}

/***********************************************************************************************************************************
Lock a byte past any possible end of file so the lock does not block reads and writes (Windows locks are mandatory)
***********************************************************************************************************************************/
#define WIN32_LOCK_OFFSET_HIGH                                      0xFFFFFFFF
#define WIN32_LOCK_OFFSET_LOW                                       0xFFFFFFFE

FN_EXTERN int
win32Flock(const int fd, const int operation)
{
    const HANDLE handle = (HANDLE)_get_osfhandle(fd);

    if (handle == INVALID_HANDLE_VALUE)
        return -1;

    OVERLAPPED overlapped = {.Offset = WIN32_LOCK_OFFSET_LOW, .OffsetHigh = WIN32_LOCK_OFFSET_HIGH};

    if (operation & LOCK_UN)
        return UnlockFileEx(handle, 0, 1, 0, &overlapped) ? 0 : win32Error();

    const DWORD flags = (operation & LOCK_EX ? LOCKFILE_EXCLUSIVE_LOCK : 0) | (operation & LOCK_NB ? LOCKFILE_FAIL_IMMEDIATELY : 0);

    if (!LockFileEx(handle, flags, 0, 1, 0, &overlapped))
    {
        if (GetLastError() == ERROR_LOCK_VIOLATION || GetLastError() == ERROR_IO_PENDING)
        {
            errno = EWOULDBLOCK;
            return -1;
        }

        return win32Error();
    }

    return 0;
}

/***********************************************************************************************************************************
Directory listing. FindFirstFileEx() with a basic info level and large fetch is the fastest way to list a directory.
***********************************************************************************************************************************/
struct Win32Dir
{
    HANDLE find;                                                    // Find handle (INVALID_HANDLE_VALUE when no entries)
    WIN32_FIND_DATAW data;                                          // Current entry
    bool first;                                                     // Has the first entry been returned?
    struct dirent entry;                                            // Entry returned to the caller
};

FN_EXTERN DIR *
win32Opendir(const char *const path)
{
    const size_t pathSize = strlen(path);
    char *const pathFind = malloc(pathSize + 3);

    if (pathFind == NULL)
    {
        errno = ENOMEM;
        return NULL;
    }

    const char *const suffix = pathSize > 0 && (path[pathSize - 1] == '/' || path[pathSize - 1] == '\\') ? "*" : "/*";

    memcpy(pathFind, path, pathSize);
    memcpy(pathFind + pathSize, suffix, strlen(suffix) + 1);

    wchar_t *const pathFindW = win32PathW(pathFind);
    free(pathFind);

    if (pathFindW == NULL)
        return NULL;

    DIR *const result = malloc(sizeof(DIR));

    if (result == NULL)
        errno = ENOMEM;
    else
    {
        result->first = true;
        result->find = FindFirstFileExW(
            pathFindW, FindExInfoBasic, &result->data, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);

        if (result->find == INVALID_HANDLE_VALUE)
        {
            const DWORD error = GetLastError();

            // An empty root path has no entries at all, not even . and ..
            if (error != ERROR_FILE_NOT_FOUND)
            {
                win32ErrorSet(error == ERROR_DIRECTORY ? ERROR_PATH_NOT_FOUND : error);

                if (error == ERROR_DIRECTORY)
                    errno = ENOTDIR;

                free(result);
                free(pathFindW);

                return NULL;
            }
        }
    }

    free(pathFindW);

    return result;
}

FN_EXTERN struct dirent *
win32Readdir(DIR *const dir)
{
    if (dir->find == INVALID_HANDLE_VALUE)
        return NULL;

    if (dir->first)
        dir->first = false;
    else if (!FindNextFileW(dir->find, &dir->data))
    {
        if (GetLastError() != ERROR_NO_MORE_FILES)
            win32Error();

        return NULL;
    }

    if (win32PathUtf8(dir->data.cFileName, dir->entry.d_name, sizeof(dir->entry.d_name)) == -1)
        return NULL;

    return &dir->entry;
}

FN_EXTERN int
win32Closedir(DIR *const dir)
{
    if (dir->find != INVALID_HANDLE_VALUE)
        FindClose(dir->find);

    free(dir);

    return 0;
}
