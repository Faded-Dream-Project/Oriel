#!/usr/bin/env python3
"""abi_dwarf_dump.py -- ABI drift check WITHOUT libabigail (same source
of truth abidiff reads: the DWARF).

Prints, for the shared object given as argv[1]:

  signatures mode: one line per EXPORTED function
      name (param-type, param-type, ...) -> ret-type
  structs mode:    one line per struct named in the PUBLIC headers
      name size=N { member:bytes(+offset), ... }

The public-header filter keeps INTERNAL structs (free to change in
refactoring) out of the baseline; signatures come only from the
exported set (liboriel.map).  Needs pyelftools and a -g build.

Exit 0 = dump produced; the DIFF against the checked-in baseline is
what tests/check_abi.sh judges.
"""
import glob
import os
import re
import subprocess
import sys

from elftools.elf.elffile import ELFFile


def die_name(die):
    return die.attributes.get("DW_AT_name", None)


def attr_val(die, name):
    a = die.attributes.get(name)
    if a is None:
        return None
    v = a.value
    if isinstance(v, bytes):
        return v.decode("utf-8", "replace")
    return v


def ref_off(die, name="DW_AT_type"):
    a = die.attributes.get(name)
    if a is None:
        return None
    return None


def type_name(die, depth=0):
    """Human-readable C type for a DIE (flattened)."""
    if die is None or depth > 14:
        return "?"
    tag = die.tag
    name = attr_val(die, "DW_AT_name")
    if tag in ("DW_TAG_base_type", "DW_TAG_typedef",
               "DW_TAG_structure_type", "DW_TAG_enumeration_type",
               "DW_TAG_union_type", "DW_TAG_class_type"):
        return name or "?"
    if tag == "DW_TAG_pointer_type":
        return type_name(deref(die), depth + 1) + "*"
    if tag == "DW_TAG_const_type":
        return "const " + type_name(deref(die), depth + 1)
    if tag == "DW_TAG_volatile_type":
        return "volatile " + type_name(deref(die), depth + 1)
    if tag == "DW_TAG_array_type":
        inner = type_name(deref(die), depth + 1)
        for c in die.iter_children():
            ub = attr_val(c, "DW_AT_upper_bound")
            if ub is not None:
                return "%s[%d]" % (inner, ub + 1)
        return inner + "[]"
    if tag == "DW_TAG_subroutine_type":
        return "fn"
    if tag == "DW_TAG_unspecified_type":
        return "void"
    return (name or tag.replace("DW_TAG_", ""))


_cache = {}


def deref(die):
    """Follow a DW_AT_type ref to the target DIE (cached per CU)."""
    if die is None:
        return None
    cu = die.cu
    a = die.attributes.get("DW_AT_type")
    if a is None:
        return None
    # DW_FORM_ref_addr is ABSOLUTE; DW_FORM_ref4 & friends are
    # CU-relative and must be offset into the CU's range.
    if a.form == "DW_FORM_ref_addr":
        addr = a.value
    else:
        addr = a.value + cu.cu_offset
    top = _cache.setdefault(id(cu), {})
    if addr not in top:
        top[addr] = cu.get_DIE_from_refaddr(addr)
    return top[addr]


def main():
    if len(sys.argv) < 4:
        print(__doc__)
        return 2
    so, incdir, mode = sys.argv[1], sys.argv[2], sys.argv[3]

    header_text = ""
    for h in glob.glob(os.path.join(incdir, "oriel", "*.h")):
        header_text += open(h, errors="replace").read()
    header_structs = set(re.findall(r"\b(oriel_\w+)\b", header_text))

    nm = subprocess.run(["nm", "-D", "--defined-only", so],
                        capture_output=True, text=True)
    exported = set()
    for ln in nm.stdout.splitlines():
        parts = ln.split()
        if len(parts) >= 3 and parts[1] in ("T", "i", "D", "B", "R", "W"):
            exported.add(parts[2].split("@")[0])   # strip @@Oriel_0.8

    lines = []
    with open(so, "rb") as f:
        elf = ELFFile(f)
        if not elf.has_dwarf_info():
            print("no DWARF in %s -- build with -g" % so, file=sys.stderr)
            return 2
        dw = elf.get_dwarf_info()
        for cu in dw.iter_CUs():
            for die in cu.iter_DIEs():
                if mode == "signatures":
                    if die.tag != "DW_TAG_subprogram":
                        continue
                    if not attr_val(die, "DW_AT_external"):
                        continue
                    name = attr_val(die, "DW_AT_name")
                    if name not in exported:
                        continue
                    params = []
                    for c in die.iter_children():
                        if c.tag == "DW_TAG_formal_parameter":
                            params.append(type_name(deref(c)))
                        elif c.tag == "DW_TAG_unspecified_parameters":
                            params.append("...")
                    # no DW_AT_type on a subprogram = void return
                    rt = die.attributes.get("DW_AT_type")
                    ret = type_name(deref(die)) if rt is not None else "void"
                    lines.append("%s(%s) -> %s" %
                                 (name, ", ".join(params), ret))
                elif mode == "structs":
                    if die.tag != "DW_TAG_structure_type":
                        continue
                    name = attr_val(die, "DW_AT_name")
                    if not name or name not in header_structs:
                        continue
                    if attr_val(die, "DW_AT_declaration"):
                        continue
                    sz = attr_val(die, "DW_AT_byte_size")
                    if sz is None:
                        continue
                    members = []
                    for c in die.iter_children():
                        if c.tag != "DW_TAG_member":
                            continue
                        mn = attr_val(c, "DW_AT_name") or "?"
                        mof = attr_val(c, "DW_AT_data_member_location")
                        tdie = deref(c)
                        msz = None
                        d = tdie
                        for _ in range(14):
                            if d is None:
                                break
                            if d.tag in ("DW_TAG_array_type",
                                        "DW_TAG_pointer_type"):
                                msz = d.tag.replace("DW_TAG_", "")
                                break
                            msz = attr_val(d, "DW_AT_byte_size")
                            if msz is not None:
                                break
                            d = deref(d)
                        members.append("%s:%s(+%s)" % (mn, msz, mof))
                    lines.append("%s size=%d { %s }" %
                                 (name, sz, ", ".join(members)))
                else:
                    print("mode must be signatures|structs",
                          file=sys.stderr)
                    return 2
    for line in sorted(set(lines)):
        print(line)
    return 0


if __name__ == "__main__":
    sys.exit(main())
