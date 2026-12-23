#include "splash.h"
#include "splash_logo.h"

#include <zlib.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace splash {
namespace {

std::vector<uint8_t> g_logo;   // premultiplied RGBA

float Smooth(float edge0, float edge1, float x)
{
	const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
	return t * t * (3.0f - 2.0f * t);
}

// When the sound lands, and the title with it.
constexpr float kImpact = 0.55f;

} // namespace

bool Load()
{
	g_logo.resize(static_cast<size_t>(kLogoWidth) * kLogoHeight * 4);
	uLongf size = static_cast<uLongf>(g_logo.size());
	if (uncompress(g_logo.data(), &size, kLogoData, sizeof(kLogoData)) != Z_OK ||
	    size != g_logo.size())
	{
		g_logo.clear();
		return false;
	}
	return true;
}

int Width() { return kLogoWidth; }
int Height() { return kLogoHeight; }

bool Compose(float seconds, uint8_t *rgba)
{
	if (g_logo.empty() || seconds >= kDuration)
		return false;

	// The title comes in with the hit, rising a little; the console's name
	// follows; a glint runs along the letters; then everything fades away.
	const float out = 1.0f - Smooth(3.6f, 4.4f, seconds);
	const float title = Smooth(kImpact - 0.08f, kImpact + 0.45f, seconds) * out;
	const float subtitle = Smooth(1.25f, 1.9f, seconds) * out;
	const int rise = static_cast<int>(std::lround(14.0f * (1.0f - Smooth(kImpact - 0.08f, kImpact + 0.7f, seconds))));

	const float sweep = (seconds - 1.05f) / 1.0f;   // 0..1 while it runs
	const bool glint = sweep > 0.0f && sweep < 1.0f;
	const float glint_x = -200.0f + sweep * (kLogoWidth + 400.0f);

	const int title_a = static_cast<int>(title * 256.0f);
	const int subtitle_a = static_cast<int>(subtitle * 256.0f);

	for (int y = 0; y < kLogoHeight; y++)
	{
		// Bottom row first: OpenXR takes GL images that way up.
		uint8_t *dest = rgba + static_cast<size_t>(kLogoHeight - 1 - y) * kLogoWidth * 4;
		const bool is_title = y < kLogoSplitRow;
		const int scale = is_title ? title_a : subtitle_a;

		const int source_y = is_title ? y - rise : y;
		if (scale <= 0 || source_y < 0 || source_y >= kLogoHeight ||
		    (is_title && source_y >= kLogoSplitRow))
		{
			memset(dest, 0, static_cast<size_t>(kLogoWidth) * 4);
			continue;
		}

		const uint8_t *source = g_logo.data() + static_cast<size_t>(source_y) * kLogoWidth * 4;
		for (int x = 0; x < kLogoWidth; x++)
		{
			int r = source[x * 4 + 0], g = source[x * 4 + 1], b = source[x * 4 + 2];
			const int a = source[x * 4 + 3];

			// Only on the letters themselves, not on the glow around them.
			if (glint && is_title && a > 200)
			{
				// A slanted band, following the italic letters.
				const float d = (x + source_y * 0.35f - glint_x) / 55.0f;
				const float band = std::exp(-d * d);
				const int add = static_cast<int>(band * 150.0f * (a - 200) / 55.0f);
				r = std::min(255, r + add);
				g = std::min(255, g + add);
				b = std::min(255, b + add);
			}

			dest[x * 4 + 0] = static_cast<uint8_t>((r * scale) >> 8);
			dest[x * 4 + 1] = static_cast<uint8_t>((g * scale) >> 8);
			dest[x * 4 + 2] = static_cast<uint8_t>((b * scale) >> 8);
			dest[x * 4 + 3] = static_cast<uint8_t>((a * scale) >> 8);
		}
	}
	return true;
}

// --- the sound ----------------------------------------------------------------
//
// A rising breath of air, then on the hit a deep, soft boom under a wide,
// warm chord, with four bell notes climbing over it, all washed in reverb.
// Kept well below full scale: it should feel big, not loud.

namespace {

constexpr int kRate = 48000;
constexpr float kPi = 3.14159265358979f;

struct Comb {
	std::vector<float> line;
	size_t pos = 0;
	float store = 0.0f;
	float Process(float in, float feedback, float damp)
	{
		const float out = line[pos];
		store = out * (1.0f - damp) + store * damp;
		line[pos] = in + store * feedback;
		pos = (pos + 1) % line.size();
		return out;
	}
};

struct Allpass {
	std::vector<float> line;
	size_t pos = 0;
	float Process(float in)
	{
		const float delayed = line[pos];
		const float out = -in + delayed;
		line[pos] = in + delayed * 0.5f;
		pos = (pos + 1) % line.size();
		return out;
	}
};

// A small Schroeder reverb, one per ear with slightly different lengths so
// the tail spreads around the head.
struct Reverb {
	Comb combs[4];
	Allpass allpasses[2];
	explicit Reverb(int spread)
	{
		const int comb_lengths[4] = {1557, 1617, 1491, 1422};
		const int allpass_lengths[2] = {556, 441};
		for (int i = 0; i < 4; i++)
			combs[i].line.assign(static_cast<size_t>((comb_lengths[i] + spread) * kRate / 44100), 0.0f);
		for (int i = 0; i < 2; i++)
			allpasses[i].line.assign(static_cast<size_t>((allpass_lengths[i] + spread) * kRate / 44100), 0.0f);
	}
	float Process(float in)
	{
		float sum = 0.0f;
		for (Comb &comb : combs)
			sum += comb.Process(in, 0.86f, 0.35f);
		for (Allpass &allpass : allpasses)
			sum = allpass.Process(sum);
		return sum * 0.25f;
	}
};

// Cheap repeatable noise.
struct Noise {
	uint32_t state;
	explicit Noise(uint32_t seed) : state(seed) {}
	float Next()
	{
		state = state * 1664525u + 1013904223u;
		return static_cast<float>(state >> 8) / 8388608.0f - 1.0f;
	}
};

} // namespace

std::vector<int16_t> MakeSound()
{
	const int frames = static_cast<int>(kDuration * kRate);
	std::vector<float> dry_left(frames, 0.0f), dry_right(frames, 0.0f);
	std::vector<float> send_left(frames, 0.0f), send_right(frames, 0.0f);

	auto add = [&](int i, float left, float right, float reverb_send) {
		dry_left[i] += left;
		dry_right[i] += right;
		send_left[i] += left * reverb_send;
		send_right[i] += right * reverb_send;
	};

	// Rising air: noise through a filter that opens as it swells.
	{
		Noise noise_left(1), noise_right(2);
		float low_left = 0.0f, low_right = 0.0f;
		const int end = static_cast<int>((kImpact + 0.25f) * kRate);
		for (int i = 0; i < end; i++)
		{
			const float t = static_cast<float>(i) / kRate;
			const float rise = std::clamp(t / kImpact, 0.0f, 1.0f);
			const float cutoff = 200.0f + 5000.0f * rise * rise;
			const float k = 1.0f - std::exp(-2.0f * kPi * cutoff / kRate);
			low_left += k * (noise_left.Next() - low_left);
			low_right += k * (noise_right.Next() - low_right);
			const float level = t < kImpact ? 0.16f * rise * rise
			                                : 0.16f * std::exp(-(t - kImpact) / 0.06f);
			add(i, low_left * level, low_right * level, 0.6f);
		}
	}

	const int impact = static_cast<int>(kImpact * kRate);

	// The boom: a sine that drops in pitch, felt more than heard.
	{
		float phase = 0.0f;
		for (int i = impact; i < frames; i++)
		{
			const float t = static_cast<float>(i - impact) / kRate;
			const float frequency = 52.0f + 70.0f * std::exp(-t * 16.0f);
			phase += 2.0f * kPi * frequency / kRate;
			const float level = 0.24f * std::min(1.0f, t / 0.004f) * std::exp(-t / 0.6f);
			// The octave above lets small speakers carry it too.
			const float sample = (std::sin(phase) + 0.35f * std::sin(2.0f * phase)) * level;
			add(i, sample, sample, 0.05f);
		}
	}

	// A soft knock on the hit, to give the boom an edge.
	{
		Noise noise(3);
		float low = 0.0f;
		for (int i = impact; i < impact + kRate / 10; i++)
		{
			const float t = static_cast<float>(i - impact) / kRate;
			low += 0.25f * (noise.Next() - low);
			const float sample = low * 0.35f * std::exp(-t / 0.018f);
			add(i, sample, sample, 0.8f);
		}
	}

	// The chord: D major with a ninth (E major for the SNES), every voice a
	// few slightly detuned sines, so it shimmers rather than buzzes.
	const float transpose = std::pow(2.0f, kSoundTranspose / 12.0f);
	{
		const float notes[] = {146.83f, 220.00f, 293.66f, 369.99f, 440.00f, 659.26f};
		const int count = sizeof(notes) / sizeof(notes[0]);
		for (int n = 0; n < count; n++)
		{
			const float pan = -0.7f + 1.4f * n / (count - 1);
			const float left_gain = std::sqrt(0.5f * (1.0f - pan));
			const float right_gain = std::sqrt(0.5f * (1.0f + pan));
			const float base = notes[n] * transpose;
			for (int i = impact; i < frames; i++)
			{
				const float t = static_cast<float>(i - impact) / kRate;
				const float envelope = std::min(1.0f, t / 0.12f) * std::exp(-t / 1.5f);
				float sample = 0.0f;
				for (int voice = -1; voice <= 1; voice++)
				{
					const float frequency = base * (1.0f + 0.0025f * voice);
					sample += std::sin(2.0f * kPi * frequency * t + voice) +
					          0.25f * std::sin(4.0f * kPi * frequency * t);
				}
				sample *= 0.03f * envelope;
				add(i, sample * left_gain, sample * right_gain, 0.7f);
			}
		}
	}

	// Four bell notes climbing over it, alternating ears.
	{
		const float notes[] = {880.00f, 1174.66f, 1479.98f, 1760.00f};
		for (int n = 0; n < 4; n++)
		{
			const int start = impact + static_cast<int>((0.14f + 0.13f * n) * kRate);
			const float pan = n % 2 ? 0.55f : -0.55f;
			const float frequency = notes[n] * transpose;
			for (int i = start; i < frames; i++)
			{
				const float t = static_cast<float>(i - start) / kRate;
				const float envelope = std::min(1.0f, t / 0.003f);
				const float sample =
					(std::sin(2.0f * kPi * frequency * t) * std::exp(-t / 1.1f) +
					 0.35f * std::sin(2.0f * kPi * frequency * 2.756f * t) * std::exp(-t / 0.25f) +
					 0.15f * std::sin(2.0f * kPi * frequency * 5.404f * t) * std::exp(-t / 0.08f)) *
					0.075f * envelope;
				add(i, sample * std::sqrt(0.5f * (1.0f - pan)),
				    sample * std::sqrt(0.5f * (1.0f + pan)), 0.9f);
			}
		}
	}

	// Reverb, then a gentle limit and a fade at the very end.
	Reverb reverb_left(0), reverb_right(23);
	std::vector<int16_t> out(static_cast<size_t>(frames) * 2);
	float peak = 0.0f;
	std::vector<float> mixed(static_cast<size_t>(frames) * 2);
	for (int i = 0; i < frames; i++)
	{
		const float left = dry_left[i] + 0.45f * reverb_left.Process(send_left[i]);
		const float right = dry_right[i] + 0.45f * reverb_right.Process(send_right[i]);
		mixed[i * 2] = std::tanh(left);
		mixed[i * 2 + 1] = std::tanh(right);
		peak = std::max(peak, std::max(std::fabs(mixed[i * 2]), std::fabs(mixed[i * 2 + 1])));
	}

	const float gain = peak > 0.0f ? 0.5f / peak : 0.0f;
	for (int i = 0; i < frames; i++)
	{
		const float t = static_cast<float>(i) / kRate;
		const float fade = 1.0f - Smooth(kDuration - 0.6f, kDuration, t);
		for (int channel = 0; channel < 2; channel++)
			out[i * 2 + channel] = static_cast<int16_t>(
				std::lround(mixed[i * 2 + channel] * gain * fade * 32767.0f));
	}
	return out;
}

} // namespace splash
