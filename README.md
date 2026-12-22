# Save states for Eden

This adds save states to **your own copy** of the Eden emulator (Windows, version **v0.2.1**): save anywhere in a game, and be back at that exact spot later.

It is a patcher, not an emulator. There is no Eden program and no Eden code in this repository. The patcher downloads Eden's official source from Eden's own server **to your PC**, makes our changes there, builds it there, and puts the result into your Eden folder.

> Not made by, connected to, or supported by the Eden team. Please do not report problems with a patched Eden to them. You bring your own Eden and your own games.

## How to use it

1. Download this repository (green **Code** button, **Download ZIP**) and extract it to a short path, for example `C:\EdenPatcher`.
2. Close Eden.
3. Drag your Eden folder (or the `eden.exe` in it) onto **`Patch-Eden.bat`**.
4. If free build tools are missing, it lists them and asks before installing them. Windows may ask for permission.
5. Wait. When it says *Done*, start Eden as usual.

If it stops for any reason, it says why and what to do, and your Eden stays as it was. Run it again and it continues where it stopped.

## What it needs

| | |
|---|---|
| Eden | v0.2.1 for normal 64-bit PCs (x64). Any other version is refused. |
| Windows | 64-bit Windows 10 or 11 |
| Disk | 8 GB free for the work folder (about 3 GB stays in use), plus several GB if the build tools are not installed yet |
| Internet | For the tools, the source and the libraries Eden uses |
| Time | The first run is long, because all of Eden is compiled on your PC. It took about 2 hours, not counting most downloads, on a 16-thread laptop that was busy with other heavy work at the same time. It has not been timed on an idle PC. If it is interrupted, run it again and it continues. Later runs reuse what is already there. |

The build tools are Git, CMake, Ninja, Visual Studio 2022 C++ Build Tools and the Vulkan SDK. They come from their official sources through winget, the installer built into Windows. The compiler is Clang 21 from the LLVM project. If you do not have that version, the patcher downloads it (about 900 MB) into its work folder and does not install it. Newer versions are not used, because version 23 cannot compile Eden v0.2.1.

## Using save states

| Key | What it does |
|---|---|
| **F5** | Save |
| **F7** | Load |
| **Hold Shift** while a game starts | Skip the automatic load |

- There is one slot per game. A new save replaces the old one.
- Eden **saves by itself** when you stop a game or quit, and **loads that save by itself** the next time you start the game.
- Saving is refused while the game plays a video. Try again after it.
- In official Eden, F5 is *Stop Emulation*. In the patched one that is **Ctrl+Shift+F5**. If you ever set your own hotkeys and gave F5 or F7 to something else, change that in Eden's hotkey settings.
- Save states are in the `savestates` folder inside your Eden folder.

**A save state only loads in the exact build that made it.** After a new version of this patch, or a new build, old save states no longer load and Eden tells you so. So keep using the game's own saves too: they always work, and this patch does not change them. The patcher keeps the finished build in its work folder and uses it again, so undoing and patching again does not cost you your save states, as long as you keep that folder's `output` subfolder.

## Going back

Drag your Eden folder onto **`Undo-Patch.bat`**. Your original `eden.exe`, kept as `eden.exe.original`, is put back, and files the patcher added are removed.

If you update Eden, the update replaces the patched `eden.exe` and save states are gone until there is a patch for that version. The patched Eden does not check for updates by itself.

## What it changes on your PC

- In your Eden folder: `eden.exe`, the backup `eden.exe.original`, a small note `savestate-patch.json`, and data files or Microsoft runtime files if the new exe needs them. Your saves, keys, settings and mods are never touched.
- A `work` folder next to the patcher with the source and the build. You can delete everything in it except `output` when you are done; the next build then starts from zero.
- The build tools you agreed to install. Remove them in Windows Settings if you do not want to keep them.

## Options

`Patch-Eden.bat "C:\Path\To\Eden" <options>`

| Option | |
|---|---|
| `-CheckOnly` | Check your Eden, get the tools and the source (and Clang 21 if you do not have it), then stop |
| `-WorkDir D:\EdenWork` | Work somewhere else, for example on a bigger drive |
| `-Jobs 4` | Use fewer parallel jobs if the PC gets too slow |
| `-NoPgo` | Build without Eden's published optimisation profile (slower emulator) |
| `-ClangDir <folder>` | Use the `clang-cl.exe` in this folder instead of Clang 21 |
| `-Yes` | Install missing tools without asking |
| `-NonInteractive` | Never ask anything; stop instead |

## How `source\` works

- `source\new\` has complete files written for this feature. They are copied into the source tree.
- `source\edits.json` has our changes to existing files, as "at line N remove K lines and insert these lines". It holds the lines we wrote and no lines copied along from Eden: the original text is named only by line number.
- `source\manifest.json` lists the new files.
- [source/README.md](source/README.md) says what was changed, and which of our lines resemble Eden's.

Every file has a SHA-256 checksum from before and after. The patcher checks **all** of them before it changes anything, so it only ever works on exactly the version it was made for.

To test the patcher itself: `powershell -ExecutionPolicy Bypass -File tests\Run-Tests.ps1`

## Licence

GPL-3.0-or-later, see [LICENSE](LICENSE). Eden is free software under the same licence; its source is at <https://git.eden-emu.dev/eden-emu/eden>.
