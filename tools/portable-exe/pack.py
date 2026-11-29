#!/usr/bin/env python3
"""Pack the SASAMI2k app tree into one portable executable.

    python pack.py --app <repo>\\app --stub SASAMI2k-launcher.exe --out SASAMI2k.exe
    python pack.py icon <repo>\\app\\sasami2k.exe sasami2k.ico      # icon for the stub build
    python pack.py verify SASAMI2k.exe --app <repo>\\app            # re-read and compare

Output layout: [stub] [payload] [footer "S2KPORT1" | u64 offset | u64 length].
Payload records: u16 name length | UTF-8 name ('\\'-separated) | u32 size | bytes; a
zero name length ends it. Records are sorted by name, so the same inputs always give
the same bytes.

A registration-free COM manifest (sasami2k.exe.manifest) is generated into the payload:
it tells Windows which CLSID each .ax file serves, so the player creates its DirectShow
filters without any registry entries.
"""
import argparse
import os
import struct
import sys

MAGIC = b"S2KPORT1"

# CLSIDs served by each filter module (from DllRegisterServer / the player's CLSID table).
FILTERS = [
    ("Sasami.ax", [("{6FFBDFFE-C9CE-11D3-BBAA-52544C191AD1}", "Nuclei's Sasami"),
                   ("{6FFBDFFF-C9CE-11D3-BBAA-52544C191AD1}", "Sasami property page"),
                   ("{6FFBDFFF-C9CE-11DA-BBAA-52544C191AD1}", "Sasami property page")]),
    ("Sasami4a.ax", [("{6FFBDFFE-C9CE-11DB-BBAA-52544C191AD1}", "Nuclei's Sasami for Audio"),
                     ("{6FFBDFFF-C9CE-11DB-BBAA-52544C191AD1}", "Sasami for Audio property page")]),
    ("Sasamiv4a.ax", [("{FD501041-8EBE-11DE-8183-00AA00577DA1}", "Nuclei's Video for Audio")]),
]
PLAYER = "sasami2k.exe"

# Per-user state that lives beside the portable exe, never inside it.
EXCLUDE = {"sasami2k.ini", "sasami2k_translator.ini", "sasami2k.m3u", "sasami2k_log.txt",
           "thumbs.db", "desktop.ini"}
EXCLUDE_SUFFIX = (".bak", ".tmp")


def manifest():
    def esc(t):
        return t.replace("&", "&amp;").replace("'", "&apos;")
    files = "\n".join(
        f'  <file name="{name}">\n' + "".join(
            f'    <comClass clsid="{clsid}" threadingModel="Both" description="{esc(desc)}"/>\n'
            for clsid, desc in classes) + '  </file>'
        for name, classes in FILTERS)
    return ("<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\r\n"
            "<!-- Registration-free COM for the SASAMI2k DirectShow filters (portable build). -->\r\n"
            "<assembly xmlns=\"urn:schemas-microsoft-com:asm.v1\" manifestVersion=\"1.0\">\r\n"
            "  <assemblyIdentity type=\"win32\" name=\"Nuclei.SASAMI2k\" version=\"1.0.757.0\" "
            "processorArchitecture=\"x86\"/>\r\n"
            + files.replace("\n", "\r\n") + "\r\n</assembly>\r\n").encode("utf-8")


def collect(app):
    entries = {}
    for root, dirs, files in os.walk(app):
        dirs.sort()
        for f in files:
            rel = os.path.relpath(os.path.join(root, f), app).replace("/", "\\")
            low = f.lower()
            if low in EXCLUDE or low.endswith(EXCLUDE_SUFFIX):
                continue
            with open(os.path.join(root, f), "rb") as fh:
                entries[rel] = fh.read()
    names = {k.lower() for k in entries}
    for name, _ in FILTERS:
        if name.lower() not in names:
            sys.exit(f"missing filter module {name} in {app}")
    if PLAYER not in names:
        sys.exit(f"missing {PLAYER} in {app}")
    if PLAYER + ".manifest" in names:
        sys.exit(f"{app} already has a {PLAYER}.manifest; remove it, pack.py generates it")
    entries[PLAYER + ".manifest"] = manifest()
    return entries


def payload(entries):
    out = bytearray()
    for name in sorted(entries, key=str.lower):
        b = name.encode("utf-8")
        out += struct.pack("<H", len(b)) + b + struct.pack("<I", len(entries[name])) + entries[name]
    out += struct.pack("<H", 0)
    return bytes(out)


def read_payload(path):
    data = open(path, "rb").read()
    foot = data[-24:]
    if foot[:8] != MAGIC:
        sys.exit(f"{path}: no payload footer")
    off, length = struct.unpack("<QQ", foot[8:])
    p, end, out = off, off + length, {}
    while True:
        (n,) = struct.unpack_from("<H", data, p); p += 2
        if n == 0:
            break
        name = data[p:p + n].decode("utf-8"); p += n
        (size,) = struct.unpack_from("<I", data, p); p += 4
        out[name] = data[p:p + size]; p += size
    assert p == end, "payload length mismatch"
    return out


def extract_icon(exe, ico, group="MAINICON"):
    import pefile  # only needed for this helper
    pe = pefile.PE(exe)
    res = {e.id: e for e in pe.DIRECTORY_ENTRY_RESOURCE.entries}
    def first_lang(entry):
        return entry.directory.entries[0].data.struct
    def blob(s):
        return pe.get_data(s.OffsetToData, s.Size)
    grp = next(e for e in res[14].directory.entries if str(e.name) == group)
    g = blob(first_lang(grp))
    _, _, count = struct.unpack_from("<HHH", g, 0)
    icons = {e.id: blob(first_lang(e)) for e in res[3].directory.entries}
    head = struct.pack("<HHH", 0, 1, count)
    body, offset = b"", 6 + 16 * count
    for i in range(count):
        w, h, cc, r, planes, bits, size, nid = struct.unpack_from("<BBBBHHIH", g, 6 + 14 * i)
        img = icons[nid]
        head += struct.pack("<BBBBHHII", w, h, cc, r, planes, bits, len(img), offset)
        body += img
        offset += len(img)
    open(ico, "wb").write(head + body)
    print(f"icon: {count} image(s) -> {ico}")


def main():
    if len(sys.argv) > 1 and sys.argv[1] == "icon":
        extract_icon(sys.argv[2], sys.argv[3])
        return
    if len(sys.argv) > 1 and sys.argv[1] == "verify":
        ap = argparse.ArgumentParser(prog="pack.py verify")
        ap.add_argument("exe"); ap.add_argument("--app", required=True)
        a = ap.parse_args(sys.argv[2:])
        want, got = collect(a.app), read_payload(a.exe)
        bad = [k for k in want if got.get(k) != want[k]] + [k for k in got if k not in want]
        if bad:
            sys.exit("MISMATCH: " + ", ".join(bad))
        print(f"verify: {len(got)}/{len(want)} payload files byte-identical to {a.app} (+ manifest)")
        return
    ap = argparse.ArgumentParser()
    ap.add_argument("--app", required=True, help="the built app\\ tree")
    ap.add_argument("--stub", required=True, help="compiled launcher.c")
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    stub = open(a.stub, "rb").read()
    if stub[-24:-16] == MAGIC:
        sys.exit("the stub already carries a payload; pass the bare launcher")
    entries = collect(a.app)
    pl = payload(entries)
    with open(a.out, "wb") as fh:
        fh.write(stub + pl + MAGIC + struct.pack("<QQ", len(stub), len(pl)))
    print(f"packed {len(entries)} files ({len(pl):,} bytes) + stub ({len(stub):,} bytes) -> {a.out}")


if __name__ == "__main__":
    main()
