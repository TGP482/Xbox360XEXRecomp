#!/usr/bin/env python3
"""Shows what a change to the xdk folder does to the names xex_symbols finds. Python 3.11+, stdlib only.

  xdk_check.py [--paths xdk_paths.toml] [--old <commit>] [--tool <xex_symbols>]

Scans every xex in the paths with the xdk folder of the last commit, or of --old, and with the one on disk. Prints the
names that moved, went missing or are new, and the ones that disagree with a game's own config. The games and their
configs are only read. Ends with an error when a name moved, went missing or disagrees.
"""
import argparse
import glob
import hashlib
import io
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import tomllib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
SDK = HERE.parents[1]
PACKAGES = (b"LIVE", b"PIRS", b"CON ")


def die(msg):
    print(msg, file=sys.stderr)
    sys.exit(2)


def load_toml(p):
    with open(p, "rb") as f:
        return tomllib.load(f)


def load_folders(path):
    if not path.exists():
        die(f"{path} not found; copy xdk_paths.example.toml to xdk_paths.toml and edit it, or pass --paths")
    folders = []
    for pattern in load_toml(path)["paths"]:
        found = [Path(p).resolve() for p in glob.glob(str(path.parent / pattern)) if os.path.isdir(p)]
        if not found:
            print(f"no such folder: {pattern}")
        folders += found
    return folders


def find_tool(folders):
    """the xex_symbols built last in the game repos the folders are in"""
    built = [p for f in folders for p in f.parent.glob("out/build/*/xex_symbols.exe")]
    if not built:
        die("no xex_symbols.exe in the game repos, build a game first or pass --tool")
    tool = max(built, key=lambda p: p.stat().st_mtime)
    if tool.stat().st_mtime < (SDK / "tools/symbols/main.cpp").stat().st_mtime:
        print(f"{tool} is older than its source, build a game to update it")
    return tool


def is_package(path):
    with open(path, "rb") as f:
        return f.read(4) in PACKAGES


def find_images(folders):
    """what to give xex_symbols for each image: its path, or the default.xex an arcade package holds"""
    images = {}
    for folder in folders:
        for root, _, names in os.walk(folder):
            for path in (Path(root, name) for name in names):
                label = path.relative_to(folder.parent.parent).as_posix()
                if path.suffix.lower() in (".xex", ".dll"):
                    images[path] = label
                elif path.parent.name.upper() == "000D0000" and is_package(path):
                    images[path.with_name("default.xex")] = label
    return images


def without_copies(images):
    """images grouped by what they hold"""
    groups = {}
    for image in sorted(images):
        key = hashlib.sha1(image.read_bytes()).hexdigest() if image.exists() else image
        groups.setdefault(key, []).append(image)
    return list(groups.values())


def config_names(path):
    """[symbols] and [data] of a config and the ones it includes"""
    config = load_toml(path)
    names = {}
    for include in config.get("includes", []):
        names |= config_names(path.parent / include)
    return names | config.get("symbols", {}) | config.get("data", {})


def find_configs(folders, images):
    """the configs beside the folders, by the image each is for"""
    configs = {}
    for repo in sorted({f.parent for f in folders}):
        for path in sorted(repo.glob("config/*.toml")):
            try:
                xex = load_toml(path).get("xex", {})
                names = config_names(path)
            except (tomllib.TOMLDecodeError, OSError) as e:
                print(f"{path}: {e}")
                continue
            if "path" not in xex:
                continue
            image = (repo / xex["path"]).resolve()
            if not image.exists():  # an arcade game's, in its package
                image = next((i for i in images if i.name == "default.xex" and image.parent in i.parents), image)
            configs.setdefault(image, []).append((path, xex.get("entry"), names))
    return configs


def old_xdk(commit, out):
    """the xdk folder of a commit, None when the one on disk is the same"""
    git = ["git", "--no-optional-locks", "-C", str(SDK)]
    changed = subprocess.run([*git, "status", "--porcelain", "--", "xdk"], capture_output=True, text=True).stdout
    if commit == "HEAD" and not changed:
        return None
    archive = subprocess.run([*git, "archive", commit, "xdk"], capture_output=True)
    if archive.returncode:
        die(archive.stderr.decode(errors="replace").strip())
    with tarfile.open(fileobj=io.BytesIO(archive.stdout)) as tar:
        tar.extractall(out, filter="data")
    return out / "xdk"


def scan(tool, image, xdk):
    """entry point and names to addresses, or the error as text"""
    done = subprocess.run([tool, image, xdk], capture_output=True, text=True, encoding="utf-8", errors="replace")
    if done.returncode == 1:  # its own errors, the file's name first
        return done.stderr.strip().splitlines()[-1].split(image.name + ": ")[-1]
    if done.returncode:
        return f"xex_symbols crashed, {done.returncode}"
    config = tomllib.loads(done.stdout)
    names = config["symbols"] | config["data"]
    return config["xex"]["entry"], {name: address for name, address in names.items() if address}


def scan_both(tool, image, xdks):
    # alone in a folder, or xex_symbols would search the whole game for shaders
    with tempfile.TemporaryDirectory() as folder:
        if image.exists():
            image = Path(shutil.copyfile(image, Path(folder, image.name)))
        return [scan(tool, image, xdk) for xdk in xdks]


def compare(old, new):
    """a line for each name that differs, and whether any of them is an error"""
    lines = []
    for name in sorted(old.keys() | new.keys()):
        if name not in old:
            lines.append(f"  new        {name} 0x{new[name]:X}")
        elif name not in new:
            lines.append(f"  missing    {name}, was 0x{old[name]:X}")
        elif old[name] != new[name]:
            lines.append(f"  moved      {name} 0x{old[name]:X} to 0x{new[name]:X}")
    return lines, bool(old.items() - new.items())


def compare_config(names, found):
    """a config's own 0 is a name it leaves out on purpose"""
    return [f"  disagrees  {name} 0x{found[name]:X}, the config has 0x{address:X}"
            for name, address in sorted(names.items()) if address and found.get(name, address) != address]


def self_check():
    assert compare({"A": 1, "B": 2}, {"A": 1, "B": 2}) == ([], False)
    assert compare({"A": 1}, {"A": 1, "B": 2}) == (["  new        B 0x2"], False)
    assert compare({"A": 1, "B": 2}, {"A": 3})[1]
    assert not compare_config({"A": 0, "B": 2}, {"A": 1, "B": 2})
    assert compare_config({"A": 1}, {"A": 2})


def main():
    self_check()
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--paths", default=str(HERE / "xdk_paths.toml"), help="the folders to scan")
    ap.add_argument("--old", default="HEAD", help="commit whose xdk folder to compare with, default the last one")
    ap.add_argument("--tool", help="xex_symbols, default the one built last in the game repos")
    args = ap.parse_args()
    folders = load_folders(Path(args.paths).resolve())
    tool = Path(args.tool).resolve() if args.tool else find_tool(folders)
    images = find_images(folders)
    groups = without_copies(images)
    configs = find_configs(folders, images)
    failed = compared = 0
    unread = {}
    with tempfile.TemporaryDirectory() as temp, ThreadPoolExecutor(os.cpu_count()) as pool:
        before = old_xdk(args.old, Path(temp))
        if not before:
            print("xdk is as committed, only the configs are compared; --old <commit> compares it with an older one")
        xdks = [before, SDK / "xdk"] if before else [SDK / "xdk"]
        print(f"scanning {len(groups)} images, {len(images) - len(groups)} more are copies", flush=True)
        for group, results in zip(groups, pool.map(lambda g: scan_both(tool, g[0], xdks), groups)):
            label = images[group[0]]
            old, new = results[0], results[-1]
            if isinstance(new, str):
                if isinstance(old, str):
                    unread.setdefault((Path(label).name, new), []).append(label)
                else:
                    print(f"{label}\n  no longer scanned: {new}")
                    failed += 1
                continue
            lines, bad = compare({} if isinstance(old, str) else old[1], new[1])
            if lines:
                print("\n".join([label, *lines]))
            failed += bad
            for path, entry, names in (c for image in group for c in configs.get(image, [])):
                if entry not in (None, new[0]):
                    print(f"not compared: {path}, it is for another xex than {label}")
                    continue
                compared += 1
                if wrong := compare_config(names, new[1]):
                    print("\n".join([str(path), *wrong]))
                    failed += 1
    for (_, reason), labels in unread.items():
        more = f" and {len(labels) - 1} more" if len(labels) > 1 else ""
        print(f"not scanned: {labels[0]}{more}, {reason}")
    print(f"{compared} configs compared, " + (f"{failed} with errors" if failed else "nothing wrong"))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
