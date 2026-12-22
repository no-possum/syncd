#!/usr/bin/env python3
"""rename-to-syncd.py -- the mechanical rename "synce-revisited" -> "syncd" (handoff section 8a).

    python3 rename-to-syncd.py [--dry-run] [TREE]        (TREE defaults to the current directory)

What changes (everything a user or an installed file can see):
  /run/synce-revisited/ -> /run/syncd/            pppd peers file and link name -> syncd
  85-synce-revisited.rules -> 85-syncd.rules      SYNCE_REVISITED_PASSWORD -> SYNCD_PASSWORD
  synce-serial-connect, synce-udev-notify -> syncd-serial-connect, syncd-udev-notify
  FUSE mount point  /run/media/<user>/synce-<guid> -> .../syncd-<guid>
  CMake project, ~60 header guards SYNCE_REVISITED_*_H -> SYNCD_*_H, SYNCE_* macros -> SYNCD_*
  our own types/functions synce_connection_t, synce_transport_*, synce_control_socket -> syncd_*
  udev property ID_SYNCE_DEVICE -> ID_SYNCD_DEVICE, "SynCE Revisited" (the title) -> "Syncd"

What deliberately stays (credits to the original SynCE source, and plain words):
  synce_guid_to_string, SynceSocket, synce-device-manager.c, synceconnector.py.in, ... (comments
  that cite the original), "SynCE" as a word, synced / unsynced / vdirsyncer, the names of the
  archives the docs cite (synce-revisited.zip, ...), rra/tests/golden/ (recorded evidence), *.orig.
  Also kept for the NEXT commit (the profile-directory change): the two legacy profile paths
  "$HOME/.synce-revisited/devices" and "/var/lib/synce-revisited/devices", so this commit changes
  no behaviour except the names.

Safe to run twice. It refuses to rename a name when the new name already exists in the tree.
Run `ctest` before and after; the result must be identical.
"""
import os
import re
import sys

DRY = "--dry-run" in sys.argv
args = [a for a in sys.argv[1:] if not a.startswith("--")]
ROOT = os.path.abspath(args[0] if args else ".")

SKIP_DIRS = {".git", "build", "golden", "__pycache__"}
SKIP_SUFFIX = (".orig", ".rej", ".zip", ".bmp", ".jpeg", ".jpg", ".png", ".a", ".o", ".db", ".pyc")

# text that must survive the rewrite untouched (the order matters: longest first)
PROTECT = [
    "synce-revisited-2026-12-18.zip",
    "synce-revisited-re-findings.md",
    "synce-revisited.zip",
    "/var/lib/synce-revisited",
    ".synce-revisited",
]

# (pattern, replacement), applied in this order
RULES = [
    (r"SYNCE_REVISITED_", "SYNCD_"),
    (r"synce-revisited", "syncd"),
    (r"synce_revisited", "syncd"),
    (r"SynCE[ -]Revisited", "Syncd"),
    (r"ID_SYNCE_DEVICE", "ID_SYNCD_DEVICE"),
    (r"\bSYNCE_(?=[A-Z0-9_]+\b)", "SYNCD_"),
    (r"\bsynce_(connection_t|connection_describe|transport_type_t|transport_name|control_socket)\b", r"syncd_\1"),
    (r"\bsynce_connection\b", "syncd_connection"),
    (r"\bsynce_test_", "syncd_test_"),
    (r"\bsynce_netns_test", "syncd_netns_test"),
    (r"\bsynce_serial_connect-equivalent", "syncd-serial-connect-equivalent"),
    (r"\bsynce-serial-connect\b", "syncd-serial-connect"),
    (r"\bsynce-udev-notify", "syncd-udev-notify"),
    (r"\bsynce-test", "syncd-test"),
    (r"(/run/media/[^\s\"'`]*?/)synce-", r"\1syncd-"),
]
COMPILED = [(re.compile(p), r) for p, r in RULES]

# files whose NAME changes
FILE_RENAMES = {
    "udev/synce_control_socket.h": "udev/syncd_control_socket.h",
    "udev/synce-udev-notify.c": "udev/syncd-udev-notify.c",
    "udev/85-synce-revisited.rules.in": "udev/85-syncd.rules.in",
    "transport/ppp/synce-revisited.peers.in": "transport/ppp/syncd.peers.in",
}

# what may legitimately still contain "synce" afterwards
RESIDUAL_OK = re.compile(
    r"synced|vdirsyncer|syncer|"
    r"SynCE|SynceSocket|synce_(guid_to_string|device_manager_check_interface_cb|trigger_connection|strerror|"
    r"rapi_unicode_string_to_string_at_offset|password_send|password_recv_reply|log|trace|socket\w*|"
    r"get_connection_filename|device_legacy_info_received|create_socket|rules)|"
    r"synce-(device-manager|device-legacy|device-internal|serial-chat|serial|udev-serial|list-programs|database|"
    r"sync-engine)|udev-synce-serial|synceconnector|\.synce-revisited|/var/lib/synce-revisited|"
    r"synce-revisited(-2026|-re-findings|\.zip)")


def text_files():
    for dirpath, dirs, files in os.walk(ROOT):
        dirs[:] = sorted(d for d in dirs if d not in SKIP_DIRS)
        for name in sorted(files):
            if name.endswith(SKIP_SUFFIX):
                continue
            path = os.path.join(dirpath, name)
            if os.path.islink(path):
                continue
            try:
                with open(path, "rb") as f:
                    raw = f.read()
                yield path, raw.decode("utf-8")
            except (UnicodeDecodeError, OSError):
                continue


def rewrite(text):
    marks = {}
    for i, p in enumerate(PROTECT):
        key = "\x01P%d\x01" % i
        marks[key] = p
        text = text.replace(p, key)
    for rx, repl in COMPILED:
        text = rx.sub(repl, text)
    for key, p in marks.items():
        text = text.replace(key, p)
    return text


def main():
    if not os.path.isfile(os.path.join(ROOT, "CMakeLists.txt")):
        sys.exit("%s does not look like the source tree (no CMakeLists.txt)" % ROOT)

    originals = {}
    changed = {}
    for path, text in text_files():
        originals[path] = text
        new = rewrite(text)
        if new != text:
            changed[path] = new

    # collision check: a new name must not already exist in the tree
    targets = set()
    for rx, repl in COMPILED:
        for text in (originals[p] for p in changed):
            for m in rx.finditer(text):
                targets.add(m.expand(repl))
    clashes = []
    for tgt in sorted(t for t in targets if re.fullmatch(r"[A-Za-z0-9_]{6,}", t)):
        users = [p for p, t in originals.items() if re.search(r"\b%s\b" % re.escape(tgt), t)]
        if users:
            clashes.append((tgt, users[0]))
    for src, dst in FILE_RENAMES.items():
        if os.path.exists(os.path.join(ROOT, dst)) and os.path.exists(os.path.join(ROOT, src)):
            clashes.append((dst, "file already exists"))
    if clashes:
        print("REFUSING: these new names already exist in the tree:")
        for tgt, where in clashes:
            print("   %-40s (%s)" % (tgt, os.path.relpath(where, ROOT) if os.path.isabs(where) else where))
        sys.exit(1)

    # write
    for path, new in changed.items():
        if not DRY:
            mode = os.stat(path).st_mode
            with open(path, "w", encoding="utf-8", newline="") as f:
                f.write(new)
            os.chmod(path, mode)
    renamed = []
    for src, dst in FILE_RENAMES.items():
        s, d = os.path.join(ROOT, src), os.path.join(ROOT, dst)
        if os.path.exists(s):
            renamed.append((src, dst))
            if not DRY:
                os.rename(s, d)
    print("%s%d file(s) rewritten, %d file(s) renamed" % ("DRY RUN: would have " if DRY else "", len(changed), len(renamed)))
    for src, dst in renamed:
        print("   %s -> %s" % (src, dst))

    # what is left?
    left = {}
    for path, text in text_files():
        t = rewrite(text) if DRY else text
        for m in re.finditer(r"[A-Za-z0-9_./-]*[Ss][Yy][Nn][Cc][Ee][A-Za-z0-9_./-]*", t):
            tok = m.group(0)
            if not RESIDUAL_OK.search(tok):
                left.setdefault(tok, []).append(os.path.relpath(path, ROOT))
    # file names too
    for dirpath, dirs, files in os.walk(ROOT):
        dirs[:] = [d for d in dirs if d not in SKIP_DIRS]
        for n in files + dirs:
            if re.search("synce", n, re.I) and not RESIDUAL_OK.search(n) and not n.endswith(SKIP_SUFFIX):
                rel = os.path.relpath(os.path.join(dirpath, n), ROOT)
                if not (DRY and rel in FILE_RENAMES):
                    left.setdefault("FILE " + rel, []).append(rel)
    if left:
        print("\nUNEXPECTED leftovers (look at each: rename it, or add it to RESIDUAL_OK if it is a credit):")
        for tok, where in sorted(left.items()):
            print("   %-45s %s" % (tok, ", ".join(sorted(set(where))[:3])))
        sys.exit(1)
    print("\nNo unexpected leftovers. Remaining mentions are credits to the original SynCE, plain words")
    print("(synced, vdirsyncer) and the two legacy profile paths kept for the next commit.")


main()
