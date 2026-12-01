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
`C:\ProgramData\pgBackRest` containing a sample `pgbackrest.conf` and the `conf.d`, `log`, `lock`, and `spool` paths, which are the
defaults on Windows. Upgrades replace the binary and keep the configuration. Uninstalling keeps the configuration and logs.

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

## Testing

Unit tests run on Linux as usual (the Windows-only code is excluded there). The Windows build is tested end to end with
[test/windows/integration.ps1](../../test/windows/integration.ps1), which runs a complete backup and recovery cycle against a real
PostgreSQL cluster on Windows with an S3 or local repository:

```
test\windows\integration.ps1 -PgBin 'C:\Program Files\PostgreSQL\18\bin' -WorkPath C:\pgbr-test
```

## Limitations

- The `server` command (TLS repository host) is not available since it requires `fork()`. Remote hosts over SSH have not been
  tested.
- File ownership is not recorded or restored (Windows has no Posix users and groups). Restore warns that the unknown owner is mapped
  to the current user, which is expected.
- `stop --force` terminates running processes immediately rather than signaling them.
- UNC paths (`\\server\share`) are not accepted for path options. Use a local path or an object store repository.
- Links to files (e.g. a linked `postgresql.conf`) are restored as symbolic links, which require Developer Mode or the "Create
  symbolic links" privilege, and the link target must exist before the restore. Links to paths (tablespaces, `pg_wal`) are
  junctions and have no such requirement.
- Path comparisons for link remapping are case sensitive, so remapped paths should be given with the same case as the cluster.
