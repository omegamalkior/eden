# SPDX-License-Identifier: GPL-3.0-or-later
# Quick self-test on made-up files. Needs nothing from Eden and changes nothing outside the temp folder.
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
. (Join-Path $root 'patcher\Lib.ps1')
$main = Join-Path $root 'patcher\Patch-Eden.ps1'
$box = Join-Path ([IO.Path]::GetTempPath()) ('eden-patcher-test-' + [Guid]::NewGuid().ToString('N'))
$utf8 = New-Object Text.UTF8Encoding($false)
$script:Fails = 0; $script:Count = 0

function Check([string]$Name, [bool]$Ok) {
    $script:Count++
    if ($Ok) { Write-Host "  ok    $Name" } else { $script:Fails++; Write-Host "  FAIL  $Name" -ForegroundColor Red }
}
function Get-Refusal([scriptblock]$Do) { try { [void](& $Do); return '' } catch { return $_.Exception.Message } }
function Put([string]$Path, [string]$Text) {
    [void][IO.Directory]::CreateDirectory((Split-Path -Parent $Path)); [IO.File]::WriteAllText($Path, $Text, $utf8)
}
function Op([int]$Line, [int]$Remove, [string[]]$Insert) { return [pscustomobject]@{ line = $Line; remove = $Remove; insert = @($Insert) } }

# A tiny file with the parts of an exe that the patcher reads: header, commit and version name.
function Put-FakeExe([string]$Path, [string]$Commit, [string]$Name, [string]$Release, [int]$Machine = 0x8664) {
    $b = New-Object byte[] 1024
    $b[0] = 0x4D; $b[1] = 0x5A; $b[0x3C] = 0x80; $b[0x80] = 0x50; $b[0x81] = 0x45
    [BitConverter]::GetBytes([uint16]$Machine).CopyTo($b, 0x84)
    [Text.Encoding]::ASCII.GetBytes("`0$Commit`0`0$Release`0Eden`0`0Eden $Name `0").CopyTo($b, 0x200)
    [void][IO.Directory]::CreateDirectory((Split-Path -Parent $Path)); [IO.File]::WriteAllBytes($Path, $b)
}

try {
    Write-Host 'Edit applier'
    $abc = "one`ntwo`nthree`n"
    Check 'insert before a line' ((Edit-Text $abc @(Op 2 0 @('new')) 't') -ceq "one`nnew`ntwo`nthree`n")
    Check 'insert before the first line' ((Edit-Text $abc @(Op 1 0 @('new')) 't') -ceq "new`none`ntwo`nthree`n")
    Check 'remove lines' ((Edit-Text $abc @(Op 1 2 @()) 't') -ceq "three`n")
    Check 'replace a line' ((Edit-Text $abc @(Op 2 1 @('x', '', 'y')) 't') -ceq "one`nx`n`ny`nthree`n")
    Check 'append at the end' ((Edit-Text $abc @(Op 4 0 @('new')) 't') -ceq "one`ntwo`nthree`nnew`n")
    Check 'several edits use original line numbers' ((Edit-Text $abc @((Op 1 1 @('a', 'b')), (Op 3 0 @('c')), (Op 4 0 @('d'))) 't') -ceq "a`nb`ntwo`nc`nthree`nd`n")
    Check 'a missing final newline stays missing' ((Edit-Text "one`ntwo" @(Op 1 1 @('x')) 't') -ceq "x`ntwo")
    Check 'overlapping edits are refused' ((Get-Refusal { Edit-Text $abc @((Op 1 2 @()), (Op 2 1 @())) 't' }) -like '*damaged*')
    Check 'a line past the end is refused' ((Get-Refusal { Edit-Text $abc @(Op 5 0 @('x')) 't' }) -like '*damaged*')
    foreach ($p in '../x', 'a/../../x', 'C:/x', '/x', '.git/config') { Check "path refused: $p" ((Get-Refusal { Resolve-TreePath $box $p }) -like '*outside*') }

    Write-Host 'Whole patch'
    $tree = "$box\tree"; $src = "$box\source"
    $e = [string][char]0xE9
    $a0 = "alpha`nbeta $e`ngamma`n"; $a1 = "alpha`nBETA `"$e`"`ngamma`nend`n"
    $b0 = "1`n2`n3`n"; $b1 = "1`n3`n"
    Put "$tree\src\a.txt" $a0.Replace("`n", "`r`n")
    Put "$tree\src\b.txt" $b0
    Put "$src\new\src\sub\c.txt" "brand new`n"
    $files = @(
        [ordered]@{ path = 'src/a.txt'; sha256_before = Get-TextSha $a0; sha256_after = Get-TextSha $a1; ops = @((Op 2 1 @("BETA `"$e`"")), (Op 4 0 @('end'))) }
        [ordered]@{ path = 'src/b.txt'; sha256_before = Get-TextSha $b0; sha256_after = Get-TextSha $b1; ops = @(, (Op 2 1 @())) })
    Put "$src\edits.json" (ConvertTo-Json ([ordered]@{ base_tag = 'v0'; base_commit = 'abc'; files = $files }) -Depth 8)
    Put "$src\manifest.json" (ConvertTo-Json ([ordered]@{ new_files = @(, [ordered]@{ path = 'src/sub/c.txt'; sha256 = Get-TextSha "brand new`n" }) }) -Depth 8)
    $patch = Read-PatchSource $src
    Put "$src\new\src\sub\c.txt" "damaged`n"
    Check 'a damaged new file is refused' ((Get-Refusal { Read-PatchSource $src }) -like '*missing or damaged*')
    Put "$src\new\src\sub\c.txt" "brand new`n"

    Put "$tree\src\b.txt" "1`n2 changed`n3`n"
    Check 'a wrong file is refused' ((Get-Refusal { Invoke-Patch $patch $tree }) -like '*not the exact version*src/b.txt*')
    Check 'after a refusal nothing was written' ((Get-LfSha "$tree\src\a.txt") -eq (Get-TextSha $a0) -and -not (Test-Path "$tree\src\sub"))
    Put "$tree\src\b.txt" $b0
    $patch.Files[1].sha256_after = 'f' * 64
    Check 'a wrong result is refused before writing' ((Get-Refusal { Invoke-Patch $patch $tree }) -like '*not what it should be*' -and (Get-LfSha "$tree\src\a.txt") -eq (Get-TextSha $a0))
    $patch = Read-PatchSource $src
    # Resume: a.txt already done, the rest not.
    Put "$tree\src\a.txt" $a1
    $r = Invoke-Patch $patch $tree
    Check 'resume finishes only what is left' ($r.Written -eq 2 -and $r.Total -eq 3)
    Check 'all results are right' ((Get-LfSha "$tree\src\b.txt") -eq (Get-TextSha $b1) -and (Get-LfSha "$tree\src\sub\c.txt") -eq (Get-TextSha "brand new`n"))
    Check 'running again changes nothing' ((Invoke-Patch $patch $tree).Written -eq 0)

    Write-Host 'Version check'
    $commit = '0123456789abcdef0123456789abcdef01234567'
    Put-FakeExe "$box\v\ok.exe" $commit.Substring(0, 10) 'v9.9.9' 'v9.9.9'
    Put-FakeExe "$box\v\other.exe" ('f' * 10) 'v9.9.8' 'v9.9.8'
    Put-FakeExe "$box\v\arm.exe" $commit.Substring(0, 10) 'v9.9.9' 'v9.9.9' 0xAA64
    Put "$box\v\junk.exe" 'not a program'
    Check 'the right version is accepted' ((Get-Refusal { Assert-EdenVersion (Get-EdenInfo "$box\v\ok.exe") 'v9.9.9' $commit }) -eq '')
    Check 'another version is refused by name' ((Get-Refusal { Assert-EdenVersion (Get-EdenInfo "$box\v\other.exe") 'v9.9.9' $commit }) -like "*'v9.9.8'*")
    Check 'an ARM build is refused' ((Get-Refusal { Assert-EdenVersion (Get-EdenInfo "$box\v\arm.exe") 'v9.9.9' $commit }) -like '*ARM*')
    Check 'something else is refused' ((Get-Refusal { Assert-EdenVersion (Get-EdenInfo "$box\v\junk.exe") 'v9.9.9' $commit }) -like '*not a Windows program*')

    Write-Host 'Swap and undo'
    $eden = "$box\My Eden (test)"
    Put-FakeExe "$eden\eden.exe" $commit.Substring(0, 10) 'v9.9.9' 'v9.9.9'
    Put "$eden\user\saves\save.bin" 'precious'; Put "$eden\mine.dll" 'user file'
    $orig = Get-FileSha "$eden\eden.exe"
    Put-FakeExe "$box\out\eden.exe" $commit 'v9.9.9' 'v9.9.9-savestates'
    Put-FakeExe "$box\out2\eden.exe" $commit 'v9.9.9' 'v9.9.9b-savestates'
    Put "$box\out\extra.dll" 'needed'; Put "$box\out\mine.dll" 'ours'; Put "$box\out\data\x.json" '{}'
    $extras = 'extra.dll', 'mine.dll', 'data\x.json' | ForEach-Object { [pscustomobject]@{ From = "$box\out\$_"; Name = $_ } }
    $new = Get-FileSha "$box\out\eden.exe"; $new2 = Get-FileSha "$box\out2\eden.exe"
    $before = (Get-ChildItem -LiteralPath $eden -Recurse | ForEach-Object FullName | Sort-Object) -join '|'
    $same = { ((Get-ChildItem -LiteralPath $eden -Recurse | ForEach-Object FullName | Sort-Object) -join '|') -eq $before -and (Get-FileSha "$eden\eden.exe") -eq $orig }

    $hold = [IO.File]::Open("$eden\eden.exe", 'Open', 'Read', 'Read')
    Check 'an eden.exe in use is refused' ((Get-Refusal { Install-Patched $eden "$box\out\eden.exe" $extras }) -like '*running*')
    $hold.Dispose()
    Check '... and nothing changed' (& $same)
    Check 'a failed swap is rolled back' ((Get-Refusal { Install-Patched $eden "$box\out\eden.exe" (@($extras) + [pscustomobject]@{ From = "$box\nowhere.dll"; Name = 'nowhere.dll' }) }) -ne '' -and (& $same))
    Put "$eden\eden.exe.original" 'something else'
    Check 'a foreign eden.exe.original is never overwritten' ((Get-Refusal { Install-Patched $eden "$box\out\eden.exe" $extras }) -like '*different*' -and [IO.File]::ReadAllText("$eden\eden.exe.original") -eq 'something else')
    Remove-Item -LiteralPath "$eden\eden.exe.original"
    Check 'patching works' ((Install-Patched $eden "$box\out\eden.exe" $extras 'id-1') -eq 'patched' -and (Get-FileSha "$eden\eden.exe") -eq $new)
    Check 'the original is kept' ((Get-FileSha "$eden\eden.exe.original") -eq $orig)
    Check 'needed files are added, existing ones kept' ((Test-Path -LiteralPath "$eden\extra.dll") -and [IO.File]::ReadAllText("$eden\mine.dll") -eq 'user file')
    Check 'patching again does nothing' ((Install-Patched $eden "$box\out\eden.exe" $extras) -eq 'already')
    Check 'the same patch is recognised without its build' ((Test-AlreadyPatched $eden 'id-1') -and -not (Test-AlreadyPatched $eden 'id-2'))
    Check 'a newer patch replaces an older one' ((Install-Patched $eden "$box\out2\eden.exe") -eq 'patched' -and (Get-FileSha "$eden\eden.exe") -eq $new2 -and (Get-FileSha "$eden\eden.exe.original") -eq $orig)
    Move-Item -LiteralPath "$eden\eden.exe" "$eden\eden.exe.swap"
    Repair-Swap $eden
    Check 'an interrupted swap is repaired' ((Get-FileSha "$eden\eden.exe") -eq $new2)
    [IO.File]::Copy("$box\v\other.exe", "$eden\eden.exe", $true)
    Check 'undo is refused after Eden was updated' ((Get-Refusal { Undo-Patched $eden }) -like '*changed after*' -and (Test-Path -LiteralPath "$eden\eden.exe.original"))
    [IO.File]::Copy("$box\out2\eden.exe", "$eden\eden.exe", $true)

    # The real script, as the .bat calls it.
    $run = { param($a) $ErrorActionPreference = 'Continue'; $o = & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $main -NonInteractive @a 2>&1 | Out-String; [pscustomobject]@{ Code = $LASTEXITCODE; Out = $o } }
    $u = & $run @('-Undo', '-EdenPath', $eden)
    Check 'undo brings everything back exactly' ($u.Code -eq 0 -and (& $same))
    $u = & $run @('-Undo', '-EdenPath', $eden)
    Check 'a second undo says there is nothing to undo' ($u.Code -eq 1 -and $u.Out -like '*nothing to undo*')
    $u = & $run @('-EdenPath', $eden)
    Check 'the script refuses a wrong version' ($u.Code -eq 1 -and $u.Out -like "*v9.9.9*only*" -and (& $same))
    Check 'saves were never touched' ([IO.File]::ReadAllText("$eden\user\saves\save.bin") -eq 'precious')
}
catch { $script:Fails++; Write-Host "  FAIL  the test itself stopped: $($_.Exception.Message) (line $($_.InvocationInfo.ScriptLineNumber))" -ForegroundColor Red }
finally { Remove-Item -LiteralPath $box -Recurse -Force -ErrorAction SilentlyContinue }

Write-Host ''
if ($script:Fails) { Write-Host "$($script:Fails) of $($script:Count) checks FAILED" -ForegroundColor Red; exit 1 }
Write-Host "All $($script:Count) checks passed"
exit 0
