// Mega Drive 3D for Meta Quest: an OpenXR frontend that puts the Mega Drive
// picture on a curved screen floating in front of the player, with Plane B,
// Plane A and the sprites each set back at their own depth.  Same frontend as
// Snes9x 3D, with Genesis Plus GX underneath.
//
// Emulation runs on its own thread paced by the audio ring buffer, so the
// 60 Hz Mega Drive refresh never stalls the 72/90 Hz compositor; the runtime's
// timewarp handles the mismatch.

#include "audio.h"
#include "emu.h"
#include "input.h"
#include "log.h"
#include "menu.h"
#include "splash.h"
#include "updater.h"

#include <chrono>
#include "renderer.h"
#include "screen.h"

#include <android/native_activity.h>
#include <android_native_app_glue.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>

#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cerrno>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <string>
#include <vector>

// Scoped storage hides non-media files in folders the app does not own, so a
// ROM folder anywhere but the app's own directory needs all-files access.
// There is no native API for either question, so both go through JNI.
bool HasAllFilesAccess(android_app *app)
{
	JNIEnv *env = nullptr;
	if (app->activity->vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK)
		return false;

	jclass environment = env->FindClass("android/os/Environment");
	if (!environment)
	{
		env->ExceptionClear();
		return false;
	}

	jmethodID is_manager = env->GetStaticMethodID(environment, "isExternalStorageManager", "()Z");
	if (!is_manager)
	{
		env->ExceptionClear();
		return false;   // before Android 11 there was no such thing
	}

	const bool granted = env->CallStaticBooleanMethod(environment, is_manager) == JNI_TRUE;
	env->DeleteLocalRef(environment);
	return granted;
}

// Opens the system panel where the player grants it.
void RequestAllFilesAccess(android_app *app)
{
	JNIEnv *env = nullptr;
	if (app->activity->vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK)
		return;

	jclass settings = env->FindClass("android/provider/Settings");
	jclass uri_class = env->FindClass("android/net/Uri");
	jclass intent_class = env->FindClass("android/content/Intent");
	if (!settings || !uri_class || !intent_class)
	{
		env->ExceptionClear();
		return;
	}

	jfieldID action_id = env->GetStaticFieldID(
		settings, "ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION", "Ljava/lang/String;");
	if (!action_id)
	{
		env->ExceptionClear();
		LOGW("storage: this Android has no all-files access screen");
		return;
	}

	jobject action = env->GetStaticObjectField(settings, action_id);

	jmethodID parse = env->GetStaticMethodID(uri_class, "parse",
	                                         "(Ljava/lang/String;)Landroid/net/Uri;");
	jstring package = env->NewStringUTF("package:com.megadrive3d.vr");
	jobject uri = env->CallStaticObjectMethod(uri_class, parse, package);

	jmethodID ctor = env->GetMethodID(intent_class, "<init>",
	                                  "(Ljava/lang/String;Landroid/net/Uri;)V");
	jobject intent = env->NewObject(intent_class, ctor, action, uri);

	jclass activity = env->GetObjectClass(app->activity->clazz);
	jmethodID start = env->GetMethodID(activity, "startActivity",
	                                   "(Landroid/content/Intent;)V");
	env->CallVoidMethod(app->activity->clazz, start, intent);

	if (env->ExceptionCheck())
	{
		env->ExceptionClear();
		LOGW("storage: could not open the all-files access screen");
		return;
	}

	LOGI("storage: opened the all-files access screen");
}

// Creates the app's data directories; defined by the port glue.
void MakeDataDirs(const std::string &base);

namespace {

// The screen's image size is a setting (Resolution); these are the current
// one, set when the swapchains are made.
int kSwapchainWidth = 2048;
int kSwapchainHeight = 1536;

// The backdrop is a flat colour, so it needs no resolution to speak of.
constexpr int kBackdropSize = 256;

// The options menu panel.
constexpr int kMenuWidth = 1024;
constexpr int kMenuHeight = 992;

struct App {
	android_app *android = nullptr;

	XrInstance instance = XR_NULL_HANDLE;
	XrSystemId system = XR_NULL_SYSTEM_ID;
	XrSession session = XR_NULL_HANDLE;
	XrSpace local_space = XR_NULL_HANDLE;
	XrSpace view_space = XR_NULL_HANDLE;
	// One screen swapchain per eye.  In mono only the first is used.
	XrSwapchain screen_swapchain[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
	std::vector<XrSwapchainImageOpenGLESKHR> screen_images[2];

	// A backdrop projection layer sits behind the screen.  Submitting only a
	// cylinder leaves the Quest shell sitting on its loading environment: the
	// compositor wants a projection layer describing the scene.
	XrSwapchain backdrop_swapchain[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
	std::vector<XrSwapchainImageOpenGLESKHR> backdrop_images[2];
	XrCompositionLayerProjectionView projection_views[2]{};

	XrSwapchain menu_swapchain = XR_NULL_HANDLE;
	std::vector<XrSwapchainImageOpenGLESKHR> menu_images;
	std::vector<uint16_t> menu_pixels = std::vector<uint16_t>(kMenuWidth * kMenuHeight);

	XrSessionState session_state = XR_SESSION_STATE_UNKNOWN;
	bool session_running = false;
	bool resumed = false;
	bool exit_requested = false;
	bool have_cylinder_layer = false;

	// The eyes are only redrawn when something in them changes: a new
	// emulated frame, or a setting.  The headset runs at 72 to 120 Hz and the
	// game at 50 or 60, so most display frames can show the same image again.
	int eyes_ready = 0;              // eyes holding a current image
	std::string eye_signature;       // the settings they were drawn with
	bool menu_image_ready = false;

	// The opening title.
	XrSwapchain splash_swapchain = XR_NULL_HANDLE;
	std::vector<XrSwapchainImageOpenGLESKHR> splash_images;
	std::vector<uint8_t> splash_pixels;
	std::vector<int16_t> splash_sound;
	bool splash_done = false;
	bool splash_started = false;
	std::chrono::steady_clock::time_point splash_start;
	int backdrop_state = -1;         // -1 never drawn, 0 opaque, 1 clear
	int64_t swapchain_format = 0;
	int resolution_made = 0;
	bool have_refresh_rate = false;

	// The room around the screen, through the headset's cameras.
	bool have_passthrough = false;
	XrPassthroughFB passthrough = XR_NULL_HANDLE;
	XrPassthroughLayerFB passthrough_layer = XR_NULL_HANDLE;
	bool passthrough_running = false;

	std::vector<float> refresh_rates;
	float display_rate = 0.0f;   // what the runtime is actually running at
	float desired_rate = 0.0f;
	int rate_chosen_for_fps = 0;
	int rate_chosen_for_setting = -1;

	EGLDisplay egl_display = EGL_NO_DISPLAY;
	EGLContext egl_context = EGL_NO_CONTEXT;
	EGLSurface egl_surface = EGL_NO_SURFACE;
	EGLConfig egl_config = nullptr;

	vr::ScreenGeometry screen;
	XrPosef screen_pose{{0, 0, 0, 1}, {0, 0, 0}};
	bool screen_placed = false;   // something is on screen

	// The menu has a place of its own, beside the screen by default and
	// moved independently of it.
	XrPosef menu_pose{{0, 0, 0, 1}, {0, 0, 0}};

	// A save or load asked for from the pad, waiting for the emulator's
	// answer to show it.
	bool notice_pending = false;
	uint64_t message_serial = 0;
	bool menu_placed = false;

	// What each hand is holding while its grip is squeezed.
	enum class Held { Nothing, Screen, Menu };
	Held held[2] = {Held::Nothing, Held::Nothing};
	XrPosef hand_at_grab[2]{};
	XrPosef object_at_grab[2]{};
	bool two_hands = false;
	float hands_apart_at_grab = 0.0f;
	XrVector3f hands_middle_at_grab{};
	XrPosef screen_at_grab{};
	float angle_at_grab = 0.0f;
	bool screen_tracked = false;  // ...and it was placed from a real head pose

	uint64_t last_frame_serial = 0;
	bool dump_enabled = false;
	bool dump_mode7_only = false;
	uint64_t next_dump_serial = 0;
	bool last_frame_mode7 = false;
	std::string base_dir;
	std::string rom_dir;
	std::string bindings;
	std::string pad_bindings;

	// The game's own look as saved, to tell when it has been changed since.
	std::string game_look_text;

	// Per-game look.  The common settings are kept apart while a game's own
	// are on screen, and come back when a game without its own is loaded.
	std::string current_rom;
	vr::ScreenGeometry common_screen;
	vr::ScreenGeometry common_at_load;   // the common look when this game started
	bool game_look_active = false;

	// A look suggested from the game's demo, on screen in place of the
	// common one until another game is loaded.
	bool auto_active = false;
	uint64_t auto_serial = 0;
	bool was_analyzing = false;

	// Looking for a newer version, once the title is over.
	bool update_checked = false;
	int language = 0;
	int update_state = 0;
};

App g_app;

// --- helpers ---------------------------------------------------------------

bool Check(XrResult result, const char *what)
{
	if (XR_SUCCEEDED(result))
		return true;

	char name[XR_MAX_RESULT_STRING_SIZE] = "";
	if (g_app.instance != XR_NULL_HANDLE)
		xrResultToString(g_app.instance, result, name);
	LOGE("xr: %s failed (%s)", what, name[0] ? name : std::to_string(result).c_str());
	return false;
}

XrPosef YawOnly(const XrPosef &pose)
{
	// Keep the screen upright: drop pitch and roll, keep the heading.
	const XrQuaternionf &q = pose.orientation;
	float yaw = std::atan2(2.0f * (q.w * q.y + q.x * q.z),
	                       1.0f - 2.0f * (q.y * q.y + q.x * q.x));

	XrPosef result{};
	result.position = pose.position;
	result.orientation.x = 0.0f;
	result.orientation.y = std::sin(yaw * 0.5f);
	result.orientation.z = 0.0f;
	result.orientation.w = std::cos(yaw * 0.5f);
	return result;
}

std::string Format(const char *format, float value)
{
	char buffer[32];
	snprintf(buffer, sizeof(buffer), format, value);
	return buffer;
}

std::string ConfigPath() { return g_app.base_dir + "/vr_screen.cfg"; }

std::string DefaultRomDir() { return g_app.base_dir + "/roms"; }

// One picture setting from a settings file.  False if the key is not one.
bool ParseScreenSetting(vr::ScreenGeometry &screen, const std::string &key,
                        const std::string &value)
{
	if (key == "radius")
		screen.radius = std::clamp(strtof(value.c_str(), nullptr),
		                                 vr::kMinRadius, vr::kMaxRadius);
	else if (key == "angle")
		screen.central_angle = std::clamp(strtof(value.c_str(), nullptr),
		                                        vr::kMinAngle, vr::kMaxAngle);
	else if (key == "stereo")
		screen.stereo = std::clamp(strtof(value.c_str(), nullptr),
		                                 0.0f, vr::kMaxStereo);
	else if (key == "split")
		screen.layer_split = atoi(value.c_str()) != 0;
	else if (key == "gamma")
		screen.gamma = std::clamp(strtof(value.c_str(), nullptr),
		                                vr::kMinGamma, vr::kMaxGamma);
	else if (key == "filter")
		screen.filter = std::clamp(atoi(value.c_str()), 0, vr::kFilterCount - 1);
	else if (key == "upscale")
		screen.upscale = std::clamp(atoi(value.c_str()), 0, 1);
	else if (key == "screenfx")
		screen.screen_effect =
			std::clamp(atoi(value.c_str()), 0, vr::kScreenEffectCount - 1);
	else if (key == "scanwidth")
		screen.scan_width = std::clamp(atoi(value.c_str()), 0, vr::kScanWidthCount - 1);
	else if (key == "scandark")
		screen.scan_dark = std::clamp(atoi(value.c_str()), 0, vr::kScanDarkCount - 1);
	else if (key == "crtmask")
		screen.crt_mask = std::clamp(atoi(value.c_str()), 0, vr::kCrtMaskCount - 1);
	else if (key == "crossfeed")
		screen.crossfeed = atoi(value.c_str()) != 0;
	else if (key == "soundchip")
		screen.sound_chip = std::clamp(atoi(value.c_str()), 0, 2);
	else if (key == "soundfilter")
		screen.sound_filter = atoi(value.c_str()) != 0;
	else if (key == "interpolation")
		screen.interpolation = std::clamp(atoi(value.c_str()), 0, 2);
	else if (key == "autolook")
		screen.auto_look = atoi(value.c_str()) != 0;
	else if (key == "resolution")
		screen.resolution = std::clamp(atoi(value.c_str()), 0, vr::kResolutionCount - 1);
	else if (key == "displayrate")
		screen.display_rate = std::clamp(atoi(value.c_str()), 0, vr::kDisplayRateCount - 1);
	else if (key == "lineparallax")
		screen.line_parallax = atoi(value.c_str()) != 0;
	else if (key == "spritevolume")
		screen.sprite_volume =
			std::clamp(atoi(value.c_str()), 0, vr::kSpriteVolumeCount - 1);
	else if (key == "edgefade")
		screen.edge_fade = std::clamp(atoi(value.c_str()), 0, vr::kEdgeFadeCount - 1);
	else if (key == "room")
		screen.passthrough = atoi(value.c_str()) != 0;
	else if (key == "depthblur")
		screen.depth_blur =
			std::clamp(atoi(value.c_str()), 0, vr::kDepthBlurCount - 1);
	else
		return false;
	return true;
}

void LoadScreenConfig()
{
	g_app.rom_dir = DefaultRomDir();

	FILE *file = fopen(ConfigPath().c_str(), "r");
	if (!file)
	{
		// Nothing saved yet, so this is a first run: show the options menu so
		// the screen controls are not something you have to know about.
		menu::Toggle();
		return;
	}

	char line[1024];
	while (fgets(line, sizeof(line), file))
	{
		char *equals = strchr(line, '=');
		if (!equals)
			continue;

		*equals = '\0';
		std::string key = line;
		std::string value = equals + 1;

		while (!value.empty() && (value.back() == '\n' || value.back() == '\r'))
			value.pop_back();

		if (key == "language")
		{
			g_app.language = atoi(value.c_str()) == 1 ? 1 : 0;
			menu::SetLanguage(g_app.language);
			continue;
		}

		if (ParseScreenSetting(g_app.screen, key, value))
			continue;
		if (key == "roms" && !value.empty())
			g_app.rom_dir = value;
		else if (key == "bindings")
			g_app.bindings = value;   // applied after input::Init sets defaults
		else if (key == "padbindings")
			g_app.pad_bindings = value;
	}

	fclose(file);
}

// The picture settings, in the settings file's format.
void WriteScreenSettings(FILE *file, const vr::ScreenGeometry &screen)
{
	fprintf(file, "radius=%f\n", screen.radius);
	fprintf(file, "angle=%f\n", screen.central_angle);
	fprintf(file, "stereo=%f\n", screen.stereo);
	fprintf(file, "split=%d\n", screen.layer_split ? 1 : 0);
	fprintf(file, "filter=%d\n", screen.filter);
	fprintf(file, "gamma=%f\n", screen.gamma);
	fprintf(file, "upscale=%d\n", screen.upscale);
	fprintf(file, "screenfx=%d\n", screen.screen_effect);
	fprintf(file, "scanwidth=%d\n", screen.scan_width);
	fprintf(file, "scandark=%d\n", screen.scan_dark);
	fprintf(file, "crtmask=%d\n", screen.crt_mask);
	fprintf(file, "depthblur=%d\n", screen.depth_blur);
	fprintf(file, "edgefade=%d\n", screen.edge_fade);
	fprintf(file, "spritevolume=%d\n", screen.sprite_volume);
	fprintf(file, "lineparallax=%d\n", screen.line_parallax ? 1 : 0);
	fprintf(file, "displayrate=%d\n", screen.display_rate);
	fprintf(file, "resolution=%d\n", screen.resolution);
	fprintf(file, "autolook=%d\n", screen.auto_look ? 1 : 0);
	fprintf(file, "crossfeed=%d\n", screen.crossfeed ? 1 : 0);
	fprintf(file, "soundchip=%d\n", screen.sound_chip);
	fprintf(file, "soundfilter=%d\n", screen.sound_filter ? 1 : 0);
	fprintf(file, "interpolation=%d\n", screen.interpolation);
	fprintf(file, "room=%d\n", screen.passthrough ? 1 : 0);
}

void SaveScreenConfig();

// Where a game's own look is kept: one small file per ROM, by its name.
// A look as the text it is saved as, to compare two of them.
std::string ScreenText(const vr::ScreenGeometry &screen)
{
	char *buffer = nullptr;
	size_t size = 0;
	FILE *file = open_memstream(&buffer, &size);
	if (!file)
		return std::string();
	WriteScreenSettings(file, screen);
	fclose(file);
	std::string text(buffer, size);
	free(buffer);
	return text;
}

std::string GameLookPath(const std::string &rom)
{
	const size_t slash = rom.rfind('/');
	std::string name = slash == std::string::npos ? rom : rom.substr(slash + 1);
	const size_t dot = name.rfind('.');
	if (dot != std::string::npos)
		name = name.substr(0, dot);
	return g_app.base_dir + "/looks/" + name + ".cfg";
}

bool LoadGameLook(const std::string &rom, vr::ScreenGeometry &screen)
{
	FILE *file = fopen(GameLookPath(rom).c_str(), "r");
	if (!file)
		return false;

	char line[1024];
	while (fgets(line, sizeof(line), file))
	{
		char *equals = strchr(line, '=');
		if (!equals)
			continue;
		*equals = '\0';
		std::string value = equals + 1;
		while (!value.empty() && (value.back() == '\n' || value.back() == '\r'))
			value.pop_back();
		ParseScreenSetting(screen, line, value);
	}
	fclose(file);
	g_app.game_look_text = ScreenText(screen);
	return true;
}

void SaveGameLook()
{
	if (g_app.current_rom.empty())
		return;

	mkdir((g_app.base_dir + "/looks").c_str(), 0775);
	FILE *file = fopen(GameLookPath(g_app.current_rom).c_str(), "w");
	if (!file)
		return;
	WriteScreenSettings(file, g_app.screen);
	fclose(file);
	g_app.game_look_text = ScreenText(g_app.screen);
	menu::ShowNotice("Look saved for this game");

	// The changes made for this game belong to it now, not to every game.
	if (!g_app.game_look_active)
		g_app.common_screen = g_app.common_at_load;
	g_app.game_look_active = true;
	g_app.auto_active = false;
	SaveScreenConfig();
	LOGI("look saved for %s", g_app.current_rom.c_str());
}

void ForgetGameLook()
{
	if (g_app.current_rom.empty())
		return;
	remove(GameLookPath(g_app.current_rom).c_str());
	if (g_app.game_look_active || g_app.auto_active)
		g_app.screen = g_app.common_screen;
	g_app.game_look_active = false;
	g_app.auto_active = false;
	g_app.common_at_load = g_app.common_screen;
}

// The demo's suggestion, laid over the common look: only what it can tell
// from the demo changes, the rest stays as the player set it.
void ApplyAutoLook(const emu::AutoLook &look)
{
	if (look.rom != g_app.current_rom)
		return;

	// Asked for by the player: laid over whatever is on screen now, the
	// game's own look included, to keep or to save.
	if (look.forced)
	{
		if (!look.found)
		{
			menu::ShowNotice("Auto look: the demo showed too little");
			return;
		}
		vr::ScreenGeometry screen = g_app.screen;
		if (look.few_layers)
			screen.stereo = std::min(screen.stereo * 1.5f, vr::kMaxStereo);
		screen.line_parallax = look.line_scroll;
		screen.sprite_volume = std::clamp(look.sprite_volume, 0, vr::kSpriteVolumeCount - 1);
		g_app.screen = screen;
		if (!g_app.game_look_active)
			g_app.auto_active = true;
		menu::ShowNotice("Auto look: " + look.summary);
		LOGI("auto look redone: %s", look.summary.c_str());
		return;
	}

	if (g_app.game_look_active || !g_app.common_at_load.auto_look)
		return;

	vr::ScreenGeometry screen = g_app.common_at_load;

	// With only a plane or two to work with, they are set further apart so
	// the depth still shows.
	if (look.few_layers)
		screen.stereo = std::min(screen.stereo * 1.5f, vr::kMaxStereo);
	screen.line_parallax = look.line_scroll;
	screen.sprite_volume = std::clamp(look.sprite_volume, 0, vr::kSpriteVolumeCount - 1);

	g_app.screen = screen;
	g_app.auto_active = true;
	menu::ShowNotice("Auto look: " + look.summary);
	LOGI("auto look applied: %s", look.summary.c_str());
}

// A new game: its own look if it has one, otherwise the common one.
void ApplyLookFor(const std::string &rom)
{
	g_app.current_rom = rom;

	vr::ScreenGeometry look = g_app.game_look_active || g_app.auto_active
		? g_app.common_screen : g_app.screen;
	if (g_app.auto_active && !g_app.game_look_active)
		g_app.screen = g_app.common_screen;
	g_app.auto_active = false;
	if (LoadGameLook(rom, look))
	{
		if (!g_app.game_look_active)
			g_app.common_screen = g_app.screen;
		g_app.screen = look;
		g_app.game_look_active = true;
		LOGI("own look for %s", rom.c_str());
	}
	else
	{
		if (g_app.game_look_active)
			g_app.screen = g_app.common_screen;
		g_app.game_look_active = false;
	}
	g_app.common_at_load = g_app.game_look_active ? g_app.common_screen : g_app.screen;
}

void SaveScreenConfig()
{
	FILE *file = fopen(ConfigPath().c_str(), "w");
	if (!file)
		return;

	// With a game's own look in use, the common one is what was in use
	// before it, not what is on screen now.
	WriteScreenSettings(file, g_app.game_look_active || g_app.auto_active
	                              ? g_app.common_screen : g_app.screen);
	fprintf(file, "roms=%s\n", g_app.rom_dir.c_str());
	fprintf(file, "language=%d\n", menu::Language());
	fprintf(file, "bindings=%s\n", input::SerialiseBindings().c_str());
	fprintf(file, "padbindings=%s\n", input::SerialisePadBindings().c_str());
	fclose(file);
}

// Subdirectories of `path`, for the folder browser.
std::vector<std::string> ListFolders(const std::string &path)
{
	DIR *dir = opendir(path.c_str());
	if (!dir)
	{
		LOGW("cannot open %s: %s", path.c_str(), strerror(errno));
		return {};
	}

	std::vector<std::string> names;
	while (dirent *entry = readdir(dir))
	{
		const std::string name = entry->d_name;
		if (name == "." || name == "..")
			continue;

		// Some filesystems do not fill in d_type, so fall back to a stat.
		bool is_directory = entry->d_type == DT_DIR;
		if (entry->d_type == DT_UNKNOWN)
		{
			struct stat info;
			is_directory = stat((path + "/" + name).c_str(), &info) == 0 &&
			               S_ISDIR(info.st_mode);
		}

		if (is_directory)
			names.push_back(name);
	}
	closedir(dir);

	std::sort(names.begin(), names.end());
	return names;
}

std::vector<std::string> ListRoms(const std::string &rom_dir)
{
	DIR *dir = opendir(rom_dir.c_str());
	if (!dir)
	{
		LOGE("cannot open %s: %s", rom_dir.c_str(), strerror(errno));
		return {};
	}

	std::vector<std::string> names;
	while (dirent *entry = readdir(dir))
	{
		std::string name = entry->d_name;
		size_t dot = name.rfind('.');
		if (dot == std::string::npos)
			continue;

		std::string ext = name.substr(dot);
		for (char &c : ext)
			c = tolower(c);

		if (ext == ".md" || ext == ".bin" || ext == ".gen" || ext == ".smd" ||
		    ext == ".sms" || ext == ".gg" || ext == ".sg" || ext == ".zip")
			names.push_back(name);
	}
	closedir(dir);

	std::sort(names.begin(), names.end());
	return names;
}

// --- EGL -------------------------------------------------------------------

bool InitEGL()
{
	g_app.egl_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (g_app.egl_display == EGL_NO_DISPLAY || !eglInitialize(g_app.egl_display, nullptr, nullptr))
	{
		LOGE("egl: cannot initialise display");
		return false;
	}

	const EGLint config_attribs[] = {
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR,
		EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
		EGL_DEPTH_SIZE, 0, EGL_STENCIL_SIZE, 0,
		EGL_NONE
	};

	EGLint config_count = 0;
	if (!eglChooseConfig(g_app.egl_display, config_attribs, &g_app.egl_config, 1, &config_count) ||
	    config_count == 0)
	{
		LOGE("egl: no suitable config");
		return false;
	}

	const EGLint context_attribs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
	g_app.egl_context = eglCreateContext(g_app.egl_display, g_app.egl_config,
	                                     EGL_NO_CONTEXT, context_attribs);
	if (g_app.egl_context == EGL_NO_CONTEXT)
	{
		LOGE("egl: cannot create context");
		return false;
	}

	const EGLint surface_attribs[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
	g_app.egl_surface = eglCreatePbufferSurface(g_app.egl_display, g_app.egl_config,
	                                            surface_attribs);
	if (g_app.egl_surface == EGL_NO_SURFACE ||
	    !eglMakeCurrent(g_app.egl_display, g_app.egl_surface, g_app.egl_surface,
	                    g_app.egl_context))
	{
		LOGE("egl: cannot make context current");
		return false;
	}

	return true;
}

// --- OpenXR ----------------------------------------------------------------

bool InitLoader(android_app *app)
{
	PFN_xrInitializeLoaderKHR initialize_loader = nullptr;
	if (XR_FAILED(xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR",
	                                    reinterpret_cast<PFN_xrVoidFunction *>(&initialize_loader))))
	{
		LOGE("xr: loader does not expose xrInitializeLoaderKHR");
		return false;
	}

	XrLoaderInitInfoAndroidKHR init{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
	init.applicationVM = app->activity->vm;
	init.applicationContext = app->activity->clazz;

	return Check(initialize_loader(reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR *>(&init)),
	             "xrInitializeLoaderKHR");
}

bool HasExtension(const std::vector<XrExtensionProperties> &available, const char *name)
{
	for (const auto &extension : available)
		if (strcmp(extension.extensionName, name) == 0)
			return true;
	return false;
}

bool InitInstance(android_app *app)
{
	uint32_t count = 0;
	xrEnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr);
	std::vector<XrExtensionProperties> available(count, {XR_TYPE_EXTENSION_PROPERTIES});
	xrEnumerateInstanceExtensionProperties(nullptr, count, &count, available.data());

	std::vector<const char *> extensions = {
		XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME,
		XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME,
	};

	g_app.have_cylinder_layer =
		HasExtension(available, XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME);
	if (g_app.have_cylinder_layer)
		extensions.push_back(XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME);
	else
		LOGW("xr: no cylinder layer support, falling back to a flat screen");

	g_app.have_refresh_rate = HasExtension(available, XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
	if (g_app.have_refresh_rate)
		extensions.push_back(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
	else
		LOGW("xr: cannot choose a display rate, judder will depend on the default");

	g_app.have_passthrough = HasExtension(available, XR_FB_PASSTHROUGH_EXTENSION_NAME);
	if (g_app.have_passthrough)
		extensions.push_back(XR_FB_PASSTHROUGH_EXTENSION_NAME);
	else
		LOGW("xr: no passthrough on this runtime");

	XrInstanceCreateInfoAndroidKHR android_info{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
	android_info.applicationVM = app->activity->vm;
	android_info.applicationActivity = app->activity->clazz;

	XrInstanceCreateInfo create{XR_TYPE_INSTANCE_CREATE_INFO};
	create.next = &android_info;
	create.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
	create.enabledExtensionNames = extensions.data();
	strcpy(create.applicationInfo.applicationName, "Mega Drive 3D");
	create.applicationInfo.applicationVersion = 1;
	strcpy(create.applicationInfo.engineName, "Genesis Plus GX");
	create.applicationInfo.engineVersion = 1;
	create.applicationInfo.apiVersion = XR_API_VERSION_1_0;

	if (!Check(xrCreateInstance(&create, &g_app.instance), "xrCreateInstance"))
		return false;

	XrSystemGetInfo system_info{XR_TYPE_SYSTEM_GET_INFO};
	system_info.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
	return Check(xrGetSystem(g_app.instance, &system_info, &g_app.system), "xrGetSystem");
}

bool InitSession()
{
	// Required before session creation, even though we ignore the result.
	PFN_xrGetOpenGLESGraphicsRequirementsKHR get_requirements = nullptr;
	xrGetInstanceProcAddr(g_app.instance, "xrGetOpenGLESGraphicsRequirementsKHR",
	                      reinterpret_cast<PFN_xrVoidFunction *>(&get_requirements));
	if (get_requirements)
	{
		XrGraphicsRequirementsOpenGLESKHR requirements{
			XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR};
		get_requirements(g_app.instance, g_app.system, &requirements);
	}

	XrGraphicsBindingOpenGLESAndroidKHR binding{
		XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR};
	binding.display = g_app.egl_display;
	binding.config = g_app.egl_config;
	binding.context = g_app.egl_context;

	XrSessionCreateInfo create{XR_TYPE_SESSION_CREATE_INFO};
	create.next = &binding;
	create.systemId = g_app.system;

	if (!Check(xrCreateSession(g_app.instance, &create, &g_app.session), "xrCreateSession"))
		return false;

	XrReferenceSpaceCreateInfo space{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
	space.poseInReferenceSpace = XrPosef{{0, 0, 0, 1}, {0, 0, 0}};

	space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
	if (!Check(xrCreateReferenceSpace(g_app.session, &space, &g_app.local_space),
	           "xrCreateReferenceSpace(LOCAL)"))
		return false;

	space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
	if (!Check(xrCreateReferenceSpace(g_app.session, &space, &g_app.view_space),
	           "xrCreateReferenceSpace(VIEW)"))
		return false;

	return true;
}

// The two screen swapchains, at the size the Resolution setting asks for.
// Made again, from scratch, when that setting changes.
bool CreateScreenSwapchains()
{
	const int setting = std::clamp(g_app.screen.resolution, 0, vr::kResolutionCount - 1);
	kSwapchainWidth = vr::kResolutionWidths[setting];
	kSwapchainHeight = vr::kResolutionHeights[setting];
	g_app.resolution_made = setting;

	XrSwapchainCreateInfo create{XR_TYPE_SWAPCHAIN_CREATE_INFO};
	create.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
	create.format = g_app.swapchain_format;
	create.sampleCount = 1;
	create.width = kSwapchainWidth;
	create.height = kSwapchainHeight;
	create.faceCount = 1;
	create.arraySize = 1;
	create.mipCount = 1;

	uint32_t image_count = 0;
	for (int eye = 0; eye < 2; eye++)
	{
		if (!Check(xrCreateSwapchain(g_app.session, &create, &g_app.screen_swapchain[eye]),
		           "xrCreateSwapchain(screen)"))
			return false;

		xrEnumerateSwapchainImages(g_app.screen_swapchain[eye], 0, &image_count, nullptr);
		g_app.screen_images[eye].assign(image_count, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
		xrEnumerateSwapchainImages(
			g_app.screen_swapchain[eye], image_count, &image_count,
			reinterpret_cast<XrSwapchainImageBaseHeader *>(g_app.screen_images[eye].data()));
	}

	g_app.eyes_ready = 0;
	LOGI("xr: screen swapchains %dx%d, %u images each", kSwapchainWidth, kSwapchainHeight,
	     image_count);
	return true;
}

void RecreateScreenSwapchains()
{
	renderer::ForgetFramebuffers();
	for (XrSwapchain &swapchain : g_app.screen_swapchain)
		if (swapchain != XR_NULL_HANDLE)
		{
			xrDestroySwapchain(swapchain);
			swapchain = XR_NULL_HANDLE;
		}
	CreateScreenSwapchains();
}

bool InitSwapchain()
{
	uint32_t format_count = 0;
	xrEnumerateSwapchainFormats(g_app.session, 0, &format_count, nullptr);
	std::vector<int64_t> formats(format_count);
	xrEnumerateSwapchainFormats(g_app.session, format_count, &format_count, formats.data());

	// An sRGB target, because the runtime reads a plain RGBA8 one as linear
	// and encodes it again on the way to the display, which lifts every
	// midtone. The stored bits end up the same either way -- the shaders undo
	// the hardware's encode -- but this way the compositor is told what they
	// are.
	constexpr int64_t kSrgb8Alpha8 = 0x8C43;

	int64_t chosen = formats.empty() ? kSrgb8Alpha8 : formats[0];
	for (int64_t format : formats)
		if (format == kSrgb8Alpha8)
		{
			chosen = format;
			break;
		}

	g_app.swapchain_format = chosen;
	if (!CreateScreenSwapchains())
		return false;

	LOGI("xr: swapchain format 0x%llx", (unsigned long long) chosen);

	// Backdrop swapchains.  These only ever hold a flat colour, so a small
	// image is plenty no matter what the runtime recommends.
	uint32_t view_count = 0;
	xrEnumerateViewConfigurationViews(g_app.instance, g_app.system,
	                                  XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
	                                  0, &view_count, nullptr);
	if (view_count != 2)
	{
		LOGE("xr: expected a stereo view configuration, got %u views", view_count);
		return false;
	}

	for (int eye = 0; eye < 2; eye++)
	{
		XrSwapchainCreateInfo eye_create{XR_TYPE_SWAPCHAIN_CREATE_INFO};
		eye_create.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
		eye_create.format = chosen;
		eye_create.sampleCount = 1;
		eye_create.width = kBackdropSize;
		eye_create.height = kBackdropSize;
		eye_create.faceCount = 1;
		eye_create.arraySize = 1;
		eye_create.mipCount = 1;

		if (!Check(xrCreateSwapchain(g_app.session, &eye_create, &g_app.backdrop_swapchain[eye]),
		           "xrCreateSwapchain(backdrop)"))
			return false;

		uint32_t count = 0;
		xrEnumerateSwapchainImages(g_app.backdrop_swapchain[eye], 0, &count, nullptr);
		g_app.backdrop_images[eye].resize(count, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
		xrEnumerateSwapchainImages(
			g_app.backdrop_swapchain[eye], count, &count,
			reinterpret_cast<XrSwapchainImageBaseHeader *>(g_app.backdrop_images[eye].data()));
	}

	XrSwapchainCreateInfo menu_create{XR_TYPE_SWAPCHAIN_CREATE_INFO};
	menu_create.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
	menu_create.format = chosen;
	menu_create.sampleCount = 1;
	menu_create.width = kMenuWidth;
	menu_create.height = kMenuHeight;
	menu_create.faceCount = 1;
	menu_create.arraySize = 1;
	menu_create.mipCount = 1;

	if (!Check(xrCreateSwapchain(g_app.session, &menu_create, &g_app.menu_swapchain),
	           "xrCreateSwapchain(menu)"))
		return false;

	uint32_t menu_count = 0;
	xrEnumerateSwapchainImages(g_app.menu_swapchain, 0, &menu_count, nullptr);
	g_app.menu_images.resize(menu_count, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
	xrEnumerateSwapchainImages(
		g_app.menu_swapchain, menu_count, &menu_count,
		reinterpret_cast<XrSwapchainImageBaseHeader *>(g_app.menu_images.data()));

	// The opening title.  Without it the app simply starts.
	g_app.splash_done = true;
	if (splash::Load())
	{
		XrSwapchainCreateInfo splash_create = menu_create;
		splash_create.width = splash::Width();
		splash_create.height = splash::Height();
		if (XR_SUCCEEDED(xrCreateSwapchain(g_app.session, &splash_create,
		                                   &g_app.splash_swapchain)))
		{
			uint32_t splash_count = 0;
			xrEnumerateSwapchainImages(g_app.splash_swapchain, 0, &splash_count, nullptr);
			g_app.splash_images.resize(splash_count, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
			xrEnumerateSwapchainImages(
				g_app.splash_swapchain, splash_count, &splash_count,
				reinterpret_cast<XrSwapchainImageBaseHeader *>(g_app.splash_images.data()));
			g_app.splash_pixels.resize(static_cast<size_t>(splash::Width()) * splash::Height() * 4);
			g_app.splash_sound = splash::MakeSound();
			g_app.splash_done = false;
		}
		else
			LOGW("xr: no swapchain for the opening title");
	}

	return true;
}

// The Mega Drive runs at 60 or 50 frames a second and cannot be made to run at
// anything else without changing the speed of the game.  So instead of forcing
// the emulator to the headset's rate, the headset is asked for a rate the
// emulator divides into: at 120 Hz an NTSC game gets exactly two display
// frames per emulated frame, and scrolling stops stuttering.  Anything else
// repeats frames on an uneven cadence, which is what shows up as judder.
float ScoreRefreshRate(float rate, int fps)
{
	const float ratio = rate / static_cast<float>(fps);
	const float nearest = std::round(ratio);

	if (nearest < 1.0f)
		return -1.0f;   // slower than the game: frames would be dropped

	// How far off a whole number of display frames per emulated frame.
	const float error = std::fabs(ratio - nearest);

	// A clean multiple is worth far more than a high rate, but among equally
	// clean rates the faster one reprojects head motion more smoothly.
	return (1.0f - error * 8.0f) * 100.0f + rate * 0.1f;
}

void ChooseRefreshRate(int fps)
{
	if (!g_app.have_refresh_rate || g_app.refresh_rates.empty())
		return;

	PFN_xrRequestDisplayRefreshRateFB request = nullptr;
	xrGetInstanceProcAddr(g_app.instance, "xrRequestDisplayRefreshRateFB",
						  reinterpret_cast<PFN_xrVoidFunction *>(&request));
	if (!request)
		return;

	float best = 0.0f;
	float best_score = -1e9f;

	// Chosen by the player: the available rate closest to it.
	const int setting = std::clamp(g_app.screen.display_rate, 0, vr::kDisplayRateCount - 1);
	const float wanted = static_cast<float>(vr::kDisplayRates[setting]);

	for (float rate : g_app.refresh_rates)
	{
		const float score = wanted > 0.0f ? -std::fabs(rate - wanted)
		                                  : ScoreRefreshRate(rate, fps);
		if (score > best_score)
		{
			best_score = score;
			best = rate;
		}
	}

	g_app.rate_chosen_for_fps = fps;
	g_app.rate_chosen_for_setting = setting;

	if (best <= 0.0f || best == g_app.desired_rate)
		return;

	g_app.desired_rate = best;

	const XrResult result = request(g_app.session, best);
	if (XR_SUCCEEDED(result))
	{
		g_app.display_rate = best;
		LOGI("xr: asked for %.1f Hz for a %d fps game (%.2f frames each)",
			 best, fps, best / fps);
	}
	else
	{
		LOGW("xr: runtime refused %.1f Hz (%d)", best, result);
	}

	// What the runtime actually gave us, which is not always what was asked
	// for: 120 Hz has to be enabled in the headset's own display settings.
	PFN_xrGetDisplayRefreshRateFB current = nullptr;
	xrGetInstanceProcAddr(g_app.instance, "xrGetDisplayRefreshRateFB",
	                      reinterpret_cast<PFN_xrVoidFunction *>(&current));
	if (current)
	{
		float actual = 0.0f;
		if (XR_SUCCEEDED(current(g_app.session, &actual)))
			g_app.display_rate = actual;
	}
}

// The runtime accepts the request and applies it whenever it is ready, so the
// rate has to be checked rather than assumed.  Asking again costs nothing when
// it is already right, and covers the case where the system moved it back.
void EnsureRefreshRate()
{
	if (!g_app.have_refresh_rate || g_app.desired_rate <= 0.0f)
		return;

	PFN_xrGetDisplayRefreshRateFB current = nullptr;
	xrGetInstanceProcAddr(g_app.instance, "xrGetDisplayRefreshRateFB",
	                      reinterpret_cast<PFN_xrVoidFunction *>(&current));
	if (!current)
		return;

	float actual = 0.0f;
	if (XR_FAILED(current(g_app.session, &actual)))
		return;

	if (actual != g_app.display_rate)
	{
		LOGI("xr: display now running at %.1f Hz", actual);
		g_app.display_rate = actual;
	}

	if (actual == g_app.desired_rate)
		return;

	PFN_xrRequestDisplayRefreshRateFB request = nullptr;
	xrGetInstanceProcAddr(g_app.instance, "xrRequestDisplayRefreshRateFB",
	                      reinterpret_cast<PFN_xrVoidFunction *>(&request));
	if (request)
		request(g_app.session, g_app.desired_rate);
}

void QueryRefreshRates()
{
	if (!g_app.have_refresh_rate)
		return;

	PFN_xrEnumerateDisplayRefreshRatesFB enumerate = nullptr;
	xrGetInstanceProcAddr(g_app.instance, "xrEnumerateDisplayRefreshRatesFB",
						  reinterpret_cast<PFN_xrVoidFunction *>(&enumerate));
	if (!enumerate)
		return;

	uint32_t count = 0;
	enumerate(g_app.session, 0, &count, nullptr);
	g_app.refresh_rates.resize(count);
	enumerate(g_app.session, count, &count, g_app.refresh_rates.data());

	std::string list;
	for (float rate : g_app.refresh_rates)
		list += Format("%.0f ", rate);
	LOGI("xr: display rates available: %s", list.c_str());
}

// --- passthrough -------------------------------------------------------------

template <typename T>
T XrFunction(const char *name)
{
	PFN_xrVoidFunction function = nullptr;
	xrGetInstanceProcAddr(g_app.instance, name, &function);
	return reinterpret_cast<T>(function);
}

// Created paused, once, so that switching it on from the menu is immediate.
void InitPassthrough()
{
	if (!g_app.have_passthrough)
		return;

	auto create = XrFunction<PFN_xrCreatePassthroughFB>("xrCreatePassthroughFB");
	auto create_layer = XrFunction<PFN_xrCreatePassthroughLayerFB>("xrCreatePassthroughLayerFB");
	if (!create || !create_layer)
		return;

	XrPassthroughCreateInfoFB info{XR_TYPE_PASSTHROUGH_CREATE_INFO_FB};
	if (XR_FAILED(create(g_app.session, &info, &g_app.passthrough)))
	{
		LOGW("xr: passthrough could not be created");
		g_app.passthrough = XR_NULL_HANDLE;
		return;
	}

	XrPassthroughLayerCreateInfoFB layer_info{XR_TYPE_PASSTHROUGH_LAYER_CREATE_INFO_FB};
	layer_info.passthrough = g_app.passthrough;
	layer_info.purpose = XR_PASSTHROUGH_LAYER_PURPOSE_RECONSTRUCTION_FB;
	if (XR_FAILED(create_layer(g_app.session, &layer_info, &g_app.passthrough_layer)))
	{
		LOGW("xr: passthrough layer could not be created");
		g_app.passthrough_layer = XR_NULL_HANDLE;
		return;
	}

	LOGI("xr: passthrough ready");
}

void SetPassthrough(bool on)
{
	if (g_app.passthrough_layer == XR_NULL_HANDLE || on == g_app.passthrough_running)
		return;

	if (on)
	{
		auto start = XrFunction<PFN_xrPassthroughStartFB>("xrPassthroughStartFB");
		auto resume = XrFunction<PFN_xrPassthroughLayerResumeFB>("xrPassthroughLayerResumeFB");
		g_app.passthrough_running =
			start && resume &&
			XR_SUCCEEDED(start(g_app.passthrough)) &&
			XR_SUCCEEDED(resume(g_app.passthrough_layer));
		if (!g_app.passthrough_running)
			LOGW("xr: passthrough would not start");
	}
	else
	{
		auto pause_layer = XrFunction<PFN_xrPassthroughLayerPauseFB>("xrPassthroughLayerPauseFB");
		auto pause = XrFunction<PFN_xrPassthroughPauseFB>("xrPassthroughPauseFB");
		if (pause_layer)
			pause_layer(g_app.passthrough_layer);
		if (pause)
			pause(g_app.passthrough);
		g_app.passthrough_running = false;
	}
}

void DestroyPassthrough()
{
	if (g_app.passthrough_layer != XR_NULL_HANDLE)
		if (auto destroy = XrFunction<PFN_xrDestroyPassthroughLayerFB>("xrDestroyPassthroughLayerFB"))
			destroy(g_app.passthrough_layer);
	if (g_app.passthrough != XR_NULL_HANDLE)
		if (auto destroy = XrFunction<PFN_xrDestroyPassthroughFB>("xrDestroyPassthroughFB"))
			destroy(g_app.passthrough);
	g_app.passthrough_layer = XR_NULL_HANDLE;
	g_app.passthrough = XR_NULL_HANDLE;
	g_app.passthrough_running = false;
}

void PlaceScreen(XrTime time)
{
	constexpr XrSpaceLocationFlags kNeeded =
		XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;

	XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
	const bool located =
		XR_SUCCEEDED(xrLocateSpace(g_app.view_space, g_app.local_space, time, &location)) &&
		(location.locationFlags & kNeeded) == kNeeded;

	if (located)
	{
		g_app.screen_pose = YawOnly(location.pose);
		g_app.screen_placed = true;
		g_app.screen_tracked = true;
		LOGI("screen placed at (%.2f %.2f %.2f)", g_app.screen_pose.position.x,
		     g_app.screen_pose.position.y, g_app.screen_pose.position.z);
		return;
	}

	if (g_app.screen_placed)
		return;

	// Head tracking is not up yet, which happens while the headset is still
	// being put on.  Show the screen at the space origin rather than
	// submitting nothing: an empty layer list is an indistinguishable black
	// void, and it gets corrected as soon as a real pose arrives.
	g_app.screen_pose = XrPosef{{0, 0, 0, 1}, {0, 0, 0}};
	g_app.screen_placed = true;
	LOGW("head pose not tracked (flags 0x%llx); screen parked at the origin",
	     (unsigned long long) location.locationFlags);
}

// Rotates a vector by a quaternion, for placing the menu panel relative to the
// screen.
XrVector3f Rotate(const XrQuaternionf &q, const XrVector3f &v)
{
	const float x = q.y * v.z - q.z * v.y + q.w * v.x;
	const float y = q.z * v.x - q.x * v.z + q.w * v.y;
	const float z = q.x * v.y - q.y * v.x + q.w * v.z;

	return {
		v.x + 2.0f * (q.y * z - q.z * y),
		v.y + 2.0f * (q.z * x - q.x * z),
		v.z + 2.0f * (q.x * y - q.y * x),
	};
}

// --- menu placement and grabbing -----------------------------------------------

constexpr float kMenuPanelWidth = 1.1f;
constexpr float kMenuPanelHeight = kMenuPanelWidth * kMenuHeight / static_cast<float>(kMenuWidth);

float YawOf(const XrQuaternionf &q)
{
	return std::atan2(2.0f * (q.w * q.y + q.x * q.z), 1.0f - 2.0f * (q.y * q.y + q.x * q.x));
}

XrQuaternionf YawQuaternion(float yaw)
{
	return {0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f)};
}

XrVector3f Add(const XrVector3f &a, const XrVector3f &b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
XrVector3f Sub(const XrVector3f &a, const XrVector3f &b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
float Length(const XrVector3f &v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }

// Beside the screen, to the right and a little closer, turned to face the
// player: it no longer covers the picture while settings are changed.
void PlaceMenu()
{
	constexpr float kAngle = 0.70f;      // about 40 degrees to the right
	constexpr float kDistance = 1.6f;

	const XrVector3f local = {std::sin(kAngle) * kDistance, -0.15f, -std::cos(kAngle) * kDistance};
	const float yaw = YawOf(g_app.screen_pose.orientation);

	g_app.menu_pose.position = Add(g_app.screen_pose.position,
	                               Rotate(g_app.screen_pose.orientation, local));
	g_app.menu_pose.orientation = YawQuaternion(yaw - kAngle);
	g_app.menu_placed = true;
}

// Whether a ray from the controller passes through the menu panel.
bool AimsAtMenu(const XrPosef &aim)
{
	if (!g_app.menu_placed)
		return false;

	const XrQuaternionf &m = g_app.menu_pose.orientation;
	const XrQuaternionf inverse = {-m.x, -m.y, -m.z, m.w};

	const XrVector3f origin = Rotate(inverse, Sub(aim.position, g_app.menu_pose.position));
	const XrVector3f direction = Rotate(inverse, Rotate(aim.orientation, {0.0f, 0.0f, -1.0f}));

	if (std::fabs(direction.z) < 1e-4f)
		return false;
	const float t = -origin.z / direction.z;
	if (t <= 0.0f)
		return false;

	const float x = origin.x + direction.x * t;
	const float y = origin.y + direction.y * t;
	return std::fabs(x) <= kMenuPanelWidth * 0.6f && std::fabs(y) <= kMenuPanelHeight * 0.6f;
}

// Moves `object` the way the hand moved since it was grabbed: along with it,
// and turned by the same amount about the vertical, so it stays upright.
XrPosef FollowHand(const XrPosef &hand_then, const XrPosef &hand_now, const XrPosef &object_then)
{
	const float turn = YawOf(hand_now.orientation) - YawOf(hand_then.orientation);
	const XrQuaternionf spin = YawQuaternion(turn);

	XrPosef result;
	result.position = Add(hand_now.position, Rotate(spin, Sub(object_then.position, hand_then.position)));
	result.orientation = YawQuaternion(YawOf(object_then.orientation) + turn);
	return result;
}

// With the menu open, squeezing a grip picks up what the controller points
// at: the menu if it points at the menu, the screen otherwise.  Both grips on
// the screen move it and make it bigger or smaller as the hands move apart
// or together.
void UpdateGrab(XrTime time)
{
	XrPosef hands[2];
	bool tracked[2];
	for (int hand = 0; hand < 2; hand++)
	{
		tracked[hand] = input::HandAim(hand, g_app.local_space, time, hands[hand]);
		const bool squeezed = tracked[hand] && input::GripHeld(hand);

		if (!squeezed)
		{
			g_app.held[hand] = App::Held::Nothing;
			continue;
		}

		if (g_app.held[hand] == App::Held::Nothing)
		{
			g_app.held[hand] = AimsAtMenu(hands[hand]) ? App::Held::Menu : App::Held::Screen;
			g_app.hand_at_grab[hand] = hands[hand];
			g_app.object_at_grab[hand] =
				g_app.held[hand] == App::Held::Menu ? g_app.menu_pose : g_app.screen_pose;
		}
	}

	const bool both_on_screen =
		g_app.held[0] == App::Held::Screen && g_app.held[1] == App::Held::Screen;

	if (both_on_screen)
	{
		const XrVector3f middle = {(hands[0].position.x + hands[1].position.x) * 0.5f,
		                           (hands[0].position.y + hands[1].position.y) * 0.5f,
		                           (hands[0].position.z + hands[1].position.z) * 0.5f};
		const float apart = Length(Sub(hands[0].position, hands[1].position));

		if (!g_app.two_hands)
		{
			g_app.two_hands = true;
			g_app.hands_apart_at_grab = std::max(apart, 0.05f);
			g_app.hands_middle_at_grab = middle;
			g_app.screen_at_grab = g_app.screen_pose;
			g_app.angle_at_grab = g_app.screen.central_angle;
		}

		g_app.screen_pose.position =
			Add(g_app.screen_at_grab.position, Sub(middle, g_app.hands_middle_at_grab));
		g_app.screen.central_angle =
			std::clamp(g_app.angle_at_grab * apart / g_app.hands_apart_at_grab,
			           vr::kMinAngle, vr::kMaxAngle);
		g_app.screen_tracked = true;
		g_app.screen_placed = true;
		return;
	}

	if (g_app.two_hands)
	{
		// One hand let go: carry on with the other from where things are now.
		g_app.two_hands = false;
		for (int hand = 0; hand < 2; hand++)
			if (g_app.held[hand] == App::Held::Screen)
			{
				g_app.hand_at_grab[hand] = hands[hand];
				g_app.object_at_grab[hand] = g_app.screen_pose;
			}
	}

	for (int hand = 0; hand < 2; hand++)
	{
		if (g_app.held[hand] == App::Held::Menu)
			g_app.menu_pose = FollowHand(g_app.hand_at_grab[hand], hands[hand],
			                             g_app.object_at_grab[hand]);
		else if (g_app.held[hand] == App::Held::Screen)
		{
			g_app.screen_pose = FollowHand(g_app.hand_at_grab[hand], hands[hand],
			                               g_app.object_at_grab[hand]);
			g_app.screen_tracked = true;
			g_app.screen_placed = true;
		}
	}
}

// Fills the two backdrop swapchains and fills in the projection views.
// Returns false if the views could not be located this frame.
bool RenderBackdrop(XrTime predicted_time)
{
	XrViewState view_state{XR_TYPE_VIEW_STATE};
	XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
	locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
	locate.displayTime = predicted_time;
	locate.space = g_app.local_space;

	uint32_t view_count = 0;
	XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
	if (XR_FAILED(xrLocateViews(g_app.session, &locate, &view_state, 2, &view_count, views)))
		return false;

	constexpr XrViewStateFlags kNeeded =
		XR_VIEW_STATE_POSITION_VALID_BIT | XR_VIEW_STATE_ORIENTATION_VALID_BIT;
	if ((view_state.viewStateFlags & kNeeded) != kNeeded || view_count != 2)
		return false;

	// The backdrop is one flat colour: it only needs clearing again when the
	// room is switched on or off.  The views still move every frame.
	const int backdrop_state = g_app.passthrough_running ? 1 : 0;
	const bool clear = backdrop_state != g_app.backdrop_state;

	for (int eye = 0; eye < 2; eye++)
	{
		XrCompositionLayerProjectionView &view = g_app.projection_views[eye];
		view.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
		view.next = nullptr;
		view.pose = views[eye].pose;
		view.fov = views[eye].fov;
		view.subImage.swapchain = g_app.backdrop_swapchain[eye];
		view.subImage.imageRect = {{0, 0}, {kBackdropSize, kBackdropSize}};
		view.subImage.imageArrayIndex = 0;

		if (!clear)
			continue;

		uint32_t index = 0;
		if (XR_FAILED(xrAcquireSwapchainImage(g_app.backdrop_swapchain[eye], nullptr, &index)))
			return false;

		XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
		wait.timeout = XR_INFINITE_DURATION;
		if (XR_FAILED(xrWaitSwapchainImage(g_app.backdrop_swapchain[eye], &wait)))
			return false;

		// A dim neutral surround: dark enough to let the screen carry the
		// image, not so black that the room disappears entirely.
		// With the room showing, the backdrop stays as the projection layer
		// the compositor wants, but clear, so the cameras show through.
		if (g_app.passthrough_running)
			renderer::ClearSwapchainImage(g_app.backdrop_images[eye][index].image,
			                              kBackdropSize, kBackdropSize, 0.0f, 0.0f, 0.0f, 0.0f);
		else
			renderer::ClearSwapchainImage(g_app.backdrop_images[eye][index].image,
			                              kBackdropSize, kBackdropSize,
			                              renderer::SrgbToLinear(0.02f),
			                              renderer::SrgbToLinear(0.02f),
			                              renderer::SrgbToLinear(0.03f));

		xrReleaseSwapchainImage(g_app.backdrop_swapchain[eye], nullptr);
	}

	if (clear)
		g_app.backdrop_state = backdrop_state;
	return true;
}

// Writes the composite of the frame the renderer is about to draw, so an eye
// capture can be compared against exactly the picture it came from.
void DumpFrameComposite(const emu::Frame &frame, const std::string &path)
{
	FILE *file = fopen(path.c_str(), "wb");
	if (!file)
		return;

	fprintf(file, "P6\n%d %d\n255\n", frame.width, frame.height);
	for (int y = 0; y < frame.height; y++)
		for (int x = 0; x < frame.width; x++)
		{
			const uint16_t pixel = frame.pixels[y * frame.pitch_pixels + x];
			const uint8_t rgb[3] = {
				static_cast<uint8_t>((((pixel >> 11) & 0x1f) * 255 + 15) / 31),
				static_cast<uint8_t>((((pixel >> 5) & 0x3f) * 255 + 31) / 63),
				static_cast<uint8_t>(((pixel & 0x1f) * 255 + 15) / 31),
			};
			fwrite(rgb, 1, 3, file);
		}

	fclose(file);
}

bool RenderMenu()
{
	const bool notice = menu::Busy() || (!menu::IsOpen() && menu::NoticeVisible());
	if (!menu::IsOpen() && !notice)
		return false;

	// Unchanged since it was last drawn: submit the same image again.
	const bool redraw = notice ? menu::NoticeNeedsRedraw() : menu::NeedsRedraw();
	if (!redraw && g_app.menu_image_ready)
		return true;

	uint32_t index = 0;
	if (XR_FAILED(xrAcquireSwapchainImage(g_app.menu_swapchain, nullptr, &index)))
		return false;

	XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
	wait.timeout = XR_INFINITE_DURATION;
	if (XR_FAILED(xrWaitSwapchainImage(g_app.menu_swapchain, &wait)))
		return false;

	if (notice)
		menu::DrawNotice(g_app.menu_pixels.data(), kMenuWidth, kMenuHeight);
	else
		menu::Draw(g_app.screen, g_app.menu_pixels.data(), kMenuWidth, kMenuHeight);
	renderer::UploadOverlay(g_app.menu_pixels.data(), kMenuWidth, kMenuHeight);

	renderer::DrawOverlay(g_app.menu_images[index].image, kMenuWidth, kMenuHeight);
	xrReleaseSwapchainImage(g_app.menu_swapchain, nullptr);
	g_app.menu_image_ready = true;
	return true;
}

// Renders the screen, one pass per eye when stereo is on.  Returns the number
// of eyes actually drawn.
// Everything besides the emulated frame that changes what the eyes show.
std::string EyeSignature()
{
	const vr::ScreenGeometry &s = g_app.screen;
	char text[256];
	snprintf(text, sizeof(text), "%g %g %g %d %d %g %d %d %d %d %d %d %d %d %d",
	         s.radius, s.central_angle, s.stereo, s.layer_split ? 1 : 0, s.filter, s.gamma,
	         s.upscale, s.screen_effect, s.depth_blur, s.edge_fade, s.sprite_volume,
	         s.line_parallax ? 1 : 0, s.scan_width, s.scan_dark, s.crt_mask);
	return text;
}

int RenderFrame()
{
	emu::Frame frame;
	bool changed = false;
	if (emu::AcquireFrame(frame, g_app.last_frame_serial))
	{
		changed = true;
		renderer::UploadFrame(frame);
		g_app.last_frame_serial = frame.serial;

		g_app.last_frame_mode7 = frame.mode7;

		if (g_app.dump_enabled && frame.serial >= g_app.next_dump_serial &&
		    (!g_app.dump_mode7_only || frame.mode7))
		{
			g_app.next_dump_serial = frame.serial + 600;
			DumpFrameComposite(frame, g_app.base_dir + "/eye_frame.ppm");
			renderer::RequestEyeDump(g_app.base_dir + "/eye");
			LOGI("eye dump at emu frame %llu, layered=%d mode7=%d",
			     (unsigned long long) frame.serial, (int) frame.layered,
			     (int) frame.mode7);
		}
	}

	const bool stereo = g_app.screen.stereo > 0.0f;
	const int eyes = stereo ? 2 : 1;

	// Nothing new: the images released last time are still the right ones,
	// and the compositor shows the last released image of each swapchain.
	const std::string signature = EyeSignature();
	if (!changed && g_app.eyes_ready == eyes && signature == g_app.eye_signature)
		return eyes;
	g_app.eye_signature = signature;
	g_app.eyes_ready = 0;

	for (int eye = 0; eye < eyes; eye++)
	{
		uint32_t index = 0;
		if (XR_FAILED(xrAcquireSwapchainImage(g_app.screen_swapchain[eye], nullptr, &index)))
			return eye;

		XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
		wait.timeout = XR_INFINITE_DURATION;
		if (XR_FAILED(xrWaitSwapchainImage(g_app.screen_swapchain[eye], &wait)))
			return eye;

		// The left eye sees far layers displaced left and the right eye sees
		// them displaced right, which puts them behind the screen plane.
		// Half the separation each, as a fraction of the screen's width.
		const float screen_width = g_app.screen.radius * g_app.screen.central_angle;
		const float fraction = g_app.screen.stereo * 0.5f / screen_width;
		const float shift = stereo ? (eye == 0 ? fraction : -fraction) : 0.0f;

		renderer::DrawEye(g_app.screen_images[eye][index].image,
		                  kSwapchainWidth, kSwapchainHeight, shift);

		xrReleaseSwapchainImage(g_app.screen_swapchain[eye], nullptr);
		g_app.eyes_ready = eye + 1;
	}

	return eyes;
}

// Draws the opening title as it is `seconds` in.  False once it is over.
bool RenderSplash(float seconds)
{
	if (g_app.splash_done)
		return false;
	if (!splash::Compose(seconds, g_app.splash_pixels.data()))
	{
		g_app.splash_done = true;
		return false;
	}

	uint32_t index = 0;
	if (XR_FAILED(xrAcquireSwapchainImage(g_app.splash_swapchain, nullptr, &index)))
		return false;
	XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
	wait.timeout = XR_INFINITE_DURATION;
	if (XR_FAILED(xrWaitSwapchainImage(g_app.splash_swapchain, &wait)))
		return false;

	glBindTexture(GL_TEXTURE_2D, g_app.splash_images[index].image);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, splash::Width(), splash::Height(), GL_RGBA,
	                GL_UNSIGNED_BYTE, g_app.splash_pixels.data());
	glBindTexture(GL_TEXTURE_2D, 0);
	xrReleaseSwapchainImage(g_app.splash_swapchain, nullptr);
	return true;
}

void SubmitFrame(XrTime predicted_time, int eyes_drawn, bool have_backdrop,
                 bool have_menu, bool have_splash = false)
{
	XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
	projection.layerFlags =
		g_app.passthrough_running ? XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT : 0;
	projection.space = g_app.local_space;
	projection.viewCount = 2;
	projection.views = g_app.projection_views;

	const float width = g_app.screen.radius * g_app.screen.central_angle;

	XrCompositionLayerCylinderKHR cylinder[2];
	XrCompositionLayerQuad quad[2];

	const XrEyeVisibility visibility[2] = {XR_EYE_VISIBILITY_LEFT, XR_EYE_VISIBILITY_RIGHT};

	const XrCompositionLayerBaseHeader *layers[7];
	uint32_t layer_count = 0;

	// The room, behind everything.
	XrCompositionLayerPassthroughFB room{XR_TYPE_COMPOSITION_LAYER_PASSTHROUGH_FB};
	if (g_app.passthrough_running)
	{
		room.flags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
		room.space = XR_NULL_HANDLE;
		room.layerHandle = g_app.passthrough_layer;
		layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader *>(&room);
	}

	// A faded edge is written as transparency, which only shows if the
	// compositor is told to blend the screen over what is behind it.
	const XrCompositionLayerFlags screen_flags =
		g_app.screen.edge_fade > 0 ? XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT : 0;

	// Backdrop first, screen on top.
	if (have_backdrop)
		layers[layer_count++] =
			reinterpret_cast<const XrCompositionLayerBaseHeader *>(&projection);

	for (int eye = 0; eye < eyes_drawn; eye++)
	{
		XrSwapchainSubImage sub_image{};
		sub_image.swapchain = g_app.screen_swapchain[eye];
		sub_image.imageRect = {{0, 0}, {kSwapchainWidth, kSwapchainHeight}};
		sub_image.imageArrayIndex = 0;

		cylinder[eye] = {XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
		cylinder[eye].layerFlags = screen_flags;
		cylinder[eye].space = g_app.local_space;
		cylinder[eye].eyeVisibility = eyes_drawn == 2 ? visibility[eye] : XR_EYE_VISIBILITY_BOTH;
		cylinder[eye].subImage = sub_image;
		cylinder[eye].pose = g_app.screen_pose;
		cylinder[eye].radius = g_app.screen.radius;
		cylinder[eye].centralAngle = g_app.screen.central_angle;
		cylinder[eye].aspectRatio = g_app.screen.aspect;

		// Same screen, flat, when the runtime has no cylinder layers.
		quad[eye] = {XR_TYPE_COMPOSITION_LAYER_QUAD};
		quad[eye].layerFlags = screen_flags;
		quad[eye].space = g_app.local_space;
		quad[eye].eyeVisibility = cylinder[eye].eyeVisibility;
		quad[eye].subImage = sub_image;
		quad[eye].pose = g_app.screen_pose;
		quad[eye].pose.position.z -= g_app.screen.radius;
		quad[eye].size = {width, width / g_app.screen.aspect};

		layers[layer_count++] = g_app.have_cylinder_layer
			? reinterpret_cast<const XrCompositionLayerBaseHeader *>(&cylinder[eye])
			: reinterpret_cast<const XrCompositionLayerBaseHeader *>(&quad[eye]);
	}

	// The menu panel floats between the player and the screen.
	XrCompositionLayerQuad menu_layer{XR_TYPE_COMPOSITION_LAYER_QUAD};
	if (have_menu)
	{
		menu_layer.layerFlags = 0;
		menu_layer.space = g_app.local_space;
		menu_layer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
		menu_layer.subImage.swapchain = g_app.menu_swapchain;
		menu_layer.subImage.imageRect = {{0, 0}, {kMenuWidth, kMenuHeight}};
		menu_layer.subImage.imageArrayIndex = 0;
		if (menu::IsOpen())
		{
			menu_layer.pose = g_app.menu_pose;
			menu_layer.size = {kMenuPanelWidth, kMenuPanelHeight};
		}
		else
		{
			// The notice: small, low, and in front of the screen.
			menu_layer.pose = g_app.screen_pose;
			menu_layer.pose.position =
				Add(g_app.screen_pose.position,
				    Rotate(g_app.screen_pose.orientation, {0.0f, -0.30f, -1.4f}));
			menu_layer.size = {0.42f, 0.42f * kMenuHeight / static_cast<float>(kMenuWidth)};
		}

		layers[layer_count++] =
			reinterpret_cast<const XrCompositionLayerBaseHeader *>(&menu_layer);
	}

	// The opening title, floating in front of where the screen will be.
	XrCompositionLayerQuad splash_layer{XR_TYPE_COMPOSITION_LAYER_QUAD};
	if (have_splash)
	{
		constexpr float kSplashWidth = 1.7f;
		splash_layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
		splash_layer.space = g_app.local_space;
		splash_layer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
		splash_layer.subImage.swapchain = g_app.splash_swapchain;
		splash_layer.subImage.imageRect = {{0, 0}, {splash::Width(), splash::Height()}};
		splash_layer.subImage.imageArrayIndex = 0;
		splash_layer.pose = g_app.screen_pose;
		splash_layer.pose.position =
			Add(g_app.screen_pose.position,
			    Rotate(g_app.screen_pose.orientation, {0.0f, 0.05f, -2.2f}));
		splash_layer.size = {kSplashWidth, kSplashWidth * splash::Height() /
		                                       static_cast<float>(splash::Width())};
		layers[layer_count++] =
			reinterpret_cast<const XrCompositionLayerBaseHeader *>(&splash_layer);
	}

	XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
	end.displayTime = predicted_time;
	end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
	end.layerCount = layer_count;
	end.layers = layers;

	xrEndFrame(g_app.session, &end);
}

void HandleSessionStateChange(XrSessionState state)
{
	LOGI("xr: session state %d", (int) state);
	g_app.session_state = state;

	switch (state)
	{
		case XR_SESSION_STATE_READY:
		{
			XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO};
			begin.primaryViewConfigurationType =
				XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
			if (Check(xrBeginSession(g_app.session, &begin), "xrBeginSession"))
			{
				g_app.session_running = true;
				emu::SetPaused(false);
			}
			break;
		}

		case XR_SESSION_STATE_FOCUSED:
			// Put the screen in front of wherever the player is actually
			// looking now.  Placing it on the first frame instead pins it to
			// whatever direction the headset happened to face while it was
			// still being picked up.
			g_app.screen_placed = false;
			g_app.screen_tracked = false;
			break;

		case XR_SESSION_STATE_STOPPING:
			emu::SetPaused(true);
			g_app.session_running = false;
			xrEndSession(g_app.session);
			break;

		case XR_SESSION_STATE_EXITING:
		case XR_SESSION_STATE_LOSS_PENDING:
			g_app.exit_requested = true;
			break;

		default:
			break;
	}
}

void PollXrEvents()
{
	XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};

	while (true)
	{
		event = {XR_TYPE_EVENT_DATA_BUFFER};
		if (xrPollEvent(g_app.instance, &event) != XR_SUCCESS)
			break;

		switch (event.type)
		{
			case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED:
				HandleSessionStateChange(
					reinterpret_cast<XrEventDataSessionStateChanged *>(&event)->state);
				break;

			case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
				g_app.exit_requested = true;
				break;

			default:
				break;
		}
	}
}

// --- Android glue ----------------------------------------------------------

void OnAppCmd(android_app *app, int32_t cmd)
{
	(void) app;

	switch (cmd)
	{
		case APP_CMD_RESUME:
			g_app.resumed = true;
			break;

		case APP_CMD_PAUSE:
			g_app.resumed = false;
			emu::SetPaused(true);
			break;

		case APP_CMD_DESTROY:
			g_app.exit_requested = true;
			break;

		default:
			break;
	}
}

int32_t OnInputEvent(android_app *app, AInputEvent *event)
{
	(void) app;

	const int32_t type = AInputEvent_getType(event);
	const int32_t source = AInputEvent_getSource(event);

	if (type == AINPUT_EVENT_TYPE_KEY)
	{
		const int32_t action = AKeyEvent_getAction(event);
		if (action != AKEY_EVENT_ACTION_DOWN && action != AKEY_EVENT_ACTION_UP)
			return 0;

		return input::HandleAndroidKey(AKeyEvent_getKeyCode(event),
		                               action == AKEY_EVENT_ACTION_DOWN) ? 1 : 0;
	}

	if (type == AINPUT_EVENT_TYPE_MOTION && (source & AINPUT_SOURCE_JOYSTICK))
	{
		// Xbox pads report the d-pad on the hat axes and the triggers on
		// LTRIGGER/RTRIGGER (some on BRAKE/GAS instead), not as key presses.
		const float lt = std::max(AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_LTRIGGER, 0),
		                          AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_BRAKE, 0));
		const float rt = std::max(AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_RTRIGGER, 0),
		                          AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_GAS, 0));
		input::HandleAndroidAxis(AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_X, 0),
		                         AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_Y, 0),
		                         AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_HAT_X, 0),
		                         AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_HAT_Y, 0),
		                         lt, rt);
		return 1;
	}

	return 0;
}

void PumpAndroidEvents(bool blocking)
{
	int events = 0;
	android_poll_source *source = nullptr;

	while (ALooper_pollOnce(blocking ? -1 : 0, nullptr, &events,
	                        reinterpret_cast<void **>(&source)) >= 0)
	{
		if (source)
			source->process(g_app.android, source);

		if (g_app.android->destroyRequested)
		{
			g_app.exit_requested = true;
			return;
		}

		blocking = false;
	}
}

// Tears everything down and ends the process.  The process really does have to
// go: the Genesis Plus GX core keeps global state that was never built to be torn down
// and brought back up in place, and if the activity is recreated while we are
// still alive, native_app_glue starts a second android_main on top of the
// first -- two OpenXR instances and two emulators sharing one set of globals,
// which is what leaves the shell stuck on its loading screen.
[[noreturn]] void Shutdown(android_app *app)
{
	emu::Stop();
	audio::Stop();
	renderer::Shutdown();
	input::Shutdown();

	for (XrSwapchain screen : g_app.screen_swapchain)
		if (screen != XR_NULL_HANDLE)
			xrDestroySwapchain(screen);
	if (g_app.splash_swapchain != XR_NULL_HANDLE)
		xrDestroySwapchain(g_app.splash_swapchain);
	if (g_app.menu_swapchain != XR_NULL_HANDLE)
		xrDestroySwapchain(g_app.menu_swapchain);
	for (XrSwapchain eye : g_app.backdrop_swapchain)
		if (eye != XR_NULL_HANDLE)
			xrDestroySwapchain(eye);
	DestroyPassthrough();
	if (g_app.session != XR_NULL_HANDLE)
		xrDestroySession(g_app.session);
	if (g_app.instance != XR_NULL_HANDLE)
		xrDestroyInstance(g_app.instance);

	app->activity->vm->DetachCurrentThread();
	ANativeActivity_finish(app->activity);

	_exit(0);
}

} // namespace

void android_main(android_app *app)
{
	g_app.android = app;
	app->onAppCmd = OnAppCmd;
	app->onInputEvent = OnInputEvent;

	JNIEnv *env = nullptr;
	app->activity->vm->AttachCurrentThread(&env, nullptr);

	const char *external = app->activity->externalDataPath;
	g_app.base_dir = external ? external : app->activity->internalDataPath;
	LOGI("data directory: %s", g_app.base_dir.c_str());

	// Has to happen before we go looking for a ROM: a directory created by
	// "adb shell mkdir" belongs to the shell user and the app cannot read it.
	MakeDataDirs(g_app.base_dir);
// Repeats rather than firing once: a game usually needs to be left alone
	// for a while before it shows the thing worth capturing, such as Mario
	// Kart's attract demo.
	g_app.dump_enabled = access((g_app.base_dir + "/dump").c_str(), F_OK) == 0;
	g_app.next_dump_serial = 120;

	// A "dump7" marker holds the capture back until the game is actually in
	// Mode 7, which for most games is a small part of the time.
	g_app.dump_mode7_only = access((g_app.base_dir + "/dump7").c_str(), F_OK) == 0;

	LoadScreenConfig();

	if (!InitLoader(app) || !InitInstance(app) || !InitEGL() ||
	    !InitSession() || !InitSwapchain() || !renderer::Init())
	{
		LOGE("startup failed");
		Shutdown(app);
	}

	QueryRefreshRates();
	InitPassthrough();
	menu::SetPassthroughAvailable(g_app.passthrough_layer != XR_NULL_HANDLE);

	if (!input::Init(g_app.instance, g_app.session))
		LOGW("input: controllers unavailable, gamepad only");

	// Init lays down the defaults, so a saved mapping goes on after it.
	if (!g_app.bindings.empty())
		input::ParseBindings(g_app.bindings);
	if (!g_app.pad_bindings.empty())
		input::ParsePadBindings(g_app.pad_bindings);

	const std::vector<std::string> roms = ListRoms(g_app.rom_dir);
	menu::SetRomList(roms);
	menu::SetRomDir(g_app.rom_dir);
	menu::SetStorageAccess(HasAllFilesAccess(app));

	// Nothing is loaded on startup: picking a game is the player's first move,
	// not something to be guessed at alphabetically.  With no ROMs at all the
	// same screen is still the way to grant storage access or point the ROM
	// folder somewhere readable, so a bad setting cannot lock the app up.
	if (roms.empty())
		LOGW("no ROM in %s", g_app.rom_dir.c_str());
	else
		LOGI("%d ROMs available", (int) roms.size());

	menu::OpenRomList();

	if (!audio::Start() || !emu::Start(g_app.base_dir, std::string()))
	{
		LOGE("emulator failed to start");
		Shutdown(app);
	}

	XrTime previous_time = 0;

	while (!g_app.exit_requested)
	{
		PumpAndroidEvents(!g_app.resumed && !g_app.session_running);
		PollXrEvents();

		if (!g_app.session_running)
			continue;

		XrFrameWaitInfo wait_info{XR_TYPE_FRAME_WAIT_INFO};
		XrFrameState frame_state{XR_TYPE_FRAME_STATE};
		if (XR_FAILED(xrWaitFrame(g_app.session, &wait_info, &frame_state)))
			continue;

		XrFrameBeginInfo begin_info{XR_TYPE_FRAME_BEGIN_INFO};
		xrBeginFrame(g_app.session, &begin_info);

		input::Controls controls;

		// Clamped: the session restarts across a sleep/wake cycle, and the
		// gap in predicted display times would otherwise land as one huge
		// step on whatever the sticks happen to be resting at.
		float delta_seconds =
			previous_time ? (frame_state.predictedDisplayTime - previous_time) * 1e-9f : 0.0f;
		delta_seconds = std::clamp(delta_seconds, 0.0f, 0.1f);
		previous_time = frame_state.predictedDisplayTime;

		input::Sync(g_app.session, menu::IsOpen(), delta_seconds, controls);

		menu::TickNotice(delta_seconds);

		// Without a game's own look, what is changed is the common look.
		if (!g_app.game_look_active && !g_app.auto_active)
			g_app.common_screen = g_app.screen;

		// Auto look switched off while in use: back to the common look.
		if (g_app.auto_active && !g_app.screen.auto_look)
		{
			g_app.common_screen.auto_look = false;
			g_app.screen = g_app.common_screen;
			g_app.auto_active = false;
		}

		// The game's demo being studied: a screen that says so, with how far
		// it has got, instead of a black screen.
		menu::SetBusy(emu::Analyzing(), emu::AnalyzeProgress());

		// A change of language is kept straight away.
		if (menu::Language() != g_app.language)
		{
			g_app.language = menu::Language();
			SaveScreenConfig();
		}

		// Updates: looked for once the title is over, and followed from
		// then on.
		if (g_app.splash_done && !g_app.update_checked)
		{
			g_app.update_checked = true;
			updater::Check(g_app.android);
		}
		{
			static int poll = 0;
			if (g_app.update_checked && ++poll >= 30)
			{
				poll = 0;
				const int state = static_cast<int>(updater::GetState(g_app.android));
				if (state == static_cast<int>(updater::State::Available) &&
				    g_app.update_state == static_cast<int>(updater::State::Checking))
					menu::ShowNotice("Update ready: see the menu");
				g_app.update_state = state;
				menu::SetUpdateInfo(state, updater::Current(), updater::Latest(g_app.android),
				                    updater::Progress(g_app.android));
			}
		}

		if (emu::AutoLookSerial() != g_app.auto_serial)
		{
			g_app.auto_serial = emu::AutoLookSerial();
			ApplyAutoLook(emu::LastAutoLook());
		}
		// 0 no game, 1 the common look, 2 its own look as saved, 3 its own
		// look changed since (only worked out while the menu shows it).
		{
			int look_state = g_app.current_rom.empty() ? 0 : (g_app.game_look_active ? 2 : 1);
			if (look_state == 2 && menu::IsOpen() &&
			    ScreenText(g_app.screen) != g_app.game_look_text)
				look_state = 3;
			menu::SetGameLook(look_state);
		}

		// While the title is on, a press skips it and does nothing else.
		if (!g_app.splash_done)
		{
			if (g_app.splash_started && (controls.menu_activate || controls.menu_toggle))
				g_app.splash_done = true;
			controls = input::Controls();
		}

		if (controls.quick_save || controls.quick_load)
		{
			if (controls.quick_save)
				emu::RequestSaveState(menu::SelectedSlot());
			else
				emu::RequestLoadState(menu::SelectedSlot());
			g_app.notice_pending = true;
		}

		if (emu::StateMessageSerial() != g_app.message_serial)
		{
			g_app.message_serial = emu::StateMessageSerial();
			if (g_app.notice_pending)
				menu::ShowNotice(emu::LastStateMessage());
			g_app.notice_pending = false;
		}

		if (controls.menu_toggle)
		{
			// Rescan on the way in, so ROMs pushed while the app was running
			// show up without a restart.
			if (!menu::IsOpen())
			{
				menu::SetRomList(ListRoms(g_app.rom_dir));
				menu::SetStorageAccess(HasAllFilesAccess(app));
			}
			menu::Toggle();
		}

		const menu::Action action =
			menu::Update(g_app.screen, controls.menu_vertical, controls.menu_horizontal,
			             controls.menu_activate, delta_seconds);

		if (g_app.screen.layer_split != emu::LayerSplitEnabled())
			emu::SetLayerSplit(g_app.screen.layer_split);

		renderer::SetFilter(g_app.screen.filter);
		renderer::SetGamma(g_app.screen.gamma);
		renderer::SetEffects(g_app.screen.upscale, g_app.screen.screen_effect,
		                     g_app.screen.depth_blur);
		audio::SetCrossfeed(g_app.screen.crossfeed);
		emu::SetSoundOptions(g_app.screen.sound_chip, g_app.screen.sound_filter ? 1 : 0);
		renderer::SetScreenGrain(g_app.screen.scan_width, g_app.screen.scan_dark,
		                         g_app.screen.crt_mask);
		renderer::SetSpriteVolume(g_app.screen.sprite_volume, g_app.screen.stereo);
		renderer::SetLineParallax(g_app.screen.line_parallax);
		renderer::SetEdgeFade(vr::kEdgeFadeWidths[std::clamp(g_app.screen.edge_fade, 0,
		                                                     vr::kEdgeFadeCount - 1)]);
		SetPassthrough(g_app.screen.passthrough);

		// Re-picked when the cartridge changes, since PAL and NTSC want
		// different display rates.
		if (g_app.screen.resolution != g_app.resolution_made)
			RecreateScreenSwapchains();

		if (emu::FramesPerSecond() != g_app.rate_chosen_for_fps ||
		    g_app.screen.display_rate != g_app.rate_chosen_for_setting)
			ChooseRefreshRate(emu::FramesPerSecond());

		switch (action)
		{
			case menu::Action::SaveState:
				emu::RequestSaveState(menu::SelectedSlot());
				break;

			case menu::Action::LoadState:
				emu::RequestLoadState(menu::SelectedSlot());
				break;

			case menu::Action::LoadRom:
				emu::RequestLoadRom(g_app.rom_dir + "/" + menu::SelectedRom());
				ApplyLookFor(g_app.rom_dir + "/" + menu::SelectedRom());
				break;

			case menu::Action::SaveGameLook:
				SaveGameLook();
				break;

			case menu::Action::ForgetGameLook:
				ForgetGameLook();
				break;

			case menu::Action::UpdateNow:
			{
				const updater::State state = updater::GetState(g_app.android);
				if (state == updater::State::CheckFailed || state == updater::State::Idle)
					updater::Check(g_app.android);
				else
					updater::Install(g_app.android);
				break;
			}

			case menu::Action::RedoAutoLook:
				emu::RequestAutoLook();
				break;

			case menu::Action::OpenDownloadPage:
				updater::OpenDownloadPage(g_app.android);
				break;

			case menu::Action::OpenFolder:
				menu::SetFolderList(menu::ChosenFolder(),
				                    ListFolders(menu::ChosenFolder()));
				break;

			case menu::Action::BindingsChanged:
				SaveScreenConfig();
				break;

			case menu::Action::SettingsReset:
				// The screen goes back in front of the player too.
				PlaceScreen(frame_state.predictedDisplayTime);
				g_app.menu_placed = false;
				SaveScreenConfig();
				break;

			case menu::Action::GrantStorage:
				RequestAllFilesAccess(app);
				break;

			case menu::Action::UseFolder:
				g_app.rom_dir = menu::CurrentFolder();
				menu::SetRomList(ListRoms(g_app.rom_dir));
				SaveScreenConfig();
				LOGI("ROM folder set to %s", g_app.rom_dir.c_str());
				break;

			default:
				break;
		}

		if (action == menu::Action::Recenter || !g_app.screen_tracked)
		{
			PlaceScreen(frame_state.predictedDisplayTime);
			g_app.menu_placed = false;
		}

		if (menu::IsOpen())
		{
			if (!g_app.menu_placed && g_app.screen_placed)
				PlaceMenu();
			UpdateGrab(frame_state.predictedDisplayTime);
		}
		else
		{
			g_app.held[0] = g_app.held[1] = App::Held::Nothing;
			g_app.two_hands = false;
		}

		const bool should_render = frame_state.shouldRender == XR_TRUE;
		bool have_backdrop = false;
		bool have_menu = false;
		int eyes_drawn = 0;
		bool have_splash = false;
		if (should_render && !g_app.splash_done)
		{
			if (!g_app.splash_started)
			{
				g_app.splash_started = true;
				g_app.splash_start = std::chrono::steady_clock::now();
				audio::PlayOnce(std::move(g_app.splash_sound));
			}
			const float seconds = std::chrono::duration<float>(
				std::chrono::steady_clock::now() - g_app.splash_start).count();
			have_splash = RenderSplash(seconds);
		}

		if (have_splash)
		{
			// Only the title, over the room or the dark.
		}
		else if (should_render)
		{
			have_backdrop = RenderBackdrop(frame_state.predictedDisplayTime);
			eyes_drawn = RenderFrame();
			have_menu = RenderMenu();
		}

		SubmitFrame(frame_state.predictedDisplayTime, eyes_drawn, have_backdrop, have_menu,
		            have_splash);

		// Once the emulator has settled, capture both eyes if asked to.

		static uint64_t frames = 0;

		// Cheap, and only every couple of seconds.
		if (frames % 120 == 0)
			EnsureRefreshRate();

		if (++frames % 300 == 0)
			LOGI("xr: %llu frames, backdrop=%d tracked=%d, screen at (%.2f %.2f %.2f) "
			     "r=%.1f s=%.0fmm split=%d mode7=%d menu=%d %.0fHz, emu frame %llu",
			     (unsigned long long) frames, (int) have_backdrop,
			     (int) g_app.screen_tracked,
			     g_app.screen_pose.position.x, g_app.screen_pose.position.y,
			     g_app.screen_pose.position.z, g_app.screen.radius,
			     g_app.screen.stereo * 1000.0f, (int) g_app.screen.layer_split,
			     (int) g_app.last_frame_mode7, (int) menu::IsOpen(), g_app.display_rate,
			     (unsigned long long) g_app.last_frame_serial);
	}

	SaveScreenConfig();
	Shutdown(app);
}
