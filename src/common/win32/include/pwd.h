/***********************************************************************************************************************************
Windows replacement for pwd.h. Windows has no numeric user ids so no user can be found (see common/win32/port.h).
***********************************************************************************************************************************/
#ifndef COMMON_WIN32_INCLUDE_PWD_H
#define COMMON_WIN32_INCLUDE_PWD_H

struct passwd
{
    char *pw_name;
    char *pw_dir;
    uid_t pw_uid;
};

FN_INLINE_ALWAYS struct passwd *
getpwuid(const uid_t uid)
{
    (void)uid;
    return NULL;
}

FN_INLINE_ALWAYS struct passwd *
getpwnam(const char *const name)
{
    (void)name;
    return NULL;
}

#endif
