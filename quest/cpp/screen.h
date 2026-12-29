#pragma once

// Set by the build; the fallback keeps a plain cmake build compiling.
#ifndef SNES9X_VR_VERSION
#define SNES9X_VR_VERSION "dev"
#endif

namespace vr {

struct ScreenGeometry {
	// Metres from the viewer to the screen. The apparent size comes from the
	// width angle rather than this, so distance changes where the screen sits
	// without changing how big it looks.
	float radius = 3.0f;
	float central_angle = 0.80f;  // radians of arc the screen covers
	float aspect = 4.0f / 3.0f;

	// Maximum separation between the eyes, in metres, for the farthest layer.
	// Expressed as a distance rather than in pixels because what matters is
	// how it compares to the eyes themselves: at one interpupillary distance
	// the far layer sits at infinity, and beyond that the eyes would have to
	// diverge, which nobody can fuse.
	float stereo = 0.02f;

	// Render each background and the sprites separately so a displaced layer
	// uncovers the one behind it, rather than warping the finished picture.
	// Costs one tile-rendering pass per active layer.
	bool layer_split = true;

	// How wide the blend across a texel edge is: 0 none, then progressively
	// wider, up to ordinary bilinear at the top.
	int filter = 1;

	// Trim on the way to the display; 1.0 leaves the picture alone, higher
	// darkens it.
	float gamma = 1.0f;

	// Pixel-art smoothing (xBR), done on each layer by itself: 0 off, 1 on.
	int upscale = 0;

	// What the glass looks like: 0 clean, 1 scanlines, 2 CRT (scanlines and
	// an aperture grille).
	int screen_effect = 0;

	// The grain of that effect.  Scanline width: 0 as a real set, then ever
	// thinner dark lines.  Darkness of the lines: 0 light ... 3 strong.  CRT
	// mask: 0 soft ... 2 strong.
	int scan_width = 0;
	int scan_dark = 2;
	int crt_mask = 1;

	// Softens the far layers more than the near ones: 0 off, 1 light, 2 strong.
	int depth_blur = 0;

	// How far in from the sides the picture dissolves into its surroundings:
	// 0 a hard edge, then progressively wider (see kEdgeFadeWidths).
	int edge_fade = 0;

	// The player's own room around the screen, seen through the headset's
	// cameras, instead of the dark surround.
	bool passthrough = true;

	// Gives the sprites some volume: each one bulges towards the player,
	// most in the middle and not at all at its outline.  0 off, then more.
	int sprite_volume = 0;

	// Each band of a layer at the depth its scrolling speed gives it, so a
	// game's own parallax becomes real depth.
	bool line_parallax = true;

	// Headset refresh rate: 0 picks the one that suits the game best (120 Hz
	// for a 60 Hz game where the headset offers it), otherwise an entry of
	// kDisplayRates.  A lower rate leaves the headset more time per frame.
	int display_rate = 0;

	int resolution = 0;

	// Let the demo a game plays by itself suggest a look for it, when it has
	// none of its own saved.
	bool auto_look = true;

	// Sound.  Crossfeed lets a little of each side into the other ear, the
	// way speakers in a room do, for the hard left/right mixes of the time.
	bool crossfeed = false;
	// Mega Drive: 0 the first model's chip, 1 the later one, 2 clean;
	// and the console's own low-pass, on as it was.
	int sound_chip = 0;
	bool sound_filter = true;
	// SNES: 0 the console's own (Gaussian), 1 sharper (cubic), 2 sharpest (sinc).
	int interpolation = 0;
};

constexpr int kDisplayRates[] = {0, 72, 90, 120};

// Size of the image the screen is drawn into, per eye: 0 high (2048x1536),
// 1 medium (1600x1200), 2 low (1280x960).
constexpr int kResolutionWidths[] = {2048, 1600, 1280};
constexpr int kResolutionHeights[] = {1536, 1200, 960};
constexpr int kResolutionCount = 3;
constexpr int kDisplayRateCount = 4;

constexpr int kSpriteVolumeCount = 4;

// Edge fade widths, as a fraction of the screen's width.
constexpr float kEdgeFadeWidths[] = {0.0f, 0.03f, 0.06f, 0.10f, 0.15f, 0.22f};
constexpr int kEdgeFadeCount = 6;

constexpr int kScreenEffectCount = 3;
constexpr int kScanWidthCount = 4;
constexpr int kScanDarkCount = 4;
constexpr int kCrtMaskCount = 3;
constexpr int kDepthBlurCount = 3;

constexpr float kMinGamma = 0.6f;
constexpr float kMaxGamma = 1.8f;

constexpr int kFilterCount = 5;

constexpr float kMinRadius = 1.0f;
constexpr float kMaxRadius = 12.0f;
constexpr float kMinAngle = 0.25f;
constexpr float kMaxAngle = 1.9f;

// Half a typical interpupillary distance: the far layer then sits at roughly
// twice the screen distance, which reads as depth without straining.
constexpr float kMaxStereo = 0.032f;

} // namespace vr
