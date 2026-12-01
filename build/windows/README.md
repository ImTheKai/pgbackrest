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

## Repository hosts and network shares

- A network share can be given as a UNC path, e.g. `repo1-path=\\server\share\pgbackrest`. Use `repo1-type=cifs` for
  network shares, which do not all support links.
- `pgbackrest server` works as a repository host (TLS). Each connection is served by a new process since Windows has no `fork()`,
  and the processes end with the server. Restart the server to reload its configuration (there is no `SIGHUP` on Windows).
- Remote hosts can also be accessed with SSH using the OpenSSH client that is part of Windows.
- A remote host reads the configuration given by `repo1-host-config` (or `pg1-host-config`), which defaults to the configuration
  path of the client, so set it when the hosts are configured differently.

## Testing

The Windows port unit test ([test/windows/unit.c](../../test/windows/unit.c)) is built with the binary (`test/test-win32.exe` in
the output) and tests the port layer on Windows: file semantics, links, processes and pipes, termination, sockets, and passing
connections to server processes. Unit tests for the rest of the code run on Linux as usual (the Windows-only code is excluded
there).

The Windows build is tested end to end with [test/windows/integration.ps1](../../test/windows/integration.ps1), which runs a
complete backup and recovery cycle against a real PostgreSQL cluster on Windows with a local, network share, S3, TLS server, or SSH
repository:

```
test\windows\integration.ps1 -PgBin 'C:\Program Files\PostgreSQL\18\bin' -WorkPath C:\pgbr-test
```

## Limitations

- A repository host on Linux (or any other platform) for a PostgreSQL host on Windows, or the reverse, is not supported. pgBackRest
  validates and combines paths with the rules of the platform it runs on, so it cannot use the paths of a host on another
  platform. Windows hosts can use each other as repository hosts, and any host can use an object store.
- File ownership is not recorded or restored (Windows has no Posix users and groups). Restore warns that the unknown owner is
  mapped to the current user, which is expected.
- Ctrl+C and `stop --force` end a process immediately with the same error and exit code as `SIGTERM` on Posix. Locks are released
  and child processes end with the process, but the log file does not get the final line.
- Links to files (e.g. a linked `postgresql.conf`) are restored as symbolic links, which require Developer Mode or the "Create
  symbolic links" privilege. Links to paths (tablespaces, `pg_wal`) are junctions and have no such requirement.
