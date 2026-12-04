/***********************************************************************************************************************************
Windows replacement for grp.h. Windows has no numeric group ids so no group can be found (see common/win32/port.h).
***********************************************************************************************************************************/
#ifndef COMMON_WIN32_INCLUDE_GRP_H
#define COMMON_WIN32_INCLUDE_GRP_H

struct group
{
    char *gr_name;
    gid_t gr_gid;
};

FN_INLINE_ALWAYS struct group *
getgrgid(const gid_t gid)
{
    (void)gid;
    return NULL;
}

FN_INLINE_ALWAYS struct group *
getgrnam(const char *const name)
{
    (void)name;
    return NULL;
}

#endif
