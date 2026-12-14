#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The link records of a shipped binary against its components (see licenses.nix).

  linkcheck.py <out> <owners.json> <records dir>...

Apart from mklicense.py, whose every change moves the binaries."""
import json, os, re, sys

# Programs a build links for itself (probes, tests), not shipped.
NOT_SHIPPED = re.compile(r"^(conftest|cmTC_|_configtest|fuzz|test|unit-tests|a\.out$)", re.I)
STORE = re.compile(r"/nix/store/([0-9A-Za-z]{32}-[^/]*)")


def linked(d, prog):
    """The store paths a program's link took code from: on ELF the archives lld
    extracted a member of, else every store archive on the command line; and the
    store objects it was given."""
    with open(f"{d}/{prog}.link", encoding="utf-8", errors="replace") as f:
        rec = [l.rstrip("\n").split(" ", 1) for l in f if " " in l]
    paths = [p for k, p in rec if k == "OBJ"]
    why, gmap = f"{d}/{prog}.why", f"{d}/{prog}.map"
    members = os.path.exists(why) or os.path.exists(gmap)
    if os.path.exists(why):
        with open(why, encoding="utf-8", errors="replace") as f:
            next(f, None)
            paths += [l.split("\t")[1].split("(")[0] for l in f if l.count("\t") >= 2]
    elif os.path.exists(gmap):
        # GNU ld's "Archive member included" section: `<archive>(<member>)` at
        # the start of a line, the reference indented under it.
        with open(gmap, encoding="utf-8", errors="replace") as f:
            paths += [l.split("(")[0] for l in f if l[:1] not in (" ", "\t", "\n") and "(" in l]
    else:
        paths += [p for k, p in rec if k in ("STOREA", "WHOLEA")]
    names = set()
    for p in paths:
        m = STORE.match(p)
        if m:
            h, _, n = m.group(1).partition("-")
            names.add(f"{h.lower()}-{n}")
    return names, members


def linkcheck(out, outs_json, dirs):
    """Every store path a shipped program's link took code from has to be an
    output of a derivation the license walk listed. This reports; CI is the gate
    (action-build, "License gate")."""
    with open(outs_json) as f:
        o = json.load(f)
    owner = o["names"]
    patterns = [(re.compile(p), comp) for p, comp in o["patterns"]]
    progs, unlisted = [], {}
    for d in dirs:
        if not os.path.isdir(d):
            continue
        for e in sorted(os.listdir(d)):
            prog = e[:-5]
            if not e.endswith(".link") or NOT_SHIPPED.match(prog):
                continue
            names, members = linked(d, prog)
            for n in names - owner.keys():
                owner.update({n: comp for pat, comp in patterns if pat.search(n)})
            miss = sorted(n for n in names if n not in owner)
            progs.append({"program": prog, "level": "member" if members else "archive",
                          "components": sorted({owner[n] for n in names if n in owner and owner[n]}),
                          "unlisted": miss})
            for n in miss:
                unlisted.setdefault(n, []).append(prog)
    os.makedirs(out)
    with open(f"{out}/link-check.json", "w") as f:
        json.dump({"programs": progs, "unlisted": unlisted}, f, indent=1)
    if not progs:
        print("link check: no link records", file=sys.stderr)
    for n, ps in sorted(unlisted.items()):
        print(f"link check: {n} is linked into {', '.join(ps[:5])} but no component lists it",
              file=sys.stderr)


linkcheck(sys.argv[1], sys.argv[2], sys.argv[3:])
