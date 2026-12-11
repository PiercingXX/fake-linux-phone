#!/usr/bin/env python3
# GitHub.com/PiercingXX
#
# Write a machine-readable manifest of the bundled Termux bootstrap:
# package names, versions, architectures, licenses, source URLs, the
# termux-packages revision that built them and SHA-256 hashes.
#
#   scripts/bootstrap-manifest.py                      # writes docs/bootstrap-manifest.json
#   scripts/bootstrap-manifest.py --recipes ../termux-packages --output -
#
# Recipes come from termux-packages at the bootstrap's release tag. Without
# --recipes the script makes a shallow, sparse clone of just the build.sh files.
# Recipes are parsed as text and never executed.

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
import zipfile

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FETCH_SCRIPT = os.path.join(HERE, "scripts", "fetch-bootstrap.sh")
DEFAULT_ZIP = os.path.join(HERE, "app", "assets", "bootstrap-aarch64.zip")
DEFAULT_OUT = os.path.join(HERE, "docs", "bootstrap-manifest.json")
TERMUX_PACKAGES = "https://github.com/termux/termux-packages"
TERMUX_USR = "/data/data/com.termux/files/usr/"


def pinned_release():
    """TAG and SHA256 from scripts/fetch-bootstrap.sh, so there is one source of truth."""
    text = open(FETCH_SCRIPT, encoding="utf-8").read()
    tag = re.search(r'^TAG="([^"]+)"', text, re.M).group(1)
    sha = re.search(r'^SHA256="([0-9a-f]{64})"', text, re.M).group(1)
    return tag, sha


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def parse_status(text):
    packages = []
    for block in text.strip().split("\n\n"):
        fields, key = {}, None
        for line in block.splitlines():
            if line[:1] in (" ", "\t") and key:
                fields[key] += "\n" + line.strip()
            elif ":" in line:
                key, value = line.split(":", 1)
                fields[key] = value.strip()
        if "Package" in fields:
            packages.append(fields)
    return packages


# ── recipe parsing (text only) ────────────────────────────────────────────────

ASSIGN = re.compile(r"^([A-Za-z_][A-Za-z0-9_]*)\+?=(.*)$")


def unquote(value):
    value = value.strip()
    if value.startswith("("):
        inner = value[1:value.rfind(")")] if ")" in value else value[1:]
        return [unquote(v) for v in re.findall(r'"[^"]*"|\'[^\']*\'|[^\s"\']+', inner)]
    if len(value) >= 2 and value[0] == value[-1] and value[0] in "\"'":
        return value[1:-1]
    return value.split(" #", 1)[0].strip()


def read_recipe(path):
    """Top-level assignments only (no indentation), so values set inside functions are skipped."""
    values = {}
    with open(path, encoding="utf-8", errors="replace") as f:
        lines = iter(f.read().splitlines())
    for line in lines:
        m = ASSIGN.match(line)
        if not m:
            continue
        name, value = m.group(1), m.group(2).strip()
        if value.startswith("(") and ")" not in value:  # array spread over several lines
            for more in lines:
                value += " " + more.strip()
                if ")" in more:
                    break
        if name not in values:  # first assignment wins; later ones are usually conditional
            values[name] = unquote(value)
    return values


def glob_to_regex(pattern, greedy):
    out = ""
    for ch in pattern:
        out += (".*" if greedy else ".*?") if ch == "*" else ("." if ch == "?" else re.escape(ch))
    return out


def expand(value, env):
    """Expand the parameter expansions recipes use in URLs; anything else stays as written."""

    def one(m):
        name, op = m.group(1) or m.group(3), m.group(2) or ""
        index = 0
        idx = re.match(r"\[(\d+)\]", op)
        if idx:
            index, op = int(idx.group(1)), op[idx.end():]
        base = env.get(name)
        if isinstance(base, list):
            base = base[index] if index < len(base) else None
        elif index:
            base = None
        if base is None:
            return m.group(0)
        if not op:
            return base
        for prefix, greedy, tail in (("%%", True, True), ("%", False, True), ("##", True, False), ("#", False, False)):
            if op.startswith(prefix):
                rx = glob_to_regex(op[len(prefix):], greedy)
                if tail:
                    # Shortest/longest suffix: try each start position.
                    starts = range(len(base) + 1) if greedy else range(len(base), -1, -1)
                    for i in starts:
                        if re.fullmatch(rx, base[i:]):
                            return base[:i]
                    return base
                ends = range(len(base), -1, -1) if greedy else range(len(base) + 1)
                for i in ends:
                    if re.fullmatch(rx, base[:i]):
                        return base[i:]
                return base
        if op.startswith("//") and "/" in op[2:]:
            a, b = op[2:].split("/", 1)
            return base.replace(a, b)
        if op.startswith("/") and "/" in op[1:]:
            a, b = op[1:].split("/", 1)
            return base.replace(a, b, 1)
        if op.startswith(":"):
            parts = op[1:].split(":")
            try:
                start = int(parts[0])
                return base[start:start + int(parts[1])] if len(parts) > 1 else base[start:]
            except ValueError:
                return m.group(0)
        return m.group(0)

    return re.sub(r"\$\{([A-Za-z_][A-Za-z0-9_]*)([^}]*)\}|\$([A-Za-z_][A-Za-z0-9_]*)", one, value)


def find_recipes(recipes_dir):
    """Map package name -> (recipe dir, subpackage file or None)."""
    found = {}
    for root in ("packages", "root-packages", "x11-packages"):
        base = os.path.join(recipes_dir, root)
        if not os.path.isdir(base):
            continue
        for name in sorted(os.listdir(base)):
            d = os.path.join(base, name)
            if os.path.isfile(os.path.join(d, "build.sh")):
                found.setdefault(name, (d, None))
                for f in os.listdir(d):
                    if f.endswith(".subpackage.sh"):
                        found.setdefault(f[: -len(".subpackage.sh")], (d, os.path.join(d, f)))
    return found


def clone_recipes(tag, dest):
    run = lambda *a: subprocess.run(a, cwd=dest, check=True, stdout=subprocess.DEVNULL)
    subprocess.run(["git", "clone", "--quiet", "--depth", "1", "--branch", tag, "--filter=blob:none",
                    "--no-checkout", TERMUX_PACKAGES + ".git", dest], check=True)
    run("git", "sparse-checkout", "set", "--no-cone", "/*/*/build.sh", "/*/*/*.subpackage.sh")
    run("git", "checkout", "--quiet")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--zip", default=DEFAULT_ZIP)
    ap.add_argument("--recipes", help="termux-packages checkout at the bootstrap tag")
    ap.add_argument("--output", default=DEFAULT_OUT, help="file to write, or - for stdout")
    args = ap.parse_args()

    tag, pinned_sha = pinned_release()
    zip_sha = sha256_file(args.zip)
    if zip_sha != pinned_sha:
        sys.exit(f"{args.zip} does not match the pinned bootstrap (run scripts/fetch-bootstrap.sh)")

    tmp = None
    recipes_dir = args.recipes
    if not recipes_dir:
        tmp = tempfile.TemporaryDirectory()
        recipes_dir = os.path.join(tmp.name, "termux-packages")
        clone_recipes(tag, recipes_dir)
    revision = subprocess.run(["git", "rev-parse", "HEAD"], cwd=recipes_dir, check=True,
                              capture_output=True, text=True).stdout.strip()
    recipes = find_recipes(recipes_dir)

    with zipfile.ZipFile(args.zip) as z:
        names = set(z.namelist())
        symlinks = {}
        for line in z.read("SYMLINKS.txt").decode().splitlines():
            if "←" in line:
                target, link = line.split("←", 1)
                symlinks[os.path.normpath(link)] = target
        status = parse_status(z.read("var/lib/dpkg/status").decode())

        packages = []
        for fields in sorted(status, key=lambda f: f["Package"]):
            name = fields["Package"]
            listing = f"var/lib/dpkg/info/{name}.list"
            files = []
            if listing in names:
                for path in z.read(listing).decode().splitlines():
                    if path.startswith(TERMUX_USR):
                        files.append(path[len(TERMUX_USR):])
            digest = hashlib.sha256()
            licenses = []
            for rel in sorted(files):
                norm = os.path.normpath(rel)
                if norm in symlinks:
                    digest.update(f"{norm}\0link:{symlinks[norm]}\n".encode())
                elif rel in names and not rel.endswith("/"):
                    digest.update(f"{norm}\0{sha256_bytes(z.read(rel))}\n".encode())
                    if rel.startswith(("share/doc/", "share/LICENSES/")):
                        licenses.append(rel)

            entry = {
                "package": name,
                "version": fields.get("Version"),
                "architecture": fields.get("Architecture"),
                "homepage": fields.get("Homepage"),
                "files": len(files),
                "files_sha256": digest.hexdigest(),
                "license_files": licenses,
            }
            recipe = recipes.get(name)
            if recipe:
                d, sub = recipe
                main_vals = read_recipe(os.path.join(d, "build.sh"))
                sub_vals = read_recipe(sub) if sub else {}
                env = {"TERMUX_PKG_NAME": os.path.basename(d)}
                for key, value in main_vals.items():  # helpers like _MAIN_VERSION come first
                    env[key] = [expand(v, env) for v in value] if isinstance(value, list) else expand(value, env)
                version = env.get("TERMUX_PKG_VERSION", "")
                version = version[0] if isinstance(version, list) else version
                srcurl = main_vals.get("TERMUX_PKG_SRCURL", [])
                srcurl = srcurl if isinstance(srcurl, list) else [srcurl]
                rev = main_vals.get("TERMUX_PKG_REVISION")
                recipe_version = version + (f"-{rev}" if rev and rev != "0" else "")
                urls = [expand(u, env) for u in srcurl if u]
                entry.update({
                    "license": sub_vals.get("TERMUX_SUBPKG_LICENSE") or main_vals.get("TERMUX_PKG_LICENSE"),
                    "source_urls": urls,
                    # A URL built with shell commands is left as written; check it by hand.
                    "source_urls_complete": not any("$" in u for u in urls),
                    "source_sha256": main_vals.get("TERMUX_PKG_SHA256"),
                    "recipe": f"{TERMUX_PACKAGES}/tree/{revision}/{os.path.relpath(d, recipes_dir)}",
                    "recipe_version_matches": fields.get("Version") == recipe_version,
                })
            else:
                entry.update({"license": None, "source_urls": [], "source_urls_complete": False, "recipe": None,
                              "recipe_version_matches": False})
            packages.append(entry)

    manifest = {
        "bootstrap": {
            "release": tag,
            "url": f"{TERMUX_PACKAGES}/releases/tag/{tag.replace('+', '%2B')}",
            "file": "bootstrap-aarch64.zip",
            "sha256": zip_sha,
        },
        "termux_packages_revision": revision,
        "packages": packages,
    }
    text = json.dumps(manifest, indent=2, ensure_ascii=False) + "\n"
    if args.output == "-":
        sys.stdout.write(text)
    else:
        with open(args.output, "w", encoding="utf-8") as f:
            f.write(text)
        missing = [p["package"] for p in packages if not p["recipe"]]
        mismatched = [p["package"] for p in packages if p["recipe"] and not p["recipe_version_matches"]]
        print(f"wrote {args.output}: {len(packages)} packages")
        if missing:
            print("no recipe found for: " + ", ".join(missing))
        if mismatched:
            print("recipe version differs from the installed version for: " + ", ".join(mismatched))
    if tmp:
        tmp.cleanup()


if __name__ == "__main__":
    main()
