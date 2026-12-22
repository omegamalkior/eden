#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Checks that this folder carries no text copied from Eden.

Usage: check_no_eden.py <path to an official Eden checkout> [--near]

Every inserted line in edits.json and every line of the files in new/ is compared, with
whitespace normalised, against every text file of the checkout. Short or generic lines (braces,
includes, plain returns, licence tags) are only counted. Everything else that also exists in Eden
is listed. Lines that were looked at by hand are recorded in known_matches.json as hashes, with the
reason (mostly single calls to, or names of, Eden functions the code has to use); anything not recorded there fails the check, and so
does any run of three or more lines that also stand together, in the same order, in an Eden file
(blank lines ignored), unless all of them are generic. A second pass ignores line breaks, comments
and includes, and fails on any stretch of 20 or more code tokens shared with an Eden source file.

--near also prints lines that match once names and numbers are blanked out, runs of four or more
lines that match that way, and lines very similar to one in the Eden file they are inserted into.
That list is for reading, not pass or fail.
"""
import difflib
import hashlib
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SKIP = {".git", ".cache", "build"}
TOKEN = re.compile(r"[A-Za-z_]\w*|\d[\w.]*|\"[^\"]*\"|[^\s\w]")
CODE = re.compile(r"//[^\n]*|/\*.*?\*/|#\s*include[^\n]*|\"(?:[^\"\\\n]|\\.)*\"|"
                  r"[A-Za-z_]\w*|\d[\w.']*|::|->|[^\s\w]", re.S)
STRETCH = 12
LIMIT = 20
GENERIC = re.compile(
    r"#\s*(include|pragma|if|ifdef|ifndef|else|elif|endif)\b.*|"
    r"(//|#|\*|<!--)?\s*SPDX-.*|"
    r"return( [\w:.\-]+)?;|(break|continue);|(public|private|protected|default):|"
    r"(\}\s*)?(else|do|try)\s*\{?|(\}\s*)?//\s*([Aa]nonymous )?namespace.*|"
    r"(\}\s*//\s*)?(inline )?namespace( [\w:]+)?\s*\{?|"
    r"(struct|class|enum class) \w+;|using namespace [\w:]+;|template <typename \w+>|"
    r"if \(!?\w+\) \{|for \(;;\) \{|while \(true\) \{|switch \(\w+\) \{"
)


def norm(line):
    return " ".join(line.split())


def generic(text):
    return len(re.findall(r"\w", text)) < 8 or GENERIC.fullmatch(text) is not None


def shape(text):
    return " ".join("N" if t[0].isdigit() else "S" if t[0] == '"' else
                    "I" if t[0].isalpha() or t[0] == "_" else t for t in TOKEN.findall(text))


def digest(text):
    return hashlib.sha256(text.encode()).hexdigest()[:16]


def code(text):
    return [m.group() for m in CODE.finditer(text) if not re.match(r"//|/\*|#\s*include", m.group())]


def shared_code(root):
    """Finds token stretches our text shares with Eden sources. Returns [(length, ours, eden)]."""
    ours, index, best = [], {}, {}
    for name, _, first, block in our_blocks():
        words = code("\n".join(block))
        for i in range(len(words) - STRETCH + 1):
            index.setdefault(tuple(words[i:i + STRETCH]), []).append((len(ours), i))
        ours.append((f"{name} op/line {first}", words))
    starts = {key[:2] for key in index}
    for folder, _, names in os.walk(os.path.join(root, "src")):
        for name in names:
            if not name.endswith((".cpp", ".h", ".inc", ".mm", ".cc", ".txt")):
                continue
            full = os.path.join(folder, name)
            with open(full, encoding="utf-8", errors="replace") as f:
                words = code(f.read())
            for i in range(len(words) - STRETCH + 1):
                if (words[i], words[i + 1]) not in starts:
                    continue
                for which, j in index.get(tuple(words[i:i + STRETCH]), ()):
                    mine, n = ours[which][1], STRETCH
                    while i + n < len(words) and j + n < len(mine) and words[i + n] == mine[j + n]:
                        n += 1
                    if n > best.get((which, j + n), (0, ""))[0]:
                        best[which, j + n] = (n, os.path.relpath(full, root).replace(os.sep, "/"))
    return sorted(((n, ours[w][0], where, " ".join(ours[w][1][end - n:end]))
                   for (w, end), (n, where) in best.items()), reverse=True)


def our_blocks():
    """Yields (name, target path, first line, lines) for each contiguous block of our text."""
    with open(os.path.join(HERE, "edits.json"), encoding="utf-8") as f:
        edits = json.load(f)
    for entry in edits["files"]:
        for op in entry["ops"]:
            if op["insert"]:
                yield "edit " + entry["path"], entry["path"], op["line"], op["insert"]
    with open(os.path.join(HERE, "manifest.json"), encoding="utf-8") as f:
        manifest = json.load(f)
    for entry in manifest["new_files"]:
        with open(os.path.join(HERE, "new", entry["path"]), encoding="utf-8") as f:
            yield "new " + entry["path"], None, 1, f.read().splitlines()


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    if len(args) != 1 or not os.path.isdir(os.path.join(args[0], "src")):
        print(__doc__)
        return 2
    root = args[0]
    near = "--near" in sys.argv
    lines, shapes, triples, quads, count = {}, {}, {}, {}, 0
    for folder, dirs, names in os.walk(root):
        dirs[:] = [d for d in dirs if d not in SKIP]
        for name in names:
            full = os.path.join(folder, name)
            with open(full, "rb") as f:
                raw = f.read()
            if b"\0" in raw[:8192]:
                continue
            count += 1
            rel = os.path.relpath(full, root).replace(os.sep, "/")
            texts = [norm(line) for line in raw.decode("utf-8", "replace").splitlines()]
            body = [(text, number) for number, text in enumerate(texts, 1) if text]
            forms = [shape(text) for text, _ in body] if near else []
            for i, (text, number) in enumerate(body):
                lines.setdefault(text, []).append((rel, number))
                if i + 2 < len(body):
                    triples.setdefault(tuple(t for t, _ in body[i:i + 3]), (rel, number))
                if near:
                    shapes.setdefault(forms[i], (rel, number))
                    if i + 3 < len(body):
                        quads.setdefault(tuple(forms[i:i + 4]), (rel, number))
    with open(os.path.join(HERE, "known_matches.json"), encoding="utf-8") as f:
        known = {k["hash"]: k["reason"] for k in json.load(f)["matches"]}

    total = trivial = listed = unknown = runs = 0
    for name, target, first, block in our_blocks():
        body = [(i, norm(line)) for i, line in enumerate(block) if line.strip()]
        total += len(body)
        for index, text in body:
            if text not in lines:
                continue
            if generic(text):
                trivial += 1
                continue
            listed += 1
            where = [w for w in lines[text] if w[0] == target] or lines[text]
            reason = known.get(digest(text))
            unknown += reason is None
            print(f"{'known' if reason else 'NEW  '} {name} op/line {first}+{index} = "
                  f"{where[0][0]}:{where[0][1]} ({len(lines[text])}x) {digest(text)}  {text}")
        for i in range(len(body) - 2):
            part = tuple(t for _, t in body[i:i + 3])
            if part in triples and not all(map(generic, part)):
                runs += 1
                print(f"RUN   {name} op/line {first}+{body[i][0]} = {triples[part][0]}:"
                      f"{triples[part][1]}  " + " | ".join(part))
        if not near:
            continue
        own = []
        if target:
            with open(os.path.join(root, target), encoding="utf-8") as f:
                own = [n for n in map(norm, f) if len(n) > 20]
        forms = [shape(text) for _, text in body]
        for i, (index, text) in enumerate(body):
            key = tuple(forms[i:i + 4])
            if len(key) == 4 and key in quads and len(" ".join(key).split()) >= 24:
                print(f"FORM  {name} {first}+{index} ~ {quads[key][0]}:{quads[key][1]}  "
                      + " | ".join(t for _, t in body[i:i + 4]))
            if generic(text) or text in lines:
                continue
            if len(forms[i].split()) >= 16 and forms[i] in shapes:
                print(f"SHAPE {name} {first}+{index} ~ {shapes[forms[i]][0]}:"
                      f"{shapes[forms[i]][1]}  {text}")
            if len(text) > 20 and difflib.get_close_matches(text, own, 1, 0.82):
                print(f"CLOSE {name} {first}+{index}  {text}")

    stretches = shared_code(root)
    long = [s for s in stretches if s[0] >= LIMIT]
    for size, mine, where, text in stretches if near else long:
        print(f"CODE  {size} tokens {mine} = {where}  {text}")
    print(f"longest shared stretch of code: {stretches[0][0] if stretches else 0} tokens; "
          f"{len(long)} of {LIMIT} or more")
    print(f"{count} Eden files; {total} of our lines; {trivial} generic matches; {listed} other "
          f"matches, {unknown} of them not recorded; {runs} copied runs of 3 or more")
    return 1 if unknown or runs or long else 0


if __name__ == "__main__":
    sys.exit(main())
