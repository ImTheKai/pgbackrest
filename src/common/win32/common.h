/***********************************************************************************************************************************
Windows Port Common Functions

Internal to common/win32. Unlike port.h this header includes windows.h.
***********************************************************************************************************************************/
#ifndef COMMON_WIN32_COMMON_H
#define COMMON_WIN32_COMMON_H

#include <winsock2.h>
#include <windows.h>

/***********************************************************************************************************************************
Convert a UTF-8 path to a UTF-16 path for the wide Windows API. Separators are converted to \ and long absolute paths are given the
\\?\ prefix so they are not limited to MAX_PATH. The result must be freed with free(). On error NULL is returned and errno is set.
***********************************************************************************************************************************/
FN_EXTERN wchar_t *win32PathW(const char *path);

// Convert a UTF-16 string to UTF-8 with / as the path separator. Returns the size of the result or -1 with errno set to ERANGE when
// the buffer is too small.
FN_EXTERN ssize_t win32PathUtf8(const wchar_t *path, char *buffer, size_t size);

/***********************************************************************************************************************************
Retry an operation that failed because another process (e.g. antivirus or a backup agent) had the file open. Returns true when the
operation should be retried, which is up to about ten seconds, the same as PostgreSQL.
***********************************************************************************************************************************/
FN_EXTERN bool win32Retry(DWORD error, unsigned int *retry, bool accessDenied);

/***********************************************************************************************************************************
Set errno from GetLastError() and return -1 so errors can be reported in a single statement
***********************************************************************************************************************************/
FN_INLINE_ALWAYS int
win32Error(void)
{
    win32ErrorSet(GetLastError());
    return -1;
}

#endif
