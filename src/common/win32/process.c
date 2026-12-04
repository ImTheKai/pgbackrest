/***********************************************************************************************************************************
Windows Processes and Pipes

Windows has no fork() so child processes are started with CreateProcess(). Only the handles intended for the child are inherited
(PROC_THREAD_ATTRIBUTE_HANDLE_LIST) so, for example, lock files held by the parent are never held open by a child.

The pipe used to read from a child supports waiting with a timeout, which anonymous pipes do not. It is a uniquely named pipe whose
parent end uses overlapped I/O while the child end is an ordinary synchronous handle. All overlapped reads share one manual-reset
event, so any number of pipes can be waited on together without the 64 handle limit of WaitForMultipleObjects(). The process is
single-threaded so a single waiter is guaranteed and completion is always determined from the OVERLAPPED structure, which means the
event is only a wake-up signal and resetting it cannot lose a completion.
***********************************************************************************************************************************/
#include <build.h>

#include <limits.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/wait.h>

#include "common/debug.h"
#include "common/win32/common.h"

#include <sddl.h>

/***********************************************************************************************************************************
Initialize the C runtime and Winsock for pgBackRest. This runs before main().
***********************************************************************************************************************************/
// C runtime functions terminate the process on invalid parameters by default, e.g. a bad file descriptor, rather than returning an
// error like Posix
static void
win32InvalidParameter(
    const wchar_t *const expression, const wchar_t *const function, const wchar_t *const file, const unsigned int line,
    const uintptr_t reserved)
{
    (void)expression;
    (void)function;
    (void)file;
    (void)line;
    (void)reserved;
}

/***********************************************************************************************************************************
Termination

Windows has no signals. A process is asked to terminate by Ctrl+C or closing its console, or by stop --force (kill() below), which
sets an event named for the process. The process then reports the termination like pgBackRest does on Posix and exits with the same
code. The cleanup that Posix runs in the signal handler is not needed: the OS releases locks when the process ends and child
processes end with it (see win32Job()). Running pgBackRest code here would not be safe since it is not on the main thread.
***********************************************************************************************************************************/
static noreturn void
win32Terminate(const int signal)
{
    static volatile LONG terminating = 0;

    // Only one thread reports the termination
    if (InterlockedExchange(&terminating, 1) != 0)
    {
        while (true)
            Sleep(INFINITE);
    }

    char message[64];
    const int messageSize = snprintf(
        message, sizeof(message), "ERROR: [%03d]: terminated on signal [%s]\n", errorTypeCode(&TermError),
        signal == SIGINT ? "SIGINT" : "SIGTERM");
    const HANDLE error = GetStdHandle(STD_ERROR_HANDLE);
    DWORD written;

    if (error != NULL && error != INVALID_HANDLE_VALUE)
        WriteFile(error, message, (DWORD)messageSize, &written, NULL);

    while (true)
        TerminateProcess(GetCurrentProcess(), (UINT)errorTypeCode(&TermError));
}

static BOOL WINAPI
win32TerminateConsole(const DWORD type)
{
    win32Terminate(type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT ? SIGINT : SIGTERM);
}

static DWORD WINAPI
win32TerminateWait(void *const event)
{
    WaitForSingleObject(event, INFINITE);
    win32Terminate(SIGTERM);
}

// Name of the termination event for a process. A global name is visible across sessions, e.g. to a service, but creating one
// requires a privilege that services and administrators have, so a session local name is the fallback.
static void
win32TerminateName(wchar_t *const name, const size_t nameSize, const DWORD pid, const bool global)
{
    _snwprintf(name, nameSize, L"%ls\\pgbackrest-terminate-%lu", global ? L"Global" : L"Local", pid);
}

static void
win32TerminateInit(void)
{
    // SYSTEM, administrators, and the owner of the process may terminate it
    PSECURITY_DESCRIPTOR descriptor = NULL;

    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;OW)", SDDL_REVISION_1, &descriptor, NULL))
    {
        return;
    }

    SECURITY_ATTRIBUTES security = {.nLength = sizeof(SECURITY_ATTRIBUTES), .lpSecurityDescriptor = descriptor};
    wchar_t name[64];
    HANDLE event = NULL;

    for (unsigned int nameIdx = 0; nameIdx < 2 && event == NULL; nameIdx++)
    {
        win32TerminateName(name, sizeof(name) / sizeof(wchar_t), GetCurrentProcessId(), nameIdx == 0);
        event = CreateEventW(&security, TRUE, FALSE, name);
    }

    LocalFree(descriptor);

    if (event != NULL)
    {
        const HANDLE thread = CreateThread(NULL, 64 * 1024, win32TerminateWait, event, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);

        if (thread != NULL)
            CloseHandle(thread);
    }

    SetConsoleCtrlHandler(win32TerminateConsole, TRUE);
}

/***********************************************************************************************************************************
Child processes are in a job that ends them when this process ends, the same way that pipes to them close
***********************************************************************************************************************************/
static HANDLE
win32Job(void)
{
    static HANDLE job = NULL;

    if (job == NULL)
    {
        job = CreateJobObjectW(NULL, NULL);

        if (job != NULL)
        {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit = {.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE};
            SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limit, sizeof(limit));
        }
    }

    return job;
}

/**********************************************************************************************************************************/
__attribute__((constructor)) static void
win32Init(void)
{
    _set_invalid_parameter_handler(win32InvalidParameter);

    // Never show error dialogs, e.g. when a removable drive is not ready, since there may be no one to dismiss them
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);

    // All I/O is binary, including the protocol on stdin/stdout
    _set_fmode(_O_BINARY);
    _setmode(STDIN_FILENO, _O_BINARY);
    _setmode(STDOUT_FILENO, _O_BINARY);
    _setmode(STDERR_FILENO, _O_BINARY);

    WSADATA wsaData;
    WSAStartup(MAKEWORD(2, 2), &wsaData);

    win32TerminateInit();
}

/***********************************************************************************************************************************
Build a command line from an argument list using the quoting rules of CommandLineToArgvW() and the C runtime
***********************************************************************************************************************************/
static wchar_t *
win32CommandLine(const char *const *const argv)
{
    size_t size = 1;

    for (unsigned int argIdx = 0; argv[argIdx] != NULL; argIdx++)
        size += strlen(argv[argIdx]) * 2 + 3;

    char *const commandLine = malloc(size);

    if (commandLine == NULL)
    {
        errno = ENOMEM;
        return NULL;
    }

    char *commandLineEnd = commandLine;

    for (unsigned int argIdx = 0; argv[argIdx] != NULL; argIdx++)
    {
        const char *arg = argv[argIdx];

        if (argIdx != 0)
            *commandLineEnd++ = ' ';

        // Quote only when required so simple command lines remain readable
        if (*arg != '\0' && strpbrk(arg, " \t\n\v\"") == NULL)
        {
            memcpy(commandLineEnd, arg, strlen(arg));
            commandLineEnd += strlen(arg);
            continue;
        }

        *commandLineEnd++ = '"';

        while (true)
        {
            // Backslashes are literal unless they precede a quote, in which case they must be escaped
            size_t backslashTotal = 0;

            while (*arg == '\\')
            {
                arg++;
                backslashTotal++;
            }

            if (*arg == '\0')
            {
                memset(commandLineEnd, '\\', backslashTotal * 2);
                commandLineEnd += backslashTotal * 2;
                break;
            }

            if (*arg == '"')
            {
                memset(commandLineEnd, '\\', backslashTotal * 2 + 1);
                commandLineEnd += backslashTotal * 2 + 1;
            }
            else
            {
                memset(commandLineEnd, '\\', backslashTotal);
                commandLineEnd += backslashTotal;
            }

            *commandLineEnd++ = *arg++;
        }

        *commandLineEnd++ = '"';
    }

    *commandLineEnd = '\0';

    // Convert to UTF-16
    wchar_t *result = NULL;
    const int resultSize = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, commandLine, -1, NULL, 0);

    if (resultSize == 0)
        win32Error();
    else if ((result = malloc((size_t)resultSize * sizeof(wchar_t))) == NULL)
        errno = ENOMEM;
    else
        MultiByteToWideChar(CP_UTF8, 0, commandLine, -1, result, resultSize);

    free(commandLine);

    return result;
}

/***********************************************************************************************************************************
Create a process that inherits only the handles in the list (the list may be empty)
***********************************************************************************************************************************/
static bool
win32ProcessCreate(
    const char *const *const argv, HANDLE *const handleList, const DWORD handleTotal, const DWORD flags,
    const wchar_t *const path, PROCESS_INFORMATION *const processInfo)
{
    wchar_t *const commandLine = win32CommandLine(argv);

    if (commandLine == NULL)
        return false;

    STARTUPINFOEXW startupInfo = {.StartupInfo = {.cb = sizeof(STARTUPINFOEXW)}};
    SIZE_T attributeSize = 0;
    bool result = false;

    InitializeProcThreadAttributeList(NULL, 1, 0, &attributeSize);
    startupInfo.lpAttributeList = malloc(attributeSize);

    if (startupInfo.lpAttributeList == NULL)
        errno = ENOMEM;
    else if (
        !InitializeProcThreadAttributeList(startupInfo.lpAttributeList, 1, 0, &attributeSize) ||
        !UpdateProcThreadAttribute(
            startupInfo.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handleList, handleTotal * sizeof(HANDLE), NULL,
            NULL))
    {
        win32Error();
    }
    else
    {
        // The first three handles are stdin, stdout, and stderr
        startupInfo.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startupInfo.StartupInfo.hStdInput = handleList[0];
        startupInfo.StartupInfo.hStdOutput = handleList[1];
        startupInfo.StartupInfo.hStdError = handleList[2];

        result = CreateProcessW(
            NULL, commandLine, NULL, NULL, TRUE, flags | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT, NULL, path,
            &startupInfo.StartupInfo, processInfo);

        if (!result)
            win32Error();

        DeleteProcThreadAttributeList(startupInfo.lpAttributeList);
    }

    free(startupInfo.lpAttributeList);
    free(commandLine);

    return result;
}

/***********************************************************************************************************************************
Child processes that have not been waited for, so waitpid() can find the process handle
***********************************************************************************************************************************/
static struct Win32ProcessLocal
{
    struct
    {
        pid_t pid;                                                  // Process id
        HANDLE handle;                                              // Process handle
    } *list;

    unsigned int total;                                             // Total processes in list
    unsigned int size;                                              // Size of list
} win32ProcessLocal;

/***********************************************************************************************************************************
Pipes read with overlapped I/O
***********************************************************************************************************************************/
#define WIN32_PIPE_BUFFER_SIZE                                      (256 * 1024)

typedef struct Win32Pipe
{
    int fd;                                                         // C runtime descriptor
    HANDLE handle;                                                  // Pipe handle
    OVERLAPPED overlapped;                                          // State of the read in progress
    bool pending;                                                   // Is a read in progress?
    DWORD error;                                                    // Error (ERROR_BROKEN_PIPE when the other end is closed)
    DWORD size;                                                     // Bytes in the buffer
    DWORD offset;                                                   // Bytes already returned from the buffer
    unsigned char buffer[WIN32_PIPE_BUFFER_SIZE];                   // Data read from the pipe
} Win32Pipe;

static struct Win32PipeLocal
{
    Win32Pipe **list;                                               // Pipes
    unsigned int total;                                             // Total pipes in list
    unsigned int size;                                              // Size of list
    HANDLE event;                                                   // Event signaled when any read completes
    unsigned int sequence;                                          // Sequence to make pipe names unique
} win32PipeLocal;

// Find the pipe for a descriptor. Returns NULL when the descriptor is not a pipe read with overlapped I/O.
static Win32Pipe *
win32PipeFind(const int fd)
{
    for (unsigned int pipeIdx = 0; pipeIdx < win32PipeLocal.total; pipeIdx++)
    {
        if (win32PipeLocal.list[pipeIdx]->fd == fd)
            return win32PipeLocal.list[pipeIdx];
    }

    return NULL;
}

// Is data (or the end of the data) available to be returned?
static bool
win32PipeReady(const Win32Pipe *const pipe)
{
    return pipe->offset < pipe->size || pipe->error != ERROR_SUCCESS;
}

// Start a read when there is no data and no read in progress. The read may complete immediately.
static void
win32PipeReadBegin(Win32Pipe *const pipe)
{
    while (!pipe->pending && !win32PipeReady(pipe))
    {
        pipe->overlapped = (OVERLAPPED){.hEvent = win32PipeLocal.event};

        if (ReadFile(pipe->handle, pipe->buffer, WIN32_PIPE_BUFFER_SIZE, &pipe->size, &pipe->overlapped))
            pipe->offset = 0;
        else if (GetLastError() == ERROR_IO_PENDING)
            pipe->pending = true;
        else
            pipe->error = GetLastError();
    }
}

// Check if the read in progress has completed without waiting
static void
win32PipeReadEnd(Win32Pipe *const pipe)
{
    if (pipe->pending && HasOverlappedIoCompleted(&pipe->overlapped))
    {
        pipe->pending = false;
        pipe->offset = 0;

        if (!GetOverlappedResult(pipe->handle, &pipe->overlapped, &pipe->size, FALSE))
        {
            pipe->size = 0;
            pipe->error = GetLastError();
        }

        // A zero-length read (from a zero-length write) has no data so start another read
        win32PipeReadBegin(pipe);
    }
}

// Wait for at least one pipe to be ready or timeout. Returns the number of pipes ready.
static unsigned int
win32PipeWait(Win32Pipe *const *const pipeList, bool *const readyList, const unsigned int pipeTotal, const uint64_t timeout)
{
    // Saturate the end time so a timeout of UINT64_MAX waits indefinitely
    const ULONGLONG timeBegin = GetTickCount64();
    const ULONGLONG timeEnd = timeout > UINT64_MAX - timeBegin ? UINT64_MAX : timeBegin + timeout;
    unsigned int result = 0;

    while (true)
    {
        for (unsigned int pipeIdx = 0; pipeIdx < pipeTotal; pipeIdx++)
        {
            win32PipeReadBegin(pipeList[pipeIdx]);
            win32PipeReadEnd(pipeList[pipeIdx]);
        }

        // Reset the event before the final check so a completion that happens after the check will end the wait
        ResetEvent(win32PipeLocal.event);

        for (unsigned int pipeIdx = 0; pipeIdx < pipeTotal; pipeIdx++)
        {
            win32PipeReadEnd(pipeList[pipeIdx]);
            readyList[pipeIdx] = win32PipeReady(pipeList[pipeIdx]);

            if (readyList[pipeIdx])
                result++;
        }

        const ULONGLONG timeCurrent = GetTickCount64();

        if (result > 0 || timeCurrent >= timeEnd)
            break;

        const ULONGLONG timeRemaining = timeEnd - timeCurrent;
        WaitForSingleObject(win32PipeLocal.event, timeRemaining >= INFINITE ? INFINITE - 1 : (DWORD)timeRemaining);
    }

    return result;
}

/***********************************************************************************************************************************
Create the pipes for a child. The child handles are inheritable and the parent handles are not.
***********************************************************************************************************************************/
static bool
win32PipeCreate(HANDLE *const parent, HANDLE *const child, const bool parentRead, const bool overlapped)
{
    SECURITY_ATTRIBUTES inherit = {.nLength = sizeof(SECURITY_ATTRIBUTES), .bInheritHandle = TRUE};

    if (!overlapped)
    {
        HANDLE pipeRead;
        HANDLE pipeWrite;

        if (!CreatePipe(&pipeRead, &pipeWrite, &inherit, WIN32_PIPE_BUFFER_SIZE))
            return false;

        *parent = parentRead ? pipeRead : pipeWrite;
        *child = parentRead ? pipeWrite : pipeRead;

        return SetHandleInformation(*parent, HANDLE_FLAG_INHERIT, 0);
    }

    // Overlapped I/O requires a named pipe. The name is unique and FILE_FLAG_FIRST_PIPE_INSTANCE ensures that another process
    // cannot have created it first.
    wchar_t name[128];
    _snwprintf(
        name, sizeof(name) / sizeof(wchar_t), L"\\\\.\\pipe\\pgbackrest-%lu-%u-%llu", GetCurrentProcessId(),
        win32PipeLocal.sequence++, (unsigned long long)GetTickCount64());

    *parent = CreateNamedPipeW(
        name, (parentRead ? PIPE_ACCESS_INBOUND : PIPE_ACCESS_OUTBOUND) | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, WIN32_PIPE_BUFFER_SIZE,
        WIN32_PIPE_BUFFER_SIZE, 0, NULL);

    if (*parent == INVALID_HANDLE_VALUE)
        return false;

    *child = CreateFileW(name, parentRead ? GENERIC_WRITE : GENERIC_READ, 0, &inherit, OPEN_EXISTING, 0, NULL);

    if (*child == INVALID_HANDLE_VALUE)
    {
        const DWORD error = GetLastError();
        CloseHandle(*parent);
        SetLastError(error);

        return false;
    }

    return true;
}

/**********************************************************************************************************************************/
FN_EXTERN pid_t
win32ProcessSpawn(const char *const *const argv, int *const fdRead, int *const fdWrite, int *const fdError)
{
    // Pipes are stdin (written by parent), stdout (read by parent with timeouts), and stderr (read by parent after exit)
    HANDLE parent[3] = {INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE};
    HANDLE child[3] = {INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE};
    Win32Pipe *pipe = calloc(1, sizeof(Win32Pipe));
    PROCESS_INFORMATION processInfo;
    pid_t result = -1;

    // The event is created on first use and shared by all pipes
    if (win32PipeLocal.event == NULL)
        win32PipeLocal.event = CreateEventW(NULL, TRUE, FALSE, NULL);

    // Make room to track the pipe and the process
    if (win32PipeLocal.total == win32PipeLocal.size)
    {
        void *const list = realloc(win32PipeLocal.list, (win32PipeLocal.size + 16) * sizeof(Win32Pipe *));

        if (list != NULL)
        {
            win32PipeLocal.list = list;
            win32PipeLocal.size += 16;
        }
    }

    if (win32ProcessLocal.total == win32ProcessLocal.size)
    {
        void *const list = realloc(win32ProcessLocal.list, (win32ProcessLocal.size + 16) * sizeof(*win32ProcessLocal.list));

        if (list != NULL)
        {
            win32ProcessLocal.list = list;
            win32ProcessLocal.size += 16;
        }
    }

    if (pipe == NULL || win32PipeLocal.event == NULL || win32PipeLocal.total == win32PipeLocal.size ||
        win32ProcessLocal.total == win32ProcessLocal.size)
    {
        errno = ENOMEM;
    }
    else if (
        !win32PipeCreate(&parent[0], &child[0], false, false) || !win32PipeCreate(&parent[1], &child[1], true, true) ||
        !win32PipeCreate(&parent[2], &child[2], true, false))
    {
        win32Error();
    }
    else
    {
        // Convert the parent handles to descriptors, which then own the handles
        const int fd[3] =
        {
            _open_osfhandle((intptr_t)parent[0], 0),
            _open_osfhandle((intptr_t)parent[1], _O_RDONLY),
            _open_osfhandle((intptr_t)parent[2], _O_RDONLY),
        };

        for (unsigned int pipeIdx = 0; pipeIdx < 3; pipeIdx++)
        {
            if (fd[pipeIdx] != -1)
                parent[pipeIdx] = INVALID_HANDLE_VALUE;
        }

        // The child is never given a console window, which would otherwise be created when the parent is a service
        if (fd[0] == -1 || fd[1] == -1 || fd[2] == -1)
            errno = EMFILE;
        else if (win32ProcessCreate(argv, child, 3, CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, &processInfo))
        {
            AssignProcessToJobObject(win32Job(), processInfo.hProcess);
            ResumeThread(processInfo.hThread);
            CloseHandle(processInfo.hThread);

            pipe->fd = fd[1];
            pipe->handle = (HANDLE)_get_osfhandle(fd[1]);
            win32PipeLocal.list[win32PipeLocal.total++] = pipe;
            pipe = NULL;

            win32ProcessLocal.list[win32ProcessLocal.total].pid = (pid_t)processInfo.dwProcessId;
            win32ProcessLocal.list[win32ProcessLocal.total++].handle = processInfo.hProcess;

            *fdWrite = fd[0];
            *fdRead = fd[1];
            *fdError = fd[2];
            result = (pid_t)processInfo.dwProcessId;
        }

        // Close descriptors on error
        if (result == -1)
        {
            const int errNo = errno;

            for (unsigned int pipeIdx = 0; pipeIdx < 3; pipeIdx++)
            {
                if (fd[pipeIdx] != -1)
                    _close(fd[pipeIdx]);
            }

            errno = errNo;
        }
    }

    // Close handles that the parent no longer needs
    const int errNo = errno;

    for (unsigned int pipeIdx = 0; pipeIdx < 3; pipeIdx++)
    {
        if (parent[pipeIdx] != INVALID_HANDLE_VALUE)
            CloseHandle(parent[pipeIdx]);

        if (child[pipeIdx] != INVALID_HANDLE_VALUE)
            CloseHandle(child[pipeIdx]);
    }

    free(pipe);
    errno = errNo;

    return result;
}

/**********************************************************************************************************************************/
FN_EXTERN void
win32ProcessSpawnDetached(const char *const *const argv)
{
    // The process is not attached to this process' console or job (when allowed), and its working directory is the system path so
    // it does not prevent the current working directory from being removed
    wchar_t path[MAX_PATH];
    SECURITY_ATTRIBUTES inherit = {.nLength = sizeof(SECURITY_ATTRIBUTES), .bInheritHandle = TRUE};
    HANDLE null = CreateFileW(
        L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, NULL);
    HANDLE handleList[3] = {null, null, null};
    PROCESS_INFORMATION processInfo;

    if (null == INVALID_HANDLE_VALUE || GetSystemDirectoryW(path, MAX_PATH) == 0)
        THROW_SYS_ERROR(ExecuteError, "unable to prepare asynchronous process");

    // Only the first handle in the list needs to be passed since they are all the same
    bool result = win32ProcessCreate(
        argv, handleList, 1, DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_BREAKAWAY_FROM_JOB, path, &processInfo);

    if (!result && GetLastError() == ERROR_ACCESS_DENIED)
        result = win32ProcessCreate(argv, handleList, 1, DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, path, &processInfo);

    const int errNo = errno;
    CloseHandle(null);

    if (!result)
    {
        errno = errNo;
        THROW_SYS_ERROR_FMT(ExecuteError, "unable to execute asynchronous '%s'", argv[0]);
    }

    CloseHandle(processInfo.hThread);
    CloseHandle(processInfo.hProcess);
}

/***********************************************************************************************************************************
Server connections. Windows has no fork() so the server starts a process for each connection and passes the socket to it. The
socket is duplicated for the process and the information it needs to use the socket is written to its stdin.
***********************************************************************************************************************************/
#define WIN32_SERVER_SOCKET_ENV                                     L"PGBR_SERVER_SOCKET"

FN_EXTERN pid_t
win32ServerSpawn(const char *const *const argv, const int fd)
{
    HANDLE parent = INVALID_HANDLE_VALUE;
    HANDLE child[3] = {INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE};
    SECURITY_ATTRIBUTES inherit = {.nLength = sizeof(SECURITY_ATTRIBUTES), .bInheritHandle = TRUE};
    PROCESS_INFORMATION processInfo;
    pid_t result = -1;

    // The process logs to the log file so stdout and stderr are not needed
    child[1] = child[2] = CreateFileW(
        L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, NULL);

    if (child[1] == INVALID_HANDLE_VALUE || !win32PipeCreate(&parent, &child[0], false, false))
        win32Error();
    else
    {
        // The environment tells the process that it is serving a connection
        SetEnvironmentVariableW(WIN32_SERVER_SOCKET_ENV, L"1");

        // The process inherits stdin and NUL, which is both stdout and stderr
        HANDLE handleStd[3] = {child[0], child[1], child[2]};

        if (win32ProcessCreate(argv, handleStd, 2, CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, &processInfo))
        {
            WSAPROTOCOL_INFOW info;
            DWORD written;

            AssignProcessToJobObject(win32Job(), processInfo.hProcess);

            if (WSADuplicateSocketW((SOCKET)fd, processInfo.dwProcessId, &info) != 0 ||
                !WriteFile(parent, &info, sizeof(info), &written, NULL))
            {
                win32ErrorSet(GetLastError() == ERROR_SUCCESS ? (unsigned long)WSAGetLastError() : GetLastError());
                TerminateProcess(processInfo.hProcess, 1);
            }
            else
            {
                ResumeThread(processInfo.hThread);
                result = (pid_t)processInfo.dwProcessId;
            }

            CloseHandle(processInfo.hThread);
            CloseHandle(processInfo.hProcess);
        }

        SetEnvironmentVariableW(WIN32_SERVER_SOCKET_ENV, NULL);
    }

    const int errNo = errno;

    if (parent != INVALID_HANDLE_VALUE)
        CloseHandle(parent);

    if (child[0] != INVALID_HANDLE_VALUE)
        CloseHandle(child[0]);

    if (child[1] != INVALID_HANDLE_VALUE)
        CloseHandle(child[1]);

    errno = errNo;

    return result;
}

FN_EXTERN int
win32ServerSocket(void)
{
    if (GetEnvironmentVariableW(WIN32_SERVER_SOCKET_ENV, NULL, 0) == 0)
        return -1;

    // Processes started from this one are not serving a connection
    SetEnvironmentVariableW(WIN32_SERVER_SOCKET_ENV, NULL);

    WSAPROTOCOL_INFOW info;
    DWORD total = 0;
    const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);

    while (total < sizeof(info))
    {
        DWORD size;

        if (!ReadFile(input, (unsigned char *)&info + total, (DWORD)sizeof(info) - total, &size, NULL) || size == 0)
            return win32Error();

        total += size;
    }

    const SOCKET result = WSASocketW(
        FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &info, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);

    if (result == INVALID_SOCKET)
    {
        win32ErrorSet((unsigned long)WSAGetLastError());
        return -1;
    }

    return (int)result;
}

/**********************************************************************************************************************************/
FN_EXTERN pid_t
win32Waitpid(const pid_t pid, int *const status, const int options)
{
    for (unsigned int processIdx = 0; processIdx < win32ProcessLocal.total; processIdx++)
    {
        if (win32ProcessLocal.list[processIdx].pid == pid)
        {
            const HANDLE handle = win32ProcessLocal.list[processIdx].handle;
            const DWORD wait = WaitForSingleObject(handle, options & WNOHANG ? 0 : INFINITE);

            if (wait == WAIT_TIMEOUT)
                return 0;

            DWORD exitCode;

            if (wait != WAIT_OBJECT_0 || !GetExitCodeProcess(handle, &exitCode))
                return win32Error();

            if (status != NULL)
                *status = (int)((exitCode & 0xFF) << 8);

            CloseHandle(handle);
            win32ProcessLocal.list[processIdx] = win32ProcessLocal.list[--win32ProcessLocal.total];

            return pid;
        }
    }

    errno = ECHILD;
    return -1;
}

/***********************************************************************************************************************************
Ask a process to terminate (see win32Terminate()) or check that it exists when the signal is 0. A process without a termination
event, which should not happen for pgBackRest, is terminated immediately.
***********************************************************************************************************************************/
FN_EXTERN int
win32Kill(const pid_t pid, const int signal)
{
    if (signal != 0)
    {
        wchar_t name[64];

        for (unsigned int nameIdx = 0; nameIdx < 2; nameIdx++)
        {
            win32TerminateName(name, sizeof(name) / sizeof(wchar_t), (DWORD)pid, nameIdx == 0);
            const HANDLE event = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);

            if (event != NULL)
            {
                const BOOL result = SetEvent(event);
                CloseHandle(event);

                return result ? 0 : win32Error();
            }
        }
    }

    const HANDLE handle = OpenProcess(
        signal == 0 ? PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE : PROCESS_TERMINATE, FALSE, (DWORD)pid);

    if (handle == NULL)
    {
        errno = GetLastError() == ERROR_INVALID_PARAMETER ? ESRCH : EPERM;
        return -1;
    }

    int result = 0;

    if (signal == 0)
    {
        if (WaitForSingleObject(handle, 0) != WAIT_TIMEOUT)
        {
            errno = ESRCH;
            result = -1;
        }
    }
    else if (!TerminateProcess(handle, (UINT)errorTypeCode(&TermError)))
        result = win32Error();

    CloseHandle(handle);

    return result;
}

/**********************************************************************************************************************************/
FN_EXTERN int
win32Nanosleep(const struct timespec *const delay, struct timespec *const remain)
{
    (void)remain;                                                   // Sleep is never interrupted

    // Relative due time in 100ns units
    const LARGE_INTEGER dueTime = {.QuadPart = -((LONGLONG)delay->tv_sec * 10000000 + delay->tv_nsec / 100)};
    const HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);

    if (timer != NULL && SetWaitableTimer(timer, &dueTime, 0, NULL, NULL, FALSE))
        WaitForSingleObject(timer, INFINITE);
    else
        Sleep((DWORD)(delay->tv_sec * 1000 + delay->tv_nsec / 1000000));

    if (timer != NULL)
        CloseHandle(timer);

    return 0;
}

/***********************************************************************************************************************************
Map a nice value to a priority class
***********************************************************************************************************************************/
FN_EXTERN int
win32Setpriority(const int which, const int who, const int priority)
{
    (void)which;                                                    // Only the current process is supported
    (void)who;

    DWORD priorityClass = NORMAL_PRIORITY_CLASS;

    if (priority >= 15)
        priorityClass = IDLE_PRIORITY_CLASS;
    else if (priority > 0)
        priorityClass = BELOW_NORMAL_PRIORITY_CLASS;
    else if (priority <= -10)
        priorityClass = HIGH_PRIORITY_CLASS;
    else if (priority < 0)
        priorityClass = ABOVE_NORMAL_PRIORITY_CLASS;

    return SetPriorityClass(GetCurrentProcess(), priorityClass) ? 0 : win32Error();
}

/***********************************************************************************************************************************
File descriptor I/O
***********************************************************************************************************************************/
FN_EXTERN bool
win32FdReady(const int fd, const bool forRead, const uint64_t timeout)
{
    Win32Pipe *const pipe = forRead ? win32PipeFind(fd) : NULL;

    // Descriptors that are not pipes read with overlapped I/O use blocking I/O and are always ready
    if (pipe == NULL)
        return true;

    bool ready;
    return win32PipeWait(&pipe, &ready, 1, timeout) > 0;
}

FN_EXTERN unsigned int
win32FdReadyAny(const int *const fdList, bool *const readyList, const unsigned int fdTotal, const uint64_t timeout)
{
    if (fdTotal == 0)
        return 0;

    Win32Pipe **const pipeList = malloc(fdTotal * sizeof(Win32Pipe *));
    bool *const pipeReadyList = malloc(fdTotal * sizeof(bool));
    unsigned int pipeTotal = 0;
    unsigned int result = 0;

    if (pipeList == NULL || pipeReadyList == NULL)
        THROW(MemoryError, "unable to allocate pipe list");

    for (unsigned int fdIdx = 0; fdIdx < fdTotal; fdIdx++)
    {
        Win32Pipe *const pipe = win32PipeFind(fdList[fdIdx]);

        readyList[fdIdx] = pipe == NULL;

        if (pipe == NULL)
            result++;
        else
            pipeList[pipeTotal++] = pipe;
    }

    // Wait only when no descriptor is ready already
    if (result == 0)
    {
        result = win32PipeWait(pipeList, pipeReadyList, pipeTotal, timeout);

        for (unsigned int fdIdx = 0, pipeIdx = 0; fdIdx < fdTotal; fdIdx++, pipeIdx++)
            readyList[fdIdx] = pipeReadyList[pipeIdx];
    }

    free(pipeList);
    free(pipeReadyList);

    return result;
}

FN_EXTERN ssize_t
read(const int fd, void *const buffer, const size_t size)
{
    Win32Pipe *const pipe = win32PipeFind(fd);

    // The C runtime limits the size of each read but it is fine to return less than requested
    if (pipe == NULL)
        return _read(fd, buffer, size > INT_MAX ? INT_MAX : (unsigned int)size);

    // Wait for data. The caller has normally waited with a timeout already so the data should be available.
    bool ready;
    win32PipeWait(&pipe, &ready, 1, UINT64_MAX);

    if (pipe->offset < pipe->size)
    {
        const DWORD result = pipe->size - pipe->offset < size ? pipe->size - pipe->offset : (DWORD)size;

        memcpy(buffer, pipe->buffer + pipe->offset, result);
        pipe->offset += result;

        return result;
    }

    // The other end of the pipe has been closed
    if (pipe->error == ERROR_BROKEN_PIPE || pipe->error == ERROR_HANDLE_EOF)
        return 0;

    win32ErrorSet(pipe->error);
    return -1;
}

FN_EXTERN ssize_t
write(const int fd, const void *const buffer, const size_t size)
{
    // The C runtime limits the size of each write but it is fine to write less than requested
    return _write(fd, buffer, size > INT_MAX ? INT_MAX : (unsigned int)size);
}

FN_EXTERN int
close(const int fd)
{
    for (unsigned int pipeIdx = 0; pipeIdx < win32PipeLocal.total; pipeIdx++)
    {
        Win32Pipe *const pipe = win32PipeLocal.list[pipeIdx];

        if (pipe->fd == fd)
        {
            // The read must be complete before the buffer is freed. The event is shared with other pipes so it cannot be used to
            // wait for this read, but a canceled read completes almost immediately.
            if (pipe->pending)
            {
                CancelIoEx(pipe->handle, &pipe->overlapped);

                while (!HasOverlappedIoCompleted(&pipe->overlapped))
                    Sleep(1);
            }

            win32PipeLocal.list[pipeIdx] = win32PipeLocal.list[--win32PipeLocal.total];
            free(pipe);

            break;
        }
    }

    return _close(fd);
}
