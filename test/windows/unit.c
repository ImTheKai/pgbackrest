/***********************************************************************************************************************************
Windows Port Unit Test

Tests the Posix semantics provided by the Windows port (src/common/win32) on a real Windows system. The executable is linked with
the objects of the pgbackrest binary and also runs as the child process for the process tests (see testChild()).

Usage: test-win32.exe [<test path>]
***********************************************************************************************************************************/
#include <build.h>

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include "common/error/error.h"
#include "common/io/fd.h"
#include "common/io/socket/common.h"
#include "common/type/buffer.h"
#include "common/type/string.h"
#include "common/win32/common.h"

/***********************************************************************************************************************************
Test framework
***********************************************************************************************************************************/
static struct
{
    const char *exe;                                                // Test executable, which is also the child process
    char path[MAX_PATH];                                            // Test path
    unsigned int total;                                             // Total checks
    unsigned int failed;                                            // Failed checks
} testLocal;

static void
testCheck(const bool result, const char *const expression, const int line)
{
    testLocal.total++;

    if (!result)
    {
        testLocal.failed++;
        fprintf(stderr, "    FAILED line %d: %s (errno %d: %s)\n", line, expression, errno, strerror(errno));
    }
}

#define TEST_CHECK(expression)                                                                                                     \
    testCheck(expression, #expression, __LINE__)

// Check that an expression fails with -1 (or NULL) and the expected errno
#define TEST_ERRNO(expression, errNoExpected)                                                                                      \
    do                                                                                                                             \
    {                                                                                                                              \
        errno = 0;                                                                                                                 \
        const long long testResult = (long long)(expression);                                                                     \
        testCheck(testResult == -1 && errno == errNoExpected, #expression " fails with " #errNoExpected, __LINE__);               \
    }                                                                                                                              \
    while (0)

static void
testTitle(const char *const title)
{
    printf("  %s\n", title);
    fflush(stdout);
}

// Path in the test path. The result is not freed since the test is short-lived.
static const char *
testPath(const char *const name)
{
    const size_t size = strlen(testLocal.path) + strlen(name) + 2;
    char *const result = malloc(size);

    snprintf(result, size, "%s/%s", testLocal.path, name);

    return result;
}

// Write a file with content
static void
testFilePut(const char *const file, const char *const content)
{
    const int fd = open(file, O_CREAT | O_TRUNC | O_WRONLY, 0640);
    TEST_CHECK(fd != -1);
    TEST_CHECK(write(fd, content, strlen(content)) == (ssize_t)strlen(content));
    TEST_CHECK(close(fd) == 0);
}

// Read a file into a buffer
static const char *
testFileGet(const char *const file)
{
    static char content[4096];
    const int fd = open(file, O_RDONLY);

    if (fd == -1)
        return NULL;

    const ssize_t size = read(fd, content, sizeof(content) - 1);
    close(fd);
    content[size < 0 ? 0 : size] = '\0';

    return content;
}

// Remove a path recursively with the port functions
static void
testRemove(const char *const path)
{
    DIR *const dir = opendir(path);

    if (dir != NULL)
    {
        struct dirent *entry;

        while ((entry = readdir(dir)) != NULL)
        {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
                continue;

            char child[2048];
            snprintf(child, sizeof(child), "%s/%s", path, entry->d_name);

            if (unlink(child) == -1)
                testRemove(child);
        }

        closedir(dir);
        rmdir(path);
    }
}

// Spawn the test executable as a child with the arguments given
static pid_t
testSpawn(int *const fdRead, int *const fdWrite, int *const fdError, const char *const arg1, const char *const arg2)
{
    const char *const argv[] = {testLocal.exe, "child", arg1, arg2, NULL};
    return win32ProcessSpawn(argv, fdRead, fdWrite, fdError);
}

// Read until eof
static size_t
testReadAll(const int fd, char *const buffer, const size_t size)
{
    size_t total = 0;
    ssize_t actual;

    while (total < size - 1 && (actual = read(fd, buffer + total, size - 1 - total)) > 0)
        total += (size_t)actual;

    buffer[total] = '\0';

    return total;
}

// Spawn a child that opens a file without sharing for a time, like antivirus software does. Returns after the file is open.
static int testWait(pid_t pid);

static pid_t
testSpawnLock(const char *const file, const unsigned int lockMs)
{
    char lockMsZ[16];
    snprintf(lockMsZ, sizeof(lockMsZ), "%u", lockMs);

    int fdRead, fdWrite, fdError;
    const char *const argv[] = {testLocal.exe, "child", "lock", file, lockMsZ, NULL};
    const pid_t result = win32ProcessSpawn(argv, &fdRead, &fdWrite, &fdError);

    // Wait for the child to report that the file is open
    char buffer[8];
    TEST_CHECK(fdReady(fdRead, true, false, 5000) && read(fdRead, buffer, sizeof(buffer)) > 0);
    close(fdRead);
    close(fdWrite);
    close(fdError);

    return result;
}

// Wait for a child to exit and return its exit code
static int
testWait(const pid_t pid)
{
    int status = -1;
    TEST_CHECK(waitpid(pid, &status, 0) == pid);
    TEST_CHECK(WIFEXITED(status));

    return WEXITSTATUS(status);
}

/***********************************************************************************************************************************
Child process modes
***********************************************************************************************************************************/
static int
testChild(const int argc, const char *const argv[])
{
    const char *const mode = argv[2];

    // Copy stdin to stdout until eof
    if (strcmp(mode, "echo") == 0)
    {
        char buffer[65536];
        ssize_t actual;

        while ((actual = read(STDIN_FILENO, buffer, sizeof(buffer))) > 0)
        {
            if (write(STDOUT_FILENO, buffer, (size_t)actual) != actual)
                return 1;
        }

        return 0;
    }

    // Exit with a code
    if (strcmp(mode, "exit") == 0)
        return atoi(argv[3]);

    // Sleep and exit
    if (strcmp(mode, "sleep") == 0)
    {
        Sleep((DWORD)atoi(argv[3]));
        return 0;
    }

    // Write the arguments one per line
    if (strcmp(mode, "args") == 0)
    {
        for (int argIdx = 3; argIdx < argc; argIdx++)
            printf("[%s]\n", argv[argIdx]);

        return 0;
    }

    // Write to stderr and fail
    if (strcmp(mode, "stderr") == 0)
    {
        fprintf(stderr, "%s", argv[3]);
        return 3;
    }

    // Create a file (used by detached processes, which have no output)
    if (strcmp(mode, "touch") == 0)
    {
        const int fd = open(argv[3], O_CREAT | O_WRONLY, 0640);
        return fd == -1 ? 1 : close(fd);
    }

    // Open a file without sharing, report that it is open, and close it after a time
    if (strcmp(mode, "lock") == 0)
    {
        wchar_t *const fileW = win32PathW(argv[3]);
        const HANDLE handle = CreateFileW(fileW, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);

        if (handle == INVALID_HANDLE_VALUE)
            return 1;

        printf("open\n");
        fflush(stdout);
        Sleep((DWORD)atoi(argv[4]));
        CloseHandle(handle);

        return 0;
    }

    // Wait to be terminated
    if (strcmp(mode, "wait") == 0)
    {
        while (true)
            Sleep(1000);
    }

    // Start a child that waits and exit without waiting for it. The child must end with this process.
    if (strcmp(mode, "spawn-wait") == 0)
    {
        int fdRead, fdWrite, fdError;
        const pid_t pid = testSpawn(&fdRead, &fdWrite, &fdError, "wait", NULL);

        printf("%d\n", (int)pid);
        fflush(stdout);

        return 0;
    }

    // Serve a connection passed by the parent, which sends a message that is echoed back
    if (strcmp(mode, "server") == 0)
    {
        const int fd = win32ServerSocket();

        if (fd == -1)
            return 1;

        char buffer[64];
        const int actual = recv((SOCKET)fd, buffer, sizeof(buffer), 0);

        if (actual <= 0 || send((SOCKET)fd, buffer, actual, 0) != actual)
            return 2;

        sckClose(fd);

        return 0;
    }

    fprintf(stderr, "unknown child mode '%s'\n", mode);
    return 1;
}

/***********************************************************************************************************************************
Error mapping
***********************************************************************************************************************************/
static void
testError(void)
{
    testTitle("error mapping");

    win32ErrorSet(ERROR_FILE_NOT_FOUND);
    TEST_CHECK(errno == ENOENT);
    win32ErrorSet(ERROR_DELETE_PENDING);
    TEST_CHECK(errno == ENOENT);
    win32ErrorSet(ERROR_NOT_SAME_DEVICE);
    TEST_CHECK(errno == EXDEV);
    win32ErrorSet(WSAECONNREFUSED);
    TEST_CHECK(errno == ECONNREFUSED);
    win32ErrorSet(0xFFFF);
    TEST_CHECK(errno == EINVAL);
}

/***********************************************************************************************************************************
Files
***********************************************************************************************************************************/
static void
testFile(void)
{
    struct stat info;

    testTitle("open() flags");

    const char *const file = testPath("file");
    TEST_ERRNO(open(file, O_RDONLY), ENOENT);
    testFilePut(file, "12345");
    TEST_ERRNO(open(file, O_CREAT | O_EXCL | O_WRONLY, 0640), EEXIST);
    TEST_CHECK(strcmp(testFileGet(file), "12345") == 0);

    int fd = open(file, O_WRONLY | O_APPEND);
    TEST_CHECK(write(fd, "678", 3) == 3);
    TEST_CHECK(close(fd) == 0);
    TEST_CHECK(strcmp(testFileGet(file), "12345678") == 0);

    fd = open(file, O_WRONLY | O_TRUNC);
    TEST_CHECK(close(fd) == 0);
    TEST_CHECK(stat(file, &info) == 0 && info.st_size == 0);

    testTitle("read-only files");

    const char *const fileReadOnly = testPath("read-only");
    fd = open(fileReadOnly, O_CREAT | O_WRONLY, 0400);
    TEST_CHECK(close(fd) == 0);
    TEST_CHECK(stat(fileReadOnly, &info) == 0 && (info.st_mode & 0777) == 0400);
    TEST_ERRNO(open(fileReadOnly, O_WRONLY), EACCES);
    TEST_CHECK(unlink(fileReadOnly) == 0);

    testTitle("64-bit offsets, truncate, and fsync");

    fd = open(file, O_RDWR);
    TEST_CHECK(lseek(fd, (off_t)5 * 1024 * 1024 * 1024, SEEK_SET) == (off_t)5 * 1024 * 1024 * 1024);
    TEST_CHECK(lseek(fd, 0, SEEK_SET) == 0);
    TEST_CHECK(write(fd, "abcdef", 6) == 6);
    TEST_CHECK(ftruncate(fd, 3) == 0);
    TEST_CHECK(fsync(fd) == 0);
    TEST_CHECK(close(fd) == 0);
    TEST_CHECK(strcmp(testFileGet(file), "abc") == 0);

    testTitle("a file can be removed and replaced while open (Posix delete semantics)");

    fd = open(file, O_RDONLY);
    TEST_CHECK(unlink(file) == 0);
    TEST_ERRNO(stat(file, &info), ENOENT);
    testFilePut(file, "new");
    TEST_CHECK(strcmp(testFileGet(file), "new") == 0);
    TEST_CHECK(close(fd) == 0);

    testTitle("rename() replaces the destination");

    const char *const fileNew = testPath("file-new");
    testFilePut(fileNew, "replaced");
    TEST_CHECK(rename(fileNew, file) == 0);
    TEST_CHECK(strcmp(testFileGet(file), "replaced") == 0);
    TEST_ERRNO(stat(fileNew, &info), ENOENT);
    TEST_ERRNO(rename(fileNew, file), ENOENT);
    TEST_ERRNO(rename(file, testPath("missing/file")), ENOENT);

    testTitle("hard link");

    const char *const fileLink = testPath("file-hard");
    TEST_CHECK(link(file, fileLink) == 0);
    TEST_CHECK(strcmp(testFileGet(fileLink), "replaced") == 0);
    TEST_ERRNO(link(file, fileLink), EEXIST);

    testTitle("utime() and stat()");

    const struct utimbuf time = {.actime = 1500000000, .modtime = 1600000000};
    TEST_CHECK(utime(file, &time) == 0);
    TEST_CHECK(stat(file, &info) == 0);
    TEST_CHECK(S_ISREG(info.st_mode) && (info.st_mode & 0777) == 0600 && info.st_size == 8 && info.st_mtime == 1600000000);
    TEST_CHECK(info.st_uid == getuid() && info.st_gid == getgid());

    testTitle("flock() is exclusive between descriptors and does not block reads");

    const int fdLock1 = open(file, O_RDWR);
    const int fdLock2 = open(file, O_RDWR);
    TEST_CHECK(flock(fdLock1, LOCK_EX | LOCK_NB) == 0);
    TEST_ERRNO(flock(fdLock2, LOCK_EX | LOCK_NB), EWOULDBLOCK);
    TEST_CHECK(strcmp(testFileGet(file), "replaced") == 0);
    TEST_CHECK(flock(fdLock1, LOCK_UN) == 0);
    TEST_CHECK(flock(fdLock2, LOCK_EX | LOCK_NB) == 0);
    close(fdLock1);
    close(fdLock2);

    testTitle("open() and unlink() wait for a process that has the file open without sharing (e.g. antivirus)");

    const char *const fileLocked = testPath("locked");
    testFilePut(fileLocked, "locked");

    for (unsigned int lockIdx = 0; lockIdx < 2; lockIdx++)
    {
        const pid_t pidLock = testSpawnLock(fileLocked, 300);
        const ULONGLONG lockBegin = GetTickCount64();

        if (lockIdx == 0)
        {
            TEST_CHECK(strcmp(testFileGet(fileLocked), "locked") == 0);
        }
        else
            TEST_CHECK(unlink(fileLocked) == 0);

        TEST_CHECK(GetTickCount64() - lockBegin >= 150);
        TEST_CHECK(testWait(pidLock) == 0);
    }

    testTitle("UTF-8 names");

    const char *const fileUtf8 = testPath("t\xc3\xa9st-\xc3\xbc.txt");
    testFilePut(fileUtf8, "utf8");
    TEST_CHECK(strcmp(testFileGet(fileUtf8), "utf8") == 0);
    TEST_CHECK(unlink(fileUtf8) == 0);

    testTitle("unlink()");

    TEST_ERRNO(unlink(testPath("missing")), ENOENT);
    TEST_CHECK(unlink(fileLink) == 0);
}

/***********************************************************************************************************************************
Paths, links, and listing
***********************************************************************************************************************************/
static void
testPathLink(void)
{
    struct stat info;
    char buffer[2048];

    testTitle("mkdir() and rmdir()");

    const char *const path = testPath("path");
    TEST_CHECK(mkdir(path, 0700) == 0);
    TEST_ERRNO(mkdir(path, 0700), EEXIST);
    TEST_ERRNO(mkdir(testPath("missing/path"), 0700), ENOENT);
    TEST_CHECK(stat(path, &info) == 0 && S_ISDIR(info.st_mode) && (info.st_mode & 0777) == 0700);
    TEST_ERRNO(unlink(path), EISDIR);

    testFilePut(testPath("path/file"), "in path");
    TEST_ERRNO(rmdir(path), ENOTEMPTY);
    TEST_ERRNO(rmdir(testPath("missing")), ENOENT);

    testTitle("fsync() of a path");

    const int fd = open(path, O_RDONLY);
    TEST_CHECK(fd != -1);
    TEST_CHECK(fsync(fd) == 0);
    TEST_CHECK(close(fd) == 0);

    testTitle("opendir() and readdir()");

    DIR *dir = opendir(path);
    TEST_CHECK(dir != NULL);

    unsigned int entryTotal = 0;
    bool entryFound = false;
    struct dirent *entry;

    while ((entry = readdir(dir)) != NULL)
    {
        entryTotal++;
        entryFound |= strcmp(entry->d_name, "file") == 0;
    }

    TEST_CHECK(closedir(dir) == 0);
    TEST_CHECK(entryTotal == 3 && entryFound);

    snprintf(buffer, sizeof(buffer), "%s/", path);
    dir = opendir(buffer);
    TEST_CHECK(dir != NULL);
    closedir(dir);

    TEST_ERRNO(opendir(testPath("missing")) == NULL ? -1 : 0, ENOENT);
    TEST_ERRNO(opendir(testPath("path/file")) == NULL ? -1 : 0, ENOTDIR);

    testTitle("junction to a path (how PostgreSQL links tablespaces)");

    const char *const junction = testPath("junction");
    TEST_CHECK(symlink(path, junction) == 0);
    TEST_CHECK(lstat(junction, &info) == 0 && S_ISLNK(info.st_mode));
    TEST_CHECK(stat(junction, &info) == 0 && S_ISDIR(info.st_mode));
    TEST_CHECK(strcmp(testFileGet(testPath("junction/file")), "in path") == 0);

    const ssize_t linkSize = readlink(junction, buffer, sizeof(buffer));
    TEST_CHECK(linkSize > 0 && (size_t)linkSize == strlen(path) && strncmp(buffer, path, (size_t)linkSize) == 0);
    TEST_CHECK(readlink(junction, buffer, 4) == 4 && strncmp(buffer, path, 4) == 0);
    TEST_ERRNO(readlink(path, buffer, sizeof(buffer)), EINVAL);
    TEST_ERRNO(symlink(path, junction), EEXIST);

    testTitle("relative junction target is relative to the link");

    const char *const junctionRelative = testPath("junction-relative");
    TEST_CHECK(symlink("path", junctionRelative) == 0);
    TEST_CHECK(strcmp(testFileGet(testPath("junction-relative/file")), "in path") == 0);

    testTitle("junction to a missing path");

    const char *const junctionMissing = testPath("junction-missing");
    TEST_CHECK(symlink(testPath("missing"), junctionMissing) == 0);
    TEST_CHECK(lstat(junctionMissing, &info) == 0 && S_ISLNK(info.st_mode));
    TEST_ERRNO(stat(junctionMissing, &info), ENOENT);

    testTitle("unlink() removes the junction and not the target");

    TEST_CHECK(unlink(junction) == 0);
    TEST_CHECK(unlink(junctionRelative) == 0);
    TEST_CHECK(unlink(junctionMissing) == 0);
    TEST_CHECK(strcmp(testFileGet(testPath("path/file")), "in path") == 0);

    testTitle("symbolic link to a file (requires developer mode or the privilege)");

    const char *const fileLink = testPath("file-link");
    const int fileLinkResult = symlink(testPath("path/file"), fileLink);
    TEST_CHECK(fileLinkResult == 0 || errno == EPERM);

    if (fileLinkResult == 0)
    {
        TEST_CHECK(lstat(fileLink, &info) == 0 && S_ISLNK(info.st_mode));
        TEST_CHECK(strcmp(testFileGet(fileLink), "in path") == 0);
        TEST_CHECK(unlink(fileLink) == 0);
        TEST_CHECK(stat(testPath("path/file"), &info) == 0);
    }
    else
        printf("    skipped: symbolic links are not allowed for this user\n");

    testTitle("long paths");

    char pathLong[2048];
    snprintf(pathLong, sizeof(pathLong), "%s", testLocal.path);

    for (unsigned int pathIdx = 0; pathIdx < 8; pathIdx++)
    {
        const size_t pathLongSize = strlen(pathLong);
        snprintf(pathLong + pathLongSize, sizeof(pathLong) - pathLongSize, "/long-path-component-that-takes-up-space-");
        TEST_CHECK(mkdir(pathLong, 0700) == 0);
    }

    TEST_CHECK(strlen(pathLong) > MAX_PATH);

    char fileLong[2048];
    snprintf(fileLong, sizeof(fileLong), "%s/file", pathLong);
    testFilePut(fileLong, "long");
    TEST_CHECK(strcmp(testFileGet(fileLong), "long") == 0);

    // A long path with .. is normalized before the long path prefix is added
    char fileLongDot[2048];
    snprintf(fileLongDot, sizeof(fileLongDot), "%s/../long-path-component-that-takes-up-space-/file", pathLong);
    TEST_CHECK(strcmp(testFileGet(fileLongDot), "long") == 0);

    testTitle("the root of a UNC share exists (when an administrative share is available)");

    char shareRoot[64];
    snprintf(shareRoot, sizeof(shareRoot), "//localhost/%c$", toupper(path[0]));
    errno = 0;
    const int shareResult = mkdir(shareRoot, 0700);

    if (shareResult == -1 && errno == EEXIST)
        TEST_CHECK(true);
    else
        printf("    skipped: %s is not available (errno %d)\n", shareRoot, errno);

    testTitle("getcwd() and chdir()");

    char cwdOriginal[2048];
    TEST_CHECK(getcwd(cwdOriginal, sizeof(cwdOriginal)) != NULL);

    // A lower case drive letter is returned upper case and separators are /
    snprintf(buffer, sizeof(buffer), "%c%s", tolower(path[0]), path + 1);
    TEST_CHECK(chdir(buffer) == 0);
    TEST_CHECK(getcwd(buffer, sizeof(buffer)) != NULL);
    TEST_CHECK(_stricmp(buffer, path) == 0 && buffer[0] == toupper(path[0]) && strchr(buffer, '\\') == NULL);
    TEST_CHECK(chdir(cwdOriginal) == 0);
    TEST_ERRNO(chdir(testPath("missing")), ENOENT);
}

/***********************************************************************************************************************************
Processes and pipes
***********************************************************************************************************************************/
static void
testProcess(void)
{
    int fdRead, fdWrite, fdError;
    char buffer[4096];

    testTitle("command line quoting");

    const char *const argv[] =
    {
        testLocal.exe, "child", "args", "simple", "with space", "", "quote\"inside", "trailing\\", "slash\\\" quote",
        "a\\\\b", NULL,
    };

    pid_t pid = win32ProcessSpawn(argv, &fdRead, &fdWrite, &fdError);
    TEST_CHECK(pid > 0);
    close(fdWrite);
    testReadAll(fdRead, buffer, sizeof(buffer));
    TEST_CHECK(strcmp(buffer, "[simple]\n[with space]\n[]\n[quote\"inside]\n[trailing\\]\n[slash\\\" quote]\n[a\\\\b]\n") == 0);
    TEST_CHECK(testWait(pid) == 0);
    close(fdRead);
    close(fdError);

    testTitle("pipes in both directions with large data");

    pid = testSpawn(&fdRead, &fdWrite, &fdError, "echo", NULL);
    TEST_CHECK(pid > 0);

    const size_t dataSize = 1024 * 1024;
    unsigned char *const data = malloc(dataSize);

    for (size_t dataIdx = 0; dataIdx < dataSize; dataIdx++)
        data[dataIdx] = (unsigned char)(dataIdx * 7);

    size_t writeTotal = 0;
    size_t readTotal = 0;
    bool match = true;

    while (readTotal < dataSize)
    {
        // Write in chunks and read back what is ready so neither pipe fills
        if (writeTotal < dataSize)
        {
            const size_t size = dataSize - writeTotal < 32768 ? dataSize - writeTotal : 32768;
            TEST_CHECK(write(fdWrite, data + writeTotal, size) == (ssize_t)size);
            writeTotal += size;
        }

        while (readTotal < writeTotal && fdReady(fdRead, true, false, 1000))
        {
            const ssize_t actual = read(fdRead, buffer, sizeof(buffer));

            if (actual <= 0)
                break;

            match &= memcmp(buffer, data + readTotal, (size_t)actual) == 0;
            readTotal += (size_t)actual;
        }
    }

    TEST_CHECK(readTotal == dataSize && match);
    free(data);

    testTitle("eof when the child exits");

    close(fdWrite);
    TEST_CHECK(fdReady(fdRead, true, false, 5000));
    TEST_CHECK(read(fdRead, buffer, sizeof(buffer)) == 0);
    TEST_CHECK(testWait(pid) == 0);
    close(fdRead);
    close(fdError);

    testTitle("read times out and the pending read is canceled on close");

    pid = testSpawn(&fdRead, &fdWrite, &fdError, "sleep", "1000");
    const ULONGLONG timeBegin = GetTickCount64();
    TEST_CHECK(!fdReady(fdRead, true, false, 200));
    TEST_CHECK(GetTickCount64() - timeBegin >= 190);
    TEST_CHECK(close(fdRead) == 0);
    TEST_CHECK(testWait(pid) == 0);
    close(fdWrite);
    close(fdError);

    testTitle("exit code, stderr, and waitpid() with WNOHANG");

    pid = testSpawn(&fdRead, &fdWrite, &fdError, "stderr", "error message");
    TEST_CHECK(testWait(pid) == 3);
    testReadAll(fdError, buffer, sizeof(buffer));
    TEST_CHECK(strcmp(buffer, "error message") == 0);
    close(fdRead);
    close(fdWrite);
    close(fdError);

    pid = testSpawn(&fdRead, &fdWrite, &fdError, "sleep", "500");
    TEST_CHECK(waitpid(pid, NULL, WNOHANG) == 0);
    TEST_CHECK(testWait(pid) == 0);
    TEST_ERRNO(waitpid(pid, NULL, WNOHANG), ECHILD);
    close(fdRead);
    close(fdWrite);
    close(fdError);

    testTitle("wait for any of more pipes than WaitForMultipleObjects() supports");

    const unsigned int childTotal = 70;
    int fdReadList[70], fdWriteList[70], fdErrorList[70];
    pid_t pidList[70];
    bool readyList[70];

    for (unsigned int childIdx = 0; childIdx < childTotal; childIdx++)
    {
        pidList[childIdx] = testSpawn(&fdReadList[childIdx], &fdWriteList[childIdx], &fdErrorList[childIdx], "echo", NULL);
        TEST_CHECK(pidList[childIdx] > 0);
    }

    TEST_CHECK(fdReadyAny(fdReadList, readyList, childTotal, 100) == 0);
    TEST_CHECK(write(fdWriteList[67], "x", 1) == 1);
    TEST_CHECK(fdReadyAny(fdReadList, readyList, childTotal, 5000) == 1);
    TEST_CHECK(readyList[67] && !readyList[0] && !readyList[69]);
    TEST_CHECK(read(fdReadList[67], buffer, sizeof(buffer)) == 1 && buffer[0] == 'x');

    for (unsigned int childIdx = 0; childIdx < childTotal; childIdx++)
    {
        close(fdWriteList[childIdx]);
        TEST_CHECK(testWait(pidList[childIdx]) == 0);
        close(fdReadList[childIdx]);
        close(fdErrorList[childIdx]);
    }

    testTitle("kill() terminates like SIGTERM on Posix");

    pid = testSpawn(&fdRead, &fdWrite, &fdError, "wait", NULL);
    Sleep(200);
    TEST_CHECK(kill(pid, 0) == 0);
    TEST_CHECK(kill(pid, SIGTERM) == 0);
    TEST_CHECK(testWait(pid) == errorTypeCode(&TermError));
    testReadAll(fdError, buffer, sizeof(buffer));
    TEST_CHECK(strstr(buffer, "terminated on signal [SIGTERM]") != NULL);
    TEST_ERRNO(kill(pid, 0), ESRCH);
    close(fdRead);
    close(fdWrite);
    close(fdError);

    testTitle("child processes end with their parent");

    pid = testSpawn(&fdRead, &fdWrite, &fdError, "spawn-wait", NULL);
    testReadAll(fdRead, buffer, sizeof(buffer));
    TEST_CHECK(testWait(pid) == 0);

    const pid_t pidGrandchild = (pid_t)atoi(buffer);
    TEST_CHECK(pidGrandchild > 0);
    Sleep(500);
    TEST_ERRNO(kill(pidGrandchild, 0), ESRCH);
    close(fdRead);
    close(fdWrite);
    close(fdError);

    testTitle("detached process");

    const char *const fileTouch = testPath("touch");
    const char *const argvDetached[] = {testLocal.exe, "child", "touch", fileTouch, NULL};
    win32ProcessSpawnDetached(argvDetached);

    struct stat info;
    const ULONGLONG timeEnd = GetTickCount64() + 10000;

    while (stat(fileTouch, &info) == -1 && GetTickCount64() < timeEnd)
        Sleep(50);

    TEST_CHECK(stat(fileTouch, &info) == 0);

    testTitle("missing executable");

    const char *const argvMissing[] = {"pgbackrest-missing-executable", NULL};
    TEST_ERRNO(win32ProcessSpawn(argvMissing, &fdRead, &fdWrite, &fdError), ENOENT);

    testTitle("process priority");

    TEST_CHECK(setpriority(PRIO_PROCESS, getpid(), 10) == 0);
    TEST_CHECK(GetPriorityClass(GetCurrentProcess()) == BELOW_NORMAL_PRIORITY_CLASS);
    TEST_CHECK(setpriority(PRIO_PROCESS, getpid(), 0) == 0);

    testTitle("C runtime errors are returned rather than ending the process");

    TEST_ERRNO(close(9999), EBADF);

    testTitle("high resolution sleep");

    const ULONGLONG sleepBegin = GetTickCount64();

    for (unsigned int sleepIdx = 0; sleepIdx < 20; sleepIdx++)
    {
        const struct timespec delay = {.tv_nsec = 1000000};
        nanosleep(&delay, NULL);
    }

    // Sleep() would take about 320ms
    TEST_CHECK(GetTickCount64() - sleepBegin < 200);
}

/***********************************************************************************************************************************
Sockets
***********************************************************************************************************************************/
// Create a listening socket on a free local port
static int
testListen(unsigned short *const port)
{
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int addressSize = sizeof(address);

    TEST_CHECK(fd != -1);
    TEST_CHECK(bind(fd, (struct sockaddr *)&address, sizeof(address)) == 0);
    TEST_CHECK(listen(fd, 10) == 0);
    TEST_CHECK(getsockname((SOCKET)fd, (struct sockaddr *)&address, &addressSize) == 0);
    *port = ntohs(address.sin_port);

    return fd;
}

// Connect without blocking and wait for the connection
static int
testConnect(const unsigned short port, int *const errNo)
{
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK), .sin_port = htons(port)};

    TEST_CHECK(fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) == 0);
    TEST_ERRNO(connect(fd, (struct sockaddr *)&address, sizeof(address)), EINPROGRESS);
    TEST_CHECK(sckReady(fd, false, true, 5000));

    socklen_t errNoSize = sizeof(*errNo);
    TEST_CHECK(getsockopt(fd, SOL_SOCKET, SO_ERROR, errNo, &errNoSize) == 0);

    return fd;
}

static void
testSocket(void)
{
    unsigned short port;
    int errNo;

    testTitle("connect, accept, and I/O drivers");

    const int fdListen = testListen(&port);
    const int fdClient = testConnect(port, &errNo);
    TEST_CHECK(errNo == 0);

    unsigned int addressSize = sizeof(struct sockaddr_in);
    struct sockaddr_in address;
    const int fdServer = accept(fdListen, (struct sockaddr *)&address, &addressSize);
    TEST_CHECK(fdServer != -1);

    TRY_BEGIN()
    {
        IoWrite *const write = sckWriteNewOpen(STRDEF("client"), fdClient, 1000);
        IoRead *const read = sckReadNewOpen(STRDEF("server"), fdServer, 1000);

        ioWrite(write, BUFSTRDEF("message"));
        ioWriteFlush(write);

        Buffer *const buffer = bufNew(7);
        ioRead(read, buffer);
        TEST_CHECK(bufEq(buffer, BUFSTRDEF("message")));

        // A read with no data times out
        bool timeout = false;

        TRY_BEGIN()
        {
            bufUsedZero(buffer);
            ioRead(read, buffer);
        }
        CATCH(FileReadError)
        {
            timeout = strstr(errorMessage(), "timeout") != NULL;
        }
        TRY_END();

        TEST_CHECK(timeout);
    }
    CATCH_ANY()
    {
        fprintf(stderr, "    unexpected error: %s\n", errorMessage());
        TEST_CHECK(false);
    }
    TRY_END();

    TEST_CHECK(sckClose(fdServer) == 0);
    TEST_CHECK(sckClose(fdClient) == 0);

    testTitle("server passes a connection to a new process");

    const int fdConnect = testConnect(port, &errNo);
    const int fdAccept = accept(fdListen, (struct sockaddr *)&address, &addressSize);
    const char *const argvServer[] = {testLocal.exe, "child", "server", NULL};
    const pid_t pid = win32ServerSpawn(argvServer, fdAccept);
    TEST_CHECK(pid > 0);
    TEST_CHECK(sckClose(fdAccept) == 0);

    char buffer[16] = {0};
    TEST_CHECK(send((SOCKET)fdConnect, "hello", 5, 0) == 5);
    TEST_CHECK(sckReady(fdConnect, true, false, 5000));
    TEST_CHECK(recv((SOCKET)fdConnect, buffer, sizeof(buffer), 0) == 5 && strcmp(buffer, "hello") == 0);
    TEST_CHECK(sckClose(fdConnect) == 0);
    TEST_CHECK(sckClose(fdListen) == 0);

    // The process is not tracked by waitpid() so wait for it to exit
    const ULONGLONG timeEnd = GetTickCount64() + 5000;

    while (kill(pid, 0) == 0 && GetTickCount64() < timeEnd)
        Sleep(50);

    TEST_ERRNO(kill(pid, 0), ESRCH);

    testTitle("socket options, address in use, and write timeout");

    unsigned short portTimeout;
    const int fdListenTimeout = testListen(&portTimeout);
    const int fdClientTimeout = testConnect(portTimeout, &errNo);
    const int fdServerTimeout = accept(fdListenTimeout, (struct sockaddr *)&address, &addressSize);

    TRY_BEGIN()
    {
        sckInit(false, true, 3, 30, 10);
        sckOptionSet(fdClientTimeout);

        // Binding to a port in use fails
        const int fdInUse = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in addressInUse =
        {
            .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK), .sin_port = htons(portTimeout),
        };
        TEST_ERRNO(bind(fdInUse, (struct sockaddr *)&addressInUse, sizeof(addressInUse)), EADDRINUSE);
        sckClose(fdInUse);

        // Writes time out when the other side does not read
        IoWrite *const write = sckWriteNewOpen(STRDEF("timeout"), fdClientTimeout, 200);
        TEST_CHECK(ioWriteFd(write) == fdClientTimeout);

        Buffer *const buffer = bufNew(1024 * 1024);
        memset(bufPtr(buffer), 'X', bufSize(buffer));
        bufUsedSet(buffer, bufSize(buffer));

        bool timeout = false;

        TRY_BEGIN()
        {
            for (unsigned int writeIdx = 0; writeIdx < 256; writeIdx++)
                ioWrite(write, buffer);
        }
        CATCH(FileWriteError)
        {
            timeout = strstr(errorMessage(), "timeout") != NULL;
        }
        TRY_END();

        TEST_CHECK(timeout);
    }
    CATCH_ANY()
    {
        fprintf(stderr, "    unexpected error: %s\n", errorMessage());
        TEST_CHECK(false);
    }
    TRY_END();

    sckClose(fdServerTimeout);
    sckClose(fdClientTimeout);
    sckClose(fdListenTimeout);

    testTitle("connection refused");

    const int fdRefused = testConnect(port, &errNo);
    TEST_CHECK(errNo == ECONNREFUSED);
    TEST_CHECK(sckClose(fdRefused) == 0);
}

/***********************************************************************************************************************************
Main
***********************************************************************************************************************************/
int
main(const int argc, const char *argv[])
{
    testLocal.exe = argv[0];

    if (argc >= 3 && strcmp(argv[1], "child") == 0)
        return testChild(argc, argv);

    // Create the test path
    if (argc >= 2)
        snprintf(testLocal.path, sizeof(testLocal.path), "%s", argv[1]);
    else
    {
        char temp[MAX_PATH];
        GetTempPathA(sizeof(temp), temp);
        snprintf(testLocal.path, sizeof(testLocal.path), "%spgbackrest-test-win32-%lu", temp, GetCurrentProcessId());
    }

    for (char *pathChar = testLocal.path; *pathChar != '\0'; pathChar++)
    {
        if (*pathChar == '\\')
            *pathChar = '/';
    }

    if (testLocal.path[strlen(testLocal.path) - 1] == '/')
        testLocal.path[strlen(testLocal.path) - 1] = '\0';

    testRemove(testLocal.path);

    if (mkdir(testLocal.path, 0700) == -1)
    {
        fprintf(stderr, "unable to create test path '%s': %s\n", testLocal.path, strerror(errno));
        return 1;
    }

    printf("Windows port unit test in %s\n", testLocal.path);

    testError();
    testFile();
    testPathLink();
    testProcess();
    testSocket();

    testRemove(testLocal.path);

    printf("%s: %u checks, %u failed\n", testLocal.failed == 0 ? "PASSED" : "FAILED", testLocal.total, testLocal.failed);

    return testLocal.failed == 0 ? 0 : 1;
}
