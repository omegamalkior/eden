# SPDX-License-Identifier: GPL-3.0-or-later
# Adds save states to YOUR copy of Eden: downloads the official source to this PC, applies the edits
# in ..\source, builds it here and swaps the result into your Eden folder. ASCII only, PowerShell 5.1.
[CmdletBinding()]
param(
    [Parameter(Position = 0)][string]$EdenPath = '',  # Eden folder or its eden.exe
    [string]$WorkDir = '',        # where source, tools cache and build go (default: "work" next to the patcher)
    [switch]$Undo,                # put the original eden.exe back
    [switch]$CheckOnly,           # check Eden and the tools and download the source, then stop
    [switch]$NonInteractive,      # never ask anything
    [switch]$Yes,                 # answer yes to installing missing tools
    [switch]$NoPgo,               # build without Eden's optimisation profile (slower emulator)
    [int]$Jobs = 0,               # parallel compile jobs (default: from CPU and memory)
    [string]$ClangDir = '',       # folder with a clang-cl.exe to use instead of Clang 21
    [string]$SourceDir = ''       # patch data (default: ..\source)
)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
. (Join-Path $PSScriptRoot 'Lib.ps1')

# ---- what this patcher is made for
$BaseTag     = 'v0.2.1'
$BaseCommit  = '58c1e20ee58efa3900ba616207d460886214480b'
$SourceUrl   = 'https://git.eden-emu.dev/eden-emu/eden.git'
# The optimisation profile that the Eden project publishes for its own builds (pinned by hash).
$PgoUrl      = 'https://github.com/Eden-CI/PGO/releases/download/v020525/eden.profdata'
$PgoSha      = '777dd9aefb9427ed08a642b02998f32c5ac120e5d32611d8f21cf1f4e68cee57'
# Eden v0.2.1 does not compile with every Clang (version 23 rejects it), so exactly this one is used.
# If it is not installed, a private copy goes into the work folder and nothing on the PC changes.
$ClangMajor  = 21
$ClangUrl    = 'https://github.com/llvm/llvm-project/releases/download/llvmorg-21.1.8/clang%2Bllvm-21.1.8-x86_64-pc-windows-msvc.tar.xz'
$ClangSha    = '749d22f565fcd5718dbed06512572d0e5353b502c03fe1f7f17ee8b8aca21a47'
$ClangTop    = 'clang+llvm-21.1.8-x86_64-pc-windows-msvc'
$NeedFreeGB  = 8
$Recipe      = '1'                # change when the build options below change: forces a new build

$Root = Split-Path -Parent $PSScriptRoot
if (-not $SourceDir) { $SourceDir = Join-Path $Root 'source' }
$script:LockStream = $null

function Say([string]$Text) { Write-Host $Text }
function Step([string]$Text) { Write-Host ''; Write-Host "== $Text" -ForegroundColor Cyan }

# Runs a program, sends all its output to a log file and returns the exit code.
function Invoke-Logged([string]$Exe, [string[]]$Arguments, [string]$Log, [string]$Cwd, [string]$Label = '') {
    $line = '"' + $Exe + '"'
    foreach ($a in $Arguments) { if ($a -match '[\s&()^;,=]') { $line += ' "' + $a + '"' } else { $line += ' ' + $a } }
    $psi = New-Object Diagnostics.ProcessStartInfo
    $psi.FileName = Join-Path $env:SystemRoot 'System32\cmd.exe'
    $psi.Arguments = '/d /s /c "' + $line + ' >> "' + $Log + '" 2>&1 <nul"'
    $psi.WorkingDirectory = $Cwd
    $psi.UseShellExecute = $false
    $p = [Diagnostics.Process]::Start($psi)
    $shown = -1; $watch = [Diagnostics.Stopwatch]::StartNew()
    while (-not $p.WaitForExit(2000)) {
        if (-not $Label) { continue }
        $tail = Get-LogTail $Log 4096
        $m = [regex]::Matches($tail, '\[(\d+)/(\d+)\]')
        if (-not $m.Count) { continue }
        $n = [int]$m[$m.Count - 1].Groups[1].Value; $all = [int]$m[$m.Count - 1].Groups[2].Value
        $pct = [int][math]::Floor(100 * $n / [math]::Max(1, $all))
        $quiet = $NonInteractive -and ($pct - $shown) -lt 10
        if ($pct -ne $shown -and -not $quiet) {
            $shown = $pct
            Say ('   {0}: {1}%  (step {2} of {3}, {4:N0} min so far)' -f $Label, $pct, $n, $all, $watch.Elapsed.TotalMinutes)
        }
    }
    return $p.ExitCode
}

function Get-LogTail([string]$Log, [int]$Size) {
    if (-not (Test-Path -LiteralPath $Log)) { return '' }
    $fs = [IO.File]::Open($Log, 'Open', 'Read', 'ReadWrite')
    try {
        $take = [int][math]::Min($Size, $fs.Length)
        [void]$fs.Seek(-$take, 'End')
        $buf = New-Object byte[] $take
        $got = $fs.Read($buf, 0, $take)
        return [Text.Encoding]::UTF8.GetString($buf, 0, $got)
    }
    finally { $fs.Dispose() }
}

function Confirm-Yes([string]$Question) {
    if ($Yes) { return $true }
    if ($NonInteractive) { return $false }
    return (Read-Host "$Question (y/n)") -match '^\s*y'
}

# ---- 1. your Eden

function Resolve-EdenDir([string]$Path) {
    $p = $Path.Trim().Trim('"').Trim()
    if (-not $p) { Stop-Plain 'No Eden folder was given.' 'Drag your Eden folder (or its eden.exe) onto Patch-Eden.bat.' }
    if (-not (Test-Path -LiteralPath $p)) { Stop-Plain "This path does not exist: $p" 'Drag your Eden folder (or its eden.exe) onto Patch-Eden.bat.' }
    $item = Get-Item -LiteralPath $p -Force
    if ($item.PSIsContainer) { $dir = $item.FullName }
    elseif ($item.Name -eq 'eden.exe') { $dir = $item.DirectoryName }
    else { Stop-Plain "That is not Eden: $($item.Name)" 'Choose the folder that has eden.exe in it, or eden.exe itself.' }
    $dir = $dir.TrimEnd('\')
    if (-not (Test-Path -LiteralPath (Join-Path $dir 'eden.exe')) -and -not (Test-Path -LiteralPath (Join-Path $dir 'eden.exe.swap'))) {
        Stop-Plain "There is no eden.exe in $dir" 'Choose the folder that has eden.exe in it.'
    }
    return $dir
}

# ---- 2. the work folder

function Initialize-WorkDir([string]$EdenDir) {
    $w = $WorkDir
    $bad = '[^A-Za-z0-9_.:\\-]'
    if (-not $w) {
        $w = Join-Path $Root 'work'
        if ($w -match $bad -or $w.Length -gt 40) {
            $w = Join-Path ((Split-Path -Qualifier $Root) + '\') 'EdenSaveStateWork'
            Say "   The patcher sits in a folder whose name the build tools cannot handle, so it works in $w"
        }
    }
    $w = [IO.Path]::GetFullPath($w).TrimEnd('\')
    if ($w -match $bad -or $w.Length -gt 40) {
        Stop-Plain "The build tools cannot work in this folder: $w" 'Use a short path with only plain letters, digits, - and _, for example -WorkDir C:\EdenWork.'
    }
    try { foreach ($d in $w, "$w\logs", "$w\output") { [void][IO.Directory]::CreateDirectory($d) } }
    catch { Stop-Plain "Cannot create the work folder $w" 'Choose another one with -WorkDir, for example -WorkDir C:\EdenWork.' }
    try { $script:LockStream = [IO.File]::Open("$w\patcher.lock", 'OpenOrCreate', 'ReadWrite', 'None') }
    catch { Stop-Plain 'The patcher is already running in another window.' 'Wait for that one to finish.' }
    return $w
}

function Assert-FreeSpace([string]$Dir, [double]$NeedGB) {
    $free = (New-Object IO.DriveInfo ([IO.Path]::GetPathRoot($Dir))).AvailableFreeSpace / 1GB
    if ($free -lt $NeedGB) {
        Stop-Plain ('Not enough free space on {0} ({1:N0} GB free, about {2:N0} GB needed).' -f [IO.Path]::GetPathRoot($Dir), $free, $NeedGB) `
            'Free up space, or use another drive with -WorkDir, for example -WorkDir D:\EdenWork.'
    }
}

# ---- 3. build tools

function Update-PathFromRegistry {
    $have = @($env:Path -split ';' | Where-Object { $_ })
    foreach ($scope in 'Machine', 'User') {
        foreach ($d in @([Environment]::GetEnvironmentVariable('Path', $scope) -split ';')) {
            if ($d -and $have -notcontains $d) { $have += $d }
        }
    }
    $env:Path = $have -join ';'
}

function Find-Program([string]$Name, [string[]]$Places) {
    foreach ($d in $Places) { if ($d -and (Test-Path -LiteralPath (Join-Path $d $Name))) { return (Join-Path $d $Name) } }
    $c = Get-Command $Name -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($c) { return $c.Source }
    return $null
}

function Get-ToolVersion([string]$Exe, [string[]]$Arguments) {
    $old = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
    try { $o = (& $Exe @Arguments 2>$null | Out-String) } catch { $o = '' } finally { $ErrorActionPreference = $old }
    if ($o -match '(\d+)\.(\d+)(\.(\d+))?') { return [version]("{0}.{1}.{2}" -f $matches[1], $matches[2], [int]$matches[4]) }
    return [version]'0.0.0'
}

function Find-VisualStudio {
    $where = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path -LiteralPath $where)) { return $null }
    $found = @(& $where -latest -products '*' -version '[17.0,18.0)' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath)
    foreach ($v in $found) { if ($v -and (Test-Path -LiteralPath "$v\VC\Auxiliary\Build\vcvars64.bat")) { return $v } }
    return $null
}

function Test-WindowsSdk {
    $kits = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\Include'
    return @(Get-ChildItem $kits -Directory -ErrorAction SilentlyContinue | Where-Object { Test-Path "$($_.FullName)\um\windows.h" }).Count -gt 0
}

function Find-Tools([string]$Work) {
    $pf = $env:ProgramFiles
    $t = @{}
    $t.Git = Find-Program 'git.exe' @("$pf\Git\cmd")
    $t.CMake = Find-Program 'cmake.exe' @("$pf\CMake\bin")
    if ($t.CMake -and (Get-ToolVersion $t.CMake @('--version')) -lt [version]'3.22.0') { $t.CMake = $null }
    $t.Ninja = Find-Program 'ninja.exe' @("$env:LOCALAPPDATA\Microsoft\WinGet\Links", "$pf\WinGet\Links")
    $t.VS = Find-VisualStudio
    if ($t.VS -and -not (Test-WindowsSdk)) { $t.VS = $null }
    $t.Clang = $null
    $c = $null
    if ($ClangDir) { $c = Join-Path $ClangDir 'clang-cl.exe' } else { $c = Find-Program 'clang-cl.exe' @("$Work\clang\$ClangTop\bin", "$pf\LLVM\bin") }
    if ($c -and (Test-Path -LiteralPath $c) -and (Test-Path -LiteralPath (Join-Path (Split-Path -Parent $c) 'lld-link.exe'))) {
        $t.ClangVersion = Get-ToolVersion $c @('--version')
        if ($ClangDir -or $t.ClangVersion.Major -eq $ClangMajor) { $t.Clang = $c }
    }
    # Only the shader compiler of the Vulkan SDK is used. Newer SDKs may ship it as glslang.exe only.
    $sdk = @()
    if ($env:VULKAN_SDK) { $sdk += "$env:VULKAN_SDK\Bin" }
    foreach ($r in 'C:\VulkanSDK', "$pf\VulkanSDK") {
        $sdk += @(Get-ChildItem $r -Directory -ErrorAction SilentlyContinue | Sort-Object Name -Descending | ForEach-Object { "$($_.FullName)\Bin" })
    }
    $t.Glslang = Find-Program 'glslangValidator.exe' $sdk
    if (-not $t.Glslang) { $t.Glslang = Find-Program 'glslang.exe' $sdk }
    return $t
}

$VsParts = '--quiet --wait --norestart --add Microsoft.VisualStudio.Component.VC.Tools.x86.x64 --add Microsoft.VisualStudio.Component.Windows11SDK.22621'
$ToolList = @(
    @{ Key = 'Git';     Name = 'Git';                               Id = 'Git.Git';            Page = 'https://git-scm.com/download/win' }
    @{ Key = 'CMake';   Name = 'CMake (3.22 or newer)';             Id = 'Kitware.CMake';      Page = 'https://cmake.org/download/' }
    @{ Key = 'Ninja';   Name = 'Ninja';                             Id = 'Ninja-build.Ninja';  Page = 'https://ninja-build.org/' }
    @{ Key = 'VS';      Name = 'Visual Studio 2022 C++ Build Tools (largest, several GB)'; Id = 'Microsoft.VisualStudio.2022.BuildTools'
       Extra = @('--override', $VsParts); Page = 'https://aka.ms/vs/17/release/vs_BuildTools.exe' }
    @{ Key = 'Glslang'; Name = 'Vulkan SDK';                        Id = 'KhronosGroup.VulkanSDK'; Page = 'https://vulkan.lunarg.com/sdk/home#windows' }
)

function Install-VsParts([string]$Log) {
    # Visual Studio 2022 is there but without the C++ tools: winget would call it installed, so ask its own installer.
    $base = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer'
    if (-not (Test-Path -LiteralPath "$base\vswhere.exe") -or -not (Test-Path -LiteralPath "$base\setup.exe")) { return $false }
    $path = @(& "$base\vswhere.exe" -latest -products '*' -version '[17.0,18.0)' -property installationPath)[0]
    if (-not $path) { return $false }
    $arg = "modify --installPath `"$path`" " + ($VsParts -replace '--wait ', '')
    'setup.exe ' + $arg | Add-Content $Log
    $p = Start-Process "$base\setup.exe" -ArgumentList $arg -Verb RunAs -Wait -PassThru
    "exit $($p.ExitCode)" | Add-Content $Log
    return $true
}

# Downloads a file that must have exactly the given checksum. An interrupted download continues.
function Get-Pinned([string]$Url, [string]$Sha, [string]$To, [string]$What, [string]$Else, [string]$Log) {
    if ((Test-Path -LiteralPath $To) -and (Get-FileSha $To) -eq $Sha) { return }
    Say "   Downloading $What ..."
    $curl = Join-Path $env:SystemRoot 'System32\curl.exe'
    $part = "$To.part"
    foreach ($try in 1..3) {
        if (Test-Path -LiteralPath $curl) {
            [void](Invoke-Logged $curl @('-sS', '-L', '--fail', '--retry', '3', '-C', '-', '-o', $part, $Url) $Log (Split-Path -Parent $To))
        }
        else {
            [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
            try { Invoke-WebRequest -Uri $Url -OutFile $part -UseBasicParsing } catch { $_.Exception.Message | Add-Content $Log }
        }
        if (-not (Test-Path -LiteralPath $part)) { Start-Sleep -Seconds 3; continue }
        if ((Get-FileSha $part) -eq $Sha) {
            if (Test-Path -LiteralPath $To) { [IO.File]::Delete($To) }
            [IO.File]::Move($part, $To)
            return
        }
        # Third try from zero, in case what is there is damaged and not just incomplete.
        if ($try -eq 2) { [IO.File]::Delete($part) }
        Start-Sleep -Seconds 3
    }
    Stop-Plain "Could not download $What." "Check your internet connection and run the patcher again. $Else Details: $Log"
}

function Get-PrivateClang([string]$Work, [string]$CMake) {
    $dir = "$Work\clang"; $tar = "$dir\clang.tar.xz"
    [void][IO.Directory]::CreateDirectory($dir)
    Get-Pinned $ClangUrl $ClangSha $tar "the Clang $ClangMajor compiler from the LLVM project (about 900 MB)" '' "$Work\logs\download.log"
    Say '   Unpacking it ...'
    # Unpacked aside and then moved, so that a half unpacked compiler is never used.
    $aside = "$dir\unpack"
    foreach ($d in $aside, "$dir\$ClangTop") { if (Test-Path -LiteralPath $d) { Remove-Item -LiteralPath $d -Recurse -Force } }
    [void][IO.Directory]::CreateDirectory($aside)
    $want = @(foreach ($n in 'clang-cl', 'clang', 'clang-scan-deps', 'lld-link', 'llvm-lib', 'llvm-ar', 'llvm-ranlib', 'llvm-nm', 'llvm-mt', 'llvm-rc') { "$ClangTop/bin/$n.exe" })
    $want += "$ClangTop/lib/clang"
    $code = Invoke-Logged $CMake (@('-E', 'tar', 'xf', $tar, '--') + $want) "$Work\logs\tools.log" $aside
    if ($code -ne 0) { Stop-Plain 'The Clang compiler could not be unpacked.' "Check the free disk space and run the patcher again. Details: $Work\logs\tools.log" }
    [IO.Directory]::Move("$aside\$ClangTop", "$dir\$ClangTop")
    [IO.Directory]::Delete($aside)
    [IO.File]::Delete($tar)
}

function Get-Tools([string]$Work) {
    $t = Find-Tools $Work
    $missing = @($ToolList | Where-Object { -not $t[$_.Key] })
    if ($missing.Count) {
        Say '   These free tools are needed to build Eden and are missing on this PC:'
        foreach ($m in $missing) { Say "     - $($m.Name)" }
        $links = ($missing | ForEach-Object { "$($_.Name): $($_.Page)" }) -join "`n        "
        $winget = Find-Program 'winget.exe' @()
        if (-not $winget) { Stop-Plain 'Build tools are missing, and winget (the Windows app installer) is not on this PC.' "Install them yourself, then run the patcher again:`n        $links" }
        if (-not (Confirm-Yes '   Install them now from their official sources? This also accepts their licences. Windows may ask for permission')) {
            Stop-Plain 'Build tools are missing.' "Run the patcher again and answer y, or install them yourself:`n        $links"
        }
        $log = "$Work\logs\tools.log"
        foreach ($m in $missing) {
            Say "   Installing $($m.Name) ..."
            if ($m.Key -eq 'VS' -and (Install-VsParts $log)) { continue }
            $a = @('install', '-e', '--id', $m.Id, '--source', 'winget', '--silent', '--accept-package-agreements', '--accept-source-agreements', '--disable-interactivity')
            if ($m.Extra) { $a += $m.Extra }
            $code = Invoke-Logged $winget $a $log $Work
            "$($m.Id) exit $code" | Add-Content $log
        }
        Update-PathFromRegistry
        $t = Find-Tools $Work
        $still = @($ToolList | Where-Object { -not $t[$_.Key] })
        if ($still.Count) {
            $links = ($still | ForEach-Object { "$($_.Name): $($_.Page)" }) -join "`n        "
            Stop-Plain "Not installed yet: $(($still | ForEach-Object { $_.Name }) -join ', ')." "Restart the PC and run the patcher again. If it stays the same, install by hand:`n        $links"
        }
    }
    if (-not $t.Clang) {
        if ($ClangDir) { Stop-Plain "There is no usable clang-cl.exe with lld-link.exe in $ClangDir" 'Leave out -ClangDir to let the patcher get the right one.' }
        Get-PrivateClang $Work $t.CMake
        $t = Find-Tools $Work
        if (-not $t.Clang) { Stop-Plain 'The downloaded Clang compiler does not start.' "Delete $Work\clang and run the patcher again." }
    }
    Say ("   OK: Git, CMake, Ninja, Visual Studio Build Tools, Clang {0}, shader compiler" -f $t.ClangVersion)
    return $t
}

# Loads the Visual Studio build settings into this process only.
function Import-VcVars([string]$Vs) {
    $psi = New-Object Diagnostics.ProcessStartInfo
    $psi.FileName = Join-Path $env:SystemRoot 'System32\cmd.exe'
    $psi.Arguments = '/d /s /c ""' + "$Vs\VC\Auxiliary\Build\vcvars64.bat" + '" >nul 2>&1 && set"'
    $psi.UseShellExecute = $false; $psi.RedirectStandardOutput = $true
    # A short PATH: vcvars fails with very long ones.
    $short = "$env:SystemRoot\System32;$env:SystemRoot;$env:SystemRoot\System32\WindowsPowerShell\v1.0;${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer"
    $psi.EnvironmentVariables['PATH'] = $short
    $p = [Diagnostics.Process]::Start($psi)
    $out = $p.StandardOutput.ReadToEnd(); $p.WaitForExit()
    $ok = $false
    foreach ($l in $out -split "`r?`n") {
        if ($l -notmatch '^([^=]+)=(.*)$') { continue }
        $n = $matches[1]; $v = $matches[2]
        if ($n -eq 'Path') { $env:Path = $v.Replace(";$short", '') + ';' + $env:Path }
        elseif ($n -match '^(INCLUDE|EXTERNAL_INCLUDE|LIB|LIBPATH|VC.*|VS.*|Windows.*|UCRT.*|UniversalCRT.*|Platform|DevEnvDir|ExtensionSdkDir|Framework.*)$') {
            [Environment]::SetEnvironmentVariable($n, $v, 'Process')
            if ($n -eq 'VCToolsInstallDir') { $ok = $true }
        }
    }
    if (-not $ok) { Stop-Plain 'The Visual Studio Build Tools do not start correctly.' 'Open "Visual Studio Installer", choose Repair for Build Tools 2022, then run the patcher again.' }
}

# ---- 4. the official source

function Invoke-Git([string[]]$Arguments, [string]$Tree, [string]$Log) {
    ('git ' + ($Arguments -join ' ')) | Add-Content $Log
    return Invoke-Logged $script:Tools.Git (@('-C', $Tree) + $Arguments) $Log $Tree
}

function Read-Git([string[]]$Arguments, [string]$Tree) {
    $old = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
    try { $o = @(& $script:Tools.Git -C $Tree @Arguments 2>$null); return [pscustomobject]@{ Ok = ($LASTEXITCODE -eq 0); Lines = $o; First = "$($o | Select-Object -First 1)" } }
    finally { $ErrorActionPreference = $old }
}

function Get-EdenSource([string]$Work) {
    $tree = "$Work\eden"; $log = "$Work\logs\source.log"
    [void][IO.Directory]::CreateDirectory($tree)
    if (-not (Test-Path -LiteralPath "$tree\.git\HEAD")) {
        if ((Invoke-Git @('init', '-q') $tree $log) -ne 0) { Stop-Plain 'Git could not prepare the source folder.' "Details: $log" }
    }
    # Left behind if an earlier run was stopped; the patcher lock proves that no other run is active.
    foreach ($l in 'index.lock', 'shallow.lock', 'HEAD.lock', 'config.lock') { if (Test-Path -LiteralPath "$tree\.git\$l") { [IO.File]::Delete("$tree\.git\$l") } }
    foreach ($kv in @(@('core.autocrlf', 'false'), @('core.eol', 'lf'), @('core.longpaths', 'true'), @('core.fsmonitor', 'false'))) {
        [void](Invoke-Git (@('config') + $kv) $tree $log)
    }
    $env:GIT_TERMINAL_PROMPT = '0'
    $have = Read-Git @('rev-parse', '--verify', '-q', "$BaseCommit^{tree}") $tree
    if (-not $have.Ok) {
        Say "   Downloading the official source of Eden $BaseTag from git.eden-emu.dev ..."
        $ok = $false
        foreach ($try in 1..3) {
            if ((Invoke-Git @('fetch', '-q', '--depth', '1', '--no-tags', $SourceUrl, $BaseCommit) $tree $log) -eq 0) { $ok = $true; break }
            if ($try -lt 3) { Start-Sleep -Seconds 5 }
        }
        if (-not $ok) { Stop-Plain "The Eden source could not be downloaded from Eden's server." "Check your internet connection and try again later. Details: $log" }
        $got = Read-Git @('rev-parse', 'FETCH_HEAD') $tree
        if ($got.First -ne $BaseCommit) { Stop-Plain "Eden's server sent a different version than the expected one." 'Nothing was used from it. Try again later.' }
    }
    $head = Read-Git @('rev-parse', '--verify', '-q', 'HEAD') $tree
    if ($head.First -ne $BaseCommit) {
        if ((Invoke-Git @('checkout', '-q', '-f', '--detach', $BaseCommit) $tree $log) -ne 0) { Stop-Plain 'The Eden source could not be unpacked.' "Check the free disk space. Details: $log" }
        $head = Read-Git @('rev-parse', 'HEAD') $tree
        if ($head.First -ne $BaseCommit) { Stop-Plain 'The unpacked Eden source is not the expected version.' "Delete $tree and run the patcher again." }
    }
    Say "   OK: official source, commit $($BaseCommit.Substring(0, 10)) (checked)"
    return $tree
}

# Our own mark in the version text, so that a patched Eden never looks like an official one.
function Write-VersionFiles([string]$Tree) {
    $want = @{ 'GIT-COMMIT' = $BaseCommit; 'GIT-REFSPEC' = $BaseTag; 'GIT-TAG' = $BaseTag; 'GIT-RELEASE' = "$BaseTag-savestates" }
    foreach ($k in $want.Keys) {
        $p = Join-Path $Tree $k
        if (-not (Test-Path -LiteralPath $p) -or [IO.File]::ReadAllText($p) -ne $want[$k]) { [IO.File]::WriteAllText($p, $want[$k]) }
    }
}

function Update-Source($Patch, [string]$Tree, [string]$Log) {
    # What git sees as changed must be exactly our files, all finished; anything else starts from a clean tree.
    $mine = @{}
    foreach ($f in $Patch.Files) { $mine[[string]$f.path] = 1 }
    foreach ($f in $Patch.NewFiles) { $mine[[string]$f.path] = 1 }
    $changed = Read-Git @('-c', 'core.quotepath=false', 'status', '--porcelain', '--untracked-files=all') $Tree
    $stray = @($changed.Lines | Where-Object { $_ } | ForEach-Object { $_.Substring(3) } | Where-Object { $_ -notmatch '^GIT-(COMMIT|REFSPEC|TAG|RELEASE)$' -and -not $mine.ContainsKey($_) })
    $rows = @(Get-TreeState $Patch $Tree)
    $bad = @($rows | Where-Object { $_.State -eq 'bad' -or $_.State -eq 'missing' })
    if (-not $changed.Ok -or $stray.Count -or $bad.Count) {
        Say '   Setting the source back to the official state first ...'
        $a = Invoke-Git @('reset', '-q', '--hard', $BaseCommit) $Tree $Log
        $b = Invoke-Git @('clean', '-fdq', '-e', 'GIT-*') $Tree $Log
        if ($a -ne 0 -or $b -ne 0) { Stop-Plain 'The source folder could not be cleaned.' "Delete $Tree and run the patcher again." }
    }
    $r = Invoke-Patch $Patch $Tree
    if ($r.Written) { Say "   OK: $($r.Written) of $($r.Total) files changed, every result checked" }
    else { Say "   OK: all $($r.Total) files were already done" }
}

# ---- 5. build

function Get-PgoProfile([string]$Work) {
    $p = "$Work\eden.profdata"
    Get-Pinned $PgoUrl $PgoSha $p "Eden's optimisation profile" 'Or add -NoPgo (works, but the emulator will be slower).' "$Work\logs\download.log"
    return $p
}

function Test-Avx2 {
    Add-Type -Namespace EdenPatch -Name Cpu -MemberDefinition '[DllImport("kernel32.dll")] public static extern bool IsProcessorFeaturePresent(uint f);'
    return [EdenPatch.Cpu]::IsProcessorFeaturePresent(40)
}

function Get-CompilerFlags([string]$Work) {
    $flags = @('-mtune=generic')
    if (Test-Avx2) { $flags = @('-march=x86-64-v3') + $flags }
    else { Say '   This processor has no AVX2: building for older processors.' }
    if (-not $NoPgo) {
        $prof = (Get-PgoProfile $Work) -replace '\\', '/'
        $pgo = @("-fprofile-use=$prof", '-Wno-backend-plugin', '-Wno-profile-instr-unprofiled', '-Wno-profile-instr-out-of-date')
        # Older compilers cannot read newer profiles: find out now, not after half an hour.
        [IO.File]::WriteAllText("$Work\probe.cpp", "int probe(int x) { return x + 1; }`n")
        $code = Invoke-Logged $script:Tools.Clang (@('-c') + $flags + $pgo + @('/Foprobe.obj', 'probe.cpp')) "$Work\logs\probe.log" $Work
        if ($code -ne 0) { Stop-Plain "This Clang version cannot use Eden's optimisation profile." "Leave out -ClangDir, or add -NoPgo (works, but the emulator will be slower). Details: $Work\logs\probe.log" }
        $flags += $pgo
    }
    return $flags -join ' '
}

function Get-JobCount {
    if ($Jobs -gt 0) { return $Jobs }
    $ram = (Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1GB
    return [int][math]::Max(1, [math]::Min([Environment]::ProcessorCount, [math]::Floor($ram / 1.5)))
}

function Get-FirstError([string]$Log) {
    $hit = Select-String -LiteralPath $Log -Pattern ':\s+(fatal )?error( C\d+)?:|error LNK|lld-link: error|CMake Error' | Select-Object -First 1
    if (-not $hit) { $hit = Select-String -LiteralPath $Log -Pattern 'FAILED:' | Select-Object -First 1 }
    if ($hit) { $t = $hit.Line.Trim(); return $t.Substring(0, [math]::Min(220, $t.Length)) }
    return ''
}

function Test-LogFor([string]$Log, [string]$Pattern) { return [bool](Select-String -LiteralPath $Log -Pattern $Pattern -Quiet) }

function Build-Eden([string]$Work, [string]$Tree) {
    $build = "$Work\build"
    $flags = Get-CompilerFlags $Work
    $fwd = { param($p) $p -replace '\\', '/' }
    $conf = @('-S', $Tree, '-B', $build, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release',
        "-DCMAKE_MAKE_PROGRAM=$(& $fwd $script:Tools.Ninja)",
        "-DCMAKE_C_COMPILER=$(& $fwd $script:Tools.Clang)", "-DCMAKE_CXX_COMPILER=$(& $fwd $script:Tools.Clang)",
        "-DCMAKE_C_FLAGS=$flags", "-DCMAKE_CXX_FLAGS=$flags",
        "-DGLSLANGVALIDATOR=$(& $fwd $script:Tools.Glslang)",
        '-DBUILD_TESTING=OFF', '-DYUZU_TESTS=OFF', '-DYUZU_CMD=OFF', '-DYUZU_ROOM_STANDALONE=OFF',
        '-DENABLE_QT_TRANSLATION=ON', '-DUSE_DISCORD_PRESENCE=ON', '-DENABLE_UPDATE_CHECKER=OFF')
    $confId = Get-Sha256Bytes ([Text.Encoding]::UTF8.GetBytes(($conf -join '|') + $script:Tools.ClangVersion))
    $mark = "$Work\configured.txt"
    $isDone = (Test-Path -LiteralPath $mark) -and (Test-Path -LiteralPath "$build\build.ninja") -and ([IO.File]::ReadAllText($mark) -eq $confId)
    if (-not $isDone) {
        if (Test-Path -LiteralPath $mark) { [IO.File]::Delete($mark) }
        # Settings from a different compiler or folder must not linger. Downloaded libraries stay in eden\.cache.
        if (Test-Path -LiteralPath "$build\CMakeCache.txt") { [IO.File]::Delete("$build\CMakeCache.txt") }
        if (Test-Path -LiteralPath "$build\CMakeFiles") { Remove-Item -LiteralPath "$build\CMakeFiles" -Recurse -Force }
        Say '   Preparing the build (downloads the libraries that Eden uses) ...'
        $log = "$Work\logs\configure.log"
        $code = 1
        foreach ($try in 1..2) {
            [IO.File]::WriteAllText($log, '')
            $code = Invoke-Logged $script:Tools.CMake $conf $log $Work
            if ($code -eq 0) { break }
        }
        if ($code -ne 0) { Stop-Plain "Preparing the build failed. $(Get-FirstError $log)" "Often a download that failed: check your internet connection and run the patcher again. Details: $log" }
        [IO.File]::WriteAllText($mark, $confId)
    }
    $j = Get-JobCount
    $log = "$Work\logs\build.log"
    foreach ($try in 1..3) {
        Say "   Compiling Eden with $j parallel jobs. This is the long part; you can keep using the PC."
        [IO.File]::WriteAllText($log, '')
        $code = Invoke-Logged $script:Tools.CMake @('--build', $build, '--target', 'yuzu', '--', '-j', "$j") $log $Work 'Compiling'
        if ($code -eq 0) { break }
        if ($j -gt 1 -and (Test-LogFor $log 'out of memory|bad_alloc|bad allocation|paging file|not enough memory')) {
            $j = [int][math]::Max(1, [math]::Floor($j / 2)); Say '   The PC ran out of memory. Trying again with fewer jobs ...'; continue
        }
        break
    }
    if ($code -ne 0) {
        $free = (New-Object IO.DriveInfo ([IO.Path]::GetPathRoot($Work))).AvailableFreeSpace / 1GB
        if ($free -lt 1) { Stop-Plain 'The disk is full.' 'Free up space and run the patcher again. It continues where it stopped.' }
        $why = Get-FirstError $log
        if (-not $why) { Stop-Plain "The build program stopped before it finished and gave no error (code $code). It may have been closed, or the PC ran short of memory." 'Run the patcher again. It continues where it stopped.' }
        Stop-Plain "Compiling failed: $why" "Run the patcher again (it continues where it stopped). If it fails at the same place, report it with $log"
    }
    return "$build\bin\eden.exe"
}

# ---- 6. the result

# Which DLLs does the new exe need that are not part of Windows? Returns the ones to put beside it.
function Get-NeededFiles([string]$Exe, [string]$EdenDir) {
    $dumpbin = Join-Path $env:VCToolsInstallDir 'bin\Hostx64\x64\dumpbin.exe'
    $names = @(& $dumpbin /nologo /dependents $Exe | Where-Object { $_ -match '^\s+(\S+\.dll)\s*$' } | ForEach-Object { $_.Trim() })
    if ($names -notcontains 'KERNEL32.dll') { Stop-Plain 'The new eden.exe could not be examined.' 'Run the patcher again.' }
    $redist = @(Get-ChildItem (Join-Path $env:VCToolsRedistDir 'x64') -Directory -Filter 'Microsoft.VC*.CRT' -ErrorAction SilentlyContinue)[0]
    $sys = Join-Path $env:SystemRoot 'System32'
    $need = @(); $crt = @(); $crtOld = $false
    foreach ($n in $names) {
        if ($n -match '^(api|ext)-ms-') { continue }
        $here = Join-Path $sys $n
        $own = $null
        if ($redist) { $own = Join-Path $redist.FullName $n }
        if ($own -and (Test-Path -LiteralPath $own)) {
            $crt += [pscustomobject]@{ From = $own; Name = $n }
            if (-not (Test-Path -LiteralPath $here)) { $crtOld = $true }
            else {
                $a = (Get-Item -LiteralPath $here).VersionInfo; $b = (Get-Item -LiteralPath $own).VersionInfo
                if ([version]"$($a.FileMajorPart).$($a.FileMinorPart).$($a.FileBuildPart)" -lt [version]"$($b.FileMajorPart).$($b.FileMinorPart).$($b.FileBuildPart)") { $crtOld = $true }
            }
            continue
        }
        if ((Test-Path -LiteralPath $here) -or (Test-Path -LiteralPath (Join-Path $EdenDir $n))) { continue }
        $built = Join-Path (Split-Path -Parent $Exe) $n
        if (-not (Test-Path -LiteralPath $built)) { Stop-Plain "The new eden.exe needs $n, which was not found." 'Run the patcher again; if it stays, report it.' }
        $need += [pscustomobject]@{ From = $built; Name = $n }
    }
    # The Visual C++ runtime goes beside eden.exe as one set, only if Windows has none or an older one.
    if ($crtOld) { $need += $crt }
    return $need
}

function Test-Output([string]$Exe) {
    if (-not (Test-Path -LiteralPath $Exe)) { Stop-Plain 'The build finished but made no eden.exe.' 'Run the patcher again.' }
    $i = Get-EdenInfo $Exe
    if (-not $i.IsX64 -or -not $i.IsPatched -or -not (Test-IsCommit $i $BaseCommit)) {
        Stop-Plain 'The new eden.exe does not look right, so it was not used.' 'Delete the "build" folder inside the work folder and run the patcher again.'
    }
}

# A finished build is kept in "output" and reused as long as the patch is the same. Building again would
# give a different exe, and save states made with the first one would stop loading.
function Get-Finished([string]$Work, [string]$Id) {
    $d = "$Work\output"
    $r = $null
    if (Test-Path -LiteralPath "$d\result.json") { try { $r = [IO.File]::ReadAllText("$d\result.json") | ConvertFrom-Json } catch { } }
    if (-not $r -or $r.id -ne $Id) { return $null }
    foreach ($f in @($r.files)) {
        if (-not (Test-Path -LiteralPath (Join-Path $d $f.path)) -or (Get-FileSha (Join-Path $d $f.path)) -ne $f.sha256) { return $null }
    }
    return $r
}

function Save-Finished([string]$Work, [string]$Id, [string]$Exe, [string]$EdenDir) {
    $d = "$Work\output"
    if (Test-Path -LiteralPath "$d\result.json") { [IO.File]::Delete("$d\result.json") }
    $items = @([pscustomobject]@{ From = $Exe; Name = 'eden.exe' }) + @(Get-NeededFiles $Exe $EdenDir)
    # Extra data files that our own edits place beside the exe.
    $bin = Split-Path -Parent $Exe
    foreach ($sub in @(Get-ChildItem -LiteralPath $bin -Directory)) {
        foreach ($f in @(Get-ChildItem -LiteralPath $sub.FullName -File -Recurse)) {
            if ($f.Extension -in '.json', '.md', '.txt') { $items += [pscustomobject]@{ From = $f.FullName; Name = $f.FullName.Substring($bin.Length + 1) } }
        }
    }
    $files = @()
    foreach ($i in $items) {
        $to = Join-Path $d $i.Name; $sha = Get-FileSha $i.From
        [void][IO.Directory]::CreateDirectory((Split-Path -Parent $to))
        Copy-Verified $i.From $to $sha
        $files += [pscustomobject]@{ path = $i.Name; sha256 = $sha }
    }
    $json = ConvertTo-Json ([pscustomobject]@{ id = $Id; files = $files }) -Depth 5
    [IO.File]::WriteAllText("$d\result.json", $json)
}

# ---------------------------------------------------------------- main

$code = 1
$edenDir = $null
try {
    if (-not $EdenPath -and -not $NonInteractive) {
        Say 'Which Eden? Type or drop the path of your Eden folder here and press Enter.'
        $EdenPath = Read-Host 'Eden folder'
    }
    if ($env:PROCESSOR_ARCHITECTURE -ne 'AMD64') { Stop-Plain 'This patcher needs 64-bit Windows on a normal (x64) PC.' '' }
    $edenDir = Resolve-EdenDir $EdenPath
    $exe = Join-Path $edenDir 'eden.exe'

    if ($Undo) {
        Step 'Putting the original Eden back'
        Repair-Swap $edenDir
        if (Test-Path -LiteralPath $exe) { Assert-NotRunning $exe }
        [void](Undo-Patched $edenDir)
        Say '   Done. Your original eden.exe is back. Your games, saves and save states were not touched.'
        $code = 0
        return
    }

    Step 'Checking your Eden'
    Repair-Swap $edenDir
    Assert-EdenVersion (Get-EdenInfo $exe) $BaseTag $BaseCommit
    Assert-CanWrite $edenDir
    Assert-NotRunning $exe
    Say "   OK: Eden $BaseTag in $edenDir"

    $patch = $null
    if (-not $CheckOnly -or (Test-Path -LiteralPath (Join-Path $SourceDir 'edits.json'))) {
        $patch = Read-PatchSource $SourceDir
        if ($patch.Commit -ne $BaseCommit -or $patch.Tag -ne $BaseTag) { Stop-Plain 'The patcher and its patch data do not belong together.' 'Download the patcher again and extract the whole zip.' }
    }
    $buildId = ''
    if ($patch) {
        $buildId = "$Recipe-$($patch.Id)" + $(if ($NoPgo) { '-nopgo' } else { '' })
        if (-not $CheckOnly -and (Test-AlreadyPatched $edenDir $buildId)) {
            Say '   Your Eden already has this patch. Nothing to do.'
            $code = 0
            return
        }
    }
    $work = Initialize-WorkDir $edenDir
    $finished = $null
    if ($patch) { $finished = Get-Finished $work $buildId }

    if (-not $finished -or $CheckOnly) {
        Step 'Checking the build tools'
        if (-not (Test-Path -LiteralPath "$work\configured.txt")) { Assert-FreeSpace $work $NeedFreeGB }
        $script:Tools = Get-Tools $work
        Import-VcVars $script:Tools.VS

        Step 'Getting the official Eden source'
        $tree = Get-EdenSource $work
        if ($CheckOnly) {
            if ($patch) {
                $wrong = @(Get-TreeState $patch $tree | Where-Object { $_.State -eq 'bad' -or $_.State -eq 'missing' })
                if ($wrong.Count) { Stop-Plain "$($wrong.Count) source file(s) are not as expected, first: $($wrong[0].Path)." 'Delete the work folder and try again.' }
                Say '   OK: every file that would be changed is the expected one'
            }
            Say ''; Say 'Everything is ready. Nothing was changed.'
            $code = 0
            return
        }

        Step 'Applying the save-state changes'
        Update-Source $patch $tree "$work\logs\source.log"
        Write-VersionFiles $tree

        Step 'Building'
        $watch = [Diagnostics.Stopwatch]::StartNew()
        $built = Build-Eden $work $tree
        Test-Output $built
        Save-Finished $work $buildId $built $edenDir
        Say ('   OK: built in {0:N0} minutes' -f $watch.Elapsed.TotalMinutes)
        $finished = Get-Finished $work $buildId
        if (-not $finished) { Stop-Plain 'The finished build could not be stored.' 'Check the free disk space and run the patcher again.' }
    }
    else { Say '   OK: this patch was already built, using that build' }

    Step 'Putting it into your Eden folder'
    $extras = @($finished.files | Where-Object { $_.path -ne 'eden.exe' } | ForEach-Object { [pscustomobject]@{ From = (Join-Path "$work\output" $_.path); Name = $_.path } })
    $result = Install-Patched $edenDir "$work\output\eden.exe" $extras $buildId
    if ($result -eq 'already') { Say '   Your Eden already has this patch. Nothing to do.' }
    else { Say '   Done. Your Eden now has save states: F5 saves, F7 loads.'; Say "   The original is kept beside it as $($script:BackupName). To go back, drag the folder onto Undo-Patch.bat." }
    $code = 0
}
catch {
    $ex = $_.Exception
    Write-Host ''
    Write-Host 'STOPPED. Your Eden was left as it was.' -ForegroundColor Yellow
    if ($ex.Data['Plain']) {
        Say "  Why: $($ex.Message)"
        if ($ex.Data['Fix']) { Say "  Fix: $($ex.Data['Fix'])" }
    }
    else {
        Say "  Why: something unexpected went wrong: $($ex.Message)"
        Say '  Fix: run the patcher again. If it stays, report this message.'
        Say "  Where: $($_.InvocationInfo.ScriptName | Split-Path -Leaf):$($_.InvocationInfo.ScriptLineNumber)"
    }
}
finally {
    if ($script:LockStream) { $script:LockStream.Dispose() }
    exit $code
}
