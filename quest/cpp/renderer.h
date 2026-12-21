#pragma once

#include "emu.h"

#include <GLES3/gl3.h>

#include <string>

namespace renderer {

bool Init();
void Shutdown();

// Uploads a finished SNES frame, pixels and priority buffer both.
void UploadFrame(const emu::Frame &frame);

// Draws the uploaded frame into an OpenXR swapchain image.  `shift` is this
// eye's signed maximum horizontal displacement as a fraction of the image
// width, so it stays correct whatever the screen is resized to: zero renders
// the frame flat, and the two eyes take opposite signs for stereo.
void DrawEye(GLuint color_texture, int width, int height, float shift);

// Debug aid: writes the next two rendered eyes out as PPMs, so the stereo
// warp can be checked without a headset.
void RequestEyeDump(const std::string &path_prefix);

// The options menu is drawn on the CPU into an RGB565 buffer and shown as its
// own layer.
void UploadOverlay(const uint16_t *pixels, int width, int height);
void DrawOverlay(GLuint color_texture, int width, int height);

// 0 pixels, 1 sharp, 2 soft.
void SetFilter(int filter);

// Optional effects, each off at zero:
//   upscale       1: pixel-art smoothing (xBR), each layer on its own
//   screen_effect 1: scanlines, 2: scanlines and aperture grille
//   depth_blur    1: light, 2: strong; far layers softer than near ones
void SetEffects(int upscale, int screen_effect, int depth_blur);

// Scanline width, scanline darkness and CRT mask strength, as in ScreenGeometry.
void SetScreenGrain(int scan_width, int scan_dark, int crt_mask);

// Dissolves the picture towards its sides over `width` (a fraction of the
// screen's width; zero for a hard edge).  The faded part is written as
// transparency, premultiplied, so the layer has to be submitted with alpha
// blending for it to show whatever is behind the screen.
void SetEdgeFade(float width);

// 0 off, 1-3 how far the middle of a sprite comes forward.  `stereo` is the
// screen's own setting, in metres, which the volume is measured against.
void SetSpriteVolume(int level, float stereo);

// Gives each band of a layer the depth its scrolling speed implies.
void SetLineParallax(bool enabled);

// Forgets the framebuffers made for swapchain images, before those images are
// destroyed and new ones made (their names may come back for other images).
void ForgetFramebuffers();

// Trim applied before the picture is handed over; 1.0 leaves it alone, higher
// darkens.
void SetGamma(float gamma);

// For colours chosen by eye that have to be written to a linear target.
float SrgbToLinear(float value);

// Fills a swapchain image with a flat colour, for the backdrop layer.
void ClearSwapchainImage(GLuint color_texture, int width, int height,
                         float red, float green, float blue, float alpha = 1.0f);

} // namespace renderer
