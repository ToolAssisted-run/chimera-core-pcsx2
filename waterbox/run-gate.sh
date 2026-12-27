#!/bin/bash
# The core-level equivalence gate: the sandboxed core must produce
# byte-identical video, audio, lag and memory-domain digests to the native
# reference build (the same sources compiled natively), and must survive a
# whole-machine savestate round-trip around every frame.
#
# SCOPE, AND WHY THIS GATE IS SHAPED DIFFERENTLY FROM THE OTHERS.
#
# Every other core here can prove itself from an empty checkout, because it can
# run a program this repository builds. A PlayStation 2 cannot: it has no HLE
# bios, nothing executes until a real one is present, and a bios is somebody's
# dump. So this gate is in two tiers.
#
# The first tier needs nothing and always runs. It is small, but it is not
# nothing: a core that cannot find a bios must say so and stop, in both
# flavors, rather than crash or pretend - and that path is the one every user
# without a dump will meet first.
#
# The second tier needs a bios (tests/roms/bios/*.bin, or $CHIMERA_PS2_BIOS),
# and a third needs a disc (tests/roms/*.bin) on top of that. Both are the
# user's own content and neither is in this repository. Where no retail bios
# is given, the second tier runs on OpenPS2BIOS, an open replacement built
# from extern/openps2bios (waterbox/build-openps2bios.sh): most of it passes
# there as on a retail bios, and the tests it cannot pass (its own boot
# screen reading the pad, memory card reads, interlaced pictures, an
# executable with no disc; the list is retail_only below) say SKIP. When they are absent
# the checks report SKIP and say what they would have proven, so that a green
# run never quietly means "nothing was tested".
#
# Usage: ./run-gate.sh [-n <native build dir>] [-g <guest build dir>]
set -u

here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/.." && pwd)"
nat="$root/build/meson-native"
gst="$root/build/meson-guest"
while getopts "n:g:" opt; do
	case "$opt" in
		n) nat="$OPTARG" ;;
		g) gst="$OPTARG" ;;
		*) exit 2 ;;
	esac
done

[ -x "$nat/run-native" ] && [ -x "$nat/run-wbx" ] || {
	echo "native build missing: meson setup build/meson-native && ninja -C build/meson-native" >&2; exit 1; }
[ -f "$gst/core.wbx" ] || {
	echo "guest build missing: sh waterbox/setup-guest.sh && ninja -C build/meson-guest core.wbx" >&2; exit 1; }

work="$(mktemp -d)"
# A game runs only in a project (Chimera, 2026-10-26): crun_game <package>
# <game> <movie> [chimera-run's options] makes one of the game and the movie,
# with any --settings and --firmware given, and runs it with the rest.
crun_game() {
	local pkg="$1" game="$2" movie="$3" made=() run=() dir
	shift 3
	while [ $# -gt 0 ]; do
		case "$1" in
			--settings) made+=("$1" "$2"); shift ;;
			--settings=*) made+=(--settings "${1#--settings=}") ;;
			--firmware) made+=("$1" "$2"); run+=("$1" "$2"); shift ;;
			--firmware=*) made+=(--firmware "${1#--firmware=}"); run+=(--firmware "${1#--firmware=}") ;;
			*) run+=("$1") ;;
		esac
		shift
	done
	dir="$(mktemp -d "$work/project.XXXXXX")"
	"$crun" --new-project "$dir/game.chimeraProject" "$pkg" "$game" "$movie" "${made[@]}" > "$dir/make.log" 2>&1 \
		|| { echo "chimera-run: no project made: $(tail -1 "$dir/make.log")" >&2; return 2; }
	"$crun" --project "$dir/game.chimeraProject" "$pkg" --files "$(dirname "$game")" "${run[@]}"
}
trap 'rm -rf "$work"' EXIT
digests() { grep -E '^(frames|vsync|videoHash|audioHash|lagFrames|domain\[)'; }
# What a turbo run can be held to: everything except the whole-run video hash,
# which a run that skipped the first half cannot possibly match - the second
# half it did draw is compared instead.
turboDigests() { grep -E '^(frames|vsync|tailVideoHash|audioHash|lagFrames|domain\[)'; }

# bridge_answered FILE...: did the GPU bridge have a case for every opcode the
# guest sent it? gl-host.c's default arm logs and returns 0, and 0 is a
# perfectly plausible answer to nearly every question the bridge carries - so a
# guest that was answered and a guest that was shrugged at look the same, and
# two flavours that were both shrugged at compare EQUAL.
#
# That is not a worry, it is a measurement: GL_OP_CONTEXT_ID (chimera issue
# #43, the opcode that lets the renderer notice its GL objects belong to a
# context that is gone) had no case in gl-host.c for as long as the opcode
# existed, and this gate was green over it. Absent was indistinguishable from
# working (~/chimera/docs/gates.md, mode C). So no gpu leg may go green over
# that line: every one runs this first, on each flavour's stderr that went
# through gl-host.c, and the message names the opcodes.
bridge_gap=""
bridge_answered() {
	bridge_gap=""
	for f in "$@"; do
		[ -f "$f" ] || continue
		grep -q 'has no case' "$f" || continue
		bridge_gap="the GPU bridge had no case for $(grep -o 'opcode [0-9]*' "$f" | sort -u | tr '\n' ',' | sed 's/,$//; s/,/, /g') and answered 0 ($(basename "$f"))"
		return 1
	done
	return 0
}

ok=0
failed=0
skipped=0
# With OpenPS2BIOS in place of a retail bios (see "what content there is"),
# these tests cannot pass, and say SKIP with the reason; everything else runs
# on it as on a retail bios (measured on 0.2 with tests/own/chimera-padtest:
# the other 37 tests that run with a retail bios pass on it too).
open_bios=0
declare -A retail_only=(
	[input:shaped]="does not read the pad (its pad module answers nothing)"
	[input:lag]="does not read the pad, so no frame polls it"
	[pad:elf]="starts discs only, not an executable"
	[savedata:roundtrip]="does not read a memory card back"
	[discs:swap]="does not notice the tray close on another file"
	[video:deinterlace]="draws its own boot screen, which is not interlaced"
	[video:steady]="draws its own boot screen, which is not interlaced"
)
report() {
	if [ "$open_bios" = 1 ] && [ -n "${retail_only[$1]:-}" ]; then
		set -- "$1" SKIP "needs a retail bios: OpenPS2BIOS ${retail_only[$1]}"
	fi
	printf "%-28s %-6s %s\n" "$1" "$2" "$3"
	case "$2" in
		PASS) ok=$((ok + 1)) ;;
		SKIP) skipped=$((skipped + 1)) ;;
		*) failed=$((failed + 1)) ;;
	esac
}
printf "%-28s %-6s %s\n" "Check" "Result" "Detail"
printf "%-28s %-6s %s\n" "-----" "------" "------"

# ---- the NAMCO boards, against a real game OFF THE RECORD -------------------
# A System 246 cannot be gated the way the console is. It is a PlayStation
# 2 with NAMCO's board in the expansion bay, and a game for it is not a disc but
# a BUNDLE: an arcade bios from a COH-H board, the game's security dongle (a
# dump of its own COH-H10020 memory card, which holds the boot software), the
# game's media, and a boot program. None of that is in this repository and none
# of it ever will be.
#
# What CAN be held to account, given the content, is what every program here is
# held to - native == sandbox, the machine ran, a savestate round-trip is
# lossless, the panel reaches the game, something was drawn - and that is what
# runs here, once per board, when the folder for it is named:
#
#   PCSX2_S246_ROMS   a folder holding, under exactly these names:
#   PCSX2_S256_ROMS       bios.bin    a COH-H arcade bios (NOT a retail dump)
#   PCSX2_SS256_ROMS      boot.elf    the boot program (proverb's will do)
#                         dongle.*    the game's security dongle
#                         media.*     the game's CD, DVD or hard disk image
#   PCSX2_S246_GAME   the NAMCO part number, e.g. NM00004 (default: unset, which
#   PCSX2_S256_GAME       is the board's generic panel wiring)
#   PCSX2_SS256_GAME
#   PCSX2_S246_MEDIA  cd | dvd | hdd (default dvd), and _RAM the board RAM in MB
#
# Without the folder the legs are SKIPPED, which is what CI does; docs/PLAN.md
# records what they said on the machine that had the content.
# ---- keybinds ------------------------------------------------------------
# Every declared control has a key on it out of the box. chimera#132: the
# arcade panel declared all 47 lines of a JVS loom and left 21 with no default
# binding, so a twin-stick or drum game looked like a game whose controls did
# not work. Nothing could catch that - the controls were declared, the core
# read them, and a default is not a behaviour a digest can see.
if out="$(python3 "$here/check-keybinds.py" "$here/default_keybinds.json" 2>&1)"; then
	report "keybinds" PASS "$out"
else
	report "keybinds" FAIL "$out"
fi

# ---- the arcade panel's switch words ------------------------------------------
# chimera#146: the twin-stick lines were applied after the standard ones and
# cleared every bit they share - player 1's down, left, right and buttons 1 to
# 6 - on every frame, so Time Crisis 4 (trigger = P1 Left) could never fire.
# No machine needed: tests/own/test-arcade-panel.cpp holds the words, and
# carries its own negative control.
if g++ -std=c++17 -I"$here" -o "$work/test-arcade-panel" "$root/tests/own/test-arcade-panel.cpp" 2>"$work/tap.log" \
	&& out="$("$work/test-arcade-panel" 2>&1)"; then
	report "arcade:panel-words" PASS "every standard line reaches its bit whatever the twin sticks hold ($out)"
else
	report "arcade:panel-words" FAIL "$(cat "$work/tap.log") $out"
fi

arcade_legs() {
	local tag="$1" machine="$2" dir="$3" gameid="$4" media="$5" ram="$6"
	if [ -z "$dir" ] || [ ! -f "$dir/bios.bin" ] || [ ! -f "$dir/boot.elf" ]; then
		report "$tag:equivalence" SKIP "set the roms folder (see the comment above)"
		return
	fi
	local dongle image
	dongle="$(ls "$dir"/dongle.* 2>/dev/null | head -1)"
	image="$(ls "$dir"/media.* 2>/dev/null | head -1)"
	if [ -z "$dongle" ] || [ -z "$image" ]; then
		report "$tag:equivalence" SKIP "$dir has no dongle.* or no media.*"
		return
	fi
	local wd="$work/$tag"
	mkdir -p "$wd"
	cp "$dir/bios.bin" "$dir/boot.elf" "$wd/"
	# the media can be gigabytes; a link is what the runners mount either way
	ln -sf "$(readlink -f "$dongle")" "$wd/$(basename "$dongle")"
	ln -sf "$(readlink -f "$image")" "$wd/$(basename "$image")"
	printf '{"dongle":["%s"],"arcademedia":["%s"],"bootelf":["boot.elf"]}' \
		"$(basename "$dongle")" "$(basename "$image")" > "$wd/slots"
	printf '{"machine":"%s","arcade_game":"%s","arcade_media":"%s","arcade_ram":"%s"}' \
		"$machine" "$gameid" "${media:-dvd}" "${ram:-64}" > "$wd/settings"
	local frames=${PCSX2_ARCADE_FRAMES:-3600}
	local before after
	before="$(ls "$wd")"
	if ! "$nat/run-native" "$wd" --frames "$frames" 2>"$work/anat.err" > "$work/anat.full"; then
		report "$tag:equivalence" FAIL "native runner error: $(grep -v '^\s*$' "$work/anat.err" | tail -1)"
		return
	fi
	digests < "$work/anat.full" > "$work/anat.txt"
	if ! "$nat/run-wbx" "$gst/core.wbx" "$wd" --frames "$frames" 2>"$work/abox.err" | digests > "$work/abox.txt"; then
		report "$tag:equivalence" FAIL "waterbox runner error: $(grep -v '^\s*$' "$work/abox.err" | tail -1)"
		return
	fi
	if ! cmp -s "$work/anat.txt" "$work/abox.txt"; then
		report "$tag:equivalence" FAIL "$(diff "$work/anat.txt" "$work/abox.txt" | tr '\n' ' ' | head -c 120)"
		return
	fi
	report "$tag:equivalence" PASS "$(basename "$image"), $frames frames, native == waterboxed"

	# the sound's rate: a board's sound chip runs on the board's clock, so a
	# System 256 mixes 64000 samples a second and a Super 256 72000, and the
	# package has to say so for that machine. Played at the console's 48000, a
	# third to a half of the sound was too much (chimera#226).
	local sound
	if sound="$(python3 - "$here/waterbox.config" "$machine" "$work/anat.full" <<'PY'
import json, re, sys
config, machine, run = sys.argv[1:4]
c = json.load(open(config))
rate = c["audio"]["rate"]
for m in c.get("machines", []):
    if machine in m.get("when", []):
        rate = m.get("audioRate", rate)
out = open(run).read()
frames = int(re.search(r"^frames=(\d+)", out, re.M).group(1))
num, den = map(int, re.search(r"^vsync=(\d+)/(\d+)", out, re.M).groups())
samples = int(re.search(r"^audioSamples=(\d+)", out, re.M).group(1))
expected = rate * den * frames / num
print("%d samples in %d frames, %.0f a second; the package says %d" % (samples, frames, samples * num / den / frames, rate))
sys.exit(0 if abs(samples - expected) <= expected * 0.02 else 1)
PY
)"; then
		report "$tag:audio-rate" PASS "$sound"
	else
		report "$tag:audio-rate" FAIL "$sound"
	fi

	"$nat/run-native" "$wd" --frames $((frames / 2)) 2>/dev/null | digests > "$work/ahalf.txt"
	if cmp -s "$work/anat.txt" "$work/ahalf.txt"; then
		report "$tag:ran" FAIL "half as many frames left the machine in the same state"
	else
		report "$tag:ran" PASS "the board executed: $frames frames differ from $((frames / 2))"
	fi

	# the savestate, around every frame, over a shorter run: the whole guest is
	# the state, so the board's RAM, its settings memory, the drive's position
	# and the JVS coin counters all ride along in it or none of them do
	local rrframes=$((frames / 6))
	"$nat/run-wbx" "$gst/core.wbx" "$wd" --frames "$rrframes" 2>/dev/null | digests > "$work/arr0.txt"
	if "$nat/run-wbx" "$gst/core.wbx" "$wd" --frames "$rrframes" --rerecord 2>/dev/null | digests > "$work/arr1.txt" \
		&& cmp -s "$work/arr0.txt" "$work/arr1.txt"; then
		report "$tag:savestate" PASS "$rrframes frames, per-frame round-trip is lossless"
	else
		report "$tag:savestate" FAIL "$(diff "$work/arr0.txt" "$work/arr1.txt" | tr '\n' ' ' | head -c 120)"
	fi

	# the panel: a COIN, which is the one control every cabinet has and the one
	# thing a board in attract mode cannot ignore. Held for five frames three
	# quarters of the way in; the machine must differ, and both flavors must
	# differ the same way. (Coin 1 is wire 24 of the Arcade Panel.)
	local idle held boxheld
	idle="$(cat "$work/anat.txt")"
	held="$("$nat/run-native" "$wd" --frames "$frames" --press $((frames * 3 / 4)):5:24 2>/dev/null | digests)"
	boxheld="$("$nat/run-wbx" "$gst/core.wbx" "$wd" --frames "$frames" --press $((frames * 3 / 4)):5:24 2>/dev/null | digests)"
	if [ "$held" = "$idle" ]; then
		report "$tag:panel" FAIL "the coin made no difference to the machine"
	elif [ "$held" != "$boxheld" ]; then
		report "$tag:panel" FAIL "native and sandbox disagree with a coin in"
	else
		report "$tag:panel" PASS "the JVS board took a coin at frame $((frames * 3 / 4)): idle != coin, native == waterboxed"
	fi

	# the TEST button (chimera issue #219): the cabinet's own, pressed while the
	# machine runs, as distinct from the TEST DIP switch it boots with. The
	# board had the variable for it and nothing that set it, so a game could be
	# booted into its test menu and never taken out of it, or put into it.
	# Held for thirty frames at the same point; the machine must leave what it
	# was doing, differently from what a coin does to it, and both flavors must
	# agree. (Test is wire 47, the last of the Arcade Panel.)
	local tested boxtested
	tested="$("$nat/run-native" "$wd" --frames "$frames" --press $((frames * 3 / 4)):30:47 2>/dev/null | digests)"
	boxtested="$("$nat/run-wbx" "$gst/core.wbx" "$wd" --frames "$frames" --press $((frames * 3 / 4)):30:47 2>/dev/null | digests)"
	if [ "$tested" = "$idle" ]; then
		report "$tag:test-button" FAIL "pressing Test made no difference to the machine"
	elif [ "$tested" = "$held" ]; then
		report "$tag:test-button" FAIL "pressing Test did what a coin does"
	elif [ "$tested" != "$boxtested" ]; then
		report "$tag:test-button" FAIL "native and sandbox disagree with Test pressed"
	else
		report "$tag:test-button" PASS "Test pressed at frame $((frames * 3 / 4)): another machine than idle and than a coin, native == waterboxed"
	fi

	# the picture: the board must have drawn something by the end
	"$nat/run-wbx" "$gst/core.wbx" "$wd" --frames "$frames" --screenshot "$work/$tag.tga" >/dev/null 2>&1
	local lit
	lit="$(python3 - "$work/$tag.tga" <<'PYLIT'
import struct, sys
d = open(sys.argv[1], "rb").read(); w, h = struct.unpack("<HH", d[12:16]); px = d[18:18 + w * h * 4]
print(sum(1 for i in range(0, len(px), 4) if px[i] | px[i + 1] | px[i + 2]) * 100 // (w * h))
PYLIT
)"
	if [ "${lit:-0}" -gt 0 ]; then
		report "$tag:picture" PASS "frame $frames is $lit% lit"
	else
		report "$tag:picture" FAIL "frame $frames is black"
	fi

	# ...and the board's own memory is the savestate's, not a file: a run that
	# left a settings image behind would be a run the next one starts from
	after="$(ls "$wd")"
	if [ "$before" = "$after" ]; then
		report "$tag:files" PASS "the run wrote nothing into the project"
	else
		report "$tag:files" FAIL "the run left files behind: $(diff <(echo "$before") <(echo "$after") | tr '\n' ' ')"
	fi
}

# ---- tier one: no content needed -------------------------------------------
# A machine with no bios is the state every user without a dump starts in. It
# must be a clear refusal rather than a crash, and it must be the same refusal
# in the sandbox as natively.
empty="$work/empty"
mkdir -p "$empty"
printf '{}' > "$empty/settings"

nat_out="$("$nat/run-native" "$empty" --frames 1 2>&1)"
nat_rc=$?
box_out="$("$nat/run-wbx" "$gst/core.wbx" "$empty" --frames 1 2>&1)"
box_rc=$?

if [ "$nat_rc" -eq 0 ] || [ "$box_rc" -eq 0 ]; then
	report "nobios:refuses" FAIL "a machine with no bios reported success"
elif ! grep -qi "bios" <<< "$nat_out" || ! grep -qi "bios" <<< "$box_out"; then
	report "nobios:refuses" FAIL "the refusal does not mention the bios"
else
	report "nobios:refuses" PASS "both flavors refuse, and say why"
fi

# ---- the cpu cores a package has -------------------------------------------
# cpu_core picks the recompilers or the interpreters, and they are different
# machines. The x86-64 package has both. The aarch64 one has the interpreters
# alone - upstream has no arm64 recompilers, and that build generates no code
# (meson.build) - so a project asking it for the recompilers must be refused,
# in both flavors, rather than quietly run the other machine under a movie
# that cites this one. Needs no content: the refusal comes before the bios.
# On x86-64 the same project gets past it to the bios refusal.
rec_dir="$work/recompiler"
mkdir -p "$rec_dir"
printf '{"cpu_core":"recompiler"}' > "$rec_dir/settings"
rec_nat="$("$nat/run-native" "$rec_dir" --frames 1 2>&1)"
rec_nat_rc=$?
rec_box="$("$nat/run-wbx" "$gst/core.wbx" "$rec_dir" --frames 1 2>&1)"
rec_box_rc=$?
case "$(uname -m)" in
	aarch64)
		if [ "$rec_nat_rc" -eq 0 ] || [ "$rec_box_rc" -eq 0 ]; then
			report "cpu:cores" FAIL "a build without recompilers started a machine that asked for them"
		elif ! grep -q "has none" <<< "$rec_nat" || ! grep -q "has none" <<< "$rec_box"; then
			report "cpu:cores" FAIL "asked for the recompilers, the refusal does not say this package has none"
		else
			report "cpu:cores" PASS "no recompilers on aarch64: both flavors refuse a project that asks for them"
		fi ;;
	x86_64)
		if grep -q "has none" <<< "$rec_nat$rec_box"; then
			report "cpu:cores" FAIL "the x86-64 build refused its own recompilers"
		elif ! grep -qi "bios" <<< "$rec_nat" || ! grep -qi "bios" <<< "$rec_box"; then
			report "cpu:cores" FAIL "asked for the recompilers, a flavor did not reach the bios refusal"
		else
			report "cpu:cores" PASS "the recompilers are there: both flavors reach the bios refusal"
		fi ;;
	*)
		report "cpu:cores" FAIL "miniBox runs on x86-64 and aarch64 only, not $(uname -m)" ;;
esac

# ---- the per-title database ------------------------------------------------
# PCSX2 keeps what it knows about individual games in GameIndex.yaml - clamp
# modes, round modes, game fixes, GS hardware fixes - and upstream OPENS that
# file at runtime, out of a resources directory a core does not have. So for
# months this core ran every PS2 game with an EMPTY database and none of its own
# corrections, and nothing here could tell: an empty database looks exactly like
# a full one from outside. Final Fantasy X's characters faced the wrong way in
# the Geosgaeno fight (chimera issue #117) because SLUS-20312's eeClampMode 3
# never reached the machine.
#
# It is compiled in now (waterbox/gen-gamedb.py), which is why this leg needs no
# content: a machine with an empty tray can still say how many titles it knows
# and what it knows about one of them. An empty database fails the gate.
gdb_dir="$work/gamedb"
mkdir -p "$gdb_dir"
printf '{"verbose":true,"gamedb_probe":"SLUS-20312"}' > "$gdb_dir/settings"
plain() { sed 's/\x1b\[[0-9;]*m//g'; }  # the sandbox runner colours its relay
gdb_nat="$("$nat/run-native" "$gdb_dir" --frames 1 2>&1 | plain)"
gdb_box="$("$nat/run-wbx" "$gst/core.wbx" "$gdb_dir" --frames 1 2>&1 | plain)"
count_of() { sed -n 's/.*GameDB: \([0-9][0-9]*\) games on record.*/\1/p' <<< "$1" | head -1; }
probe_of() { sed -n 's/.*\(GameDB probe: .*\)/\1/p' <<< "$1" | head -1; }
n_nat="$(count_of "$gdb_nat")"
n_box="$(count_of "$gdb_box")"
# The floor is 5000 rather than 1. Upstream's GameIndex.yaml has carried
# something close to 12,800 titles for years, and the failure this leg is here
# for is not only "empty": a generator that stops at the first entry it cannot
# parse leaves a database with a handful in it, which is the same bug wearing
# less of it. Nothing upstream is ever going to delete sixty per cent of that
# file, so this cannot fail on a pin bump; a generator that quietly gave up
# can and should.
if [ -z "$n_nat" ] || [ -z "$n_box" ]; then
	report "gamedb:loaded" FAIL "the core never said how many titles it knows"
elif [ "$n_nat" -eq 0 ] || [ "$n_box" -eq 0 ]; then
	report "gamedb:loaded" FAIL "the database is EMPTY (native $n_nat, sandbox $n_box)"
elif [ "$n_nat" -lt 5000 ] || [ "$n_box" -lt 5000 ]; then
	report "gamedb:loaded" FAIL "the database lost most of itself: native $n_nat, sandbox $n_box, want 5000+ of upstream's ~12800"
elif [ "$n_nat" != "$n_box" ]; then
	report "gamedb:loaded" FAIL "native knows $n_nat titles, the sandbox $n_box"
else
	report "gamedb:loaded" PASS "$n_nat titles, compiled in, native == waterboxed"
fi

# ...and the one entry this was found through, read back from the parsed
# database rather than from the file it was generated from. Every field here is
# what SLUS-20312 asks for upstream; eeClamp=3 is the one that turns the
# characters back round.
# The claim is checked by field rather than by whole line, so a pin bump that
# adds a fix to this title does not fail a gate about a different one.
got_nat="$(probe_of "$gdb_nat")"
got_box="$(probe_of "$gdb_box")"
entry_ok() { # <probe line>
	case "$1" in
		*'name="Final Fantasy X"'*) ;;
		*) return 1 ;;
	esac
	case "$1" in
		*' eeClamp=3 '*) ;;
		*) return 1 ;;
	esac
	return 0
}
if [ -z "$got_nat" ] || [ -z "$got_box" ]; then
	report "gamedb:entry" FAIL "the core did not answer the probe at all"
elif ! entry_ok "$got_nat"; then
	report "gamedb:entry" FAIL "native: $got_nat"
elif ! entry_ok "$got_box"; then
	report "gamedb:entry" FAIL "sandbox: $got_box"
else
	report "gamedb:entry" PASS "SLUS-20312 is Final Fantasy X and carries eeClampMode 3, in both flavors"
fi

# The database's patches are in the core too (2026-10-13): PCSX2's corrections
# to a game's own code, which a PCSX2 user has without asking. Black has one -
# "COP2 Rearrangement. Fixes broken collisions." - and Ratchet & Clank 2 is
# one of the six titles with the other kind, a pattern of instructions replaced
# wherever it is met. A machine with an empty tray can say it knows both.
printf '{"verbose":true,"gamedb_probe":"SLES-53886"}' > "$gdb_dir/settings"
pat_nat="$(probe_of "$("$nat/run-native" "$gdb_dir" --frames 1 2>&1 | plain)")"
pat_box="$(probe_of "$("$nat/run-wbx" "$gst/core.wbx" "$gdb_dir" --frames 1 2>&1 | plain)")"
printf '{"verbose":true,"gamedb_probe":"SCES-51607"}' > "$gdb_dir/settings"
dyn_nat="$(probe_of "$("$nat/run-native" "$gdb_dir" --frames 1 2>&1 | plain)")"
dyn_box="$(probe_of "$("$nat/run-wbx" "$gst/core.wbx" "$gdb_dir" --frames 1 2>&1 | plain)")"
case "$pat_nat|$pat_box" in
	*'name="Black"'*' patches=1 dynaPatches=0|'*'name="Black"'*' patches=1 dynaPatches=0') pat_ok=1 ;;
	*) pat_ok=0 ;;
esac
case "$dyn_nat|$dyn_box" in
	*' dynaPatches=1|'*' dynaPatches=1') dyn_ok=1 ;;
	*) dyn_ok=0 ;;
esac
if [ "$pat_ok" = 1 ] && [ "$dyn_ok" = 1 ]; then
	report "gamedb:patches" PASS "Black (SLES-53886) carries its one patch and SCES-51607 its one pattern to replace, in both flavors"
else
	report "gamedb:patches" FAIL "native: [$pat_nat] [$dyn_nat] sandbox: [$pat_box] [$dyn_box]"
fi

# PCSX2's patch collection is in the core too (chimera#371): the files upstream
# ships as patches.zip, each named patch in them a setting of its game. Asked
# with an empty tray which patches it has for Black (SLES-53886, checksum
# ADDFF505), the core reads its table back through PCSX2's own reader and
# answers as the new-project wizard would be answered: four patches, the
# widescreen one first, and 4,700 files or more in the table (4,719 at the pin
# of 2026-10-25). NEGATIVE CONTROL, 2026-10-25: with the table answering
# nothing for any name, both flavors said settings=0 and named nothing.
printf '{"verbose":true,"pnach_probe":"SLES-53886:ADDFF505"}' > "$gdb_dir/settings"
pnach_of() { sed -n 's/.*\(Pnach probe: .*\)/\1/p' <<< "$1" | head -1; }
pn_nat="$(pnach_of "$("$nat/run-native" "$gdb_dir" --frames 1 2>&1 | plain)")"
pn_box="$(pnach_of "$("$nat/run-wbx" "$gst/core.wbx" "$gdb_dir" --frames 1 2>&1 | plain)")"
pn_files="$(sed -n 's/.* files=\([0-9]*\) .*/\1/p' <<< "$pn_box")"
case "$pn_box" in
	*' settings=4: Widescreen 16:9 | 50/60 FPS | Video Mode | No Blur While Reload') pn_ok=1 ;;
	*) pn_ok=0 ;;
esac
if [ "$pn_ok" = 1 ] && [ "$pn_nat" = "$pn_box" ] && [ "${pn_files:-0}" -ge 4700 ]; then
	report "pnach:table" PASS "$pn_files patch files in the core; Black has its four patches as settings, widescreen first, in both flavors"
else
	report "pnach:table" FAIL "native: [$pn_nat] sandbox: [$pn_box]"
fi

# ---- what content there is -------------------------------------------------
bios="${CHIMERA_PS2_BIOS:-}"
if [ -z "$bios" ]; then
	bios="$(find "$root/tests/roms/bios" -maxdepth 1 -name '*.bin' 2>/dev/null | sort | head -1)"
fi
# no retail bios: OpenPS2BIOS, built from the submodule by
# waterbox/build-openps2bios.sh (CHIMERA_PS2_BIOS may also name it)
if [ -z "$bios" ] && [ -f "$root/build/openps2bios/OpenPS2BIOS.bin" ]; then
	bios="$root/build/openps2bios/OpenPS2BIOS.bin"
fi
if [ -n "$bios" ] && [ "$(sha256sum < "$bios" | cut -c1-64)" = "$(cut -c1-64 "$root/tests/openps2bios/OpenPS2BIOS-0.2.sha256")" ]; then
	open_bios=1
	report "bios:open" PASS "no retail bios given: the tests that need one run on OpenPS2BIOS 0.2 (the released bytes), and those it cannot pass say SKIP"
fi
disc="$(find "$root/tests/roms" -maxdepth 1 \( -name '*.bin' -o -name '*.iso' \) 2>/dev/null | sort | head -1)"

if [ -z "$bios" ]; then
	report "bios:equivalence" SKIP "no bios: put one in tests/roms/bios/ or set CHIMERA_PS2_BIOS"
	report "bios:ran" SKIP "would prove the EE executed"
	report "bios:savestate" SKIP "would prove a per-frame state round-trip is lossless"
	report "bios:turbo" SKIP "would prove an undrawn frame leaves the same machine"
	report "video:deinterlace" SKIP "would prove the deinterlacer follows the machine's display mode"
	report "video:rasterisers" SKIP "would prove the C++ rasteriser draws what the code generator draws"
	report "native:determinism" SKIP "would prove the native reference does not wander"
	report "domains" SKIP "would prove all five memory domains are exposed"
	report "video:drew" SKIP "would prove the software renderer draws"
	report "video:steady" SKIP "would prove the two fields are put back together"
	report "input:shaped" SKIP "would prove the machine reads its pad"
	report "input:lag" SKIP "would prove lag frames are counted"
	report "savedata:exports" SKIP "would prove the cards and NVRAM leave through the channel"
	report "savedata:roundtrip" SKIP "would prove what is mounted comes back"
	report "savedata:swap" SKIP "would prove live memory card eject, reinsert and multi-card swap"
	report "savedata:multitap" SKIP "would prove a multitap reaches six more card slots"
	report "gun:bus" SKIP "would prove a GunCon 2 hangs off USB and empties its controller socket"
	report "gun:controls" SKIP "would prove the gun's twelve declared controls reach the emulated gun"
	report "gun:equivalence" SKIP "would prove a machine holding a light gun runs identically in the sandbox"
	report "gun:aims" SKIP "needs a bios as well as a GunCon 2 disc"
	report "ports:columns" SKIP "needs a bios"
	report "gs:rounding" SKIP "needs a bios"
	report "fpu:full-mode" SKIP "needs a bios: would prove the interpreter computes the FPU's Full mode as the recompiler does"
	report "patch:memory" SKIP "needs a bios: would prove a patch from the database reaches the console's memory"
	report "pnach:refused" SKIP "needs a bios: would prove a patch the game does not have is refused, with the reason"
	report "disc:boots" SKIP "needs a bios as well as a disc"
	report "disc:equivalence" SKIP "needs a bios as well as a disc"
	# the NAMCO boards carry their own bios, so their legs do not depend on the
	# console's - they run from here too, and skip on their own when the
	# content they need is not named (see arcade_legs, above)
	arcade_legs "s246"  "system246"      "${PCSX2_S246_ROMS:-}"  "${PCSX2_S246_GAME:-}"  "${PCSX2_S246_MEDIA:-}"  "${PCSX2_S246_RAM:-64}"
	arcade_legs "s256"  "system256"      "${PCSX2_S256_ROMS:-}"  "${PCSX2_S256_GAME:-}"  "${PCSX2_S256_MEDIA:-}"  "${PCSX2_S256_RAM:-0}"
	arcade_legs "ss256" "system256super" "${PCSX2_SS256_ROMS:-}" "${PCSX2_SS256_GAME:-}" "${PCSX2_SS256_MEDIA:-}" "${PCSX2_SS256_RAM:-0}"
	echo
	echo "$ok ok, $failed failed, $skipped skipped"
	[ "$failed" -eq 0 ]
	exit $?
fi

# ---- tier two: the machine, with a bios ------------------------------------
wd="$work/bios"
mkdir -p "$wd"
cp "$bios" "$wd/bios.bin"
printf '{}' > "$wd/settings"

FRAMES=300

if ! "$nat/run-native" "$wd" --frames "$FRAMES" 2>"$work/nat.err" | digests > "$work/nat.txt"; then
	report "bios:equivalence" FAIL "native runner error: $(head -1 "$work/nat.err")"
elif ! "$nat/run-wbx" "$gst/core.wbx" "$wd" --frames "$FRAMES" 2>"$work/box.err" | digests > "$work/box.txt"; then
	report "bios:equivalence" FAIL "waterbox runner error: $(head -1 "$work/box.err")"
elif cmp -s "$work/nat.txt" "$work/box.txt"; then
	report "bios:equivalence" PASS "$FRAMES frames of $(basename "$bios"), native == waterboxed"
else
	report "bios:equivalence" FAIL "$(diff "$work/nat.txt" "$work/box.txt" | tr '\n' ' ' | head -c 120)"
fi

# The GS's arithmetic is the host's, not the console's. The thread that
# emulates the PlayStation 2's CPU runs with the console's floating point
# rounding (toward zero, denormals flushed); upstream's GS has a thread of its
# own with the default rounding, and here the GS runs on the CPU's thread. For
# as long as it took the CPU's rounding the hardware renderers computed every
# scale and vertex a hair off - 1.5999999 for 1.6 - and a draw that copies one
# buffer onto another texel for texel took its neighbour's bits: Black drew a
# white haze over everything far away (chimera issue 257). The core says once,
# from inside the GS, which rounding it found and which it runs with; both
# flavors must say the default (MXCSR 00001f80 on x86-64, FPCR 00000000 on
# aarch64) for the GS and something else for the thread, or the check has
# seen nothing.
wr="$work/bios-rounding"
mkdir -p "$wr"
cp "$bios" "$wr/bios.bin"
printf '{"verbose":true}' > "$wr/settings"
fp_nat="$("$nat/run-native" "$wr" --frames 60 2>&1 | plain | sed -n 's/.*the GS runs with floating point control \([0-9a-f]*\); the thread it runs on had \([0-9a-f]*\).*/\1 \2/p' | head -1)"
fp_box="$("$nat/run-wbx" "$gst/core.wbx" "$wr" --frames 60 2>&1 | plain | sed -n 's/.*the GS runs with floating point control \([0-9a-f]*\); the thread it runs on had \([0-9a-f]*\).*/\1 \2/p' | head -1)"
case "$(uname -m)" in
	aarch64) fp_default=00000000 ;;
	x86_64) fp_default=00001f80 ;;
	*) fp_default="" ;;
esac
if [ -z "$fp_default" ]; then
	report "gs:rounding" FAIL "miniBox runs on x86-64 and aarch64 only, not $(uname -m)"
elif [ -z "$fp_nat" ] || [ -z "$fp_box" ]; then
	report "gs:rounding" FAIL "the core did not say which rounding the GS runs with (native [$fp_nat] sandbox [$fp_box])"
elif [ "${fp_nat%% *}" = "$fp_default" ] && [ "${fp_box%% *}" = "$fp_default" ] && [ "${fp_nat##* }" != "$fp_default" ] && [ "$fp_nat" = "$fp_box" ]; then
	report "gs:rounding" PASS "the GS runs with the default rounding (${fp_nat%% *}) on a thread that had the console's (${fp_nat##* }), in both flavors"
else
	report "gs:rounding" FAIL "the GS runs with [$fp_nat] natively and [$fp_box] in the sandbox (wanted $fp_default, on a thread with another)"
fi

# A patch from the database reaches the console's memory. The core is asked
# what the patches of one title do to one word (the patch_probe question, which
# like gamedb_probe is not a setting): after the first frame it loads that
# title's patches as PCSX2 loads them for a disc - from the database compiled
# into the core, through PCSX2's own reader - applies them as PCSX2 applies
# them, and prints the word before and after. Black's patch writes 4b000460 at
# 0037EBD4, and with an empty tray nothing else has written there. A core with
# the compatibility patches off, which is how this one was until 2026-10-13,
# answers after=00000000.
wp="$work/bios-patch"
mkdir -p "$wp"
cp "$bios" "$wp/bios.bin"
printf '{"verbose":true,"patch_probe":"SLES-53886:ADDFF505:0037EBD4"}' > "$wp/settings"
patch_of() { sed -n 's/.*\(Patch probe: .*\)/\1/p' <<< "$1" | head -1; }
pp_nat="$(patch_of "$("$nat/run-native" "$wp" --frames 3 2>&1 | plain)")"
pp_box="$(patch_of "$("$nat/run-wbx" "$gst/core.wbx" "$wp" --frames 3 2>&1 | plain)")"
want="Patch probe: SLES-53886 ADDFF505 0037ebd4 before=00000000 after=4b000460"
if [ "$pp_nat" = "$want" ] && [ "$pp_box" = "$want" ]; then
	report "patch:memory" PASS "Black's patch from the database is in the console's memory after a frame (0037EBD4: 00000000 -> 4b000460), in both flavors"
else
	report "patch:memory" FAIL "native [$pp_nat] sandbox [$pp_box], wanted [$want]"
fi

# A patch the project turns on that the game's patches do not have is refused,
# and says which (chimera#371): a movie made with it would play back without
# it and quietly become another run. An empty tray has no patches at all.
# NEGATIVE CONTROL, 2026-10-25: without the check (SettlePatchSettings) both
# flavors boot to the bios menu and report success.
wn="$work/bios-pnach-refused"
mkdir -p "$wn"
cp "$bios" "$wn/bios.bin"
printf '{"patch:Widescreen 16:9":true}' > "$wn/settings"
pr_nat="$("$nat/run-native" "$wn" --frames 1 2>&1)"; pr_nat_rc=$?
pr_box="$("$nat/run-wbx" "$gst/core.wbx" "$wn" --frames 1 2>&1)"; pr_box_rc=$?
if [ "$pr_nat_rc" -ne 0 ] && [ "$pr_box_rc" -ne 0 ] \
	&& grep -q 'error.no_such_patch.Widescreen 16:9.' <<< "$pr_nat" \
	&& grep -q 'error.no_such_patch.Widescreen 16:9.' <<< "$pr_box"; then
	report "pnach:refused" PASS "a patch the game does not have is refused and named, in both flavors"
else
	report "pnach:refused" FAIL "native rc=$pr_nat_rc sandbox rc=$pr_box_rc: $(grep -i patch <<< "$pr_box" | tail -1)"
fi

# The OTHER cpu core: every leg above ran the recompilers (the default), so
# the interpreters get their own pair - a different machine the movie can
# cite, held equal across flavors and lossless under rerecord. (On aarch64 the
# interpreters are the default and the only cores, so this pair runs them
# again.)
wi="$work/bios-int"
mkdir -p "$wi"
cp "$bios" "$wi/bios.bin"
printf '{"cpu_core":"interpreter"}' > "$wi/settings"
if ! "$nat/run-native" "$wi" --frames 120 2>/dev/null | digests > "$work/int-n.txt"; then
	report "cpu:interpreter" FAIL "native runner error"
elif ! "$nat/run-wbx" "$gst/core.wbx" "$wi" --frames 120 2>/dev/null | digests > "$work/int-g.txt"; then
	report "cpu:interpreter" FAIL "waterbox runner error"
elif cmp -s "$work/int-n.txt" "$work/int-g.txt"; then
	report "cpu:interpreter" PASS "120 frames, native == waterboxed under the interpreters"
else
	report "cpu:interpreter" FAIL "flavors differ under the interpreters"
fi
if "$nat/run-wbx" "$gst/core.wbx" "$wi" --frames 60 --rerecord 2>/dev/null | digests > "$work/int-rr.txt" 	&& "$nat/run-wbx" "$gst/core.wbx" "$wi" --frames 60 2>/dev/null | digests > "$work/int-pl.txt" 	&& [ -s "$work/int-pl.txt" ] && cmp -s "$work/int-rr.txt" "$work/int-pl.txt"; then
	report "cpu:interpreter-rerecord" PASS "save+load around every frame changes nothing"
else
	report "cpu:interpreter-rerecord" FAIL "rerecord differs under the interpreters"
fi

# The FPU's Full clamp mode: the interpreter must compute what the recompiler
# does. PCSX2's game database puts 158 titles in the EE FPU's Full mode, which
# upstream implements in its recompiler only (x86/iFPUd.cpp); patch 0031 gives
# the interpreter the same arithmetic. tests/own/chimera-fputest runs every
# FPU instruction on 634,880 sets of operands and keeps the results in memory.
# Its two discs start the program under the names of two Full-mode games (one
# of which also rounds up), so the database turns Full mode on; the log line
# that says so is checked, or both CPUs could agree in another mode. Each disc
# runs in the sandboxed core on the recompiler and on the interpreter, and
# compare.py compares the two memories. Without patch 0031, about 265,000
# results differ on each disc (measured 2026-11-04). The aarch64 core has no
# recompiler to compare with: there each disc runs on the interpreter alone, a
# dump is compared with itself so unfinished results still fail, and the check
# says SKIP, because the comparison it exists for has not been made.
fpu_cmp="$root/tests/own/chimera-fputest/compare.py"
if [ ! -f "$root/tests/own/chimera-fputest-full.iso" ] || [ ! -f "$root/tests/own/chimera-fputest-full-round-up.iso" ]; then
	report "fpu:full-mode" SKIP "tests/own/chimera-fputest-full.iso or -full-round-up.iso is missing"
else
	fpu_fail=""
	fpu_said=""
	case "$(uname -m)" in
		aarch64) fpu_cpus=interpreter fpu_ref=interpreter ;;
		*) fpu_cpus="recompiler interpreter" fpu_ref=recompiler ;;
	esac
	for fpu_disc in full full-round-up; do
		for fpu_cpu in $fpu_cpus; do
			fpu_wd="$work/fpu-$fpu_disc-$fpu_cpu"
			mkdir -p "$fpu_wd"
			cp "$bios" "$fpu_wd/bios.bin"
			cp "$root/tests/own/chimera-fputest-$fpu_disc.iso" "$fpu_wd/"
			printf '{"disc":["chimera-fputest-%s.iso"]}' "$fpu_disc" > "$fpu_wd/slots"
			printf '{"cpu_core":"%s","verbose":true}' "$fpu_cpu" > "$fpu_wd/settings"
			if ! "$nat/run-wbx" "$gst/core.wbx" "$fpu_wd" --frames 600 --dump-domain "EE RAM" "$fpu_wd/ee.bin" > "$fpu_wd/log" 2>&1; then
				fpu_fail="${fpu_fail:-$fpu_disc on the $fpu_cpu: the runner failed}"
			elif ! grep -q 'Changing EE/FPU clamp mode \[mode=3\]' "$fpu_wd/log"; then
				fpu_fail="${fpu_fail:-$fpu_disc on the $fpu_cpu: the game database did not turn Full mode on}"
			fi
		done
		[ -n "$fpu_fail" ] && break
		if fpu_out="$(python3 "$fpu_cmp" "$work/fpu-$fpu_disc-$fpu_ref/ee.bin" "$work/fpu-$fpu_disc-interpreter/ee.bin")"; then
			fpu_said="$fpu_out"
		else
			fpu_fail="$fpu_disc: $(head -3 <<< "$fpu_out" | tr '\n' ' ')"
		fi
	done
	if [ -n "$fpu_fail" ]; then
		report "fpu:full-mode" FAIL "$fpu_fail"
	elif [ "$fpu_ref" = interpreter ]; then
		report "fpu:full-mode" SKIP "no recompiler on aarch64 to compare with: both discs finished in Full mode on the interpreter, and that is all this proves"
	else
		report "fpu:full-mode" PASS "Full mode, rounding towards zero and up: $fpu_said on the interpreter as on the recompiler"
	fi
fi

# Turbo: the display stage switched off for the first half of the run and back
# on for the second. Everything the EE can see - and every picture of that
# second half - must be what it would have been.
#
# --turbo-settle 3 excuses exactly THREE pictures, and the deinterlacer earns
# them: the motion-adaptive one remembers four fields across two banks, so the
# frames that resume drawing after a gap are reconstructed from a history that
# is not there yet. Three is measured, not assumed - two still differ and three
# matches - and it is the same artifact a savestate load produces. Both runs
# skip the same frames, so nothing else is excused.
if ! "$nat/run-wbx" "$gst/core.wbx" "$wd" --frames "$FRAMES" --turbo-settle 3 2>/dev/null | turboDigests > "$work/tnorm.txt"; then
	report "bios:turbo" FAIL "drawn run failed"
elif ! "$nat/run-wbx" "$gst/core.wbx" "$wd" --frames "$FRAMES" --turbo --turbo-settle 3 2>/dev/null | turboDigests > "$work/turbo.txt"; then
	report "bios:turbo" FAIL "turbo run failed"
elif cmp -s "$work/tnorm.txt" "$work/turbo.txt"; then
	report "bios:turbo" PASS "$FRAMES frames, half of them undrawn, same machine and same pictures"
else
	report "bios:turbo" FAIL "$(diff "$work/tnorm.txt" "$work/turbo.txt" | tr '\n' ' ' | head -c 120)"
fi

# THE TWO RASTERISERS MUST AGREE. PCSX2 draws the software renderer's scanlines
# with a code generator; a sandbox cannot host one, so the shipped core takes
# the C++ fallback instead - a path far fewer people run, and one that had a
# real bug in it (negative colour deltas saturated instead of truncating, which
# shredded every Gouraud-shaded surface into four-pixel bands). Nothing in this
# gate could see it, because both flavors took the same wrong path.
#
# So: if a reference built with -Djit_rasterizer=true is present, its digests
# must equal the ordinary build's, to the byte. It is a native-only comparison
# because the code generator only runs outside the sandbox.
jitnat="${CHIMERA_PS2_JIT_BUILD:-$root/build/meson-jit}"
if [ -x "$jitnat/run-native" ]; then
	if ! "$nat/run-native" "$wd" --frames "$FRAMES" 2>/dev/null | digests > "$work/ras.cpp.txt"; then
		report "video:rasterisers" FAIL "the C++ rasteriser run failed"
	elif ! "$jitnat/run-native" "$wd" --frames "$FRAMES" 2>/dev/null | digests > "$work/ras.jit.txt"; then
		report "video:rasterisers" FAIL "the code-generator run failed"
	elif cmp -s "$work/ras.cpp.txt" "$work/ras.jit.txt"; then
		report "video:rasterisers" PASS "$FRAMES frames, the C++ path draws what the code generator draws"
	else
		report "video:rasterisers" FAIL "$(diff "$work/ras.cpp.txt" "$work/ras.jit.txt" | tr '\n' ' ' | head -c 120)"
	fi
else
	report "video:rasterisers" SKIP "no -Djit_rasterizer=true build to compare against"
fi

# The deinterlacer must follow the MACHINE, not a fixed choice. This is the leg
# that would have caught a core weaving every game: with "auto" (the default),
# a console reporting FFMD=1 - half-height fields - must reach the adaptive
# deinterlacer (mode 3), and a console drawing whole frames must reach no
# deinterlacer at all (mode -1). Only the first case is testable on content that
# is free to distribute; the trace prints both.
modes="$(CHIMERA_GS_TRACE=1 "$nat/run-native" "$wd" --frames "$FRAMES" 2>&1 | sed -n 's/^merge: .*FFMD=\([0-9]*\).* -> mode=\(-\?[0-9]*\).*/\1:\2/p' | sort -u)"
if [ -z "$modes" ]; then
	report "video:deinterlace" FAIL "the machine never reported a display mode"
elif [ "$modes" = "1:3" ]; then
	report "video:deinterlace" PASS "FFMD=1 reaches the adaptive deinterlacer, and nothing else does"
else
	report "video:deinterlace" FAIL "FFMD:mode pairs were $(echo "$modes" | tr '\n' ' ')"
fi

# A hollow pass cannot sneak through: the machine must actually have EXECUTED
# something, so a shorter run must reach a different state than a longer one.
if ! "$nat/run-native" "$wd" --frames $((FRAMES / 2)) 2>/dev/null | digests > "$work/half.txt"; then
	report "bios:ran" FAIL "half-length native run failed"
elif cmp -s "$work/nat.txt" "$work/half.txt"; then
	report "bios:ran" FAIL "half as many frames left the machine in the same state"
else
	report "bios:ran" PASS "the EE executed: $FRAMES frames differ from $((FRAMES / 2))"
fi

# The sandbox snapshots the whole guest, so a savestate here is the whole
# machine by construction; what this checks is that taking one every frame and
# restoring it changes nothing.
if ! "$nat/run-wbx" "$gst/core.wbx" "$wd" --frames 60 2>/dev/null | digests > "$work/rr60.txt"; then
	report "bios:savestate" FAIL "plain 60-frame run failed"
elif ! "$nat/run-wbx" "$gst/core.wbx" "$wd" --frames 60 --rerecord 2>/dev/null | digests > "$work/rr.txt"; then
	report "bios:savestate" FAIL "rerecord run failed"
elif cmp -s "$work/rr60.txt" "$work/rr.txt"; then
	report "bios:savestate" PASS "per-frame round-trip is lossless"
else
	report "bios:savestate" FAIL "$(diff "$work/rr60.txt" "$work/rr.txt" | tr '\n' ' ' | head -c 120)"
fi

# The Stella lesson: the native reference is the only place a real clock and
# real threads still tick, so it is where nondeterminism shows up. Two runs of
# the same machine must agree - and this core has already been caught once, by
# a clock that advanced when it was READ rather than when the machine ran.
a="$("$nat/run-native" "$wd" --frames 120 2>/dev/null | digests)"
b="$("$nat/run-native" "$wd" --frames 120 2>/dev/null | digests)"
if [ "$a" = "$b" ]; then
	report "native:determinism" PASS "two native runs agree"
else
	report "native:determinism" FAIL "the native reference wanders between runs"
fi

# Every domain a movie's watch window needs, present and hashed: the EE's 32MB,
# the IOP's 2MB, the scratchpad the EE works in, and both vector units.
doms="$(grep -c '^domain\[' "$work/nat.txt")"
if [ "$doms" = "5" ]; then
	report "domains" PASS "EE RAM, IOP RAM, scratchpad, VU0 and VU1 exposed"
else
	report "domains" FAIL "$doms domains, want 5"
fi

# ---- the picture -----------------------------------------------------------
# A renderer that draws nothing passes an equivalence test perfectly, so the
# frame the bios reaches must differ from the blank one it starts with - and
# the sandbox must have drawn the same picture.
blank="$("$nat/run-native" "$wd" --frames 2 2>/dev/null | sed -n 's/^videoHash=//p')"
drawn="$(sed -n 's/^videoHash=//p' "$work/nat.txt")"
boxdrawn="$(sed -n 's/^videoHash=//p' "$work/box.txt")"
if [ -z "$drawn" ]; then
	report "video:drew" FAIL "no video digest"
elif [ "$blank" = "$drawn" ]; then
	report "video:drew" FAIL "frame $FRAMES hashes the same as a blank frame"
elif [ "$drawn" != "$boxdrawn" ]; then
	report "video:drew" FAIL "native and sandbox drew different pictures"
else
	report "video:drew" PASS "the software renderer drew, and the sandbox drew the same"
fi

# ---- the picture holds still ------------------------------------------------
# A PS2 in an interlaced mode hands over one FIELD per frame: half an image,
# the other half arriving next time. Put the halves back where they belong and
# a slow scene barely changes between frames; hand each field over stretched
# instead - which is what this core used to do - and the whole picture climbs
# two scanlines and falls back, every frame, forever.
#
# No hash can see that: every frame differs from the last either way. So the
# question is asked in pixels, and asked RELATIVELY - the same 50 frames, woven
# and not woven - because the number itself belongs to whichever bios and
# animation happen to be here.
motion() {
	local mode="$1" dir="$work/motion.$1"
	rm -rf "$dir"; mkdir -p "$dir"
	printf '{"deinterlace":"%s"}' "$mode" > "$wd/settings"
	CHIMERA_SHOT_DIR="$dir" CHIMERA_SHOT_FROM=150 		"$nat/run-native" "$wd" --frames 200 >/dev/null 2>&1
	python3 "$here/tests/frame-motion.py" "$dir" 2>/dev/null
}
woven="$(motion weave)"
plain="$(motion off)"
printf '{}' > "$wd/settings"
if [ -z "$woven" ] || [ -z "$plain" ]; then
	report "video:steady" FAIL "could not measure frame-to-frame motion"
elif ! awk -v a="$woven" -v b="$plain" 'BEGIN { exit !(b > a * 3) }'; then
	report "video:steady" FAIL "woven moves $woven per frame, unwoven $plain - the fields are not being put back"
else
	report "video:steady" PASS "woven $woven per frame against $plain unwoven: the fields go back where they belong"
fi

# ---- input -----------------------------------------------------------------
# The distinction that matters is between "the frontend set a variable" and
# "the machine read its controller". Holding buttons must change the machine,
# and must change it the same way in both flavors.
idle="$("$nat/run-native" "$wd" --frames 200 2>/dev/null | digests)"
held="$("$nat/run-native" "$wd" --frames 200 --exercise 2>/dev/null | digests)"
boxheld="$("$nat/run-wbx" "$gst/core.wbx" "$wd" --frames 200 --exercise 2>/dev/null | digests)"
if [ "$idle" = "$held" ]; then
	report "input:shaped" FAIL "input made no difference to the machine"
elif [ "$held" != "$boxheld" ]; then
	report "input:shaped" FAIL "native and sandbox disagree with input held"
else
	report "input:shaped" PASS "the pad was read: idle != held, native == waterboxed"
fi

# Lag detection (patch 0011): a lag frame is a frame the machine never looked
# at its input. Three things must hold, and none of them depends on which bios
# is in front of it: early frames ARE lag frames (a PS2 does not look at all
# until the IOP has loaded its pad driver), later frames are not all lag, and -
# the precise one - once the machine is polling, the count STOPS GROWING. A
# detector wired to the wrong place tends to fail that last one, by counting
# every frame or none.
lag_early="$("$nat/run-native" "$wd" --frames 30 2>/dev/null | sed -n 's/^lagFrames=//p')"
lag_late="$(sed -n 's/^lagFrames=//p' "$work/nat.txt")"
lag_later="$("$nat/run-native" "$wd" --frames $((FRAMES * 2)) 2>/dev/null | sed -n 's/^lagFrames=//p')"
if [ -z "$lag_early" ] || [ "$lag_early" -lt 20 ]; then
	report "input:lag" FAIL "a machine whose pad driver has not loaded reported $lag_early lag frames of 30"
elif [ -z "$lag_late" ] || [ "$lag_late" -ge "$FRAMES" ]; then
	report "input:lag" FAIL "no frame ever polled the pad ($lag_late of $FRAMES)"
elif [ "$lag_later" != "$lag_late" ]; then
	report "input:lag" FAIL "lag kept accruing after the driver loaded ($lag_late at $FRAMES, $lag_later at $((FRAMES * 2)))"
else
	report "input:lag" PASS "$lag_early of the first 30 frames are lag, and it stops at $lag_late"
fi

# ---- save data -------------------------------------------------------------
# A memory card is 8MB of card plus its ECC, and the console's own memory is a
# kilobyte. Both must leave through the save-data channel, because a sandboxed
# core has nowhere else to put them.
sd="$work/savedata"
mkdir -p "$sd"
"$nat/run-native" "$wd" --frames 60 --savedata-out "$sd" >/dev/null 2>&1
if python3 - "$sd" <<'PYSD'
import sys, os
d = sys.argv[1]
card = os.path.join(d, "memcard1.ps2")
nvm = os.path.join(d, "bios.nvm")
if not os.path.exists(card) or not os.path.exists(nvm):
    print("missing:", sorted(os.listdir(d)))
    sys.exit(1)
# 8MB of card, as the console counts it: 8 * 1024 * 528 * 2, which is the data
# plus the ECC every page carries.
size = os.path.getsize(card)
if size != 8 * 1024 * 528 * 2:
    print("card is", size, "bytes")
    sys.exit(1)
# A card nobody has formatted is erased flash, which is all ones.
if set(open(card, "rb").read(1 << 16)) != {0xFF}:
    print("a fresh card is not blank")
    sys.exit(1)
if os.path.getsize(nvm) != 1024:
    print("nvram is", os.path.getsize(nvm), "bytes")
    sys.exit(1)
sys.exit(0)
PYSD
then
	report "savedata:exports" PASS "a blank 8MB card and 1KB of NVRAM left through the channel"
else
	report "savedata:exports" FAIL "the save-data channel did not carry what it should"
fi

# What the frontend mounts must be what the machine sees, and what comes back
# must be what the machine left. A card the frontend hands over is loaded (the
# machine's digests change), and an untouched one returns unchanged.
mounted="$work/mounted"
mkdir -p "$mounted"
cp "$bios" "$mounted/bios.bin"
printf '{}' > "$mounted/settings"
python3 - "$mounted/memcard1.ps2" <<'PYCARD'
import sys
# a card with something on it: the format signature the console writes, then
# erased flash. Nothing here claims to be a valid filesystem - the point is
# that these exact bytes are what the machine is handed, and what comes back.
size = 8 * 1024 * 528 * 2
data = bytearray(b"\xff" * size)
data[0:32] = b"Sony PS2 Memory Card Format 1.2."
open(sys.argv[1], "wb").write(bytes(data))
PYCARD
sdm="$work/savedata-mounted"
mkdir -p "$sdm"
without="$("$nat/run-native" "$wd" --frames 200 2>/dev/null | digests)"
with_card="$("$nat/run-native" "$mounted" --frames 200 --savedata-out "$sdm" 2>/dev/null | digests)"
box_with="$("$nat/run-wbx" "$gst/core.wbx" "$mounted" --frames 200 2>/dev/null | digests)"
if [ "$without" = "$with_card" ]; then
	report "savedata:roundtrip" FAIL "the machine saw no difference between a blank card and a written one"
elif [ "$with_card" != "$box_with" ]; then
	report "savedata:roundtrip" FAIL "native and sandbox disagree with a card mounted"
elif ! cmp -s "$mounted/memcard1.ps2" "$sdm/memcard1.ps2"; then
	report "savedata:roundtrip" FAIL "the card that came back is not the card that went in"
else
	report "savedata:roundtrip" PASS "mounted, seen by the machine, and returned unchanged"
fi

# PCSX2's own name for a card (chimera#156): the same card as Mcd001.ps2 is
# the same machine, and leaves under the name it came as (chimera#328); a
# project carrying the slot's card under both names is refused rather than
# guessed at.
pcsx2name="$work/mounted-pcsx2name"
mkdir -p "$pcsx2name"
cp "$bios" "$pcsx2name/bios.bin"
printf '{}' > "$pcsx2name/settings"
cp "$mounted/memcard1.ps2" "$pcsx2name/Mcd001.ps2"
printf '{"savedata":["Mcd001.ps2"]}' > "$pcsx2name/slots"
sdp="$work/savedata-pcsx2name"
mkdir -p "$sdp"
as_mcd="$("$nat/run-native" "$pcsx2name" --frames 200 --savedata-out "$sdp" 2>/dev/null | digests)"
box_mcd="$("$nat/run-wbx" "$gst/core.wbx" "$pcsx2name" --frames 200 2>/dev/null | digests)"
cp "$mounted/memcard1.ps2" "$pcsx2name/memcard1.ps2"
printf '{"savedata":["Mcd001.ps2","memcard1.ps2"]}' > "$pcsx2name/slots"
both="$("$nat/run-wbx" "$gst/core.wbx" "$pcsx2name" --frames 1 2>&1 | tail -1)"
if [ "$as_mcd" != "$with_card" ] || [ "$box_mcd" != "$with_card" ]; then
	report "savedata:pcsx2-name" FAIL "a card called Mcd001.ps2 is not the machine memcard1.ps2 makes"
elif ! cmp -s "$mounted/memcard1.ps2" "$sdp/Mcd001.ps2" || [ -e "$sdp/memcard1.ps2" ]; then
	report "savedata:pcsx2-name" FAIL "the card did not come back as Mcd001.ps2: $(ls "$sdp" | tr '\n' ' ')"
else
	case "$both" in
		*"error.two_cards"?"1"?*) report "savedata:pcsx2-name" PASS "Mcd001.ps2 is slot 1's card, native == sandbox; both names refused" ;;
		*) report "savedata:pcsx2-name" FAIL "a project with both names was not refused: $both" ;;
	esac
fi

# A card under any other name (chimera#328): it fills slot 1, then slot 2, in
# the order the project lists the files, and leaves under its own name. A
# third card, a card for a slot that is switched off, and a file that is no
# card are refused.
anyname="$work/mounted-anyname"
mkdir -p "$anyname"
cp "$bios" "$anyname/bios.bin"
cp "$mounted/memcard1.ps2" "$anyname/THPS.ps2"
python3 - "$mounted/memcard1.ps2" "$anyname/Other.ps2" <<'PYCARD2'
import sys
data = bytearray(open(sys.argv[1], "rb").read())
data[32:48] = b"a second card..."
open(sys.argv[2], "wb").write(bytes(data))
PYCARD2
cp "$mounted/memcard1.ps2" "$anyname/memcard1.ps2"
printf '{}' > "$anyname/settings"
printf '{"savedata":["THPS.ps2"]}' > "$anyname/slots"
sda="$work/savedata-anyname"
mkdir -p "$sda"
as_thps="$("$nat/run-native" "$anyname" --frames 200 --savedata-out "$sda" 2>/dev/null | digests)"
box_thps="$("$nat/run-wbx" "$gst/core.wbx" "$anyname" --frames 200 2>/dev/null | digests)"
anyname_load() { # <slots json> [<settings json>]: the load error, or nothing
	printf '%s' "$1" > "$anyname/slots"
	printf '%s' "${2:-{\}}" > "$anyname/settings"
	"$nat/run-wbx" "$gst/core.wbx" "$anyname" --frames 1 2>&1 | tail -1
}
two_named() { # <slots json>: the cards a run with both slots on exports
	local out="$work/savedata-anyname2"
	rm -rf "$out"; mkdir -p "$out"
	printf '%s' "$1" > "$anyname/slots"
	printf '{"memcard2":true}' > "$anyname/settings"
	"$nat/run-native" "$anyname" --frames 60 --savedata-out "$out" > /dev/null 2>&1
	(cd "$out" && ls | grep -v '^bios.nvm$' | LC_ALL=C sort | tr '\n' ' ' | sed 's/ $//')
}
pair="$(two_named '{"savedata":["THPS.ps2","Other.ps2"]}')"
after_named="$(two_named '{"savedata":["Other.ps2","memcard1.ps2"]}')"
three_pool="$(two_named '{"savedata":["THPS.ps2","Other.ps2","memcard1.ps2"]}')"
cp "$mounted/memcard1.ps2" "$anyname/memcard2.ps2"
for k in 3 4 5 6 7 8 9; do cp "$mounted/memcard1.ps2" "$anyname/extra${k}.ps2"; done
ninth="$(anyname_load '{"savedata":["THPS.ps2","Other.ps2","extra3.ps2","extra4.ps2","extra5.ps2","extra6.ps2","extra7.ps2","extra8.ps2","extra9.ps2"]}' '{"memcard2":true}')"
off="$(anyname_load '{"savedata":["memcard2.ps2"]}')"
notcard="$(anyname_load '{"savedata":["notes.txt"]}')"
if [ "$as_thps" != "$with_card" ] || [ "$box_thps" != "$with_card" ]; then
	report "savedata:any-name" FAIL "a card called THPS.ps2 is not the machine memcard1.ps2 makes (native == sandbox: $([ "$as_thps" = "$box_thps" ] && echo yes || echo no))"
elif ! cmp -s "$anyname/THPS.ps2" "$sda/THPS.ps2" || [ -e "$sda/memcard1.ps2" ]; then
	report "savedata:any-name" FAIL "THPS.ps2 did not come back under its name: $(ls "$sda" | tr '\n' ' ')"
elif [ "$pair" != "Other.ps2 THPS.ps2" ] || [ "$after_named" != "Other.ps2 memcard1.ps2" ] || [ "$three_pool" != "Other.ps2 THPS.ps2 memcard1.ps2" ]; then
	report "savedata:any-name" FAIL "pool exports: pair=[$pair], after_named=[$after_named], three=[$three_pool]"
else
	case "$ninth|$off|$notcard" in
		*"error.three_cards"*"|"*"error.card_off"*"2"*"|"*"error.save_name"?"notes.txt"*)
			report "savedata:any-name" PASS "THPS.ps2 is slot 1's card, native == sandbox, and leaves as THPS.ps2; up to 8 cards join the swap pool; a 9th, a card for a switched-off slot and notes.txt are refused" ;;
		*) report "savedata:any-name" FAIL "refusals: [$ninth] [$off] [$notcard]" ;;
	esac
fi

# ---- live memory card eject, reinsert and multi-card swap (chimera#886) ----
# Wires: 191 Prev MC1, 192 Next MC1, 193 MC1 Swap, 194 Prev MC2, 195 Next MC2, 196 MC2 Swap.
mcswap="$work/mcswap"
mkdir -p "$mcswap" "$mcswap/exp"
cp "$bios" "$mcswap/bios.bin"
python3 - "$mcswap/cardA.ps2" "$mcswap/cardB.ps2" "$mcswap/cardC.ps2" <<'PYMC3'
import sys
size = 8 * 1024 * 528 * 2
for path, tag in [(sys.argv[1], b"CARD_A_HEADER_01"), (sys.argv[2], b"CARD_B_HEADER_02"), (sys.argv[3], b"CARD_C_HEADER_03")]:
    d = bytearray(b"\xff" * size)
    d[0:16] = tag
    open(path, "wb").write(d)
PYMC3
printf '{"savedata":["cardA.ps2","cardB.ps2","cardC.ps2"]}' > "$mcswap/slots"
printf '{"memcard1":true,"memcard2":true,"memcard_probe":true}' > "$mcswap/settings"
# Frame 0..2: MC1 unplugged (193 held); Frame 3: MC1 released (reinserts cardA with term=0x66);
# Frame 4..5: MC1 unplugged + Prev MC1 (191) -> selects cardC; Frame 6: MC1 released -> inserts cardC;
# Frame 7..8: MC2 unplugged (196) + Next MC2 (195) -> selects cardC (held by slot 1); Frame 9: MC2 released -> collision guard keeps slot 2 absent;
# Frame 10: MC2 unplugged + Next MC2 (195) -> selects cardA; Frame 11: MC2 released -> inserts cardA.
mc_args="--frames 12 --press 0:3:193 --press 4:2:193 --press 4:1:191 --press 7:2:196 --press 7:1:195 --press 10:1:196 --press 10:1:195"
# shellcheck disable=SC2086
"$nat/run-native" "$mcswap" $mc_args --savedata-out "$mcswap/exp" > "$mcswap/n.out" 2> "$mcswap/n.err"
# shellcheck disable=SC2086
"$nat/run-wbx" "$gst/core.wbx" "$mcswap" $mc_args > "$mcswap/w.out" 2> "$mcswap/w.err"
# shellcheck disable=SC2086
"$nat/run-wbx" "$gst/core.wbx" "$mcswap" $mc_args --rerecord > "$mcswap/rr.out" 2> "$mcswap/rr.err"
grep '^Memcard probe ' "$mcswap/n.err" > "$mcswap/p.n"
grep '^Memcard probe ' "$mcswap/w.err" > "$mcswap/p.w"
grep '^Memcard probe ' "$mcswap/rr.err" > "$mcswap/p.rr"
mc_why=""
cmp -s <(digests < "$mcswap/n.out") <(digests < "$mcswap/w.out") || mc_why="$mc_why native!=sandbox digests;"
cmp -s <(digests < "$mcswap/w.out") <(digests < "$mcswap/rr.out") || mc_why="$mc_why rerecord digests differed;"
cmp -s "$mcswap/p.n" "$mcswap/p.w" || mc_why="$mc_why native!=sandbox probe;"
cmp -s "$mcswap/p.w" "$mcswap/p.rr" || mc_why="$mc_why rerecord probe differed;"
grep -q '^Memcard probe f=0 s1=0:66:ABSENT s2=1:..:CARD_B_HEADER_02' "$mcswap/p.n" || mc_why="$mc_why f=0 unplug failed;"
grep -q '^Memcard probe f=3 s1=1:66:CARD_A_HEADER_01 s2=1:..:CARD_B_HEADER_02' "$mcswap/p.n" || mc_why="$mc_why f=3 reinsert failed;"
grep -q '^Memcard probe f=6 s1=1:66:CARD_C_HEADER_03 s2=1:..:CARD_B_HEADER_02' "$mcswap/p.n" || mc_why="$mc_why f=6 swap-to-C failed;"
grep -q '^Memcard probe f=9 s1=1:66:CARD_C_HEADER_03 s2=0:66:ABSENT' "$mcswap/p.n" || mc_why="$mc_why f=9 collision guard failed;"
grep -q '^Memcard probe f=11 s1=1:66:CARD_C_HEADER_03 s2=1:66:CARD_A_HEADER_01' "$mcswap/p.n" || mc_why="$mc_why f=11 slot2 swap-to-A failed;"
if ! cmp -s "$mcswap/cardA.ps2" "$mcswap/exp/cardA.ps2" || ! cmp -s "$mcswap/cardB.ps2" "$mcswap/exp/cardB.ps2" || ! cmp -s "$mcswap/cardC.ps2" "$mcswap/exp/cardC.ps2"; then
	mc_why="$mc_why 3-card export mismatch;"
fi
if [ -z "$mc_why" ]; then
	report "savedata:swap" PASS "frame-0 unplug, reinsert, multi-card swap, collision guard, rerecord and 3-card export: native == sandbox"
else
	report "savedata:swap" FAIL "${mc_why# } ($(tr '\n' ';' < "$mcswap/p.n" | cut -c1-160))"
fi

# ---- eight cards behind two multitaps --------------------------------------
# A multitap turns one socket into four, for memory cards as well as pads, and
# the six extra card slots are reachable ONLY with one plugged in. So this asks
# for all eight and expects all eight - and then asks with the multitaps off and
# expects the console's own two, which is what says the multitap setting is
# doing something rather than the cards being on regardless.
sd8="$work/savedata8"
allcards='"memcard1":true,"memcard2":true,"memcard3":true,"memcard4":true,
"memcard5":true,"memcard6":true,"memcard7":true,"memcard8":true'
cardnames() { # <settings json> -> the exported card files, sorted, space separated
	rm -rf "$sd8"; mkdir -p "$sd8"
	printf '%s' "$1" > "$wd/settings"
	"$nat/run-native" "$wd" --frames 60 --savedata-out "$sd8" >/dev/null 2>&1
	ls "$sd8" 2>/dev/null | grep '^memcard' | sort | tr '\n' ' ' | sed 's/ $//'
}
eight="$(cardnames "{\"multitap1\":true,\"multitap2\":true,$allcards}")"
two="$(cardnames "{$allcards}")"
printf '{}' > "$wd/settings"
want8="memcard1.ps2 memcard2.ps2 memcard3.ps2 memcard4.ps2 memcard5.ps2 memcard6.ps2 memcard7.ps2 memcard8.ps2"
if [ "$eight" != "$want8" ]; then
	report "savedata:multitap" FAIL "with two multitaps the machine exported [$eight]"
elif [ "$two" != "memcard1.ps2 memcard2.ps2" ]; then
	report "savedata:multitap" FAIL "with no multitap the machine exported [$two], want the console's own two"
else
	report "savedata:multitap" PASS "eight cards behind two multitaps, and two without them"
fi

padelf="$root/tests/own/chimera-padtest.iso"

# ---- the pad, as the machine sees it ----------------------------------------
# tests/own/chimera-padtest (this repository's own program, on its own disc)
# draws a cell for every button of a DualShock 2, lit while the machine reads
# it as held. Hold the button a package DECLARES as "Circle" and the Circle
# cell must be the one that lights - nothing else can answer that, because
# every layer between a frontend column and the pad is keyed by the same names
# and a swap in one of them is invisible from either end. It loads its own pad
# drivers, so it reads the pad on OpenPS2BIOS as on a retail bios.
#
# pad:elf asks the other thing a PS2 can be handed: an executable, with no
# disc in the tray (OpenPS2BIOS starts discs only).
padexe="$root/tests/own/chimera-padtest.elf"
cells="$root/tests/own/chimera-padtest/cells.py"
if [ ! -f "$padelf" ] || [ ! -f "$padexe" ]; then
	report "pad:elf" SKIP "tests/own/chimera-padtest.iso or .elf is missing"
	report "pad:mapping" SKIP "tests/own/chimera-padtest.iso is missing"
	report "pad:ports" SKIP "tests/own/chimera-padtest.iso is missing"
elif [ -z "$bios" ]; then
	report "pad:elf" SKIP "needs a bios"
	report "pad:mapping" SKIP "needs a bios"
	report "pad:ports" SKIP "needs a bios"
else
	pe="$work/padexe"
	mkdir -p "$pe"
	cp "$bios" "$pe/bios.bin"
	cp "$padexe" "$pe/chimera-padtest.elf"
	printf '{"disc":["chimera-padtest.elf"]}' > "$pe/slots"
	printf '{}' > "$pe/settings"
	"$nat/run-native" "$pe" --frames 300 --press 200:100:8 --screenshot "$work/padexe.tga" >/dev/null 2>&1
	if [ "$(python3 "$cells" "$work/padexe.tga" 2>/dev/null | tr '\n' ' ' | sed 's/ $//')" = "Circle" ]; then
		report "pad:elf" PASS "chimera-padtest.elf, booted with no disc in the tray, reads Circle held"
	else
		report "pad:elf" FAIL "the machine did not run the executable (or it did not read Circle held)"
	fi

	pd="$work/pad"
	mkdir -p "$pd"
	cp "$bios" "$pd/bios.bin"
	cp "$padelf" "$pd/chimera-padtest.iso"
	printf '{"disc":["chimera-padtest.iso"]}' > "$pd/slots"
	printf '{}' > "$pd/settings"

	names="Up Down Left Right Start Select Square Cross Circle Triangle L1 R1 L2 R2 L3 R3"
	"$nat/run-native" "$pd" --frames 300 --screenshot "$work/pad.idle.tga" >/dev/null 2>&1
	idle="$(python3 "$cells" "$work/pad.idle.tga" 2>/dev/null | tr '\n' ' ' | sed 's/ $//')"
	wrong=""
	[ -s "$work/pad.idle.tga" ] && [ -z "$idle" ] || wrong=" idle->[${idle:-no picture}]"
	idx=0
	for want in $names; do
		# the press must still be HELD on the frame that is captured, which
		# is the last one
		"$nat/run-native" "$pd" --frames 300 --press 200:100:$idx \
			--screenshot "$work/pad.$idx.tga" >/dev/null 2>&1
		got="$(python3 "$cells" "$work/pad.$idx.tga" 2>/dev/null | tr '\n' ' ' | sed 's/ $//')"
		[ "$got" = "$want" ] || wrong="$wrong $want->[${got:-nothing}]"
		idx=$((idx + 1))
	done
	if [ -z "$wrong" ]; then
		report "pad:mapping" PASS "all 16 buttons light their own cell, and no other; none is lit idle"
	else
		report "pad:mapping" FAIL "$wrong"
	fi

	# ---- the second port ------------------------------------------------
	# the program draws a block per port, so two pads and two DIFFERENT
	# buttons held at once answer both halves of the question in one run:
	# each port's input reached that port, and neither reached the other.
	# P2's block starts at wire 43, not 17: the two physical ports carry the
	# instruments' controls and the light gun's as well as the pad's.
	printf '{"port1":"dualshock2","port2":"dualshock2"}' > "$pd/settings"
	"$nat/run-native" "$pd" --frames 300 --press 200:100:8 --press 200:100:50 \
		--screenshot "$work/pad2.held.tga" >/dev/null 2>&1
	p1="$(python3 "$cells" "$work/pad2.held.tga" 0 2>/dev/null | tr '\n' ' ' | sed 's/ $//')"
	p2="$(python3 "$cells" "$work/pad2.held.tga" 1 2>/dev/null | tr '\n' ' ' | sed 's/ $//')"
	if [ "$p1" = "Circle" ] && [ "$p2" = "Cross" ]; then
		report "pad:ports" PASS "Circle on port 1 and Cross on port 2 reach their own pad and no other"
	else
		report "pad:ports" FAIL "port 1 shows [${p1:-nothing}] and port 2 shows [${p2:-nothing}], want Circle and Cross"
	fi
	printf '{}' > "$pd/settings"
fi

# ---- the light gun ----------------------------------------------------------
# A GunCon 2 is the one device here that is not a controller: it plugs into the
# console's USB socket, and PCSX2 emulates it behind an OHCI host controller
# rather than behind the SIO bus every pad on this machine hangs off. So the
# questions are different from the pad's, and so is what can be answered.
#
# What these legs prove: the gun goes on the USB bus, and only when the project
# asks for it; choosing it EMPTIES the controller socket of the same number,
# which is what a real console with a light gun on it looks like; every one of
# the twelve controls the package declares finds its place in the emulated gun;
# and a machine holding a gun, aimed and firing, is the same machine in the
# sandbox as it is natively.
#
# What they do NOT prove is further down, as a SKIP: that the position and the
# trigger reach a GAME. Nothing on a PS2 polls a USB device until a program
# loads the USB driver and asks, and chimera-padtest - this repository's own
# program - reads the controller bus and never looks at USB. That
# needs one of the dozen or so discs built for the gun.
if [ -z "$bios" ] || [ ! -f "$padelf" ]; then
	report "gun:bus" SKIP "needs a bios and tests/own/chimera-padtest.iso"
	report "gun:controls" SKIP "needs a bios and tests/own/chimera-padtest.iso"
	report "gun:equivalence" SKIP "needs a bios and tests/own/chimera-padtest.iso"
else
	gd="$work/gun"
	mkdir -p "$gd"
	cp "$bios" "$gd/bios.bin"
	cp "$padelf" "$gd/chimera-padtest.iso"
	printf '{"disc":["chimera-padtest.iso"]}' > "$gd/slots"

	# ---- on the USB bus, and only when asked -------------------------------
	printf '{"port1":"dualshock2","verbose":true}' > "$gd/settings"
	"$nat/run-native" "$gd" --frames 20 >"$work/gun.pad.out" 2>"$work/gun.pad.err"
	printf '{"port1":"guncon2","verbose":true}' > "$gd/settings"
	"$nat/run-native" "$gd" --frames 20 >"$work/gun.on.out" 2>"$work/gun.on.err"

	if grep -q "Creating a GunCon 2" "$work/gun.pad.err" "$work/gun.pad.out"; then
		report "gun:bus" FAIL "a port set to dualshock2 put a gun on the USB bus"
	elif ! grep -q "Creating a GunCon 2 in port 1" "$work/gun.on.err" "$work/gun.on.out"; then
		report "gun:bus" FAIL "a port set to guncon2 put nothing on the USB bus"
	else
		# ...and the controller socket is now empty, which chimera-padtest -
		# which reads the SIO bus and nothing else - shows by reading a dead port.
		printf '{"port1":"dualshock2"}' > "$gd/settings"
		withpad="$("$nat/run-native" "$gd" --frames 200 2>/dev/null | digests)"
		printf '{"port1":"guncon2"}' > "$gd/settings"
		withgun="$("$nat/run-native" "$gd" --frames 200 2>/dev/null | digests)"
		printf '{"port1":"none"}' > "$gd/settings"
		withnone="$("$nat/run-native" "$gd" --frames 200 2>/dev/null | digests)"
		if [ "$withpad" = "$withgun" ]; then
			report "gun:bus" FAIL "the controller socket still held a pad with a gun plugged in"
		elif [ "$withgun" != "$withnone" ]; then
			report "gun:bus" FAIL "a gun in port 1 is not an empty controller socket"
		else
			report "gun:bus" PASS "the gun hangs off USB port 1 and empties controller socket 1"
		fi
	fi

	# ---- the twelve controls -----------------------------------------------
	# The wire is keyed by the NAMES the emulated gun declares
	# (GunCon2Device::Bindings), because the numbers behind them are an enum
	# private to upstream's own file. A name that stopped matching would be a
	# movie column the machine silently ignores, so the core refuses to load
	# at all and this is where that is read back: the line names every control
	# and the index it landed on.
	printf '{"port1":"guncon2","port2":"guncon2","verbose":true}' > "$gd/settings"
	"$nat/run-native" "$gd" --frames 5 >/dev/null 2>"$work/gun.binds.err"
	"$nat/run-wbx" "$gst/core.wbx" "$gd" --frames 5 >/dev/null 2>"$work/gun.binds.box"
	wantbinds="Up Down Left Right Start Select Trigger A B C ShootOffscreen Recalibrate"
	missing=""
	for c in $wantbinds; do
		grep -q "GunCon 2 on USB port 1:.* $c=[0-9]" "$work/gun.binds.err" || missing="$missing $c"
	done
	natline="$(grep -h 'GunCon 2 on USB port' "$work/gun.binds.err" | sort)"
	boxline="$(grep -h 'GunCon 2 on USB port' "$work/gun.binds.box" | sort)"
	if [ -n "$missing" ]; then
		report "gun:controls" FAIL "no place in the emulated gun for:$missing"
	elif [ "$(printf '%s\n' "$natline" | wc -l)" != "2" ]; then
		report "gun:controls" FAIL "a gun in each port reported $(printf '%s\n' "$natline" | wc -l) guns"
	elif [ "$natline" != "$boxline" ]; then
		report "gun:controls" FAIL "native and sandbox resolved the gun's controls differently"
	else
		report "gun:controls" PASS "all 12 controls found their place, in both ports and both flavors"
	fi

	# ---- the same machine in the sandbox -----------------------------------
	# Aimed a quarter of the way across the screen and down, with the trigger
	# held and the off-screen shot taken later: the gun's whole wire driven,
	# and the two flavors must agree frame for frame. P1's gun controls are
	# wires 37..42 and its aim is axes 8 and 9.
	printf '{"port1":"guncon2"}' > "$gd/settings"
	gunrun() { # <runner...>
		"$@" --frames 200 --hold-axis 8:-16384 --hold-axis 9:8192 \
			--press 40:120:37 --press 100:20:41 --press 150:10:42 2>/dev/null | digests
	}
	gnat="$(gunrun "$nat/run-native" "$gd")"
	gbox="$(gunrun "$nat/run-wbx" "$gst/core.wbx" "$gd")"
	if [ -z "$gnat" ]; then
		report "gun:equivalence" FAIL "the native reference produced nothing"
	elif [ "$gnat" = "$gbox" ]; then
		report "gun:equivalence" PASS "200 frames with the gun aimed and firing, native == waterboxed"
	else
		report "gun:equivalence" FAIL "$(diff <(printf '%s\n' "$gnat") <(printf '%s\n' "$gbox") | tr '\n' ' ' | head -c 120)"
	fi

	printf '{}' > "$gd/settings"
fi

# ---- does the gun's aim reach a GAME? --------------------------------------
# It cannot be answered here, and saying so is the point. A PS2 does not poll a
# USB device on its own: a program loads the USB driver, opens the gun and asks
# it where it is pointing, and only then does anything this core wrote become
# visible to the machine. chimera-padtest reads the controller bus. So the last
# link in the chain - the frontend's two axes arriving as the coordinates a
# game reads - waits for one of the discs the gun was built for.
# PCSX2_GUN_DISC names one (Time Crisis II is what this was written against);
# without it the leg says so rather than passing on nothing.
gungame="${PCSX2_GUN_DISC:-$(find "$root/tests/roms" -maxdepth 1 -iname '*guncon*' 2>/dev/null | head -1)}"
if [ -z "$gungame" ] || [ ! -f "$gungame" ]; then
	report "gun:aims" SKIP "set PCSX2_GUN_DISC to a GunCon 2 disc: would prove the aim and the trigger reach a game"
elif [ -z "$bios" ]; then
	report "gun:aims" SKIP "needs a bios as well as a GunCon 2 disc"
else
	# What the game asks for, in the order it asks. Time Crisis calibrates by
	# waiting for the gun to report (0, 0) after a shot - which is what the
	# RECALIBRATE control starts (guncon2.cpp: calibration_timer) - and only
	# then accepts the trigger. Pressing the trigger alone changes the
	# machine and never satisfies the screen, which is how this was found.
	ga="$work/gunaim"
	mkdir -p "$ga"
	cp "$bios" "$ga/bios.bin"
	ln -s "$gungame" "$ga/$(basename "$gungame")" 2>/dev/null || cp "$gungame" "$ga/"
	printf '{"disc":["%s"]}' "$(basename "$gungame")" > "$ga/slots"
	printf '{"fast_boot":true,"port1":"guncon2"}' > "$ga/settings"
	# declared wire indices: 37 trigger, 42 recalibrate (port 1)
	shots="--press 3000:4:42 --press 3004:12:37"
	frames="${PCSX2_GUN_FRAMES:-6000}"
	idle="$("$nat/run-native" "$ga" --frames "$frames" --screenshot "$work/gun.idle.tga" 2>/dev/null | digests)"
	shot="$("$nat/run-native" "$ga" --frames "$frames" $shots --screenshot "$work/gun.shot.tga" 2>/dev/null | digests)"
	boxshot="$("$nat/run-wbx" "$gst/core.wbx" "$ga" --frames "$frames" $shots 2>/dev/null | digests)"
	if [ -z "$idle" ] || [ -z "$shot" ]; then
		report "gun:aims" FAIL "a run produced no digests"
	elif [ "$idle" = "$shot" ]; then
		report "gun:aims" FAIL "the gun made no difference to the machine"
	elif [ "$shot" != "$boxshot" ]; then
		report "gun:aims" FAIL "native and sandbox disagree with the gun fired"
	elif cmp -s "$work/gun.idle.tga" "$work/gun.shot.tga"; then
		report "gun:aims" FAIL "the machine differed but the picture did not: the game never answered the shot"
	else
		report "gun:aims" PASS "$(basename "$gungame"): the shot reached the game and changed its screen, native == waterboxed"
	fi
fi

# ---- tier three: a disc ----------------------------------------------------
if [ -z "$disc" ]; then
	report "disc:boots" SKIP "no disc: put an image in tests/roms/"
	report "disc:equivalence" SKIP "would prove a game runs identically in the sandbox"
else
	dd_="$work/disc"
	mkdir -p "$dd_"
	cp "$bios" "$dd_/bios.bin"
	ln -s "$disc" "$dd_/$(basename "$disc")" 2>/dev/null || cp "$disc" "$dd_/"
	printf '{"disc":["%s"]}' "$(basename "$disc")" > "$dd_/slots"
	# fast boot: the bios animation is a minute of emulated time this gate does
	# not need to watch, and booting the disc's own program is the point.
	printf '{"fast_boot":true,"verbose":true}' > "$dd_/settings"

	# PCSX2 says what it loaded on the same stream as the digests, so the run
	# is kept whole and read twice.
	if ! "$nat/run-native" "$dd_" --frames 200 > "$work/disc.out" 2>"$work/disc.err"; then
		report "disc:boots" FAIL "native runner error: $(head -1 "$work/disc.err")"
	elif ! grep -q "ELF Loading: cdrom0" "$work/disc.out"; then
		report "disc:boots" FAIL "the disc's own program never loaded"
	else
		report "disc:boots" PASS "$(sed -n 's/.*ELF Loading: \(cdrom0[^,]*\), Game CRC = \([0-9A-F]*\).*/\1, CRC \2/p' "$work/disc.out" | head -1)"
	fi
	digests < "$work/disc.out" > "$work/disc.nat"

	if ! "$nat/run-wbx" "$gst/core.wbx" "$dd_" --frames 200 2>/dev/null | digests > "$work/disc.box"; then
		report "disc:equivalence" FAIL "waterbox runner error"
	elif cmp -s "$work/disc.nat" "$work/disc.box"; then
		report "disc:equivalence" PASS "200 frames of $(basename "$disc"), native == waterboxed"
	else
		report "disc:equivalence" FAIL "$(diff "$work/disc.nat" "$work/disc.box" | tr '\n' ' ' | head -c 120)"
	fi
fi

# ---- a game on several discs (chimera issue #286) --------------------------
# The Disc slot takes up to eight discs. After the slots' wire (188) come the
# console's own controls: 188 Previous Disc, 189 Next Disc, 190 Disc Swap -
# the tray, open while held and closing on the selected disc, or on the next
# one when the selector was not moved. The tray opened at frame 300 and
# closed at 360 on the second disc must change the run, the same natively
# and in the sandbox, and a state saved and loaded around every frame must
# change nothing. The second disc is PCSX2_SECOND_DISC, or the first under
# another name (a project names two files). A second "disc" that is no disc
# at all must leave the tray empty, which is another run again: the file the
# selector names is the one opened. 1200 frames, because PCSX2's own change
# of disc keeps the tray reporting open for a second and then spends three
# detecting the disc: at frame 600 nothing had read the second one yet.
if [ -z "$disc" ] || [ -z "$bios" ]; then
	report "discs:swap" SKIP "needs a disc and a bios: would prove the tray and the selector reach the drive"
else
	second="${PCSX2_SECOND_DISC:-$disc}"
	ds="$work/discs"
	mkdir -p "$ds"
	cp "$bios" "$ds/bios.bin"
	ln -s "$disc" "$ds/first.${disc##*.}" 2>/dev/null || cp "$disc" "$ds/first.${disc##*.}"
	ln -s "$second" "$ds/second.${second##*.}" 2>/dev/null || cp "$second" "$ds/second.${second##*.}"
	printf '{"disc":["first.%s","second.%s"]}' "${disc##*.}" "${second##*.}" > "$ds/slots"
	printf '{"fast_boot":true}' > "$ds/settings"
	swap="--press 300:60:190"
	none="$("$nat/run-native" "$ds" --frames 1200 2>/dev/null | digests)"
	nswap="$("$nat/run-native" "$ds" --frames 1200 $swap 2>/dev/null | digests)"
	bswap="$("$nat/run-wbx" "$gst/core.wbx" "$ds" --frames 1200 $swap 2>/dev/null | digests)"
	rswap="$("$nat/run-wbx" "$gst/core.wbx" "$ds" --frames 1200 $swap --rerecord 2>/dev/null | digests)"
	dn="$work/discs-none"
	mkdir -p "$dn"
	cp "$ds/bios.bin" "$ds/slots" "$ds/settings" "$dn/"
	ln -s "$disc" "$dn/first.${disc##*.}" 2>/dev/null || cp "$disc" "$dn/first.${disc##*.}"
	printf 'not a disc' > "$dn/second.${second##*.}"
	bbad="$("$nat/run-wbx" "$gst/core.wbx" "$dn" --frames 1200 $swap 2>/dev/null | digests)"
	if [ -z "$none" ] || [ -z "$nswap" ]; then
		report "discs:swap" FAIL "a run produced no digests"
	elif [ "$none" = "$nswap" ]; then
		report "discs:swap" FAIL "the tray opened and closed and the machine did not notice"
	elif [ "$nswap" != "$bswap" ]; then
		report "discs:swap" FAIL "native and sandbox differ with a disc change"
	elif [ "$bswap" != "$rswap" ]; then
		report "discs:swap" FAIL "a state around every frame changed a run with a disc change"
	elif [ -z "$bbad" ] || [ "$bbad" = "$bswap" ]; then
		report "discs:swap" FAIL "closing on a file that is no disc was the same as closing on the disc"
	else
		report "discs:swap" PASS "Disc Swap held for 60 frames, closing on $(basename "$second"), changes the run, native == sandbox == a state around every frame; a second disc that is no disc leaves the tray empty"
	fi
fi

# ---- texture filtering and FXAA: the picture, and only the picture ---------
# textureFiltering and fxaa (chimera issue #122), internalResolution (#170)
# and dithering (#283, its 'off' and 'force32'; 'scaled' only differs from
# the default above 1x) are declared as settings that
# change what PCSX2's OpenGL renderer draws and nothing whatever else in the
# frames a disc here runs. This is where the claim is made good: the same disc,
# the same frames, on the GPU bridge, at the default and at the other value -
# all five memory domains, the audio and the lag count must come back byte for
# byte identical, and the whole-run picture hash must NOT. A setting that was
# quietly ignored passes the first half perfectly, so the second half insists
# the renderer really did draw something else (watched red with the two
# assignments in cinterface.cpp removed: every run drew the baseline).
#
# It wants a DISC, named by PCSX2_GFX_DISC, because the bios alone draws
# nothing a filter can touch, and it wants enough frames to reach a textured
# scene: on Maximo the filter first shows at 2400 (PCSX2_GFX_FRAMES). Without
# the disc it SKIPs, which is what CI does; docs/PLAN.md records what it said
# on the machine that had one (docs/gates.md, A). What it does NOT stand in for
# (E): a game that reads its picture back, where the filter IS the machine -
# no disc here did in the frames run, and the declaration says so.
gfxdisc="${PCSX2_GFX_DISC:-}"
if [ -z "$gfxdisc" ] || [ ! -f "$gfxdisc" ]; then
	report "gpu:picture" SKIP "set PCSX2_GFX_DISC to a disc: would prove textureFiltering, fxaa, internalResolution and dithering change the picture and nothing else"
elif [ -z "$bios" ]; then
	report "gpu:picture" SKIP "needs a bios as well as PCSX2_GFX_DISC"
else
	gp="$work/gpu-picture"
	mkdir -p "$gp"
	cp "$bios" "$gp/bios.bin"
	ln -s "$gfxdisc" "$gp/$(basename "$gfxdisc")" 2>/dev/null || cp "$gfxdisc" "$gp/"
	printf '{"disc":["%s"]}' "$(basename "$gfxdisc")" > "$gp/slots"
	gfxFrames=${PCSX2_GFX_FRAMES:-2400}
	# <name> <settings json>: prints the whole-run picture hash, leaves the
	# machine (everything but the picture) in $work/gp.<name>.machine
	gpRun() {
		printf '%s' "$2" > "$gp/settings"
		CHIMERA_GPU=1 "$nat/run-wbx" "$gst/core.wbx" "$gp" --frames "$gfxFrames" \
			2>"$work/gp.$1.err" > "$work/gp.$1.txt"
		grep -E '^(frames|vsync|audioHash|lagFrames|domain\[)' "$work/gp.$1.txt" > "$work/gp.$1.machine"
		sed -n 's/^videoHash=//p' "$work/gp.$1.txt"
	}
	gpBase="$(gpRun base '{"renderer":"opengl-hw"}')"
	if grep -q '^gpu bridge: no context' "$work/gp.base.err"; then
		report "gpu:picture" SKIP "this machine gives the bridge no GL context"
	elif ! grep -q '^gpu bridge:' "$work/gp.base.err"; then
		report "gpu:picture" SKIP "run-wbx was built without the bridge's host half"
	elif [ -z "$gpBase" ] || ! grep -q "^frames=$gfxFrames\$" "$work/gp.base.txt"; then
		report "gpu:picture" FAIL "the baseline run did not complete $gfxFrames frames: $(grep -v '^\s*$' "$work/gp.base.err" | tail -1 | cut -c1-100)"
	else
		gpBad=""
		for v in 'nearest {"renderer":"opengl-hw","textureFiltering":"nearest"}' 'fxaa {"renderer":"opengl-hw","fxaa":true}' \
			'upscale {"renderer":"opengl-hw","internalResolution":"2x"}' \
			'dithoff {"renderer":"opengl-hw","dithering":"off"}' 'force32 {"renderer":"opengl-hw","dithering":"force32"}'; do
			name="${v%% *}"
			hash="$(gpRun "$name" "${v#* }")"
			cmp -s "$work/gp.base.machine" "$work/gp.$name.machine" \
				|| gpBad="$gpBad $name changed the machine:$(diff "$work/gp.base.machine" "$work/gp.$name.machine" | tr '\n' ' ' | head -c 80);"
			[ -n "$hash" ] && [ "$hash" != "$gpBase" ] \
				|| gpBad="$gpBad $name drew the same picture as the default over $gfxFrames frames;"
		done
		if [ -z "$gpBad" ]; then
			report "gpu:picture" PASS "$gfxFrames frames of $(basename "$gfxdisc"): one machine, six pictures (default, nearest, fxaa, 2x internal resolution, dithering off, dithering force32)"
		else
			report "gpu:picture" FAIL "$(printf '%s' "$gpBad" | head -c 200)"
		fi

		# The same three settings under the Vulkan renderer (chimera issue 248),
		# held to the same two things - and to the machine OpenGL ran.
		vpBase="$(gpRun vkbase '{"renderer":"vulkan-hw"}')"
		if grep -q 'error.no_vulkan_bridge' "$work/gp.vkbase.txt" "$work/gp.vkbase.err"; then
			report "vk:settings" SKIP "this computer handed the core no Vulkan"
		elif [ -z "$vpBase" ] || ! grep -q "^frames=$gfxFrames\$" "$work/gp.vkbase.txt"; then
			report "vk:settings" FAIL "the baseline run did not complete $gfxFrames frames: $(grep -v '^\s*$' "$work/gp.vkbase.err" | tail -1 | cut -c1-100)"
		else
			vpBad=""
			cmp -s "$work/gp.base.machine" "$work/gp.vkbase.machine" || vpBad="$vpBad Vulkan ran another machine than OpenGL;"
			for v in 'vknearest {"renderer":"vulkan-hw","textureFiltering":"nearest"}' 'vkfxaa {"renderer":"vulkan-hw","fxaa":true}' \
				'vkupscale {"renderer":"vulkan-hw","internalResolution":"2x"}'; do
				name="${v%% *}"
				hash="$(gpRun "$name" "${v#* }")"
				cmp -s "$work/gp.vkbase.machine" "$work/gp.$name.machine" \
					|| vpBad="$vpBad $name changed the machine:$(diff "$work/gp.vkbase.machine" "$work/gp.$name.machine" | tr '\n' ' ' | head -c 80);"
				[ -n "$hash" ] && [ "$hash" != "$vpBase" ] \
					|| vpBad="$vpBad $name drew the same picture as the default over $gfxFrames frames;"
			done
			if [ -z "$vpBad" ]; then
				report "vk:settings" PASS "$gfxFrames frames of $(basename "$gfxdisc") with Vulkan: the machine OpenGL ran, and four pictures (default, nearest, fxaa, 2x internal resolution)"
			else
				report "vk:settings" FAIL "$(printf '%s' "$vpBad" | head -c 200)"
			fi
		fi
	fi
fi

arcade_legs "s246"  "system246"      "${PCSX2_S246_ROMS:-}"  "${PCSX2_S246_GAME:-}"  "${PCSX2_S246_MEDIA:-}"  "${PCSX2_S246_RAM:-64}"
arcade_legs "s256"  "system256"      "${PCSX2_S256_ROMS:-}"  "${PCSX2_S256_GAME:-}"  "${PCSX2_S256_MEDIA:-}"  "${PCSX2_S256_RAM:-0}"
arcade_legs "ss256" "system256super" "${PCSX2_SS256_ROMS:-}" "${PCSX2_SS256_GAME:-}" "${PCSX2_SS256_MEDIA:-}" "${PCSX2_SS256_RAM:-0}"

# ---- what a project PLUGS IN decides what a movie has columns for ----------
# This package declares the union of every device its eight slots can hold - a
# DualShock 2 everywhere, and on the two physical ports a guitar, a Jogcon, a
# Negcon and a Pop'n controller as well - because a declaration is static and
# cannot know what a project chose. The core answers IsButtonActive and
# IsAxisActive once, after Init, and the engine builds the entry from what the
# machine HAS. A default PlayStation 2 is seventeen buttons and four axes, not
# a hundred and seventy-six and forty.
#
# Every shape below is the DEVICE's own Inputs enum (SIO/Pad/Pad*.h), which is
# the same place the wire is translated into: a guitar is a strum bar, five
# frets, a whammy and a tilt; a Jogcon is a pad without its sticks and with a
# dial; a Negcon has one shoulder each side and a twist; a Pop'n controller is
# nine buttons and no analog at all.
# CHIMERA_ROOT, or a checkout where one actually is. The default used to be
# $root/../../.., which on every layout this repository is cloned into is some
# ancestor with no Chimera in it - /home, on the machine this was written on -
# so the leg SKIPped everywhere and had never once run. That is exactly how
# quickerNES's leg of the same name came to be sitting on a real defect
# (docs/gates.md, A).
chimera_root="${CHIMERA_ROOT:-}"
[ -n "$chimera_root" ] || for c in "$root/chimera-checkout" "$root/../../chimera" "$root/../chimera" "$HOME/chimera"; do
	[ -x "$c/build/meson-linux/chimera-run" ] && { chimera_root="$c"; break; }
done
crun="$chimera_root/build/meson-linux/chimera-run"
cpkg="$chimera_root/build/Cores/pcsx2.chimeraCore"
if [ -z "$chimera_root" ] || [ ! -x "$crun" ] || [ ! -f "$cpkg" ] || [ -z "$bios" ] || [ ! -f "$padexe" ]; then
	report "ports:columns" SKIP "needs chimera-run, a built pcsx2.chimeraCore, a bios and tests/own/chimera-padtest.elf (set CHIMERA_ROOT; looked in $root/chimera-checkout, $root/../../chimera, $HOME/chimera)"
else
	printf '[Input]\nLogKey:#\n' > "$work/none.txt"
	wrong=""
	check() { # <settings> <expected entry> <what it means>
		got="$(crun_game "$cpkg" "$padexe" "$work/none.txt" --settings "$1" \
			--frames 1 --record "$work/shape.txt" --firmware "bios.bin=$bios" \
			>/dev/null 2>&1 && head -1 "$work/shape.txt")"
		[ "$got" = "$2" ] || wrong="$wrong; $3 gave [${got:-nothing}] want [$2]"
	}
	check '{}' \
		'|.|    0,    0,    0,    0,.................|' "a DualShock 2: two sticks, seventeen buttons, slot 1 eject"
	check '{"port1":"guitar"}' \
		'|.|    0,    0,.........|' "a guitar: a whammy, a tilt, a strum bar and five frets, slot 1 eject"
	check '{"port1":"jogcon"}' \
		'|.|    0,..............|' "a Jogcon: a dial where the sticks were, slot 1 eject"
	check '{"port1":"negcon"}' \
		'|.|    0,...........|' "a Negcon: a twist, and one shoulder each side, slot 1 eject"
	check '{"port1":"popn"}' \
		'|.|...........|' "a Pop'n controller: nine buttons and no analog, slot 1 eject"
	check '{"port1":"guncon2"}' \
		'|.|    0,    0,............|' "a GunCon 2: where it is pointing, and twelve buttons, slot 1 eject"
	check '{"port1":"none"}' \
		'|.|' "no pad plugged in, slot 1 eject only"
	check '{"port1":"none","memcard1":false}' \
		'||' "nothing plugged in anywhere"
	check '{"port1":"none","memcard1":true,"memcard2":true}' \
		'|......|' "both memory card slots enabled (two cards in pool: eject and prev/next per slot)"
	if [ -z "$wrong" ]; then
		report "ports:columns" PASS "a movie carries the controls the machine has, and no others"
	else
		report "ports:columns" FAIL "${wrong#; }"
	fi
fi

# A patch from PCSX2's patch collection, turned on by its own setting, reaches
# the game's memory, and a widescreen patch tells Chimera the picture is 16:9
# (chimera#371). The game is Black (Europe), SLES-53886, the user's own disc,
# named by PCSX2_BLACK_DISC and read where it is. Its "Widescreen 16:9" patch
# writes 00000001 at 003BE8BC and 3FE38E39 at 004CAD54, where the game has
# 00000000 and 3FAAAAAB; after 300 frames through chimera-run, with the
# setting on, the words are the patch's and the run reports aspect=17778:10000.
# With it off they are the game's and no aspect is reported. NEGATIVE
# CONTROL, 2026-10-25: with the table answering nothing for any name, the run
# with the setting on gave the game's words and no aspect too.
black="${PCSX2_BLACK_DISC:-}"
if [ -z "$black" ] || [ ! -f "$black" ] || [ -z "$chimera_root" ] || [ ! -x "$crun" ] || [ ! -f "$cpkg" ] || [ -z "$bios" ] || [ "$open_bios" = 1 ]; then
	report "pnach:widescreen" SKIP "needs Black (Europe) named by PCSX2_BLACK_DISC, a retail bios, chimera-run and the installed package: would prove a patch turned on by its setting reaches memory and makes the picture 16:9"
else
	ws="$work/pnach-widescreen"
	mkdir -p "$ws"
	printf '[Input]\nLogKey:#\n' > "$ws/none.txt"
	words() { # <ee ram dump> -> "word@003BE8BC word@004CAD54"
		python3 -c 'import struct,sys; d=open(sys.argv[1],"rb").read(); print("%08x %08x" % (struct.unpack_from("<I",d,0x3BE8BC)[0], struct.unpack_from("<I",d,0x4CAD54)[0]))' "$1" 2>/dev/null
	}
	for t in off on; do
		st='{}'
		[ "$t" = on ] && st='{"patch:Widescreen 16:9":true}'
		crun_game "$cpkg" "$black" "$ws/none.txt" --record "$ws/rec-$t.txt" --frames 300 --settings "$st" \
			--firmware "bios.bin=$bios" --dump "EE RAM=$ws/ee-$t.bin" --meta "$ws/meta-$t.txt" > "$ws/run-$t.log" 2>&1
	done
	w_off="$(words "$ws/ee-off.bin")"; w_on="$(words "$ws/ee-on.bin")"
	a_off="$(sed -n 's/^aspect=//p' "$ws/meta-off.txt" 2>/dev/null)"; a_on="$(sed -n 's/^aspect=//p' "$ws/meta-on.txt" 2>/dev/null)"
	if [ "$w_off" = "00000000 3faaaaab" ] && [ "$w_on" = "00000001 3fe38e39" ] && [ -z "$a_off" ] && [ "$a_on" = "17778:10000" ]; then
		report "pnach:widescreen" PASS "Black's widescreen patch is in memory with its setting on ($w_on, aspect 16:9) and not with it off ($w_off)"
	else
		report "pnach:widescreen" FAIL "off: [$w_off] aspect [$a_off]; on: [$w_on] aspect [$a_on] (see $ws)"
	fi
fi

# ---- the GPU bridge, through this core's OWN runner ------------------------
#
# run-wbx carries the host half of the GPU bridge (waterbox/gl-host.c) when it
# is built with -Dgl_bridge=true, and hands it to core.wbx under CHIMERA_GPU=1;
# the renderer draws through it when the project says "opengl-hw". Nothing in
# this script ever ran that dispatcher before this leg: the one leg that drives
# a GPU (gl:rebuild-at-zero, below) goes through chimera-run and the ENGINE's
# host half. So a case missing from gl-host.c was invisible here -
# GL_OP_CONTEXT_ID (chimera issue #43) had none for as long as the opcode
# existed, the default arm answered 0, which is the contract's "cannot tell",
# and ChimeraCheckGLContext kept a dead session's object names, once per
# frame, in the runner whose purpose is to stand in for the frontend
# (~/chimera/docs/gates.md, mode C).
#
# This leg runs chimera-padtest through run-wbx with the bridge up and holds the
# dispatcher to having answered every opcode the guest sent. It does NOT
# compare pictures: this runner has no native GL flavour to compare against
# (run-native draws with the softpipe), and llvmpipe is not a driver. What it
# SKIPs for it names - a run-wbx built without the host half, a machine with no
# GL context, a core.wbx built without the guest wrappers.
gb="$work/gpu-bridge"
if [ -z "$bios" ] || [ ! -f "$padelf" ]; then
	report "gpu:bridge" SKIP "needs a bios and tests/own/chimera-padtest.iso"
else
	mkdir -p "$gb"
	cp "$bios" "$gb/bios.bin"
	cp "$padelf" "$gb/chimera-padtest.iso"
	printf '{"disc":["chimera-padtest.iso"]}' > "$gb/slots"
	printf '{"renderer":"opengl-hw"}' > "$gb/settings"
	CHIMERA_GPU=1 "$nat/run-wbx" "$gst/core.wbx" "$gb" --frames 60 2>"$work/gbridge.err" | digests > "$work/gbridge.txt"
	if ! grep -q '^gpu bridge:' "$work/gbridge.err"; then
		report "gpu:bridge" SKIP "run-wbx was built without the bridge's host half (meson configure -Dgl_bridge=true)"
	elif grep -q '^gpu bridge: no context' "$work/gbridge.err"; then
		report "gpu:bridge" SKIP "this machine gives the bridge no GL context: $(grep -m1 '^gpu bridge: no context' "$work/gbridge.err" | cut -c1-80)"
	elif grep -q 'could not register the callback' "$work/gbridge.err"; then
		report "gpu:bridge" SKIP "core.wbx has no SetGpuBridge - built without a guest Mesa, so without the GL renderer"
	elif grep -q 'offered and refused' "$work/gbridge.err"; then
		report "gpu:bridge" FAIL "the core refused the bridge run-wbx offered: $(grep -m1 'offered and refused' "$work/gbridge.err")"
	elif ! bridge_answered "$work/gbridge.err"; then
		report "gpu:bridge" FAIL "$bridge_gap"
	elif ! grep -q '^frames=60$' "$work/gbridge.txt"; then
		report "gpu:bridge" FAIL "the run did not complete 60 frames: $(grep -v '^\s*$' "$work/gbridge.err" | tail -1 | cut -c1-100)"
	else
		report "gpu:bridge" PASS "60 frames of chimera-padtest on $(grep -m1 '^gpu bridge: [0-9]' "$work/gbridge.err" | sed 's/gpu bridge: //' | cut -c1-50), every opcode the guest sent had a case"
	fi
fi

# ---- the hardware renderer on Vulkan (chimera issue 248) --------------------
#
# The Renderer setting's "vulkan-hw": PCSX2's Vulkan renderer, through
# miniBox's Vulkan bridge. The runner hands both bridges over, as the frontend
# does, and the core uses the one the setting names. It needs a Vulkan driver
# on this computer - one that draws on the processor will do (Mesa's lavapipe)
# - and says SKIP without one.
#
# What these do NOT stand in for: chimera-padtest is not a game and lavapipe is not
# a graphics card. What a game drew on a GTX 1060 is in docs/PLAN.md.
vk_legs="vk:bridge vk:machine vk:picture vk:rerecord vk:readback"
readbackiso="$root/tests/own/chimera-readbacktest.iso"
if [ -z "$bios" ] || [ ! -f "$padelf" ]; then
	for leg in $vk_legs; do report "$leg" SKIP "needs a bios and tests/own/chimera-padtest.iso"; done
else
	vkw="$work/vulkan"
	mkdir -p "$vkw"
	cp "$bios" "$vkw/bios.bin"
	cp "$padelf" "$vkw/chimera-padtest.iso"
	printf '{"disc":["chimera-padtest.iso"]}' > "$vkw/slots"
	# <name> <renderer> <run-wbx options...>: the run's output in $work/vk.<name>.txt and .err
	vkrun() {
		vkname="$1"; printf '{"renderer":"%s"}' "$2" > "$vkw/settings"; shift 2
		CHIMERA_GPU=1 "$nat/run-wbx" "$gst/core.wbx" "$vkw" "$@" > "$work/vk.$vkname.txt" 2> "$work/vk.$vkname.err"
	}
	vkmachine() { grep -E '^(frames|vsync|audioHash|lagFrames|domain\[)' "$1"; }
	vkrun v300 vulkan-hw --frames 300 --screenshot "$work/vk.300.tga"
	# the runner names the device the core made, when it made one
	vk_card="$(grep -o 'vulkan bridge: .*(Vulkan [^)]*)' "$work/vk.v300.err" | head -1 | cut -c16-)"
	if ! grep -q '^gpu bridge:' "$work/vk.v300.err"; then
		for leg in $vk_legs; do
			report "$leg" SKIP "run-wbx was built without the bridges' host half (meson configure -Dgl_bridge=true)"
		done
	elif grep -q 'error.no_vulkan_bridge' "$work/vk.v300.txt" "$work/vk.v300.err"; then
		for leg in $vk_legs; do
			report "$leg" SKIP "this computer handed the core no Vulkan: $(grep -h -m1 '^vulkan bridge:' "$work/vk.v300.err" | cut -c1-120)"
		done
	else
		refused="$(grep -c 'calls were refused' "$work/vk.v300.err")"
		if [ -n "$vk_card" ] && [ "$refused" -eq 0 ] && grep -q '^frames=300$' "$work/vk.v300.txt"; then
			report "vk:bridge" PASS "300 frames of chimera-padtest on a Vulkan device ($vk_card), and no command the renderer sent was refused"
		else
			report "vk:bridge" FAIL "device [${vk_card:-none made}], runs with refused commands: $refused, $(grep -v '^\s*$' "$work/vk.v300.err" | tail -1 | cut -c1-100)"
		fi

		# The renderer is not the machine: memory, sound and lag are the
		# software renderer's.
		vkrun sw software --frames 300
		if [ -n "$(vkmachine "$work/vk.sw.txt")" ] && [ "$(vkmachine "$work/vk.sw.txt")" = "$(vkmachine "$work/vk.v300.txt")" ]; then
			report "vk:machine" PASS "300 frames drawn with Vulkan: the five memory domains, the sound and the lag count are the software renderer's"
		else
			report "vk:machine" FAIL "$(diff <(vkmachine "$work/vk.sw.txt") <(vkmachine "$work/vk.v300.txt") | head -4 | tr '\n' ' ')"
		fi

		# The picture itself, against OpenGL's on the same computer: the same
		# but for pixels the two do not round alike. Frame 300 is the test
		# program's screen; frame 40 is before it has drawn it, and is told
		# apart from it.
		vkrun g300 opengl-hw --frames 300 --screenshot "$work/gl.300.tga"
		vkrun v40 vulkan-hw --frames 40 --screenshot "$work/vk.40.tga"
		same="$(python3 "$here/tests/check-same-picture.py" "$work/gl.300.tga" "$work/vk.300.tga" 2>&1)"; same_rc=$?
		other="$(python3 "$here/tests/check-same-picture.py" "$work/gl.300.tga" "$work/vk.40.tga" 2>&1)"; other_rc=$?
		if [ "$same_rc" = 0 ] && [ "$other_rc" = 1 ]; then
			report "vk:picture" PASS "Vulkan draws what OpenGL draws at frame 300: ${same%% (*}; another frame is told apart (${other%% (*})"
		else
			report "vk:picture" FAIL "against OpenGL at frame 300: $(head -1 <<< "$same"); another frame, which must differ: $(head -1 <<< "$other")"
		fi

		# A state saved and loaded around every frame: every load is a new
		# Vulkan device, and the renderer lets go of the old one without a
		# word to it. (Closing the device used to ask the old one for its
		# pipeline cache, get no answer, and allocate a size nobody had set.)
		vkrun rr vulkan-hw --frames 300 --rerecord
		if [ -n "$(digests < "$work/vk.v300.txt")" ] && [ "$(digests < "$work/vk.v300.txt")" = "$(digests < "$work/vk.rr.txt")" ] \
			&& ! grep -q 'calls were refused' "$work/vk.rr.err"; then
			report "vk:rerecord" PASS "300 frames with a state saved and loaded around every one - a new Vulkan device each time - and the straight run, picture included; no command refused"
		else
			report "vk:rerecord" FAIL "$(diff <(digests < "$work/vk.v300.txt") <(digests < "$work/vk.rr.txt") | head -4 | tr '\n' ' ') $(grep -m1 'calls were refused' "$work/vk.rr.err") $(grep -m1 'the guest died' "$work/vk.rr.err")"
		fi

		# A game that reads back what it drew (chimera issue 560). The texture
		# cache reads through download textures of its own, and both rebuilds
		# after a load keep the texture cache while the device under it is
		# replaced; kept, those were the old device's, and the next readback
		# went to the old device's memory. chimera-readbacktest reads
		# a square back every frame. With a state saved and loaded around
		# every frame, a readback through the old device's texture is a
		# command the bridge refuses (over 200 in 120 frames before the fix).
		if [ ! -f "$readbackiso" ]; then
			report "vk:readback" SKIP "tests/own/chimera-readbacktest.iso is missing"
		else
			cp "$readbackiso" "$vkw/chimera-readbacktest.iso"
			printf '{"disc":["chimera-readbacktest.iso"]}' > "$vkw/slots"
			vkrun rbs vulkan-hw --frames 120
			vkrun rbr vulkan-hw --frames 120 --rerecord
			printf '{"disc":["chimera-padtest.iso"]}' > "$vkw/slots"
			if grep -q '^frames=120$' "$work/vk.rbr.txt" && [ "$(digests < "$work/vk.rbs.txt")" = "$(digests < "$work/vk.rbr.txt")" ] \
				&& ! grep -q 'calls were refused' "$work/vk.rbs.err" "$work/vk.rbr.err"; then
				report "vk:readback" PASS "120 frames of a program that reads back what it drew, a state saved and loaded around every one: every readback on the new device, no command refused, and the straight run"
			else
				report "vk:readback" FAIL "$(grep -h -m1 'calls were refused' "$work/vk.rbs.err" "$work/vk.rbr.err") $(diff <(digests < "$work/vk.rbs.txt") <(digests < "$work/vk.rbr.txt") | head -4 | tr '\n' ' ') $(grep -h -m1 'the guest died' "$work/vk.rbr.err")"
			fi
		fi
	fi
fi

# ---- every restore rebuilds, the frame-0 anchor included (chimera issue 126)
#
# On the GPU bridge, the renderer's objects live in the driver and a savestate
# carries only their NAMES. So the engine mints a fresh context id on every
# state load and this core rebuilds its GS device when the id it stored beside
# those objects no longer matches (cinterface.cpp, ChimeraCheckGLContext).
#
# There was one state that slipped through: the greenzone's frame-0 anchor,
# taken right after Init and before the first frame advance, which is the only
# moment at which a GS device exists and the stored id is still its initial
# zero. Loading it read that zero as "nothing to rebuild", the device kept the
# objects the frames after the anchor had left behind, and the picture was
# corrupt for the rest of the run - reported on Maximo: Ghosts to Glory, where
# playing the movie from frame 0 or 1 is corrupt and from frame 2 is clean,
# because TAStudio loads the state BEFORE the frame it is going for.
#
# What it measures: how many calls cross the bridge on the frame right after a
# restore. Rebuilding the device is thousands (4542 here); an ordinary frame of
# this program is one or two, so 500 is a wide margin rather than a tuned
# threshold. Restoring frame 0 and restoring frame 2 must both rebuild - it is
# the DIFFERENCE between them that was the bug, so both are asserted.
#
# WHAT THIS DOES NOT STAND IN FOR (docs/gates.md, E): chimera-padtest is not a
# game, llvmpipe is not a driver, and this leg proves the rebuild RUNS, not
# that a real game's picture is right on real hardware. The screenshot in the
# issue is the only evidence of the latter, and it is a user's.
if [ -z "$chimera_root" ] || [ ! -x "$crun" ] || [ ! -f "$cpkg" ] || [ -z "$bios" ] || [ ! -f "$padelf" ]; then
	report "gl:rebuild-at-zero" SKIP "needs chimera-run, a built pcsx2.chimeraCore, a bios and tests/own/chimera-padtest.iso (set CHIMERA_ROOT)"
else
	gz="$work/glzero"
	mkdir -p "$gz"
	printf '[Input]\nLogKey:#\n' > "$gz/none.txt"
	# a movie of its own: --rewind-loop needs frames to rewind through
	crun_game "$cpkg" "$padelf" "$gz/none.txt" --settings '{"renderer":"opengl-hw"}' \
		--frames 40 --record "$gz/movie.txt" --firmware "bios.bin=$bios" \
		> "$gz/record.log" 2>&1
	# the GL calls in the frame that follows a restore to $1
	restore_calls() {
		CHIMERA_GL_TRACE=1 CHIMERA_GL_STATEAUDIT=1 crun_game "$cpkg" "$padelf" \
			"$gz/movie.txt" --settings '{"renderer":"opengl-hw"}' --frames 40 \
			--firmware "bios.bin=$bios" --gpu --greenzone 4096 --rewind-loop "$1",1 \
			> "$gz/rewind.$1.log" 2>&1
		awk '/ce-gl-audit\] restore/ { seen = 1; next }
		     seen && /^\[ce-gl\] frame/ { print $4; exit }' "$gz/rewind.$1.log"
	}
	if [ ! -s "$gz/movie.txt" ]; then
		report "gl:rebuild-at-zero" FAIL "could not record a movie to rewind through (see $gz/record.log)"
	else
		zero="$(restore_calls 0)"
		two="$(restore_calls 2)"
		if grep -q "^chimera gl: no context" "$gz/rewind.0.log"; then
			report "gl:rebuild-at-zero" SKIP "this build or this machine gives the bridge no GL context: $(sed -n 's/^chimera gl: no context //p' "$gz/rewind.0.log" | head -1)"
		elif [ -z "$zero" ] || [ -z "$two" ]; then
			report "gl:rebuild-at-zero" FAIL "no restore was traced (see $gz/rewind.0.log and $gz/rewind.2.log)"
		elif [ "$zero" -lt 500 ]; then
			report "gl:rebuild-at-zero" FAIL "restoring the frame-0 anchor made $zero GL calls on the next frame, against $two restoring frame 2: the device was not rebuilt"
		elif [ "$two" -lt 500 ]; then
			report "gl:rebuild-at-zero" FAIL "restoring frame 2 made only $two GL calls on the next frame: the device was not rebuilt"
		else
			report "gl:rebuild-at-zero" PASS "a restore rebuilds the GS device wherever it lands - $zero calls after frame 0, $two after frame 2"
		fi

		# --- a frame read back AFTER going back to the start (chimera issue #217) ---
		# The leg above draws nothing after its restore: chimera-run reads a frame
		# back only when asked, and it was not asked. That is how this stayed
		# hidden. The memory a GL frame is read back into was taken on first use,
		# and loading a state made before that - the frame-0 anchor - unmapped it
		# while the core's pointer, which is invisible, went on pointing at it. The
		# next read-back was the driver writing into nothing, in host code: the
		# process died, in Chimera as here. So: every frame read back, back to the
		# start, every frame read back again. Run against the build before the
		# fix, this is "Segmentation fault", exit 139.
		if grep -q "^chimera gl: no context" "$gz/rewind.0.log"; then
			report "gl:readback-after-zero" SKIP "this build or this machine gives the bridge no GL context"
		else
			crun_game "$cpkg" "$padelf" "$gz/movie.txt" --settings '{"renderer":"opengl-hw"}' --frames 40 \
				--firmware "bios.bin=$bios" --gpu --greenzone 4096 --render-every-frame --rewind-loop 0,1 \
				> "$gz/readback.log" 2>&1
			rc=$?
			if [ "$rc" != 0 ] || ! grep -q '^frames=40' "$gz/readback.log"; then
				report "gl:readback-after-zero" FAIL "reading a frame back after returning to frame 0 ended the run (exit $rc): $(grep -v '^\[ce-gl\]' "$gz/readback.log" | tail -1 | cut -c1-100)"
			else
				report "gl:readback-after-zero" PASS "every frame read back, back to frame 0, every frame read back again: the read-back memory is still there"
			fi
		fi

		# --- the frames after a load are the pictures they were (chimera issue 190) ---
		# Under the OpenGL renderer a render target is a texture on the card, and
		# so are the fields the deinterlacer weaves a picture from. A state held
		# none of it, a load rebuilt the device from the GS's own memory, and on
		# a GTX 1060 the first frame after a load was an empty one and the three
		# after it were off in one pixel in fifteen. The core copies those
		# textures into its own memory when the engine says a state is about to
		# be taken (the StateSaving export) and gives them back to the same
		# targets after a load (waterbox/gs-shadow.cpp, patch 0026).
		#
		# What it measures, with chimera-run --settle-probe: six frames are
		# remembered as first drawn, the machine is put back on the frame before
		# them - a state on every frame, so the load lands exactly there - and
		# each is drawn again and compared. All six must come back exactly. And
		# the same run with CHIMERA_NO_STATE_SAVING=1, the engine leaving the
		# core untold, must NOT: that is the control, and it is how every frame
		# after a load used to be (wrong for four, through llvmpipe as on the
		# card - the deinterlacer needs four fields to forget).
		#
		# WHAT IT DOES NOT STAND IN FOR: chimera-padtest's picture moves only by its bar, and
		# llvmpipe is not a driver. The proof on a moving 3D scene, on a real
		# card, is in docs/PLAN.md - and so is what does not come back above the
		# machine's own resolution.
		#
		# The same is asked of the Vulkan renderer (vk:picture-after-load,
		# chimera issue 248): the same textures, fetched through a download
		# texture instead of glGetTextureSubImage, and given back to a device
		# that is a new one after every load.
		picture_after_load() { # <check's name> <renderer> <a folder of its own>
			palleg="$1"; palrenderer="$2"; pal="$3"
			mkdir -p "$pal"
			palrun() { # <movie> <log> <chimera-run arguments...>
				palmovie="$1"; pallog="$2"; shift 2
				CHIMERA_PICTURE_TRACE=1 crun_game "$cpkg" "$padelf" "$palmovie" --settings "{\"renderer\":\"$palrenderer\"}" \
					--frames 70 --firmware "bios.bin=$bios" "$@" > "$pallog" 2>&1 || true
			}
			exact() { grep -c ": 0.00% of pixels differ, 0.00% by more than 8 (largest 0)" "$1"; }
			# (on the card as well: a core asked for Vulkan and handed none refuses to start)
			palrun "$gz/none.txt" "$pal/record.log" --gpu --record "$pal/movie.txt"
			if [ ! -s "$pal/movie.txt" ] && grep -q "no Vulkan was handed over" "$pal/record.log"; then
				report "$palleg" SKIP "this chimera-run handed the core no Vulkan (no Vulkan driver on this computer, or a Chimera from before its Vulkan bridge)"
				return
			fi
			if [ ! -s "$pal/movie.txt" ]; then
				report "$palleg" FAIL "could not record a movie to go back through (see $pal/record.log)"
				return
			fi
			palprobe="--gpu --greenzone 4096 --greenzone-period 1 --greenzone-max-stride 1 --settle-probe 60,6"
			palrun "$pal/movie.txt" "$pal/told.log" $palprobe
			CHIMERA_NO_STATE_SAVING=1 palrun "$pal/movie.txt" "$pal/untold.log" $palprobe
			if grep -q "^usage: chimera-run" "$pal/told.log"; then
				report "$palleg" SKIP "this chimera-run has no --settle-probe (an older Chimera)"
			elif [ "$palrenderer" = vulkan-hw ] && grep -q "^chimera vk: no Vulkan on this machine" "$pal/told.log"; then
				report "$palleg" SKIP "this computer has no Vulkan: $(sed -n 's/^chimera vk: no Vulkan on this machine //p' "$pal/told.log" | head -1 | cut -c1-80)"
			elif [ "$palrenderer" = vulkan-hw ] && ! grep -q "^chimera vk: .*(Vulkan " "$pal/told.log"; then
				report "$palleg" SKIP "this chimera-run handed the core no Vulkan device (a Chimera from before its Vulkan bridge, or one too old for this core's list of commands): $(grep -m1 -i 'vulkan' "$pal/told.log" | cut -c1-100)"
			elif ! grep -q "pictrace: load, on frame 60:" "$pal/told.log" || ! grep -q "pictrace: load, on frame 60:" "$pal/untold.log"; then
				report "$palleg" FAIL "the load did not land on the frame before the ones compared, so nothing was measured (see $pal/told.log)"
			elif ! grep -q "^settle-probe: the picture is wrong up to drawn frame" "$pal/untold.log"; then
				report "$palleg" FAIL "the control drew every frame right with the core left untold: this program does not show the loss, or the engine told the core anyway (see $pal/untold.log)"
			elif [ "$(exact "$pal/told.log")" -ne 6 ]; then
				report "$palleg" FAIL "$(exact "$pal/told.log") of 6 frames after a load came back exactly: $(grep -m1 '^settle-probe: the picture is wrong' "$pal/told.log" || echo 'within the probe'"'"'s tolerance, not exact') (see $pal/told.log)"
			else
				report "$palleg" PASS "six frames drawn right after a load are bit for bit the pictures they were; with the core left untold, $(sed -n 's/^settle-probe: the picture is wrong up to drawn frame #\([0-9]*\).*/the first \1 are not/p' "$pal/untold.log")"
			fi
		}
		# --- a Turbo seek's states, on the card (Chimera's turbo states check) ---
		# A Turbo seek runs frames without asking for their pictures and stores
		# states on the way; each must be the bytes of a state stored after the
		# same frames drawn. chimera-run --check-turbo-states plays the movie
		# drawing every frame and drawing none, from the same load, and compares
		# the states at the frames given. Under Vulkan the picture is read back
		# on every frame for this (gs-device.cpp, ChimeraGSReadFrame); before,
		# about 170 KB of heap differed. The software renderer's is the frontend
		# test script's turbo-states.
		turbo_states_on_card() { # <check's name> <renderer> <a folder of its own>
			tsleg="$1"; tsrenderer="$2"; ts="$3"
			mkdir -p "$ts"
			crun_game "$cpkg" "$padelf" "$gz/none.txt" --settings "{\"renderer\":\"$tsrenderer\"}" \
				--firmware "bios.bin=$bios" --gpu --frames 300 --record "$ts/movie.txt" > "$ts/record.log" 2>&1
			if [ ! -s "$ts/movie.txt" ] && grep -q "no Vulkan was handed over" "$ts/record.log"; then
				report "$tsleg" SKIP "this chimera-run handed the core no Vulkan"
				return
			fi
			crun_game "$cpkg" "$padelf" "$ts/movie.txt" --settings "{\"renderer\":\"$tsrenderer\"}" \
				--firmware "bios.bin=$bios" --gpu --check-turbo-states 150,300 > "$ts/check.log" 2>&1
			tsrc=$?
			tssame="$(grep -c ': the same' "$ts/check.log")"
			if grep -q "^usage: chimera-run" "$ts/check.log"; then
				report "$tsleg" SKIP "this chimera-run has no --check-turbo-states (a Chimera older than 009340d4)"
			elif [ "$tsrc" = 0 ] && [ "$tssame" = 2 ]; then
				report "$tsleg" PASS "states stored at frames 150 and 300 of chimera-padtest are the same bytes drawn or not, as a Turbo seek runs them"
			else
				report "$tsleg" FAIL "$tssame of 2 the same (exit $tsrc): $(grep -m3 '^turbo-states  ' "$ts/check.log" | sed 's/^turbo-states *//' | paste -sd ';' - | cut -c1-160) (see $ts/check.log)"
			fi
		}
		if grep -q "^chimera gl: no context" "$gz/rewind.0.log"; then
			report "gl:picture-after-load" SKIP "this build or this machine gives the bridge no GL context"
			report "vk:picture-after-load" SKIP "this build or this machine gives the bridge no GL context, and chimera-run hands Vulkan over beside it"
			report "gl:turbo-states" SKIP "this build or this machine gives the bridge no GL context"
			report "vk:turbo-states" SKIP "this build or this machine gives the bridge no GL context, and chimera-run hands Vulkan over beside it"
		else
			picture_after_load "gl:picture-after-load" opengl-hw "$work/glafterload"
			picture_after_load "vk:picture-after-load" vulkan-hw "$work/vkafterload"
			turbo_states_on_card "gl:turbo-states" opengl-hw "$work/glturbo"
			turbo_states_on_card "vk:turbo-states" vulkan-hw "$work/vkturbo"
		fi
	fi
fi

echo
echo "$ok ok, $failed failed, $skipped skipped"
[ "$failed" -eq 0 ]
