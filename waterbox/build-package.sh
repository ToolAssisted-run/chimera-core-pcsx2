#!/bin/sh
# Builds the PCSX2 waterbox core package and installs it into a chimera
# checkout as build/Cores/pcsx2.chimeraCore.
#
# A package is core.wbx (fixed name) + waterbox.config + default_keybinds.json,
# loaded through chimera's one built-in generic adapter.
#
# Usage: ./build-package.sh [-m <miniBox dir>] [-r <chimera root>]
set -eu
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/.." && pwd)"
mb="${MINIBOX_DIR:-}"
chimera_root=""
while getopts "m:r:" opt; do
	case "$opt" in
		m) mb="$OPTARG" ;;
		r) chimera_root="$OPTARG" ;;
		*) exit 2 ;;
	esac
done

if [ -z "$chimera_root" ]; then
	for candidate in "$root/../chimera" "$HOME/chimera"; do
		[ -d "$candidate" ] && { chimera_root="$candidate"; break; }
	done
fi
[ -n "$chimera_root" ] && [ -d "$chimera_root" ] || {
	echo "chimera checkout not found; pass -r <path>" >&2; exit 1; }
chimera_root="$(cd "$chimera_root" && pwd)"
[ -n "$mb" ] || mb="$chimera_root/extern/chimera-common-minibox"

# The hardware OpenGL renderer is the DEFAULT: the core links a guest Mesa
# (softpipe + OSMesa, built by waterbox/setup-mesa.sh) and runs
# PCSX2's own GL renderer against it inside the sandbox. That guest Mesa is a
# chimera submodule sitting beside this core, at extern/mesa-guest, so it
# resolves both when this core is a submodule of chimera and when a standalone
# CI clones chimera next to it (chimera_root points at either).
#   MESA_GUEST_DIR=<path>  build against a guest Mesa elsewhere
#   MESA_GUEST_DIR=        (empty) build the software-only core instead
if [ "${MESA_GUEST_DIR+set}" = set ]; then
	mesa_guest_dir="$MESA_GUEST_DIR"
else
	mesa_guest_dir="$root/build/mesa"
	[ -d "$mesa_guest_dir/build-guest2" ] || {
		echo "guest Mesa not built at $mesa_guest_dir/build-guest2." >&2
		echo "Run ./waterbox/setup-mesa.sh first, or pass MESA_GUEST_DIR= (empty) for a software-only core." >&2
		exit 1
	}
fi

# the guest, via the meson cross build (GL renderer unless mesa_guest_dir empty)
if [ ! -f "$root/build/meson-guest/build.ninja" ]; then
	if [ -n "$mesa_guest_dir" ]; then
		MINIBOX_DIR="$mb" sh "$here/setup-guest.sh" -- -Dmesa_guest_dir="$mesa_guest_dir"
	else
		MINIBOX_DIR="$mb" sh "$here/setup-guest.sh"
	fi
fi
ninja -C "$root/build/meson-guest" core.wbx
# where the code reads its thread pointer, listed in the image: an Intel Mac
# rewrites those reads as the core loads (miniBox's wbx-tp-rewrite.py). An
# aarch64 core.wbx is already rewritten (meson.build), and the script leaves
# a rewritten image alone
python3 "$mb/source/guest/wbx-tp-rewrite.py" "$root/build/meson-guest/core.wbx"
sh "$mb/source/guest/check-wbx.sh" "$root/build/meson-guest/core.wbx"

staging="$root/build/package-staging"
rm -rf "$staging"
mkdir -p "$staging"
cp "$root/build/meson-guest/core.wbx" "$staging/core.wbx"
cp "$here/waterbox.config" "$staging/waterbox.config"
# The CPU the core is built for, which is the CPU this builds on. A package is
# machine code for one CPU: the x86-64 core has PCSX2's recompilers and the
# interpreters; the aarch64 one has the interpreters alone (upstream has no
# arm64 recompilers, and that build generates no code - meson.build), so its
# declaration offers what it has and nothing it would refuse (cinterface.cpp).
case "$(uname -m)" in
x86_64) target_cpu=x86_64 ;;
aarch64)
	target_cpu=aarch64
	python3 - "$staging/waterbox.config" <<'PYCPU'
import json, sys
path = sys.argv[1]
with open(path) as f:
    cfg = json.load(f)
cores = [s for s in cfg["settings"] if s.get("name") == "cpu_core"]
if len(cores) != 1 or "interpreter" not in cores[0]["options"]:
    sys.exit("build-package.sh: waterbox.config has no cpu_core setting with the interpreters")
cores[0]["options"] = ["interpreter"]
cores[0]["default"] = "interpreter"
cores[0]["description"] = (
    "Which CPU implementations run the machine. This package is for aarch64, "
    "where PCSX2 has no recompilers: its interpreters run the EE, the IOP and both "
    "VUs (the slowest, most literal reading of every instruction). The x86-64 "
    "package also offers the recompilers, and a movie made under one does not "
    "replay under the other.")
with open(path, "w") as f:
    json.dump(cfg, f, indent=2, ensure_ascii=False)
    f.write("\n")
PYCPU
	;;
*) echo "build-package.sh: miniBox runs on x86-64 and aarch64 only, not $(uname -m)" >&2; exit 1 ;;
esac
cp "$here/default_keybinds.json" "$staging/default_keybinds.json"
# The core-declared file form for the project wizard (slots, cardinality,
# formats, tooltips) - the frontend renders it, this file decides it.
cp "$here/file_slots.json" "$staging/file_slots.json"
# the texts a person reads, a table per language (chimera docs/translations.md)
cp -r "$here/languages" "$staging/languages"
# the terms travel with the binary: this package may be downloaded on its
# own, and the emulator inside it is somebody else's work under somebody
# else's licence (see waterbox/package-licenses.json)
python3 "$mb/source/guest/package-licenses.py" "$root" "$staging"
# this core's windows in Chimera's Emulator menu: miniBox's ready-made ones
# for what core.wbx exports, their design and texts (Chimera issue 610)
python3 "$mb/source/guest/windows/add-windows.py" "$staging"

# ---- version (see chimera docs: commit-as-version, stamped by CD) ----
core_version="${CORE_VERSION:-}"
if [ -z "$core_version" ]; then
	if commit="$(git -C "$root" rev-parse --short=12 HEAD 2>/dev/null)"; then
		git -C "$root" diff --quiet HEAD 2>/dev/null || commit="$commit-dirty"
		core_version="$commit+local"
	else
		core_version="unversioned+local"
	fi
fi
# When that commit was made, beside it (chimera issue #67): a commit says which
# version this is and nothing about which of two is newer. The COMMIT's date, in
# UTC, and never the build's: the same commit must still make the same package.
core_version_date="$(TZ=UTC git -C "$root" log -1 --date=format-local:%Y-%m-%dT%H:%M:%SZ --format=%cd HEAD 2>/dev/null || true)"
python3 - "$staging/waterbox.config" "$core_version" "$core_version_date" <<'PYVER'
import json, sys
path, version, date = sys.argv[1], sys.argv[2], sys.argv[3]
with open(path) as f:
    cfg = json.load(f)
cfg["version"] = version
if date:
    cfg["versionDate"] = date
with open(path, "w") as f:
    json.dump(cfg, f, indent=2, ensure_ascii=False)
    f.write("\n")
PYVER

# ---- provenance: what built this exact package (inputs only) ----
gccver="$(gcc -dumpfullversion)"
musl_version="$(cat "$mb/extern/musl/VERSION" 2>/dev/null || echo unknown)"
binutils_version="$(ld --version | head -1 | grep -o '[0-9][0-9.]*$' || echo unknown)"
os_id="$(. /etc/os-release 2>/dev/null && printf '%s %s' "${ID:-unknown}" "${VERSION_ID:-}" || echo unknown)"
guest_kit="$(git -C "$mb" rev-parse --short=12 HEAD 2>/dev/null || echo unknown)"
pcsx2_pin="$(git -C "$root/extern/pcsx2" describe --tags --always 2>/dev/null || echo unknown)"
python3 - "$staging/build.json" <<PYPROV
import json, subprocess
def git(*args, default="unknown"):
    try:
        return subprocess.run(["git", "-C", "$root", *args], capture_output=True,
                              text=True, check=True).stdout.strip()
    except Exception:
        return default
json.dump({
    "version": "$core_version",
    "source": {"commit": git("rev-parse", "HEAD"),
               "origin": git("config", "--get", "remote.origin.url", default=""),
               "dirty": "-dirty" in "$core_version"},
    "toolchain": {"compiler": "gcc $gccver", "binutils": "$binutils_version",
                  "target": "$target_cpu-linux-musl", "musl": "$musl_version"},
    "guestKit": {"name": "miniBox", "commit": "$guest_kit"},
    "upstream": {"name": "PCSX2", "pin": "$pcsx2_pin"},
    "builtOn": "$os_id",
}, open("$staging/build.json", "w"), indent=2, sort_keys=True)
PYPROV

cores_dir="$chimera_root/build/Cores"
mkdir -p "$cores_dir"
zip_path="$cores_dir/pcsx2.chimeraCore"
rm -f "$zip_path"
# deterministic packaging: sorted entries, fixed timestamp/permissions, pinned
# compression - the package's SHA1 is the core's identity (movies cite it)
python3 - "$staging" "$zip_path" <<'PYEOF'
import hashlib, os, sys, tempfile, zipfile

staging, zip_path = sys.argv[1], sys.argv[2]
FIXED_DATE = (1980, 1, 1, 0, 0, 0)

def write_package(path):
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        for root, dirs, files in os.walk(staging):
            dirs.sort()
            for name in sorted(files):
                full = os.path.join(root, name)
                info = zipfile.ZipInfo(os.path.relpath(full, staging), date_time=FIXED_DATE)
                info.compress_type = zipfile.ZIP_DEFLATED
                info.create_system = 3
                info.external_attr = 0o644 << 16
                with open(full, "rb") as f:
                    z.writestr(info, f.read())

write_package(zip_path)
with tempfile.NamedTemporaryFile(suffix=".zip") as tmp:
    write_package(tmp.name)
    again = hashlib.sha1(open(tmp.name, "rb").read()).hexdigest()
first = hashlib.sha1(open(zip_path, "rb").read()).hexdigest()
if first != again:
    sys.exit(f"packaging is not deterministic: {first} then {again}")
print(f"package sha1 {first}")
PYEOF

for cache in "$chimera_root"/build/CoreCache/pcsx2-*; do
	[ -d "$cache" ] && rm -rf "$cache" || true
done
echo "packaged -> $zip_path"
