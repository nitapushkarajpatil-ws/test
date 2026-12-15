#!/usr/bin/env python3
"""make_manifest.py: build the next release manifest from the previous one (D28).

Only these change: release.sequence, release.releaseId, release.releaseDate,
release.notes and the components named with --set. sizeBytes and sha256 are
always computed from the files, never typed by hand.

  make_manifest.py PREV.json OUT.json --release-id ID --sequence N --notes TEXT
        [--date YYYY-MM-DD] [--repo DIR] [--key release.key]
        [--set COMPONENT KEY=VALUE [KEY=VALUE ...]] ...

--set keys (per component; the component must exist in PREV.json):
  version=X              new version (needs file=)
  file=PATH              firmware file; with --repo it is copied to
                         fota/current/firmware/<component>/<X>/<name>
  compat=a,b,c           compatibility list, one {"hw_model": ...} per value
  enabled=true|false     the D20 "enabled" field
  reboot=true|false      rebootRequired
  handler=PATH           new step handler script (needs handler_version=)
  handler_version=X      copied to fota/current/step_handlers/<name>/<X>/<file>

--repo DIR   root of the fota git repo (the clone that holds fota/current/).
             New files are copied in, and every firmware / handler the
             manifest pins that exists in the repo is checked against its
             sha256 and size (a mismatch is an error).
--key FILE   sign OUT.json into OUT.json.sig (Ed25519, OpenSSL 3; set
             OPENSSL= if the default openssl is LibreSSL). The key stays on
             this machine.

The URL of a new file is built from the URL the component already has: the
part up to and including "fota/current/" is kept.

Exit status: 0 ok, 1 error, 2 usage.
"""

import argparse
import copy
import datetime
import hashlib
import json
import os
import shutil
import subprocess
import sys

MARK = "fota/current/"


def die(msg):
    print("make_manifest: error: " + msg, file=sys.stderr)
    sys.exit(1)


def sha256_size(path):
    h = hashlib.sha256()
    n = 0
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
            n += len(chunk)
    return h.hexdigest(), n


def parse_bool(key, v):
    if v in ("true", "false"):
        return v == "true"
    die("%s= must be true or false, not %r" % (key, v))


def split_url(url):
    """'https://.../main/fota/current/firmware/x/1/a.bin' -> ('https://.../main/', 'fota/current/firmware/x/1/a.bin')"""
    i = url.find(MARK)
    if i < 0:
        die("URL has no %r in it, can't place a new file next to it: %s" % (MARK, url))
    return url[:i], url[i:]


def place_file(repo, src, rel, what):
    """Copy src to repo/rel (unless it is already there, byte for byte)."""
    sha, size = sha256_size(src)
    if repo is None:
        return sha, size
    dst = os.path.join(repo, rel)
    if os.path.exists(dst):
        dsha, _ = sha256_size(dst)
        if dsha != sha:
            die("%s: %s already exists in the repo with different content; "
                "a published file is never replaced, use a new version" % (what, rel))
        print("  %-28s already in repo: %s" % (what, rel))
    else:
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copyfile(src, dst)
        print("  %-28s copied to repo:  %s" % (what, rel))
    return sha, size


def version_dir(v):
    return v[1:] if v.startswith("v") else v


def check_pinned(repo, comp, block, what, problems):
    """Repo copy of a pinned file must match the manifest's sha256/size."""
    url = block.get("url", "")
    if repo is None or MARK not in url:
        return
    rel = split_url(url)[1]
    path = os.path.join(repo, rel)
    if not os.path.exists(path):
        problems.append("%s %s: not in the repo: %s" % (comp, what, rel))
        return
    if os.path.getsize(path) < 1024 and open(path, "rb").read(40).startswith(b"version https://git-lfs"):
        return  # LFS pointer in a clone without the object: can't check here
    sha, size = sha256_size(path)
    if sha != block.get("sha256") or size != block.get("sizeBytes"):
        problems.append("%s %s: repo file %s has sha256 %s / %d bytes, manifest says %s / %s"
                        % (comp, what, rel, sha, size, block.get("sha256"), block.get("sizeBytes")))


def apply_set(comp, kv, repo, changes):
    name = comp["component"]
    keys = {}
    for item in kv:
        if "=" not in item:
            die("--set %s: %r is not KEY=VALUE" % (name, item))
        k, v = item.split("=", 1)
        if k not in ("version", "file", "compat", "enabled", "reboot", "handler", "handler_version"):
            die("--set %s: unknown key %r" % (name, k))
        keys[k] = v

    if ("version" in keys) != ("file" in keys):
        die("--set %s: version= and file= go together (the reported version must come from a new file)" % name)
    if ("handler" in keys) != ("handler_version" in keys):
        die("--set %s: handler= and handler_version= go together" % name)

    if "version" in keys:
        if keys["version"] == comp.get("version"):
            die("--set %s: already at version %s in the previous manifest" % (name, keys["version"]))
        src = os.path.expanduser(keys["file"])
        if not os.path.isfile(src):
            die("--set %s: file not found: %s" % (name, src))
        base, _ = split_url(comp["firmware"]["url"])
        rel = "%sfirmware/%s/%s/%s" % (MARK, name, version_dir(keys["version"]), os.path.basename(src))
        sha, size = place_file(repo, src, rel, "%s firmware" % name)
        changes.append("%s: version %s → %s" % (name, comp.get("version"), keys["version"]))
        comp["version"] = keys["version"]
        comp["firmware"]["url"] = base + rel
        comp["firmware"]["sha256"] = sha
        comp["firmware"]["sizeBytes"] = size

    if "handler" in keys:
        src = os.path.expanduser(keys["handler"])
        if not os.path.isfile(src):
            die("--set %s: handler not found: %s" % (name, src))
        sh = comp["stepHandler"]
        base, _ = split_url(sh["url"])
        rel = "%sstep_handlers/%s/%s/%s" % (MARK, sh["name"], keys["handler_version"], os.path.basename(src))
        sha, size = place_file(repo, src, rel, "%s handler" % name)
        changes.append("%s: step handler %s → %s" % (name, sh["name"], keys["handler_version"]))
        sh["url"] = base + rel
        sh["sha256"] = sha
        sh["sizeBytes"] = size

    if "compat" in keys:
        models = [m.strip() for m in keys["compat"].split(",") if m.strip()]
        if not models:
            die("--set %s: compat= needs at least one hw_model" % name)
        comp["compatibility"] = [{"hw_model": m} for m in models]
        changes.append("%s: compatibility = %s" % (name, ", ".join(models)))

    if "enabled" in keys:
        en = parse_bool("enabled", keys["enabled"])
        if en:
            comp.pop("enabled", None)  # default true: keep the block minimal
        else:
            comp["enabled"] = False
        changes.append("%s: enabled = %s" % (name, "true" if en else "false"))

    if "reboot" in keys:
        comp["rebootRequired"] = parse_bool("reboot", keys["reboot"])
        changes.append("%s: rebootRequired = %s" % (name, keys["reboot"]))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("prev")
    ap.add_argument("out")
    ap.add_argument("--release-id", required=True)
    ap.add_argument("--sequence", required=True, type=int)
    ap.add_argument("--notes", required=True)
    ap.add_argument("--date", default=datetime.date.today().isoformat())
    ap.add_argument("--repo")
    ap.add_argument("--key")
    ap.add_argument("--set", nargs="+", action="append", default=[], metavar="COMPONENT KEY=VALUE")
    a = ap.parse_args()

    repo = os.path.abspath(os.path.expanduser(a.repo)) if a.repo else None
    if repo and not os.path.isdir(os.path.join(repo, MARK)):
        die("--repo %s has no %s" % (repo, MARK))

    with open(a.prev, encoding="utf-8") as f:
        prev = json.load(f)
    rel = prev.get("release")
    if not isinstance(rel, dict) or not isinstance(rel.get("components"), list):
        die("%s: no release.components" % a.prev)
    if a.sequence <= rel.get("sequence", -1):
        die("sequence %d is not above the previous one (%s): sequences only go up" % (a.sequence, rel.get("sequence")))
    if a.release_id == rel.get("releaseId"):
        die("releaseId %s is the previous release's" % a.release_id)

    out = copy.deepcopy(prev)
    r = out["release"]
    print("%s (seq %s) → %s (seq %d)" % (rel.get("releaseId"), rel.get("sequence"), a.release_id, a.sequence))
    r["releaseId"] = a.release_id
    r["sequence"] = a.sequence
    r["releaseDate"] = a.date
    r["notes"] = a.notes

    by_name = {c.get("component"): c for c in r["components"]}
    changes = []
    seen = set()
    for s in a.set:
        name, kv = s[0], s[1:]
        if name not in by_name:
            die("--set %s: no such component in %s (have: %s)" % (name, a.prev, ", ".join(by_name)))
        if name in seen:
            die("--set %s given twice" % name)
        seen.add(name)
        if not kv:
            die("--set %s: nothing to change" % name)
        apply_set(by_name[name], kv, repo, changes)

    problems = []
    for c in r["components"]:
        check_pinned(repo, c["component"], c.get("firmware", {}), "firmware", problems)
        check_pinned(repo, c["component"], c.get("stepHandler", {}), "step handler", problems)
    if problems:
        for p in problems:
            print("make_manifest: error: " + p, file=sys.stderr)
        sys.exit(1)

    text = json.dumps(out, indent=2, ensure_ascii=False) + "\n"
    tmp = a.out + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        f.write(text)
    os.replace(tmp, a.out)
    print("  changes:")
    for c in changes or ["(release header only)"]:
        print("    " + c)
    print("  wrote %s" % a.out)

    if a.key:
        openssl = os.environ.get("OPENSSL", "openssl")
        subprocess.run([openssl, "pkeyutl", "-sign", "-inkey", os.path.expanduser(a.key),
                        "-rawin", "-in", a.out, "-out", a.out + ".sig"], check=True)
        print("  signed %s.sig" % a.out)
    elif os.path.exists(a.out + ".sig"):
        os.remove(a.out + ".sig")
        print("  removed stale %s.sig (not signed: no --key)" % a.out)


if __name__ == "__main__":
    main()
