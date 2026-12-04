# pgBackRest for Windows

pgBackRest builds as a native Windows executable (no Cygwin, WSL, or other emulation). The binary is statically linked and depends
only on Windows system libraries and the Universal C Runtime that is part of Windows 10, Windows Server 2016, and later.

## Building

The build runs in a container and only requires Docker:

```
build/windows/build.sh [--debug] [<output path>]
```

The output (default `build/windows/out`) contains `pgbackrest.exe`, `pgbackrest-<version>-x64.msi`, and `SHA256SUMS`. The build
environment ([Dockerfile](Dockerfile)) cross compiles with [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) against the static
libraries of the [MSYS2](https://www.msys2.org) CLANG64 environment. All downloads are pinned and verified. The MSI is built with
wixl from [msitools](https://gitlab.gnome.org/GNOME/msitools).

Any meson setup that targets Windows works the same way, e.g. MSYS2 on Windows with `-Dprefer_static=true`.

## Installing

```
msiexec /i pgbackrest-<version>-x64.msi
```

The installer puts `pgbackrest.exe` in `C:\Program Files\pgBackRest\bin` (added to the system `PATH`) and creates
`C:\ProgramData\pgBackRest` containing a sample `pgbackrest.conf` and the `conf.d`, `log`, `lock`, and `spool` paths, which the
sample configuration uses. Upgrades replace the binary and keep the configuration. Uninstalling keeps the configuration and logs.

## Configuring PostgreSQL

Paths in the configuration may use `\` or `/`. Run pgBackRest as the PostgreSQL service account (or an administrator) so it can
read the data directory. Configure archiving in `postgresql.conf`, quoting the path since it contains a space:

```
archive_mode = on
archive_command = '"C:/Program Files/pgBackRest/bin/pgbackrest.exe" --stanza=main archive-push "%p"'
```

Restore writes a `restore_command` that works the same way. Backup and restore of tablespaces work as on other platforms
(PostgreSQL stores tablespace links as junctions on Windows, which pgBackRest backs up and recreates). TLS certificates for object
stores are verified with the Windows certificate store unless `repo-storage-ca-file` is set.

## Design

The Windows port follows the approach of the PostgreSQL Windows port: the code base is unchanged Posix code and the
[port layer](../../src/common/win32/port.h) supplies Posix semantics on top of the Windows API where the C runtime does not:

- Files are opened with `FILE_SHARE_DELETE` so PostgreSQL can remove or rename a file while it is being backed up, handles are
  never inherited by child processes, `rename()` replaces atomically, `unlink()` uses Posix delete semantics, and operations are
  retried when antivirus software briefly holds a file open.
- Links are junctions (or symbolic links for files). Paths are UTF-8 and long paths are supported.
- Processes are started with `CreateProcess()` and inherit only their own pipes. The pipe a parent reads from a child uses
  overlapped I/O so reads can time out, and all such pipes share one event so any number of parallel processes (`process-max`) can
  be waited on at once.
- Sockets use Winsock with Posix error semantics. Sleeps use a high resolution timer.

## Limitations

- Repositories on network shares (UNC paths) and remote hosts over SSH are not supported yet. `pgbackrest server` serves each
  connection with a new process since Windows has no `fork()`; restart it to reload its configuration (there is no `SIGHUP`).
- A repository host on another platform than the PostgreSQL host, e.g. Linux for a PostgreSQL host on Windows, is not supported.
  pgBackRest validates and combines paths with the rules of the platform it runs on.
- Paths are compared case sensitively, so use the same case for a path everywhere, e.g. in `pg1-path` and the PostgreSQL data
  directory.
- The defaults for `lock-path`, `log-path`, and `spool-path` are the Posix paths on the current drive, e.g. `C:\tmp\pgbackrest`,
  so set them as the sample configuration does.
- File ownership is not recorded or restored (Windows has no Posix users and groups). Restore warns that the unknown owner is
  mapped to the current user, which is expected.
- Ctrl+C and `stop --force` end a process immediately with the same error and exit code as `SIGTERM` on Posix. Locks are released
  and child processes end with the process, but the log file does not get the final line.
- Links to files (e.g. a linked `postgresql.conf`) are not supported. Links to paths (tablespaces, `pg_wal`) are junctions and work
  as on other platforms.
