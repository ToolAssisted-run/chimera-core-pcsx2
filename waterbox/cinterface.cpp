/* cinterface.cpp - a PlayStation 2 behind the chimera guest ABI.
 *
 * PCSX2 is an application, and the machine inside it is reached through
 * VMManager: a boot, a run loop, a shutdown, with a Host interface (host.cpp)
 * supplying everything a desktop would. What a frontend needs from a core is
 * narrower and stricter than what that run loop offers, and the difference is
 * this file:
 *
 *   ONE FRAME AT A TIME. VMManager::Execute() runs until something stops it,
 *   which on a desktop is the user. PCSX2 already has the primitive a movie
 *   needs - frame advance - so a Chimera frame is: arm frame advance for one
 *   frame, execute, and come back when the vsync boundary pauses the machine.
 *   The exit is PCSX2's own (Counters.cpp asks whether execution was
 *   interrupted at every vsync), not a hook this core added.
 *
 *   THE PICTURE, from memory. The software renderer draws into the emulated
 *   console's video memory and then hands the result to a graphics device;
 *   here that device is made of memory (waterbox/gs-device.cpp), so the
 *   finished frame is simply there to be read after every vsync.
 *
 *   THE SOUND, per frame. SPU2 mixes into a ring buffer that a device thread
 *   normally drains whenever it likes. Here the frame drains it
 *   (waterbox/audio-stream.cpp), so a frame's samples belong to that frame.
 *
 *   THE CPUS ARE A SETTING. The EE, the IOP and both vector units run on
 *   PCSX2's recompilers or its interpreters (cpu_core); the software
 *   rasteriser takes its C++ path either way. On aarch64 there are no
 *   recompilers - upstream has none for arm64 - so that package interprets
 *   and refuses a project that asks for them (CpuCoreSetting).
 *
 * This file compiles IDENTICALLY for the guest (miniBox emulibc) and for the
 * native reference build (native-shim/emulibc.h), which is what makes the
 * equivalence gate a real proof.
 */
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <strings.h>
#include <string>
#include <string_view>
#include <vector>

#include <emulibc.h>
/* A game's patch settings travel in the settings file beside the package's
 * (chimera#371), so the reader gets room for a few hundred of them. */
#define WBX_SETTINGS_MAX_BYTES 32768
#define WBX_SETTINGS_MAX_TOKENS 2048
#include <waterbox_settings.h>
#include <waterbox_slots.h>

#include "CDVD/CDVD.h"
#include "CDVD/CDVDcommon.h"
#include "Config.h"
#include "Elfheader.h"
#include "GS/GS.h"
#include "GameDatabase.h"
#include "Host.h"
#include "IopMem.h"
#include "Memory.h"
#include "Patch.h"
#include "SIO/Memcard/MemoryCardFile.h"
#include "SIO/Sio.h"
#include "SIO/Pad/Pad.h"
#include "SIO/Pad/PadDualshock2.h"
#include "SIO/Pad/PadGuitar.h"
#include "SIO/Pad/PadJogcon.h"
#include "SIO/Pad/PadNegcon.h"
#include "SIO/Pad/PadPopn.h"
#include "USB/USB.h"
#include "VMManager.h"
#include "VUmicro.h"
#include "common/Console.h"
#include "common/Error.h"
#include "common/FileSystem.h"
#include "common/FPControl.h"
#include "common/StringUtil.h"
#include "fmt/format.h"
#include "common/SettingsInterface.h"

/* this core's windows in Chimera's Emulator menu: miniBox's ready-made Export
 * Save Data, built on its exports (Chimera has no tool of its own for a core,
 * Chimera issue 610) */
#define WBX_WINDOWS_IMPLEMENTATION
#include <waterbox_windows.h>
#ifdef CHIMERA_ARCADE
/* The NAMCO board, when the project says this machine is one (waterbox/arcade/). */
#include "chimera-arcade.h"
#include "ACATA.h"
#include "ACJV.h"
#include "ACSRAM.h"
#endif
#ifdef CHIMERA_GUEST_GL
#include "GS/Renderers/Common/GSDevice.h"
#include "glad/gl.h"
#include <optional>
#endif

/* ---------------------------------------------------------------------------
 * What the frontend sees. A PS2's picture has no fixed size - the display
 * circuits are programmed by the game - so the buffer is large and the
 * frame's real size travels with it: 2560x2048 holds an ordinary frame at 4x
 * internal resolution (chimera#170) and a 1080i one at 1x, both of which the
 * old 1280x1024 cropped. A bigger frame is shrunk to fit (gs-device.cpp).
 * INVISIBLE: it is the frame the frontend reads, rewritten every frame, and
 * no part of the machine - 20 MB that a savestate has no business holding.
 */
#define MAX_WIDTH 2560
#define MAX_HEIGHT 2048
#define MAX_SAMPLES 4096

/* A text a person reads is a key of languages/en.json, each of its
 * arguments after a TEXT_ARG, and a text of several puts a TEXT_LINE before
 * each (chimera docs/translations.md). Each is a string of its own so the
 * byte after it is never read as more of its hex. */
#define TEXT_ARG "\x1f"
#define TEXT_LINE "\x1d"

static char g_loadError[512];

/* Which CPU implementations the project asked for (the cpu_core setting), or
 * the package's default. A build without recompilers (CHIMERA_NO_RECOMPILERS:
 * aarch64, see meson.build) declares only the interpreters and defaults to
 * them; asked for the recompilers anyway, it refuses the machine (Init) rather
 * than run another one than the project names. */
#ifdef CHIMERA_NO_RECOMPILERS
static const bool kHaveRecompilers = false;
#else
static const bool kHaveRecompilers = true;
#endif
static bool CpuCoreIsRecompiler(void)
{
	char cpuCore[24];
	snprintf(cpuCore, sizeof(cpuCore), "%s", kHaveRecompilers ? "recompiler" : "interpreter");
	wbx_setting_str("cpu_core", cpuCore, sizeof(cpuCore));
	return strcmp(cpuCore, "recompiler") == 0;
}
ECL_INVISIBLE static uint32_t g_video[MAX_WIDTH * MAX_HEIGHT];
/* The picture's size goes with the picture, out of every savestate: only
 * GetVideoBgra writes it, and Chimera asks for the picture on the frames it
 * draws alone. Kept in the state, a write here marked its page written, so a
 * state stored after frames run undrawn (a Turbo seek) was not the bytes of
 * one stored after the same frames drawn (chimera-run --check-turbo-states). */
ECL_INVISIBLE static int g_videoWidth = 640;
ECL_INVISIBLE static int g_videoHeight = 448;
static int16_t g_soundOut[MAX_SAMPLES * 2];
static int g_nsamples;
static int g_inputRead;

/* Turbo. The patched GSRenderer::VSync reads this and skips the display stage -
 * the PCRTC merge and the deinterlace - while it is 0. The GS itself is
 * untouched: it consumes its FIFO and writes local memory exactly as it would
 * have, because that is memory the machine can read back.
 *
 * extern "C" and not static because the patched upstream file names it.
 * ECL_INVISIBLE because it is the frontend's policy for the moment, not part of
 * the machine: a state saved while fast-forwarding must not put the machine
 * back into it when it is loaded to be looked at. */
extern "C" { ECL_INVISIBLE int chimera_render_enabled = 1; }

/* The GS trace switch, read by gs-device.cpp and by the patched
 * GSRenderer::Merge. ECL_INVISIBLE for the same reason: a diagnostic is not
 * machine state, and a state saved with it off must not turn it off again. */
extern "C" { ECL_INVISIBLE int chimera_gs_trace = 0; }
static bool g_loaded;

/* The wire: EIGHT slots. Two physical ports, each of which a multitap turns
 * into four, in PCSX2's own unified-slot order (Sio.h): unified 0 and 1 are the
 * two ports, 2..4 are port 1's multitap slots B..D and 5..7 are port 2's. That
 * is the order a game sees, and P1..P8 are those eight.
 *
 * Order is the frontend's button order and must match waterbox.config: the
 * DualShock 2's seventeen for every slot, and for the two PHYSICAL ports the
 * twenty more the instruments need. A multitap slot has none of those, which is
 * why the block size differs and why every index goes through SlotButtons(). */
#define PS2_SLOTS 8
#define PS2_PORTS 2   /* the slots that may hold something other than a pad */
enum
{
	BTN_UP, BTN_DOWN, BTN_LEFT, BTN_RIGHT,
	BTN_START, BTN_SELECT,
	BTN_SQUARE, BTN_CROSS, BTN_CIRCLE, BTN_TRIANGLE,
	BTN_L1, BTN_R1, BTN_L2, BTN_R2, BTN_L3, BTN_R3,
	BTN_ANALOG,
	BTN_DS2_COUNT,
	/* the two physical ports only, from here down */
	BTN_NEGCON_A = BTN_DS2_COUNT, BTN_NEGCON_B, BTN_NEGCON_I, BTN_NEGCON_II,
	BTN_STRUM_UP, BTN_STRUM_DOWN,
	BTN_FRET_GREEN, BTN_FRET_RED, BTN_FRET_YELLOW, BTN_FRET_BLUE, BTN_FRET_ORANGE,
	BTN_POP_WHITE_L, BTN_POP_YELLOW_L, BTN_POP_GREEN_L, BTN_POP_BLUE_L,
	BTN_POP_RED,
	BTN_POP_BLUE_R, BTN_POP_GREEN_R, BTN_POP_YELLOW_R, BTN_POP_WHITE_R,
	/* ...and the light gun, which is not on this bus at all - see the GunCon 2
	 * note below. Its d-pad, Start and Select are the pad's own; these are the
	 * six controls nothing else here has. */
	BTN_GUN_TRIGGER, BTN_GUN_A, BTN_GUN_B, BTN_GUN_C,
	BTN_GUN_OFFSCREEN, BTN_GUN_RECALIBRATE,
	BTN_PORT_COUNT
};
#define BTN_COUNT (BTN_PORT_COUNT * PS2_PORTS + BTN_DS2_COUNT * (PS2_SLOTS - PS2_PORTS))
static uint8_t g_setButtons[BTN_COUNT];
static uint8_t g_buttons[BTN_COUNT];

/* ---- the discs (chimera#286) -------------------------------------------------
 *
 * After the slots, the console's own controls: Previous Disc and Next Disc are
 * a selector over the project's discs, in the Disc slot's order, and Disc Swap
 * is the tray - open for as long as it is held, and closing on the selected
 * disc, or on the next one when the selector was not moved. The controls the
 * other cores with discs have (DuckStation's machine-console.inc is the
 * model). Which disc is in, which one the selector is on and whether the tray
 * is open are the machine's, kept here, so a state carries them. */
enum {
	CONSOLE_PREV_DISC, CONSOLE_NEXT_DISC, CONSOLE_DISC_SWAP,
	CONSOLE_PREV_MC1, CONSOLE_NEXT_MC1, CONSOLE_MC1_SWAP,
	CONSOLE_PREV_MC2, CONSOLE_NEXT_MC2, CONSOLE_MC2_SWAP,
	CONSOLE_COUNT
};
static constexpr int MAX_DISCS = 8;
static char g_discs[MAX_DISCS][256];
static int g_discCount;
static int g_discWasInserted;
static int g_discSelected;
static bool g_trayOpen;
static uint8_t g_console[CONSOLE_COUNT], g_consoleWas[CONSOLE_COUNT];

/* ---- live memory card swap (chimera#886) -----------------------------------
 *
 * Up to MAX_MEMCARDS memory card images live in guest memory so every
 * mutation is captured in savestates and exported through Save Data. Holding
 * Memory Card 1/2 Swap unplugs that slot immediately (even on frame 0, before
 * the console boots); releasing inserts the currently selected card in the
 * pool (never auto-advancing on release, and refusing to alias a card that is
 * already plugged into the other slot). */
static constexpr int MAX_MEMCARDS = 8;
static constexpr size_t PS2_BLANK_CARD_SIZE = 1024u * 528u * 2u * 8u;
struct MemcardPoolEntry
{
	char name[512];
	std::vector<u8> data;
};
static MemcardPoolEntry g_cardPool[MAX_MEMCARDS];
static int g_cardPoolCount;
static bool g_cardEnabled[2];
static int g_cardInitSlotIdx[2] = { -1, -1 };
static int g_cardSelected[2];
static int g_cardInserted[2] = { -1, -1 };
static bool g_cardEjected[2];
static u32 g_cardActivityPrev[2];
static int g_cardActivityNow[2];
static uint8_t g_mcWas[6];

/* the analog wire: two sticks for every slot, and for the two physical ports
 * the four the instruments read */
enum
{
	AXIS_LX, AXIS_LY, AXIS_RX, AXIS_RY,
	AXIS_DS2_COUNT,
	AXIS_DIAL = AXIS_DS2_COUNT, AXIS_TWIST, AXIS_WHAMMY, AXIS_TILT,
	/* The gun's aim: an ABSOLUTE position on the screen rather than a stick's
	 * displacement. -32768 is the left (top) edge and 32767 the right (bottom)
	 * one - the frontend's range for every axis, laid over the picture, which
	 * is the same convention the Dreamcast core uses for its light gun.
	 * Off-screen is not a coordinate here: it is the Offscreen button. */
	AXIS_GUN_X, AXIS_GUN_Y,
	AXIS_PORT_COUNT
};
#define AXIS_COUNT (AXIS_PORT_COUNT * PS2_PORTS + AXIS_DS2_COUNT * (PS2_SLOTS - PS2_PORTS))
static int16_t g_axes[AXIS_COUNT];

/* How many controls a slot declares, and where its block starts. The first two
 * slots are wider than the other six, so neither is a multiplication. */
static int SlotButtons(int slot) { return slot < PS2_PORTS ? BTN_PORT_COUNT : BTN_DS2_COUNT; }
static int SlotAxes(int slot) { return slot < PS2_PORTS ? AXIS_PORT_COUNT : AXIS_DS2_COUNT; }

static int SlotButtonBase(int slot)
{
	int base = 0;
	for (int i = 0; i < slot; i++) base += SlotButtons(i);
	return base;
}

static int SlotAxisBase(int slot)
{
	int base = 0;
	for (int i = 0; i < slot; i++) base += SlotAxes(i);
	return base;
}

/* What each slot is, read from the settings at Init. A slot's device is part of
 * the machine, not something that changes under a running movie.
 *
 * This is the CORE's idea of a device rather than PCSX2's, because one of them
 * is not a controller. A GunCon 2 is a USB peripheral: it plugs into the
 * console's USB socket, speaks OHCI, and the SIO bus - where every pad here
 * lives - never hears from it. A port set to `guncon2` therefore puts a gun in
 * the USB socket of the same number and leaves that controller socket empty,
 * which is what a real console with a light gun on it looks like.
 *
 * One setting rather than two because it is one PLAYER: a project says what
 * player 1 is holding, a movie carries player 1's columns, and which of the
 * console's two buses that reaches is the machine's business. The NUMBER is
 * kept as well as the choice, because a few games only look for the gun on
 * USB port 2. */
enum class SlotDevice
{
	None, DualShock2, Guitar, Jogcon, Negcon, Popn, GunCon2
};
static SlotDevice g_slotDevice[PS2_SLOTS];

/* the settings layer host.cpp installs, and the two things the sandbox's own
 * device and audio stream hand back */
SettingsInterface* ChimeraGetSettings();
/* The names the cards travel under. A frontend mounts what the last run left
 * under these names, and stores back what this run produced. */
static const char* const MEMCARD_NAME[PS2_SLOTS] = {
	"memcard1.ps2", "memcard2.ps2", "memcard3.ps2", "memcard4.ps2",
	"memcard5.ps2", "memcard6.ps2", "memcard7.ps2", "memcard8.ps2",
};

/* ...and what the CONSOLE remembers when it is switched off: the language, the
 * clock configuration, the region parameters, the machine's iLink id. PCSX2
 * names it after the bios file, and so does this. */
static const char* const NVRAM_NAME = "bios.nvm";

/* PCSX2's own names for the console's two cards (chimera#156): a card brought
 * from PCSX2 is Mcd001.ps2 or Mcd002.ps2, and is read as it is - a person does
 * not have to rename it. */
static const char* const PCSX2_MEMCARD_NAME[2] = { "Mcd001.ps2", "Mcd002.ps2" };

/* The file each of the console's two cards came in as, from the project's save
 * data (empty: none came, and the slot's card is the canonical memcardN.ps2).
 * A card keeps that name: it is opened under it and Export Save Data writes it
 * back under it (chimera#328), so a card brought as THPS.ps2 leaves as
 * THPS.ps2. Decided once, in Init, by PlanSaveData. */
static char g_cardFile[2][512];

/* The file card `card` opens: the one the project brought for it, or the
 * canonical name. */
static std::string CardFileName(int card)
{
	if (card < 2 && g_cardFile[card][0])
		return g_cardFile[card];
	return MEMCARD_NAME[card];
}

/* The name a card leaves under through Export Save Data: the one it came in
 * as, or the canonical one for a card this run made. */
static const char* CardExportName(int card)
{
	return card < 2 && g_cardFile[card][0] ? g_cardFile[card] : MEMCARD_NAME[card];
}

static bool EndsWithNoCase(const char* s, const char* end)
{
	const size_t n = strlen(s), m = strlen(end);
	return n >= m && !strcasecmp(s + n - m, end);
}

#ifdef CHIMERA_ARCADE
/* The NAMCO board's 32KB of battery-backed settings memory. */
static const char* const ARCADE_SRAM_NAME = "sram.bin";
/* Which board the project pinned. Declared here because the settings layer
 * below has to know before the board itself is built - the dongle is a memory
 * card, and cards are decided with the rest of the settings. */
static int ArcadeBoardFromSettings(void);
#endif

/* The GPU bridge (experiment; see waterbox/gl-bridge.h). Only where there is a
 * GL renderer to drive: the native reference build has the software rasteriser
 * and nothing else, so there is no GPU for it to be offered. */
#ifdef CHIMERA_GUEST_GL
typedef uint64_t (*chimera_gl_bridge_fn_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
extern "C" bool chimera_gl_bridge_start(chimera_gl_bridge_fn_t bridge);
#endif

extern "C" void ChimeraAdvanceClock(void);
extern "C" int ChimeraAudioPull(int16_t* out, int max_frames);
extern "C" bool ChimeraGSGetFrame(const u8** bits, int* pitch, int* width, int* height);
extern "C" void ChimeraGSReadFrame();
extern "C" void ChimeraGSReserveFrame();
/* What the OpenGL renderer drew, kept across a state load (waterbox/gs-shadow.cpp). */
extern "C" void ChimeraGSShadowReserve(void);
extern "C" void ChimeraGSShadowFrameBegins(void);
extern "C" void ChimeraGSShadowStateLoaded(void);
extern "C" void ChimeraGSShadowSave(void);
extern "C" bool ChimeraGSShadowRebuild(bool keep);

/* Lag detection: the machine looking at its input is what a lag frame IS. The
 * pad answers a poll from the SIO, which is where this is called from.
 */
extern "C" void chimera_input_was_read(void) { g_inputRead = 1; }

/* The buttons, as the pad container holds them. PCSX2's own Pad IS the
 * machine - the DualShock 2 protocol, the analog mode toggle, the pressure
 * sensitivity - so a frontend's input goes in there rather than into a
 * parallel copy of the same state.
 */
/* Is this a program the machine can be handed directly, rather than a disc?
 *
 * By its FIRST FOUR BYTES, not by its name. Upstream decides on the ".elf"
 * suffix, which is fine for a file picker and wrong here: a project names its
 * files whatever the author called them, and the slot map carries that name
 * into the guest verbatim. What makes a file a PS2 executable is that it is an
 * ELF, so that is what is asked.
 */
enum class ProgramKind
{
	NotAProgram,   /* a disc image, or anything else */
	Executable,    /* an EE program the machine can be started on */
	IopModule,     /* an .irx: a driver, loaded BY a program, never instead of one */
};

static ProgramKind ClassifyProgram(const char* path)
{
	auto fp = FileSystem::OpenManagedCFile(path, "rb");
	if (!fp)
		return ProgramKind::NotAProgram;
	unsigned char head[20] = {};
	if (std::fread(head, 1, sizeof(head), fp.get()) != sizeof(head))
		return ProgramKind::NotAProgram;
	if (head[0] != 0x7F || head[1] != 'E' || head[2] != 'L' || head[3] != 'F')
		return ProgramKind::NotAProgram;

	/* e_type. An IOP module is an ELF like any other except for this: Sony
	 * gave it 0xFF80, outside the range the standard assigns, which is what
	 * makes an .irx recognisable without reading its sections. */
	const unsigned type = head[16] | (static_cast<unsigned>(head[17]) << 8);
	return type == 0xFF80 ? ProgramKind::IopModule : ProgramKind::Executable;
}

/* One control, from the frontend's wire to a pad's input index. A pad takes a
 * FLOAT: the DualShock 2's buttons are pressure-sensitive, so "held" is 1.0 and
 * "not held" is 0.0, and a stick's half is however far it has been pushed. */
static void SetHalfAxis(PadBase* pad, u32 negative, u32 positive, int16_t value)
{
	const float v = static_cast<float>(value) / 32767.0f;
	pad->Set(negative, v < 0.0f ? -v : 0.0f);
	pad->Set(positive, v > 0.0f ? v : 0.0f);
}

/* ---------------------------------------------------------------------------
 * The GunCon 2.
 *
 * The gun's twelve controls are reached through PCSX2's USB layer rather than
 * through a pad, and by NAME rather than by number: the bind indices are an
 * enum private to guncon2.cpp, and a wire keyed by a number somebody else owns
 * is a wire that breaks silently at the next pin bump. The device's own
 * binding table (GunCon2Device::Bindings) is where the names come from, and it
 * is the table upstream's own frontend binds against.
 */
static const struct { int wire; const char* name; } kGunBinds[] = {
	{BTN_UP, "Up"}, {BTN_DOWN, "Down"}, {BTN_LEFT, "Left"}, {BTN_RIGHT, "Right"},
	{BTN_START, "Start"}, {BTN_SELECT, "Select"},
	{BTN_GUN_TRIGGER, "Trigger"},
	{BTN_GUN_A, "A"}, {BTN_GUN_B, "B"}, {BTN_GUN_C, "C"},
	/* Not a button on the gun: the trigger pulled while it is pointed
	 * somewhere that is not the screen, which every light-gun game reads as
	 * "reload". Upstream makes it a binding because a mouse cannot leave the
	 * window; here it is a control because a movie needs a way to say it. */
	{BTN_GUN_OFFSCREEN, "ShootOffscreen"},
	/* The Time Crisis games calibrate by showing one black frame and waiting
	 * for the gun to report nothing. This asks the emulated gun to play that
	 * out - a thing the machine then remembers - so it belongs in the movie
	 * like everything else. */
	{BTN_GUN_RECALIBRATE, "Recalibrate"},
};
#define GUN_BIND_COUNT ((int)(sizeof(kGunBinds) / sizeof(kGunBinds[0])))
/* -1 where the machine has no gun in that port */
static int g_gunBind[PS2_PORTS][GUN_BIND_COUNT];

static bool ResolveGunBinds(bool verbose)
{
	for (int port = 0; port < PS2_PORTS; port++)
	{
		for (int i = 0; i < GUN_BIND_COUNT; i++)
			g_gunBind[port][i] = -1;
		if (g_slotDevice[port] != SlotDevice::GunCon2)
			continue;
		for (const InputBindingInfo& info : USB::GetDeviceBindings(static_cast<u32>(port)))
		{
			if (!info.name)
				continue;
			for (int i = 0; i < GUN_BIND_COUNT; i++)
				if (!std::strcmp(info.name, kGunBinds[i].name))
					g_gunBind[port][i] = static_cast<int>(info.bind_index);
		}

		/* A DECLARED CONTROL WITH NOWHERE TO GO IS A REFUSAL, not a warning.
		 * The package declares twelve controls for a gun and a movie records
		 * twelve columns; a control whose name stopped matching anything in
		 * the device's table would be a column the machine silently ignores,
		 * and a movie made against it would look fine and play wrong. So the
		 * load stops, and says which one. */
		for (int i = 0; i < GUN_BIND_COUNT; i++)
		{
			if (g_gunBind[port][i] >= 0)
				continue;
			snprintf(g_loadError, sizeof(g_loadError),
				"error.guncon_control" TEXT_ARG "%d" TEXT_ARG "%s",
				port + 1, kGunBinds[i].name);
			return false;
		}

		if (verbose)
		{
			fprintf(stderr, "chimera: GunCon 2 on USB port %d:", port + 1);
			for (int i = 0; i < GUN_BIND_COUNT; i++)
				fprintf(stderr, " %s=%d", kGunBinds[i].name, g_gunBind[port][i]);
			fprintf(stderr, "\n");
		}
	}
	return true;
}

/* Where the gun is pointing, asked for by the emulated gun itself at the
 * moment the machine polls its endpoint (patch 0022). The frontend's
 * -32768..32767 across the picture becomes the 0..1 upstream's window
 * conversion would have produced. Nothing here reads a mouse, so the answer is
 * the same on every machine that replays the movie. */
extern "C" void chimera_guncon2_aim(unsigned port, float* x, float* y)
{
	*x = *y = -1.0f;
	if (port >= PS2_PORTS)
		return;
	const int16_t* ax = &g_axes[SlotAxisBase(static_cast<int>(port))];
	*x = (static_cast<float>(ax[AXIS_GUN_X]) + 32768.0f) / 65535.0f;
	*y = (static_cast<float>(ax[AXIS_GUN_Y]) + 32768.0f) / 65535.0f;
}

static void ApplyInputSlot(int slot)
{
	const uint8_t* btn = &g_buttons[SlotButtonBase(slot)];
	const int16_t* ax = &g_axes[SlotAxisBase(slot)];

	/* The gun first, because it is not on this bus: its slot's PadBase is a
	 * PadNotConnected and has nothing to write to. The aim is not written at
	 * all - the gun ASKS for it (chimera_guncon2_aim) when the machine reads
	 * the endpoint, which is where the emulated device decides what to
	 * report. */
	if (g_slotDevice[slot] == SlotDevice::GunCon2)
	{
		for (int i = 0; i < GUN_BIND_COUNT; i++)
			if (g_gunBind[slot][i] >= 0)
				USB::SetDeviceBindValue(static_cast<u32>(slot),
					static_cast<u32>(g_gunBind[slot][i]),
					btn[kGunBinds[i].wire] ? 1.0f : 0.0f);
		return;
	}

	PadBase* pad = Pad::GetPad(static_cast<u8>(slot));
	if (!pad)
		return;

	/* Every device has its OWN input indices - PadNegcon::PAD_A is not
	 * PadDualshock2::PAD_A - so the wire is translated per device rather than
	 * once. Only the device this slot actually holds is written; the controls
	 * of the others are declared for the frontend's sake and never read. */
	switch (g_slotDevice[slot])
	{
	case SlotDevice::Guitar:
	{
		static const struct { int wire; u32 button; } map[] = {
			{BTN_STRUM_UP, PadGuitar::Inputs::STRUM_UP},
			{BTN_STRUM_DOWN, PadGuitar::Inputs::STRUM_DOWN},
			{BTN_SELECT, PadGuitar::Inputs::SELECT},
			{BTN_START, PadGuitar::Inputs::START},
			{BTN_FRET_GREEN, PadGuitar::Inputs::GREEN},
			{BTN_FRET_RED, PadGuitar::Inputs::RED},
			{BTN_FRET_YELLOW, PadGuitar::Inputs::YELLOW},
			{BTN_FRET_BLUE, PadGuitar::Inputs::BLUE},
			{BTN_FRET_ORANGE, PadGuitar::Inputs::ORANGE},
		};
		for (const auto& m : map)
			pad->Set(m.button, btn[m.wire] ? 1.0f : 0.0f);
		/* the whammy bar and the tilt sensor are single axes, not halves: what
		 * the frontend sends as -32768..32767 is 0..1 of a bar being pushed */
		pad->Set(PadGuitar::Inputs::WHAMMY,
			(static_cast<float>(ax[AXIS_WHAMMY]) + 32768.0f) / 65535.0f);
		pad->Set(PadGuitar::Inputs::TILT,
			(static_cast<float>(ax[AXIS_TILT]) + 32768.0f) / 65535.0f);
		return;
	}
	case SlotDevice::Popn:
	{
		static const struct { int wire; u32 button; } map[] = {
			{BTN_POP_YELLOW_L, PadPopn::Inputs::PAD_YELLOW_LEFT},
			{BTN_POP_YELLOW_R, PadPopn::Inputs::PAD_YELLOW_RIGHT},
			{BTN_POP_BLUE_L, PadPopn::Inputs::PAD_BLUE_LEFT},
			{BTN_POP_BLUE_R, PadPopn::Inputs::PAD_BLUE_RIGHT},
			{BTN_POP_WHITE_L, PadPopn::Inputs::PAD_WHITE_LEFT},
			{BTN_POP_WHITE_R, PadPopn::Inputs::PAD_WHITE_RIGHT},
			{BTN_POP_GREEN_L, PadPopn::Inputs::PAD_GREEN_LEFT},
			{BTN_POP_GREEN_R, PadPopn::Inputs::PAD_GREEN_RIGHT},
			{BTN_POP_RED, PadPopn::Inputs::PAD_RED},
			{BTN_START, PadPopn::Inputs::PAD_START},
			{BTN_SELECT, PadPopn::Inputs::PAD_SELECT},
		};
		for (const auto& m : map)
			pad->Set(m.button, btn[m.wire] ? 1.0f : 0.0f);
		return;
	}
	case SlotDevice::Negcon:
	{
		static const struct { int wire; u32 button; } map[] = {
			{BTN_UP, PadNegcon::Inputs::PAD_UP},
			{BTN_DOWN, PadNegcon::Inputs::PAD_DOWN},
			{BTN_LEFT, PadNegcon::Inputs::PAD_LEFT},
			{BTN_RIGHT, PadNegcon::Inputs::PAD_RIGHT},
			{BTN_NEGCON_A, PadNegcon::Inputs::PAD_A},
			{BTN_NEGCON_B, PadNegcon::Inputs::PAD_B},
			{BTN_NEGCON_I, PadNegcon::Inputs::PAD_I},
			{BTN_NEGCON_II, PadNegcon::Inputs::PAD_II},
			{BTN_START, PadNegcon::Inputs::PAD_START},
			/* the Negcon has ONE shoulder button each side, which is what L1
			 * and R1 are on a pad; there is no L2 or R2 to bind */
			{BTN_L1, PadNegcon::Inputs::PAD_L},
			{BTN_R1, PadNegcon::Inputs::PAD_R},
		};
		for (const auto& m : map)
			pad->Set(m.button, btn[m.wire] ? 1.0f : 0.0f);
		SetHalfAxis(pad, PadNegcon::Inputs::PAD_TWIST_LEFT,
			PadNegcon::Inputs::PAD_TWIST_RIGHT, ax[AXIS_TWIST]);
		return;
	}
	case SlotDevice::Jogcon:
	{
		static const struct { int wire; u32 button; } map[] = {
			{BTN_UP, PadJogcon::Inputs::PAD_UP},
			{BTN_DOWN, PadJogcon::Inputs::PAD_DOWN},
			{BTN_LEFT, PadJogcon::Inputs::PAD_LEFT},
			{BTN_RIGHT, PadJogcon::Inputs::PAD_RIGHT},
			{BTN_TRIANGLE, PadJogcon::Inputs::PAD_TRIANGLE},
			{BTN_CIRCLE, PadJogcon::Inputs::PAD_CIRCLE},
			{BTN_CROSS, PadJogcon::Inputs::PAD_CROSS},
			{BTN_SQUARE, PadJogcon::Inputs::PAD_SQUARE},
			{BTN_SELECT, PadJogcon::Inputs::PAD_SELECT},
			{BTN_START, PadJogcon::Inputs::PAD_START},
			{BTN_L1, PadJogcon::Inputs::PAD_L1},
			{BTN_L2, PadJogcon::Inputs::PAD_L2},
			{BTN_R1, PadJogcon::Inputs::PAD_R1},
			{BTN_R2, PadJogcon::Inputs::PAD_R2},
		};
		for (const auto& m : map)
			pad->Set(m.button, btn[m.wire] ? 1.0f : 0.0f);
		SetHalfAxis(pad, PadJogcon::Inputs::PAD_DIAL_LEFT,
			PadJogcon::Inputs::PAD_DIAL_RIGHT, ax[AXIS_DIAL]);
		return;
	}
	case SlotDevice::None:
		return;
	default:
		break; /* the DualShock 2, below */
	}

	static const struct
	{
		int wire;
		u32 button;
	} map[] = {
		{BTN_UP, PadDualshock2::Inputs::PAD_UP},
		{BTN_DOWN, PadDualshock2::Inputs::PAD_DOWN},
		{BTN_LEFT, PadDualshock2::Inputs::PAD_LEFT},
		{BTN_RIGHT, PadDualshock2::Inputs::PAD_RIGHT},
		{BTN_START, PadDualshock2::Inputs::PAD_START},
		{BTN_SELECT, PadDualshock2::Inputs::PAD_SELECT},
		{BTN_SQUARE, PadDualshock2::Inputs::PAD_SQUARE},
		{BTN_CROSS, PadDualshock2::Inputs::PAD_CROSS},
		{BTN_CIRCLE, PadDualshock2::Inputs::PAD_CIRCLE},
		{BTN_TRIANGLE, PadDualshock2::Inputs::PAD_TRIANGLE},
		{BTN_L1, PadDualshock2::Inputs::PAD_L1},
		{BTN_R1, PadDualshock2::Inputs::PAD_R1},
		{BTN_L2, PadDualshock2::Inputs::PAD_L2},
		{BTN_R2, PadDualshock2::Inputs::PAD_R2},
		{BTN_L3, PadDualshock2::Inputs::PAD_L3},
		{BTN_R3, PadDualshock2::Inputs::PAD_R3},
		{BTN_ANALOG, PadDualshock2::Inputs::PAD_ANALOG},
	};

	for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
		pad->Set(map[i].button, btn[map[i].wire] ? 1.0f : 0.0f);

	/* The sticks: the frontend sends signed 16-bit, the pad wants a value per
	 * DIRECTION, which is how a DualShock 2's halves are reported. */
	static const struct
	{
		int axis;
		u32 negative;
		u32 positive;
	} sticks[] = {
		{AXIS_LX, PadDualshock2::Inputs::PAD_L_LEFT, PadDualshock2::Inputs::PAD_L_RIGHT},
		{AXIS_LY, PadDualshock2::Inputs::PAD_L_UP, PadDualshock2::Inputs::PAD_L_DOWN},
		{AXIS_RX, PadDualshock2::Inputs::PAD_R_LEFT, PadDualshock2::Inputs::PAD_R_RIGHT},
		{AXIS_RY, PadDualshock2::Inputs::PAD_R_UP, PadDualshock2::Inputs::PAD_R_DOWN},
	};

	for (size_t i = 0; i < sizeof(sticks) / sizeof(sticks[0]); i++)
		SetHalfAxis(pad, sticks[i].negative, sticks[i].positive, ax[sticks[i].axis]);
}


#ifdef CHIMERA_ARCADE
/* ---------------------------------------------------------------------------
 * The Arcade Panel.
 *
 * A cabinet is not a console: there are no controller ports, there is a JVS
 * I/O board with a loom going to whatever the cabinet was built with. One
 * declaration covers every layout the fifty-five System 246 and 256 games use,
 * because a declaration is static and cannot know what a project chose - the
 * JVS board simply never reads the bits its own wiring has not got, exactly as
 * a PS2 port ignores the controls of a device it is not set to.
 *
 * The order here IS the package's "Arcade Panel" control list, and a movie's
 * columns are these. Nothing may be inserted in the middle of it.
 */
enum
{
	ARCADE_P1_UP = 0, ARCADE_P1_DOWN, ARCADE_P1_LEFT, ARCADE_P1_RIGHT,
	ARCADE_P1_B1, ARCADE_P1_B2, ARCADE_P1_B3, ARCADE_P1_B4, ARCADE_P1_B5, ARCADE_P1_B6,
	ARCADE_P1_START, ARCADE_P1_SERVICE,
	ARCADE_P2_UP, ARCADE_P2_DOWN, ARCADE_P2_LEFT, ARCADE_P2_RIGHT,
	ARCADE_P2_B1, ARCADE_P2_B2, ARCADE_P2_B3, ARCADE_P2_B4, ARCADE_P2_B5, ARCADE_P2_B6,
	ARCADE_P2_START, ARCADE_P2_SERVICE,
	ARCADE_COIN1, ARCADE_COIN2,
	ARCADE_DRUM_FIRST,
	ARCADE_TWIN_FIRST = ARCADE_DRUM_FIRST + 8,
	ARCADE_TOUCH_PRESS = ARCADE_TWIN_FIRST + 12,
	ARCADE_TEST, /* added last (chimera issue #219): see the note above */
	ARCADE_BTN_COUNT,
};
enum
{
	ARCADE_AXIS_STEER = 0, ARCADE_AXIS_GAS, ARCADE_AXIS_BRAKE,
	ARCADE_AXIS_P1_GUN_X, ARCADE_AXIS_P1_GUN_Y,
	ARCADE_AXIS_P2_GUN_X, ARCADE_AXIS_P2_GUN_Y,
	ARCADE_AXIS_TOUCH_X, ARCADE_AXIS_TOUCH_Y,
	ARCADE_AXIS_COUNT,
};

/* The switch words the standard and twin-stick lines make: see
 * waterbox/arcade-panel.h for why they are computed together. */
#include "arcade-panel.h"
static_assert(arcade_panel::kPlayerBits[0] == JVS_BTN_UP && arcade_panel::kPlayerBits[2] == JVS_BTN_LEFT
	&& arcade_panel::kPlayerBits[4] == JVS_BTN_1 && arcade_panel::kPlayerBits[6] == JVS_BTN_3
	&& arcade_panel::kPlayerBits[9] == JVS_BTN_6 && arcade_panel::kPlayerBits[10] == JVS_BTN_START
	&& arcade_panel::kPlayerBits[11] == JVS_BTN_SERVICE, "arcade-panel.h is the board's wiring");
/* Taiko's eight piezo sensors, in the order the panel declares them (P1 Don
 * left/right, P1 Ka left/right, then P2's) against the channel each one
 * MEASURED as in the game's own TAIKO TEST - which is scrambled. */
static const u32 kArcadeDrumChannel[8] = {0, 3, 5, 4, 2, 7, 1, 6};

static uint8_t g_arcadeButtons[ARCADE_BTN_COUNT];
static int16_t g_arcadeAxes[ARCADE_AXIS_COUNT];
static uint8_t g_arcadeCoinWas[2];

static float ArcadeUnit(int index) /* an axis as 0..1 */
{
	return (static_cast<float>(g_arcadeAxes[index]) + 32768.0f) / 65535.0f;
}

/* Every frame, before the machine runs. The JVS board reads what is set here
 * when the game next polls it, which is the same rule the pads follow. */
static void ApplyArcadeInput(void)
{
	const arcade_panel::Words words = arcade_panel::Compute(
		&g_arcadeButtons[ARCADE_P1_UP], &g_arcadeButtons[ARCADE_P2_UP], &g_arcadeButtons[ARCADE_TWIN_FIRST]);
	for (int p = 0; p < 2; p++)
	{
		ACJV::SetButtonState(p, words.driven[p], false);
		ACJV::SetButtonState(p, words.pressed[p], true);
	}

	/* A coin is an EVENT, not a state: the board counts the pulses a coin
	 * mech sends, so a held button must insert one coin and not a thousand. */
	for (int slot = 0; slot < 2; slot++)
	{
		const uint8_t now = g_arcadeButtons[ARCADE_COIN1 + slot];
		if (now && !g_arcadeCoinWas[slot])
			ACJV::InsertCoin(static_cast<u32>(slot));
		g_arcadeCoinWas[slot] = now;
	}

	for (int i = 0; i < 8; i++)
		ACJV::SetDrumHit(kArcadeDrumChannel[i], g_arcadeButtons[ARCADE_DRUM_FIRST + i] != 0);

	/* The wheel: one steering axis rather than the board's two half-axes,
	 * because a wheel has one position and a movie should carry one column
	 * for it. The pedals are half-axes and stay that way. */
	const float steer = static_cast<float>(g_arcadeAxes[ARCADE_AXIS_STEER]) / 32767.0f;
	ACJV::SetWheelAxis(0, steer > 0.0f ? steer : 0.0f);
	ACJV::SetWheelAxis(1, steer < 0.0f ? -steer : 0.0f);
	ACJV::SetWheelAxis(2, ArcadeUnit(ARCADE_AXIS_GAS));
	ACJV::SetWheelAxis(3, ArcadeUnit(ARCADE_AXIS_BRAKE));

	/* Where the guns point, and where the touch panel is being touched: an
	 * absolute position on the screen, from the movie and from nowhere else. */
	ACJV::SetGunRelativeAim(0, ArcadeUnit(ARCADE_AXIS_P1_GUN_X), ArcadeUnit(ARCADE_AXIS_P1_GUN_Y));
	ACJV::SetGunRelativeAim(1, ArcadeUnit(ARCADE_AXIS_P2_GUN_X), ArcadeUnit(ARCADE_AXIS_P2_GUN_Y));
	ACJV::SetTouchRelativeAxis(0, static_cast<float>(g_arcadeAxes[ARCADE_AXIS_TOUCH_X]) / 32767.0f);
	ACJV::SetTouchRelativeAxis(2, static_cast<float>(g_arcadeAxes[ARCADE_AXIS_TOUCH_Y]) / 32767.0f);
	ACJV::SetTouchPressed(g_arcadeButtons[ARCADE_TOUCH_PRESS] != 0);

	/* The cabinet's TEST button, as distinct from its TEST DIP switch (the
	 * dip_test setting): a button is pressed and let go while the machine
	 * runs, so it is a column in the movie. The board reports both in one bit. */
	ACJV::SetTestButton(g_arcadeButtons[ARCADE_TEST] != 0);
}
#endif /* CHIMERA_ARCADE */

/* Every slot, every frame. A slot set to 'none' holds a PadNotConnected, which
 * has nothing to write to. */
static void ApplyInput()
{
#ifdef CHIMERA_ARCADE
	/* An arcade cabinet has no controller ports at all: its whole panel is the
	 * JVS board, and the eight SIO slots below are not there to be written. */
	if (chimera_arcade_present)
	{
		ApplyArcadeInput();
		return;
	}
#endif
	for (int slot = 0; slot < PS2_SLOTS; slot++)
		ApplyInputSlot(slot);
}

/* ---------------------------------------------------------------------------
 * What kind of machine this is, from the project.
 *
 * Everything here is a decision a movie has to carry: a machine that boots a
 * different bios, or interprets where another recompiled, is a different
 * machine. None of it is a display preference.
 */
#ifdef CHIMERA_GUEST_VK
/* The Vulkan bridge (miniBox source/vk/vk-bridge.h), said here and not
 * included: that header brings miniBox's Vulkan headers with it, and PCSX2
 * compiles against its own. */
extern "C" {
typedef uint64_t (*chimera_vk_bridge_fn)(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e);
bool chimera_vk_install(chimera_vk_bridge_fn bridge);
uint64_t chimera_vk_context_id(void);
void chimera_vk_forget_mappings(void);
}
/* the Renderer setting is "vulkan-hw" */
static bool s_chimera_vulkan_wanted = false;
/* SetVulkanBridge was called, and the bridge took the callback */
static bool s_chimera_vulkan_bridge = false;
static chimera_vk_bridge_fn s_chimera_vulkan_host = nullptr;
/* While the renderer lets go of a device that a load has already destroyed
 * (the rebuild, below), nothing of Vulkan crosses to the host: each command
 * answers "done" at once. The objects are gone on the host's side whatever is
 * said of them, and a wait on one of their fences then ends instead of
 * failing. */
static bool s_chimera_vulkan_quiet = false;
static uint64_t ChimeraVulkanBridge(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
	if (s_chimera_vulkan_quiet && op >= 100)
		return 0;
	return s_chimera_vulkan_host(op, a, b, c, d, e);
}
#endif

static std::vector<std::string> EnabledPatchSettings();

static void ApplySettings(SettingsInterface& si, bool verbose)
{
	/* The bios. There is no HLE alternative on a PS2 - nothing boots without
	 * one - so the frontend guarantees the file is mounted (the firmware
	 * declaration in waterbox.config).
	 *
	 * It always arrives under the DECLARATION ID, whichever dump the project
	 * chose: the package declares one firmware entry per known bios, each
	 * nailed to a value of the "bios" setting, and the frontend resolves the
	 * one the project asked for and mounts it here. So this core opens one
	 * name, and which console it is was decided before it ran. */
	si.SetStringValue("Filenames", "BIOS", "bios.bin");

	/* PCSX2 says a great deal about what it is doing, and a core that swallowed
	 * it would be a core nobody can debug. It goes to stderr, where a gate and a
	 * bug report can both find it, and only when the project asks - through
	 * PCSX2's own logging settings, because it reapplies them on every settings
	 * load and would otherwise turn the log back off a moment later. */
	si.SetBoolValue("Logging", "EnableSystemConsole", verbose);
	si.SetBoolValue("Logging", "EnableVerbose", verbose);
	si.SetBoolValue("Logging", "EnableFileLogging", false);
	/* ...and what the PROGRAM says, which is the thing a project that will not
	 * start is usually trying to tell you: the EE's and the IOP's own printf.
	 * A boot loader that gives up says why here and nowhere else. */
	si.SetBoolValue("Logging", "EnableEEConsole", verbose);
	si.SetBoolValue("Logging", "EnableIOPConsole", verbose);

	/* ...and the folders it is all mounted in, which is one folder. */
	static const char* const folders[] = {"Bios", "Snapshots", "Savestates", "MemoryCards", "Logs",
		"Cheats", "Patches", "Covers", "GameSettings", "UserResources", "Cache", "Textures",
		"InputProfiles", "Videos", "DebuggerLayouts", "DebuggerSettings"};
	for (size_t i = 0; i < sizeof(folders) / sizeof(folders[0]); i++)
		si.SetStringValue("Folders", folders[i], ".");

	/* Which CPU cores run the machine: PCSX2's recompilers or its
	 * interpreters. Different machines - the rec's EE floating point is not
	 * the interpreter's - so the choice is a sync setting the movie cites.
	 * Fastmem stays off either way: it is a 4GB reservation plus a page
	 * fault handler, and the sandbox has neither; the recompilers go through
	 * the vtlb like the interpreters do, and their self-modifying-code
	 * detection runs fault-free (see the manual-protection patch). */
	{
		const bool recs = CpuCoreIsRecompiler();
		si.SetBoolValue("EmuCore/CPU/Recompiler", "EnableEE", recs);
		si.SetBoolValue("EmuCore/CPU/Recompiler", "EnableIOP", recs);
		si.SetBoolValue("EmuCore/CPU/Recompiler", "EnableVU0", recs);
		si.SetBoolValue("EmuCore/CPU/Recompiler", "EnableVU1", recs);
	}
	/* A System 256's kernel puts the main thread's stack at the top of 64MB
	 * of EE RAM. With the console's 32MB that
	 * stack is not there: the first return address read back from it is
	 * zero, and the boot program jumps to nothing (issue #136). PCSX2's
	 * extra memory is the only larger EE it has, and the fork this board
	 * comes from turns it on for every arcade game. Only the 256 boards get
	 * it here: a System 246 boots in 32MB, and its movies were made there. */
#ifdef CHIMERA_ARCADE
	{
		const int board = ArcadeBoardFromSettings();
		si.SetBoolValue("EmuCore/CPU", "ExtraMemory",
			board == CHIMERA_ARCADE_256 || board == CHIMERA_ARCADE_SUPER256);
	}
#endif
	si.SetBoolValue("EmuCore/CPU/Recompiler", "EnableEECache", false);
	si.SetBoolValue("EmuCore/CPU/Recompiler", "EnableFastmem", false);

	/* Which renderer draws, with no threads of its own either way.
	 *
	 * Without a guest Mesa, patch 0002 leaves nothing in the build but the
	 * software renderer. With one, PCSX2's OpenGL renderer is here too, and it
	 * draws through a Mesa softpipe compiled into this core: still no GPU,
	 * still nothing asked of the machine this runs on, so both are
	 * deterministic and a movie made under one replays under the other.
	 * See waterbox/gl-osmesa.cpp. */
	GSRendererType gsRenderer = GSRendererType::SW;
#ifdef CHIMERA_GUEST_GL
	{
		char value[16] = "software";
		wbx_setting_str("renderer", value, sizeof(value));
		/* "opengl-hw" asks for a real GPU, and gets one only if the host
		 * offered a bridge before Init. When it did not - no context, an old
		 * driver, a frontend that does not do this - the softpipe draws and the
		 * machine is the deterministic one. Silently, on purpose: a project
		 * that cannot have a GPU today should still run. */
		if (!strcmp(value, "opengl") || !strcmp(value, "opengl-hw"))
			gsRenderer = GSRendererType::OGL;
#ifdef CHIMERA_GUEST_VK
		/* "vulkan-hw" is the same hardware renderer on PCSX2's Vulkan device,
		 * through Chimera's Vulkan bridge. That one has no softpipe behind
		 * it: with no Vulkan handed over, Init refuses and says so. */
		s_chimera_vulkan_wanted = !strcmp(value, "vulkan-hw");
		if (s_chimera_vulkan_wanted)
			gsRenderer = GSRendererType::VK;
#endif
		/* The memory a frame is read back into, now and not at the first
		 * frame: taken after a state exists, that state unmaps it. */
		if (gsRenderer != GSRendererType::SW)
		{
			ChimeraGSReserveFrame();
			/* and the block the render targets are copied into before a
			 * state is taken, for the same reason at the same moment */
			ChimeraGSShadowReserve();
		}
	}
#endif
	si.SetIntValue("EmuCore/GS", "Renderer", static_cast<int>(gsRenderer));
	si.SetIntValue("EmuCore/GS", "extrathreads", 0);

	/* A setting whose value is one of a list, as an index into that list. The
	 * package declares the names (see waterbox.config); PCSX2 wants numbers. */
	auto SettingIndex = [](const char* name, const char* const* options, int count, int fallback) {
		char value[32];
		std::strncpy(value, options[fallback], sizeof(value) - 1);
		value[sizeof(value) - 1] = '\0';
		wbx_setting_str(name, value, sizeof(value));
		for (int i = 0; i < count; i++)
			if (!std::strcmp(value, options[i]))
				return i;
		return fallback;
	};

	/* How the two fields become one picture.
	 *
	 * A PS2 in an interlaced mode scans out ONE FIELD per vsync: 224 lines of
	 * a 448 line image, the other 224 arriving the next time round. A core
	 * hands the frontend one picture per frame, so something has to decide
	 * what a single field looks like as a whole frame - and the answer is
	 * visible in every still screen. Handing the field over stretched, which
	 * is what "off" does and what this core used to do always, makes a static
	 * picture climb two scanlines and fall back every frame: the fields are
	 * two different pictures and nothing puts them in their proper places.
	 * Measured on the PS2 browser's own menu, a still screen: 0.00 average
	 * change per frame woven, 3.00 with no deinterlacing at all.
	 *
	 * "auto" is the default and asks the MACHINE. A PS2 does not always draw
	 * fields: plenty of games render whole frames, and putting a whole frame
	 * through a deinterlacer destroys half of it - the picture then carries one
	 * row of this frame, one row of the last, forever. That is what this core
	 * did to Street Fighter EX3 and TimeSplitters until 2026-08-29, and it is
	 * why the default is no longer a fixed choice.
	 *
	 * PCSX2's own "Automatic" reads SMODE2.FFMD, the scanmask, and whether the
	 * game is deinterlacing itself; it does NOTHING when the answer is whole
	 * frames and reaches for the MOTION ADAPTIVE deinterlacer when it is
	 * fields. This core follows that decision exactly, MAD included.
	 *
	 * MAD is here, where a first reading of the problem said it could not be.
	 * It compares this field with the last three and decides per pixel whether
	 * to weave a line or invent one, and the three fields it remembers live in
	 * a texture - which on a GPU would be outside the savestate and would make
	 * a movie's picture depend on how you reached a frame. In THIS core the
	 * device's textures are the guest's own memory (waterbox/gs-device.cpp), so
	 * that history is in the state like everything else, and the gate's
	 * per-frame save/load round-trip is what proves it.
	 *
	 * See waterbox/gs-device.cpp for the software renderer's copies of the
	 * same shaders: a project must draw the same picture whichever renderer it
	 * chose. */
	{
		static const char* const kNames[] = { "auto", "adaptive", "adaptive-bff",
			"weave", "weave-bff", "blend", "bob", "off" };
		static const GSInterlaceMode kModes[] = {
			GSInterlaceMode::Automatic,
			GSInterlaceMode::AdaptiveTFF, GSInterlaceMode::AdaptiveBFF,
			GSInterlaceMode::WeaveTFF, GSInterlaceMode::WeaveBFF,
			GSInterlaceMode::BlendTFF, GSInterlaceMode::BobTFF, GSInterlaceMode::Off };
		const int choice = SettingIndex("deinterlace", kNames, 8, 0);
		si.SetIntValue("EmuCore/GS", "deinterlace_mode", static_cast<int>(kModes[choice]));
	}

	/* Texture filtering and FXAA (chimera issue #122): two of PCSX2's own
	 * picture options, applied by PCSX2's own renderer, and both only under
	 * the OpenGL renderers. The software rasteriser samples the way the GS
	 * does and has no filter override; and the headless device it draws into
	 * (waterbox/gs-device.cpp) has no shader stage, so DoFXAA there is a no-op
	 * whose OUTPUT texture would replace the picture - measured: a black
	 * frame - which is why fxaa is forced off unless the GL device is up.
	 *
	 * Classified by measurement, not by name (docs/PLAN.md, 2026-09-21).
	 * Under opengl-hw, textureFiltering=nearest changes the whole-run picture
	 * hash on Maximo (2400 and 6000 frames) and Gran Turismo 4 (900) and
	 * leaves all five memory domains, the audio and the lag count identical;
	 * fxaa=true does the same on Maximo, Gran Turismo 4 and Street Fighter
	 * EX3. FXAA is applied to the merged picture after the PCRTC and nothing
	 * reads that texture back, so it is post-processing in the strict sense.
	 * The filter is not: it decides what lands in every render target, and
	 * GSTextureCache::Read stretches a render target back into GSLocalMemory
	 * when a game reads its picture, so a game that does so reads different
	 * bytes. No disc here did in the frames run, and the declaration says
	 * both things. A value reaches a core only as a project setting, so both
	 * are pinned by the project and cited by the movie.
	 *
	 * Mipmapping, auto-flush and PCRTC anti-blur were wired the same way,
	 * measured on the same discs, and changed nothing - not a pixel - over
	 * up to 6000 frames, so they are not declared: a leg that cannot be seen
	 * to fail is not a leg (docs/gates.md, B). They stay at PCSX2's defaults. */
	{
		static const char* const kFilter[] = { "machine", "nearest", "linear", "linearNoSprites" };
		static const int kFilterModes[] = { 2, 0, 1, 3 }; /* BiFiltering: PS2, Nearest, Forced, Forced_But_Sprite */
		si.SetIntValue("EmuCore/GS", "filter", kFilterModes[SettingIndex("textureFiltering", kFilter, 4, 0)]);
		si.SetBoolValue("EmuCore/GS", "fxaa",
			gsRenderer != GSRendererType::SW && wbx_setting_bool("fxaa", 0) != 0);
	}
	/* Internal resolution (chimera#170): PCSX2's own upscaling, which draws
	 * every render target at a multiple of the console's size. OpenGL renderers
	 * only - the software rasteriser draws what the GS draws, at its size - and
	 * a sync setting for the same reason textureFiltering is: a game that reads
	 * its picture back reads it through GSTextureCache::Read, which scales an
	 * upscaled target back down, and that is not bit-for-bit the native one. */
	{
		static const char* const kScales[] = { "1x", "2x", "3x", "4x" };
		const int scale = SettingIndex("internalResolution", kScales, 4, 0) + 1;
		si.SetFloatValue("EmuCore/GS", "upscale_multiplier",
			gsRenderer != GSRendererType::SW ? static_cast<float>(scale) : 1.0f);
	}
	/* Dithering (chimera#283): PCSX2's own choice for how the hardware
	 * renderers draw a picture the GS dithers - 0 off, 1 scaled, 2 unscaled
	 * (PCSX2's default), 3 every 16-bit draw as 32-bit. The software
	 * rasteriser dithers as the GS does and never reads it. A sync setting
	 * for textureFiltering's reason: it decides what lands in a render
	 * target, and a game that reads its picture back reads that. */
	{
		static const char* const kDither[] = { "unscaled", "scaled", "off", "force32" };
		static const int kDitherModes[] = { 2, 1, 0, 3 };
		si.SetIntValue("EmuCore/GS", "dithering_ps2", kDitherModes[SettingIndex("dithering", kDither, 4, 0)]);
	}
	si.SetBoolValue("EmuCore/GS", "VsyncEnable", false);
	si.SetBoolValue("EmuCore/GS", "OsdShowMessages", false);
	si.SetBoolValue("EmuCore/GS", "OsdShowSpeed", false);
	si.SetBoolValue("EmuCore/GS", "OsdShowFPS", false);

	/* No time stretching.
	 *
	 * SPU2's default sync mode RESHAPES the samples - it stretches or squeezes
	 * them to keep an audio device's buffer from running dry, which is exactly
	 * the right thing for an emulator with a sound card and exactly the wrong
	 * thing for a core. A frame's samples are the ones the SPU2 produced; what
	 * a frontend does about buffering afterwards is its own business. */
	si.SetStringValue("SPU2/Output", "SyncMode", "Disabled");

	/* No MTVU: a vector unit on a second thread, and there is one thread. */
	si.SetBoolValue("EmuCore/Speedhacks", "vuThread", false);

	/* PCSX2's own recording tools stay off; Chimera records the movie.
	 *
	 * The compatibility patches are ON, as they are in PCSX2 (user-decided,
	 * 2026-10-13): the corrections to a game's own code that PCSX2's game
	 * database carries for the games that do not run right without them
	 * (Black's collisions, for one). They are compiled into the core with the
	 * rest of that database, so the package a movie cites pins them. What
	 * stays off is everything a person chooses: cheats, widescreen and
	 * no-interlacing patches, and any patch from a file - there is no folder
	 * of patch files in a core (patch 0028). */
	si.SetBoolValue("EmuCore", "EnableRecordingTools", false);
	si.SetBoolValue("EmuCore", "EnableDiscordPresence", false);
	si.SetBoolValue("EmuCore", "EnableCheats", false);
	si.SetBoolValue("EmuCore", "EnableWideScreenPatches", false);
	si.SetBoolValue("EmuCore", "EnableNoInterlacingPatches", false);
	si.SetBoolValue("EmuCore", "EnablePatches", true);
	/* ...and the patches of PCSX2's patch collection the project turned on,
	 * each by its own setting (chimera#371): upstream's list of enabled
	 * patches, by name, which Patch::ReloadEnabledLists reads */
	si.SetStringList("Patches", "Enable", EnabledPatchSettings());
	si.SetBoolValue("EmuCore", "SaveStateOnShutdown", false);

	/* The memory cards.
	 *
	 * Which slots have a card in them is part of what the machine IS - a game
	 * behaves differently with and without one, and asks about it on the first
	 * screen - so the project decides, and the default is what a console
	 * usually looks like: one card, in slot one.
	 *
	 * The cards themselves never touch a file (patch 0009): each is a buffer,
	 * filled from whatever the frontend mounted under its name and handed back
	 * through the save-data channel afterwards.
	 */
	/* Eight of them, indexed the way PCSX2 indexes everything on the SIO bus:
	 * unified slot 0 and 1 are the console's own two, and 2..7 are the six a
	 * multitap adds. The console's two are "Slot<n>", the rest are
	 * "Multitap<port>_Slot<slot>", which is the same numbering wearing a
	 * different name (Pcsx2Config.cpp's LoadSaveMemcards). */
	for (int card = 0; card < PS2_SLOTS; card++)
	{
		const bool present = wbx_setting_bool(
			fmt::format("memcard{}", card + 1).c_str(), card == 0 ? 1 : 0) != 0;
		if (card < 2)
		{
			si.SetBoolValue("MemoryCards", fmt::format("Slot{}_Enable", card + 1).c_str(), present);
			si.SetStringValue("MemoryCards", fmt::format("Slot{}_Filename", card + 1).c_str(),
				CardFileName(card).c_str());
		}
		else
		{
			const int port = card <= 4 ? 1 : 2;
			const int slot = (card <= 4 ? card - 1 : card - 4) + 1;
			si.SetBoolValue("MemoryCards",
				fmt::format("Multitap{}_Slot{}_Enable", port, slot).c_str(), present);
			si.SetStringValue("MemoryCards",
				fmt::format("Multitap{}_Slot{}_Filename", port, slot).c_str(), MEMCARD_NAME[card]);
		}
	}

#ifdef CHIMERA_ARCADE
	/* The security dongle. It is not a security chip: it is a dump of the
	 * game's own COH-H10020 MEMORY CARD, and it holds the boot software the
	 * board runs - so it arrives on the bus in card slot 1, exactly where the
	 * cabinet has it. Nothing new is needed to carry it: a memory card in this
	 * core is already a buffer the save-data channel fills (patch 0009), and
	 * the dongle simply rides in as the card of a different name. Upstream's
	 * fork warns that DONGLEMAN rewrites the file at runtime; here it is a
	 * buffer, so what the run wrote leaves through the channel and the
	 * project's own copy is untouched. */
	if (ArcadeBoardFromSettings() != CHIMERA_ARCADE_NONE)
	{
		char dongle[512];
		if (wbx_slot_count("dongle") > 0
			&& wbx_slot_name("dongle", 0, dongle, sizeof(dongle)) != nullptr)
		{
			si.SetBoolValue("MemoryCards", "Slot1_Enable", true);
			si.SetStringValue("MemoryCards", "Slot1_Filename", dongle);
			if (verbose)
				fprintf(stderr, "chimera: the security dongle is \"%s\", in card slot 1\n", dongle);
		}
	}
#endif

	/* The multitaps, and what is plugged into each of the eight slots.
	 *
	 * A multitap is its own setting rather than something guessed from the
	 * controllers: a game can SEE one whether or not anything is in it, and it
	 * is what makes the six extra memory card slots reachable at all - so
	 * deriving it would make a card in a slot depend on a pad being in it.
	 *
	 * The pad type lives in section "Pad<unified+1>", key "Type", under the
	 * names PCSX2 gives its own ControllerInfo. "None" is a real device here
	 * (PadNotConnected), not an absence. */
	si.SetBoolValue("Pad", "MultitapPort1", wbx_setting_bool("multitap1", 0) != 0);
	si.SetBoolValue("Pad", "MultitapPort2", wbx_setting_bool("multitap2", 0) != 0);

	{
		static const char* const devices[] = {
			"none", "dualshock2", "guitar", "jogcon", "negcon", "popn", "guncon2"
		};
		static const char* const pcsx2Names[] = {
			"None", "DualShock2", "Guitar", "Jogcon", "Negcon", "Popn", "None"
		};
		static const SlotDevice types[] = {
			SlotDevice::None, SlotDevice::DualShock2,
			SlotDevice::Guitar, SlotDevice::Jogcon,
			SlotDevice::Negcon, SlotDevice::Popn, SlotDevice::GunCon2,
		};
		for (int slot = 0; slot < PS2_SLOTS; slot++)
		{
			/* the instruments and the light gun are offered on the two physical
			 * ports only, so the other six choose between two options and
			 * nothing else */
			const int choices = slot < PS2_PORTS ? 7 : 2;
			const int choice = SettingIndex(
				fmt::format("port{}", slot + 1).c_str(), devices, choices, slot == 0 ? 1 : 0);
			g_slotDevice[slot] = types[choice];
			/* A GunCon 2 leaves the CONTROLLER socket empty - pcsx2Names says
			 * "None" for it - so this line is still the whole truth about what
			 * is on the SIO bus. */
			si.SetStringValue(fmt::format("Pad{}", slot + 1).c_str(), "Type", pcsx2Names[choice]);
		}

		/* ...and the two USB sockets, which is the other half of the same
		 * decision. A port set to `guncon2` puts a gun in the socket of the
		 * same number; anything else leaves that socket empty. Nothing else is
		 * offered there: this build registers one USB device and no more
		 * (patch 0022). */
		for (int port = 0; port < PS2_PORTS; port++)
			si.SetStringValue(fmt::format("USB{}", port + 1).c_str(), "Type",
				g_slotDevice[port] == SlotDevice::GunCon2 ? "guncon2" : "None");
	}

	/* Auto-eject exists so that a card swapped on a desktop is noticed. A
	 * project's cards do not change while the machine runs, and a card that
	 * ejected itself at an unpredictable moment is not something a movie can
	 * replay. */
	si.SetIntValue("EmuCore", "McdEjectTimeout", 0);
	si.SetBoolValue("EmuCore", "McdEnableEjection", false);
	si.SetBoolValue("EmuCore", "McdFolderAutoManage", false);

	/* The machine's clock.
	 *
	 * A PS2 has a battery-backed clock, and PCSX2 reads the computer's: the
	 * date goes into the machine at boot, where the bios and games read it,
	 * and some games seed their random numbers from it. Two runs of the same
	 * movie would then start from two different machines - the same bug this
	 * project already found in Flycast, and PCSX2 already has the switch for
	 * it, because its own recorder needed the same thing.
	 *
	 * So the clock comes from the project. The default is the date PCSX2's
	 * recorder uses (2020-03-04), which is late enough that every PS2 game
	 * accepts it as a plausible today. */
	si.SetBoolValue("EmuCore", "ManuallySetRealTimeClock", true);
	si.SetIntValue("EmuCore", "RtcYear", static_cast<int>(wbx_setting_long("rtc_year", 20)));
	si.SetIntValue("EmuCore", "RtcMonth", static_cast<int>(wbx_setting_long("rtc_month", 3)));
	si.SetIntValue("EmuCore", "RtcDay", static_cast<int>(wbx_setting_long("rtc_day", 4)));
	si.SetIntValue("EmuCore", "RtcHour", static_cast<int>(wbx_setting_long("rtc_hour", 0)));
	si.SetIntValue("EmuCore", "RtcMinute", static_cast<int>(wbx_setting_long("rtc_minute", 0)));
	si.SetIntValue("EmuCore", "RtcSecond", static_cast<int>(wbx_setting_long("rtc_second", 0)));

	/* Fast boot skips the bios splash. It is a machine difference, so the
	 * project says which - and it says yes by default: twenty seconds of console
	 * animation sits at the front of every run made without it, and a project
	 * that actually wants the splash can ask for it. */
	si.SetBoolValue("EmuCore", "EnableFastBoot", wbx_setting_bool("fast_boot", 1) != 0);
}

#ifdef CHIMERA_ARCADE
/* ---------------------------------------------------------------------------
 * The NAMCO boards: System 246, System 256 and Super System 256.
 *
 * A System 246 game is not a disc. It is a bundle: an arcade PS2 bios from a
 * COH-H board, the game's security DONGLE (a dump of its COH-H10020 memory
 * card, which holds the boot software), the game's MEDIA (a CD, a DVD or a
 * hard disk, read by the board's own ATA/ATAPI controller rather than by the
 * console's laser) and a BOOT PROGRAM. Upstream's arcade fork reads all four
 * out of a .acgame manifest sitting beside the files. A manifest on somebody's
 * disk is not something a movie can cite, so here every one of them is a
 * project's own: the machine is a setting, the files are slots, and what the
 * fork looks up in a game database this core is TOLD.
 */
static int g_arcadeBoard = CHIMERA_ARCADE_NONE;

static int ArcadeBoardFromSettings(void)
{
	char machine[32] = "ps2";
	wbx_setting_str("machine", machine, sizeof(machine));
	if (!strcmp(machine, "system246")) return CHIMERA_ARCADE_246;
	if (!strcmp(machine, "system256")) return CHIMERA_ARCADE_256;
	if (!strcmp(machine, "system256super")) return CHIMERA_ARCADE_SUPER256;
	return CHIMERA_ARCADE_NONE;
}

/* How much RAM the rack carries. A System 246 rack takes expansion PCBs of 32
 * or 64MB and Wangan Midnight's takes four of them; a System 256 has none. It
 * is a SETTING rather than a guess from the game id, because a project has to
 * be able to state the cabinet it is, and because the board RAM is in every
 * savestate the greenzone keeps: 128MB of it is not free. */
static u32 ArcadeRamBytes(void)
{
	char ram[16] = "";
	wbx_setting_str("arcade_ram", ram, sizeof(ram));
	const long mib = strtol(ram, nullptr, 10);
	return static_cast<u32>((mib > 0 ? mib : 0)) * 1024u * 1024u;
}

static JVS_MODE ArcadeJvsMode(const std::string& gameid)
{
	char mode[24] = "derived";
	wbx_setting_str("arcade_panel", mode, sizeof(mode));
	if (!strcmp(mode, "standard"))  return JVS_MODE::STANDARD;
	if (!strcmp(mode, "fighting"))  return JVS_MODE::FIGHTING;
	if (!strcmp(mode, "lightgun"))  return JVS_MODE::LIGHTGUN;
	if (!strcmp(mode, "racing"))    return JVS_MODE::DRIVE;
	if (!strcmp(mode, "drum"))      return JVS_MODE::DRUM;
	if (!strcmp(mode, "twinstick")) return JVS_MODE::TWINSTICK;
	if (!strcmp(mode, "touch"))     return JVS_MODE::TOUCH;
	/* "derived": the fork's own table, keyed by the NAMCO part number - the
	 * one lookup worth keeping, because the panel a cabinet was built with is
	 * a fact about the game and not a choice a project makes. */
	return ACJV::ResolveModeFromGameId(gameid);
}

/* The iLink signature a System 256 reads as its region. It lives in the
 * board's NVRAM on real hardware; the Taiko games are the ones that care.
 * CDVD's mechacon read hands it back (patch 0023). */
extern std::string ChimeraArcadeILinkID;

/* Built BEFORE the machine is, because the board decides the EE and IOP
 * clocks and those are read while the counters are set up. Returns a message
 * on failure. */
static const char* SetUpArcadeBoard(bool verbose)
{
	g_arcadeBoard = ArcadeBoardFromSettings();
	chimera_arcade_verbose = verbose ? 1 : 0;
	if (g_arcadeBoard == CHIMERA_ARCADE_NONE)
	{
		ChimeraArcadeShutdown();
		return nullptr;
	}

	if (const char* failed = ChimeraArcadeInit(g_arcadeBoard, ArcadeRamBytes()))
		return failed;

	char gameid[16] = "";
	wbx_setting_str("arcade_game", gameid, sizeof(gameid));
	const std::string id = gameid;
	if (!id.empty())
		ACJV::SetGameId(id);
	ACJV::SetMode(ArcadeJvsMode(id));

	char region[16] = "none";
	wbx_setting_str("arcade_region", region, sizeof(region));
	if (!strcmp(region, "asia4")) ChimeraArcadeILinkID = "ASIA4";
	else if (!strcmp(region, "asia5")) ChimeraArcadeILinkID = "ASIA5";
	else if (!strcmp(region, "japan")) ChimeraArcadeILinkID = "JAPAN";
	else ChimeraArcadeILinkID.clear();

	/* The four switches the cabinet really has. They are machine state a movie
	 * has to cite, so they are settings rather than hotkeys. */
	static const char* const kDips[] = {"dip_test", "dip_video_voltage",
		"dip_monitor_sync", "dip_video_sync_split"};
	static const int kDipDefault[] = {0, 1, 1, 1};
	for (u32 i = 0; i < ACJV::NUM_DIP_SWITCHES; i++)
		ACJV::SetDIPSwitchState(i, wbx_setting_bool(kDips[i], kDipDefault[i]) != 0);

	/* What the cabinet starts with in its settings memory, if the project
	 * brought any. It is mounted under its own name like every other save-data
	 * file; a project with none starts from a board nobody has configured. */
	if (auto sram = FileSystem::ReadBinaryFile("sram.bin"); sram.has_value())
	{
		const size_t take = std::min<size_t>(sram->size(), ChimeraArcadeSramSize());
		memcpy(ChimeraArcadeSramBuffer(), sram->data(), take);
		if (verbose)
			fprintf(stderr, "chimera: the board's settings memory came from sram.bin (%zu bytes)\n", take);
	}

	if (verbose)
		fprintf(stderr, "chimera: a NAMCO board (%s), %u MB of board RAM, game \"%s\"\n",
			g_arcadeBoard == CHIMERA_ARCADE_246 ? "System 246"
				: g_arcadeBoard == CHIMERA_ARCADE_256 ? "System 256" : "Super System 256",
			ArcadeRamBytes() / (1024u * 1024u), id.c_str());
	return nullptr;
}

/* The media, in the board's drive. It is NOT in the console's tray: a COH-H
 * has no laser. A CD title is the exception - the fork hands those to CDVD as
 * well, because the game asks the console for them too. */
static const char* MountArcadeMedia(VMBootParameters& boot, bool verbose)
{
	char media[8] = "dvd";
	wbx_setting_str("arcade_media", media, sizeof(media));
	const char* kind = !strcmp(media, "cd") ? "CD" : !strcmp(media, "hdd") ? "HDD" : "DVD";

	char name[512];
	if (wbx_slot_count("arcademedia") <= 0
		|| wbx_slot_name("arcademedia", 0, name, sizeof(name)) == nullptr)
		return "error.no_media";
	if (!FileSystem::FileExists(name))
		return "error.media_missing";

	ACATA::SetEnv("", name, kind);
	if (ACATA::TH::IO_OpenImage() != 0)
		return ACATA::TH::open_error.empty()
			? "error.media_unreadable" : ACATA::TH::open_error.c_str();

	boot.source_type = CDVD_SourceType::NoDisc;
	if (!strcmp(kind, "CD"))
	{
		boot.filename = ACATA::imgpath;
		boot.source_type = CDVD_SourceType::Iso;
	}
	if (verbose)
		fprintf(stderr, "chimera: the board's drive holds \"%s\" (%s)\n", name, kind);
	return nullptr;
}
#endif /* CHIMERA_ARCADE */

/* what this core knows about one disc serial (waterbox/game-database.cpp) */
void ChimeraGameDBProbe(const std::string_view serial);
/* the patch probe's question (ChimeraPatchProbe, further down) */
static char g_patchProbe[64];
ECL_INVISIBLE static bool g_memcardProbe = false;
static int g_memcardProbeFrame = 0;

/* ---------------------------------------------------------------------------
 * the chimera guest ABI is a C ABI: the adapter looks these up by name
 */
extern "C" {

ECL_EXPORT const char* GetLoadError(void) { return g_loadError; }

static void DecideFieldRate(bool verbose);



/* The save data a project starts from, if it brought any: which file is which
 * card.
 *
 * The files are mounted under their own names, and each card opens the file
 * decided here (g_cardFile). A card named for its slot is that slot's:
 * memcard1.ps2 and memcard2.ps2 (the names a card this run made leaves under),
 * or PCSX2's Mcd001.ps2 and Mcd002.ps2, case aside. Any other .ps2 file is a
 * card too (chimera#328, user-decided 2026-10-20): it fills the first slot no
 * card is named for, slot 1 and then slot 2, in the order the project lists
 * them. bios.nvm is the console's own memory (and sram.bin a board's).
 *
 * What this also does is REFUSE what the machine would silently ignore,
 * because a project carrying someone's saved game where nothing reads it,
 * booting to a blank card, is worse than one that will not boot: a file that
 * is no card and nothing else, two cards for one slot, a third card, and a
 * card for a slot that is switched off. */
static bool PlanSaveData(char* err, size_t errsz)
{
	g_cardFile[0][0] = g_cardFile[1][0] = '\0';
	g_cardPoolCount = 0;
	g_cardInitSlotIdx[0] = g_cardInitSlotIdx[1] = -1;
	g_cardInserted[0] = g_cardInserted[1] = -1;
	g_cardSelected[0] = g_cardSelected[1] = 0;
	g_cardEjected[0] = g_cardEjected[1] = false;
	g_cardActivityPrev[0] = g_cardActivityPrev[1] = 0;
	g_cardActivityNow[0] = g_cardActivityNow[1] = 0;
	memset(g_mcWas, 0, sizeof(g_mcWas));
	for (int i = 0; i < MAX_MEMCARDS; i++)
	{
		g_cardPool[i].name[0] = '\0';
		g_cardPool[i].data.clear();
	}

	g_cardEnabled[0] = wbx_setting_bool("memcard1", 1) != 0;
	g_cardEnabled[1] = wbx_setting_bool("memcard2", 0) != 0;
#ifdef CHIMERA_ARCADE
	const bool isArcade = ArcadeBoardFromSettings() != CHIMERA_ARCADE_NONE;
	const bool dongle = isArcade && wbx_slot_count("dongle") > 0;
#else
	const bool isArcade = false;
	const bool dongle = false;
#endif

	static const char* const kOtherSaves[] = { "bios.nvm",
#ifdef CHIMERA_ARCADE
		"sram.bin",
#endif
	};
	char entry[512];
	char others[MAX_MEMCARDS + 1][512];
	int nothers = 0;
	char namedSlot[2][512] = {};
	const int32_t saves = wbx_slot_count("savedata");
	for (int32_t i = 0; i < saves; i++)
	{
		if (wbx_slot_name("savedata", i, entry, sizeof(entry)) == nullptr)
			continue;
		bool other_save = false;
		for (const char* name : kOtherSaves)
			if (!strcmp(entry, name)) other_save = true;
		if (other_save)
			continue;
		int card = -1;
		for (int c = 0; c < 2; c++)
			if (!strcmp(entry, MEMCARD_NAME[c]) || !strcasecmp(entry, PCSX2_MEMCARD_NAME[c]))
				card = c;
		if (card < 0)
		{
			if (!EndsWithNoCase(entry, ".ps2"))
			{
				snprintf(err, errsz, "error.save_name" TEXT_ARG "%s", entry);
				return false;
			}
			if (nothers <= MAX_MEMCARDS)
				snprintf(others[nothers++], sizeof(others[0]), "%s", entry);
			continue;
		}
		if (namedSlot[card][0])
		{
			snprintf(err, errsz, "error.two_cards" TEXT_ARG "%d" TEXT_ARG "%s" TEXT_ARG "%s",
				card + 1, namedSlot[card], entry);
			return false;
		}
		snprintf(namedSlot[card], sizeof(namedSlot[card]), "%s", entry);
	}

	/* Explicitly named cards for a disabled slot are always refused. */
	for (int card = 0; card < 2; card++)
	{
		if (namedSlot[card][0] && !g_cardEnabled[card])
		{
			snprintf(err, errsz,
				"error.card_off" TEXT_ARG "%d" TEXT_ARG "%s" TEXT_ARG "%d" TEXT_ARG "%d",
				card + 1, namedSlot[card], card + 1, card + 1);
			return false;
		}
	}

	if (isArcade)
	{
		for (int c = 0; c < 2; c++)
			if (namedSlot[c][0])
				snprintf(g_cardFile[c], sizeof(g_cardFile[c]), "%s", namedSlot[c]);
		for (int i = 0; i < nothers; i++)
		{
			int card = !g_cardFile[0][0] && !dongle ? 0 : !g_cardFile[1][0] ? 1 : -1;
			if (card < 0)
			{
				snprintf(err, errsz,
					"error.three_cards" TEXT_ARG "%s" TEXT_ARG "%s" TEXT_ARG "%s",
					g_cardFile[0], g_cardFile[1], others[i]);
				return false;
			}
			snprintf(g_cardFile[card], sizeof(g_cardFile[card]), "%s", others[i]);
		}
		for (int card = 0; card < 2; card++)
		{
			if (g_cardFile[card][0] && !g_cardEnabled[card])
			{
				snprintf(err, errsz,
					"error.card_off" TEXT_ARG "%d" TEXT_ARG "%s" TEXT_ARG "%d" TEXT_ARG "%d",
					card + 1, g_cardFile[card], card + 1, card + 1);
				return false;
			}
		}
		return true;
	}

	/* Unnamed .ps2 cards require at least one enabled console card slot. */
	if (nothers > 0 && !g_cardEnabled[0] && !g_cardEnabled[1])
	{
		snprintf(err, errsz,
			"error.card_off" TEXT_ARG "1" TEXT_ARG "%s" TEXT_ARG "1" TEXT_ARG "1", others[0]);
		return false;
	}

	/* Populate the live swap pool in slot order: explicit slot 1/2 cards first,
	 * then unnamed .ps2 files. Refuse if more than MAX_MEMCARDS total. */
	auto addToPool = [&](const char* fname) -> int {
		if (g_cardPoolCount >= MAX_MEMCARDS)
			return -1;
		const int idx = g_cardPoolCount++;
		snprintf(g_cardPool[idx].name, sizeof(g_cardPool[idx].name), "%s", fname);
		return idx;
	};

	for (int c = 0; c < 2; c++)
	{
		if (namedSlot[c][0])
		{
			const int idx = addToPool(namedSlot[c]);
			g_cardInitSlotIdx[c] = idx;
			snprintf(g_cardFile[c], sizeof(g_cardFile[c]), "%s", namedSlot[c]);
		}
	}
	for (int i = 0; i < nothers; i++)
	{
		const int idx = addToPool(others[i]);
		if (idx < 0)
		{
			snprintf(err, errsz,
				"error.three_cards" TEXT_ARG "%s" TEXT_ARG "%s" TEXT_ARG "%s",
				g_cardPool[0].name, g_cardPool[1].name, others[i]);
			return false;
		}
		if (g_cardEnabled[0] && g_cardInitSlotIdx[0] < 0)
		{
			g_cardInitSlotIdx[0] = idx;
			snprintf(g_cardFile[0], sizeof(g_cardFile[0]), "%s", others[i]);
		}
		else if (g_cardEnabled[1] && g_cardInitSlotIdx[1] < 0)
		{
			g_cardInitSlotIdx[1] = idx;
			snprintf(g_cardFile[1], sizeof(g_cardFile[1]), "%s", others[i]);
		}
	}
	/* Any enabled console slot that had no card supplied gets a blank card in the pool. */
	for (int c = 0; c < 2; c++)
	{
		if (g_cardEnabled[c] && g_cardInitSlotIdx[c] < 0)
		{
			const int idx = addToPool(MEMCARD_NAME[c]);
			if (idx >= 0)
				g_cardInitSlotIdx[c] = idx;
		}
	}
	return true;
}

} /* extern "C": the patch settings below are C++ */

/* PCSX2's patch collection (chimera#371, user-decided 2026-10-25). The files
 * upstream ships as patches.zip are compiled into the core (waterbox/gen-pnach.py,
 * patch 0030), and every named patch in a game's file is a setting of that game:
 * "patch:<its name>", shown as "Use Custom Patch: Enable <its name>", off unless
 * the project turns it on. A game's own settings are named by the core that knows
 * the game - before it starts, for the new-project wizard (SuggestSettings), and
 * once it has started, for the project's settings (GetGameSettings). */
static const char kPatchSettingPrefix[] = "patch:";
extern "C" size_t chimera_pnach_count(void);   /* the files in the table (gen-pnach.py) */

/* A JSON string's text without its escapes (the settings file is JSON). */
static std::string JsonUnescape(const char* p, size_t n)
{
	std::string out;
	out.reserve(n);
	for (size_t i = 0; i < n; i++)
	{
		if (p[i] != '\\' || i + 1 >= n)
		{
			out.push_back(p[i]);
			continue;
		}
		const char e = p[++i];
		switch (e)
		{
			case 'n': out.push_back('\n'); break;
			case 't': out.push_back('\t'); break;
			case 'r': out.push_back('\r'); break;
			case 'b': out.push_back('\b'); break;
			case 'f': out.push_back('\f'); break;
			case 'u':
			{
				unsigned cp = 0;
				if (i + 4 < n)
				{
					for (int k = 1; k <= 4; k++)
					{
						const char h = p[i + k];
						cp = cp * 16 + (unsigned)(h >= '0' && h <= '9' ? h - '0' : (h | 0x20) - 'a' + 10);
					}
					i += 4;
				}
				if (cp < 0x80) out.push_back((char)cp);
				else if (cp < 0x800) { out.push_back((char)(0xC0 | (cp >> 6))); out.push_back((char)(0x80 | (cp & 0x3F))); }
				else { out.push_back((char)(0xE0 | (cp >> 12))); out.push_back((char)(0x80 | ((cp >> 6) & 0x3F))); out.push_back((char)(0x80 | (cp & 0x3F))); }
				break;
			}
			default: out.push_back(e); break;   /* \" \\ \/ */
		}
	}
	return out;
}

/* The text as a quoted JSON string. */
static std::string JsonQuote(std::string_view s)
{
	std::string out = "\"";
	for (const char c : s)
	{
		switch (c)
		{
			case '"': out += "\\\""; break;
			case '\\': out += "\\\\"; break;
			case '\n': out += "\\n"; break;
			case '\r': out += "\\r"; break;
			case '\t': out += "\\t"; break;
			default:
				if ((unsigned char)c < 0x20)
				{
					char u[8];
					snprintf(u, sizeof(u), "\\u%04x", (unsigned)(unsigned char)c);
					out += u;
				}
				else
					out.push_back(c);
		}
	}
	out.push_back('"');
	return out;
}

/* The names of the patches the project turned on: every "patch:" setting whose
 * value is true, read from the mounted settings file itself, because which
 * patches exist is the game's to say and no list of keys could be known here. */
static std::vector<std::string> EnabledPatchSettings()
{
	std::vector<std::string> names;
	FILE* f = fopen("settings", "rb");
	if (!f)
		return names;
	std::string text;
	char chunk[4096];
	for (size_t got; (got = fread(chunk, 1, sizeof(chunk), f)) > 0;)
		text.append(chunk, got);
	fclose(f);
	jsmn_parser parser;
	jsmn_init(&parser);
	const int count = jsmn_parse(&parser, text.data(), text.size(), nullptr, 0);
	if (count < 1)
		return names;
	std::vector<jsmntok_t> tok(count);
	jsmn_init(&parser);
	if (jsmn_parse(&parser, text.data(), text.size(), tok.data(), (unsigned)tok.size()) < 1 || tok[0].type != JSMN_OBJECT)
		return names;
	const size_t prefix = sizeof(kPatchSettingPrefix) - 1;
	for (int i = 1; i + 1 < count; i += 2)
	{
		const jsmntok_t& k = tok[i];
		const jsmntok_t& v = tok[i + 1];
		if (k.type != JSMN_STRING || v.type != JSMN_PRIMITIVE || text[v.start] != 't')
			continue;
		const std::string key = JsonUnescape(text.data() + k.start, (size_t)(k.end - k.start));
		if (key.compare(0, prefix, kPatchSettingPrefix) == 0 && key.size() > prefix)
			names.push_back(key.substr(prefix));
	}
	return names;
}

/* The settings a game's patches make, as a JSON array of declarations in
 * waterbox.config's setting format: one bool for each named patch the
 * collection has for this serial and checksum, in the file's order. */
static std::string PatchSettingsJson(const std::string& serial, u32 crc, size_t* count)
{
	std::vector<std::string> seen;
	std::string json = "[";
	for (const Patch::PatchInfo& info : Patch::GetPatchInfo(serial, crc, false, false, nullptr))
	{
		if (info.name.empty() || std::find(seen.begin(), seen.end(), info.name) != seen.end())
			continue;
		seen.push_back(info.name);
		/* what the patch says of itself, who wrote it, and what it means for a movie */
		std::string about = info.description;
		if (!about.empty() && about.back() != '.' && about.back() != '!' && about.back() != '?')
			about += ".";
		if (!info.author.empty())
			about += (about.empty() ? "" : TEXT_LINE) + std::string("game_setting.patch_by" TEXT_ARG) + info.author;
		about += (about.empty() ? "" : TEXT_LINE) + std::string("game_setting.patch_about");
		if (json.size() > 1)
			json += ",";
		json += "{\"name\":" + JsonQuote(std::string(kPatchSettingPrefix) + info.name)
			+ ",\"display\":" + JsonQuote("game_setting.patch" TEXT_ARG + info.name)
			+ ",\"description\":" + JsonQuote(about)
			+ ",\"type\":\"bool\",\"default\":false}";
	}
	json += "]";
	if (count)
		*count = seen.size();
	return json;
}

/* The game's patch settings once the machine has started (GetGameSettings). */
static std::string g_gameSettings = "[]";

/* After the machine has started: its patch settings, and a refusal for a patch
 * the project turned on that this game's patches do not have - a movie made
 * with it would play back without it and silently become another run (a
 * collection update that renamed a patch, a project made for another release
 * of the game). Null when every patch turned on is there. */
static const char* SettlePatchSettings()
{
	static char why[512];
	const std::string serial = VMManager::GetDiscSerial();
	const u32 crc = VMManager::GetDiscCRC();
	g_gameSettings = PatchSettingsJson(serial, crc, nullptr);
	const std::vector<Patch::PatchInfo> have = Patch::GetPatchInfo(serial, crc, false, false, nullptr);
	for (const std::string& name : EnabledPatchSettings())
	{
		if (std::none_of(have.begin(), have.end(), [&](const Patch::PatchInfo& p) { return p.name == name; }))
		{
			snprintf(why, sizeof(why),
				"error.no_such_patch" TEXT_ARG "%s" TEXT_ARG "%s" TEXT_ARG "%08X", name.c_str(),
				serial.empty() ? "suggest.no_serial" : serial.c_str(), crc);
			return why;
		}
	}
	return nullptr;
}

extern "C" {

ECL_EXPORT const char* GetGameSettings(void) { return g_gameSettings.c_str(); }

/* What the new-project wizard asks before the machine exists (suggestSettings
 * in waterbox.config): no values, and the game's patches as settings of its
 * own. The disc is read the way upstream's game list reads one - its
 * SYSTEM.CNF for the serial, its boot program for the checksum - and closed
 * again; nothing boots. */
ECL_EXPORT const char* SuggestSettings(void)
{
	static std::string answer;
	std::string serial;
	u32 crc = 0;
	bool read = false;
	char name[512];
	const char* file = "disc";
	if (wbx_slot_count("disc") > 0 && wbx_slot_name("disc", 0, name, sizeof(name)) != nullptr)
		file = name;
	if (FileSystem::FileExists(file))
	{
		const ProgramKind kind = ClassifyProgram(file);
		if (kind == ProgramKind::Executable)
		{
			ElfObject elf;
			Error error;
			if (elf.OpenFile(file, false, &error))
			{
				crc = elf.GetCRC();
				read = true;
			}
		}
		else if (kind != ProgramKind::IopModule)
		{
			Error error;
			CDVD = &CDVDapi_Iso;
			if (CDVD->open(file, &error))
			{
				DoCDVDdetectDiskType();
				cdvdGetDiscInfo(&serial, nullptr, nullptr, &crc, nullptr);
				DoCDVDclose();
				read = true;
			}
		}
	}
	size_t count = 0;
	const std::string settings = read ? PatchSettingsJson(serial, crc, &count) : "[]";
	char note[384];
	if (!read)
		snprintf(note, sizeof(note), "suggest.unreadable");
	else if (count == 0)
		snprintf(note, sizeof(note), "suggest.no_patches" TEXT_ARG "%s" TEXT_ARG "%08X",
			serial.empty() ? "suggest.no_serial" : serial.c_str(), crc);
	else
		snprintf(note, sizeof(note),
			"suggest.patches" TEXT_ARG "%zu" TEXT_ARG "%s" TEXT_ARG "%08X",
			count, serial.empty() ? "suggest.no_serial" : serial.c_str(), crc);
	answer = "{\"values\":{},\"note\":" + JsonQuote(note) + ",\"settings\":" + settings + "}";
	return answer.c_str();
}

/* The shape of the picture, when a patch says what it is (a widescreen patch's
 * gsaspectratio=16:9, applied by Patch::ApplyPatchSettingOverrides); 0, which
 * leaves the package's own shape, otherwise. */
ECL_EXPORT int GetDisplayAspectX(void)
{
	const float ratio = EmuConfig.CurrentCustomAspectRatio;
	return g_loaded && ratio > 0.f ? (int)(ratio * 10000.f + 0.5f) : 0;
}
ECL_EXPORT int GetDisplayAspectY(void)
{
	return g_loaded && EmuConfig.CurrentCustomAspectRatio > 0.f ? 10000 : 0;
}

ECL_EXPORT int Init(void)
{
	g_loadError[0] = '\0';
	if (!PlanSaveData(g_loadError, sizeof(g_loadError)))
		return 0;

	/* PCSX2 says a great deal about what it is doing, and a core that swallowed
	 * it would be a core nobody can debug. It goes to stderr, where a gate and a
	 * bug report can both find it, and only when the project asks. */
	const bool verbose = wbx_setting_bool("verbose", 0) != 0;
	/* verbose covers the picture too: how each frame is assembled, and which
	 * deinterlacer the machine's own display mode led to (gs-device.cpp). */
	chimera_gs_trace = verbose ? 1 : 0;

	/* Everything the machine is made of is mounted at the root of the guest's
	 * file system: the bios through the firmware channel, the disc through a
	 * file slot. There is nowhere else to look, and nowhere to write.
	 *
	 * These are stated twice on purpose. EmuFolders::LoadConfig rebuilds every
	 * one of them from the settings a moment later, so the assignments below
	 * are what the machine starts with and the "Folders" entries are what it
	 * keeps.
	 */
	EmuFolders::AppRoot = "./";
	EmuFolders::DataRoot = "./";
	EmuFolders::Resources = "./";
	EmuFolders::UserResources = "./";
	EmuFolders::Bios = "./";
	EmuFolders::Settings = "./";
	EmuFolders::MemoryCards = "./";
	EmuFolders::Savestates = "./";
	EmuFolders::Snapshots = "./";
	EmuFolders::Logs = "./";
	EmuFolders::Cheats = "./";
	EmuFolders::Patches = "./";
	EmuFolders::Cache = "./";
	EmuFolders::Covers = "./";
	EmuFolders::GameSettings = "./";
	EmuFolders::Textures = "./";
	EmuFolders::InputProfiles = "./";
	EmuFolders::Videos = "./";

	SettingsInterface* si = ChimeraGetSettings();
	VMManager::SetDefaultSettings(*si, true, true, true, true, true);
	ApplySettings(*si, verbose);
	VMManager::Internal::LoadStartupSettings();

	/* The machine's memory is allocated inside CPUThreadInitialize, before any
	 * settings have reached EmuConfig - so the two decisions that change what
	 * gets allocated have to be made here, by hand, or the sandbox is asked for
	 * four gigabytes of fastmem it does not have. */
	{
		const bool recs = CpuCoreIsRecompiler();
		if (recs && !kHaveRecompilers)
		{
			snprintf(g_loadError, sizeof(g_loadError),
				"the project asks for the recompilers (cpu_core), and this package has none: "
				"PCSX2 has no recompilers for this CPU, only its interpreters");
			return 0;
		}
		EmuConfig.Cpu.Recompiler.EnableFastmem = false;
		EmuConfig.Cpu.Recompiler.EnableEE = recs;
		EmuConfig.Cpu.Recompiler.EnableIOP = recs;
		EmuConfig.Cpu.Recompiler.EnableVU0 = recs;
		EmuConfig.Cpu.Recompiler.EnableVU1 = recs;
	}

#ifdef CHIMERA_ARCADE
	/* Which machine this project is. The board decides the EE and IOP clocks
	 * and owns its own RAM, and both are read while the machine is being
	 * built - so it is put together here, before CPUThreadInitialize, and not
	 * after it. */
	if (const char* failed = SetUpArcadeBoard(verbose))
	{
		snprintf(g_loadError, sizeof(g_loadError), "%s", failed);
		return 0;
	}
#endif

#ifdef CHIMERA_GUEST_VK
	if (s_chimera_vulkan_wanted && !s_chimera_vulkan_bridge)
	{
		snprintf(g_loadError, sizeof(g_loadError),
			"error.no_vulkan_bridge");
		return 0;
	}
#endif

	if (!VMManager::Internal::CPUThreadInitialize())
	{
		snprintf(g_loadError, sizeof(g_loadError), "error.not_initialised");
		return 0;
	}

	VMManager::ApplySettings();

	/* The per-title database, built HERE rather than where upstream first asks
	 * for it. Two reasons, and both are about the sandbox: it is built before
	 * the guest is sealed, so it costs nothing in every savestate afterwards;
	 * and a machine with no disc still says how many titles it knows, which is
	 * the only way an EMPTY database can be caught before somebody notices a
	 * game misbehaving months later (chimera issue #117). It is compiled in -
	 * waterbox/game-database.cpp - so there is nothing to find and nothing to
	 * fail. */
	GameDatabase::ensureLoaded();

	/* ...and, if the project asked, what it knows about one serial. A machine
	 * with an empty tray can answer that, which is what lets the gate catch an
	 * empty database with no content at all.
	 *
	 * Deliberately NOT declared in waterbox.config: it changes nothing about
	 * the machine, so it is not part of a project and a movie must not carry
	 * it. It is a question put to the core, not a setting. */
	{
		char probe[32] = "";
		if (wbx_setting_str("gamedb_probe", probe, sizeof(probe)) && probe[0] != '\0')
		{
			ChimeraGameDBProbe(probe);
		}
		/* ...and what its patches do to a word of memory, asked after the
		 * first frame (ChimeraPatchProbe) */
		if (!wbx_setting_str("patch_probe", g_patchProbe, sizeof(g_patchProbe)))
			g_patchProbe[0] = '\0';
		g_memcardProbe = wbx_setting_bool("memcard_probe", 0) != 0;
		g_memcardProbeFrame = 0;
		/* ...and which patches PCSX2's patch collection has for one title
		 * (SERIAL:CRC), as the settings the wizard would be given: the patch
		 * table compiled into the core, read back through PCSX2's own reader */
		char pnach[64] = "";
		if (wbx_setting_str("pnach_probe", pnach, sizeof(pnach)) && pnach[0] != '\0')
		{
			const std::string_view q(pnach);
			const size_t colon = q.find(':');
			const std::optional<u32> crc = colon == std::string_view::npos ? std::nullopt
				: StringUtil::FromChars<u32>(q.substr(colon + 1), 16);
			if (!crc.has_value())
				Console.WriteLn(fmt::format("Pnach probe: '{}' is not SERIAL:CRC", q));
			else
			{
				const std::string serial(q.substr(0, colon));
				std::string names;
				for (const Patch::PatchInfo& info : Patch::GetPatchInfo(serial, crc.value(), false, false, nullptr))
					names += (names.empty() ? "" : " | ") + info.name;
				size_t settings = 0;
				PatchSettingsJson(serial, crc.value(), &settings);
				Console.WriteLn(fmt::format("Pnach probe: {} {:08X} files={} settings={}: {}", serial, crc.value(),
					chimera_pnach_count(), settings, names));
			}
		}
	}

	/* The disc, if the project has one. A PS2 with no disc is a PS2 sitting at
	 * its own bios menu, which is a machine worth being able to boot: it is
	 * what proves the core runs before any content exists. */
	/* Two ways a disc arrives, and both must work. A PROJECT names its files,
	 * and the slot map says which is the disc. A rom opened directly - the
	 * frontend's command line, and the way a package is usually tried first -
	 * is mounted under the name waterbox.config gives as "romFile", with no
	 * slot map at all. Handling only the first is a core that works in a
	 * project and boots an empty tray everywhere else, which is exactly what
	 * the first frontend run of this core did. */
	VMBootParameters boot;
	char name[512];
#ifdef CHIMERA_ARCADE
	if (chimera_arcade_present)
	{
		/* A COH-H board boots the program the dongle and the media carry, not
		 * a disc's own boot file: the console's tray is empty and the game
		 * arrives through the board's drive. */
		if (const char* failed = MountArcadeMedia(boot, verbose))
		{
			snprintf(g_loadError, sizeof(g_loadError), "%s", failed);
			return 0;
		}
		char elf[512];
		if (wbx_slot_count("bootelf") > 0
			&& wbx_slot_name("bootelf", 0, elf, sizeof(elf)) != nullptr
			&& FileSystem::FileExists(elf))
		{
			boot.elf_override = elf;
		}
		else
		{
			snprintf(g_loadError, sizeof(g_loadError),
				"error.no_boot_program");
			return 0;
		}

		Error arcadeError;
		if (VMManager::Initialize(boot, &arcadeError) != VMBootResult::StartupSuccess)
		{
			snprintf(g_loadError, sizeof(g_loadError), "%s", arcadeError.GetDescription().c_str());
			return 0;
		}
		DecideFieldRate(verbose);
		if (!ResolveGunBinds(verbose))
			return 0;
		if (const char* failed = SettlePatchSettings())
		{
			snprintf(g_loadError, sizeof(g_loadError), "%s", failed);
			return 0;
		}
		VMManager::SetState(VMState::Running);
		g_loaded = true;
		return 1;
	}
#endif
	const char* file = "disc";
	if (wbx_slot_count("disc") > 0 && wbx_slot_name("disc", 0, name, sizeof(name)) != nullptr)
		file = name;

	if (FileSystem::FileExists(file))
	{
		const ProgramKind kind = ClassifyProgram(file);
		if (kind == ProgramKind::IopModule)
		{
			snprintf(g_loadError, sizeof(g_loadError),
				"error.iop_module" TEXT_ARG "%s",
				file);
			return 0;
		}
		if (kind == ProgramKind::Executable)
		{
			/* A PS2 executable, run directly - which is what a PS2 does when
			 * a disc's own boot file is handed to it, and what every homebrew
			 * and test program in the world ships as. There is no disc in the
			 * tray: the machine boots its bios and is given this to run
			 * instead, which is upstream's elf_override and also what forces
			 * the fast boot it needs. */
			boot.elf_override = file;
			boot.source_type = CDVD_SourceType::NoDisc;
		}
		else
		{
			boot.filename = file;
			boot.source_type = CDVD_SourceType::Iso;
			/* the discs the tray can close on: this one, then the Disc slot's
			 * others in its order */
			snprintf(g_discs[0], sizeof(g_discs[0]), "%s", file);
			g_discCount = 1;
			for (int i = 1; i < wbx_slot_count("disc") && g_discCount < MAX_DISCS; i++)
				if (wbx_slot_name("disc", i, g_discs[g_discCount], sizeof(g_discs[0])) != nullptr)
					g_discCount++;
		}
	}
	else
	{
		/* No disc is a machine too: a console sitting at its own browser. */
		boot.source_type = CDVD_SourceType::NoDisc;
	}

	Error error;
	if (VMManager::Initialize(boot, &error) != VMBootResult::StartupSuccess)
	{
		snprintf(g_loadError, sizeof(g_loadError), "%s", error.GetDescription().c_str());
		return 0;
	}
	/* the machine has read its disc's SYSTEM.CNF by now, or has none */
	DecideFieldRate(verbose);
	/* ...and its USB devices exist, so the gun's controls can be looked up */
	if (!ResolveGunBinds(verbose))
		return 0;
	/* ...and its serial and checksum are known, which name its patches */
	if (const char* failed = SettlePatchSettings())
	{
		snprintf(g_loadError, sizeof(g_loadError), "%s", failed);
		return 0;
	}

	VMManager::SetState(VMState::Running);
	/* Populate the live memory card swap pool from the opened slots and any
	 * extra cards supplied in savedata. */
	for (int slot = 0; slot < 2; slot++)
	{
		const int idx = g_cardInitSlotIdx[slot];
		if (g_cardEnabled[slot] && idx >= 0 && idx < g_cardPoolCount)
		{
			size_t sz = 0;
			if (const u8* img = FileMcd_GetImage(static_cast<uint>(slot), &sz); img && sz > 0)
				g_cardPool[idx].data.assign(img, img + sz);
			else
				g_cardPool[idx].data.assign(PS2_BLANK_CARD_SIZE, 0xFF);
			g_cardInserted[slot] = idx;
			g_cardSelected[slot] = idx;
			g_cardEjected[slot] = false;
		}
	}
	for (int i = 0; i < g_cardPoolCount; i++)
	{
		if (!g_cardPool[i].data.empty())
			continue;
		if (auto loaded = FileSystem::ReadBinaryFile(g_cardPool[i].name); loaded.has_value() && !loaded->empty())
			g_cardPool[i].data = std::move(loaded.value());
		else
			g_cardPool[i].data.assign(PS2_BLANK_CARD_SIZE, 0xFF);
	}
	g_loaded = true;
	return 1;
}

ECL_EXPORT void SetButton(int index, int value)
{
#ifdef CHIMERA_ARCADE
	if (chimera_arcade_present)
	{
		if (index >= 0 && index < ARCADE_BTN_COUNT)
			g_arcadeButtons[index] = value ? 1 : 0;
		return;
	}
#endif
	if (index >= 0 && index < BTN_COUNT)
		g_setButtons[index] = value ? 1 : 0;
	else if (index >= BTN_COUNT && index < BTN_COUNT + CONSOLE_COUNT)
		g_console[index - BTN_COUNT] = value ? 1 : 0;
}

/* WHICH DECLARED CONTROLS THIS MACHINE HAS.
 *
 * waterbox.config declares the union of every device the eight slots can hold,
 * because a declaration is static and cannot know what a project plugged in.
 * The slot settings are read here, so here is where the question is answered.
 *
 * Each list below is the device's OWN Inputs enum (SIO/Pad/Pad*.h, and for the
 * light gun USB/usb-lightgun/guncon2.cpp), which is the same place
 * ApplyInputSlot translates the wire into - so a device that grows a button
 * grows a column, and one that never had a stick never shows one. The wire is
 * untouched: a slot's block is the size it always was and every index in
 * ApplyInputSlot stays where it is. */
static bool WireLiveFor(SlotDevice device, int wire)
{
	switch (device)
	{
		case SlotDevice::DualShock2:
			return wire < BTN_DS2_COUNT;

		case SlotDevice::GunCon2:
			/* a d-pad, Start and Select out of the pad's own block, plus the
			 * six nothing else here has: the trigger, A, B, C, the off-screen
			 * shot and the calibration shot. No face buttons, no shoulders, no
			 * sticks, no analog switch - a GunCon 2 is a gun. */
			return wire <= BTN_SELECT
				|| (wire >= BTN_GUN_TRIGGER && wire <= BTN_GUN_RECALIBRATE);

		case SlotDevice::Guitar:
			/* a strum bar, five frets, and the two the shell still has */
			return wire == BTN_START || wire == BTN_SELECT
				|| wire == BTN_STRUM_UP || wire == BTN_STRUM_DOWN
				|| (wire >= BTN_FRET_GREEN && wire <= BTN_FRET_ORANGE);

		case SlotDevice::Jogcon:
			/* a DualShock 2 without its sticks: no L3, no R3, no analog
			 * button, and a dial where the sticks were */
			return wire <= BTN_R2 && wire != BTN_L3 && wire != BTN_R3
				&& wire != BTN_ANALOG;

		case SlotDevice::Negcon:
			/* a d-pad, its own four buttons, Start, and ONE shoulder each side
			 * - which is what L1 and R1 are here (PadNegcon::PAD_L/PAD_R) */
			return wire <= BTN_RIGHT || wire == BTN_START
				|| wire == BTN_L1 || wire == BTN_R1
				|| (wire >= BTN_NEGCON_A && wire <= BTN_NEGCON_II);

		case SlotDevice::Popn:
			return wire == BTN_START || wire == BTN_SELECT
				|| (wire >= BTN_POP_WHITE_L && wire <= BTN_POP_WHITE_R);

		default: /* nothing plugged in */
			return false;
	}
}

ECL_EXPORT int IsButtonActive(int index)
{
#ifdef CHIMERA_ARCADE
	/* Every switch on the panel is a switch the JVS board has a bit for, so
	 * every one of them is live. Which of them a CABINET was built with is the
	 * loom's business and the game's, not the declaration's. */
	if (chimera_arcade_present)
		return (index >= 0 && index < ARCADE_BTN_COUNT) ? 1 : 0;
#endif
	/* the selector when there is more than one disc to choose from, the tray
	 * when the machine started from a disc */
	if (index == BTN_COUNT + CONSOLE_PREV_DISC || index == BTN_COUNT + CONSOLE_NEXT_DISC)
		return g_discCount > 1 ? 1 : 0;
	if (index == BTN_COUNT + CONSOLE_DISC_SWAP)
		return g_discCount > 0 ? 1 : 0;
	if (index == BTN_COUNT + CONSOLE_MC1_SWAP)
		return g_cardEnabled[0] ? 1 : 0;
	if (index == BTN_COUNT + CONSOLE_PREV_MC1 || index == BTN_COUNT + CONSOLE_NEXT_MC1)
		return (g_cardEnabled[0] && g_cardPoolCount > 1) ? 1 : 0;
	if (index == BTN_COUNT + CONSOLE_MC2_SWAP)
		return g_cardEnabled[1] ? 1 : 0;
	if (index == BTN_COUNT + CONSOLE_PREV_MC2 || index == BTN_COUNT + CONSOLE_NEXT_MC2)
		return (g_cardEnabled[1] && g_cardPoolCount > 1) ? 1 : 0;
	if (index < 0 || index >= BTN_COUNT) return 0;
	for (int slot = 0; slot < PS2_SLOTS; slot++)
	{
		const int base = SlotButtonBase(slot);
		if (index < base + SlotButtons(slot))
			return WireLiveFor(g_slotDevice[slot], index - base) ? 1 : 0;
	}
	return 0;
}

ECL_EXPORT int IsAxisActive(int index)
{
#ifdef CHIMERA_ARCADE
	if (chimera_arcade_present)
		return (index >= 0 && index < ARCADE_AXIS_COUNT) ? 1 : 0;
#endif
	if (index < 0 || index >= AXIS_COUNT) return 0;
	for (int slot = 0; slot < PS2_SLOTS; slot++)
	{
		const int base = SlotAxisBase(slot);
		if (index >= base + SlotAxes(slot)) continue;
		const int wire = index - base;
		switch (g_slotDevice[slot])
		{
			case SlotDevice::DualShock2:
				return wire < AXIS_DS2_COUNT ? 1 : 0;
			case SlotDevice::Jogcon:
				return wire == AXIS_DIAL ? 1 : 0;
			case SlotDevice::Negcon:
				return wire == AXIS_TWIST ? 1 : 0;
			case SlotDevice::Guitar:
				return wire == AXIS_WHAMMY || wire == AXIS_TILT ? 1 : 0;
			case SlotDevice::GunCon2:
				/* where it is pointing, and nothing else: a gun has no stick */
				return wire == AXIS_GUN_X || wire == AXIS_GUN_Y ? 1 : 0;
			default: /* a Pop'n controller is nine buttons and nothing else */
				return 0;
		}
	}
	return 0;
}

ECL_EXPORT void SetAxis(int index, int value)
{
#ifdef CHIMERA_ARCADE
	if (chimera_arcade_present)
	{
		if (index >= 0 && index < ARCADE_AXIS_COUNT)
			g_arcadeAxes[index] = static_cast<int16_t>(value);
		return;
	}
#endif
	if (index >= 0 && index < AXIS_COUNT)
		g_axes[index] = static_cast<int16_t>(value);
}

#ifdef CHIMERA_GUEST_GL
extern "C" uint64_t chimera_gl_context_id(void);

/* The GL objects the OpenGL renderer holds are NAMES a particular GL
 * context handed out, and a whole-machine savestate carries those names
 * into whatever session loads it - where the context that owned them is
 * gone. miniBox answers which context the calls are landing on
 * (chimera_gl_context_id); comparing it with the one these objects came
 * from is the only way to notice - the driver refuses the calls and the
 * guest is never told - and GSreopen's own "we lost the device" path
 * (recreate the device, keep the renderer, so textures re-upload from GS
 * memory) is the rebuild. Zero means "cannot tell" - no bridge, or the
 * softpipe - so nothing moved. Safe here because the GS runs inline
 * (patch 0004), so this is the GL thread and outside any device method.
 *
 * The saved id is in no savestate (ECL_INVISIBLE; Chimera's owner decided
 * this for every core that draws on the card, 2026-12-11). Chimera gives the
 * core a new context, with a new id, after every load, so a state that held
 * the id was different after each load of the same state, and Chimera's
 * turbo states check, which compares states stored after two loads, could
 * not pass on a card. Out of the state, after a load it still holds the id
 * from before the load, which is never the new one; in a fresh process it
 * holds the id that process started with, or 0 with s_chimera_gl_state_loaded
 * set (below): the device is rebuilt either way. */
ECL_INVISIBLE static uint64_t s_chimera_gl_context = 0;

/* ZERO MEANT TWO THINGS, AND ONE OF THEM WAS A LIE (chimera issue 126).
 *
 * The static above starts at 0 and is first written by the check below, which
 * runs at the top of a frame advance. So there is one state in every session
 * that carries 0 while a GS DEVICE ALREADY EXISTS: the greenzone's frame-0
 * anchor, taken right after Init and before the first frame ever ran. Loading
 * it used to read that 0 as "this machine has never held any GL objects,
 * nothing to rebuild" - when what it really means is "this state was taken
 * before the core looked, so it cannot vouch for the objects the device is
 * holding NOW". Those objects are whatever the frames after the anchor left
 * behind: textures resized, render targets deleted and handed out again,
 * framebuffers reattached. The renderer then drew from guest memory that
 * describes frame 0 into driver objects that are as of frame N, and the
 * picture was garbage for the rest of the run - reported on Maximo: Ghosts to
 * Glory as a corrupt screen when the movie is played from frame 0 or 1 and a
 * clean one from frame 2, which is exactly where TAStudio stops reaching for
 * the anchor (it loads the state before the frame it is going to).
 *
 * So the host's word for it is kept instead of guessing from the number: the
 * engine tells every core when the machine's memory has been replaced
 * (StateLoaded), and after that the 0 cannot be trusted. Set AFTER the load,
 * so the load itself cannot wipe the flag. */
static bool s_chimera_gl_state_loaded = false;

/* Which device is drawing: OpenGL's, Vulkan's, or neither (the software
 * renderer). What is said above of OpenGL's names is true of Vulkan's handles,
 * and more so: there a load is always a new device. */
static bool ChimeraOnVulkan()
{
#ifdef CHIMERA_GUEST_VK
	return g_gs_device && g_gs_device->GetRenderAPI() == RenderAPI::Vulkan;
#else
	return false;
#endif
}

static bool ChimeraOnACard()
{
	return g_gs_device && (g_gs_device->GetRenderAPI() == RenderAPI::OpenGL || ChimeraOnVulkan());
}

static uint64_t ChimeraLiveContext()
{
#ifdef CHIMERA_GUEST_VK
	if (ChimeraOnVulkan())
		return s_chimera_vulkan_bridge ? chimera_vk_context_id() : 0;
#endif
	return chimera_gl_context_id();
}

/* THE ID STAYS IN HERE (2026-12-12). The context id is the host's: it is
 * different in every process and after every load, which is why the copy
 * above is in no savestate. But a copy left in a register is not covered by
 * that. Read in FrameAdvance itself (where ChimeraCheckGLContext used to be
 * inlined), the id stayed in a callee-saved register (x20 on aarch64) through
 * VMManager::Execute, and the interpreter's fastjmp_set, which saves those
 * registers, wrote it into intJmpBuf, which is in every state: on aarch64
 * Chimera's turbo states check found those 8 bytes different (this
 * repository's CI, 2026-12-12). x86-64 passed only because the next
 * statement happened to reuse the register.
 *
 * So the id is read, compared and kept only in these two small functions,
 * which are never inlined. Nothing in them is called after the id is read,
 * so it lives only in registers a call does not keep, and it is gone when
 * they return. Their callers learn only what to do. */

/* For the check at the top of a frame: 0 when the calls land on the context
 * the objects came from, or there is no telling; otherwise the live id is
 * kept, and the answer is 1 when the objects came from another context and 2
 * when they came from none. */
__attribute__((noinline)) static int ChimeraTakeLiveContext()
{
	const uint64_t live = ChimeraLiveContext();
	if (live == 0 || live == s_chimera_gl_context)
		return 0;
	const int answer = s_chimera_gl_context != 0 ? 1 : 2;
	s_chimera_gl_context = live;
	return answer;
}

/* For a state being taken: whether the objects are the live context's */
__attribute__((noinline)) static bool ChimeraObjectsAreLive()
{
	const uint64_t live = ChimeraLiveContext();
	return live != 0 && live == s_chimera_gl_context;
}

static void ChimeraCheckGLContext()
{
	if (!ChimeraOnACard())
		return;
	const bool afterLoad = s_chimera_gl_state_loaded;
	s_chimera_gl_state_loaded = false;
	/* the live id is kept from here on (ChimeraTakeLiveContext) */
	const int moved = ChimeraTakeLiveContext();
	if (moved == 0)
		return;
	if (moved == 1 || afterLoad)
	{
		const bool vulkan = ChimeraOnVulkan();
		Console.WriteLn("chimera: the renderer's objects came from another context; rebuilding");
#ifdef CHIMERA_GUEST_VK
		/* until the old device has been let go of (ChimeraOldDeviceGone, which
		 * closing the GS device calls when it has), nothing of Vulkan crosses */
		s_chimera_vulkan_quiet = vulkan;
#endif
		/* After a load the texture cache's render targets are kept and given
		 * back what a state carried of them (gs-shadow.cpp, chimera issue
		 * 190); a rebuild for any other reason has nothing to give them, and
		 * is GSreopen's "we lost the device" as it always was. */
		{
			const FPControlRegisterBackup gs_rounding(FPControlRegister::GetDefault()); /* GS work: see below */
			ChimeraGSShadowRebuild(afterLoad);
		}
#ifdef CHIMERA_GUEST_VK
		s_chimera_vulkan_quiet = false;
#endif
		if (!vulkan)
			while (glGetError() != GL_NO_ERROR) {}
	}
}
#endif

#ifdef CHIMERA_GUEST_VK
/* Closing the GS device says so when the old device is gone (patches: "the
 * Vulkan renderer is Chimera's"): the copies of mapped memory nothing will
 * unmap now are given back, and the calls cross again for the device about
 * to be made. */
extern "C" void ChimeraOldDeviceGone(void)
{
	if (!s_chimera_vulkan_quiet)
		return;
	chimera_vk_forget_mappings();
	s_chimera_vulkan_quiet = false;
}
#endif

/* Told after every load of the machine - a savestate, a branch file, a
 * greenzone restore - with the machine stopped and before it runs again. The
 * only thing this core keeps that a load invalidates is its claim about which
 * GL context its objects came from; see above. */
ECL_EXPORT void StateLoaded(void)
{
#ifdef CHIMERA_GUEST_GL
	s_chimera_gl_state_loaded = true;
	{
		const FPControlRegisterBackup gs_rounding(FPControlRegister::GetDefault());
		ChimeraGSShadowStateLoaded();
	}
#endif
}

/* Told before every state the engine takes, the machine stopped at a frame's
 * end. Under the OpenGL renderer the render targets and the deinterlacer's
 * fields are textures on the card and in no state; they are copied into this
 * core's memory here, and the rebuild after a load gives them back
 * (gs-shadow.cpp). Not when the objects are another context's - a state taken
 * after a load and before the next frame, whose copy is the one the load
 * brought - and not for the softpipe, whose textures are memory already. */
ECL_EXPORT void StateSaving(void)
{
#ifdef CHIMERA_GUEST_GL
	if (!g_loaded || !ChimeraOnACard())
		return;
	if (!ChimeraObjectsAreLive())
		return;
	{
		/* GS WORK DONE FROM HERE HAS THE GS'S ROUNDING TOO. The GS's own
		 * commands get it where they are drained (patch 0004, MTGS.cpp, which
		 * says why: the console's CPU thread rounds toward zero and the GS's
		 * arithmetic is the host's). What this file asks of the renderer
		 * directly - copy the targets out, make them again after a load, read
		 * the frame back - is the same renderer doing the same sums, and a
		 * picture given back after a load must be the one that was drawn. */
		const FPControlRegisterBackup gs_rounding(FPControlRegister::GetDefault());
		ChimeraGSShadowSave();
	}
#endif
}

/* Another question put to the core, like gamedb_probe, and like it not a
 * setting: "SERIAL:CRC:ADDRESS" asks what the compatibility patches of that
 * title do to one word of the console's memory. After the first frame the
 * title's patches are loaded as PCSX2 loads them for a disc - from the
 * database, through its own reader - and applied as it applies them, and the
 * word is printed as it was and as it is. It needs no disc: the memory is the
 * same memory with an empty tray. What it proves is the whole road, from the
 * database compiled into the core to the machine. */

static void ChimeraPatchProbe(void)
{
	const std::string_view probe(g_patchProbe);
	const size_t a = probe.find(':');
	const size_t b = (a == std::string_view::npos) ? a : probe.find(':', a + 1);
	const std::optional<u32> crc = (b == std::string_view::npos) ? std::nullopt : StringUtil::FromChars<u32>(probe.substr(a + 1, b - a - 1), 16);
	const std::optional<u32> addr = (b == std::string_view::npos) ? std::nullopt : StringUtil::FromChars<u32>(probe.substr(b + 1), 16);
	if (!crc.has_value() || !addr.has_value())
	{
		Console.WriteLn(fmt::format("Patch probe: '{}' is not SERIAL:CRC:ADDRESS", probe));
		return;
	}
	const std::string serial(probe.substr(0, a));
	const u32 before = memRead32(addr.value());
	Patch::ReloadPatches(serial, crc.value(), true, false, false, false);
	Patch::ApplyBootPatches();
	Patch::ApplyVsyncPatches();
	Console.WriteLn(fmt::format("Patch probe: {} {:08X} {:08x} before={:08x} after={:08x}", serial, crc.value(),
		addr.value(), before, memRead32(addr.value())));
}

/* Before the frame runs, with the machine stopped at its vsync. */
static void DiscControls()
{
	const bool prev = g_console[CONSOLE_PREV_DISC] && !g_consoleWas[CONSOLE_PREV_DISC];
	const bool next = g_console[CONSOLE_NEXT_DISC] && !g_consoleWas[CONSOLE_NEXT_DISC];
	memcpy(g_consoleWas, g_console, sizeof(g_console));
	/* PREVIOUS and NEXT choose, and touch no hardware. They wrap both ways. */
	if (g_discCount > 1)
	{
		if (prev)
			g_discSelected = (g_discSelected + g_discCount - 1) % g_discCount;
		if (next)
			g_discSelected = (g_discSelected + 1) % g_discCount;
	}
	/* DISC SWAP is the tray. Held, it is open and the drive has no disc, which
	 * is what a game asking for its next disc waits to see. Released, the
	 * SELECTED disc is in, as PCSX2's own Change Disc puts it in: the tray
	 * reports open for a second, then closes and the drive reads the disc.
	 * How long it stays open first is how long the button is held - the
	 * player's decision, and the movie's. */
	const bool open = g_console[CONSOLE_DISC_SWAP] != 0;
	if (open == g_trayOpen || g_discCount == 0)
		return;
	g_trayOpen = open;
	if (open)
	{
		VMManager::ChangeDisc(CDVD_SourceType::NoDisc, std::string());
		return;
	}
	if (g_discCount > 1 && g_discSelected == g_discWasInserted)
		g_discSelected = (g_discWasInserted + 1) % g_discCount;
	if (VMManager::ChangeDisc(CDVD_SourceType::Iso, g_discs[g_discSelected]))
	{
		g_discWasInserted = g_discSelected;
	}
	else
	{
		/* PCSX2 put back what it had, which is no disc: the tray stays open,
		 * as an empty one, until a disc that opens is chosen */
		g_trayOpen = true;
		fprintf(stderr, "pcsx2: disc %d (%s) will not open; the tray stays empty\n", g_discSelected + 1,
			g_discs[g_discSelected]);
	}
}

static void SyncMemcardPool()
{
	for (int slot = 0; slot < 2; slot++)
	{
		const int idx = g_cardInserted[slot];
		if (idx < 0 || idx >= g_cardPoolCount)
			continue;
		size_t sz = 0;
		if (const u8* img = FileMcd_GetImage(static_cast<uint>(slot), &sz); img && sz > 0)
			g_cardPool[idx].data.assign(img, img + sz);
	}
}

static void MemcardControls()
{
	static const int kPrev[2] = { CONSOLE_PREV_MC1, CONSOLE_PREV_MC2 };
	static const int kNext[2] = { CONSOLE_NEXT_MC1, CONSOLE_NEXT_MC2 };
	static const int kSwap[2] = { CONSOLE_MC1_SWAP, CONSOLE_MC2_SWAP };

	for (int slot = 0; slot < 2; slot++)
	{
		const int wBase = slot * 3;
		const uint8_t curPrev = g_console[kPrev[slot]];
		const uint8_t curNext = g_console[kNext[slot]];
		const uint8_t curSwap = g_console[kSwap[slot]];
		const bool prev = curPrev && !g_mcWas[wBase + 0];
		const bool next = curNext && !g_mcWas[wBase + 1];
		g_mcWas[wBase + 0] = curPrev;
		g_mcWas[wBase + 1] = curNext;
		g_mcWas[wBase + 2] = curSwap;

		if (!g_cardEnabled[slot] || g_cardPoolCount <= 0)
			continue;

		if (g_cardPoolCount > 1)
		{
			if (prev)
				g_cardSelected[slot] = (g_cardSelected[slot] + g_cardPoolCount - 1) % g_cardPoolCount;
			if (next)
				g_cardSelected[slot] = (g_cardSelected[slot] + 1) % g_cardPoolCount;
		}

		const bool eject = curSwap != 0;
		if (eject == g_cardEjected[slot])
			continue;

		SyncMemcardPool();
		g_cardEjected[slot] = eject;
		if (eject)
		{
			FileMcd_ChimeraSetSlot(static_cast<uint>(slot), nullptr, 0, nullptr);
			g_cardInserted[slot] = -1;
			continue;
		}

		const int sel = g_cardSelected[slot];
		const int other = 1 - slot;
		if (sel >= 0 && sel < g_cardPoolCount && g_cardInserted[other] != sel)
		{
			FileMcd_ChimeraSetSlot(static_cast<uint>(slot),
				g_cardPool[sel].data.data(), g_cardPool[sel].data.size(), g_cardPool[sel].name);
			g_cardInserted[slot] = sel;
		}
		else
		{
			FileMcd_ChimeraSetSlot(static_cast<uint>(slot), nullptr, 0, nullptr);
			g_cardInserted[slot] = -1;
		}
	}
}

ECL_EXPORT void FrameAdvance(uint64_t packed)
{
	/* Two input channels, and a frame is the UNION of them: the first 64
	 * buttons arrive packed in this call, while the gate harness (and any
	 * controller wider than 64) drives SetButton.
	 *
	 * EIGHT SLOTS IS WIDER THAN 64. Shifting a uint64_t by 64 or more is
	 * undefined, not zero, so the packed channel stops where it runs out and
	 * the rest of the wire is SetButton's alone - which is what Chimera uses
	 * for a controller this wide anyway. */
	for (int i = 0; i < BTN_COUNT; i++)
		g_buttons[i] = g_setButtons[i] || (i < 64 && ((packed >> i) & 1));

	g_inputRead = 0;
	g_nsamples = 0;

	if (!g_loaded)
		return;

#ifdef CHIMERA_ARCADE
	if (!chimera_arcade_present)
#endif
	{
		DiscControls();
		MemcardControls();
	}
	ApplyInput();
	ChimeraAdvanceClock();

	/* One frame: arm PCSX2's own frame advance, run, and return when the next
	 * vsync boundary pauses the machine. */
#ifdef CHIMERA_GUEST_GL
	ChimeraCheckGLContext();
	{
		const FPControlRegisterBackup gs_rounding(FPControlRegister::GetDefault());
		ChimeraGSShadowFrameBegins();
	}
#endif
	VMManager::FrameAdvance(1);
	VMManager::Execute();

	for (int slot = 0; slot < 2; slot++)
	{
		const u32 cur = FileMcd_GetActivity(static_cast<uint>(slot));
		g_cardActivityNow[slot] = (cur != g_cardActivityPrev[slot]) ? 1 : 0;
		g_cardActivityPrev[slot] = cur;
	}

	/* A renderer on a card whose readback changes this core's memory reads
	 * its picture back on every frame, shown or not: see ChimeraGSReadFrame
	 * (gs-device.cpp). */
	{
		const FPControlRegisterBackup gs_rounding(FPControlRegister::GetDefault()); /* GS work: see StateSaving */
		ChimeraGSReadFrame();
	}

	if (g_patchProbe[0] != '\0')
	{
		ChimeraPatchProbe();
		g_patchProbe[0] = '\0';
	}
	if (g_memcardProbe)
	{
		u8 b0[16] = {}, b1[16] = {};
		const int p0 = FileMcd_IsPresent(0, 0) ? 1 : 0;
		const int p1 = FileMcd_IsPresent(1, 0) ? 1 : 0;
		if (p0) FileMcd_Read(0, 0, b0, 0, 16);
		if (p1) FileMcd_Read(1, 0, b1, 0, 16);
		fprintf(stderr, "Memcard probe f=%d s1=%d:%02x:%.16s s2=%d:%02x:%.16s\n",
			g_memcardProbeFrame,
			p0, mcds[0][0].term, p0 ? reinterpret_cast<const char*>(b0) : "ABSENT",
			p1, mcds[1][0].term, p1 ? reinterpret_cast<const char*>(b1) : "ABSENT");
		g_memcardProbeFrame++;
	}

	g_nsamples = ChimeraAudioPull(g_soundOut, MAX_SAMPLES);
}

/* The picture, out of the device made of memory. A frame the machine never
 * presented leaves the last one standing, which is what the hardware does too:
 * the video circuits keep scanning out whatever is in the frame buffer.
 */
/* Turbo (optional guest ABI group): while off the core must produce no picture
 * and must otherwise be exactly the machine it would have been. run-gate.sh's
 * turbo leg is the proof - half a run undrawn leaves the same machine, and the
 * same pictures once drawing resumes. */
ECL_EXPORT void SetRenderingEnabled(int on) { chimera_render_enabled = on != 0; }

ECL_EXPORT uint32_t* GetVideoBgra(void)
{
	const u8* bits = nullptr;
	int pitch = 0, width = 0, height = 0;
	const FPControlRegisterBackup gs_rounding(FPControlRegister::GetDefault()); /* GS work: see StateSaving */
	if (!ChimeraGSGetFrame(&bits, &pitch, &width, &height))
		return g_video;

	/* a frame still bigger than the buffer is shrunk to fit, a pixel in every step */
	const int step = std::max(1, std::max((width + MAX_WIDTH - 1) / MAX_WIDTH, (height + MAX_HEIGHT - 1) / MAX_HEIGHT));
	width /= step;
	height /= step;
	g_videoWidth = width;
	g_videoHeight = height;

	/* The GS device holds RGBA8; a frontend takes BGRA. */
	for (int y = 0; y < height; y++)
	{
		const uint32_t* src = reinterpret_cast<const uint32_t*>(bits + static_cast<size_t>(y) * step * pitch);
		uint32_t* dst = &g_video[static_cast<size_t>(y) * width];
		for (int x = 0; x < width; x++)
		{
			const uint32_t p = src[x * step];
			dst[x] = (p & 0xFF00FF00u) | ((p & 0x00FF0000u) >> 16) | ((p & 0x000000FFu) << 16);
		}
	}

	return g_video;
}

ECL_EXPORT int GetVideoWidth(void) { return g_videoWidth; }
ECL_EXPORT int GetVideoHeight(void) { return g_videoHeight; }

ECL_EXPORT int16_t* GetAudio(void) { return g_soundOut; }
ECL_EXPORT int GetAudioSampleCount(void) { return g_nsamples; }

/* The field rate, as an exact ratio: an NTSC PS2 scans out at 60000/1001 Hz,
 * a PAL one at 50. The frontend asks once, after Init, before the game has
 * programmed the GS - so the answer comes from what is known then: the video
 * mode the disc declares in SYSTEM.CNF, or, with no disc to say, the region
 * of the bios the machine boots (Europe and Russia are PAL consoles). A game
 * that later switches modes (a PAL60 option) is not followed; the rate the
 * movie cites is the machine's, not the game's. Answering 60 for every
 * machine ran a PAL game a fifth too fast, and its audio a fifth too high
 * (issue #31). */
static int g_vsyncNum = 60000;
static int g_vsyncDen = 1001;

static void DecideFieldRate(bool verbose)
{
	bool pal = false;
	const char* why = "NTSC";
	if (!cdvdDiscVideoMode.empty())
	{
		pal = cdvdDiscVideoMode == "PAL";
		why = pal ? "the disc says PAL" : "the disc says NTSC";
	}
	else
	{
		/* the setting's value names the dump: ps2-0220e-20060210 - the letter
		 * after the version is the region. OpenPS2BIOS (openps2bios-0.2) is
		 * an American console: its ROMVER is 0002AD20261017 */
		char bios[64] = "";
		wbx_setting_str("bios", bios, sizeof(bios));
		const char region = strncmp(bios, "ps2-", 4) == 0 && strlen(bios) > 8 ? bios[8] : 'a';
		pal = region == 'e' || region == 'r';
		why = pal ? "no disc; a PAL-region bios" : "no disc; an NTSC-region bios";
	}
	g_vsyncNum = pal ? 50 : 60000;
	g_vsyncDen = pal ? 1 : 1001;
	if (verbose)
		fprintf(stderr, "chimera: field rate %d/%d (%s)\n", g_vsyncNum, g_vsyncDen, why);
}

ECL_EXPORT int GetVsyncNumerator(void) { return g_vsyncNum; }
ECL_EXPORT int GetVsyncDenominator(void) { return g_vsyncDen; }

ECL_EXPORT int InputWasRead(void) { return g_inputRead; }

/* ---------------------------------------------------------------------------
 * Memory domains: the machine's memory as a watch window and a movie see it.
 *
 * A PS2 has two computers in it. The EE is the main one with 32MB; the IOP is
 * a PS1 with 2MB that handles the disc, the controllers and the sound. Both
 * matter to a tool-assisted run, and so does the scratchpad, which is where
 * the EE keeps what it is working on right now.
 */
struct Domain
{
	const char* name;
	uint8_t* (*ptr)();
	int64_t (*size)();
};

static uint8_t* EeRamPtr() { return eeMem ? eeMem->Main : nullptr; }
static int64_t EeRamSize() { return Ps2MemSize::MainRam; }
static uint8_t* IopRamPtr() { return iopMem ? iopMem->Main : nullptr; }
static int64_t IopRamSize() { return Ps2MemSize::IopRam; }
static uint8_t* ScratchPtr() { return eeMem ? eeMem->Scratch : nullptr; }
static int64_t ScratchSize() { return Ps2MemSize::Scratch; }
static uint8_t* Vu0Ptr() { return reinterpret_cast<uint8_t*>(vuRegs[0].Mem); }
static int64_t Vu0Size() { return 0x1000; }
static uint8_t* Vu1Ptr() { return reinterpret_cast<uint8_t*>(vuRegs[1].Mem); }
static int64_t Vu1Size() { return 0x4000; }

static const Domain g_domains[] = {
	{"EE RAM", EeRamPtr, EeRamSize},
	{"IOP RAM", IopRamPtr, IopRamSize},
	{"EE Scratchpad", ScratchPtr, ScratchSize},
	{"VU0 RAM", Vu0Ptr, Vu0Size},
	{"VU1 RAM", Vu1Ptr, Vu1Size},
};
#define DOMAIN_COUNT ((int)(sizeof(g_domains) / sizeof(g_domains[0])))

ECL_EXPORT int GetMemoryDomainCount(void) { return DOMAIN_COUNT; }

ECL_EXPORT const char* GetMemoryDomainName(int which)
{
	return (which >= 0 && which < DOMAIN_COUNT) ? g_domains[which].name : nullptr;
}

ECL_EXPORT uint8_t* GetMemoryDomainPtr(int which)
{
	return (which >= 0 && which < DOMAIN_COUNT) ? g_domains[which].ptr() : nullptr;
}

ECL_EXPORT int64_t GetMemoryDomainSize(int which)
{
	return (which >= 0 && which < DOMAIN_COUNT) ? g_domains[which].size() : 0;
}

ECL_EXPORT int GetMemoryDomainWritable(int which)
{
	return (which >= 0 && which < DOMAIN_COUNT) ? 1 : 0;
}

/* ---------------------------------------------------------------------------
 * Save data: the memory cards.
 *
 * A PS2 saves to a memory card, which PCSX2 keeps as a file. A sandboxed core
 * has nowhere to put a file that outlives it, and a movie that depended on a
 * card sitting next to the emulator would not replay anywhere else - so the
 * card is memory (patch 0009) and it travels through Chimera's save-data
 * channel: the frontend mounts what the last run left under the card's name,
 * and takes back what this run wrote.
 *
 * Only slots with a card in them are reported. An empty slot has nothing to
 * save, which is different from saving an empty card.
 */
/* What this machine persists, in order: the cards that are actually in a slot,
 * and then the console's own memory. An empty slot has nothing to save, which
 * is not the same as saving an empty card. */
struct SaveData
{
	const char* name;
	const uint8_t* data;
	int64_t size;
};

static int CollectSaveData(SaveData* out, int max)
{
	int count = 0;

#ifdef CHIMERA_ARCADE
	const bool isArcade = chimera_arcade_present != 0;
#else
	const bool isArcade = false;
#endif
	if (!isArcade && g_cardPoolCount > 0)
	{
		SyncMemcardPool();
		for (int i = 0; i < g_cardPoolCount && count < max; i++)
		{
			if (!g_cardPool[i].data.empty())
				out[count++] = {g_cardPool[i].name, g_cardPool[i].data.data(),
					static_cast<int64_t>(g_cardPool[i].data.size())};
		}
		for (int slot = 2; slot < PS2_SLOTS && count < max; slot++)
		{
			size_t size = 0;
			const u8* image = FileMcd_GetImage(static_cast<uint>(slot), &size);
			if (!image)
				continue;
			out[count++] = {CardExportName(slot), image, static_cast<int64_t>(size)};
		}
	}
	else
	{
		for (int slot = 0; slot < PS2_SLOTS && count < max; slot++)
		{
			size_t size = 0;
			const u8* image = FileMcd_GetImage(static_cast<uint>(slot), &size);
			if (!image)
				continue;
			out[count++] = {CardExportName(slot), image, static_cast<int64_t>(size)};
		}
	}

	if (count < max)
	{
		size_t size = 0;
		const u8* nvram = cdvdGetNVRAM(&size);
		if (nvram)
			out[count++] = {NVRAM_NAME, nvram, static_cast<int64_t>(size)};
	}

#ifdef CHIMERA_ARCADE
	/* ...and what a CABINET remembers when it is switched off: 32KB of
	 * battery-backed settings memory on the NAMCO board, where the coin
	 * settings and the game's own test-menu options live. The fork keeps it in
	 * a file beside the game; here it is save data, so a movie that starts
	 * from a cabinet somebody set up is as reproducible as one that starts
	 * from a blank board. */
	if (chimera_arcade_present && count < max)
		out[count++] = {ARCADE_SRAM_NAME, ChimeraArcadeSramBuffer(),
			static_cast<int64_t>(ChimeraArcadeSramSize())};
#endif

	return count;
}

#define MAX_SAVEDATA (MAX_MEMCARDS + PS2_SLOTS + 2)

/* ---------------------------------------------------------------------------
 * Drive status (disc tray + enabled console memory card slots).
 */
static int DriveKind(int32_t i)
{
	if (!g_loaded || i < 0)
		return -1;
#ifdef CHIMERA_ARCADE
	if (chimera_arcade_present)
		return -1;
#endif
	int k = 0;
	if (g_discCount > 0)
	{
		if (i == k) return 0;
		k++;
	}
	if (g_cardEnabled[0])
	{
		if (i == k) return 1;
		k++;
	}
	if (g_cardEnabled[1])
	{
		if (i == k) return 2;
		k++;
	}
	return -1;
}

ECL_EXPORT int32_t GetDriveCount(void)
{
	if (!g_loaded)
		return 0;
#ifdef CHIMERA_ARCADE
	if (chimera_arcade_present)
		return 0;
#endif
	return (g_discCount > 0 ? 1 : 0) + (g_cardEnabled[0] ? 1 : 0) + (g_cardEnabled[1] ? 1 : 0);
}

ECL_EXPORT const char* GetDriveName(int32_t i)
{
	switch (DriveKind(i))
	{
		case 0: return "DVD";
		case 1: return "Memory Card 1";
		case 2: return "Memory Card 2";
		default: return nullptr;
	}
}

ECL_EXPORT int32_t GetDriveLight(int32_t i)
{
	switch (DriveKind(i))
	{
		case 1: return g_cardActivityNow[0];
		case 2: return g_cardActivityNow[1];
		default: return 0;
	}
}

ECL_EXPORT int32_t GetDriveMediaCount(int32_t i)
{
	switch (DriveKind(i))
	{
		case 0: return g_discCount;
		case 1:
		case 2: return g_cardPoolCount;
		default: return 0;
	}
}

ECL_EXPORT const char* GetDriveMediaName(int32_t i, int32_t m)
{
	switch (DriveKind(i))
	{
		case 0: return (m >= 0 && m < g_discCount) ? g_discs[m] : nullptr;
		case 1:
		case 2: return (m >= 0 && m < g_cardPoolCount) ? g_cardPool[m].name : nullptr;
		default: return nullptr;
	}
}

ECL_EXPORT int32_t GetDriveMediaSelected(int32_t i)
{
	switch (DriveKind(i))
	{
		case 0: return g_discSelected;
		case 1: return g_cardSelected[0];
		case 2: return g_cardSelected[1];
		default: return -1;
	}
}

ECL_EXPORT int32_t GetDriveMediaInserted(int32_t i)
{
	switch (DriveKind(i))
	{
		case 0: return g_trayOpen ? -1 : g_discWasInserted;
		case 1: return g_cardInserted[0];
		case 2: return g_cardInserted[1];
		default: return -1;
	}
}

static int SaveDataAt(int32_t i, SaveData* item)
{
	SaveData items[MAX_SAVEDATA];
	const int count = CollectSaveData(items, MAX_SAVEDATA);
	if (i < 0 || i >= count)
		return 0;
	*item = items[i];
	return 1;
}

ECL_EXPORT int32_t GetSaveDataFileCount(void)
{
	SaveData items[MAX_SAVEDATA];
	return CollectSaveData(items, MAX_SAVEDATA);
}

ECL_EXPORT const char* GetSaveDataFileName(int32_t i)
{
	SaveData item;
	return SaveDataAt(i, &item) ? item.name : nullptr;
}

ECL_EXPORT int64_t GetSaveDataFileSize(int32_t i)
{
	SaveData item;
	return SaveDataAt(i, &item) ? item.size : 0;
}

ECL_EXPORT const uint8_t* GetSaveDataFileBuffer(int32_t i)
{
	SaveData item;
	return SaveDataAt(i, &item) ? item.data : nullptr;
}

/* ---------------------------------------------------------------------------
 * The GPU bridge (experiment; see waterbox/gl-bridge.h).
 *
 * The host registers one callback with the sandbox and hands its guest-visible
 * address here BEFORE Init, because the renderer is chosen during Init and the
 * choice depends on whether a GPU is on offer. Without this call - which is
 * every ordinary run - the softpipe draws and nothing here is entered.
 *
 * A machine drawn this way is not the deterministic one. The GPU is outside the
 * sandbox, outside the savestate, and different on every machine; a movie
 * recorded against it carries no promise that it replays. That is the trade the
 * setting names, and it is the frontend's job to say so out loud.
 */
#ifdef CHIMERA_GUEST_GL
ECL_EXPORT void SetGpuBridge(uint64_t addr)
{
	if (!chimera_gl_bridge_start((chimera_gl_bridge_fn_t)addr))
		fprintf(stderr, "chimera: the GPU bridge was offered and refused\n");
}
#endif

/* The same seam, for Vulkan: handed over before Init by a frontend whose
 * computer has a Vulkan driver. A core that exports both is handed both, and
 * the Renderer setting decides which is used ("vulkan-hw"). */
#ifdef CHIMERA_GUEST_VK
ECL_EXPORT void SetVulkanBridge(uint64_t addr)
{
	s_chimera_vulkan_host = (chimera_vk_bridge_fn)addr;
	s_chimera_vulkan_bridge = s_chimera_vulkan_host && chimera_vk_install(ChimeraVulkanBridge);
	if (!s_chimera_vulkan_bridge)
		fprintf(stderr, "chimera: the Vulkan bridge was offered and refused\n");
}
#endif

} /* extern "C" */
