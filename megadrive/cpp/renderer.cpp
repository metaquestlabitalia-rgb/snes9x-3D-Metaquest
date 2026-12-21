#include "renderer.h"
#include "log.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <vector>
#include <string>

namespace renderer {
namespace {

constexpr int kTexWidth = 512;   // widest picture the frontend takes
constexpr int kTexHeight = 478;  // tallest picture the frontend takes

GLuint g_frame_texture = 0;
GLuint g_depth_texture = 0;
GLuint g_ramp_texture = 0;
GLuint g_mode7_texture = 0;
GLuint g_object_texture = 0;
bool g_object_depth = false;
GLuint g_layer_colour = 0;      // GL_TEXTURE_2D_ARRAY, one slice per layer
GLuint g_layer_coverage = 0;
uint8_t g_layer_priority[emu::kLayerCount] = {};
bool g_layered = false;
bool g_layer_mode7[emu::kLayerCount] = {};
int g_filter = 1;
float g_gamma = 1.0f;
GLuint g_overlay_texture = 0;

// Pixel-art upscale: one slice per layer plus the composite, big enough for
// 4x a 320x240 picture or 2x the SNES's widest and tallest.
constexpr int kUpscaledWidth = 1280;
constexpr int kUpscaledHeight = 960;
GLuint g_upscaled = 0;
GLuint g_upscale_program = 0;
GLuint g_upscale_fbo[emu::kLayerCount + 1] = {};
bool g_upscale_enabled = false;
bool g_upscaled_valid = false;
float g_upscale_factor = 1.0f;

int g_screen_effect = 0;

// Sprite volume: for every sprite pixel, how far it is from the sprite's
// outline, shaped into a dome.  Rebuilt per frame on the CPU, it is tiny.
GLuint g_puff_texture = 0;
std::vector<uint8_t> g_puff;
std::vector<uint8_t> g_puff_distance;
int g_sprite_volume = 0;

// Line parallax, one row per scanline and one line per layer.
GLuint g_parallax_texture = 0;
bool g_line_parallax = true;
bool g_parallax_valid = false;
int g_parallax_reference = -1;
float g_stereo = 0.02f;
bool g_puff_valid = false;
float g_edge_fade = 0.0f;
int g_depth_blur = 0;
int g_frame_width = 256;
int g_frame_height = 224;
GLuint g_overlay_program = 0;
int g_overlay_width = 0;
int g_overlay_height = 0;
GLuint g_program = 0;
GLuint g_vao = 0;
GLint  g_loc_source_size = -1;
GLint  g_loc_visible = -1;
GLint  g_loc_shift = -1;
GLint  g_loc_frame = -1;
GLint  g_loc_depth = -1;
GLint  g_loc_ramp = -1;

// How recently each priority value carried a meaningful part of the picture.
// Decayed rather than rebuilt per frame: if the set of layers were re-ranked
// the instant a sprite layer appeared or vanished, the whole scene would jump
// in depth.
float g_layer_presence[256] = {};

// Priority value -> depth, the same ramp the shader samples, kept on the CPU
// so per-layer shifts can be worked out before drawing.
uint8_t g_ramp[256] = {};

std::string g_eye_dump_prefix;
int g_eye_dumps_pending = 0;

std::map<GLuint, GLuint> g_framebuffers;  // swapchain texture -> FBO

// Visible fraction of the source texture, updated per frame because the core
// switches between 256/512 wide and 224/239 tall modes.
float g_visible_u = 1.0f;
float g_visible_v = 1.0f;

const char *kVertexShader = R"(#version 300 es
out vec2 vUV;
void main()
{
    // Full-screen triangle; no vertex buffer needed.
    vec2 pos = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    vUV = pos;
    gl_Position = vec4(pos * 2.0 - 1.0, 0.0, 1.0);
}
)";

// "Sharp bilinear": interpolate only across the last texel of each edge, which
// keeps the pixel grid crisp on a large virtual screen without the shimmer
// nearest-neighbour picks up under timewarp reprojection.
// The core writes a per-pixel priority value into GFX.ZBuffer as it composites
// the layers, so layer ordering is already there for free.  Turning that into
// stereo means displacing each pixel horizontally by an amount that depends on
// its layer: the frontmost layer stays on the screen plane and everything
// behind it is pushed back, so nothing ever pops out past the screen edge.
//
// The displacement is resolved by backward search -- for each output pixel,
// find the source pixel that lands on it -- which duplicates rather than tears
// at layer boundaries.  Splitting the layers properly comes next.
const char *kFragmentShader = R"(#version 300 es
precision mediump float;
precision mediump sampler2DArray;

#define LAYERS 5

in vec2 vUV;
out vec4 fragColor;

uniform sampler2D uFrame;
uniform sampler2D uDepth;
uniform sampler2D uRamp;    // priority value -> depth, built on the CPU
uniform vec2 uSourceSize;   // texels of the whole texture
uniform vec2 uVisible;      // fraction of the texture the frame occupies
uniform float uShift;       // signed max displacement, as a fraction of image width

// Layer split: each background and the sprites arrive separately, so each can
// be displaced as a whole and whatever sits behind it shows through where it
// moves.  uLayerShift is already resolved per layer on the CPU.
uniform sampler2DArray uLayerColour;
uniform sampler2DArray uLayerCoverage;
uniform float uLayerShift[LAYERS];
uniform float uLayerActive[LAYERS];
uniform float uLayerMode7[LAYERS];
uniform float uBackdropShift;
uniform sampler2D uMode7Depth;    // one entry per scanline
uniform sampler2D uObjectDepth;   // per pixel, for the sprite layer
uniform float uObjectLayer;       // which layer that is, or -1
uniform bool uLayered;
uniform float uFilterMode;   // 0 nearest, 1 blended edge, 2 bilinear
uniform float uFilterWidth;  // how many texels wide that edge blend is
uniform float uGamma;        // trim, 1.0 leaves the picture alone

// Pixel-art upscale: each layer redrawn at a whole multiple of its size with
// its staircases smoothed, alpha included, once per emulated frame.  Without
// the layer split it is the composite instead, in the last slice.
// Premultiplied colour.
uniform bool uUpscaled;
uniform sampler2DArray uUpscaledLayers;
uniform float uUpscaleFactor;
uniform vec2 uUpscaledSize;

// Depth blur: how far, in source texels, each layer is spread, and the
// backdrop behind them all.
uniform float uLayerBlur[LAYERS];
uniform float uBackdropBlur;

// Screen effect: 0 none, 1 scanlines, 2 scanlines and aperture grille.
uniform float uScreenEffect;

// The grain: how thin the dark lines are (0 the original beam, above that
// a flatter beam with a narrower gap), how much they darken, how much the
// brightness is lifted to make up for it, and the CRT mask's dim stripes
// with their own make-up.
uniform float uScanHalf;
uniform float uScanDark;
uniform float uScanGain;
uniform float uMaskDim;
uniform float uMaskGain;

// Width of the fade into the surroundings, as a fraction of the screen's
// width, or zero for a hard edge.
uniform float uEdgeFade;

// Sprite volume: per-texel thickness of the sprite layer (0 at the outline,
// 1 well inside), and how far that brings it forward.
uniform sampler2D uPuff;

// Line parallax: per scanline and layer, scroll speed against the reference
// layer (halved) and how sure that is.
uniform sampler2D uRowParallax;
uniform bool uParallax;
uniform int uParallaxReference;
uniform float uPuffStrength;
uniform float uPuffLayer;
uniform vec2 uScanGrid;      // source columns and lines the effect follows


// The swapchain is sRGB, so whatever is written gets encoded on the way in.
// The picture is already display-referred, so it is taken back to linear here
// and the hardware's encode restores it exactly.  Skipping this is what makes
// everything look washed out.
vec3 ToLinear(vec3 colour)
{
    return mix(colour / 12.92,
               pow((colour + 0.055) / 1.055, vec3(2.4)),
               step(vec3(0.04045), colour));
}

// Screen-space size of one source texel.  Worked out once in main(), because
// derivatives are only defined where every fragment in a quad takes the same
// path, and the sampling below happens inside branches that differ per pixel.
vec2 gTexelScale;

// Same for the scanline grid.
vec2 gGridScale;

// How much of the neighbouring texel to mix in, per axis.
//
// The blend is confined to a band around the texel edge whose width is given
// in screen pixels. One pixel wide is just enough to take the stair-steps off
// while the grid still reads as a grid; widening it walks towards bilinear,
// and past a certain point it is bilinear, so that is its own mode rather
// than an ever-larger number.
vec2 FilterWeights(vec2 frac)
{
    if (uFilterMode < 0.5)
        return step(vec2(0.5), frac);

    if (uFilterMode > 1.5)
        return frac;

    return clamp((frac - 0.5) / (gTexelScale * uFilterWidth) + 0.5, 0.0, 1.0);
}

// Same idea for the composite, which has real neighbours everywhere and so can
// lean on the hardware filter: nudge the sample point instead of weighting.
vec2 SharpUV(vec2 uv)
{
    vec2 texel = uv * uSourceSize;
    vec2 centre = floor(texel) + 0.5;
    vec2 frac = texel - centre;

    if (uFilterMode < 0.5)
        return centre / uSourceSize;

    if (uFilterMode > 1.5)
        return uv;

    return (centre + clamp(frac / (gTexelScale * uFilterWidth), -0.5, 0.5)) /
           uSourceSize;
}

// A layer's buffer holds nothing outside its own coverage, so an ordinary
// bilinear tap near a layer edge would blend the picture with whatever was
// last left there.  Weighting each tap by its coverage keeps the filtering and
// drops the contributions that are not real.
vec4 SampleLayer(vec2 uv, float layer)
{
    vec2 texel = uv * uSourceSize - 0.5;
    vec2 corner = floor(texel);
    vec2 weights = FilterWeights(texel - corner);

    vec3 total = vec3(0.0);
    float sum = 0.0;

    for (int j = 0; j < 2; j++)
        for (int i = 0; i < 2; i++)
        {
            vec2 point = (corner + vec2(float(i), float(j)) + 0.5) / uSourceSize;
            float covered = step(0.5 / 255.0,
                                 texture(uLayerCoverage, vec3(point, layer)).r);
            float weight = (i == 0 ? 1.0 - weights.x : weights.x) *
                           (j == 0 ? 1.0 - weights.y : weights.y) * covered;

            total += texture(uLayerColour, vec3(point, layer)).rgb * weight;
            sum += weight;
        }

    // Every tap fell outside the layer, which happens at a one-texel sliver;
    // fall back to the texel actually under the sample point.
    if (sum <= 0.0)
        return texture(uLayerColour, vec3(uv, layer));

    return vec4(total / sum, 1.0);
}

// The four diagonal neighbours at `radius` source texels, for the depth blur.
// A rotated grid rather than a square one, so four taps cover both axes.
vec2 BlurOffset(int tap, float radius)
{
    vec2 dir = tap == 0 ? vec2(0.5, 1.0) : tap == 1 ? vec2(-1.0, 0.5)
             : tap == 2 ? vec2(-0.5, -1.0) : vec2(1.0, -0.5);
    return dir * (radius * 0.8944) / uSourceSize;
}

// SampleLayer spread over a small disc, for a layer the depth blur softens.
// Taps that land outside the layer drop out, so its edge stays where it is.
vec4 SampleLayerBlurred(vec2 uv, float layer, float radius)
{
    vec4 centre = SampleLayer(uv, layer);
    if (radius < 0.05)
        return centre;

    vec3 total = centre.rgb * 2.0;
    float sum = 2.0;
    for (int tap = 0; tap < 4; tap++)
    {
        vec2 point = uv + BlurOffset(tap, radius);
        float covered = step(0.5 / 255.0, texture(uLayerCoverage, vec3(point, layer)).r);
        total += texture(uLayerColour, vec3(point, layer)).rgb * covered;
        sum += covered;
    }
    return vec4(total / sum, 1.0);
}

vec3 SampleFrame(vec2 uv, float radius)
{
    vec3 centre = texture(uFrame, SharpUV(uv)).rgb;
    if (radius < 0.05)
        return centre;

    vec3 total = centre * 2.0;
    for (int tap = 0; tap < 4; tap++)
        total += texture(uFrame, uv + BlurOffset(tap, radius)).rgb;
    return total / 6.0;
}

// The upscaled slices are addressed in their own texels: source texel times
// the factor.
vec4 SampleUpscaled(vec2 uv, float slice)
{
    vec2 point = uv * uSourceSize * uUpscaleFactor / uUpscaledSize;
    return texture(uUpscaledLayers, vec3(point, slice));
}

vec4 SampleUpscaledBlurred(vec2 uv, float slice, float radius)
{
    vec4 centre = SampleUpscaled(uv, slice);
    if (radius < 0.05)
        return centre;

    // Premultiplied, so a plain average blurs the edge's alpha along with
    // its colour.
    vec4 total = centre * 2.0;
    for (int tap = 0; tap < 4; tap++)
        total += SampleUpscaled(uv + BlurOffset(tap, radius), slice);
    return total / 6.0;
}

// Priority values are an ordering, not a distance: two adjacent layers differ
// by one, wherever in the range they happen to sit.  The ramp spreads whatever
// layers this scene actually uses evenly between the backdrop and the screen
// plane.
float LayerDepth(vec2 uv)
{
    float priority = texture(uDepth, uv).r;
    return texture(uRamp, vec2(priority * (255.0 / 256.0) + (0.5 / 256.0), 0.5)).r;
}

// How far layer i moves at this pixel.
float LayerDisplacement(int i, vec2 base, float mode7Shift)
{
    if (uObjectLayer == float(i))
        return uBackdropShift * (1.0 - texture(uObjectDepth, base).r);
    if (uLayerMode7[i] > 0.5)
        return mode7Shift;

    if (uParallax)
    {
        // A line that scrolls at the reference layer's speed sits at that
        // layer's depth; one that stands still while the scene moves is at
        // the far end; one twice as fast is on the screen plane.  How sure
        // the estimate is decides how much it overrides the layer's depth.
        int row = int(base.y * uSourceSize.y);
        vec2 estimate = texelFetch(uRowParallax, ivec2(row, i), 0).rg;
        if (estimate.g > 0.0)
        {
            float speed = estimate.r * 2.0;
            float reference = uLayerShift[uParallaxReference];
            float shift = speed >= 1.0 ? reference * (2.0 - speed)
                                       : mix(uBackdropShift, reference, speed);
            return mix(uLayerShift[i], shift, estimate.g);
        }
    }

    return uLayerShift[i];
}

// Where layer i is sampled for this screen pixel.  With sprite volume on,
// the sprites' own displacement depends on the texel found, so it is found
// by a short search, the same way the warp mode resolves its depth.
vec2 LayerUV(int i, vec2 base, float mode7Shift)
{
    float displacement = LayerDisplacement(i, base, mode7Shift);
    vec2 uv = vec2(clamp(base.x + displacement, 0.0, uVisible.x), base.y);

    if (uPuffStrength > 0.0 && uPuffLayer == float(i))
    {
        for (int n = 0; n < 4; n++)
        {
            float thickness = texture(uPuff, uv).r;
            uv.x = clamp(base.x + displacement - uBackdropShift * uPuffStrength * thickness,
                         0.0, uVisible.x);
        }
    }

    return uv;
}

float Mode7Shift(vec2 base)
{
    // Mode 7 rows each sit at their own distance, so that layer's
    // displacement is read per row instead of being one value for the
    // whole layer.  This is the one case where the depth is real
    // geometry rather than an ordering.
    float row = base.y / uVisible.y;
    return uBackdropShift * (1.0 - texture(uMode7Depth, vec2(row, 0.5)).r);
}

vec3 Layered(vec2 base)
{
    // Whichever layer has the highest priority at this pixel wins, which
    // is the same rule the core's own compositing uses.
    float bestPriority = 0.0;
    vec2 bestUV = base;
    float bestLayer = -1.0;
    float bestBlur = 0.0;
    float mode7Shift = Mode7Shift(base);

    for (int i = 0; i < LAYERS; i++)
    {
        if (uLayerActive[i] < 0.5)
            continue;

        vec2 uv = LayerUV(i, base, mode7Shift);
        float priority = texture(uLayerCoverage, vec3(uv, float(i))).r;

        if (priority > bestPriority)
        {
            bestPriority = priority;
            bestUV = uv;
            bestLayer = float(i);
            bestBlur = uLayerBlur[i];
        }
    }

    if (bestLayer < 0.0)
    {
        // Nothing covered this pixel, so it is backdrop.  Take it from the
        // composite, displaced as far as anything goes.
        vec2 uv = vec2(clamp(base.x + uBackdropShift, 0.0, uVisible.x), base.y);
        return SampleFrame(uv, uBackdropBlur);
    }

    return SampleLayerBlurred(bestUV, bestLayer, bestBlur).rgb;
}

// The upscaled layers have soft, anti-aliased edges, so instead of one layer
// winning outright they are laid over each other front to back.  The order
// still comes from the priorities, so it matches the console's.
vec3 LayeredUpscaled(vec2 base)
{
    float mode7Shift = Mode7Shift(base);
    vec4 colour[LAYERS];
    float priority[LAYERS];

    for (int i = 0; i < LAYERS; i++)
    {
        colour[i] = vec4(0.0);
        priority[i] = 0.0;
        if (uLayerActive[i] < 0.5)
            continue;

        vec2 uv = LayerUV(i, base, mode7Shift);
        colour[i] = SampleUpscaledBlurred(uv, float(i), uLayerBlur[i]);
        if (colour[i].a < 1.0 / 255.0)
            continue;

        // The smoothed edge reaches a little past the texels the layer
        // covers, where its priority reads zero; borrow a neighbour's.
        float p = texture(uLayerCoverage, vec3(uv, float(i))).r;
        if (p <= 0.0)
        {
            vec2 half_texel = 0.5 / uSourceSize;
            p = max(max(texture(uLayerCoverage, vec3(uv + vec2( half_texel.x,  half_texel.y), float(i))).r,
                        texture(uLayerCoverage, vec3(uv + vec2(-half_texel.x,  half_texel.y), float(i))).r),
                    max(texture(uLayerCoverage, vec3(uv + vec2( half_texel.x, -half_texel.y), float(i))).r,
                        texture(uLayerCoverage, vec3(uv + vec2(-half_texel.x, -half_texel.y), float(i))).r));
        }
        priority[i] = max(p, 1.0 / 255.0);
    }

    vec4 total = vec4(0.0);
    for (int pass = 0; pass < LAYERS; pass++)
    {
        int front = -1;
        float best = 0.0;
        for (int i = 0; i < LAYERS; i++)
            if (priority[i] > best)
            {
                best = priority[i];
                front = i;
            }

        if (front < 0 || total.a > 0.996)
            break;

        for (int i = 0; i < LAYERS; i++)
            if (i == front)
            {
                total += (1.0 - total.a) * colour[i];
                priority[i] = 0.0;
            }
    }

    vec2 uv = vec2(clamp(base.x + uBackdropShift, 0.0, uVisible.x), base.y);
    vec3 backdrop = SampleFrame(uv, uBackdropBlur);
    return total.rgb + (1.0 - total.a) * backdrop;
}

// No split available: displace the composite by the depth found at each
// pixel, resolved by backward search.  Duplicates rather than tears at layer
// boundaries.
vec3 Warp(vec2 base)
{
    vec2 uv = base;

    if (uShift != 0.0)
    {
        for (int i = 0; i < 4; i++)
        {
            float displacement = uShift * uVisible.x * (1.0 - LayerDepth(uv));
            uv.x = clamp(base.x + displacement, 0.0, uVisible.x);
        }
    }

    if (uUpscaled)
        return SampleUpscaled(uv, float(LAYERS)).rgb;
    return texture(uFrame, SharpUV(uv)).rgb;
}

// Scanlines and an aperture grille, laid on the glass rather than the picture:
// they follow the screen, not the layers moving behind it.  Both fade out
// where their lines would come out finer than the display can show, which is
// what would otherwise shimmer.
vec3 ScreenEffect(vec3 colour, vec2 base)
{
    if (uScreenEffect < 0.5)
        return colour;

    vec2 grid = base / uVisible * uScanGrid;

    // A beam that is narrow in the dark and spreads in the bright, the way a
    // real one does, so highlights keep their weight.
    float bright = max(max(colour.r, colour.g), colour.b);
    float offset = fract(grid.y) - 0.5;
    float beam;
    if (uScanHalf <= 0.0)
    {
        float sigma = mix(0.20, 0.34, bright);
        beam = exp(-offset * offset / (2.0 * sigma * sigma));
    }
    else
    {
        // A flat-topped beam: lit most of the way, then a short, sharp dark
        // gap.  Half the line height at half brightness is uScanHalf.
        // The gap is only a pixel or two on the display, so it is averaged
        // over the pixel's height; sampled once it would come and go between
        // lines and show as stray black stripes.
        // Never a gap under about two display pixels: finer than that, it
        // lands sometimes in one pixel and sometimes across two, and beats
        // into a pattern of darker lines.
        float half_width = min(uScanHalf * mix(0.94, 1.06, bright),
                               0.5 - 0.9 * gGridScale.y);
        half_width = max(half_width, 0.30);
        float w = half_width / 0.9407;   // ln(2) ^ (1/6)
        beam = 0.0;
        for (int i = 0; i < 4; i++)
        {
            float o = fract(grid.y + gGridScale.y * (float(i) - 1.5) * 0.3) - 0.5;
            float x = abs(o) / w;
            float x2 = x * x;
            beam += 0.25 * exp(-x2 * x2 * x2);
        }
        // Between lines it goes as dark as the original beam does, no
        // darker: thinner, not blacker.
        beam = mix(0.18, 1.0, beam);
    }
    float visible = clamp(1.0 / gGridScale.y / 3.0 - 0.5, 0.0, 1.0);
    colour *= mix(1.0, beam * uScanGain, uScanDark * visible);

    if (uScreenEffect > 1.5)
    {
        // Three phosphor stripes to each source pixel.
        float stripe = fract(grid.x) * 3.0;
        vec3 mask = vec3(stripe < 1.0 ? 1.0 : uMaskDim,
                         stripe >= 1.0 && stripe < 2.0 ? 1.0 : uMaskDim,
                         stripe >= 2.0 ? 1.0 : uMaskDim);
        float fine = clamp(1.0 / (gGridScale.x * 3.0) / 1.5 - 0.5, 0.0, 1.0);
        colour *= mix(vec3(1.0), mask * uMaskGain, fine);
    }

    return clamp(colour, 0.0, 1.0);
}

void main()
{
    vec2 base = vec2(vUV.x, 1.0 - vUV.y) * uVisible;
    gTexelScale = max(fwidth(base * uSourceSize), vec2(1e-4));
    gGridScale = max(fwidth(base / uVisible * uScanGrid), vec2(1e-4));

    vec3 colour;
    if (uLayered)
        colour = uUpscaled ? LayeredUpscaled(base) : Layered(base);
    else
        colour = Warp(base);

    colour = ScreenEffect(colour, base);

    // The same physical width on every side: the screen is 4:3, so the fade
    // is a third deeper, in picture units, at the top and bottom.
    float alpha = 1.0;
    if (uEdgeFade > 0.0)
    {
        vec2 p = base / uVisible;
        vec2 edge = min(p, 1.0 - p);
        alpha = smoothstep(0.0, uEdgeFade, edge.x) *
                smoothstep(0.0, uEdgeFade * (4.0 / 3.0), edge.y);
    }

    fragColor = vec4(ToLinear(pow(colour, vec3(uGamma))) * alpha, alpha);
}
)";

// Pixel-art upscale, after Hyllian's xBR level 2: each output pixel finds the
// source texel it falls in and, near a corner of it, decides from the 5x5
// neighbourhood whether an edge runs through there at 45, 30 or 60 degrees.
// If one does, the corner is blended towards the neighbour across the edge.
//
// It runs on one layer at a time, so transparency is just another colour
// here: a sprite's outline is smoothed against nothing at all, and comes out
// as an anti-aliased edge in the alpha rather than a blend with whatever
// happens to be behind it.  Colour is premultiplied throughout.
const char *kUpscaleShader = R"(#version 300 es
precision highp float;
precision highp int;
precision mediump sampler2DArray;

out vec4 fragColor;

uniform sampler2D uFrame;
uniform sampler2DArray uLayerColour;
uniform sampler2DArray uLayerCoverage;
uniform int uSlice;          // layer, or -1 for the composite
uniform ivec2 uFrameSize;    // source texels in use
uniform float uFactor;       // output texels per source texel

vec4 Fetch(ivec2 p)
{
    p = clamp(p, ivec2(0), uFrameSize - 1);
    if (uSlice < 0)
        return vec4(texelFetch(uFrame, p, 0).rgb, 1.0);
    if (texelFetch(uLayerCoverage, ivec3(p, uSlice), 0).r <= 0.0)
        return vec4(0.0);
    return vec4(texelFetch(uLayerColour, ivec3(p, uSlice), 0).rgb, 1.0);
}

// Difference between two texels as the eye weighs it: brightness counts most,
// then hue, and a texel against transparency counts as fully different.
float Diff(vec4 a, vec4 b)
{
    const mat3 yuv = mat3(0.299, -0.169,  0.500,
                          0.587, -0.331, -0.419,
                          0.114,  0.500, -0.081);
    vec3 d = abs(yuv * (a.rgb - b.rgb));
    return d.x * 1.0 + d.y * 0.5 + d.z * 0.5 + abs(a.a - b.a) * 2.0;
}

bool Same(vec4 a, vec4 b) { return Diff(a, b) < 0.06; }

ivec2 Rotate(ivec2 o, int k)
{
    for (int i = 0; i < 4; i++)
        if (i < k)
            o = ivec2(o.y, -o.x);
    return o;
}

vec2 RotateBack(vec2 q, int k)
{
    // Inverse of Rotate, about the texel centre.
    vec2 c = q - 0.5;
    for (int i = 0; i < 4; i++)
        if (i < k)
            c = vec2(-c.y, c.x);
    return c + 0.5;
}

// The 5x5 neighbourhood, read once (the corners are never used).
vec4 gNear[25];

vec4 Near(ivec2 offset, int k)
{
    ivec2 o = Rotate(offset, k);
    return gNear[(o.y + 2) * 5 + (o.x + 2)];
}

void main()
{
    vec2 position = gl_FragCoord.xy / uFactor;
    ivec2 centre = ivec2(floor(position));
    vec2 fp = fract(position);

    vec4 E = Fetch(centre);

    // Inside a flat area there is no edge to follow, which is most of the
    // picture: those texels are done after five reads instead of twenty-one.
    if (Same(E, Fetch(centre + ivec2(1, 0))) && Same(E, Fetch(centre + ivec2(-1, 0))) &&
        Same(E, Fetch(centre + ivec2(0, 1))) && Same(E, Fetch(centre + ivec2(0, -1))))
    {
        fragColor = E;
        return;
    }

    for (int y = -2; y <= 2; y++)
        for (int x = -2; x <= 2; x++)
            gNear[(y + 2) * 5 + (x + 2)] =
                (abs(x) == 2 && abs(y) == 2) ? vec4(0.0) : Fetch(centre + ivec2(x, y));

    vec4 result[4];
    float amount[4];

    for (int k = 0; k < 4; k++)
    {
        // Name the neighbours as if this corner were the bottom-right one.
        vec4 F  = Near(ivec2( 1,  0), k);
        vec4 H  = Near(ivec2( 0,  1), k);
        vec4 I  = Near(ivec2( 1,  1), k);
        vec4 B  = Near(ivec2( 0, -1), k);
        vec4 D  = Near(ivec2(-1,  0), k);
        vec4 C  = Near(ivec2( 1, -1), k);
        vec4 G  = Near(ivec2(-1,  1), k);
        vec4 F4 = Near(ivec2( 2,  0), k);
        vec4 I4 = Near(ivec2( 2,  1), k);
        vec4 H5 = Near(ivec2( 0,  2), k);
        vec4 I5 = Near(ivec2( 1,  2), k);

        vec2 q = RotateBack(fp, k);

        result[k] = E;
        amount[k] = 0.0;

        bool level0 = !Same(E, F) && !Same(E, H);
        if (!level0)
            continue;

        bool level1 = (!Same(F, B) && !Same(F, C)) || (!Same(H, D) && !Same(H, G)) ||
                      (Same(E, I) && ((!Same(F, F4) && !Same(F, I4)) ||
                                      (!Same(H, H5) && !Same(H, I5)))) ||
                      Same(E, G) || Same(E, C);

        // Which way the edge runs: across E-I, or across F-H.
        float across = Diff(E, C) + Diff(E, G) + Diff(I, H5) + Diff(I, F4) + 4.0 * Diff(H, F);
        float along  = Diff(H, D) + Diff(H, I5) + Diff(F, I4) + Diff(F, B) + 4.0 * Diff(E, I);

        bool edgeInner = across <= along;
        bool edge = across < along && level1;
        bool edgeShallow = edge && 2.0 * Diff(F, G) <= Diff(H, C) && !Same(E, G) && !Same(D, G);
        bool edgeSteep   = edge && Diff(F, G) >= 2.0 * Diff(H, C) && !Same(E, C) && !Same(B, C);

        // How far into the blend this point is, for each line the edge
        // might follow.  The width of the ramp is what anti-aliases it.
        const float delta = 0.3;
        float a45   = clamp((q.x + q.y       + delta - 1.5 ) / (2.0 * delta), 0.0, 1.0);
        float a45i  = clamp((q.x + q.y       + delta - 1.75) / (2.0 * delta), 0.0, 1.0);
        float a30   = clamp((q.y + 0.5 * q.x + delta - 1.0 ) / (2.0 * delta), 0.0, 1.0);
        float a60   = clamp((q.y + 2.0 * q.x + delta - 2.0 ) / (2.0 * delta), 0.0, 1.0);

        float blend = max(max(edge ? a45 : 0.0, edgeInner ? a45i : 0.0),
                          max(edgeShallow ? a30 : 0.0, edgeSteep ? a60 : 0.0));

        vec4 towards = Diff(E, F) <= Diff(E, H) ? F : H;
        result[k] = mix(E, towards, blend);
        amount[k] = blend;
    }

    // Opposite corners never overlap, so each pair folds into one result;
    // of the two, the one that moved furthest from E is the edge.
    vec4 first  = amount[0] >= amount[2] ? result[0] : result[2];
    vec4 second = amount[1] >= amount[3] ? result[1] : result[3];
    fragColor = Diff(E, first) >= Diff(E, second) ? first : second;
}
)";

const char *kOverlayFragmentShader = R"(#version 300 es
precision mediump float;

in vec2 vUV;
out vec4 fragColor;

uniform sampler2D uOverlay;

vec3 ToLinear(vec3 colour)
{
    return mix(colour / 12.92,
               pow((colour + 0.055) / 1.055, vec3(2.4)),
               step(vec3(0.04045), colour));
}

void main()
{
    fragColor = texture(uOverlay, vec2(vUV.x, 1.0 - vUV.y));
    fragColor.rgb = ToLinear(fragColor.rgb);
}
)";

GLuint CompileShader(GLenum type, const char *source)
{
	GLuint shader = glCreateShader(type);
	glShaderSource(shader, 1, &source, nullptr);
	glCompileShader(shader);

	GLint ok = GL_FALSE;
	glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
	if (!ok)
	{
		char info[1024];
		glGetShaderInfoLog(shader, sizeof(info), nullptr, info);
		LOGE("gl: shader compile failed: %s", info);
		glDeleteShader(shader);
		return 0;
	}

	return shader;
}

// Ranks the priority values this frame uses and spreads them evenly across the
// depth range, so that adjacent layers separate by a usable amount no matter
// how close together their priority numbers happen to be.
void UpdateLayerRamp(const emu::Frame &frame)
{
	// A layer has to cover a little ground before it earns a depth slot,
	// otherwise a handful of stray pixels compresses everything else.
	constexpr uint32_t kMinPixels = 64;
	constexpr float kDecay = 0.99f;
	constexpr float kForgotten = 0.05f;

	uint32_t histogram[256] = {};
	for (int y = 0; y < frame.height; y++)
	{
		const uint8_t *row = frame.depth + y * frame.pitch_pixels;
		for (int x = 0; x < frame.width; x++)
			histogram[row[x]]++;
	}

	int layers = 0;
	for (int value = 0; value < 256; value++)
	{
		g_layer_presence[value] *= kDecay;
		if (histogram[value] >= kMinPixels)
			g_layer_presence[value] = 1.0f;
		if (g_layer_presence[value] > kForgotten)
			layers++;
	}

	const float steps = layers > 1 ? static_cast<float>(layers - 1) : 1.0f;
	int rank = 0;
	uint8_t last = 0;

	for (int value = 0; value < 256; value++)
	{
		if (g_layer_presence[value] > kForgotten)
		{
			last = static_cast<uint8_t>(255.0f * rank / steps + 0.5f);
			rank++;
		}
		g_ramp[value] = last;
	}

	glBindTexture(GL_TEXTURE_2D, g_ramp_texture);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 1, GL_RED, GL_UNSIGNED_BYTE, g_ramp);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
}

void DumpBoundFramebuffer(int width, int height, const std::string &path)
{
	std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4);
	glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());

	FILE *file = fopen(path.c_str(), "wb");
	if (!file)
		return;

	fprintf(file, "P6\n%d %d\n255\n", width, height);
	for (int y = height - 1; y >= 0; y--)          // GL reads bottom-up
		for (int x = 0; x < width; x++)
		{
			const uint8_t *pixel = &pixels[(static_cast<size_t>(y) * width + x) * 4];
			fwrite(pixel, 1, 3, file);
		}

	fclose(file);
	LOGI("dumped eye image to %s", path.c_str());
}

// The sprite layer: the last slot in both frontends.
constexpr int kSpriteLayer = emu::kLayerCount - 1;

// How many texels in from its outline a sprite reaches full thickness.  Small
// sprites come out as a dome, big ones as a slab with rounded edges.
constexpr int kPuffRadius = 9;

// Distance of every covered sprite texel from the nearest uncovered one, by a
// two-pass chamfer (2 straight, 3 diagonal), then shaped into a dome.
void BuildPuff(const emu::Frame &frame)
{
	const int w = frame.width;
	const int h = frame.height;
	const uint8_t *cover = frame.layer_depth[kSpriteLayer];
	const int pitch = frame.pitch_pixels;

	g_puff_distance.assign(static_cast<size_t>(w) * h, 0);
	uint8_t *d = g_puff_distance.data();
	const uint8_t far = static_cast<uint8_t>(kPuffRadius * 2 + 2);

	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++)
		{
			uint8_t &cell = d[y * w + x];
			if (!cover[y * pitch + x])
			{
				cell = 0;
				continue;
			}

			// The picture's own edge counts as an outline too.
			int best = (x == 0 || y == 0) ? 2 : far;
			if (x > 0) best = std::min(best, d[y * w + x - 1] + 2);
			if (y > 0) best = std::min(best, d[(y - 1) * w + x] + 2);
			if (x > 0 && y > 0) best = std::min(best, d[(y - 1) * w + x - 1] + 3);
			if (x < w - 1 && y > 0) best = std::min(best, d[(y - 1) * w + x + 1] + 3);
			cell = static_cast<uint8_t>(std::min<int>(best, far));
		}

	for (int y = h - 1; y >= 0; y--)
		for (int x = w - 1; x >= 0; x--)
		{
			uint8_t &cell = d[y * w + x];
			if (cell == 0)
				continue;

			int best = cell;
			if (x == w - 1 || y == h - 1) best = std::min(best, 2);
			if (x < w - 1) best = std::min(best, d[y * w + x + 1] + 2);
			if (y < h - 1) best = std::min(best, d[(y + 1) * w + x] + 2);
			if (x < w - 1 && y < h - 1) best = std::min(best, d[(y + 1) * w + x + 1] + 3);
			if (x > 0 && y < h - 1) best = std::min(best, d[(y + 1) * w + x - 1] + 3);
			cell = static_cast<uint8_t>(best);
		}

	// Half a texel in at the outline, rising as a quarter circle.
	g_puff.assign(static_cast<size_t>(w) * h, 0);
	for (int i = 0; i < w * h; i++)
	{
		if (!d[i])
			continue;
		const float t = std::min(1.0f, (d[i] * 0.5f - 0.5f) / kPuffRadius);
		const float dome = std::sqrt(std::max(0.0f, 1.0f - (1.0f - t) * (1.0f - t)));
		g_puff[i] = static_cast<uint8_t>(dome * 255.0f + 0.5f);
	}

	glBindTexture(GL_TEXTURE_2D, g_puff_texture);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
	glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RED, GL_UNSIGNED_BYTE, g_puff.data());
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
}

// Redraws the layers just uploaded at a whole multiple of their size with
// the staircases smoothed.  Once per emulated frame, shared by both eyes.
void RunUpscale(const emu::Frame &frame)
{
	g_upscaled_valid = false;
	if (!g_upscale_program)
		return;

	// Three times is enough for the edges to read as smooth once the
	// picture is magnified onto the virtual screen, and costs about half of
	// four times.  Hi-res and interlaced pictures only get double.
	const bool small = frame.width <= 320 && frame.height <= 240;
	const int factor = small ? 3 : 2;
	if (frame.width * factor > kUpscaledWidth || frame.height * factor > kUpscaledHeight)
		return;

	glUseProgram(g_upscale_program);
	glBindVertexArray(g_vao);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_CULL_FACE);

	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, g_frame_texture);
	glActiveTexture(GL_TEXTURE3);
	glBindTexture(GL_TEXTURE_2D_ARRAY, g_layer_colour);
	glActiveTexture(GL_TEXTURE4);
	glBindTexture(GL_TEXTURE_2D_ARRAY, g_layer_coverage);

	glUniform1i(glGetUniformLocation(g_upscale_program, "uFrame"), 0);
	glUniform1i(glGetUniformLocation(g_upscale_program, "uLayerColour"), 3);
	glUniform1i(glGetUniformLocation(g_upscale_program, "uLayerCoverage"), 4);
	glUniform2i(glGetUniformLocation(g_upscale_program, "uFrameSize"), frame.width, frame.height);
	glUniform1f(glGetUniformLocation(g_upscale_program, "uFactor"), static_cast<float>(factor));
	const GLint slice_location = glGetUniformLocation(g_upscale_program, "uSlice");

	glViewport(0, 0, frame.width * factor, frame.height * factor);

	// With the split on only the layers are drawn from; without it only the
	// composite is.
	for (int slice = 0; slice <= emu::kLayerCount; slice++)
	{
		const bool composite = slice == emu::kLayerCount;
		if (g_layered ? composite || g_layer_priority[slice] == 0 : !composite)
			continue;

		glBindFramebuffer(GL_FRAMEBUFFER, g_upscale_fbo[slice]);
		glUniform1i(slice_location, composite ? -1 : slice);
		glDrawArrays(GL_TRIANGLES, 0, 3);
	}

	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glActiveTexture(GL_TEXTURE0);
	g_upscale_factor = static_cast<float>(factor);
	g_upscaled_valid = true;
}

GLuint FramebufferFor(GLuint color_texture)
{
	auto it = g_framebuffers.find(color_texture);
	if (it != g_framebuffers.end())
		return it->second;

	GLuint fbo = 0;
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
	                       GL_TEXTURE_2D, color_texture, 0);

	GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
	if (status != GL_FRAMEBUFFER_COMPLETE)
		LOGE("gl: incomplete framebuffer 0x%x", status);

	g_framebuffers[color_texture] = fbo;
	return fbo;
}

} // namespace

bool Init()
{
	GLuint vs = CompileShader(GL_VERTEX_SHADER, kVertexShader);
	GLuint fs = CompileShader(GL_FRAGMENT_SHADER, kFragmentShader);
	if (!vs || !fs)
		return false;

	g_program = glCreateProgram();
	glAttachShader(g_program, vs);
	glAttachShader(g_program, fs);
	glLinkProgram(g_program);
	glDeleteShader(vs);
	glDeleteShader(fs);

	GLint linked = GL_FALSE;
	glGetProgramiv(g_program, GL_LINK_STATUS, &linked);
	if (!linked)
	{
		char info[1024];
		glGetProgramInfoLog(g_program, sizeof(info), nullptr, info);
		LOGE("gl: program link failed: %s", info);
		return false;
	}

	g_loc_source_size = glGetUniformLocation(g_program, "uSourceSize");
	g_loc_visible = glGetUniformLocation(g_program, "uVisible");
	g_loc_shift = glGetUniformLocation(g_program, "uShift");
	g_loc_frame = glGetUniformLocation(g_program, "uFrame");
	g_loc_depth = glGetUniformLocation(g_program, "uDepth");
	g_loc_ramp = glGetUniformLocation(g_program, "uRamp");

	glGenTextures(1, &g_frame_texture);
	glBindTexture(GL_TEXTURE_2D, g_frame_texture);
	glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGB565, kTexWidth, kTexHeight);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	glGenTextures(1, &g_depth_texture);
	glBindTexture(GL_TEXTURE_2D, g_depth_texture);
	glTexStorage2D(GL_TEXTURE_2D, 1, GL_R8, kTexWidth, kTexHeight);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	glGenTextures(1, &g_layer_colour);
	glBindTexture(GL_TEXTURE_2D_ARRAY, g_layer_colour);
	glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGB565, kTexWidth, kTexHeight,
	               emu::kLayerCount);
	// Nearest, not linear: a layer's buffer holds nothing outside its own
	// coverage, so interpolating near a layer edge would blend the picture
	// with whatever was last left there.  The composite texture has real
	// neighbours and can afford the sharp-bilinear filter; these cannot.
	glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	glGenTextures(1, &g_layer_coverage);
	glBindTexture(GL_TEXTURE_2D_ARRAY, g_layer_coverage);
	glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_R8, kTexWidth, kTexHeight,
	               emu::kLayerCount);
	glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	glGenTextures(1, &g_mode7_texture);
	glBindTexture(GL_TEXTURE_2D, g_mode7_texture);
	glTexStorage2D(GL_TEXTURE_2D, 1, GL_R8, 240, 1);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	glGenTextures(1, &g_object_texture);
	glBindTexture(GL_TEXTURE_2D, g_object_texture);
	glTexStorage2D(GL_TEXTURE_2D, 1, GL_R8, kTexWidth, kTexHeight);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	glGenTextures(1, &g_ramp_texture);
	glBindTexture(GL_TEXTURE_2D, g_ramp_texture);
	glTexStorage2D(GL_TEXTURE_2D, 1, GL_R8, 256, 1);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	// The overlay shares the vertex shader; it only needs a plain blit.
	{
		GLuint overlay_vs = CompileShader(GL_VERTEX_SHADER, kVertexShader);
		GLuint overlay_fs = CompileShader(GL_FRAGMENT_SHADER, kOverlayFragmentShader);
		if (!overlay_vs || !overlay_fs)
			return false;

		g_overlay_program = glCreateProgram();
		glAttachShader(g_overlay_program, overlay_vs);
		glAttachShader(g_overlay_program, overlay_fs);
		glLinkProgram(g_overlay_program);
		glDeleteShader(overlay_vs);
		glDeleteShader(overlay_fs);
	}

	glGenTextures(1, &g_overlay_texture);
	glBindTexture(GL_TEXTURE_2D, g_overlay_texture);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	{
		GLuint upscale_vs = CompileShader(GL_VERTEX_SHADER, kVertexShader);
		GLuint upscale_fs = CompileShader(GL_FRAGMENT_SHADER, kUpscaleShader);
		if (upscale_vs && upscale_fs)
		{
			g_upscale_program = glCreateProgram();
			glAttachShader(g_upscale_program, upscale_vs);
			glAttachShader(g_upscale_program, upscale_fs);
			glLinkProgram(g_upscale_program);

			GLint upscale_linked = GL_FALSE;
			glGetProgramiv(g_upscale_program, GL_LINK_STATUS, &upscale_linked);
			if (!upscale_linked)
			{
				// Not fatal: the option just does nothing.
				LOGW("gl: upscale program did not link");
				glDeleteProgram(g_upscale_program);
				g_upscale_program = 0;
			}
		}
		if (upscale_vs)
			glDeleteShader(upscale_vs);
		if (upscale_fs)
			glDeleteShader(upscale_fs);
	}

	if (g_upscale_program)
	{
		glGenTextures(1, &g_upscaled);
		glBindTexture(GL_TEXTURE_2D_ARRAY, g_upscaled);
		glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA8, kUpscaledWidth, kUpscaledHeight,
		               emu::kLayerCount + 1);
		glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

		glGenFramebuffers(emu::kLayerCount + 1, g_upscale_fbo);
		for (int slice = 0; slice <= emu::kLayerCount; slice++)
		{
			glBindFramebuffer(GL_FRAMEBUFFER, g_upscale_fbo[slice]);
			glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, g_upscaled, 0, slice);
		}
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
	}

	glGenTextures(1, &g_parallax_texture);
	glBindTexture(GL_TEXTURE_2D, g_parallax_texture);
	glTexStorage2D(GL_TEXTURE_2D, 1, GL_RG8, emu::kParallaxRows, emu::kLayerCount);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	glGenTextures(1, &g_puff_texture);
	glBindTexture(GL_TEXTURE_2D, g_puff_texture);
	glTexStorage2D(GL_TEXTURE_2D, 1, GL_R8, kTexWidth, kTexHeight);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	glGenVertexArrays(1, &g_vao);

	LOGI("gl: renderer ready (%s)", glGetString(GL_VERSION));
	return true;
}

void Shutdown()
{
	for (auto &entry : g_framebuffers)
		glDeleteFramebuffers(1, &entry.second);
	g_framebuffers.clear();

	if (g_frame_texture)
		glDeleteTextures(1, &g_frame_texture);
	if (g_depth_texture)
		glDeleteTextures(1, &g_depth_texture);
	if (g_ramp_texture)
		glDeleteTextures(1, &g_ramp_texture);
	if (g_mode7_texture)
		glDeleteTextures(1, &g_mode7_texture);
	if (g_object_texture)
		glDeleteTextures(1, &g_object_texture);
	if (g_layer_colour)
		glDeleteTextures(1, &g_layer_colour);
	if (g_layer_coverage)
		glDeleteTextures(1, &g_layer_coverage);
	if (g_overlay_texture)
		glDeleteTextures(1, &g_overlay_texture);
	if (g_overlay_program)
		glDeleteProgram(g_overlay_program);
	if (g_upscale_program)
		glDeleteProgram(g_upscale_program);
	if (g_upscaled)
		glDeleteTextures(1, &g_upscaled);
	glDeleteFramebuffers(emu::kLayerCount + 1, g_upscale_fbo);
	if (g_vao)
		glDeleteVertexArrays(1, &g_vao);
	if (g_program)
		glDeleteProgram(g_program);
}

void UploadFrame(const emu::Frame &frame)
{
	if (!frame.pixels || frame.width <= 0 || frame.height <= 0)
		return;

	glBindTexture(GL_TEXTURE_2D, g_frame_texture);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, frame.pitch_pixels);
	glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, frame.width, frame.height,
	                GL_RGB, GL_UNSIGNED_SHORT_5_6_5, frame.pixels);

	glBindTexture(GL_TEXTURE_2D, g_depth_texture);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, frame.width, frame.height,
	                GL_RED, GL_UNSIGNED_BYTE, frame.depth);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);

	UpdateLayerRamp(frame);

	g_layered = frame.layered;

	if (frame.mode7_depth)
	{
		glBindTexture(GL_TEXTURE_2D, g_mode7_texture);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 240, 1, GL_RED, GL_UNSIGNED_BYTE,
		                frame.mode7_depth);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	}

	for (int layer = 0; layer < emu::kLayerCount; layer++)
		g_layer_mode7[layer] = frame.layer_mode7[layer];

	g_object_depth = frame.object_depth_valid;
	if (g_object_depth)
	{
		glBindTexture(GL_TEXTURE_2D, g_object_texture);
		glPixelStorei(GL_UNPACK_ROW_LENGTH, frame.pitch_pixels);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, frame.width, frame.height,
		                GL_RED, GL_UNSIGNED_BYTE, frame.object_depth);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
		glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
	}

	if (g_layered)
	{
		glPixelStorei(GL_UNPACK_ROW_LENGTH, frame.pitch_pixels);

		for (int layer = 0; layer < emu::kLayerCount; layer++)
		{
			g_layer_priority[layer] = frame.layer_priority[layer];
			if (g_layer_priority[layer] == 0)
				continue;   // not drawn this frame

			glBindTexture(GL_TEXTURE_2D_ARRAY, g_layer_colour);
			glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, layer,
			                frame.width, frame.height, 1,
			                GL_RGB, GL_UNSIGNED_SHORT_5_6_5, frame.layer_pixels[layer]);

			glBindTexture(GL_TEXTURE_2D_ARRAY, g_layer_coverage);
			glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
			glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, layer,
			                frame.width, frame.height, 1,
			                GL_RED, GL_UNSIGNED_BYTE, frame.layer_depth[layer]);
			glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
		}

		glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
	}

	g_parallax_valid = false;
	if (g_layered && g_line_parallax && frame.row_parallax && g_parallax_texture &&
	    frame.parallax_reference >= 0)
	{
		glBindTexture(GL_TEXTURE_2D, g_parallax_texture);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, emu::kParallaxRows, emu::kLayerCount,
		                GL_RG, GL_UNSIGNED_BYTE, frame.row_parallax);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
		g_parallax_reference = frame.parallax_reference;
		g_parallax_valid = true;
	}

	g_puff_valid = false;
	if (g_layered && g_sprite_volume > 0 && g_puff_texture &&
	    g_layer_priority[kSpriteLayer] != 0)
	{
		BuildPuff(frame);
		g_puff_valid = true;
	}

	g_visible_u = static_cast<float>(frame.width) / kTexWidth;
	g_visible_v = static_cast<float>(frame.height) / kTexHeight;
	g_frame_width = frame.width;
	g_frame_height = frame.height;

	if (g_upscale_enabled)
		RunUpscale(frame);
	else
		g_upscaled_valid = false;
}

void ForgetFramebuffers()
{
	for (auto &entry : g_framebuffers)
		glDeleteFramebuffers(1, &entry.second);
	g_framebuffers.clear();
}

void SetLineParallax(bool enabled)
{
	g_line_parallax = enabled;
}

void SetSpriteVolume(int level, float stereo)
{
	g_sprite_volume = level;
	g_stereo = stereo;
}

void SetEdgeFade(float width)
{
	g_edge_fade = width;
}

void SetEffects(int upscale, int screen_effect, int depth_blur)
{
	// The upscale takes effect from the next frame uploaded.
	g_upscale_enabled = upscale != 0;
	g_screen_effect = screen_effect;
	g_depth_blur = depth_blur;
}

namespace {

int g_scan_width = 0;
int g_scan_dark = 2;
int g_crt_mask = 1;

// Half-widths of the lit part of each line, for the thinner settings.
constexpr float kScanHalves[] = {0.0f, 0.37f, 0.41f, 0.44f};
constexpr float kScanDarks[] = {0.35f, 0.55f, 0.75f, 0.90f};
constexpr float kMaskDims[] = {0.90f, 0.80f, 0.65f};

// Average brightness of one line of beam, at middling brightness, so the
// thinner settings can be lifted by just as much as the original one was.
float BeamAverage(float half_width)
{
	double sum = 0.0;
	constexpr int kSteps = 400;
	for (int step = 0; step < kSteps; step++)
	{
		const double offset = (step + 0.5) / kSteps - 0.5;
		if (half_width <= 0.0f)
		{
			const double sigma = 0.27;
			sum += std::exp(-offset * offset / (2.0 * sigma * sigma));
		}
		else
		{
			const double x = std::fabs(offset) / (half_width / 0.9407);
			sum += 0.18 + 0.82 * std::exp(-std::pow(x, 6.0));
		}
	}
	return static_cast<float>(sum / kSteps);
}

} // namespace

void SetScreenGrain(int scan_width, int scan_dark, int crt_mask)
{
	g_scan_width = std::clamp(scan_width, 0, 3);
	g_scan_dark = std::clamp(scan_dark, 0, 3);
	g_crt_mask = std::clamp(crt_mask, 0, 2);
}

void SetFilter(int filter)
{
	g_filter = filter;
}

void SetGamma(float gamma)
{
	g_gamma = gamma;
}

float SrgbToLinear(float value)
{
	return value <= 0.04045f ? value / 12.92f
	                         : std::pow((value + 0.055f) / 1.055f, 2.4f);
}

void UploadOverlay(const uint16_t *pixels, int width, int height)
{
	glBindTexture(GL_TEXTURE_2D, g_overlay_texture);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 2);

	if (width != g_overlay_width || height != g_overlay_height)
	{
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB565, width, height, 0,
		             GL_RGB, GL_UNSIGNED_SHORT_5_6_5, pixels);
		g_overlay_width = width;
		g_overlay_height = height;
	}
	else
	{
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height,
		                GL_RGB, GL_UNSIGNED_SHORT_5_6_5, pixels);
	}

	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
}

void DrawOverlay(GLuint color_texture, int width, int height)
{
	glBindFramebuffer(GL_FRAMEBUFFER, FramebufferFor(color_texture));
	glViewport(0, 0, width, height);

	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_CULL_FACE);

	glUseProgram(g_overlay_program);
	glBindVertexArray(g_vao);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, g_overlay_texture);
	glUniform1i(glGetUniformLocation(g_overlay_program, "uOverlay"), 0);

	glDrawArrays(GL_TRIANGLES, 0, 3);

	glBindVertexArray(0);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void RequestEyeDump(const std::string &path_prefix)
{
	g_eye_dump_prefix = path_prefix;
	g_eye_dumps_pending = 2;
}

void ClearSwapchainImage(GLuint color_texture, int width, int height,
                         float red, float green, float blue, float alpha)
{
	glBindFramebuffer(GL_FRAMEBUFFER, FramebufferFor(color_texture));
	glViewport(0, 0, width, height);
	glDisable(GL_SCISSOR_TEST);
	glClearColor(red, green, blue, alpha);
	glClear(GL_COLOR_BUFFER_BIT);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void DrawEye(GLuint color_texture, int width, int height, float shift)
{
	glBindFramebuffer(GL_FRAMEBUFFER, FramebufferFor(color_texture));
	glViewport(0, 0, width, height);

	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_CULL_FACE);

	glUseProgram(g_program);
	glBindVertexArray(g_vao);

	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, g_frame_texture);
	glActiveTexture(GL_TEXTURE1);
	glBindTexture(GL_TEXTURE_2D, g_depth_texture);
	glActiveTexture(GL_TEXTURE2);
	glBindTexture(GL_TEXTURE_2D, g_ramp_texture);
	glActiveTexture(GL_TEXTURE3);
	glBindTexture(GL_TEXTURE_2D_ARRAY, g_layer_colour);
	glActiveTexture(GL_TEXTURE4);
	glBindTexture(GL_TEXTURE_2D_ARRAY, g_layer_coverage);
	glActiveTexture(GL_TEXTURE5);
	glBindTexture(GL_TEXTURE_2D, g_mode7_texture);
	glActiveTexture(GL_TEXTURE6);
	glBindTexture(GL_TEXTURE_2D, g_object_texture);

	glUniform1i(g_loc_frame, 0);
	glUniform1i(g_loc_depth, 1);
	glUniform1i(g_loc_ramp, 2);
	glUniform1i(glGetUniformLocation(g_program, "uLayerColour"), 3);
	glUniform1i(glGetUniformLocation(g_program, "uLayerCoverage"), 4);
	glUniform1i(glGetUniformLocation(g_program, "uMode7Depth"), 5);
	glUniform1i(glGetUniformLocation(g_program, "uObjectDepth"), 6);

	// The sprites are the last layer; they only take their own depth map when
	// one was built, which needs a Mode 7 plane to stand on.
	glUniform1f(glGetUniformLocation(g_program, "uObjectLayer"),
	            g_object_depth ? static_cast<float>(emu::kLayerCount - 1) : -1.0f);
	glUniform2f(g_loc_source_size, kTexWidth, kTexHeight);
	glUniform2f(g_loc_visible, g_visible_u, g_visible_v);
	glUniform1f(g_loc_shift, shift);
	// Level 0 is nearest and the last is plain bilinear; the ones between
	// widen the blend band.
	static const float kWidths[] = {1.0f, 1.0f, 2.5f, 6.0f, 1.0f};
	const int levels = static_cast<int>(sizeof(kWidths) / sizeof(kWidths[0]));
	const int level = g_filter < 0 ? 0 : (g_filter >= levels ? levels - 1 : g_filter);

	glUniform1f(glGetUniformLocation(g_program, "uFilterMode"),
	            level == 0 ? 0.0f : (level == levels - 1 ? 2.0f : 1.0f));
	glUniform1f(glGetUniformLocation(g_program, "uFilterWidth"), kWidths[level]);
	glUniform1f(glGetUniformLocation(g_program, "uGamma"), g_gamma);

	glUniform1i(glGetUniformLocation(g_program, "uLayered"), g_layered ? 1 : 0);

	glActiveTexture(GL_TEXTURE7);
	glBindTexture(GL_TEXTURE_2D_ARRAY, g_upscaled);
	glUniform1i(glGetUniformLocation(g_program, "uUpscaledLayers"), 7);
	glUniform1i(glGetUniformLocation(g_program, "uUpscaled"), g_upscaled_valid ? 1 : 0);
	glUniform1f(glGetUniformLocation(g_program, "uUpscaleFactor"), g_upscale_factor);
	glUniform2f(glGetUniformLocation(g_program, "uUpscaledSize"),
	            static_cast<float>(kUpscaledWidth), static_cast<float>(kUpscaledHeight));

	// The scanlines follow the console's own lines; an interlaced or hi-res
	// picture has two texels to each of them.
	glUniform1f(glGetUniformLocation(g_program, "uEdgeFade"), g_edge_fade);

	glActiveTexture(GL_TEXTURE9);
	glBindTexture(GL_TEXTURE_2D, g_parallax_texture);
	glUniform1i(glGetUniformLocation(g_program, "uRowParallax"), 9);
	glUniform1i(glGetUniformLocation(g_program, "uParallax"), g_parallax_valid ? 1 : 0);
	glUniform1i(glGetUniformLocation(g_program, "uParallaxReference"),
	            g_parallax_reference < 0 ? 0 : g_parallax_reference);

	// Sprite volume: how far apart the two eyes see the middle of a sprite,
	// in metres on the screen, beyond where its layer already is.  Set apart
	// from the depth between layers, which is only a few pixels: as a share
	// of that it was too small to see.  At three metres, the strongest brings
	// the middle of a sprite most of a metre forward.
	static const float kVolumeMetres[] = {0.0f, 0.008f, 0.016f, 0.028f};
	const float volume = g_stereo > 0.0005f
		? kVolumeMetres[std::clamp(g_sprite_volume, 0, 3)] / g_stereo
		: 0.0f;
	glActiveTexture(GL_TEXTURE8);
	glBindTexture(GL_TEXTURE_2D, g_puff_texture);
	glUniform1i(glGetUniformLocation(g_program, "uPuff"), 8);
	glUniform1f(glGetUniformLocation(g_program, "uPuffStrength"),
	            g_puff_valid ? volume : 0.0f);
	glUniform1f(glGetUniformLocation(g_program, "uPuffLayer"), static_cast<float>(kSpriteLayer));
	glUniform1f(glGetUniformLocation(g_program, "uScreenEffect"),
	            static_cast<float>(g_screen_effect));
	{
		// Worked out once per setting: the original beam was lifted by 1.30.
		static float gains[4] = {};
		if (gains[0] == 0.0f)
		{
			const float original = BeamAverage(0.0f);
			for (int level = 0; level < 4; level++)
				gains[level] = 1.30f * original / BeamAverage(kScanHalves[level]);
		}
		const float dim = kMaskDims[g_crt_mask];
		glUniform1f(glGetUniformLocation(g_program, "uScanHalf"), kScanHalves[g_scan_width]);
		glUniform1f(glGetUniformLocation(g_program, "uScanDark"), kScanDarks[g_scan_dark]);
		glUniform1f(glGetUniformLocation(g_program, "uScanGain"), gains[g_scan_width]);
		glUniform1f(glGetUniformLocation(g_program, "uMaskDim"), dim);
		// The original 0.8 stripes were lifted by 1.15; the others keep the
		// same overall brightness.
		glUniform1f(glGetUniformLocation(g_program, "uMaskGain"),
		            1.15f * (1.0f + 2.0f * 0.8f) / (1.0f + 2.0f * dim));
	}
	glUniform2f(glGetUniformLocation(g_program, "uScanGrid"),
	            static_cast<float>(g_frame_width > 400 ? g_frame_width / 2 : g_frame_width),
	            static_cast<float>(g_frame_height > 300 ? g_frame_height / 2 : g_frame_height));

	// Depth blur, in source texels for the backdrop.  Layers in between get
	// proportionally less, and the front one -- usually the sprites, the
	// thing being played -- none at all.  The Window (255) is the status bar
	// on the glass and does not count as the front of the scene.
	static const float kBlurRadius[] = {0.0f, 0.8f, 1.6f};
	const float blur = kBlurRadius[g_depth_blur < 0 ? 0 : (g_depth_blur > 2 ? 2 : g_depth_blur)];
	float front = 0.0f;
	for (int layer = 0; layer < emu::kLayerCount; layer++)
		if (g_layer_priority[layer] != 0 && g_layer_priority[layer] != 255)
			front = std::max(front, g_ramp[g_layer_priority[layer]] / 255.0f);
	float layer_blur[emu::kLayerCount] = {};
	for (int layer = 0; layer < emu::kLayerCount; layer++)
	{
		const float depth = g_ramp[g_layer_priority[layer]] / 255.0f;
		layer_blur[layer] = front > 0.0f && g_layer_priority[layer] != 255
			? blur * std::max(0.0f, front - depth) / front
			: 0.0f;
	}
	glUniform1fv(glGetUniformLocation(g_program, "uLayerBlur"), emu::kLayerCount, layer_blur);
	glUniform1f(glGetUniformLocation(g_program, "uBackdropBlur"), blur);

	if (g_layered)
	{
		// Each layer moves as a whole, by an amount set by where its dominant
		// priority lands on the depth ramp.
		float shifts[emu::kLayerCount];
		float active[emu::kLayerCount];
		float mode7[emu::kLayerCount];

		for (int layer = 0; layer < emu::kLayerCount; layer++)
		{
			const uint8_t priority = g_layer_priority[layer];
			active[layer] = priority != 0 ? 1.0f : 0.0f;
			mode7[layer] = g_layer_mode7[layer] ? 1.0f : 0.0f;

			const float depth = g_ramp[priority] / 255.0f;
			shifts[layer] = shift * g_visible_u * (1.0f - depth);
		}

		glUniform1fv(glGetUniformLocation(g_program, "uLayerShift"),
		             emu::kLayerCount, shifts);
		glUniform1fv(glGetUniformLocation(g_program, "uLayerActive"),
		             emu::kLayerCount, active);
		glUniform1fv(glGetUniformLocation(g_program, "uLayerMode7"),
		             emu::kLayerCount, mode7);
		glUniform1f(glGetUniformLocation(g_program, "uBackdropShift"),
		            shift * g_visible_u);
	}

	glDrawArrays(GL_TRIANGLES, 0, 3);

	glActiveTexture(GL_TEXTURE3);
	glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
	glActiveTexture(GL_TEXTURE4);
	glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
	glActiveTexture(GL_TEXTURE7);
	glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
	glActiveTexture(GL_TEXTURE8);
	glBindTexture(GL_TEXTURE_2D, 0);
	glActiveTexture(GL_TEXTURE9);
	glBindTexture(GL_TEXTURE_2D, 0);

	if (g_eye_dumps_pending > 0)
	{
		DumpBoundFramebuffer(width, height,
		                     g_eye_dump_prefix +
		                     (g_eye_dumps_pending == 2 ? "_left.ppm" : "_right.ppm"));
		g_eye_dumps_pending--;
	}

	glActiveTexture(GL_TEXTURE0);
	glBindVertexArray(0);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

} // namespace renderer
