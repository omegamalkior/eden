# SPDX-License-Identifier: GPL-3.0-or-later
# Functions shared by Patch-Eden.ps1 and the self-test. Works on Windows PowerShell 5.1. ASCII only.

$script:RecordName = 'savestate-patch.json'
$script:BackupName = 'eden.exe.original'
$script:NewName    = 'eden.exe.new'
$script:SwapName   = 'eden.exe.swap'

# Every expected failure goes through here: what happened, and what to do about it.
function Stop-Plain([string]$Cause, [string]$Fix = '') {
    $e = New-Object System.InvalidOperationException($Cause)
    $e.Data['Plain'] = $true
    $e.Data['Fix'] = $Fix
    throw $e
}

function Get-Sha256Bytes([byte[]]$Bytes) {
    $sha = [Security.Cryptography.SHA256]::Create()
    try { return ([BitConverter]::ToString($sha.ComputeHash($Bytes)) -replace '-', '').ToLowerInvariant() }
    finally { $sha.Dispose() }
}

function Get-FileSha([string]$Path) {
    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
}

# ---------------------------------------------------------------- edit applier

# Reads a text file as LF text. A BOM is not part of Text (it is remembered, and put back on write).
# Returns Text = $null when the file is not valid UTF-8.
function Read-LfFile([string]$Path) {
    $bytes = [IO.File]::ReadAllBytes($Path)
    $bom = $bytes.Length -ge 3 -and $bytes[0] -eq 0xEF -and $bytes[1] -eq 0xBB -and $bytes[2] -eq 0xBF
    $skip = 0
    if ($bom) { $skip = 3 }
    $strict = New-Object Text.UTF8Encoding($false, $true)
    try { $text = $strict.GetString($bytes, $skip, $bytes.Length - $skip).Replace("`r`n", "`n") }
    catch { return [pscustomobject]@{ Text = $null; Bom = $bom; Bytes = $bytes } }
    return [pscustomobject]@{ Text = $text; Bom = $bom; Bytes = $bytes }
}

function Get-TextSha([string]$Text) {
    return Get-Sha256Bytes ((New-Object Text.UTF8Encoding($false)).GetBytes($Text))
}

function Get-LfSha([string]$Path) {
    $f = Read-LfFile $Path
    if ($null -eq $f.Text) { return Get-Sha256Bytes $f.Bytes }
    return Get-TextSha $f.Text
}

function Write-BytesSafely([string]$Path, [byte[]]$Bytes) {
    $dir = Split-Path -Parent $Path
    if (-not (Test-Path -LiteralPath $dir)) { [void][IO.Directory]::CreateDirectory($dir) }
    $tmp = "$Path.patching"
    [IO.File]::WriteAllBytes($tmp, $Bytes)
    if (Test-Path -LiteralPath $Path) { [IO.File]::Delete($Path) }
    [IO.File]::Move($tmp, $Path)
}

# Turns a repo path into a full path and refuses anything that would leave the tree.
function Resolve-TreePath([string]$Root, [string]$RepoPath) {
    if (-not $RepoPath -or $RepoPath -match '^[\\/]' -or $RepoPath -match ':' -or
        (($RepoPath -split '[\\/]') -contains '..') -or (($RepoPath -split '[\\/]') -contains '.git')) {
        Stop-Plain "The patch data names a path outside the source tree: '$RepoPath'." 'Download the patcher again.'
    }
    return Join-Path $Root ($RepoPath -replace '/', '\')
}

function Read-JsonFile([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path)) {
        Stop-Plain "A patcher file is missing: $(Split-Path -Leaf $Path)." 'Download the patcher again and extract the whole zip.'
    }
    try { return ([IO.File]::ReadAllText($Path, [Text.Encoding]::UTF8) | ConvertFrom-Json) }
    catch { Stop-Plain "A patcher file is damaged: $(Split-Path -Leaf $Path)." 'Download the patcher again and extract the whole zip.' }
}

function Read-PatchSource([string]$SourceDir) {
    $edits = Read-JsonFile (Join-Path $SourceDir 'edits.json')
    $manifest = Read-JsonFile (Join-Path $SourceDir 'manifest.json')
    foreach ($n in @($manifest.new_files)) {
        if ($null -eq $n) { continue }
        $from = Resolve-TreePath (Join-Path $SourceDir 'new') $n.path
        if (-not (Test-Path -LiteralPath $from) -or (Get-LfSha $from) -ne $n.sha256) {
            Stop-Plain "A patcher file is missing or damaged: source\new\$($n.path)." 'Download the patcher again and extract the whole zip.'
        }
    }
    $id = Get-Sha256Bytes ([Text.Encoding]::ASCII.GetBytes(
        (Get-LfSha (Join-Path $SourceDir 'edits.json')) + (Get-LfSha (Join-Path $SourceDir 'manifest.json'))))
    return [pscustomobject]@{
        Dir = $SourceDir; Tag = [string]$edits.base_tag; Commit = [string]$edits.base_commit
        Files = @($edits.files); NewFiles = @($manifest.new_files); Id = $id
    }
}

# Applies the ops of one file to its original LF text.
# Line numbers always mean lines of the ORIGINAL file. The final newline (or its absence) is kept as it was.
function Edit-Text([string]$Text, $Ops, [string]$Name) {
    $final = $Text.EndsWith("`n")
    $body = $Text
    if ($final) { $body = $Text.Substring(0, $Text.Length - 1) }
    $lines = @()
    if ($Text.Length -gt 0) { $lines = $body.Split("`n") } else { $final = $true }
    $out = New-Object System.Collections.Generic.List[string]
    $at = 0   # number of original lines already handled
    foreach ($op in @($Ops)) {
        $start = [int]$op.line - 1
        $remove = [int]$op.remove
        if ($start -lt $at -or $remove -lt 0 -or ($start + $remove) -gt $lines.Count) {
            Stop-Plain "The patch data for $Name is damaged (line $($op.line))." 'Download the patcher again.'
        }
        for ($i = $at; $i -lt $start; $i++) { $out.Add($lines[$i]) }
        foreach ($l in @($op.insert)) { if ($null -ne $l) { $out.Add([string]$l) } }
        $at = $start + $remove
    }
    for ($i = $at; $i -lt $lines.Count; $i++) { $out.Add($lines[$i]) }
    if ($out.Count -eq 0) { return '' }
    $result = [string]::Join("`n", $out.ToArray())
    if ($final) { $result += "`n" }
    return $result
}

# Says for every file whether it is still original, already patched, or neither.
function Get-TreeState($Patch, [string]$Tree) {
    $rows = New-Object System.Collections.Generic.List[object]
    foreach ($f in $Patch.Files) {
        $full = Resolve-TreePath $Tree $f.path
        $state = 'missing'
        if (Test-Path -LiteralPath $full -PathType Leaf) {
            $h = Get-LfSha $full
            if ($h -eq $f.sha256_after) { $state = 'after' }
            elseif ($h -eq $f.sha256_before) { $state = 'before' }
            else { $state = 'bad' }
        }
        $rows.Add([pscustomobject]@{ Path = [string]$f.path; Kind = 'edit'; State = $state; Item = $f })
    }
    foreach ($n in $Patch.NewFiles) {
        $full = Resolve-TreePath $Tree $n.path
        $state = 'before'
        if (Test-Path -LiteralPath $full -PathType Leaf) {
            if ((Get-LfSha $full) -eq $n.sha256) { $state = 'after' } else { $state = 'bad' }
        }
        $rows.Add([pscustomobject]@{ Path = [string]$n.path; Kind = 'new'; State = $state; Item = $n })
    }
    return $rows.ToArray()
}

# Applies the whole patch. Everything is checked and worked out in memory first, so a wrong
# file means that nothing at all is written. Files that are already done are left alone.
function Invoke-Patch($Patch, [string]$Tree) {
    $rows = @(Get-TreeState $Patch $Tree)
    $wrong = @($rows | Where-Object { $_.State -eq 'bad' -or $_.State -eq 'missing' })
    if ($wrong.Count) {
        Stop-Plain "The Eden source is not the exact version this patch was made for ($($wrong.Count) file(s) differ, first: $($wrong[0].Path))." `
            'Delete the work folder and run the patcher again.'
    }
    $todo = New-Object System.Collections.Generic.List[object]
    $utf8 = New-Object Text.UTF8Encoding($false)
    foreach ($r in $rows) {
        if ($r.State -eq 'after') { continue }
        $full = Resolve-TreePath $Tree $r.Path
        if ($r.Kind -eq 'edit') {
            $src = Read-LfFile $full
            $text = Edit-Text $src.Text $r.Item.ops $r.Path
            if ((Get-TextSha $text) -ne $r.Item.sha256_after) {
                Stop-Plain "The patched result of $($r.Path) is not what it should be." 'Download the patcher again.'
            }
            $bytes = $utf8.GetBytes($text)
            if ($src.Bom) { $bytes = [byte[]](@(0xEF, 0xBB, 0xBF) + $bytes) }
        }
        else {
            $from = Resolve-TreePath (Join-Path $Patch.Dir 'new') $r.Path
            if (-not (Test-Path -LiteralPath $from) -or (Get-LfSha $from) -ne $r.Item.sha256) {
                Stop-Plain "A patcher file is missing or damaged: source\new\$($r.Path)." 'Download the patcher again and extract the whole zip.'
            }
            $src = Read-LfFile $from
            if ($null -eq $src.Text) { $bytes = $src.Bytes } else { $bytes = $utf8.GetBytes($src.Text) }
        }
        $todo.Add([pscustomobject]@{ Full = $full; Bytes = $bytes })
    }
    foreach ($t in $todo) { Write-BytesSafely $t.Full $t.Bytes }
    $left = @(Get-TreeState $Patch $Tree | Where-Object { $_.State -ne 'after' })
    if ($left.Count) {
        Stop-Plain "$($left.Count) file(s) could not be written correctly, first: $($left[0].Path)." 'Check the disk and run the patcher again.'
    }
    return [pscustomobject]@{ Written = $todo.Count; Total = $rows.Count }
}

# ---------------------------------------------------------------- looking at an eden.exe

# Eden carries no Windows version resource. Its build information is plain text inside the file:
# the commit it was built from, and a name like "Eden v1.2.3 ". Both are read here.
function Get-EdenInfo([string]$Exe) {
    $bytes = [IO.File]::ReadAllBytes($Exe)
    $machine = 0
    if ($bytes.Length -gt 256 -and $bytes[0] -eq 0x4D -and $bytes[1] -eq 0x5A) {
        $pe = [BitConverter]::ToInt32($bytes, 0x3C)
        if ($pe -gt 0 -and $pe + 6 -lt $bytes.Length -and [BitConverter]::ToUInt32($bytes, $pe) -eq 0x4550) {
            $machine = [int][BitConverter]::ToUInt16($bytes, $pe + 4)
        }
    }
    $text = [Text.Encoding]::GetEncoding(28591).GetString($bytes)
    $bytes = $null
    $names = @(); $commits = @()
    foreach ($m in [regex]::Matches($text, '\0Eden ((?:Nightly )?(?:v?\d|[0-9a-f]{10})[ -~]{0,60}?) ?\0')) { $names += $m.Groups[1].Value }
    foreach ($m in [regex]::Matches($text, '\0([0-9a-f]{40}|[0-9a-f]{10})(?=\0)')) { $commits += $m.Groups[1].Value }
    return [pscustomobject]@{
        Machine = $machine; IsX64 = ($machine -eq 0x8664)
        Names = @($names | Select-Object -Unique); Commits = @($commits | Select-Object -Unique)
        IsPatched = ($text.IndexOf("-savestates`0", [StringComparison]::Ordinal) -ge 0)
    }
}

function Test-IsCommit($Info, [string]$Commit) {
    return @($Info.Commits | Where-Object { $Commit.StartsWith($_) }).Count -gt 0
}

function Assert-EdenVersion($Info, [string]$Tag, [string]$Commit) {
    if ($Info.Machine -eq 0) { Stop-Plain 'That eden.exe is not a Windows program (damaged download?).' 'Download Eden again from its official site.' }
    if (-not $Info.IsX64) { Stop-Plain 'That is the ARM version of Eden. This patch is only for normal 64-bit PCs (x64).' 'Use the amd64 version of Eden.' }
    if (Test-IsCommit $Info $Commit) { return }
    $found = @($Info.Names)
    if ($found.Count) { Stop-Plain "Your Eden is '$($found[0])', but this patch is made for Eden $Tag only." "Use Eden $Tag from the official Eden releases, or check whether a newer version of this patcher exists." }
    Stop-Plain "Could not tell which version that eden.exe is. This patch is for Eden $Tag only." "Use an unmodified Eden $Tag from the official Eden releases."
}

# ---------------------------------------------------------------- swapping the exe in and out

function Assert-NotRunning([string]$Exe) {
    $busy = $false
    foreach ($p in @(Get-Process -Name ([IO.Path]::GetFileNameWithoutExtension($Exe)) -ErrorAction SilentlyContinue)) {
        $path = $null
        try { $path = $p.Path } catch { }
        if ($path -and $path -eq $Exe) { $busy = $true; break }
    }
    if (-not $busy) {
        try { [IO.File]::Open($Exe, 'Open', 'ReadWrite', 'None').Dispose() }
        catch [UnauthorizedAccessException] {
            Stop-Plain 'Windows does not let this patcher change your eden.exe (read-only or protected folder).' 'Move your Eden folder somewhere like C:\Games or your Documents, then try again.'
        }
        catch { $busy = $true }
    }
    if ($busy) { Stop-Plain 'Eden is running (or another program is using eden.exe).' 'Close Eden yourself, then run the patcher again. It continues where it stopped.' }
}

function Assert-CanWrite([string]$Dir) {
    $probe = Join-Path $Dir ('.write-test-' + [Guid]::NewGuid().ToString('N'))
    try { [IO.File]::WriteAllText($probe, 'x'); [IO.File]::Delete($probe) }
    catch { Stop-Plain 'The patcher may not write in your Eden folder.' 'Move your Eden folder somewhere like C:\Games or your Documents, then try again.' }
}

function Read-Record([string]$EdenDir) {
    $p = Join-Path $EdenDir $script:RecordName
    if (-not (Test-Path -LiteralPath $p)) { return $null }
    try { return ([IO.File]::ReadAllText($p) | ConvertFrom-Json) } catch { return $null }
}

function Write-Record([string]$EdenDir, [string]$Patched, [string]$Original, $Added, [string]$PatchId = '') {
    $o = [ordered]@{ note = 'Written by the Eden save-state patcher. Needed for undo.'
        patch_id = $PatchId; patched_sha256 = $Patched; original_sha256 = $Original; backup = $script:BackupName; added = @($Added) }
    $utf8 = New-Object Text.UTF8Encoding($false)
    Write-BytesSafely (Join-Path $EdenDir $script:RecordName) ($utf8.GetBytes((ConvertTo-Json ([pscustomobject]$o) -Depth 5)))
}

# If the PC lost power in the middle of a swap, eden.exe may be waiting under its temporary name.
function Repair-Swap([string]$EdenDir) {
    $exe = Join-Path $EdenDir 'eden.exe'
    $swap = Join-Path $EdenDir $script:SwapName
    if (Test-Path -LiteralPath $swap) {
        if (Test-Path -LiteralPath $exe) { [IO.File]::Delete($swap) } else { [IO.File]::Move($swap, $exe) }
    }
}

function Copy-Verified([string]$From, [string]$To, [string]$Sha) {
    [IO.File]::Copy($From, $To, $true)
    if ((Get-FileSha $To) -ne $Sha) {
        [IO.File]::Delete($To)
        Stop-Plain 'A file was not copied correctly.' 'Check the free space and health of the disk, then try again.'
    }
}

# Puts $NewExe in place of eden.exe with two renames; puts the old one back if anything goes wrong.
function Switch-Exe([string]$EdenDir, [string]$NewExe, [string]$Sha) {
    $exe = Join-Path $EdenDir 'eden.exe'
    $new = Join-Path $EdenDir $script:NewName
    $swap = Join-Path $EdenDir $script:SwapName
    try {
        Copy-Verified $NewExe $new $Sha
        Assert-NotRunning $exe
        [IO.File]::Move($exe, $swap)
        try {
            [IO.File]::Move($new, $exe)
            if ((Get-FileSha $exe) -ne $Sha) { throw 'The swapped file is wrong.' }
        }
        catch {
            if (Test-Path -LiteralPath $exe) { [IO.File]::Delete($exe) }
            [IO.File]::Move($swap, $exe)
            throw
        }
        [IO.File]::Delete($swap)
    }
    finally { if (Test-Path -LiteralPath $new) { [IO.File]::Delete($new) } }
}

# $Extras: objects with From (full path) and Name (path inside the Eden folder). Existing files are never replaced.
# True when this exact patch is already in place. A second build would orphan the user's save states for nothing.
function Test-AlreadyPatched([string]$EdenDir, [string]$PatchId) {
    $rec = Read-Record $EdenDir
    return [bool]($rec -and $rec.patch_id -and $rec.patch_id -eq $PatchId -and $rec.patched_sha256 -eq (Get-FileSha (Join-Path $EdenDir 'eden.exe')))
}

function Install-Patched([string]$EdenDir, [string]$BuiltExe, $Extras = @(), [string]$PatchId = '') {
    Repair-Swap $EdenDir
    $exe = Join-Path $EdenDir 'eden.exe'
    $backup = Join-Path $EdenDir $script:BackupName
    Assert-NotRunning $exe
    $newSha = Get-FileSha $BuiltExe
    $curSha = Get-FileSha $exe
    $rec = Read-Record $EdenDir
    $added = @()
    $hadRecord = $false
    if ($rec -and $rec.patched_sha256 -eq $curSha) {
        # eden.exe is an earlier result of this patcher: the backup already holds the real original.
        if (-not (Test-Path -LiteralPath $backup) -or (Get-FileSha $backup) -ne $rec.original_sha256) {
            Stop-Plain "Your Eden is already patched, but its $($script:BackupName) is missing or changed." 'Put the official eden.exe back into the folder, then patch again.'
        }
        if ($curSha -eq $newSha) { return 'already' }
        $origSha = [string]$rec.original_sha256
        $added = @($rec.added)
        $hadRecord = $true
    }
    else {
        if ($curSha -eq $newSha -or (Get-EdenInfo $exe).IsPatched) {
            Stop-Plain 'That eden.exe is already patched, but the note about its original is gone.' 'Put the official eden.exe back into the folder, then patch again.'
        }
        $origSha = $curSha
        if (Test-Path -LiteralPath $backup) {
            if ((Get-FileSha $backup) -ne $curSha) {
                Stop-Plain "There is already a different $($script:BackupName) in your Eden folder, and the patcher never overwrites it." 'Rename or move that file, then run the patcher again.'
            }
        }
        else {
            $tmp = "$backup.tmp"
            Copy-Verified $exe $tmp $curSha
            [IO.File]::Move($tmp, $backup)
        }
    }
    $placed = @()
    $recordPath = Join-Path $EdenDir $script:RecordName
    $oldRecord = $null
    if (Test-Path -LiteralPath $recordPath) { $oldRecord = [IO.File]::ReadAllBytes($recordPath) }
    try {
        foreach ($x in @($Extras)) {
            $to = Join-Path $EdenDir $x.Name
            if (Test-Path -LiteralPath $to) { continue }
            $sha = Get-FileSha $x.From
            [void][IO.Directory]::CreateDirectory((Split-Path -Parent $to))
            $placed += [pscustomobject]@{ path = $x.Name; sha256 = $sha }
            Copy-Verified $x.From $to $sha
        }
        # The note is written before the swap, so that a crash at any point can still be undone.
        Write-Record $EdenDir $newSha $origSha (@($added) + @($placed) | Where-Object { $_ }) $PatchId
        Switch-Exe $EdenDir $BuiltExe $newSha
    }
    catch {
        Remove-Added $EdenDir $placed
        if ($oldRecord) { Write-BytesSafely $recordPath $oldRecord }
        elseif (Test-Path -LiteralPath $recordPath) { [IO.File]::Delete($recordPath) }
        if (-not $hadRecord -and (Test-Path -LiteralPath $backup) -and (Test-Path -LiteralPath $exe) -and
            -not $oldRecord -and (Get-FileSha $exe) -eq (Get-FileSha $backup)) { [IO.File]::Delete($backup) }
        throw
    }
    return 'patched'
}

# Removes only files that this patcher added and that nobody changed since.
function Remove-Added([string]$EdenDir, $Added) {
    foreach ($a in @($Added)) {
        if (-not $a -or $a.path -match '(^[\\/])|:|\.\.') { continue }
        $p = Join-Path $EdenDir $a.path
        if ((Test-Path -LiteralPath $p) -and (Get-FileSha $p) -eq $a.sha256) {
            [IO.File]::Delete($p)
            $dir = Split-Path -Parent $p
            if ($dir -ne $EdenDir -and @(Get-ChildItem -LiteralPath $dir -Force).Count -eq 0) { [IO.Directory]::Delete($dir) }
        }
    }
}

function Undo-Patched([string]$EdenDir) {
    Repair-Swap $EdenDir
    $exe = Join-Path $EdenDir 'eden.exe'
    $backup = Join-Path $EdenDir $script:BackupName
    $rec = Read-Record $EdenDir
    if (-not $rec) { Stop-Plain 'This Eden folder was not patched by this patcher, so there is nothing to undo.' 'Check that you chose the right folder.' }
    if (-not (Test-Path -LiteralPath $backup) -or (Get-FileSha $backup) -ne $rec.original_sha256) {
        Stop-Plain "The saved original ($($script:BackupName)) is missing or changed, so it cannot be put back." 'Download the same Eden version from its official site and copy its eden.exe here.'
    }
    $cur = $null
    if (Test-Path -LiteralPath $exe) { $cur = Get-FileSha $exe }
    if (-not $cur) { Copy-Verified $backup $exe $rec.original_sha256 }
    elseif ($cur -eq $rec.patched_sha256) { Switch-Exe $EdenDir $backup $rec.original_sha256 }
    elseif ($cur -ne $rec.original_sha256) {
        Stop-Plain 'Your eden.exe changed after it was patched (Eden was probably updated), so undo would put back an older one.' "Nothing needs undoing. You can delete $($script:BackupName) and $($script:RecordName) yourself."
    }
    Remove-Added $EdenDir $rec.added
    [IO.File]::Delete($backup)
    [IO.File]::Delete((Join-Path $EdenDir $script:RecordName))
    return 'undone'
}
