/***********************************************************************************************************************************
File Descriptor Functions
***********************************************************************************************************************************/
#include <build.h>

#ifndef _WIN32
#include <poll.h>
#endif

#include "common/debug.h"
#include "common/io/fd.h"
#include "common/log.h"
#include "common/memContext.h"

#ifdef _WIN32

/***********************************************************************************************************************************
On Windows the port layer waits on pipes from child processes and all other file descriptors are always ready since they use
blocking I/O. Writes are always blocking.
***********************************************************************************************************************************/
FN_EXTERN bool
fdReady(const int fd, const bool read, const bool write, const TimeMSec timeout)
{
    FUNCTION_LOG_BEGIN(logLevelTrace);
        FUNCTION_LOG_PARAM(INT, fd);
        FUNCTION_LOG_PARAM(BOOL, read);
        FUNCTION_LOG_PARAM(BOOL, write);
        FUNCTION_LOG_PARAM(TIME_MSEC, timeout);
    FUNCTION_LOG_END();

    ASSERT(fd >= 0);
    ASSERT(read || write);

    FUNCTION_LOG_RETURN(BOOL, win32FdReady(fd, read, timeout));
}

FN_EXTERN unsigned int
fdReadyAny(const int *const fdList, bool *const readyList, const unsigned int fdTotal, const TimeMSec timeout)
{
    FUNCTION_LOG_BEGIN(logLevelTrace);
        FUNCTION_LOG_PARAM_P(VOID, fdList);
        FUNCTION_LOG_PARAM_P(VOID, readyList);
        FUNCTION_LOG_PARAM(UINT, fdTotal);
        FUNCTION_LOG_PARAM(TIME_MSEC, timeout);
    FUNCTION_LOG_END();

    ASSERT(fdList != NULL);
    ASSERT(readyList != NULL);
    ASSERT(fdTotal > 0);

    FUNCTION_LOG_RETURN(UINT, win32FdReadyAny(fdList, readyList, fdTotal, timeout));
}

#else

/***********************************************************************************************************************************
Use poll() to determine when data is ready to read/write on a socket. Retry after EINTR with whatever time is left on the timer.
***********************************************************************************************************************************/
// Helper to determine when poll() should be retried
static bool
fdReadyRetry(const int pollResult, const int errNo, const bool first, TimeMSec *const timeout, const TimeMSec timeEnd)
{
    FUNCTION_TEST_BEGIN();
        FUNCTION_TEST_PARAM(INT, pollResult);
        FUNCTION_TEST_PARAM(INT, errNo);
        FUNCTION_TEST_PARAM(BOOL, first);
        FUNCTION_TEST_PARAM_P(TIME_MSEC, timeout);
        FUNCTION_TEST_PARAM(TIME_MSEC, timeEnd);
    FUNCTION_TEST_END();

    ASSERT(timeout != NULL);

    // No retry by default
    bool result = false;

    // Process errors
    if (pollResult == -1)
    {
        // Don't error on an interrupt. If the interrupt lasts long enough there may be a timeout, though.
        if (errNo != EINTR)
            THROW_SYS_ERROR_CODE(errNo, KernelError, "unable to poll socket");

        // Always retry on the first iteration
        if (first)
        {
            result = true;
        }
        // Else retry if there is time left
        else
        {
            TimeMSec timeCurrent = timeMSec();

            if (timeEnd > timeCurrent)
            {
                *timeout = timeEnd - timeCurrent;
                result = true;
            }
        }
    }

    FUNCTION_TEST_RETURN(BOOL, result);
}

FN_EXTERN bool
fdReady(const int fd, const bool read, const bool write, TimeMSec timeout)
{
    FUNCTION_LOG_BEGIN(logLevelTrace);
        FUNCTION_LOG_PARAM(INT, fd);
        FUNCTION_LOG_PARAM(BOOL, read);
        FUNCTION_LOG_PARAM(BOOL, write);
        FUNCTION_LOG_PARAM(TIME_MSEC, timeout);
    FUNCTION_LOG_END();

    ASSERT(fd >= 0);
    ASSERT(read || write);
    ASSERT(timeout < INT_MAX);

    // Poll settings
    struct pollfd inputFd = {.fd = fd};

    if (read)
        inputFd.events |= POLLIN;

    if (write)
        inputFd.events |= POLLOUT;

    // Wait for ready or timeout
    TimeMSec timeEnd = timeMSec() + timeout;
    bool first = true;

    // Initialize result and errno to look like a retryable error. We have no good way to test this function with interrupts so this
    // at least ensures that the condition is retried.
    int result = -1;
    int errNo = EINTR;

    while (fdReadyRetry(result, errNo, first, &timeout, timeEnd))
    {
        result = poll(&inputFd, 1, (int)timeout);

        errNo = errno;
        first = false;
    }

    FUNCTION_LOG_RETURN(BOOL, result > 0);
}

/**********************************************************************************************************************************/
FN_EXTERN unsigned int
fdReadyAny(const int *const fdList, bool *const readyList, const unsigned int fdTotal, TimeMSec timeout)
{
    FUNCTION_LOG_BEGIN(logLevelTrace);
        FUNCTION_LOG_PARAM_P(VOID, fdList);
        FUNCTION_LOG_PARAM_P(VOID, readyList);
        FUNCTION_LOG_PARAM(UINT, fdTotal);
        FUNCTION_LOG_PARAM(TIME_MSEC, timeout);
    FUNCTION_LOG_END();

    ASSERT(fdList != NULL);
    ASSERT(readyList != NULL);
    ASSERT(fdTotal > 0);
    ASSERT(timeout < INT_MAX);

    unsigned int result = 0;

    MEM_CONTEXT_TEMP_BEGIN()
    {
        // Poll settings
        struct pollfd *const inputFdList = memNew(sizeof(struct pollfd) * fdTotal);

        for (unsigned int fdIdx = 0; fdIdx < fdTotal; fdIdx++)
        {
            ASSERT(fdList[fdIdx] >= 0);
            inputFdList[fdIdx] = (struct pollfd){.fd = fdList[fdIdx], .events = POLLIN};
        }

        // Wait for ready or timeout
        const TimeMSec timeEnd = timeMSec() + timeout;
        bool first = true;

        // Initialize result and errno to look like a retryable error (see fdReady())
        int pollResult = -1;
        int errNo = EINTR;

        while (fdReadyRetry(pollResult, errNo, first, &timeout, timeEnd))
        {
            pollResult = poll(inputFdList, fdTotal, (int)timeout);

            errNo = errno;
            first = false;
        }

        // Errors and hangups are reported as ready so the error will be found when the file descriptor is read
        for (unsigned int fdIdx = 0; fdIdx < fdTotal; fdIdx++)
        {
            readyList[fdIdx] = pollResult > 0 && inputFdList[fdIdx].revents != 0;

            if (readyList[fdIdx])
                result++;
        }
    }
    MEM_CONTEXT_TEMP_END();

    FUNCTION_LOG_RETURN(UINT, result);
}

#endif
