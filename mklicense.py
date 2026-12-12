#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""License texts and source list of a shipped binary (see licenses.nix).

  mklicense.py component <row.json> <spdx text dir> <out>
  mklicense.py merge <out> <component out>...
  mklicense.py notice <out> <component out>...
  mklicense.py linkcheck <out> <outs.json> <records dir>...

Stdlib only, runs under python3Minimal. Archives are unpacked by bsdtar."""
import fnmatch, hashlib, html, json, os, re, shutil, stat, struct, subprocess, sys, tempfile, tomllib

LICENSE = re.compile(
    r"^(un)?licen[cs]e|^copying|^copyright|^notice|^patents|^artistic"
    r"|^ftl\.txt$|^readme\.ijg$|licen[cs]e", re.I)
CODE = re.compile(
    r"\.(c|cc|cpp|cxx|h|hh|hpp|hxx|inc|s|asm|py|pl|pm|go|rs|sh|m4|ac|am|in|cmake|js|ts|css"
    r"|java|rb|lua|json|ya?ml|toml|xml|po|pot|png|svg|gif|pdf)$", re.I)
MANPAGE = re.compile(r"\.[0-9][a-z]*$", re.I)
HEADER = re.compile(r"\.(c|cc|cpp|cxx|h|hh|hpp|hxx|inc|s|asm|m|mm|rs)$", re.I)
SKIP_DIR = re.compile(r"^(\.git|\.github|tests?|testsuite|testdata|unittests?|examples?|fuzz.*|benchmarks?)$", re.I)
GRANT = re.compile(
    r"permission is hereby granted|redistribution and use|permission to use, copy"
    r"|permission is granted to anyone", re.I)
OWNER = re.compile(r"^(portions )?(copyright\b.*(\d{4}|\(c\)|\u00a9)|\(c\) |\u00a9)", re.I)
# Standard texts with nothing to fill in. A permissive text carries its owner's
# copyright line, so it has to come from the source.
STANDARD = re.compile(r"^(A?GPL|LGPL|MPL|Apache|EPL|CDDL|Artistic|GFDL)-")
MAX_TEXT = 1 << 20
# The sentences some licenses want shown: the BSD advertising clause, OpenSSL,
# PHP, Zend; IJG and Khronos. Either quoted, or ended by the next clause.
ACK = re.compile(
    r"(?P<q>[\"\u201c]|''|``)?\s*(?P<s>this (?:product includes (?:[a-z]+ )?(?:software|the zend)"
    r"|software is based in part on the work of the)\b.{5,240}?)"
    r"(?(q)\s*(?:[\"\u201d]|'')|(?=\.?\s+(?:\(?\d[.)]|Neither |THIS SOFTWARE|LICENSE \d|\*\*|- )))", re.I)
NOTICE = """\
This program is a version modified by unpins, not the original distribution of
any component. Each one was built by unpins, with changes to its source or its
build where needed. `unpin source` lists and downloads the source of every
component and the patches applied to it, under that component's license.
"""


def nar_hash(path):
    """(sha256 hex, size) of the NAR of `path`."""
    h, size = hashlib.sha256(), 0

    def raw(b):
        nonlocal size
        h.update(b)
        size += len(b)

    def s(b):
        raw(struct.pack("<Q", len(b)) + b + b"\0" * (-len(b) % 8))

    def node(p):
        st = os.lstat(p)
        s(b"(")
        s(b"type")
        if stat.S_ISLNK(st.st_mode):
            s(b"symlink"); s(b"target"); s(os.readlink(p))
        elif stat.S_ISDIR(st.st_mode):
            s(b"directory")
            # macOS stores names that differ only in case with a suffix.
            for name, real in sorted((n.split(b"~nix~case~hack~")[0], n) for n in os.listdir(p)):
                s(b"entry"); s(b"("); s(b"name"); s(name); s(b"node")
                node(os.path.join(p, real))
                s(b")")
        else:
            s(b"regular")
            if st.st_mode & 0o100:
                s(b"executable"); s(b"")
            s(b"contents")
            raw(struct.pack("<Q", st.st_size))
            with open(p, "rb") as f:
                while chunk := f.read(1 << 20):
                    raw(chunk)
            raw(b"\0" * (-st.st_size % 8))
        s(b")")

    s(b"nix-archive-1")
    node(os.fsencode(path))
    return h.hexdigest(), size


def store_name(path):
    return re.sub(r"^[0-9a-z]{32}-", "", os.path.basename(path))


def unpack(path, tmp):
    """A directory with the content of `path`, or None for a lone file."""
    if os.path.isdir(path):
        return path
    d = tempfile.mkdtemp(dir=tmp)
    r = subprocess.run(["bsdtar", "-xf", path, "-C", d, "--no-same-permissions"],
                       stderr=subprocess.PIPE)
    if r.returncode != 0 and not os.listdir(d):
        return None
    if r.returncode != 0:
        sys.exit(f"{path}: {r.stderr.decode(errors='replace')}")
    subprocess.run(["chmod", "-R", "u+rwX", d], check=True)
    top = os.listdir(d)
    if len(top) == 1 and os.path.isdir(os.path.join(d, top[0])):
        return os.path.join(d, top[0])
    return d


def files(root, only):
    for base in (only or [""]):
        start = os.path.join(root, base)
        if os.path.isfile(start):
            yield base, start
            continue
        if not os.path.isdir(start):
            sys.exit(f"{start}: not in the source")
        for dp, dn, fn in os.walk(start):
            dn[:] = sorted(d for d in dn if not SKIP_DIR.match(d))
            for f in sorted(fn):
                p = os.path.join(dp, f)
                if os.path.isfile(p) and not os.path.islink(p):
                    yield os.path.relpath(p, root), p


def read_text(p):
    with open(p, "rb") as f:
        b = f.read(MAX_TEXT + 1)
    if len(b) > MAX_TEXT or b"\0" in b:
        return None
    try:
        t = b.decode("utf-8")
    except UnicodeDecodeError:
        t = b.decode("latin-1")
    t = t.replace("\r\n", "\n").strip("\n")
    return t + "\n" if t.strip() else None


def is_license(rel):
    *dirs, name = rel.split("/")
    if CODE.search(name):
        return False
    # COPYING-LGPL-2.1 and LICENSES/LGPL-2.1 are not man pages.
    if any(re.match(r"^licen[cs]es$", d, re.I) for d in dirs) or re.match(r"copying|(un)?licen[cs]e", name, re.I):
        return True
    return bool(LICENSE.search(name)) and not MANPAGE.search(name)


# A run of line comments, blank lines between them included; `#` is a comment
# unless it starts a C preprocessor directive.
COMMENT_LINE = (r"^[ \t]*(?://|;|#(?![ \t]*(?:if|ifdef|ifndef|else|elif|endif|define|undef"
                r"|include|import|pragma|error|warning|line)\b))[^\n]*\n")
LINES = f"{COMMENT_LINE}(?:(?:[ \\t]*\\n)*{COMMENT_LINE})*"


def grants(text):
    """(copyright lines, grant) of each comment block that carries both."""
    for m in re.finditer(r"/\*.*?\*/|" + LINES, text, re.S | re.M):
        block = m.group(0)
        if not (GRANT.search(block) and re.search("copyright", block, re.I)):
            continue
        lines = [re.sub(r"^[ \t]*(/\*+|\*+/|\*+|//+|[#;]+)?[ \t]*|[ \t]*\**/?[ \t]*$", "", l)
                 for l in block.splitlines()]
        start = next((i for i, l in enumerate(lines)
                      if GRANT.search(" ".join(lines[i:i + 2]))), None)
        if start is None:
            continue
        body = range(start, min(start + 60, len(lines)))
        closing = [i for i in body if re.search(r"[A-Z]{4,}[^a-z]*[A-Z]{3,}", lines[i])]
        if re.search("permission is granted to anyone", " ".join(lines[start:start + 2]), re.I):
            # zlib and Spencer: the disclaimer comes first, in plain case, and the
            # last numbered clause closes the grant.
            clause = [i for i in body if re.search(
                r"\bremoved\b|misrepresented as being|original software", " ".join(lines[max(i - 1, start):i + 1]), re.I)]
            if clause:
                closing = [next((i for i in range(clause[-1], min(clause[-1] + 3, len(lines)))
                                 if lines[i].endswith(".") or not lines[i]), clause[-1])]
            start = next((i for i in range(start) if re.search("provided .{0,2}as.is", lines[i], re.I)), start)
        if closing:
            # The warranty disclaimer, in capitals, closes every other one.
            end = min(max(closing[-1], start + 7), len(lines) - 1)
        else:
            end = next((i for i in body if i >= start + 8 and not lines[i]), body[-1])
        owners = [l for l in lines[:end + 1] if OWNER.match(l)] \
            or [l for l in lines[:start] if re.search(r"copyright.*\d{4}", l, re.I)]
        body = [l for l in lines[start:end + 1] if not OWNER.match(l)]
        yield owners, re.sub(r"\n{3,}", "\n\n", "\n".join(body)).strip("\n")


def flat(text):
    return re.sub(r"\W+", " ", text).strip().lower()


def acknowledgements(text):
    text = re.sub(r"\s+", " ", re.sub(r"(?m)^[ \t]*(\*(?!\*)|//|#|;|\u2502)+", " ", text))
    for m in ACK.finditer(text):
        s = m["s"].strip().rstrip(".,")
        # Not a template's blank, and not prose about the clause.
        if not re.search(r"<(organization|copyright|year|name|owner)|\[|acknowledge?ment", s, re.I):
            yield s[0].upper() + s[1:] + "."


def html_texts(page):
    """(name, text) of Rust's COPYRIGHT-library.html: the page, then the license
    files it repeats under each crate."""
    def plain(t):
        return html.unescape(re.sub(r"<[^>]*>", "", t))
    pre = re.compile(r"<summary>(.*?)</summary>\s*<pre>(.*?)</pre>", re.S)
    body = plain(pre.sub(r"\1", page[page.index("<body"):]))
    yield "COPYRIGHT-library", re.sub(r"\n\s*\n+", "\n\n", re.sub(r"(?m)^[ \t]+|[ \t]+$", "", body)).strip("\n") + "\n"
    for name, text in pre.findall(page):
        yield plain(name), plain(text).strip("\n") + "\n"


def crate_ids(expr):
    """SPDX ids of a crate's license field, less the copyleft alternatives."""
    alts = [re.findall(r"[A-Za-z0-9][\w.+-]*", re.sub(r"\b(AND|WITH)\b", " ", a))
            for a in re.split(r"\bOR\b|/", expr)]
    free = [a for a in alts if not any("GPL" in i for i in a)]
    return dict.fromkeys(i for a in free or alts for i in a)


def standard_text(spdx_dir, i):
    for p in (f"{spdx_dir}/{i}.txt", f"{spdx_dir}/deprecated_{i}.txt"):
        if os.path.isfile(p):
            return read_text(p)


def component(row_path, spdx_dir, out):
    with open(row_path) as f:
        row = json.load(f)
    tmp = tempfile.mkdtemp()
    os.makedirs(f"{out}/texts")
    texts, seen, sources, notices = [], set(), [], {}

    def add(name, text):
        i = hashlib.sha256(text.encode()).hexdigest()[:16]
        if i in seen:
            return
        seen.add(i)
        with open(f"{out}/texts/{i}", "w", encoding="utf-8") as f:
            f.write(text)
        texts.append((i, re.sub(r"[^\x20-\x7e]", "_", name)))

    upstream = iter(row["upstream"])
    for kind in ("sources", "patches", "crates"):
        for p in row[kind]:
            h, size = nar_hash(p)
            sources.append((kind, store_name(p), size, h, next(upstream)))
    for p in row["texts"]:
        if p.endswith(".html"):
            with open(p, encoding="utf-8") as f:
                for name, t in html_texts(f.read()):
                    add(name, t)
        else:
            add(store_name(p), read_text(p))
    crates, bare = [], {}

    def crate(sub):
        with open(f"{sub}/Cargo.toml", "rb") as f:
            m = tomllib.load(f)["package"]
        found = False
        for rel, full in files(sub, []):
            if is_license(rel) and (t := read_text(full)):
                found = True
                add(f"{m['name']}-{m['version']}/{rel}", t)
        lic = m.get("license", "")
        if not found:
            if not lic:
                sys.exit(f"crate {m['name']} {m['version']}: no license file and no license field")
            bare.update(dict.fromkeys(crate_ids(lic), f"{m['name']} {m['version']}"))
        crates.append(f"{m['name']} {m['version']}: {lic or 'see its license file'}"
                      + "".join(f"\n    {a}" for a in m.get("authors", [])))

    for kind in ("sources", "crates"):
        for p in row[kind]:
            root = unpack(p, tmp)
            if kind == "crates" and os.path.isfile(f"{root}/Cargo.toml"):
                crate(root)
                shutil.rmtree(root)
                continue
            it = files(root, row["only"]) if root else [(store_name(p), p)]
            for rel, full in it:
                # Cargo's staging holds one archive per crate.
                if kind == "crates" and re.search(r"\.(crate|tar\.gz)$", rel):
                    sub = unpack(full, tmp)
                    crate(sub)
                    shutil.rmtree(sub)
                    continue
                if is_license(rel) or any(fnmatch.fnmatch(rel, g) for g in row["globs"]):
                    if t := read_text(full):
                        add(rel, t)
                elif HEADER.search(rel) and (t := read_text(full)):
                    for owners, g in grants(t):
                        key = re.sub(r"\W+", " ", g).lower()
                        _, who = notices.setdefault(key, (g, {}))
                        who.update(dict.fromkeys(owners))
    for i, who in bare.items():
        if not (t := standard_text(spdx_dir, i)):
            sys.exit(f"crate {who}: no license file, and no standard text for {i}")
        add(f"{i} (standard text)", t)
    if crates:
        add("Rust crates", "\n".join(sorted(crates)) + "\n")
    if notices:
        add("notices in the source files", ("\n" + "-" * 70 + "\n\n").join(
            "\n".join(who) + "\n\n" + g + "\n" for g, who in notices.values()))
    acks = list(row["acknowledge"])
    for i, _ in texts:
        with open(f"{out}/texts/{i}", encoding="utf-8") as f:
            acks += acknowledgements(f.read())
    own = " ".join(flat(open(f"{out}/texts/{i}", encoding="utf-8").read()) for i, _ in texts)
    for l in row["license"]:
        # LGPL-3 is written as additions to GPL-3.
        for i in [l] + ([l.replace("LGPL", "GPL", 1)] if l.startswith("LGPL-3") else []):
            if STANDARD.match(i) and (t := standard_text(spdx_dir, i)):
                # The source's own copy differs only in line breaks and the FSF's
                # address: look for its first words of substance.
                if flat(t)[:60] not in own:
                    add(f"{i} (standard text)", t)
    if not texts:
        sys.exit(f"{row['pname']} {row['version']}: no license text found; "
                 "add it to licenses-overrides.nix")
    with open(f"{out}/row.json", "w") as f:
        json.dump({"name": row["pname"], "version": row["version"], "license": row["license"],
                   "texts": texts, "sources": sources, "acknowledge": list(dict.fromkeys(acks))}, f)


def load(parts):
    rows = []
    for part in parts:
        with open(f"{part}/row.json") as f:
            rows.append((part, json.load(f)))
    # The same sentence comes with different line breaks and quoting.
    acks = {flat(a): a for _, r in rows for a in r["acknowledge"]}
    return rows, NOTICE + "".join(f"\n{a}\n" for a in sorted(acks.values()))


def merge(out, parts):
    lic = f"{out}/unpin/licenses"
    os.makedirs(lic)
    rows, notice = load(parts)
    blob = bytearray(notice.encode())
    index, sources, at = [f"notice\t0\t{len(blob)}"], [], {}
    for part, r in rows:
        index.append(f"component\t{r['name']}\t{r['version']}\t{', '.join(r['license'])}")
        for i, name in r["texts"]:
            if i not in at:
                with open(f"{part}/texts/{i}", "rb") as f:
                    t = f.read()
                at[i] = f"{len(blob)}\t{len(t)}"
                blob += t
            index.append(f"text\t{at[i]}\t{name}")
        if r["sources"]:
            sources.append(f"component\t{r['name']}\t{r['version']}")
            kinds = {"sources": "source", "patches": "patch", "crates": "crates"}
            sources += [f"{kinds[k]}\t{n}\t{s}\t{h}" for k, n, s, h, _ in r["sources"]]
    # One entry for all texts: they repeat each other, and the ZIP compresses
    # each entry alone.
    with open(f"{lic}/texts", "wb") as f:
        f.write(blob)
    with open(f"{lic}/index", "w") as f:
        f.write("\n".join(index) + "\n")
    with open(f"{out}/unpin/sources", "w") as f:
        f.write("\n".join(sources) + "\n")
    # `unpin` accepts 16 MiB in one entry.
    if len(blob) > 12 << 20:
        sys.exit(f"license texts too big: {len(blob)} bytes")


def notice(out, parts):
    """The same content for the release's notice file, with the upstream URLs."""
    rows, text = load(parts)
    components, texts = [], {}
    for part, r in rows:
        for i, _ in r["texts"]:
            if i not in texts:
                with open(f"{part}/texts/{i}", encoding="utf-8") as f:
                    texts[i] = f.read()
        components.append({
            "name": r["name"], "version": r["version"], "license": r["license"],
            "texts": r["texts"],
            "sources": [{"kind": k, "name": n, "size": s, "sha256": h, "upstream": u}
                        for k, n, s, h, u in r["sources"]]})
    os.makedirs(out)
    with open(f"{out}/notice.json", "w", encoding="utf-8") as f:
        json.dump({"notice": text, "components": components, "texts": texts}, f,
                  ensure_ascii=False, indent=1)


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


def seen(dirs):
    """Every store name the records mention."""
    names = set()
    for d in dirs:
        if os.path.isdir(d):
            for e in os.listdir(d):
                with open(f"{d}/{e}", encoding="utf-8", errors="replace") as f:
                    names.update(f"{h.lower()}-{n}" for h, n in
                                 (m.group(1).split("-", 1) for m in STORE.finditer(f.read())))
    return names


def linkcheck(out, outs_json, dirs):
    """Every store path a shipped program's link took code from has to be an
    output of a derivation the license walk listed. A warning for now."""
    with open(outs_json) as f:
        o = json.load(f)
    owner = o["names"]
    for re_, comp in o["patterns"]:
        pat = re.compile(re_)
        owner.update({n: comp for n in seen(dirs) if pat.search(n)})
    progs, unlisted = [], {}
    for d in dirs:
        if not os.path.isdir(d):
            continue
        for e in sorted(os.listdir(d)):
            prog = e[:-5]
            if not e.endswith(".link") or NOT_SHIPPED.match(prog):
                continue
            names, members = linked(d, prog)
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


cmd, args = sys.argv[1], sys.argv[2:]
if cmd == "component":
    component(*args[:3])
elif cmd == "merge":
    merge(args[0], args[1:])
elif cmd == "linkcheck":
    linkcheck(args[0], args[1], args[2:])
else:
    notice(args[0], args[1:])
