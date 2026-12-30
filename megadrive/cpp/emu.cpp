// The emulation side of Mega Drive 3D: Genesis Plus GX on its own thread,
// handing finished frames, with each layer kept apart, to the renderer.

#include "emu.h"

extern "C" void YM2612Config(int type);
#include "audio.h"
#include "log.h"

extern "C" {
#include "shared.h"
#include "vr_layers.h"
}

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

std::string g_base_dir;

std::string RomStem(const std::string &path)
{
	size_t slash = path.rfind('/');
	std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
	size_t dot = name.rfind('.');
	return dot == std::string::npos ? name : name.substr(0, dot);
}

} // namespace

// Creates the app's data directories.
void MakeDataDirs(const std::string &base)
{
	g_base_dir = base;
	mkdir(base.c_str(), 0775);
	for (const char *name : {"roms", "saves", "states", "system"})
		mkdir((base + "/" + name).c_str(), 0775);
}

namespace emu {
namespace {

// Big enough for anything the core can put out with borders and double
// resolution turned off: 320 wide (256 in H32), at most 240 lines.
constexpr int kMaxW = 512;
constexpr int kMaxH = 480;

// The core's layers, in the order vr_layers.h numbers them, and the frontend
// slot each one goes to.
constexpr int kCoreToSlot[VR_LAYER_COUNT] = {
	LAYER_PLANE_B, LAYER_PLANE_A, LAYER_WINDOW, LAYER_SPRITES
};

struct Buffer {
	std::vector<uint16_t> pixels = std::vector<uint16_t>(kMaxW * kMaxH);
	std::vector<uint8_t>  depth  = std::vector<uint8_t>(kMaxW * kMaxH);
	std::vector<uint16_t> layer_pixels[kLayerCount];
	std::vector<uint8_t>  layer_depth[kLayerCount];
	uint8_t layer_priority[kLayerCount] = {};
	bool layered = false;
	std::vector<uint8_t> parallax = std::vector<uint8_t>(kLayerCount * kParallaxRows * 2);
	int width = 0;
	int height = 0;
	uint64_t serial = 0;

	Buffer()
	{
		for (int layer = 0; layer < kLayerCount; layer++)
		{
			layer_pixels[layer].resize(kMaxW * kMaxH);
			layer_depth[layer].resize(kMaxW * kMaxH);
		}
	}
};

Buffer g_buffers[3];
std::mutex g_frame_mutex;
int g_write_index = 0;    // being filled by the emulation thread
int g_ready_index = -1;   // latest finished frame
int g_read_index = -1;    // handed out to the render thread

std::thread g_thread;
std::atomic<bool> g_running{false};
std::atomic<bool> g_paused{false};
std::atomic<uint64_t> g_serial{0};
std::atomic<bool> g_layer_split{true};
std::atomic<bool> g_has_game{false};
std::atomic<uint32_t> g_pad{0};
std::atomic<int> g_fps{60};

std::atomic<int> g_save_request{-1};
std::atomic<int> g_load_request{-1};
std::mutex g_rom_mutex;
std::string g_rom_request;
std::mutex g_path_mutex;
std::string g_rom_path;    // written on the emulation thread, read on both
std::mutex g_message_mutex;
std::string g_state_message;

// The core's state is large enough that it should not live on a stack.
std::vector<uint8_t> g_state_buffer(STATE_SIZE);

constexpr uint32_t kPadBits[BTN_COUNT] = {
	INPUT_UP, INPUT_DOWN, INPUT_LEFT, INPUT_RIGHT,
	INPUT_A, INPUT_B, INPUT_C,
	INPUT_X, INPUT_Y, INPUT_Z,
	INPUT_START, INPUT_MODE
};

std::string RomPath()
{
	std::lock_guard<std::mutex> lock(g_path_mutex);
	return g_rom_path;
}

std::string SlotPath(int slot)
{
	return g_base_dir + "/states/" + RomStem(RomPath()) + ".gp" + std::to_string(slot);
}

std::string SramPath()
{
	return g_base_dir + "/saves/" + RomStem(RomPath()) + ".srm";
}

std::atomic<uint64_t> g_message_serial{0};

void SetStateMessage(const std::string &message)
{
	std::lock_guard<std::mutex> lock(g_message_mutex);
	g_state_message = message;
	g_message_serial.fetch_add(1);
	LOGI("%s", message.c_str());
}

// Battery saves.  The core keeps them in a fixed 64 KB area whatever the
// cartridge actually has, so that is what gets written and read.
void SaveSram()
{
	if (!g_has_game.load() || !sram.on)
		return;

	if (FILE *file = fopen(SramPath().c_str(), "wb"))
	{
		fwrite(sram.sram, 1, 0x10000, file);
		fclose(file);
	}
}

void LoadSram()
{
	if (!sram.on)
		return;

	if (FILE *file = fopen(SramPath().c_str(), "rb"))
	{
		if (fread(sram.sram, 1, 0x10000, file) == 0)
			LOGW("core: empty battery save");
		fclose(file);
	}
}

void ResetParallax();
void AnalyzeDemo(const std::string &rom);
// The ROM in play, for studying its demo again on request.
std::string g_current_rom;

// Mega Drive games often add up their own ROM at boot and compare the total
// with the checksum in the header, showing a solid red screen if it does not
// match.  A translation or other hack changes the bytes without always
// updating that number.
//
// Correcting it up front is not safe: some games count their own way, and
// "correcting" a header that was right for them stops them booting (Thunder
// Force IV did).  So every ROM starts exactly as it is, the first seconds are
// watched, and only a game that stops on one solid colour is started again
// with the header corrected in memory.  The file is never changed.
void FixChecksum()
{
	if (system_hw != SYSTEM_MD || cart.romsize <= 0x200)
		return;

	// Loaded byteswapped for speed, so a 16-bit read is the word as the
	// 68000 sees it.
	auto word = [](uint32_t address) {
		return *reinterpret_cast<const uint16_t *>(cart.rom + address);
	};

	// Most games count from just past the header to the end address the
	// header gives.  Sega's own routine, though, often has the end written
	// into the code instead (Dynamite Headdy stops at 0x60000):
	//
	//     move.l #end,d0 / moveq #0,d1 / add.w (a0)+,d1 / cmp.l a0,d0 / bhs
	//
	// so that routine is looked for first, near the start of the program.
	uint32_t end = (static_cast<uint32_t>(word(0x1A4)) << 16) | word(0x1A6);
	for (uint32_t address = 0x208; address + 6 < 0x4000 &&
	                               address + 6 < static_cast<uint32_t>(cart.romsize);
	     address += 2)
		if (word(address) == 0xD258 && word(address + 2) == 0xB088 &&
		    word(address + 4) == 0x64FA && word(address - 2) == 0x7200 &&
		    word(address - 8) == 0x203C)
		{
			end = (static_cast<uint32_t>(word(address - 6)) << 16) | word(address - 4);
			LOGI("core: the game checks its ROM up to %06x", end);
			break;
		}

	if (end < 0x200 || end + 1 >= static_cast<uint32_t>(cart.romsize))
		end = cart.romsize - 2;

	// The loop adds the word at a0 and goes on while end >= a0, so the word
	// at `end` itself is counted.
	uint16_t sum = 0;
	for (uint32_t address = 0x200; address <= end; address += 2)
		sum += word(address);

	const uint16_t stored = word(0x18E);
	if (stored == sum)
		return;

	*reinterpret_cast<uint16_t *>(cart.rom + 0x18E) = sum;
	LOGI("core: header checksum %04x corrected to %04x", stored, sum);
}

// Boot watch: frames left to watch, and how long the picture has been one
// solid colour.
int g_boot_watch = 0;
int g_solid_frames = 0;
uint16_t g_solid_colour = 0;
bool g_checksum_fixed = false;

bool LoadGame(const std::string &path, bool fix_checksum = false)
{
	if (g_has_game.load())
	{
		SaveSram();
		audio_shutdown();
	}
	g_has_game.store(false);

	std::vector<char> name(path.begin(), path.end());
	name.push_back('\0');
	if (!load_rom(name.data()))
	{
		LOGE("core: cannot load %s", path.c_str());
		return false;
	}

	{
		std::lock_guard<std::mutex> lock(g_path_mutex);
		g_rom_path = path;
	}

	if (fix_checksum)
		FixChecksum();
	g_checksum_fixed = fix_checksum;
	g_boot_watch = fix_checksum ? 0 : 60 * 12;
	g_solid_frames = 0;

	audio_init(audio::kSampleRate, 0);
	system_init();
	LoadSram();
	system_reset();

	g_fps.store(vdp_pal ? 50 : 60);
	ResetParallax();
	g_has_game.store(true);

	const char *title = rominfo.international[0] && rominfo.international[0] != ' '
		? rominfo.international : rominfo.domestic;
	LOGI("core: loaded %s (%s), system 0x%02x, %d Hz", path.c_str(), title,
	     system_hw, g_fps.load());
	return true;
}

// Runs on the emulation thread, between frames.
void ServiceRomRequest()
{
	std::string path;
	{
		std::lock_guard<std::mutex> lock(g_rom_mutex);
		path.swap(g_rom_request);
	}

	if (path.empty())
		return;

	const size_t slash = path.rfind('/');
	const std::string name = slash == std::string::npos ? path : path.substr(slash + 1);

	const bool loaded = LoadGame(path);
	SetStateMessage(loaded ? "Loaded " + name : "Could not load " + name);
	if (loaded)
	{
		g_current_rom = path;
		AnalyzeDemo(path);
	}
}

void ServiceStateRequests()
{
	int slot = g_save_request.exchange(-1);
	if (slot >= 0 && g_has_game.load())
	{
		const int size = state_save(g_state_buffer.data());
		bool ok = false;
		if (size > 0)
			if (FILE *file = fopen(SlotPath(slot).c_str(), "wb"))
			{
				ok = fwrite(g_state_buffer.data(), 1, size, file) == static_cast<size_t>(size);
				fclose(file);
			}

		SetStateMessage(ok ? "Saved to slot " + std::to_string(slot)
		                   : "Could not save slot " + std::to_string(slot));
	}

	slot = g_load_request.exchange(-1);
	if (slot >= 0 && g_has_game.load())
	{
		FILE *file = fopen(SlotPath(slot).c_str(), "rb");
		if (!file)
		{
			SetStateMessage("Slot " + std::to_string(slot) + " is empty");
			return;
		}

		const size_t size = fread(g_state_buffer.data(), 1, g_state_buffer.size(), file);
		fclose(file);

		const bool ok = size > 0 && state_load(g_state_buffer.data()) > 0;
		SetStateMessage(ok ? "Loaded slot " + std::to_string(slot)
		                   : "Could not load slot " + std::to_string(slot));
	}
}

// --- line parallax -------------------------------------------------------------
//
// Games scroll bands of Plane B (and sometimes Plane A) at different speeds to
// fake depth: clouds slowly, hills faster, the ground with the camera.  The
// speed of each line against Plane A's own says how far away it is meant to
// be.  It can only be measured while the scene moves, so the estimate is
// kept, and firmed up, over frames.

struct LineEstimate {
	float speed = 1.0f;       // against Plane A: 0 still, 1 the same, 2 twice
	float confidence = 0.0f;
};

LineEstimate g_line_estimate[2][VR_MAX_LINES];   // [0] Plane B, [1] Plane A
uint16_t g_last_scroll[2][VR_MAX_LINES];
bool g_have_last_scroll = false;

void ResetParallax()
{
	for (auto &plane : g_line_estimate)
		for (auto &line : plane)
			line = LineEstimate();
	g_have_last_scroll = false;
}

void UpdateParallax(int height)
{
	const int lines = std::min(height, VR_MAX_LINES);
	if (lines <= 0)
		return;
	const uint16_t *now[2] = {vr_layers.scroll_b, vr_layers.scroll_a};

	if (g_have_last_scroll)
	{
		// Wrapping 16-bit differences: games keep the camera position there.
		int16_t moved[2][VR_MAX_LINES];
		for (int plane = 0; plane < 2; plane++)
			for (int line = 0; line < lines; line++)
				moved[plane][line] = static_cast<int16_t>(now[plane][line] - g_last_scroll[plane][line]);

		// The camera's speed: what most of Plane A does.
		int16_t sorted[VR_MAX_LINES];
		std::copy(moved[1], moved[1] + lines, sorted);
		std::nth_element(sorted, sorted + lines / 2, sorted + lines);
		const float camera = sorted[lines / 2];

		if (std::fabs(camera) >= 1.0f && std::fabs(camera) <= 48.0f)
			for (int plane = 0; plane < 2; plane++)
				for (int line = 0; line < lines; line++)
				{
					const int step = moved[plane][line];
					if (std::abs(step) > 64)
						continue;   // a jump, not a scroll: a scene change

					float speed = step / camera;
					if (speed < -0.25f || speed > 2.5f)
						continue;   // moving against the camera: not parallax

					// Plane A only ever comes forward: its still lines are
					// usually a status bar, not something far away.
					speed = std::clamp(speed, plane == 1 ? 1.0f : 0.0f, 2.0f);

					LineEstimate &estimate = g_line_estimate[plane][line];
					estimate.speed += (speed - estimate.speed) * 0.12f;
					estimate.confidence = std::min(1.0f, estimate.confidence + 0.06f);
				}
	}

	for (int plane = 0; plane < 2; plane++)
		std::copy(now[plane], now[plane] + lines, g_last_scroll[plane]);
	g_have_last_scroll = true;
}

void FillParallax(Buffer &buf, int height)
{
	std::fill(buf.parallax.begin(), buf.parallax.end(), 0);
	const int lines = std::min(height, VR_MAX_LINES);
	const int slots[2] = {LAYER_PLANE_B, LAYER_PLANE_A};

	for (int plane = 0; plane < 2; plane++)
	{
		uint8_t *row = buf.parallax.data() + slots[plane] * kParallaxRows * 2;
		for (int line = 0; line < lines; line++)
		{
			const LineEstimate &estimate = g_line_estimate[plane][line];
			row[line * 2] = static_cast<uint8_t>(std::clamp(estimate.speed * 0.5f, 0.0f, 1.0f) * 255.0f + 0.5f);
			row[line * 2 + 1] = static_cast<uint8_t>(estimate.confidence * 255.0f + 0.5f);
		}
	}
}

// --- automatic look -----------------------------------------------------------

std::mutex g_auto_mutex;
AutoLook g_auto_look;
std::atomic<uint64_t> g_auto_serial{0};
std::atomic<bool> g_analyzing{false};
std::atomic<bool> g_redo_auto{false};
bool g_forced_auto = false;
std::atomic<float> g_analyze_progress{0.0f};

std::string AutoLookPath(const std::string &rom)
{
	return g_base_dir + "/looks/" + RomStem(rom) + ".auto";
}

void PublishAutoLook(const AutoLook &look)
{
	std::lock_guard<std::mutex> lock(g_auto_mutex);
	g_auto_look = look;
	g_auto_serial.fetch_add(1);
}

bool LoadCachedAutoLook(const std::string &rom, AutoLook &look)
{
	FILE *file = fopen(AutoLookPath(rom).c_str(), "r");
	if (!file)
		return false;

	int few = 0, bands = 0, sprites = 0;
	char summary[256] = "";
	const int read = fscanf(file, "%d %d %d %255[^\n]", &few, &bands, &sprites, summary);
	fclose(file);
	if (read < 3)
		return false;

	look.rom = rom;
	look.few_layers = few != 0;
	look.line_scroll = bands != 0;
	look.sprite_volume = std::clamp(sprites, 0, 2);
	look.summary = summary;
	return true;
}

void SaveCachedAutoLook(const AutoLook &look)
{
	mkdir((g_base_dir + "/looks").c_str(), 0775);
	if (FILE *file = fopen(AutoLookPath(look.rom).c_str(), "w"))
	{
		fprintf(file, "%d %d %d %s\n", look.few_layers ? 1 : 0, look.line_scroll ? 1 : 0,
		        look.sprite_volume, look.summary.c_str());
		fclose(file);
	}
}

// Runs the game ahead with nobody at the controls: past the logos and the
// title, into the attract demo that almost every Mega Drive game plays by
// itself.  Nothing is shown or heard, and the game is put back exactly where
// it was afterwards.
void AnalyzeDemo(const std::string &rom)
{
	AutoLook look;
	if (LoadCachedAutoLook(rom, look))
	{
		PublishAutoLook(look);
		return;
	}

	if (system_hw != SYSTEM_MD)
		return;

	g_analyze_progress.store(0.0f);
	g_analyzing.store(true);

	std::vector<uint8_t> saved(STATE_SIZE);
	const int saved_size = state_save(saved.data());

	// Scratch pictures, so nothing reaches the screen.
	static std::vector<uint16_t> pixels(kMaxW * kMaxH);
	static std::vector<uint16_t> layer_pixels[VR_LAYER_COUNT];
	static std::vector<uint8_t> layer_cover[VR_LAYER_COUNT];
	static std::vector<uint8_t> depth(kMaxW * kMaxH);
	for (int layer = 0; layer < VR_LAYER_COUNT; layer++)
	{
		layer_pixels[layer].resize(kMaxW * kMaxH);
		layer_cover[layer].resize(kMaxW * kMaxH);
		vr_layers.rgb[layer] = layer_pixels[layer].data();
		vr_layers.cover[layer] = layer_cover[layer].data();
	}
	bitmap.data = reinterpret_cast<uint8 *>(pixels.data());
	bitmap.pitch = kMaxW * sizeof(uint16_t);
	vr_layers.enabled = 1;
	vr_layers.pitch = kMaxW;
	vr_layers.max_lines = kMaxH;
	vr_layers.depth = depth.data();

	// About a minute of game, or eight seconds of real time, whichever ends
	// first.  The opening seconds are logos and are not counted.
	constexpr int kFrames = 60 * 60;
	constexpr int kSkip = 60 * 4;
	const auto started = std::chrono::steady_clock::now();

	double plane_share[VR_LAYER_COUNT] = {};
	int counted = 0, banded = 0, frames = 0;
	static int16_t samples[4096 * 2];

	for (int frame = 0; frame < kFrames; frame++, frames++)
	{
		vr_layers.frame_ok = 1;
		memset(vr_layers.used, 0, sizeof(vr_layers.used));
		system_frame_gen(0);
		audio_update(samples);   // drained and thrown away

		if ((frame & 15) == 0)
		{
			// Whichever runs out first: the frames or the time allowed.
			const float by_time = std::chrono::duration<float>(
				std::chrono::steady_clock::now() - started).count() / 8.0f;
			const float by_frames = static_cast<float>(frame) / kFrames;
			g_analyze_progress.store(std::min(1.0f, std::max(by_time, by_frames)));
			if (by_time >= 1.0f)
				break;
		}

		const int width = std::min(bitmap.viewport.w, kMaxW);
		const int height = std::min(bitmap.viewport.h, kMaxH);
		if (frame < kSkip || !vr_layers.frame_ok || width <= 0 || height <= 0 ||
		    !(reg[1] & 0x40))
			continue;

		const double area = static_cast<double>(width) * height;
		int drawn = 0;
		for (int layer = 0; layer < VR_LAYER_COUNT; layer++)
			drawn += vr_layers.used[layer];
		if (drawn < area * 0.2)
			continue;   // a mostly empty screen says nothing

		for (int layer = 0; layer < VR_LAYER_COUNT; layer++)
			plane_share[layer] += vr_layers.used[layer] / area;
		counted++;

		// Bands: Plane B scrolled by several different amounts down the
		// screen.
		int changes = 0;
		for (int line = 1; line < std::min(height, VR_MAX_LINES); line++)
			if (vr_layers.scroll_b[line] != vr_layers.scroll_b[line - 1])
				changes++;
		if (changes >= 4)
			banded++;
	}

	if (saved_size > 0)
		state_load(saved.data());

	const double seconds = std::chrono::duration<double>(
		std::chrono::steady_clock::now() - started).count();

	look.rom = rom;
	if (counted > 30)
	{
		for (double &share : plane_share)
			share /= counted;

		const double b = plane_share[VR_LAYER_B];
		const double a = plane_share[VR_LAYER_A];
		const double sprites = plane_share[VR_LAYER_SPRITES];

		look.few_layers = b < 0.05 || a < 0.05;
		look.line_scroll = banded > counted / 5;
		look.sprite_volume = sprites > 0.06 ? 2 : (sprites > 0.015 ? 1 : 0);

		look.summary = std::string(look.few_layers ? "few layers" : "many layers") +
		               (look.line_scroll ? ", parallax bands" : "") +
		               (look.sprite_volume == 2 ? ", big sprites"
		                : look.sprite_volume == 1 ? ", sprites" : ", small sprites");
		LOGI("auto look for %s after %d frames in %.1f s: B %.2f A %.2f S %.2f, "
		     "bands %d/%d -> %s", rom.c_str(), frames, seconds, b, a, sprites, banded,
		     counted, look.summary.c_str());
		look.forced = g_forced_auto;
		SaveCachedAutoLook(look);
		PublishAutoLook(look);
	}
	else if (g_forced_auto)
	{
		// Asked for, so say it found nothing rather than stay silent.
		look.forced = true;
		look.found = false;
		PublishAutoLook(look);
	}
	else
		LOGI("auto look for %s: the demo showed too little (%d frames in %.1f s)",
		     rom.c_str(), counted, seconds);

	g_analyzing.store(false);
}

// Points the core at the buffer this frame is going into.
void PrepareFrame(Buffer &buf)
{
	bitmap.data = reinterpret_cast<uint8 *>(buf.pixels.data());
	bitmap.pitch = kMaxW * sizeof(uint16_t);

	vr_layers.enabled = 1;
	vr_layers.pitch = kMaxW;
	vr_layers.max_lines = kMaxH;
	vr_layers.depth = buf.depth.data();
	for (int layer = 0; layer < VR_LAYER_COUNT; layer++)
	{
		vr_layers.rgb[layer] = buf.layer_pixels[kCoreToSlot[layer]].data();
		vr_layers.cover[layer] = buf.layer_depth[kCoreToSlot[layer]].data();
	}
	vr_layers.frame_ok = 1;
	memset(vr_layers.used, 0, sizeof(vr_layers.used));
}

// Which priority each layer mostly sits at decides how far back it goes.
uint8_t DominantCover(const uint8_t *cover, int width, int height)
{
	uint32_t histogram[256] = {};
	for (int y = 0; y < height; y++)
	{
		const uint8_t *row = cover + y * kMaxW;
		for (int x = 0; x < width; x++)
			histogram[row[x]]++;
	}

	uint32_t best = 0;
	uint8_t dominant = 0;
	for (int value = 1; value < 256; value++)
		if (histogram[value] > best)
		{
			best = histogram[value];
			dominant = static_cast<uint8_t>(value);
		}
	return dominant;
}

void PublishFrame()
{
	Buffer &buf = g_buffers[g_write_index];

	const int width = std::min(bitmap.viewport.w, kMaxW);
	const int height = std::min(bitmap.viewport.h, kMaxH);

	// Where the split could not be made (Master System games, which use a
	// different video mode) the depth rows were cleared, so the picture
	// simply stays flat.
	buf.layered = g_layer_split.load() && vr_layers.frame_ok;

	for (int layer = 0; layer < kLayerCount; layer++)
		buf.layer_priority[layer] = 0;

	if (buf.layered)
		for (int core = 0; core < VR_LAYER_COUNT; core++)
		{
			const int slot = kCoreToSlot[core];
			if (vr_layers.used[core] < 16)
				continue;   // a few stray pixels are not worth a depth of their own

			buf.layer_priority[slot] = DominantCover(buf.layer_depth[slot].data(), width, height);

			// The Window is where games put their status bars and scores; it
			// stays on the screen plane, in front of everything.
			if (slot == LAYER_WINDOW && buf.layer_priority[slot] != 0)
				buf.layer_priority[slot] = 255;
		}

	if (buf.layered)
	{
		UpdateParallax(height);
		FillParallax(buf, height);
	}

	buf.width = width;
	buf.height = height;
	buf.serial = g_serial.fetch_add(1) + 1;

	std::lock_guard<std::mutex> lock(g_frame_mutex);
	g_ready_index = g_write_index;
	for (int i = 0; i < 3; i++)
		if (i != g_ready_index && i != g_read_index)
		{
			g_write_index = i;
			break;
		}
}

// Looks for the checksum failure screen: the whole picture one colour, not
// black, for a second and a half, within the first seconds of a game.  If it
// shows, the game is started again with the header checksum corrected.
void WatchBoot()
{
	if (g_boot_watch <= 0 || system_hw != SYSTEM_MD)
		return;
	g_boot_watch--;

	const uint16_t *pixels = reinterpret_cast<const uint16_t *>(bitmap.data);
	const int pitch = bitmap.pitch / 2;
	const int width = std::min(bitmap.viewport.w, kMaxW);
	const int height = std::min(bitmap.viewport.h, kMaxH);
	if (width <= 0 || height <= 0)
		return;

	const uint16_t first = pixels[0];
	bool solid = first != 0;
	for (int y = 0; y < height && solid; y += 2)
		for (int x = 0; x < width; x += 2)
			if (pixels[y * pitch + x] != first)
			{
				solid = false;
				break;
			}

	if (!solid || (g_solid_frames > 0 && first != g_solid_colour))
	{
		g_solid_frames = solid ? 1 : 0;
		g_solid_colour = first;
		return;
	}

	g_solid_colour = first;
	if (++g_solid_frames < 90)
		return;

	LOGI("core: stuck on a solid screen at boot, restarting with the checksum corrected");
	g_boot_watch = 0;
	const std::string path = RomPath();
	if (LoadGame(path, true))
		SetStateMessage("Checksum corrected for this ROM");
}

void RunFrame()
{
	PrepareFrame(g_buffers[g_write_index]);

	if (system_hw == SYSTEM_MCD)
		system_frame_scd(0);
	else if ((system_hw & SYSTEM_PBC) == SYSTEM_MD)
		system_frame_gen(0);
	else
		system_frame_sms(0);

	WatchBoot();
	PublishFrame();

	static int16_t samples[4096 * 2];
	const int frames = audio_update(samples);
	if (frames > 0)
		audio::Push(samples, std::min(frames, 4096) * 2);
}

std::atomic<int> g_sound_first{0};
std::atomic<int> g_sound_second{1};

// The chip model and filter, changed only between frames.
void ApplySoundOptions()
{
	const int chip = std::clamp(g_sound_first.load(std::memory_order_relaxed), 0, 2);
	const int filter = g_sound_second.load(std::memory_order_relaxed) ? 1 : 0;
	static const int kChips[3] = {YM2612_DISCRETE, YM2612_INTEGRATED, YM2612_ENHANCED};
	if (config.ym2612 != kChips[chip])
	{
		config.ym2612 = kChips[chip];
		YM2612Config(config.ym2612);
		LOGI("sound: chip model %d", chip);
	}
	config.filter = filter;
}

void EmuThread()
{
	while (g_running.load(std::memory_order_relaxed))
	{
		if (g_paused.load(std::memory_order_relaxed))
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(16));
			continue;
		}

		ServiceRomRequest();
		ServiceStateRequests();
		ApplySoundOptions();

		// The player asked to study the demo again.
		if (g_redo_auto.exchange(false) && !g_current_rom.empty() &&
		    g_has_game.load(std::memory_order_relaxed))
		{
			remove(AutoLookPath(g_current_rom).c_str());
			g_forced_auto = true;
			AnalyzeDemo(g_current_rom);
			g_forced_auto = false;
		}

		if (!g_has_game.load(std::memory_order_relaxed))
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(16));
			continue;
		}

		// Blocks until the audio ring has room, which paces us to the game.
		audio::WaitForRoom();
		RunFrame();
	}
}

} // namespace

bool Start(const std::string &base_dir, const std::string &rom_path)
{
	MakeDataDirs(base_dir);

	set_config_defaults();
	config.overscan = 0;   // no borders: the screen is the picture
	config.render = 0;     // no double-height interlace output
	config.ntsc = 0;
	config.lcd = 0;
	config.gg_extra = 0;

	// Boot ROMs and lock-on images are optional; nothing is loaded unless the
	// player put them in the system folder.
	system_bios = 0;

	memset(&bitmap, 0, sizeof(bitmap));
	bitmap.width = kMaxW;
	bitmap.height = kMaxH;
	bitmap.pitch = kMaxW * sizeof(uint16_t);
	bitmap.data = reinterpret_cast<uint8 *>(g_buffers[0].pixels.data());
	bitmap.viewport.changed = 3;

	input.system[0] = SYSTEM_GAMEPAD;
	input.system[1] = SYSTEM_GAMEPAD;

	if (!rom_path.empty())
		LoadGame(rom_path);
	else
		LOGW("core: started with no cartridge");

	g_running.store(true);
	g_thread = std::thread(EmuThread);
	return true;
}

void Stop()
{
	if (!g_running.exchange(false))
		return;

	audio::WakeAll();
	if (g_thread.joinable())
		g_thread.join();

	SaveSram();
	audio_shutdown();
}

void SetPaused(bool paused)
{
	g_paused.store(paused);
}

bool AcquireFrame(Frame &out, uint64_t since)
{
	std::lock_guard<std::mutex> lock(g_frame_mutex);

	if (g_ready_index < 0 || g_buffers[g_ready_index].serial <= since)
		return false;

	g_read_index = g_ready_index;
	const Buffer &buf = g_buffers[g_read_index];

	out = Frame();
	out.pixels = buf.pixels.data();
	out.depth = buf.depth.data();
	out.width = buf.width;
	out.height = buf.height;
	out.pitch_pixels = kMaxW;
	out.serial = buf.serial;
	out.layered = buf.layered;
	if (buf.layered)
	{
		out.row_parallax = buf.parallax.data();
		out.parallax_reference = LAYER_PLANE_A;
	}

	for (int layer = 0; layer < kLayerCount; layer++)
	{
		out.layer_pixels[layer] = buf.layer_pixels[layer].data();
		out.layer_depth[layer] = buf.layer_depth[layer].data();
		out.layer_priority[layer] = buf.layer_priority[layer];
	}

	return true;
}

int FramesPerSecond() { return g_fps.load(); }

uint64_t DumpedSerial() { return 0; }

void RequestLoadRom(const std::string &path)
{
	std::lock_guard<std::mutex> lock(g_rom_mutex);
	g_rom_request = path;
}

void RequestSaveState(int slot) { g_save_request.store(slot); }
void RequestLoadState(int slot) { g_load_request.store(slot); }

uint64_t AutoLookSerial() { return g_auto_serial.load(); }

AutoLook LastAutoLook()
{
	std::lock_guard<std::mutex> lock(g_auto_mutex);
	return g_auto_look;
}

bool Analyzing() { return g_analyzing.load(); }

void RequestAutoLook() { g_redo_auto.store(true); }
float AnalyzeProgress() { return g_analyze_progress.load(); }

bool StateExists(int slot)
{
	return g_has_game.load() && access(SlotPath(slot).c_str(), F_OK) == 0;
}

uint64_t StateMessageSerial() { return g_message_serial.load(); }

std::string LastStateMessage()
{
	std::lock_guard<std::mutex> lock(g_message_mutex);
	return g_state_message;
}

void SetLayerSplit(bool enabled) { g_layer_split.store(enabled); }
bool LayerSplitEnabled() { return g_layer_split.load(); }

bool HasGame() { return g_has_game.load(); }

void SetSoundOptions(int first, int second)
{
	g_sound_first.store(first, std::memory_order_relaxed);
	g_sound_second.store(second, std::memory_order_relaxed);
}

void SetButton(Button button, bool pressed)
{
	if (button < 0 || button >= BTN_COUNT)
		return;

	if (pressed)
		g_pad.fetch_or(kPadBits[button]);
	else
		g_pad.fetch_and(~kPadBits[button]);
}

uint32_t PadState() { return g_pad.load(); }

} // namespace emu

// Called by the core once per frame to read the controllers.
extern "C" int vr_osd_input_update(void)
{
	// Nobody plays while a demo is run ahead.
	input.pad[0] = emu::Analyzing() ? 0 : static_cast<uint16>(emu::PadState());
	return 1;
}

extern "C" char *vr_system_file(const char *name)
{
	static char path[512];
	snprintf(path, sizeof(path), "%s/system/%s", g_base_dir.c_str(), name);
	return path;
}
