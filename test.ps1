# test.ps1 - smoke test for mount.filsys.exe on Windows, the steps of test.sh:
# read, write, rename, delete, truncate, persistence, read-only.  Needs WinFsp.
#
#   powershell -ExecutionPolicy Bypass -File test.ps1 [-Dir DIR] [-Image V7IMAGE]
#
# DIR holds mount.filsys.exe, mkfs.filsys.exe and fsck.filsys.exe (default: the
# directory of this script).  V7IMAGE is a V7 system disk (rp06-0.disk from
# fetch.sh), used through a copy; without it the tests run on a new filesystem
# and the reading of a historical disk is not tested.
#
# SPDX-License-Identifier: ISC
param([string]$Dir = $PSScriptRoot, [string]$Image = '', [uint32]$SendCtrlC = 0)

if ($SendCtrlC) {
    # The unmount: Ctrl-C to the console of the mount program.  In a process of
    # its own, because it has to leave its console to do this.
    $k = Add-Type -Namespace Filsys -Name Con -PassThru -MemberDefinition @'
[DllImport("kernel32.dll")] public static extern bool FreeConsole();
[DllImport("kernel32.dll")] public static extern bool AttachConsole(uint pid);
[DllImport("kernel32.dll")] public static extern bool SetConsoleCtrlHandler(IntPtr h, bool add);
[DllImport("kernel32.dll")] public static extern bool GenerateConsoleCtrlEvent(uint ev, uint group);
'@
    [void]$k::FreeConsole()
    if (-not $k::AttachConsole($SendCtrlC)) { exit 1 }
    [void]$k::SetConsoleCtrlHandler([IntPtr]::Zero, $true)
    if (-not $k::GenerateConsoleCtrlEvent(0, 0)) { exit 1 }
    exit 0
}

$ErrorActionPreference = 'Stop'
$Dir = (Resolve-Path $Dir).Path
if ($Image) { $Image = (Resolve-Path $Image).Path }
$mount = Join-Path $Dir 'mount.filsys.exe'
$work = Join-Path $env:TEMP ("filsys-test-" + $PID)
New-Item -ItemType Directory $work | Out-Null
$log = Join-Path $work 'mount.log'
$script:proc = $null

$letter = 'XWVUTSRQP'.ToCharArray() | Where-Object { -not (Test-Path "${_}:\") } | Select-Object -First 1
if (-not $letter) { throw 'no free drive letter' }
$drive = "${letter}:"

function Fail($why) {
    Write-Host "  FAIL: $why"
    if (Test-Path $log) { Get-Content $log | Write-Host }
    throw "test failed: $why"
}
function Ok($what) { Write-Host "  ok: $what" }
function Check($cond, $what) { if ($cond) { Ok $what } else { Fail $what } }

function Start-Filsys($options, $img, $point) {
    $script:proc = Start-Process $mount -ArgumentList "-v v7 -f $options `"$img`" `"$point`"" `
        -PassThru -WindowStyle Hidden -RedirectStandardError $log -RedirectStandardOutput "$log.out"
    $null = $script:proc.Handle          # or ExitCode is not kept
    for ($i = 0; $i -lt 100; $i++) {
        if (Test-Path "$point\") { return }
        if ($script:proc.HasExited) { Fail "mount exited $($script:proc.ExitCode)" }
        Start-Sleep -Milliseconds 100
    }
    Fail "$point did not appear"
}

function Stop-Filsys {
    $host_exe = (Get-Process -Id $PID).Path
    & $host_exe -NoProfile -ExecutionPolicy Bypass -File $PSCommandPath -SendCtrlC $script:proc.Id
    if ($LASTEXITCODE) { Fail 'could not send Ctrl-C' }
    if (-not $script:proc.WaitForExit(20000)) { Fail 'the mount program did not stop' }
    if ($script:proc.ExitCode) { Fail "the mount program exited $($script:proc.ExitCode)" }
    $script:proc = $null
}

function Refused($block) { try { & $block; return $false } catch { return $true } }

function Fsck($img) {
    $out = & (Join-Path $Dir 'fsck.filsys.exe') -v v7 -n $img
    if ($LASTEXITCODE -or -not ($out -match 'dup=0 .*errors=0')) {
        $out | Write-Host
        Fail 'fsck'
    }
    Ok 'fsck finds no errors and no duplicate blocks'
}

try {
    $copy = Join-Path $work 'copy.disk'
    if ($Image) {
        Write-Host '== mount read-only on the historical disk =='
        Copy-Item $Image $copy
        Start-Filsys '-r' $copy $drive
        Check ((Get-Content "$drive\etc\passwd" -TotalCount 1) -like 'root:*') 'read /etc/passwd'
        Check (@(Get-ChildItem "$drive\bin").Count -gt 10) 'list /bin'
        Stop-Filsys
    } else {
        Write-Host '== no -Image: a new filesystem, the historical disk is not tested =='
        & (Join-Path $Dir 'mkfs.filsys.exe') -v v7 $copy 20000 | Out-Null
        if ($LASTEXITCODE) { Fail 'mkfs' }
    }

    Write-Host '== mount read-write =='
    Start-Filsys '' $copy $drive
    Check (Test-Path "$drive\") "mounted on $drive"
    New-Item -ItemType Directory "$drive\t" | Out-Null
    Set-Content "$drive\t\host.txt" 'hello v7'
    Check ((Get-Content "$drive\t\host.txt") -eq 'hello v7') 'write and read'
    Set-Content "$drive\t\persist.txt" 'persist me'
    New-Item -ItemType Directory "$drive\t\subdir" | Out-Null
    Check (Test-Path "$drive\t\subdir" -PathType Container) 'mkdir'
    Move-Item "$drive\t\host.txt" "$drive\t\subdir\moved.txt"
    Check ((Get-Content "$drive\t\subdir\moved.txt") -eq 'hello v7') 'rename into a directory'
    Set-Content "$drive\t\subdir\other" 'replaced'
    Move-Item -Force "$drive\t\subdir\moved.txt" "$drive\t\subdir\other"
    Check ((Get-Content "$drive\t\subdir\other") -eq 'hello v7') 'rename over a file'
    Remove-Item "$drive\t\subdir\other"
    Check (-not (Test-Path "$drive\t\subdir\other")) 'unlink'
    Remove-Item "$drive\t\subdir"
    Check (-not (Test-Path "$drive\t\subdir")) 'rmdir'

    # past the direct and single-indirect blocks of V7
    $bytes = New-Object byte[] 300000
    (New-Object Random 7).NextBytes($bytes)
    [IO.File]::WriteAllBytes("$drive\t\big", $bytes)
    $back = [IO.File]::ReadAllBytes("$drive\t\big")
    Check ([Convert]::ToBase64String($back) -eq [Convert]::ToBase64String($bytes)) 'a 300000-byte file reads back'

    $f = [IO.File]::Open("$drive\t\big", 'Open', 'ReadWrite')
    foreach ($size in 60000, 30000, 45000, 1000, 40000) { $f.SetLength($size) }
    $f.Close()
    Check ((Get-Item "$drive\t\big").Length -eq 40000) 'truncate, shorter and longer'
    $me = [Security.Principal.WindowsIdentity]::GetCurrent().Name
    Check ((Get-Acl "$drive\t\big").Owner -eq $me) 'files are shown as the mounting user''s'
    Stop-Filsys
    Fsck $copy

    Write-Host '== persistence across a remount, read-only, on a directory =='
    $point = Join-Path $work 'mnt'
    Start-Filsys '-r' $copy $point
    Check ((Get-Content "$point\t\persist.txt") -eq 'persist me') 'the file survived'
    Check (Refused { Set-Content "$point\t\new" x }) 'a write is refused'
    Stop-Filsys

    Write-Host '== owners=disk and noperm =='
    Start-Filsys '-r -o owners=disk' $copy $drive
    Check ((Get-Acl "$drive\t\persist.txt").Owner -ne $me) 'owners=disk does not claim the files'
    Stop-Filsys
    Start-Filsys '-o noperm' $copy $drive
    Check ((Get-Content "$drive\t\persist.txt") -eq 'persist me') 'noperm reads'
    Check (Refused { Set-Content "$drive\t\new" x }) 'noperm refuses writes'
    Stop-Filsys

    Write-Host 'PASS'
} finally {
    if ($script:proc -and -not $script:proc.HasExited) { Stop-Process -Id $script:proc.Id -Force }
    Remove-Item -Recurse -Force $work -ErrorAction SilentlyContinue
}
