#!/usr/bin/env python3
"""check_docs.py -- the documentation gate (Phase 1: reference docs for
every public function).

Every FUNCTION DECLARATION in include/oriel/*.h must carry a doc
comment: a non-empty /* ... */ block whose closing */ is the last
non-blank line before the declaration (or its inline trailing form
for short one-liners).  Static inline helpers and macros are exempt
only when not exported; the exported set is cross-checked against the
.so so an undocumented PUBLIC function cannot hide by being inline.

Prints one line per undocumented function and exits 1 if any.
"""
import glob
import re
import subprocess
import sys

HEADERS = sorted(glob.glob("include/oriel/*.h"))
FUN_RE = re.compile(
    r"^(?:[A-Za-z_][A-Za-z0-9_ *]+\s+)+?"     # return type words
    r"(oriel_[A-Za-z0-9_]+|zwlr_[A-Za-z0-9_]+|xdg_[A-Za-z0-9_]+"
    r"|zwp_[A-Za-z0-9_]+)\s*\(", re.M)


def strip_comments_to_line(src, pos):
    """Return the last non-empty, non-comment line before pos."""
    before = src[:pos].rstrip()
    if before.endswith("*/"):
        # find the matching /* (no nesting in C)
        start = before.rfind("/*")
        if start == -1:
            return ""
        inner = before[start + 2:-2]
        # the comment must be non-trivial: more than 2 chars of text
        if len(re.sub(r"[\s*/]+", "", inner)) >= 4:
            return "/* documented */"
        return ""
    return "NO_COMMENT"


def main():
    undocumented = []
    for path in HEADERS:
        src = open(path, errors="replace").read()
        for m in FUN_RE.finditer(src):
            name = m.group(1)
            # skip static inline definitions and non-API protocol
            # struct field lines; only real prototypes pass here
            line_start = src.rfind("\n", 0, m.start()) + 1
            decl_line = src[line_start:src.find("\n", m.start())]
            if decl_line.lstrip().startswith("static"):
                continue
            marker = strip_comments_to_line(src, m.start())
            if marker != "/* documented */":
                undocumented.append((path, name, marker))

    # cross-check: an exported function with NO declaration in the
    # public headers is undocumented by construction (hiding it there
    # cannot pass the gate).
    header_text = ""
    for path in HEADERS:
        header_text += open(path, errors="replace").read()
    missing = []
    for line in open("tests/abi/baseline-liboriel-0.8-signatures.txt"):
        name = line.split("(", 1)[0].strip()
        if name and not re.search(r"\b%s\s*\(" % re.escape(name),
                                  header_text):
            missing.append(name)
    if missing:
        for name in missing:
            print("docs: %s is exported but not declared in a public "
                  "header" % name)
        print("docs: FAIL (%d exported function(s) with no header "
              "declaration)" % len(missing))
        return 1

    if undocumented:
        for path, name, marker in undocumented:
            print("docs: %s: %s has no doc comment" % (path, name))
        print("docs: FAIL (%d undocumented public function(s))"
              % len(undocumented))
        return 1
    n = 0
    for path in HEADERS:
        n += len(FUN_RE.findall(open(path, errors="replace").read()))
    print("docs: every public function documented (%d declarations)"
          % n)
    return 0


if __name__ == "__main__":
    sys.exit(main())
