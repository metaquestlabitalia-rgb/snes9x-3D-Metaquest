#include "audio.h"
#include "log.h"

#include <aaudio/AAudio.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>

namespace audio {
namespace {

// ~250 ms of headroom.  Must be a power of two.
constexpr int kRingSize = 32768;
constexpr int kRingMask = kRingSize - 1;
constexpr int kFrameSamples = (kSampleRate / 60) * kChannels;

int16_t g_ring[kRingSize];
std::atomic<uint32_t> g_write{0};   // emulation thread
std::atomic<uint32_t> g_read{0};    // AAudio callback thread

std::mutex g_wake_mutex;
std::condition_variable g_wake;
std::atomic<bool> g_shutdown{false};

AAudioStream *g_stream = nullptr;

// The one-shot sound: written once before g_once_pos is set, then only read.
std::vector<int16_t> g_once;
std::atomic<int> g_once_pos{-1};
int16_t g_last_sample[kChannels] = {0, 0};

int Available()
{
	return static_cast<int>(g_write.load(std::memory_order_acquire) -
	                        g_read.load(std::memory_order_acquire));
}

aaudio_data_callback_result_t DataCallback(AAudioStream *, void *,
                                           void *audio_data, int32_t num_frames)
{
	int16_t *dest = static_cast<int16_t *>(audio_data);
	int wanted = num_frames * kChannels;
	int available = Available();
	int copy = wanted < available ? wanted : available;

	uint32_t read = g_read.load(std::memory_order_relaxed);
	for (int i = 0; i < copy; i++)
		dest[i] = g_ring[(read + i) & kRingMask];

	g_read.store(read + copy, std::memory_order_release);

	if (copy >= kChannels)
		memcpy(g_last_sample, &dest[copy - kChannels], sizeof(g_last_sample));

	// Underrun: hold the last sample instead of clicking to silence.
	for (int i = copy; i < wanted; i++)
		dest[i] = g_last_sample[i % kChannels];

	const int once = g_once_pos.load(std::memory_order_acquire);
	if (once >= 0 && once < static_cast<int>(g_once.size()))
	{
		const int count = std::min(wanted, static_cast<int>(g_once.size()) - once);
		for (int i = 0; i < count; i++)
		{
			const int sum = dest[i] + g_once[once + i];
			dest[i] = static_cast<int16_t>(sum > 32767 ? 32767 : (sum < -32768 ? -32768 : sum));
		}
		g_once_pos.store(once + count, std::memory_order_release);
	}

	g_wake.notify_one();
	return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void ErrorCallback(AAudioStream *, void *, aaudio_result_t error)
{
	LOGW("audio: stream error %d", error);
}

} // namespace

bool Start()
{
	AAudioStreamBuilder *builder = nullptr;
	aaudio_result_t result = AAudio_createStreamBuilder(&builder);
	if (result != AAUDIO_OK)
	{
		LOGE("audio: cannot create stream builder (%d)", result);
		return false;
	}

	AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
	AAudioStreamBuilder_setChannelCount(builder, kChannels);
	AAudioStreamBuilder_setSampleRate(builder, kSampleRate);
	AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
	AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
	AAudioStreamBuilder_setDataCallback(builder, DataCallback, nullptr);
	AAudioStreamBuilder_setErrorCallback(builder, ErrorCallback, nullptr);

	result = AAudioStreamBuilder_openStream(builder, &g_stream);
	AAudioStreamBuilder_delete(builder);

	if (result != AAUDIO_OK)
	{
		LOGE("audio: cannot open stream (%d)", result);
		return false;
	}

	AAudioStream_setBufferSizeInFrames(
		g_stream, AAudioStream_getFramesPerBurst(g_stream) * 4);

	result = AAudioStream_requestStart(g_stream);
	if (result != AAUDIO_OK)
	{
		LOGE("audio: cannot start stream (%d)", result);
		return false;
	}

	LOGI("audio: %d Hz, burst %d frames", AAudioStream_getSampleRate(g_stream),
	     AAudioStream_getFramesPerBurst(g_stream));
	return true;
}

void Stop()
{
	WakeAll();
	if (!g_stream)
		return;

	AAudioStream_requestStop(g_stream);
	AAudioStream_close(g_stream);
	g_stream = nullptr;
}

std::atomic<bool> g_crossfeed{false};

// The crossfeed's memory: a short delay line per side and its filter.
constexpr int kCrossDelay = 14;   // about 0.3 ms at 48 kHz
float g_cross_line[2][kCrossDelay] = {};
int g_cross_pos = 0;
float g_cross_low[2] = {};

int16_t Crossfed(int channel, float own)
{
	constexpr float kAmount = 0.30f;
	// The other ear hears it later and with the highs taken off by the head.
	const float other = g_cross_line[1 - channel][g_cross_pos];
	g_cross_low[channel] += 0.09f * (other - g_cross_low[channel]);   // ~700 Hz
	const float out = (own + kAmount * g_cross_low[channel]) / (1.0f + kAmount * 0.5f);
	return static_cast<int16_t>(std::clamp(out, -32768.0f, 32767.0f));
}

void Push(const int16_t *samples, int count)
{
	int room = kRingSize - Available();
	if (count > room)
		count = room;

	uint32_t write = g_write.load(std::memory_order_relaxed);
	if (g_crossfeed.load(std::memory_order_relaxed) && kChannels == 2)
	{
		for (int i = 0; i + 1 < count; i += 2)
		{
			const float left = samples[i], right = samples[i + 1];
			const int16_t new_left = Crossfed(0, left);
			const int16_t new_right = Crossfed(1, right);
			g_cross_line[0][g_cross_pos] = left;
			g_cross_line[1][g_cross_pos] = right;
			g_cross_pos = (g_cross_pos + 1) % kCrossDelay;
			g_ring[(write + i) & kRingMask] = new_left;
			g_ring[(write + i + 1) & kRingMask] = new_right;
		}
	}
	else
	{
		for (int i = 0; i < count; i++)
			g_ring[(write + i) & kRingMask] = samples[i];
	}

	g_write.store(write + count, std::memory_order_release);
}

void SetCrossfeed(bool on)
{
	g_crossfeed.store(on, std::memory_order_relaxed);
}

void PlayOnce(std::vector<int16_t> samples)
{
	if (g_once_pos.load() >= 0)
		return;
	g_once = std::move(samples);
	g_once_pos.store(0, std::memory_order_release);
}

void WaitForRoom()
{
	// Keep roughly four frames of audio queued: enough to ride out a slow
	// frame, short enough that input latency stays low.
	constexpr int kTarget = kFrameSamples * 4;

	std::unique_lock<std::mutex> lock(g_wake_mutex);
	while (!g_shutdown.load(std::memory_order_relaxed) && Available() > kTarget)
		g_wake.wait_for(lock, std::chrono::milliseconds(2));
}

void WakeAll()
{
	g_shutdown.store(true);
	g_wake.notify_all();
}

} // namespace audio
