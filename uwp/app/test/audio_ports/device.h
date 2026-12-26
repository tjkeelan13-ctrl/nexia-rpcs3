#pragma once
// Direct-rate enqueue, commit and callback from cellAudio, same-format
// float path. Stub only the surrounding audio device and optional services.
#include "Utilities/simple_ringbuf.h"
#include "uwp/app/uwp_audio.h"
#if __has_include("uwp/app/uwp_device_timing.h")
#include "uwp/app/uwp_device_timing.h"
#endif
#include "uwp/app/uwp_recovery.h"
#include <cassert>
#include <functional>
#include <chrono>
#include <deque>
#include <memory>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#define RPCS3_UWP
#undef AUDIT
#define AUDIT(expr) assert(expr)
namespace fmt
{
[[noreturn]] void raw_verify_error(std::source_location loc, const char8_t *, usz)
{
	std::fprintf(stderr, "failed %u\n", loc.line());
	std::abort();
}
} // namespace fmt
constexpr u32 AUDIO_BUFFER_SAMPLES = 256, AUDIO_MAX_CHANNELS_COUNT = 8;
enum class AudioSampleSize
{
	FLOAT = 4
};
enum class recording_mode
{
	stopped
};
constexpr auto g_recording_mode = recording_mode::stopped;
namespace utils
{
struct video_provider
{
	void present_samples(const u8 *, u32, u32) { std::abort(); }
};
} // namespace utils
struct Registry
{
	template <class T> T &get()
	{
		static T value;
		return value;
	}
} mock_registry, *g_fxo = &mock_registry;
struct AudioBackend
{
	std::function<void()> play, pause, suspend;
	void Play() { play(); }
	void Pause() { pause(); }
	void SuspendPlayback() { suspend(); }
	bool get_convert_to_s16() const { return false; }
	static void downmix(u32, u32 a, u32 b, float *src, float *dest) { assert(a == b && src == dest); }
	static void convert_to_s16(u32, float *, float *) { std::abort(); }
} sink;
constexpr float RESAMPLER_MAX_FREQ_VAL = 1;
struct audio_ringbuffer
{
	struct Config
	{
		bool buffering_enabled = true, uwp_recovery_enabled = true, time_stretching_enabled = false;
		u32 num_allocated_buffers = 2, audio_sample_size = 4, audio_sampling_rate = 48000;
		u32 audio_channels{}, backend_ch_cnt{}, backend_channel_layout{};
		AudioBackend *backend = &sink;
	} cfg;
	struct status
	{
		bool active = false;
		bool observe() const { return active; }
		void operator=(bool v) { active = v; }
	} backend_active;
	struct unused
	{
		void flush() {}
		void put_samples(float *, u32) { std::abort(); }
		u64 samples_available() const { std::abort(); }
	} resampler;
	struct Dumper
	{
		void WriteData(float *, u32) const {}
	} m_dump;
	AudioBackend *backend = &sink;
	bool playing = false;
	u64 play_timestamp{}, update_timestamp{};
	float frequency_ratio = 1.f;
	float set_frequency_ratio(float) { std::abort(); }
	u64 get_timestamp() const { return 50'000'000; }
	void play();
	void suspend_playback();
	void flush();
	u64 update(bool);
	simple_ringbuf cb_ringbuf;
	std::unique_ptr<float[]> buffer[2];
	u32 cur_pos{};
	u64 get_enqueued_samples() const;
	u64 get_enqueued_playtime() const;
	void enqueue(bool mute = false, bool force = false);
	void enqueue_silence(u32, bool);
	void commit_data(float *, u32);
	u32 backend_write_callback(u32, void *);
};
#include "pcm.inc"

// Retain the same storage and slot ownership as XAudio until the simulated device finishes.
using UINT32 = u32;
struct XAUDIO2_BUFFER
{
	const u8 *pAudioData{};
	void *pContext{};
	UINT32 AudioBytes{};
};
bool FAILED(int result) { return result < 0; }
using HRESULT = int;
struct
{
	template <class... T> void error(T...) { std::abort(); }
} XAudio;
struct FakeVoice
{
	bool running = true, fail = false;
	int Start()
	{
		if (fail)
			return -1;
		assert(!running);
		running = true;
		return 0;
	}
	int Stop()
	{
		if (fail)
			return -1;
		assert(running);
		running = false;
		return 0;
	}
	int FlushSourceBuffers()
	{
		while (!q.empty())
			end();
		return 0;
	}
	struct queued
	{
		XAUDIO2_BUFFER buffer;
		std::vector<u8> snapshot;
	};
	std::deque<queued> q;
	int SubmitSourceBuffer(XAUDIO2_BUFFER *b)
	{
		assert(b->pContext && b->pAudioData && b->AudioBytes);
		q.push_back({*b, {b->pAudioData, b->pAudioData + b->AudioBytes}});
		return 0;
	}
	void end(unsigned idx = 0)
	{
		auto &front = q.at(idx);
		const auto &b = front.buffer;
		assert(!std::memcmp(b.pAudioData, front.snapshot.data(), b.AudioBytes));
		uwp_audio::slot_pool::release(b.pContext);
		q.erase(q.begin() + idx);
	}
};
struct XAudio2Backend
{
	FakeVoice voice;
	FakeVoice *m_source_voice = &voice;
	uwp_audio::slot_pool m_slots;
#if __has_include("uwp/app/uwp_device_timing.h")
	uwp_device_timing::voice<uwp_audio::slot_pool::count> m_timing;
#endif
	uwp_audio::edges m_edges;
	std::timed_mutex m_cb_mutex;
	struct
	{
		bool request = false;
		bool observe() { return request; }
		auto &operator=(bool b)
		{
			request = b;
			return *this;
		}
	} m_reset_req;
	bool m_voice_suspended = false;
	void SuspendPlayback();
	void Play();
	void Pause();
	bool m_playing = true;
	std::array<u8, 32> m_last_sample{};
	std::vector<u8> m_data_buf;
	std::function<u32(u32, void *)> m_write_callback;
	const u32 channels, sample_size, stride;
	u32 get_channels() const { return channels; }
	u32 get_sample_size() const { return sample_size; }
	bool get_convert_to_s16() const { return sample_size == 2; }
	u32 get_sampling_rate() const { return 48000; }
	XAudio2Backend(u32 c, u32 s) : channels(c), sample_size(s), stride(c * s)
	{
		m_data_buf.resize(stride * 48 * 25 * uwp_audio::slot_pool::count);
	}
	void OnVoiceProcessingPassStart(UINT32 BytesRequired) noexcept;
};
#include "xaudio-pass.inc"
