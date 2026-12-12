#!/bin/bash
# The frontend half of the gate: load the PCSX2 package in Chimera's window (run
# headless: no display is needed), boot a disc for a fixed number of frames with
# nothing pressed, and require the machine's memory to be byte-identical to the
# native reference. Then prove that a machine-shaping setting arrives through
# the frontend, and that the package's keybinds become the machine's.
#
# It needs the same content the core gate's second tier needs - a bios, and a
# disc - because a PlayStation 2 cannot run without them. Without that it
# reports SKIP and says so, rather than passing on nothing.
#
# Usage: ./run-frontend.sh [--chimera-root <path>] [--frames N]
set -u

here="$(cd "$(dirname "$0")" && pwd)"
wb="$(cd "$here/.." && pwd)"
root="$(cd "$wb/.." && pwd)"
frames=200
chimera_root=""
while [ $# -gt 0 ]; do
	case "$1" in
		--chimera-root) chimera_root="$2"; shift ;;
		--frames) frames="$2"; shift ;;
		-*) echo "unknown option: $1" >&2; exit 2 ;;
		*) break ;;
	esac
	shift
done

if [ -z "$chimera_root" ]; then
	for candidate in "$root/../chimera" "$HOME/chimera"; do
		[ -d "$candidate" ] && { chimera_root="$candidate"; break; }
	done
fi
[ -n "$chimera_root" ] && [ -d "$chimera_root" ] || {
	echo "chimera checkout not found; pass --chimera-root <path>" >&2; exit 1; }
chimera_root="$(cd "$chimera_root" && pwd)"

chimera_exe="$chimera_root/build/meson-linux/source/ui/chimera"
package="$chimera_root/build/Cores/pcsx2.chimeraCore"
rn="$root/build/meson-native/run-native"
[ -x "$chimera_exe" ] || { echo "Chimera not built: $chimera_exe" >&2; exit 1; }
[ -f "$package" ] || { echo "package not installed: $package (run ../build-package.sh)" >&2; exit 1; }
[ -x "$rn" ] || { echo "native reference not built" >&2; exit 1; }

ok=0
failed=0
skipped=0
report() {
	printf "%-28s %-9s %s\n" "$1" "$2" "$3"
	case "$2" in
		PASS) ok=$((ok + 1)) ;;
		SKIP) skipped=$((skipped + 1)) ;;
		*) failed=$((failed + 1)) ;;
	esac
}
printf "%-28s %-9s %s\n" "Check" "Result" "Detail"
printf "%-28s %-9s %s\n" "-----" "------" "------"

bios="${CHIMERA_PS2_BIOS:-}"
if [ -z "$bios" ]; then
	bios="$(find "$root/tests/roms/bios" -maxdepth 1 -name '*.bin' 2>/dev/null | sort | head -1)"
fi
# no console bios of the developer's own: OpenPS2BIOS, the open one the package
# accepts too, as waterbox/build-openps2bios.sh builds it (what CI runs)
if [ -z "$bios" ] && [ -f "$root/build/openps2bios/OpenPS2BIOS.bin" ]; then
	bios="$root/build/openps2bios/OpenPS2BIOS.bin"
fi
disc="${CHIMERA_PS2_DISC:-}"
[ -n "$disc" ] || disc="$(find "$root/tests/roms" -maxdepth 1 \( -name '*.iso' -o -name '*.bin' \) 2>/dev/null | sort | head -1)"
# no game: this repository's own test program, on its own disc
[ -n "$disc" ] || disc="$root/tests/own/chimera-padtest.iso"

# Which bios this is, said out loud: the package declares one firmware entry per
# dump, each nailed to a "bios" setting value, so the project has to name the one
# it wants - the value whose entry has this file's SHA-1, which is what a user
# choosing that bios in the wizard would have stored. A file the package does
# not know goes by its name, without .bin.
bios_choice=""
[ -z "$bios" ] || bios_choice="$(python3 -c "
import hashlib, json, sys
sha1 = hashlib.sha1(open(sys.argv[2], 'rb').read()).hexdigest().upper()
for f in json.load(open(sys.argv[1]))['firmware']:
    w = f.get('requiredWhen', {})
    if f.get('sha1', '').upper() == sha1 and w.get('setting') == 'bios':
        print(w['is']); break
" "$wb/waterbox.config" "$bios")"
[ -n "$bios_choice" ] || bios_choice="$(basename "$bios" .bin)"

if [ -z "$bios" ] || [ -z "$disc" ]; then
	report "disc:frontend" SKIP "needs a bios in tests/roms/bios/ (or OpenPS2BIOS built) and a disc"
	report "settings:clock" SKIP "would prove a machine-shaping setting reaches the guest"
	report "keybinds" SKIP "would prove the package's bindings become the frontend's"
	report "turbo-states" SKIP "would prove a Turbo seek's states are those of the frames drawn"
	echo
	echo "$ok ok, $failed failed, $skipped skipped"
	exit 0
fi

work="$here/work"
mkdir -p "$work"

# Chimera's window, run headless: the cores installed in the checkout, its
# settings, cache and recovery files the run's own, and nothing carried over
# from a Chimera installed on this machine
export ALSOFT_DRIVERS=null CHIMERA_CORES_DIR="$chimera_root/build/Cores" CHIMERA_QT_CACHE="$work/qt-cache" CHIMERA_QT_RECOVERY="$work/qt-recovery" \
	CHIMERA_QT_HASHES="$work/qt-file-hashes.txt" CHIMERA_QT_CHIMERA_SETTINGS="$work/no-chimera-config.ini"

SLICE=1048576

# The frontend resolves the bios through its firmware store, keyed by core name
# and declaration id - the same map the Firmware window writes.
firmware_json="$(python3 -c "import json,sys; print(json.dumps({'bios.bin': sys.argv[1]}))" "$bios")"

run_frontend() {
	local tag="$1" cfg="$2" nframes="$3" shot="${4:-}"
	local job="$work/job.$tag.txt"
	{
		echo "frames=$nframes"
		echo "out=$work/$tag.ram.bin"
		echo "meta=$work/$tag.meta.txt"
		echo "shot=$shot"
		echo "bytes=$SLICE"
	} > "$job"
	rm -f "$work/$tag.ram.bin" "$work/$tag.meta.txt"
	[ -n "$shot" ] && rm -f "$shot"
	local project
	project="$(game_project "$tag" "$cfg" "$package" "$disc")" || { cp "$work/projects/$tag.make.log" "$work/$tag.log"; return 1; }
	( cd "$chimera_root" && MINIHAWK_JOB="$job" timeout 900 "$chimera_exe" --headless \
		"--config=$cfg" "--core=$package" \
		"--lua=$here/frontend-ram.lua" "--project=$project" ) > "$work/$tag.log" 2>&1
	[ -f "$work/$tag.meta.txt" ] && grep -q "^status=OK" "$work/$tag.meta.txt"
}

# a native reference run: same disc, same idle schedule, settings JSON in $2
native_ram() {
	local tag="$1" settings="$2"
	local wd="$work/native.$tag"
	rm -rf "$wd"
	mkdir -p "$wd"
	cp "$bios" "$wd/bios.bin"
	ln -s "$disc" "$wd/$(basename "$disc")" 2>/dev/null || cp "$disc" "$wd/"
	printf '{"disc":["%s"]}' "$(basename "$disc")" > "$wd/slots"
	printf '%s' "${settings:-\{\}}" > "$wd/settings"
	"$rn" "$wd" --frames "$frames" --dump-domain "EE RAM" "$work/native.$tag.ram.full" \
		> "$work/native.$tag.txt" 2>&1 || return 1
	head -c "$SLICE" "$work/native.$tag.ram.full" > "$work/native.$tag.ram.bin"
}

# the IOP's memory after the same native run, as a hash
native_iop() {
	"$rn" "$work/native.$1" --frames "$frames" --dump-domain "IOP RAM" "$work/native.$1.iop.bin" \
		> /dev/null 2>&1 || return 1
	sha1sum < "$work/native.$1.iop.bin" | cut -d' ' -f1
}

# A game runs only in a project (Chimera, 2026-10-26): each run opens one made
# of its game with chimera-run --new-project, holding the settings (and the firmware)
# settings_config was given for the config it runs with.
declare -A settings_of firmware_of
settings_config() { python3 "$here/settings-config.py" "$1" "$2" "$3"; settings_of["$1"]="$2"; firmware_of["$1"]="${3:-}"; }
crun="$chimera_root/build/dll/chimera-run"
game_project() { # tag, config, package, game: prints the project's path
	local dir="$work/projects" settings="${settings_of[$2]:-}" firmware="${firmware_of[$2]:-}"
	local pkg="$3" game="$4"
	local fw=()
	[ -n "$firmware" ] && mapfile -t fw < <(python3 -c 'import json,sys
for k, v in json.loads(sys.argv[1]).items(): print("--firmware"); print(k + "=" + v)' "$firmware")
	# one copy of each game, every run's project beside it
	local copy="$dir/$(basename "$game")"
	mkdir -p "$dir"
	[ -f "$copy" ] && [ "$(stat -c %s "$copy")" = "$(stat -c %s "$game")" ] || cp "$game" "$copy"
	"$crun" --new-project "$dir/$1.chimeraProject" "$pkg" "$copy" \
		--settings "${settings:-"{}"}" "${fw[@]}" > "$dir/$1.make.log" 2>&1 && echo "$dir/$1.chimeraProject"
}

# --- the machine the frontend builds must be the one the gate signed off on ---
# Fast boot, so that the DISC is what runs. Without it two hundred frames are
# the console's own startup animation, which looks the same whether or not
# there is anything in the tray - and a leg that passes with an empty tray is
# a leg that proves the frontend mounted nothing. (It did, once: the core only
# knew how to find a disc through a project's slot map, and a rom opened
# directly arrives under the name waterbox.config calls "romFile".)
settings_config "$work/settings.base.json" "{\"fast_boot\": true, \"bios\": \"$bios_choice\"}" "$firmware_json"
if ! native_ram "base" '{"fast_boot":true}'; then
	report "disc:frontend" FAIL "native runner error (see tests/work/native.base.txt)"
elif ! run_frontend "base" "$work/settings.base.json" "$frames" "$work/base.png"; then
	report "disc:frontend" FAIL "no OK meta (see tests/work/base.log)"
elif ! cmp -s "$work/native.base.ram.bin" "$work/base.ram.bin"; then
	report "disc:frontend" FAIL "EE RAM differs from the native reference"
elif [ "$(sed -n 's/^ramsize=//p' "$work/base.meta.txt")" != "33554432" ]; then
	report "disc:frontend" FAIL "EE RAM is $(sed -n 's/^ramsize=//p' "$work/base.meta.txt") bytes, want 33554432"
else
	report "disc:frontend" PASS "$frames frames of $(basename "$disc"), EE RAM identical to the native reference"
fi

# --- a Turbo seek's states are the states of frames drawn ---------------------
# Chimera's Turbo seek runs frames without asking for their pictures and
# stores states on the way: each must be the same bytes as a state stored
# after the same frames with their pictures (chimera-run --check-turbo-states).
# On the software renderer, the default, with fast boot as above.
tp="$work/turbo"
rm -rf "$tp"; mkdir -p "$tp"
cp "$disc" "$tp/"
tdisc="$tp/$(basename "$disc")"
tfw=(--firmware "bios.bin=$bios")
tset="{\"renderer\": \"software\", \"fast_boot\": true, \"bios\": \"$bios_choice\"}"
"$crun" --new-project "$tp/idle.chimeraProject" "$package" "$tdisc" --settings "$tset" "${tfw[@]}" > "$tp/log" 2>&1
"$crun" --project "$tp/idle.chimeraProject" "$package" --frames 300 --record "$tp/movie.txt" "${tfw[@]}" >> "$tp/log" 2>&1
"$crun" --new-project "$tp/disc.chimeraProject" "$package" "$tdisc" "$tp/movie.txt" --settings "$tset" "${tfw[@]}" >> "$tp/log" 2>&1
"$crun" --project "$tp/disc.chimeraProject" "$package" --check-turbo-states 150,300 "${tfw[@]}" > "$tp/check" 2>&1
turbo_rc=$?; turbo_same="$(grep -c ': the same' "$tp/check")"
if [ "$turbo_rc" = 0 ] && [ "$turbo_same" = 2 ]; then
	report "turbo-states" PASS "states stored at frames 150 and 300 of $(basename "$disc") are the same bytes drawn or not, as a Turbo seek runs them"
else
	turbo_where="$(sed -n 's/^turbo-states   [^:]*: //p' "$tp/check" | sort -u | head -3 | paste -sd, -)"
	[ -n "$turbo_where" ] || turbo_where="$(tail -1 "$tp/check" | cut -c1-120)"
	report "turbo-states" FAIL "$turbo_same of 2 the same; differs: $turbo_where (see $tp/check)"
fi

# --- a machine-shaping setting must reach the guest through the frontend -----
# The console's clock, which is the setting most worth proving: PCSX2 would
# otherwise read the computer's, and a machine that wakes at a different moment
# every run is a machine no movie replays on.
#
# The change shows up in the IOP's memory rather than the EE's, and that is not
# a detail to paper over: the date is held by the IOP module that drives the
# drive, and the EE only learns it when the game asks. Two hundred frames after
# a fast boot, the game has not asked yet - so the leg looks where the setting
# actually lands, and requires the EE side to match its native reference all
# the same.
settings_config "$work/settings.rtc.json" "{\"fast_boot\": true, \"rtc_year\": 7, \"bios\": \"$bios_choice\"}" "$firmware_json"
if ! native_ram "rtc" '{"fast_boot":true,"rtc_year":7}'; then
	report "settings:clock" FAIL "native runner error (see tests/work/native.rtc.txt)"
elif ! run_frontend "rtc" "$work/settings.rtc.json" "$frames"; then
	report "settings:clock" FAIL "run did not report OK (see tests/work/rtc.log)"
elif ! cmp -s "$work/native.rtc.ram.bin" "$work/rtc.ram.bin"; then
	report "settings:clock" FAIL "EE RAM differs from its native reference with rtc_year=7"
else
	base_iop="$(sed -n 's/^iophash=//p' "$work/base.meta.txt")"
	rtc_iop="$(sed -n 's/^iophash=//p' "$work/rtc.meta.txt")"
	if [ -z "$base_iop" ] || [ -z "$rtc_iop" ]; then
		report "settings:clock" FAIL "no IOP hash in the metadata"
	elif [ "$base_iop" = "$rtc_iop" ]; then
		# Before blaming the frontend, ask the native runner the same question:
		# a disc whose first frames never read the clock leaves the IOP's memory
		# the same with any date, and then there is nothing here to compare.
		if [ "$(native_iop base)" = "$(native_iop rtc)" ]; then
			report "settings:clock" SKIP "$(basename "$disc") does not read the clock in $frames frames: the IOP's memory is the same natively too. Use a disc that does"
		else
			report "settings:clock" FAIL "the clock setting never reached the machine"
		fi
	else
		report "settings:clock" PASS "rtc_year=7 matches its native reference and changes the IOP's memory"
	fi
fi

# --- a project that names no Boot ROM starts on the console's own default ----
# A setting left alone takes the package's default, and for the Boot ROM the
# value also decides which bios file the frontend asks for and mounts. The
# package declares the Boot ROM twice, once for the console and once for the
# arcade boards. From 2026-09-20 to 2026-10-10 a PlayStation 2 that named none
# was given the arcade boards' default: no bios was mounted and nothing
# started (pull request 1). Every other check here names its Boot ROM, which
# is how that went unseen; this one names none. It can only run when the bios
# found is the dump the console's default asks for.
default_bios="$(python3 -c "
import json, sys
for s in json.load(open(sys.argv[1]))['settings']:
    if s.get('name') == 'bios':
        print(s.get('default', '')); break
" "$wb/waterbox.config")"
if [ "$bios_choice" != "$default_bios" ]; then
	report "bios:default" SKIP "the bios found is $bios_choice; this needs the console's default, $default_bios"
else
	settings_config "$work/settings.nobios.json" '{"fast_boot": true}' "$firmware_json"
	if ! run_frontend "nobios" "$work/settings.nobios.json" "$frames"; then
		report "bios:default" FAIL "with no Boot ROM named the machine did not start (see tests/work/nobios.log)"
	elif ! cmp -s "$work/native.base.ram.bin" "$work/nobios.ram.bin"; then
		report "bios:default" FAIL "EE RAM differs from the run that names the same Boot ROM"
	else
		report "bios:default" PASS "no Boot ROM named: the console's default, $default_bios, was asked for and mounted"
	fi
fi

# --- the bindings the package ships are the machine's when nobody changed them
# (the window keeps only the keys a person changed; fresh settings have none)
rm -f "$work/keys.log"
keysproj="$(game_project "keys" "$work/settings.base.json" "$package" "$disc")" || cp "$work/projects/keys.make.log" "$work/keys.log"
printf 'out=%s/keys.controls.json\nmeta=%s/keys.meta.txt\n' "$work" "$work" > "$work/job.keys.txt"
rm -f "$work/keys.controls.json" "$work/keys.meta.txt"
( cd "$chimera_root" && MINIHAWK_JOB="$work/job.keys.txt" timeout 900 "$chimera_exe" --headless \
	"--config=$work/settings.base.json" "--project=$keysproj" \
	"--lua=$here/dump-controls.lua" ) >> "$work/keys.log" 2>&1
if [ ! -f "$work/keys.meta.txt" ] || ! grep -q "^status=OK" "$work/keys.meta.txt"; then
	report "keybinds" FAIL "run did not report OK (see tests/work/keys.log)"
elif python3 "$here/check-keybinds.py" "$work/keys.controls.json" \
	"$wb/default_keybinds.json" "PlayStation 2 Controllers" > "$work/keys.txt" 2>&1; then
	report "keybinds" PASS "$(cat "$work/keys.txt")"
else
	report "keybinds" FAIL "$(head -1 "$work/keys.txt")"
fi

echo
echo "$ok ok, $failed failed, $skipped skipped"
[ "$failed" -eq 0 ]
