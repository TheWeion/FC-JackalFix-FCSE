#!/usr/bin/env python3
"""Regenerates the FCSE build's mirrored code from upstream's sources, so an upstream merge needs no
hand porting for the common changes (a module added, a setting added, renamed or re-ranged).

Reads:
  source/dllmain.cpp            the ASI build's module imports
  premake5-fcse.lua             the modules the FCSE build leaves out (its removefiles list)
  source/core/settings.ixx      the Pref enum and how each pref is read (type, ini section and key)
  source/ui/jackalfixmenu.ixx   each pref's menu row: label, kind, choices, range
  data/bin/plugins/FC2JackalFix.ini   the shipped values, used as defaults

Writes the blocks between `// <generated:NAME>` and `// </generated:NAME>` in
  source/fcse/fcse_main.cpp     imports
  source/fcse/settings.ixx      prefs, specs

  generate.py          rewrite the blocks
  generate.py --check  exit 1 if a block is out of date
Exits 2, naming what it could not read, when upstream changed shape in a way this does not know.
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

# Prefs with no FCSE row, and why. Each must be an int pref: the FCSE backend seeds it with 0.
NO_ROW = {
    "PREF_LARGEADDRESSAWARE": "FCSE.exe is linked large address aware already",
}

# The ini section whose rows show greyed: FCSE settles a row's flags once at startup, so the menu's
# "locked in multiplayer" rule becomes "edit bin\fcse.ini".
DISABLED_SECTION = "Debug"

# FCSE's page is one flat list, so rows from these menu sections, whose labels lean on the section
# heading ("Geometry", "Look Sensitivity"), carry its name.
PREFIXED_SECTIONS = {"Beyond Ultra", "Controller"}


class GenError(Exception):
    pass


def read(rel):
    return (ROOT / rel).read_text(encoding="utf-8")


def strip_comments(text):
    out, i, n = [], 0, len(text)
    while i < n:
        c = text[i]
        if c in "\"'":
            j = i + 1
            while j < n and text[j] != c:
                j += 2 if text[j] == "\\" else 1
            out.append(text[i:j + 1])
            i = j + 1
        elif text.startswith("//", i):
            while i < n and text[i] != "\n":
                i += 1
        elif text.startswith("/*", i):
            i = text.index("*/", i) + 2
        else:
            out.append(c)
            i += 1
    return "".join(out)


def split_args(text):
    """Top level comma split, strings and brackets respected."""
    args, depth, cur, i = [], 0, [], 0
    while i < len(text):
        c = text[i]
        if c == '"':
            j = i + 1
            while text[j] != '"':
                j += 2 if text[j] == "\\" else 1
            cur.append(text[i:j + 1])
            i = j + 1
            continue
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
        if c == "," and depth == 0:
            args.append("".join(cur).strip())
            cur = []
        else:
            cur.append(c)
        i += 1
    if "".join(cur).strip():
        args.append("".join(cur).strip())
    return args


def calls(text, name):
    """Every `name(...)` in text, as its argument list."""
    for m in re.finditer(r"\b%s\s*\(" % re.escape(name), text):
        depth, i = 1, m.end()
        while depth:
            c = text[i]
            if c == '"':
                i += 1
                while text[i] != '"':
                    i += 2 if text[i] == "\\" else 1
            elif c == "(":
                depth += 1
            elif c == ")":
                depth -= 1
            i += 1
        yield split_args(text[m.end():i - 1])


def unquote(arg):
    m = re.fullmatch(r'L?"((?:[^"\\]|\\.)*)"', arg.strip())
    if not m:
        raise GenError("expected a string literal, got %r" % arg)
    return m.group(1)


def number(arg):
    return float(arg.strip().rstrip("fF"))


def camel_words(key):
    return re.sub(r"(?<=[a-z])(?=[A-Z])|(?<=[A-Za-z])(?=[A-Z][a-z])", " ", key)


# ---- upstream sources -------------------------------------------------------------------------

def parse_prefs():
    text = strip_comments(read("source/core/settings.ixx"))
    m = re.search(r"export\s+enum\s+Pref\s*\{(.*?)\}", text, re.S)
    if not m:
        raise GenError("settings.ixx: no `export enum Pref`")
    names = [n.strip() for n in m.group(1).split(",") if n.strip()]
    if not names or names[-1] != "COUNT":
        raise GenError("settings.ixx: Pref enum does not end in COUNT")
    prefs = names[:-1]

    # How each pref is read: mPrefs[PREF_X] = Reader(..."Section", "Key", default...); a plain
    # identifier on the right is followed to its own `auto x = ...;`.
    reads = {}
    for pm in re.finditer(r"mPrefs\[(PREF_\w+)\]\s*=\s*(.*?);", text, re.S):
        pref, expr = pm.group(1), pm.group(2).strip()
        if re.fullmatch(r"\w+", expr):
            dm = re.search(r"auto\s+%s\s*=\s*(.*?);" % expr, text, re.S)
            if dm:
                expr = dm.group(1)
        fm = re.search(r"(Read\w+)\s*\(", expr)
        km = re.search(r'"(\w+)"\s*,\s*"(\w+)"\s*,\s*([^,)]+)', expr)
        if fm and km and pref not in reads:
            reads[pref] = {"reader": fm.group(1), "section": km.group(1), "key": km.group(2),
                           "code_default": km.group(3).strip(), "expr": expr}
    missing = [p for p in prefs if p not in reads]
    if missing:
        raise GenError("settings.ixx: cannot tell how these are read: " + ", ".join(missing))
    for pref, r in reads.items():
        r["type"] = {"ReadString": "string", "ReadFloat": "float", "ReadOptionalFloat": "float",
                     "ReadInt": "int", "ReadInteger": "int"}.get(r["reader"])
        if r["type"] is None:
            raise GenError("settings.ixx: %s read by unknown %s" % (pref, r["reader"]))
        # ReadOptionalFloat(reader, section, key, fallback, ...): a zero fallback means 0 is "off".
        r["optional_off"] = False
        if r["reader"] == "ReadOptionalFloat":
            args = next(calls(r["expr"], "ReadOptionalFloat"))
            r["optional_off"] = number(args[3]) == 0.0
    return prefs, reads


def parse_menu():
    text = strip_comments(read("source/ui/jackalfixmenu.ixx"))

    choices = {}
    for m in re.finditer(r"static\s+const\s+int\s+(\w+)\[\]\s*\{([^}]*)\}", text):
        choices[m.group(1)] = [int(v) for v in split_args(m.group(2))]
    for m in re.finditer(r"static\s+const\s+wchar_t\s*\*\s*const\s+(\w+)\[\]\s*\{([^}]*)\}", text):
        choices[m.group(1)] = [unquote(v) for v in split_args(m.group(2))]

    sections = {}
    for args in calls(text, "JACKALFIX_SECTION"):
        if args[0].startswith('L"'):  # skips the #define itself
            sections[args[1]] = unquote(args[0])

    rows = {}
    for m in re.finditer(r"static\s+(?:const\s+)?MenuRow\s+(\w+)\[\]\s*\{(.*?)\n\};", text, re.S):
        array, body = m.group(1), m.group(2)
        if array not in sections:
            continue
        for kind in ("Boolean", "BooleanFloat", "Enumeration", "Range"):
            for args in calls(body, kind):
                pref = args[1]
                if not pref.startswith("PREF_"):
                    raise GenError("jackalfixmenu.ixx: %s(%s) has no Pref" % (kind, args))
                row = {"kind": kind, "label": unquote(args[0]), "section": sections[array], "args": args}
                if kind == "Enumeration":
                    row["values"], row["labels"] = args[4], args[5]
                    for name in (args[4], args[5]):
                        if name not in choices:
                            raise GenError("jackalfixmenu.ixx: choice list %s not found" % name)
                if kind == "Range":
                    row["value"] = args[4]
                    row["min"], row["max"], row["step"] = (int(a) for a in args[5:8])
                    row["scale"] = number(args[8]) if len(args) > 8 else 1.0
                    row["format"] = unquote(args[9]) if len(args) > 9 else "%d"
                rows[pref] = row
    if not rows:
        raise GenError("jackalfixmenu.ixx: no menu rows found")
    return rows, choices


def parse_ini():
    values, section = {}, None
    for line in read("data/bin/plugins/FC2JackalFix.ini").splitlines():
        line = line.split("//")[0].split(";")[0].strip()
        if line.startswith("[") and line.endswith("]"):
            section = line[1:-1]
        elif "=" in line and section:
            key, value = (s.strip() for s in line.split("=", 1))
            values[(section, key)] = value
    return values


def parse_module_names():
    """dllmain.cpp's imports, minus the modules premake5-fcse.lua removes."""
    main = strip_comments(read("source/dllmain.cpp"))
    imports = re.findall(r"^\s*import\s+(\w+)\s*;", main, re.M)
    if not imports:
        raise GenError("dllmain.cpp: no imports found")

    lua = read("premake5-fcse.lua")
    m = re.search(r"--\s*<fcse-removed>(.*?)--\s*</fcse-removed>", lua, re.S)
    if not m:
        raise GenError("premake5-fcse.lua: no <fcse-removed> block")
    removed = set()
    for path in re.findall(r'"(source/[^"]+\.ixx)"', m.group(1)):
        if not (ROOT / path).exists():
            raise GenError("premake5-fcse.lua removes %s, which no longer exists" % path)
        mm = re.search(r"export\s+module\s+(\w+)\s*;", read(path))
        removed.add(mm.group(1))
    return [i for i in imports if i not in removed]


# ---- generation -------------------------------------------------------------------------------

def c_str(s):
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def c_float(v):
    text = repr(float(v))
    return text + "f"


def build_specs(prefs, reads, rows, choices, ini):
    def default(pref):
        r = reads[pref]
        value = ini.get((r["section"], r["key"]))
        if value is None:
            value = r["code_default"]
        return value.strip().strip('"')

    names, specs, used = {}, {}, []
    for pref in prefs:
        if pref in NO_ROW:
            continue
        r = reads[pref]
        row = rows.get(pref)
        names[pref] = row["label"] if row else camel_words(r["key"])
        if row and row["section"] in PREFIXED_SECTIONS and row["section"] not in row["label"]:
            names[pref] = "%s %s" % (row["section"], row["label"])

    # A label is the fcse.ini key, so two the same name their sections.
    seen = {}
    for pref, label in names.items():
        seen.setdefault(label, []).append(pref)
    for label, owners in seen.items():
        if len(owners) > 1:
            for pref in owners:
                section = rows[pref]["section"] if pref in rows else reads[pref]["section"]
                names[pref] = "%s %s" % (section, label)
    if len(set(names.values())) != len(names):
        raise GenError("setting names still collide after prefixing sections: %s" % names)

    for pref in prefs:
        r = reads[pref]
        if pref in NO_ROW:
            if r["type"] != "int":
                raise GenError("%s has no row but is a %s pref; the backend seeds only ints" % (pref, r["type"]))
            specs[pref] = "None(), // %s: %s" % (pref, NO_ROW[pref])
            continue

        name, row, dflt = c_str(names[pref]), rows.get(pref), default(pref)
        disabled = ", true" if r["section"] == DISABLED_SECTION else ""
        kind = row["kind"] if row else None

        def need(t):
            if r["type"] != t:
                raise GenError("%s: menu row %s stores a %s, settings.ixx reads a %s" % (pref, kind, t, r["type"]))

        if kind == "Boolean":
            need("int")
            spec = "Boolean(%s, %d%s)" % (name, int(float(dflt)) != 0, disabled)
        elif kind == "BooleanFloat":
            need("float")
            spec = "BooleanFloat(%s, %s)" % (name, c_float(1.0 if float(dflt) > 0 else 0.0))
        elif kind == "Enumeration":
            need("int")
            values, labels = choices[row["values"]], choices[row["labels"]]
            if len(values) != len(labels):
                raise GenError("%s: %s and %s differ in length" % (pref, row["values"], row["labels"]))
            if int(float(dflt)) not in values:
                print("warning: %s default %s is not one of its choices; the first is used" % (pref, dflt),
                      file=sys.stderr)
            for n in (row["values"], row["labels"]):
                if n not in used:
                    used.append(n)
            spec = "Enumeration(%s, %d, %s, %s)" % (name, int(float(dflt)), row["values"], row["labels"])
        elif kind == "Range" and row["value"] == "VALUE_FLOAT":
            need("float")
            spec = "Steps(%s, %s, %d, %d, %d, %s, %s%s)" % (
                name, c_float(dflt), row["min"], row["max"], row["step"], c_float(row["scale"]),
                c_str(row["format"]), ", true" if r["optional_off"] else "")
        elif kind == "Range" and row["value"] == "VALUE_INT":
            need("int")
            spec = "IntSteps(%s, %d, %d, %d, %d, %s%s)" % (
                name, int(float(dflt)), row["min"], row["max"], row["step"], c_str(row["format"]), disabled)
        elif kind is None and r["type"] == "string":
            spec = "Text(%s, %s%s)" % (name, c_str(dflt), disabled)
        elif kind is None and r["type"] == "int":
            spec = "TextInt(%s, %s%s)" % (name, c_str(str(int(float(dflt)))), disabled)
        else:
            raise GenError("%s: no FCSE row for a %s pref with menu row %s" % (pref, r["type"], kind))
        specs[pref] = spec + ","

    lines = []
    for n in used:
        if isinstance(choices[n][0], int):
            lines.append("static const int         %s[]{ %s };" % (n, ", ".join(map(str, choices[n]))))
        else:
            lines.append("static const char* const %s[]{ %s };" % (n, ", ".join(c_str(s) for s in choices[n])))
    lines += ["", "static const PrefSpec PrefSpecs[]", "{"]
    lines += ["    " + specs[p] for p in prefs]
    lines += ["};"]
    return lines


def replace_block(text, name, lines, path):
    pattern = re.compile(r"(^[ \t]*// <generated:%s>[^\n]*\n)(.*?)(^[ \t]*// </generated:%s>)" % (name, name),
                         re.S | re.M)
    if not pattern.search(text):
        raise GenError("%s: no <generated:%s> block" % (path, name))
    return pattern.sub(lambda m: m.group(1) + "".join(l + "\n" for l in lines) + m.group(3), text, count=1)


def main():
    check = "--check" in sys.argv[1:]
    try:
        prefs, reads = parse_prefs()
        rows, choices = parse_menu()
        ini = parse_ini()
        modules = parse_module_names()

        outputs = {
            "source/fcse/fcse_main.cpp": {"imports": ["import %s;" % m for m in modules]},
            "source/fcse/settings.ixx": {
                "prefs": ["    %s," % p for p in prefs] + ["", "    COUNT,"],
                "specs": build_specs(prefs, reads, rows, choices, ini),
            },
        }
        stale = []
        for path, blocks in outputs.items():
            old = read(path)
            new = old
            for name, lines in blocks.items():
                new = replace_block(new, name, lines, path)
            if new != old:
                stale.append(path)
                if not check:
                    (ROOT / path).write_text(new, encoding="utf-8", newline="\n")
    except GenError as e:
        print("generate.py: %s" % e, file=sys.stderr)
        return 2

    for path in stale:
        print(("out of date: " if check else "updated: ") + path)
    return 1 if check and stale else 0


if __name__ == "__main__":
    sys.exit(main())
