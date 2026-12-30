#pragma once

#include <cstdint>
#include <string>

namespace emu {

// Mega Drive six-button pad, in the order used by the control mapping table.
// Three-button games simply ignore X, Y, Z and Mode.
enum Button {
	BTN_UP = 0, BTN_DOWN, BTN_LEFT, BTN_RIGHT,
	BTN_A, BTN_B, BTN_C,
	BTN_X, BTN_Y, BTN_Z,
	BTN_START, BTN_MODE,
	BTN_COUNT
};

// Layer slots handed to the renderer.  The renderer treats the last slot as
// the sprites, so they stay there; one slot is left unused.
enum Layer {
	LAYER_PLANE_B = 0,
	LAYER_PLANE_A = 1,
	LAYER_WINDOW = 2,
	LAYER_UNUSED = 3,
	LAYER_SPRITES = 4,
	kLayerCount = 5
};

// One finished frame.  `depth` holds, per pixel, the priority value of
// whatever the VDP actually showed there; layer ordering lives in there.
//
// With the layer split on, Plane B, Plane A, the Window and the sprites also
// arrive on their own, which is what lets a displaced layer uncover the one
// behind it instead of smearing.  `layer_priority` is that layer's dominant
// priority value, and zero means the layer was not drawn this frame.
constexpr int kParallaxRows = 512;

struct Frame {
	const uint16_t *pixels = nullptr;   // RGB565
	const uint8_t  *depth  = nullptr;
	int width = 0;
	int height = 0;
	int pitch_pixels = 0;               // stride of all buffers, in pixels
	uint64_t serial = 0;

	bool layered = false;
	const uint16_t *layer_pixels[kLayerCount] = {};
	const uint8_t  *layer_depth[kLayerCount] = {};
	uint8_t layer_priority[kLayerCount] = {};

	// The SNES frontend's Mode 7 ground plane.  The Mega Drive has nothing
	// like it, so these stay off; they are kept so the renderer is shared.
	// Line parallax: for each line of each layer, how fast it scrolls
	// against the reference layer (halved, so 255 is twice as fast) and how
	// sure that estimate is, two bytes per line, kParallaxRows lines per
	// layer.  Null where the core offers none.
	const uint8_t *row_parallax = nullptr;
	int parallax_reference = -1;

	bool mode7 = false;
	const uint8_t *mode7_depth = nullptr;
	bool layer_mode7[kLayerCount] = {};
	const uint8_t *object_depth = nullptr;
	bool object_depth_valid = false;
};

// Serial of the frame written out by the debug dump, or zero if none was.
uint64_t DumpedSerial();

// Frames per second the loaded cartridge runs at: 60 for NTSC, 50 for PAL.
// The display rate is chosen from this, because the console cannot be made
// to run at anything else without altering the speed of the game.
int FramesPerSecond();

// Turns the layer split on or off.
void SetLayerSplit(bool enabled);
bool LayerSplitEnabled();

// --- Save states ------------------------------------------------------------
//
// Slots are per ROM, named after the loaded cartridge.  Requests are carried
// out on the emulation thread between frames.

constexpr int kStateSlots = 10;

void RequestSaveState(int slot);
void RequestLoadState(int slot);

// Whether that slot already holds a saved game.
bool StateExists(int slot);

// A short line describing the last save, load or ROM change, for the menu.
std::string LastStateMessage();

// Goes up by one with every message, so the same text twice still counts.
uint64_t StateMessageSerial();

// Swaps the running cartridge.  Carried out on the emulation thread, like the
// save states; the current game's battery save is written out first.
void RequestLoadRom(const std::string &path);

// `rom_path` may be empty: the core then waits for a cartridge to be chosen
// from the menu.
bool Start(const std::string &base_dir, const std::string &rom_path);

// Whether a cartridge is actually loaded.
bool HasGame();
void Stop();
void SetPaused(bool paused);

// Latest finished frame.  Returns false if nothing new arrived since the
// caller's `since` serial.  The returned pointers stay valid until the next
// AcquireFrame call from the same thread.
bool AcquireFrame(Frame &out, uint64_t since);

void SetButton(Button button, bool pressed);

// Sound options, applied by the emulation thread between frames.
// Mega Drive: chip model 0..2 and the low-pass on or off.  SNES:
// interpolation 0..2 (the second value is unused).
void SetSoundOptions(int first, int second);

// --- automatic look ----------------------------------------------------------
//
// When a game is loaded, its attract demo is run ahead, fast and unseen, to
// see what it does on screen; the result suggests a look.  Kept per ROM, so
// it is only worked out the first time.  Cores without it never publish one.
struct AutoLook {
	std::string rom;          // the ROM it is for
	bool few_layers = false;  // only one or two planes in real use
	bool line_scroll = false; // bands of lines scrolling at their own speeds
	int sprite_volume = 0;    // 0 small sprites ... 2 big ones
	std::string summary;      // a few words for the notice
	bool forced = false;      // asked for by the player: applies over a saved look
	bool found = true;        // false when the demo showed too little
};

// Goes up by one whenever a new result is ready.
uint64_t AutoLookSerial();
AutoLook LastAutoLook();

// True while a demo is being run ahead.
bool Analyzing();

// Studies the demo of the game in play again, now, even if it was done before.
void RequestAutoLook();

// How far it has got, 0..1.
float AnalyzeProgress();

} // namespace emu
