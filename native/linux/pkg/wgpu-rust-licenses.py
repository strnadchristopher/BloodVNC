#!/usr/bin/env python3
"""Writes wgpu-rust-licenses.txt: every Rust package linked into wgpu-native for Linux, with its licence texts.
Usage: wgpu-rust-licenses.py WGPU_NATIVE_SOURCE > wgpu-rust-licenses.txt   (run `cargo fetch --locked` there first)
Use the source of the release named in the Dockerfile."""
import collections, json, pathlib, re, subprocess, sys
def cargo(*a): return subprocess.run(["cargo", *a, "--locked", "--offline"], cwd=sys.argv[1], check=True, stdout=subprocess.PIPE, text=True).stdout
target = "x86_64-unknown-linux-gnu"
used = {tuple(l.split()[:2]) for l in cargo("tree", "--target", target, "-e", "normal", "--prefix", "none").splitlines() if l.strip()}
packages = [p for p in json.loads(cargo("metadata", "--format-version", "1", "--filter-platform", target))["packages"] if (p["name"], "v" + p["version"]) in used]
assert len(packages) == len(used), (len(packages), len(used))
texts, bare = collections.OrderedDict(), []
print(f"{len(packages)} packages. Each licence text follows the list once, with the packages it came from.\n")
for p in sorted(packages, key=lambda p: p["name"]):
    name = f'{p["name"]} {p["version"]}'
    files = sorted(f for f in pathlib.Path(p["manifest_path"]).parent.iterdir() if f.is_file() and re.search(r"licen[cs]e|copying|notice|copyright", f.name, re.I))
    print(f'  {name}: {p["license"]}' + (f', {p["repository"]}' if p["repository"] else ""))
    if not files: bare.append(f'{name} ({p["license"]}; {", ".join(p["authors"]) or "authors not named"})')
    for f in files:
        t = f.read_text(errors="replace").strip()
        texts.setdefault(" ".join(t.split()), (t, []))[1].append(name)
print("\nThese ship no licence file of their own. Where they offer Apache-2.0 they are used under it; its text is below:")
for b in bare: print("  " + b)
print("  The Rust standard library (MIT OR Apache-2.0; The Rust Project Developers)")
for t, names in texts.values(): print(f'\n-------- {", ".join(dict.fromkeys(names))}\n\n{t}')
