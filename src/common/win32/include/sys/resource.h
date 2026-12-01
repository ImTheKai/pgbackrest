/***********************************************************************************************************************************
Windows replacement for sys/resource.h. Process priority is mapped from a nice value to a Windows priority class.
***********************************************************************************************************************************/
#ifndef COMMON_WIN32_INCLUDE_SYS_RESOURCE_H
#define COMMON_WIN32_INCLUDE_SYS_RESOURCE_H

#define PRIO_PROCESS                                                0

FN_EXTERN int win32Setpriority(int which, int who, int priority);
#define setpriority(which, who, priority)                           win32Setpriority(which, (int)(who), priority)

#endif
