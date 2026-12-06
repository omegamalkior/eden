# aspect_sync descriptors (custom Eden build)

With the setting **Sync ultrawide mod aspect** on (`[Renderer] mod_aspect_sync=true`, the default),
Eden keeps an aspect / ultrawide mod in step with the render area: while the game runs it works out
a ratio `k` from the window shape (or the Aspect Ratio setting) and writes values derived from `k`
into the mod's data in guest memory, 4 times a second, only when they differ. It can also write
them into the mod's `.pchtxt` / `.ips` file so the next boot starts right.

What to write and where comes from one JSON file per game. To support a new game, write one file.

## Where descriptor files are read from

1. `<folder of eden.exe>/aspect_sync/*.json` – defaults shipped with the build (this folder).
2. `<Eden user folder>/aspect_sync/*.json` – your own; a file with the same name replaces a default.
3. `<load folder>/<title id>/<mod folder>/aspect_sync.json` – travels with the mod and applies to
   that mod only (its `mods` defaults to that folder).

Files are read again on every game boot. The log shows which descriptors matched, e.g.
`ModAspectSync: descriptor 'Bayonetta 2 21:9 ultrawide' (...) matches 01007960049A0000, 2 enabled mod(s)`.
Files that fail to parse are skipped with a warning naming the problem. `//` comments are allowed.

## Format

```jsonc
{
  "name": "Game ultrawide",                 // shown in the log
  "title_ids": ["0100XXXXXXXXXXXX"],        // one or more (hex)
  "mods": ["[21.9 Ultrawide*"],             // mod folder names, * and ? allowed, case-insensitive;
                                            // leave out = any (then the memory signature decides)
  "ratio": {
    "base": "16:9",       // k = aspect / base   (number or "W:H")
    "min": 1.0,           // clamp k
    "max": 3.0,
    "snap_to_1": 0.004,   // |k - 1| below this -> k = 1
    "presets": { "21:9": 1.3125 }   // optional fixed k per Aspect Ratio setting:
                                     // "16:9", "4:3", "21:9", "16:10", "stretch"
  },
  "memory": {                               // where the values go in guest memory
    "search_from": "code_start",            // "code_start" (process code start), "main", or a
                                            // module name as listed in Eden's module list
    // either: scan every mapped page from there, checking the signature at this page offset
    "page_offset": "0xD40",
    // or: a fixed offset from search_from (the signature, if given, then only verifies it)
    // "offset": "0x120DD40",
    "signature": "42 32 55 57 ?? ?? 50 45",  // hex bytes, ?? = any byte
    "pointer_chain": ["0x10", "0x8"],       // optional: [[block + 0x10] + 0x8] (64-bit pointers)
    "settle_seconds": 0,                    // wait after the block first appears
    "max_scan_mb": 1024
  },
  "values": [                               // written at block (+ pointer chain) + at
    { "at": "0x10", "type": "f32", "value": "k" },
    { "at": "0x14", "type": "f32", "value": "640 * (k - 1)" }
  ],
  "files": [                                // optional; path is relative to each matching mod folder
    {
      "path": "exefs/1.2.0.pchtxt",
      "format": "pchtxt",                   // "pchtxt": rewrites the "ADDR VALUE" line whose ADDR is "at"
                                            // "ips": overwrites bytes inside an existing IPS/IPS32 record
                                            //        whose range covers "at" (patch offset)
      "values": [ { "at": "0120DD50", "type": "f32", "value": "k" } ],
      "comment": {                          // optional: replace the line starting with this
        "starts_with": "// shared data: ",
        "text": "// shared data: ratio {k}" // {k} and {aspect} -> 5 decimals
      }
    }
  ],
  "update_files_before_boot": true          // also write the files when the game is started
}
```

* **Aspect** is the render area width / height with Aspect Ratio = Stretch to Window, otherwise the
  setting's ratio (16:9, 4:3, 21:9, 16:10). Before boot (files only) Stretch uses the screen Eden is on.
* **Value expressions** may use `k`, `aspect`, numbers, `+ - * /`, parentheses and
  `min(a,b) max(a,b) abs(x) round(x) floor(x) ceil(x)`. `k` is rounded to a float first.
* **Types**: `f32` (default), `f64`, `u8`, `u16`, `u32`, `s32`, `u64` (integers are rounded,
  little-endian). A resolution pair is two values, e.g. `round(1080 * aspect)` and `1080`.
* Memory is re-checked every tick: if the signature disappears (game reloaded the module, save
  state, reboot) the block is searched for again once a second.
* Mod files are written in every mod folder matching `mods` that contains the file, enabled or not;
  memory is written only while at least one matching mod is enabled.
* A descriptor needs `values` (with `memory`), `files`, or both.

The shipped examples, `metroid-dread.json` and `bayonetta-2.json`, are complete descriptors.
