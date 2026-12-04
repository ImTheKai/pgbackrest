/***********************************************************************************************************************************
Windows Port

pgBackRest is written for Posix. On Windows this header, included by build.h ahead of everything else, supplies the Posix types,
constants, and functions that the Windows C runtime (UCRT) lacks or implements with semantics that are not suitable, e.g. rename()
that will not replace an existing file or open() that prevents the file from being removed while open. The approach is the same one
PostgreSQL uses for its Windows port: Posix calls are redirected to implementations in common/win32 so the rest of the code base
remains unchanged.

Most functions are redirected with function-like macros. open(), read(), write(), and close() are also the names of interface
members (e.g. ->read()), which a function-like macro would break, so they are redirected with object-like macros. These rename every
use of the name consistently, including members, so the result is equivalent.

Paths are UTF-8 and may use either / or \ as a separator. Paths returned to the caller always use /.

This header must not include windows.h since many of the macros it defines conflict with the code base.
***********************************************************************************************************************************/
#ifndef COMMON_WIN32_PORT_H
#define COMMON_WIN32_PORT_H

// Skip stralign.h (included by windows.h), which is not used and references functions that are banned by build.h
#define __STRALIGN_H_

#include <direct.h>
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <limits.h>
#include <process.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

/***********************************************************************************************************************************
User and group ids are not meaningful on Windows. Files are reported as owned by a fixed non-root id that has no name, so the
manifest records no owner and restore does not attempt to change ownership.
***********************************************************************************************************************************/
typedef unsigned int uid_t;
typedef unsigned int gid_t;

#define WIN32_ID                                                    1

FN_INLINE_ALWAYS uid_t
getuid(void)
{
    return WIN32_ID;
}

FN_INLINE_ALWAYS gid_t
getgid(void)
{
    return WIN32_ID;
}

/***********************************************************************************************************************************
Process ids are int as on Posix. The C runtime uses a 64-bit type but Windows process ids are 32-bit.
***********************************************************************************************************************************/
#define pid_t                                                       int

/***********************************************************************************************************************************
File types and modes. Windows has no permission bits so stat() reports the modes PostgreSQL uses, i.e. 0700 for paths and 0600 for
files (0400 when read-only). Links are junctions or symbolic links.
***********************************************************************************************************************************/
// The C runtime limits paths to MAX_PATH but long paths are supported (see common/win32/file.c)
#undef PATH_MAX
#define PATH_MAX                                                    (4 * 1024)

#define S_IFLNK                                                     0xA000
#define S_ISLNK(mode)                                               (((mode) & S_IFMT) == S_IFLNK)

// The C runtime stat structure has 16-bit signed user and group ids so it is replaced with one that has the Posix types. Since the
// structure and function share a name both are redirected.
struct win32Stat
{
    mode_t st_mode;                                                 // File type and mode
    uid_t st_uid;                                                   // User id
    gid_t st_gid;                                                   // Group id
    off_t st_size;                                                  // Size in bytes
    time_t st_mtime;                                                // Time of last modification
};

#undef stat
#define stat                                                        win32Stat

/***********************************************************************************************************************************
Signals that do not exist on Windows. Handlers can be set for them but they are never raised.
***********************************************************************************************************************************/
#ifndef SIGHUP
#define SIGHUP                                                      1
#endif

#define SIGKILL                                                     9
#define SIGPIPE                                                     13
#define SIGCHLD                                                     17

FN_EXTERN int win32Kill(pid_t pid, int signal);
#define kill(pid, signal)                                           win32Kill(pid, signal)

/***********************************************************************************************************************************
File and path functions with Posix semantics
***********************************************************************************************************************************/
FN_EXTERN int stat(const char *path, struct stat *buffer);

FN_EXTERN int win32Lstat(const char *path, struct stat *buffer);
#define lstat(path, buffer)                                         win32Lstat(path, buffer)

FN_EXTERN ssize_t win32Readlink(const char *path, char *buffer, size_t size);
#define readlink(path, buffer, size)                                win32Readlink(path, buffer, size)

FN_EXTERN int win32Symlink(const char *target, const char *link);
#define symlink(target, link)                                       win32Symlink(target, link)

FN_EXTERN int win32Link(const char *target, const char *link);
#define link(target, link)                                          win32Link(target, link)

FN_EXTERN int win32Unlink(const char *path);
#define unlink(path)                                                win32Unlink(path)

FN_EXTERN int win32Rename(const char *from, const char *to);
#define rename(from, to)                                            win32Rename(from, to)

FN_EXTERN int win32Mkdir(const char *path, mode_t mode);
#define mkdir(path, mode)                                           win32Mkdir(path, mode)

FN_EXTERN int win32Rmdir(const char *path);
#define rmdir(path)                                                 win32Rmdir(path)

FN_EXTERN int win32Utime(const char *path, const struct utimbuf *time);
#define utime(path, time)                                           win32Utime(path, time)

FN_EXTERN char *win32Getcwd(char *buffer, size_t size);
#define getcwd(buffer, size)                                        win32Getcwd(buffer, size)

FN_EXTERN int win32Chdir(const char *path);
#define chdir(path)                                                 win32Chdir(path)

// Ownership cannot be changed, but it is only attempted when running as root, which never happens on Windows
#define chown(path, user, group)                                    ((void)(path), (void)(user), (void)(group), 0)
#define lchown(path, user, group)                                   chown(path, user, group)

// Flush a file to disk. Directories are accepted for compatibility but nothing needs to be done since NTFS journals metadata.
FN_EXTERN int win32Fsync(int fd);
#define fsync(fd)                                                   win32Fsync(fd)

/***********************************************************************************************************************************
Advisory file locks. Only the operations used by pgBackRest are supported.
***********************************************************************************************************************************/
#define LOCK_SH                                                     1
#define LOCK_EX                                                     2
#define LOCK_NB                                                     4
#define LOCK_UN                                                     8

FN_EXTERN int win32Flock(int fd, int operation);
#define flock(fd, operation)                                        win32Flock(fd, operation)

/***********************************************************************************************************************************
File descriptor flags. Only O_NONBLOCK, which is used on sockets, has any effect.
***********************************************************************************************************************************/
#define F_GETFL                                                     3
#define F_SETFL                                                     4
#define O_NONBLOCK                                                  0x10000000

FN_EXTERN int win32Fcntl(int fd, int command, int flags);
#define fcntl(fd, command, ...)                                     win32Fcntl(fd, command, __VA_ARGS__ + 0)

/***********************************************************************************************************************************
Directory listing (dirent.h is replaced by common/win32/include/dirent.h)
***********************************************************************************************************************************/
struct dirent
{
    char d_name[1024];                                              // MAX_PATH UTF-16 characters need up to 3 bytes each in UTF-8
};

typedef struct Win32Dir DIR;

FN_EXTERN DIR *win32Opendir(const char *path);
#define opendir(path)                                               win32Opendir(path)

FN_EXTERN struct dirent *win32Readdir(DIR *dir);
#define readdir(dir)                                                win32Readdir(dir)

FN_EXTERN int win32Closedir(DIR *dir);
#define closedir(dir)                                               win32Closedir(dir)

/***********************************************************************************************************************************
Child processes (see common/win32/process.c)
***********************************************************************************************************************************/
// Start a process with stdin/stdout/stderr connected to pipes and return its process id. The descriptor for reading stdout supports
// timeouts via fdReady().
FN_EXTERN pid_t win32ProcessSpawn(const char *const *argv, int *fdRead, int *fdWrite, int *fdError);

// Start a process that runs independently of this one (the equivalent of a double fork() on Posix)
FN_EXTERN void win32ProcessSpawnDetached(const char *const *argv);

// Start a server process for a connection and serve a connection passed to this process (returns -1 when there is none). Windows
// has no fork() so the server passes each connection to a new process.
FN_EXTERN pid_t win32ServerSpawn(const char *const *argv, int fd);
FN_EXTERN int win32ServerSocket(void);

// waitpid() for processes started with win32ProcessSpawn() (see common/win32/include/sys/wait.h)
FN_EXTERN pid_t win32Waitpid(pid_t pid, int *status, int options);

/***********************************************************************************************************************************
Wait for file descriptors to be ready (used by common/io/fd.c). Pipes from child processes use overlapped I/O so reads can wait with
a timeout. All other descriptors use blocking I/O and are always ready.
***********************************************************************************************************************************/
FN_EXTERN bool win32FdReady(int fd, bool forRead, uint64_t timeout);
FN_EXTERN unsigned int win32FdReadyAny(const int *fdList, bool *readyList, unsigned int fdTotal, uint64_t timeout);

/***********************************************************************************************************************************
Sleep with a high resolution timer since Sleep() has a resolution of about 16ms. This also avoids a dependency on winpthreads, which
conflicts with the threads implementation in libpq.
***********************************************************************************************************************************/
FN_EXTERN int win32Nanosleep(const struct timespec *delay, struct timespec *remain);
#define nanosleep(delay, remain)                                    win32Nanosleep(delay, remain)

/***********************************************************************************************************************************
Set errno from a Windows error code
***********************************************************************************************************************************/
FN_EXTERN void win32ErrorSet(unsigned long error);

/***********************************************************************************************************************************
File descriptor I/O with Posix semantics (see common/win32/file.c and common/win32/process.c)
***********************************************************************************************************************************/
FN_EXTERN int win32Open(const char *path, int flags, ...);
FN_EXTERN ssize_t win32Read(int fd, void *buffer, size_t size);
FN_EXTERN ssize_t win32Write(int fd, const void *buffer, size_t size);
FN_EXTERN int win32Close(int fd);

#define open                                                        win32Open
#define read                                                        win32Read
#define write                                                       win32Write
#define close                                                       win32Close

#endif
