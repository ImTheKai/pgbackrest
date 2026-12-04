/***********************************************************************************************************************************
Windows replacement for sys/wait.h

Processes are always reported as exited normally with the low eight bits of the exit code. A process that was terminated reports the
code passed to TerminateProcess().
***********************************************************************************************************************************/
#ifndef COMMON_WIN32_INCLUDE_SYS_WAIT_H
#define COMMON_WIN32_INCLUDE_SYS_WAIT_H

#define WNOHANG                                                     1

#define WIFEXITED(status)                                           ((void)(status), 1)
#define WEXITSTATUS(status)                                         (((status) >> 8) & 0xFF)
#define WIFSIGNALED(status)                                         ((void)(status), 0)
#define WTERMSIG(status)                                            ((void)(status), 0)

#define waitpid(pid, status, options)                               win32Waitpid(pid, status, options)

#endif
