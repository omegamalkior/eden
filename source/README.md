# Source of the save-state feature

This folder holds only our own code. It contains no Eden files, no context or removed lines, and no
diff headers. You need an official Eden **v0.2.1** checkout to use it.

| Item | What it is |
| --- | --- |
| `new/` | Complete files we wrote, at the path they take in the Eden tree |
| `edits.json` | Lines to insert into existing files, given by line number only |
| `manifest.json` | SHA-256 of each file in `new/` |
| `check_no_eden.py` | Compares everything here with an Eden checkout |
| `known_matches.json` | Hashes of the single lines that also occur in Eden, each with the reason |

## New files

- `k_save_state.cpp` / `.h`: captures and restores a running game (guest memory, kernel objects,
  threads and host-side state) and reads and writes the state files.
- `savestate_hooks.cpp` / `.h`: a small registry. Parts of the emulator that keep state outside
  guest memory register a save and a load function here. It also handles pointer relocation and the
  short mute after a load.

## Edited areas

- **Kernel**: access for the save code, repeatable memory layout between runs, threads that pause
  safely between system calls, and clean-up that tolerates restored objects.
- **Memory and fibers**: fixed host addresses where possible, and safe reads while memory is being
  replaced.
- **Graphics services** (nvdrv, nvmap, buffer queue): save open devices, handles, mappings, events
  and sync counters, then rebuild them.
- **GPU**: wait for queued work before saving, drop caches after loading, and rebind engines that
  the game set up earlier.
- **Audio**: fresh effect state and memory pools after a load, and a short mute.
- **Controllers**: point shared controller memory at its new place.
- **Desktop window**: F5 saves, F7 loads, on-screen messages, automatic save on exit and automatic
  load on start. *Stop Emulation* moves to Ctrl+Shift+F5.

## How `edits.json` works

Each file entry has `sha256_before`, `sha256_after` and a list of `ops`. For each op, remove
`remove` lines starting at `line`, then put `insert` there. Line numbers are 1-based and always
refer to the original file. When `remove` is 0, insert before `line`. Hashes use LF line endings,
and a missing final newline stays missing.

## Checking it

    python check_no_eden.py path/to/official-eden

The check fails on any line that also exists in Eden and has not been reviewed, on any copied run of
three or more lines, and on any stretch of 20 or more code tokens shared with an Eden source file,
whatever the line breaks. The reviewed lines are single statements: mostly calls to, or names of,
Eden functions the feature has to use, plus common declarations and standard C++ idiom. They are
printed on every run. Add `--near` to also list text that is only similar.

### What still resembles Eden

Four original lines had to be replaced instead of inserted around. Three of the replacements look
like the line they replace, because they do the same thing with one part changed:

- the page-table read in `src/core/memory.cpp`
- the random-range return in `k_system_control.cpp`
- the *Stop Emulation* shortcut entry in `uisettings.cpp`, which has to keep Eden's names and
  controller buttons

Some inserts do a similar job to the Eden code beside them and so use the same names: the placeholder
reservation in `host_memory.cpp`, the unmap queue in `nvmap.cpp`, reopening devices in `nvdrv.cpp`,
the event reset in `nvhost_ctrl.cpp`, the sync counters in `syncpoint_manager.cpp`, the wait for the
GPU in `gpu.cpp`, and the effect set-up calls in the audio renderer.

## Licence

GPL-3.0-or-later, the same as the Eden code it is applied to.
