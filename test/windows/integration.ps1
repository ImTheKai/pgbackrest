<#
.SYNOPSIS
End-to-end test of pgBackRest on Windows against a real PostgreSQL cluster.

.DESCRIPTION
Runs a complete backup and recovery cycle with the native Windows build: archiving (synchronous and asynchronous), full,
differential, and incremental backups with parallel processes and encryption, a tablespace (stored by PostgreSQL as a junction),
restore with tablespace remapping and recovery from the archive, delta restore, verify, expire, and stop/start. Data recovered by
PostgreSQL is compared with the data in the original cluster.

The repository is S3 when -S3Endpoint is given, else a local path (-RepoPath, which may be a UNC path). With -TlsServer the
repository is accessed through a pgBackRest server (repository host) running on the same system. With -SshHost the repository is
on a repository host accessed with SSH, which must be configured with the repository (-SshConfig is its configuration file). All
state is kept in -WorkPath, which is removed first.

.EXAMPLE
test\windows\integration.ps1 -PgBin 'C:\Program Files\PostgreSQL\18\bin' -WorkPath C:\pgbr-test

.EXAMPLE
test\windows\integration.ps1 -PgBin C:\pgsql\bin -WorkPath C:\pgbr-test -S3Endpoint 127.0.0.1 -S3Port 9000 -S3Bucket pgbackrest `
    -S3Key accessKey -S3KeySecret secretKey -S3CaFile C:\pgbr-test-ca.crt
#>
param(
    [Parameter(Mandatory = $true)][string]$PgBin,                   # PostgreSQL bin path
    [Parameter(Mandatory = $true)][string]$WorkPath,                # Test path (removed before the test)
    [string]$Pgbackrest = 'pgbackrest.exe',                         # pgBackRest binary (default is installed binary on PATH)
    [int]$PgPort = 6543,                                            # Port for the primary (the restored cluster uses the next port)
    [string]$S3Endpoint,                                            # S3 endpoint (repository is a local path when not set)
    [int]$S3Port = 443,
    [string]$S3Bucket,
    [string]$S3Region = 'us-east-1',
    [string]$S3Key,
    [string]$S3KeySecret,
    [string]$S3CaFile,
    [string]$RepoPath,                                              # Path of a local repository (default is in -WorkPath)
    [switch]$TlsServer,                                             # Access the repository through a pgBackRest server
    [int]$TlsServerPort = 8443,
    [string]$SshHost,                                               # Access the repository on this host with SSH
    [int]$SshPort = 22,
    [string]$SshUser = 'pgbackrest',
    [string]$SshCmd = 'ssh',                                        # SSH client (cmd-ssh)
    [string]$SshRemoteCmd = '/usr/bin/pgbackrest',                  # pgBackRest on the repository host
    [string]$SshConfig = '/etc/pgbackrest/pgbackrest.conf'          # Configuration on the repository host
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$Pgbackrest = (Get-Command $Pgbackrest).Source
$Stanza = 'test'
$Config = "$WorkPath\pgbackrest.conf"
$Primary = "$WorkPath\primary"
$Restore = "$WorkPath\restore"
$ServerConfig = "$WorkPath\pgbackrest-server.conf"
$Server = $null
$TestTotal = 0

####################################################################################################################################
# Helpers
####################################################################################################################################
function Step([string]$name) {
    $script:TestTotal++
    Write-Host ("[{0:D2}] {1}" -f $script:TestTotal, $name) -ForegroundColor Cyan
}

# Run pgBackRest and fail on error. Errors are checked by exit code since Windows PowerShell treats any output to stderr as an
# error.
function Pgbr {
    $ErrorActionPreference = 'Continue'
    $output = & $Pgbackrest "--config=$Config" "--stanza=$Stanza" @args 2>&1 | Out-String

    if ($LASTEXITCODE -ne 0) {
        Write-Host $output
        throw "pgbackrest $args exited with $LASTEXITCODE"
    }

    return $output
}

function Sql([string]$sql, [int]$port = $PgPort) {
    $ErrorActionPreference = 'Continue'
    $output = & "$PgBin\psql.exe" -X -q -A -t -v ON_ERROR_STOP=1 -h localhost -p $port -U postgres -d postgres -c $sql 2>&1 |
        Out-String

    if ($LASTEXITCODE -ne 0) { throw "psql failed: $output" }

    return $output.Trim()
}

# pg_ctl is started without this console's handles, which postgres would otherwise inherit and hold open
function PgCtl([string]$data, [string]$action, [string]$options = '') {
    $process = Start-Process -FilePath "$PgBin\pg_ctl.exe" -NoNewWindow -PassThru `
        -ArgumentList @('-D', "`"$data`"", '-l', "`"$data.log`"", '-w', '-t', '300', '-o', "`"$options`"", $action) `
        -RedirectStandardOutput "$data.ctl.out" -RedirectStandardError "$data.ctl.err"
    $null = $process.Handle                                         # Required for the exit code to be available

    # Wait with a timeout since waiting without one also waits for postgres to close the redirected output
    while (-not $process.WaitForExit(100)) {}

    if ($process.ExitCode -ne 0) {
        Get-Content "$data.ctl.err", "$data.log" -ErrorAction SilentlyContinue | Select-Object -Last 30 | Write-Host
        throw "pg_ctl $action failed for $data"
    }
}

function Assert([bool]$condition, [string]$message) {
    if (-not $condition) { throw "assertion failed: $message" }
}

# Wait for the current WAL segment to be archived so it is available for recovery
function WalArchive {
    $wal = Sql "select pg_walfile_name(pg_switch_wal())"
    $timeEnd = (Get-Date).AddSeconds(120)

    while ((Sql "select coalesce(last_archived_wal, '') >= '$wal' from pg_stat_archiver") -ne 't') {
        if ((Get-Date) -gt $timeEnd) { throw "WAL segment $wal was not archived: $(Sql 'select * from pg_stat_archiver')" }
        Start-Sleep -Milliseconds 200
    }
}

# Wait for recovery to complete. pg_ctl returns when connections are accepted, which happens during recovery with hot_standby.
function RecoveryWait([int]$port) {
    $timeEnd = (Get-Date).AddSeconds(300)

    while ((Sql 'select pg_is_in_recovery()' $port) -ne 'f') {
        if ((Get-Date) -gt $timeEnd) { throw "recovery did not complete on port $port" }
        Start-Sleep -Milliseconds 200
    }
}

# Summary of the test data that must be identical after recovery
function DataSummary([int]$port = $PgPort) {
    return Sql ("select string_agg(format('%s:%s:%s', c.relname, n, s), ',' order by c.relname) from " +
        "(select 't1' relname, count(*) n, sum(id) s from t1 union all select 't2', count(*), sum(id) from t2 union all " +
        "select 't3', count(*), sum(id) from t3) c") $port
}

# Is the path a junction (how PostgreSQL stores tablespace links on Windows)?
function IsJunction([string]$path) {
    $item = Get-Item -LiteralPath $path -Force
    return ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -and $item.LinkType -eq 'Junction'
}

####################################################################################################################################
# Setup
####################################################################################################################################
Step 'create test path, configuration, and primary cluster'

if (Test-Path $WorkPath) {
    foreach ($data in $Primary, $Restore) {
        if (Test-Path "$data\postmaster.pid") { & "$PgBin\pg_ctl.exe" -D $data -m immediate stop 2>&1 | Out-Null }
    }

    Remove-Item -Recurse -Force $WorkPath
}

New-Item -ItemType Directory -Force "$WorkPath\ts1", "$WorkPath\ts1-restore", "$WorkPath\log", "$WorkPath\lock", "$WorkPath\spool" |
    Out-Null

# When run as an administrator, paths are owned by the Administrators group, which PostgreSQL cannot use since it drops
# administrative rights. Give the current user full control so PostgreSQL can create the tablespace.
& icacls.exe $WorkPath /grant "$([Security.Principal.WindowsIdentity]::GetCurrent().Name):(OI)(CI)F" /T /Q | Out-Null
if ($LASTEXITCODE -ne 0) { throw "unable to set permissions on $WorkPath" }

# Copy the CA file into the test path since PostgreSQL, which runs archive_command, may not be able to read it where it is
if ($S3CaFile) {
    Copy-Item $S3CaFile "$WorkPath\s3-ca.crt"
    $S3CaFile = "$WorkPath\s3-ca.crt"
}

$repo = if ($S3Endpoint) {
    @("repo1-type=s3", "repo1-path=/$Stanza-$PID", "repo1-s3-bucket=$S3Bucket", "repo1-s3-endpoint=$S3Endpoint",
        "repo1-storage-port=$S3Port", "repo1-s3-region=$S3Region", "repo1-s3-key=$S3Key", "repo1-s3-key-secret=$S3KeySecret",
        "repo1-s3-uri-style=path") + $(if ($S3CaFile) { @("repo1-storage-ca-file=$S3CaFile") } else { @() })
} elseif ($RepoPath) {
    # A network share uses the cifs repository type, which does not use links (not all shares support them)
    @("repo1-path=$RepoPath") + $(if ($RepoPath -match '^(\\\\|//)') { @('repo1-type=cifs') } else { @() })
} else {
    @("repo1-path=$WorkPath\repo")
}

$repo = @($repo) + @('repo1-cipher-type=aes-256-cbc', 'repo1-cipher-pass=pgBackRestWindowsTest')

# With a server the repository is configured on the server, which the client connects to with TLS client authentication
if ($TlsServer) {
    New-Item -ItemType Directory "$WorkPath\tls" | Out-Null
    Copy-Item "$PSScriptRoot\..\certificate\pgbackrest-test-*" "$WorkPath\tls"

    @('[global]') + $repo + @(
        "log-path=$WorkPath\log"
        "lock-path=$WorkPath\lock-server"
        'log-level-file=detail'
        'tls-server-address=127.0.0.1'
        "tls-server-port=$TlsServerPort"
        "tls-server-ca-file=$WorkPath\tls\pgbackrest-test-ca.crt"
        "tls-server-cert-file=$WorkPath\tls\pgbackrest-test-server.crt"
        "tls-server-key-file=$WorkPath\tls\pgbackrest-test-server.key"
        "tls-server-auth=pgbackrest-client=$Stanza"
    ) | Set-Content -Encoding ascii $ServerConfig

    $Server = Start-Process -FilePath $Pgbackrest -ArgumentList "--config=`"$ServerConfig`"", 'server' -NoNewWindow -PassThru `
        -RedirectStandardOutput "$WorkPath\server.out" -RedirectStandardError "$WorkPath\server.err"
    $timeEnd = (Get-Date).AddSeconds(30)

    while (-not (Get-NetTCPConnection -LocalPort $TlsServerPort -State Listen -ErrorAction SilentlyContinue)) {
        if ($Server.HasExited -or (Get-Date) -gt $timeEnd) {
            Get-Content "$WorkPath\server.out", "$WorkPath\server.err" -ErrorAction SilentlyContinue | Write-Host
            throw 'pgbackrest server did not start'
        }

        Start-Sleep -Milliseconds 200
    }

    # The server reads the configuration given by the client so the client must give the configuration of the server
    $repo = @(
        'repo1-host=127.0.0.1'
        'repo1-host-type=tls'
        "repo1-host-config=$ServerConfig"
        "repo1-host-port=$TlsServerPort"
        "repo1-host-ca-file=$WorkPath\tls\pgbackrest-test-ca.crt"
        "repo1-host-cert-file=$WorkPath\tls\pgbackrest-test-client.crt"
        "repo1-host-key-file=$WorkPath\tls\pgbackrest-test-client.key"
    )
}

# With SSH the repository host is already configured
if ($SshHost) {
    $repo = @(
        "repo1-host=$SshHost"
        "repo1-host-port=$SshPort"
        "repo1-host-user=$SshUser"
        "repo1-host-cmd=$SshRemoteCmd"
        "repo1-host-config=$SshConfig"
        "cmd-ssh=$SshCmd"
    )
}

# Backslashes and forward slashes are both used to make sure that either works
@('[global]') + $repo + @(
    'repo1-retention-full=2'
    "log-path=$WorkPath\log"
    "lock-path=$($WorkPath -replace '\\', '/')/lock"
    "spool-path=$WorkPath\spool"
    'log-level-file=detail'
    'process-max=4'
    'compress-type=zst'
    'start-fast=y'
    # Wait longer than the repository connection retries so a failed archive_command is logged by PostgreSQL
    'archive-timeout=150'
    ''
    # archive-push only logs to a file when asynchronous so log to stderr, which goes to the PostgreSQL log
    '[global:archive-push]'
    'log-level-stderr=info'
    ''
    "[$Stanza]"
    "pg1-path=$Primary"
    "pg1-port=$PgPort"
    'pg1-user=postgres'
) | Set-Content -Encoding ascii $Config

& "$PgBin\initdb.exe" -D $Primary -U postgres -A trust -E UTF8 --locale=C 2>&1 | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'initdb failed' }

$archiveCommand = "`"$Pgbackrest`" --config=`"$Config`" --stanza=$Stanza archive-push `"%p`"" -replace '\\', '/'

@(
    "port = $PgPort"
    "listen_addresses = 'localhost'"
    'archive_mode = on'
    "archive_command = '$archiveCommand'"
    'wal_level = replica'
) | Add-Content -Encoding ascii "$Primary\postgresql.conf"

PgCtl $Primary start

# Always stop the clusters, which would otherwise keep running (and keep the console of the caller open)
try {

####################################################################################################################################
# Backup
####################################################################################################################################
Step 'stanza-create and check (synchronous archive-push)'
Pgbr stanza-create | Out-Null
Pgbr check | Out-Null

Step 'full backup with a tablespace'
Sql "create tablespace ts1 location '$($WorkPath -replace '\\', '/')/ts1'" | Out-Null
Sql "create table t1 tablespace ts1 as select g as id, md5(g::text) v from generate_series(1, 100000) g" | Out-Null
Sql "create table t2 (id int primary key)" | Out-Null
Sql "create table t3 (id int)" | Out-Null
$tablespaceLink = Get-ChildItem "$Primary\pg_tblspc" | Select-Object -First 1
Assert (IsJunction $tablespaceLink.FullName) 'tablespace link is a junction'
Pgbr backup --type=full | Out-Null

Step 'differential and incremental backup'
Sql "insert into t2 select generate_series(1, 50000)" | Out-Null
Pgbr backup --type=diff | Out-Null
Sql "insert into t1 select g, md5(g::text) from generate_series(100001, 150000) g" | Out-Null
Pgbr backup --type=incr | Out-Null

Step 'asynchronous archive-push'
(Get-Content $Config) -replace '^\[global:archive-push\]$', "[global:archive-push]`narchive-async=y" |
    Set-Content -Encoding ascii $Config
Sql "insert into t3 select generate_series(1, 10000)" | Out-Null
WalArchive
Assert (Test-Path "$WorkPath\spool\archive\$Stanza\out") 'async spool path exists'
Assert (@(Get-ChildItem "$WorkPath\log" -Filter "$Stanza-archive-push-async.log").Count -eq 1) 'async process log exists'

Step 'info shows three backups'
$info = Pgbr info --output=json | ConvertFrom-Json
Assert ($info[0].status.code -eq 0) "stanza status is ok: $($info[0].status.message)"
Assert (@($info[0].backup).Count -eq 3) 'three backups'
Assert ((@($info[0].backup | ForEach-Object type) -join ',') -eq 'full,diff,incr') 'backup types'

Step 'verify'
Pgbr verify | Out-Null

$expected = DataSummary
Write-Host "    data: $expected"

####################################################################################################################################
# Restore
####################################################################################################################################
Step 'restore with tablespace remapping and recovery from the archive'
Pgbr restore "--pg1-path=$Restore" "--tablespace-map-all=$WorkPath\ts1-restore" | Out-Null
$restoreLink = Get-ChildItem "$Restore\pg_tblspc" | Select-Object -First 1
Assert (IsJunction $restoreLink.FullName) 'restored tablespace link is a junction'
Assert ("$($restoreLink.Target)" -like "*ts1-restore*") "restored tablespace link target is remapped: $($restoreLink.Target)"
Assert (Select-String -Quiet -Pattern 'restore_command' -Path "$Restore\postgresql.auto.conf") 'restore_command is set'

PgCtl $Restore start "-p $($PgPort + 1) -c archive_mode=off"
RecoveryWait ($PgPort + 1)
$actual = DataSummary ($PgPort + 1)
Assert ($actual -eq $expected) "restored data matches (expected $expected, actual $actual)"
PgCtl $Restore stop '-m fast'

Step 'delta restore repairs a damaged cluster'
$relation = Sql "select pg_relation_filepath('t2')"
[IO.File]::WriteAllBytes("$Restore\$relation", [byte[]]::new(8192))
Remove-Item "$Restore\postgresql.conf"
New-Item -ItemType File "$Restore\base\stray-file" | Out-Null
Pgbr restore "--pg1-path=$Restore" "--tablespace-map-all=$WorkPath\ts1-restore" --delta | Out-Null
Assert (-not (Test-Path "$Restore\base\stray-file")) 'delta restore removed stray file'
Assert (Test-Path "$Restore\postgresql.conf") 'delta restore restored missing file'
PgCtl $Restore start "-p $($PgPort + 1) -c archive_mode=off"
RecoveryWait ($PgPort + 1)
$actual = DataSummary ($PgPort + 1)
Assert ($actual -eq $expected) "delta restored data matches (expected $expected, actual $actual)"
PgCtl $Restore stop '-m fast'

####################################################################################################################################
# Maintenance
####################################################################################################################################
Step 'expire with retention'
Pgbr backup --type=full | Out-Null
Pgbr backup --type=full | Out-Null
$info = Pgbr info --output=json | ConvertFrom-Json
Assert ((@($info[0].backup | Where-Object type -eq 'full')).Count -eq 2) 'expire retained two full backups'

Step 'stop prevents archiving and start allows it again'
Pgbr stop | Out-Null
$ErrorActionPreference = 'Continue'
$output = & $Pgbackrest "--config=$Config" "--stanza=$Stanza" archive-push "$Primary\pg_wal\000000010000000000000001" 2>&1 |
    Out-String
Assert ($LASTEXITCODE -eq 62) "archive-push fails while stopped: $output"
$ErrorActionPreference = 'Stop'
Pgbr start | Out-Null
Pgbr check | Out-Null

Write-Host "PASSED $TestTotal tests" -ForegroundColor Green
}
catch {
    # Show the logs that explain most failures
    foreach ($log in @(Get-ChildItem "$WorkPath\log\*.log", "$WorkPath\*.log" -ErrorAction SilentlyContinue)) {
        Write-Host "--- $($log.FullName) (last 40 lines)"
        Get-Content $log.FullName -Tail 40 | Write-Host
    }

    throw
}
finally {
    foreach ($data in $Primary, $Restore) {
        if (Test-Path "$data\postmaster.pid") { & "$PgBin\pg_ctl.exe" -D $data -m fast stop 2>&1 | Out-Null }
    }

    # Processes started by the server for connections end with it
    if ($Server -ne $null -and -not $Server.HasExited) { Stop-Process -Id $Server.Id -Force }
}
