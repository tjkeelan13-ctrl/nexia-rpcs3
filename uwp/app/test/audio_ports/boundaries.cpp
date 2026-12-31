// Run cellAudio port operations, mix, enqueue and XAudio submission with an
// in-memory guest and audio device. No media assets or variables from a game.
#include "util/endian.hpp"
#include <cassert>
#include <utility>
#include <mutex>
#include <thread>
#include <tuple>
#include <functional>
#include <limits>
#include "device.h"
#if __has_include("uwp/app/uwp_source_timing.h")
#include "uwp/app/uwp_source_timing.h"
#endif
namespace uwp_diagnostics { inline std::atomic<u32> game_code{}; }
namespace fmt
{
template <class... T> [[noreturn]] void throw_exception(T...) { std::abort(); }
} // namespace fmt
namespace audio
{
float get_volume() { return 1; }
} // namespace audio
enum class AudioChannelCnt : u32
{
	STEREO = 2,
	SURROUND_5_1 = 6,
	SURROUND_7_1 = 8
};
enum : u32
{
	AUDIO_PORT_COUNT = 8,
	AUDIO_MAX_BLOCK_COUNT = 32,
	CELL_AUDIO_EVENTFLAG_NOMIX = 1,
#include "constants.inc"
};
enum class audio_port_state
{
	closed,
	opened,
	started
};
struct state_t
{
	audio_port_state s = audio_port_state::closed;
	operator audio_port_state() const { return s; }
	auto &operator=(audio_port_state a)
	{
		s = a;
		return *this;
	}
	auto compare_and_swap(audio_port_state a, audio_port_state b)
	{
		auto r = s;
		if (s == a)
			s = b;
		return r;
	}
};
struct audio_port
{
	state_t state;
	u32 number{}, num_channels{}, num_blocks{}, server_index{}, size{}, prev_touched_tag_nr{};
	u64 timestamp{}, cur_pos{}, global_counter{}, active_counter{}, attr{};
	f32 last_tag_value[PORT_BUFFER_TAG_COUNT]{};
	struct buffer_t
	{
		std::array<be_t<float>, 2048 * 32> data{};
		auto get_ptr() { return data.data(); }
		auto get_ptr() const { return data.data(); }
	} addr;
	be_t<u64> *index{};
	float level = 1;
	struct level_set_t
	{
		float value = 1, inc = 0;
	};
	struct settings
	{
		level_set_t param;
		auto load() { return param; }
		void compare_and_swap(level_set_t, level_set_t p) { param = p; }
	} level_set;
#include "position.inc"
	u32 block_size() const { return std::max(1u, num_channels) * 256; }
	void tag(be_t<float> *);
};
struct log_t
{
	template <class... A> void warning(A...) {}
	template <class... A> void trace(A...) {}
	template <class... A> void notice(A...) {}
} cellAudio;
namespace vm
{
template <class T> using ptr = T *;
}
using error_code = int;
enum
{
	CELL_OK,
	CELL_AUDIO_ERROR_NOT_INIT,
	CELL_AUDIO_ERROR_PARAM,
	CELL_AUDIO_ERROR_PORT_NOT_OPEN,
	CELL_AUDIO_ERROR_PORT_ALREADY_RUN,
	CELL_AUDIO_ERROR_PORT_NOT_RUN,
	CELL_AUDIO_ERROR_TAG_NOT_FOUND
};
auto lock_audio(std::mutex &m) { return std::unique_lock(m); }
void lv2_sleep(int) {}
struct ppu_thread
{
	int state = 0;
};
namespace cpu_flag
{
constexpr int wait = 1;
}
u64 get_system_time() { return 50'000'000; }
u64 guest_offset = 49'000'000, guest_scale = 100;
u64 get_guest_system_time(u64 host) { return host * guest_scale / 100 - guest_offset; }
template <class T> T narrow(u64 n) { return T(n); }
struct cell_audio_thread
{
	bool init = true;
	std::mutex mutex;
	std::array<audio_port, 8> ports{};
#if defined(TEST_PORT_HANDOFF) && !defined(TEST_PREVIOUS)
	std::array<uwp_audio::tag_history, AUDIO_PORT_COUNT> m_uwp_tags{};
	std::array<uwp_audio::port_history, AUDIO_PORT_COUNT> m_uwp_history{};
#endif
	struct
	{
		bool buffering_enabled = true, uwp_lbp_media = true, uwp_recovery_enabled = true;
		u64 audio_block_period = 5333;
	} cfg;
	u32 m_uwp_open_mask{}, m_uwp_sound_mask{}, m_uwp_started_mask{}, m_uwp_missing_mask{}, m_uwp_front_mask{},
		m_uwp_ahead{}, m_uwp_lbp1_group{}, m_uwp_group_lead{};
	bool m_uwp_polling{}, m_uwp_near_wrap{};
	uwp_audio::polling_lookahead m_uwp_lookahead{};
	u64 m_counter = 100, m_last_period_end = get_system_time();
	struct key_info
	{
		int port, flags;
	};
	std::vector<key_info> keys;
	std::array<bool, 8> m_front_only_port{}, m_front_only_reported{};
	std::array<u8, 8> m_periods_without_tag{};
	struct Mem
	{
		std::array<be_t<u64>, 20> line{};
		auto get() { return line.data(); }
		struct proxy
		{
			Mem *p;
			auto observe() { return &p; }
		} shm{this};
	} mem, *shared_memory = &mem;
	struct rb
	{
		void process_resampled_data() {}
	} backend, *ringbuffer = &backend;
	auto get_buffer(audio_port &p, s32 offset = 0) { return p.addr.get_ptr() + p.position(offset) * p.block_size(); }
	auto get_buffer(const audio_port &p, s32 offset = 0) const
	{
		return p.addr.get_ptr() + p.position(offset) * p.block_size();
	}
	std::tuple<u32, u32, u32, u32> count_port_buffer_tags();
	void reset_ports(s32);
#ifndef TEST_PORT_HANDOFF
	void advance(u64);
	template <AudioChannelCnt C, AudioChannelCnt D> void mix(float *, s32 = 0);
#else
	void advance(u64, bool);
	bool consume_ports(u64);
	bool consume_empty_ports(u64);
	template <AudioChannelCnt C, AudioChannelCnt D> bool mix(float *, u64);
	u32 m_uwp_pending_starts{}, m_uwp_starts_seen{};
	bool current_port(const audio_port &) const;
	void prepare_lbp_port(audio_port &, bool);
#endif
	void alloc(audio_port &port)
	{
		const auto size = port.size;
#include "allocate.inc"
	}
	void open(unsigned slot, u32 num_channels, u32 num_blocks)
	{
		auto &g_audio = *this;
		auto *port = &ports[slot];
		port->number = slot;
		port->server_index = slot + 1;
		port->state = audio_port_state::opened;
		port->index = &mem.line[port->server_index * 2];
		u64 attr = 0;
#include "open.inc"
		alloc(*port);
	}
};
using cell_audio = cell_audio_thread;
#include "lifecycle.inc"
#include "advance.inc"
#include "mix.inc"
struct experiment
{
	cell_audio &a = g_fxo->get<cell_audio>();
	audio_ringbuffer ring;
	XAudio2Backend host{2, 4};
	ppu_thread ppu;
	unsigned failed = 0, played = 0;
	experiment()
	{
		ring.cfg.backend_ch_cnt = ring.cfg.audio_channels = ring.cfg.backend_channel_layout = 2;
		for (auto &b : ring.buffer)
			b = std::make_unique<float[]>(512);
		ring.cb_ringbuf.set_buf_size(8 * 9600);
		ring.playing = true;
		host.m_write_callback = [&](u32 n, void *b) { return ring.backend_write_callback(n, b); };
		sink.play = [&] { host.Play(); };
		sink.pause = [&] { host.Pause(); };
#ifdef TEST_PORT_HANDOFF
		sink.suspend = [&] { host.SuspendPlayback(); };
#endif
		a.open(0, 2, 16);
		assert(!cellAudioPortStart(0));
	}
	static float value(u32 i) { return (1 + i % 8388607u) / 16777216.f; }
	void fill(u32 offset, u32 pos)
	{
		auto &p = a.ports[2];
		auto *samples = a.get_buffer(p, offset);
		for (u32 i = 0; i < 256; ++i)
		{
			for (u32 ch = 0; ch < p.num_channels; ch++)
				samples[p.num_channels * i + ch] = ch == 1 ? value(pos + i) : 0.f;
		}
	}
	// A constant background on the other channel must survive every clip change.
	void inspect()
	{
		auto *samples = a.get_buffer(a.ports[0]);
		for (u32 i = 0; i < 256; ++i)
		{
			samples[i * 2] = .25f;
			samples[i * 2 + 1] = 0.f;
		}
		a.count_port_buffer_tags();
	}
	bool consumed = false;
	void mix(u64 timestamp = 0)
	{
#ifdef TEST_PORT_HANDOFF
		consumed = a.mix<AudioChannelCnt::STEREO, AudioChannelCnt::SURROUND_7_1>(
			ring.buffer[ring.cur_pos].get(), timestamp ? timestamp : 50'000'000 + a.m_counter * 5333);
#else
		a.mix<AudioChannelCnt::STEREO, AudioChannelCnt::SURROUND_7_1>(ring.buffer[ring.cur_pos].get());
#endif
		ring.enqueue();
	}
	void advance(u64 timestamp)
	{
#ifdef TEST_PORT_HANDOFF
		a.advance(timestamp, std::exchange(consumed, false));
#else
		a.advance(timestamp);
#endif
	}
	void receive(int pos, bool submitted = false)
	{
		if (!submitted)
			host.OnVoiceProcessingPassStart(256 * 8);
		assert(host.voice.q.size() == 1);
		const auto &bytes = host.voice.q.front().snapshot;
		for (unsigned i = 0; i < 256; ++i)
		{
			float lr[2];
			std::memcpy(lr, bytes.data() + 8 * i, 8);
			assert(lr[0] == .25f);
			const float expected = pos < 0 ? 0.f : value(pos + i);
			if (lr[1] != expected)
				++failed;
			else if (expected)
				++played;
		}
		host.voice.end();
	}
	void tick(int pos)
	{
		inspect();
		mix();
		advance(50'000'000 + a.m_counter * 5333);
		receive(pos);
	}
};
#if defined(TEST_PORT_HANDOFF) && !defined(TEST_PREVIOUS)
// A measured 74,301 us MIX interval followed by half-period catch-up.
// Both ports advance together, even across a pause and a clock change.
static void test_committed_tags(experiment& t)
{
	auto& a = t.a;
	auto& stats = uwp_audio::totals;
	auto& p = a.ports[2];
	a.open(2, 8, 8);
	assert(!cellAudioPortStart(2));
	const u64 first = a.m_counter;
	u64 now = a.m_last_period_end;
	std::array<u64, 65> expected{};
	u64 value{};
	const auto hits = stats.tag_hits.load();
	const auto corrections = stats.tag_corrections.load();
	assert(!cellAudioGetPortTimestamp(2, first, &value) && value == get_guest_system_time(now));
	assert(stats.tag_hits == hits); // Open/start is not a completed MIX.
	const auto before = t.failed;
	for (u32 j = 0; j < expected.size(); ++j)
	{
		if (j == 31)
		{
			now += 1'000'000;
			guest_offset += 1'000'000;
		}
		if (j == 40) guest_scale = 125;
		now += j == 1 ? 74'301 : (j > 1 && j < 28) ? 2'666 : 5'333;
		expected[j] = get_guest_system_time(now);
		const u32 position = 1'000'000 + j * 256;
		t.fill(0, position);
		t.inspect();
		t.mix(now);
		t.advance(now);
		t.receive(position);
		assert(p.global_counter == first + j);
		assert(cellAudioGetPortTimestamp(2, first + j + 1, &value) == CELL_AUDIO_ERROR_TAG_NOT_FOUND);
		for (u32 i = j > 31 ? j - 31 : 0; i <= j; ++i)
		{
			assert(!cellAudioGetPortTimestamp(2, first + i, &value) && value == expected[i]);
			assert(!cellAudioGetPortTimestamp(0, first + i, &value) && value == expected[i]);
		}
		if (j == 1)
		{
			assert(stats.tag_hits == hits + 6 && stats.tag_corrections == corrections + 2);
			assert(stats.tag_correction_peak == 68'968);
		}
	}
	assert(t.failed == before);
	// Expired and restored tags use the previous estimate. A port stop
	// leaves completed tags queryable until a new stream starts.
	auto count = stats.tag_hits.load();
	assert(!cellAudioGetPortTimestamp(2, first, &value) && stats.tag_hits == count);
	assert(value == get_guest_system_time(now - 64 * a.cfg.audio_block_period));
	assert(!cellAudioPortStop(t.ppu, 2));
	assert(!cellAudioGetPortTimestamp(2, first + 34, &value) && value == expected[34]);
	assert(!cellAudioPortStart(2));
	count = stats.tag_hits.load();
	assert(!cellAudioGetPortTimestamp(2, first + 34, &value) && stats.tag_hits == count);
	assert(!cellAudioPortStop(t.ppu, 2));
	p.state = audio_port_state::closed;
	assert(cellAudioGetPortTimestamp(2, first, &value) == CELL_AUDIO_ERROR_PORT_NOT_OPEN);
	a.open(2, 2, 16);
	assert(!cellAudioGetPortTimestamp(2, first + 34, &value) && stats.tag_hits == count);
	p.state = audio_port_state::closed;
	guest_scale = 100;
	guest_offset = 49'000'000;
	std::puts("Historical MIX timestamps stable across a 74,301 us interval, catch-up, wrap, pause and clock scaling.");
}

// Repeat 512 ms of changing audio three times over a steady background.
// Inspect the real mixer result, then verify the original signal at the
// XAudio callback, including every sample of both repeated phrases.
static void test_phrase_meter(experiment& t)
{
	auto& a = t.a;
	uwp_audio::mix_comparison meter;
	uwp_audio::stats counters;
	const auto before = t.failed;
	constexpr u32 length = 96;
	a.open(2, 8, 16);
	assert(!cellAudioPortStart(2));
	for (u32 j = 0; j < 3 * length; ++j)
	{
		const u32 position = 2'000'000 + j % length * 256;
		const auto now = a.m_last_period_end + 5333;
		t.fill(0, position);
		t.inspect();
		auto* output = t.ring.buffer[t.ring.cur_pos].get();
		const bool consumed = a.mix<AudioChannelCnt::STEREO, AudioChannelCnt::SURROUND_7_1>(output, now);
		assert(consumed && !a.m_uwp_missing_mask && a.m_uwp_started_mask == 5);
		assert(!uwp_audio::quiet_mix(output, 512));
		meter.observe(output, 512, a.m_uwp_started_mask, counters);
		t.ring.enqueue();
		a.advance(now, consumed);
		t.receive(position);
	}
	assert(t.failed == before && counters.repeat_blocks == 0);
	assert(counters.phrase_repeats == 2 * length - 7 && counters.phrase_lag == length);
	assert(!cellAudioPortStop(t.ppu, 2));
	std::puts("Repeated 96-block phrases detected without changing any of 73,728 stereo frames.");
}
#endif
#ifdef TEST_PORT_HANDOFF
// An index-polling guest, a steady background on the left, a silent port,
// and bursts of unique right-channel samples separated by *written* zeros.
// A late packet supplies several consecutive slots together. Once the read
// index passes a slot the guest cannot supply its samples retroactively.
// The simulated device drains 480 frames every 10 ms even during a retry.
static void test_phrases(experiment& t, u32 prime, u32 delayed)
{
	auto& a = t.a;
	uwp_continuity::writer_guard guard;
	uwp_continuity::counters stats;
	uwp_recovery::media_clock clock;
	constexpr u32 period = 240, length = 110, rounds = 121;
	constexpr u32 blocks = rounds * period;
	const u64 start = a.m_last_period_end;
	u64 now = start, next = now + 5'000;
	u32 played = 0, wrong = 0, lost = 0, bad_starts = 0;
	auto due = [&](u32 j) { return start + u64(j + 1) * 256'000'000 / 48'000; };
	auto read = [&](u32 frames)
	{
		assert(t.ring.get_enqueued_samples() >= frames);
		t.host.OnVoiceProcessingPassStart(frames * 8);
		assert(t.host.voice.q.size() == 1);
		const auto& bytes = t.host.voice.q.front().snapshot;
		assert(bytes.size() == frames * 8);
		for (u32 i = 0; i < frames; ++i, ++played)
		{
			float lr[2];
			std::memcpy(lr, bytes.data() + i * 8, 8);
			if (played < prime * 256)
			{
				assert(!lr[0] && !lr[1]);
				continue;
			}
			const u32 n = played - prime * 256;
			assert(lr[0] == .25f); // No interruption or change to the background.
			const bool sound = n / 256 % period < length;
			if (sound && !lr[1])
			{
				++lost;
				if (n % (256 * period) == 256 * delayed) ++bad_starts;
			}
			else if (lr[1] != (sound ? t.value(n) : 0.f)) ++wrong;
		}
		t.host.voice.end();
	};
	a.open(1, 2, 16);
	a.open(2, 8, 16);
	assert(!cellAudioPortStart(1) && !cellAudioPortStart(2));
	t.ring.enqueue_silence(prime, true);
	for (u32 j = 0; j < blocks; ++j)
	{
		const u32 k = j % period;
		const u32 delay = ((j / period) * 37 % rounds) * 500; // 0 to 60 ms in permuted order.
		const u64 available = k < delayed ? 0 : due(j - k + delayed) + delay;
		auto clear = [&](unsigned id)
		{
			auto& port = a.ports[id];
			std::fill_n(a.get_buffer(port), port.block_size(), 0.f);
		};
		clear(1);
		if (k >= length) clear(2);
		assert(clock.select(now, 3, 0, 0));
		const u64 last = now;
		now += clock.period(last, 256, 48000, t.ring.get_enqueued_playtime(), 180'000,
			last + 5333 >= available, false);
		for (;;)
		{
			while (next <= now) { read(480); next += 10'000; }
			if (k < length && now >= available) t.fill(0, j * 256);
			t.inspect();
			assert(a.m_uwp_polling && a.m_uwp_open_mask == 7);
			if (!guard.check(now, t.ring.get_enqueued_playtime(), 7, a.m_uwp_missing_mask,
				a.m_uwp_ahead, a.m_uwp_near_wrap, false, stats, a.m_uwp_polling)) break;
			now += 500;
			assert(now <= last + 130'000);
		}
		t.mix(now);
		guard.finish(now, 7, a.m_uwp_missing_mask, a.m_uwp_sound_mask, stats);
		clock.finish(a.m_uwp_missing_mask, true);
		t.advance(now);
	}
	while (const auto queued = t.ring.get_enqueued_samples())
		read(static_cast<u32>(std::min<u64>(queued, 480)));
	assert(played == (prime + blocks) * 256 && !wrong);
	assert(now == due(blocks - 1));
	std::printf("Reserve %u blocks, late at block %u. Missed %u of %u, missing %u of %u signal samples. Background intact.\n",
		prime, delayed, bad_starts, rounds - 1, lost, rounds * length * 256);
	std::fflush(stdout);
#ifdef TEST_PREVIOUS
	assert(delayed ? (!bad_starts && !lost) : (bad_starts == rounds - 1 && lost > 0));
#else
	assert(!lost && !bad_starts);
#endif
	assert(!cellAudioPortStop(t.ppu, 2) && !cellAudioPortStop(t.ppu, 1));
	a.ports[1].state = audio_port_state::closed;
	a.ports[2].state = audio_port_state::closed;
}
#endif

int main()
{
#if defined(TEST_PORT_HANDOFF) && !defined(TEST_PREVIOUS)
	// Run the production ring commit against a deliberately full device.
	// A successful admission preserves sample identity and order; a failed
	// commit must not masquerade as successfully delivered guest PCM.
	{
		audio_ringbuffer ring;
		ring.cfg.audio_channels = ring.cfg.backend_ch_cnt = ring.cfg.backend_channel_layout = 2;
		ring.playing = true;
		std::array<float, 512> first{}, second{}, received{};
		first.fill(.125f);
		second.fill(.375f);
		ring.cb_ringbuf.set_buf_size(sizeof(first));
		const auto rejected = uwp_audio::totals.ring_rejected.load();
		ring.commit_data(first.data(), 256);
		assert(ring.get_enqueued_samples() == 256);
		uwp_audio::output_admission gate;
		assert(gate.wait(1000, ring.cb_ringbuf.get_free_size() >= sizeof(second), true));
		assert(ring.get_enqueued_samples() == 256);
		assert(ring.backend_write_callback(sizeof(received), received.data()) == sizeof(received));
		assert(received == first);
		assert(!gate.wait(2000, ring.cb_ringbuf.get_free_size() >= sizeof(second), true));
		ring.commit_data(second.data(), 256);
		assert(uwp_audio::totals.ring_rejected == rejected);
		ring.commit_data(first.data(), 256);
		assert(uwp_audio::totals.ring_rejected == rejected + 1);
		assert(ring.backend_write_callback(sizeof(received), received.data()) == sizeof(received));
		assert(received == second);
	}
	{
		XAudio2Backend fake(2, 4);
		const auto misses = uwp_audio::totals.callback_lock_misses.load();
		std::lock_guard lock(fake.m_cb_mutex);
		std::thread callback([&] { fake.OnVoiceProcessingPassStart(256 * 8); });
		callback.join();
		assert(uwp_audio::totals.callback_lock_misses == misses + 1);
		assert(fake.voice.q.empty());
	}
#endif
	experiment t;
	auto &a = t.a;
	auto &p = a.ports[2];
	unsigned start_loss = 0, restart_loss = 0, control_loss = 0, stale = 0, bad_time = 0, crossed = 0;
	for (u32 ch : {2u, 8u})
		for (u32 slots : {2u, 4u, 8u, 16u, 32u})
		{
			a.mem.line[6] = slots - 1;
			a.open(2, ch, slots);
			stale += *p.index != 0;
			u64 timestamp{};
			assert(!cellAudioGetPortTimestamp(2, p.global_counter, &timestamp));
			bad_time += timestamp != get_guest_system_time(a.m_last_period_end);
			for (unsigned turn = 0; turn < 3; turn++)
			{
				const unsigned prior = t.failed;
				const unsigned base = (turn + 1) * 100000;
				unsigned n = slots - 1;
				if (turn < 2)
					for (u32 b = 0; b < n; b++)
						t.fill(b, base + 256 * b);
				assert(!cellAudioPortStart(2));
				if (turn == 2)
					for (u32 b = 0; b < n; b++)
						t.fill(b, base + 256 * b);
				for (u32 b = 0; b < n; b++)
					t.tick(base + 256 * b);
				if (turn == 0)
					start_loss += t.failed - prior;
				if (turn == 1)
					restart_loss += t.failed - prior;
				if (turn == 2)
					control_loss += t.failed - prior;
				t.fill(0, 750000); // A cancelled tail must not leak into a later segment.
				assert(!cellAudioPortStop(t.ppu, 2));
				t.tick(-1);
			}
			t.inspect();
			t.mix();
			assert(!cellAudioPortStart(2));
			t.fill(0, 510000);
			const auto before = p.cur_pos;
			t.advance(51'000'000);
			t.receive(-1);
			crossed += (p.cur_pos != before);
			t.tick(510000);
			assert(!cellAudioPortStop(t.ppu, 2));
			p.state = audio_port_state::closed;
		}
	// An index-following writer wakes after MIX, before the host submission
	// completes. The guest must see the next writable slot at that point.
	const auto before_late = t.failed;
	for (u32 ch : {2u, 8u})
		for (u32 slots : {2u, 4u, 8u, 16u, 32u})
		{
			a.mem.line[6] = 0; // isolate this timing window from a stale index on .48
			a.open(2, ch, slots);
			assert(!cellAudioPortStart(2));
			t.fill(0, 700000);
			t.inspect();
			t.mix();
			assert(*p.index == p.cur_pos);
			t.fill(0, 710000);
			t.advance(51'500'000);
			t.receive(700000);
			t.tick(710000);
			assert(!cellAudioPortStop(t.ppu, 2));
			p.state = audio_port_state::closed;
		}
	std::printf("Lost %u samples written via the read index between MIX and advance.\n", t.failed - before_late);
	// Same inputs for the .48 negative control and the current source tree.
	assert(t.failed + t.played == 95232);
	std::printf("Common clip cases matched %u of 95232 marker samples.\n", t.played);
	// Simulate a pause with one block submitted and 32 blocks still in the ring.
	a.open(2, 2, 16);
	assert(!cellAudioPortStart(2));
	for (u32 b = 0; b < 33; b++)
	{
		t.fill(0, 600000 + b * 256);
		t.inspect();
		t.mix();
		t.advance(52'000'000 + b * 5333);
	}
	t.host.OnVoiceProcessingPassStart(256 * 8);
	assert(t.host.voice.q.size() == 1);
#ifdef TEST_PORT_HANDOFF
	for (unsigned i = 0; i < 8; ++i)
	{
		t.ring.suspend_playback();
		t.host.OnVoiceProcessingPassStart(256 * 8);
		assert(t.host.voice.q.size() == 1 && !t.host.voice.running && t.ring.get_enqueued_samples() == 8192);
	}
	t.ring.update(true);
#else
	t.ring.update(true);
	t.ring.flush();
#endif
	const auto retained = t.ring.get_enqueued_samples() + t.host.voice.q.size() * 256;
	std::printf("At pause, %llu of 8448 pending frames retained.\n", (unsigned long long)retained);
#ifdef TEST_PORT_HANDOFF
	t.ring.update(false);
	assert(retained == 8448 && t.host.voice.running);
	for (u32 b = 0; b < 33; ++b)
		t.receive(600000 + b * 256, b == 0);
	assert(!t.ring.get_enqueued_samples());
	assert(!cellAudioPortStop(t.ppu, 2));
	// Stale tail after cancellation, immediately reused, no new writes.
	for (unsigned repeat = 0; repeat < 32; repeat++)
	{
		t.fill(0, 220000);
		assert(!cellAudioPortStart(2));
		assert(!cellAudioPortStop(t.ppu, 2));
		assert(!cellAudioPortStart(2));
		t.tick(-1);
		assert(!cellAudioPortStop(t.ppu, 2));
	}
	// Restart during the old period, with a new nonzero buffer and a reused number.
	assert(!cellAudioPortStart(2));
	for (unsigned repeat = 0; repeat < 32; repeat++)
	{
		t.fill(0, 310000);
		t.inspect();
		t.mix();
		assert(!cellAudioPortStop(t.ppu, 2));
		t.fill(0, 380000);
		assert(!cellAudioPortStart(2));
		const auto at = p.cur_pos;
		t.advance(53'000'000);
		t.receive(310000);
		assert(p.cur_pos == at);
		t.tick(380000);
	}
	// Distinguish intentional clipping on stop from truncation in the mixer.
	assert(!cellAudioPortStop(t.ppu, 2));
	for (u32 slots : {2u, 4u, 8u, 16u, 32u})
		for (u32 channels : {2u, 8u})
		{
			p.state = audio_port_state::closed;
			a.open(2, channels, slots);
			for (u32 turn = 0; turn < 64; ++turn)
			{
				const u32 length = 1 + (turn * 19 + slots) % 79, base = turn * 30000;
				for (u32 b = 0; b < std::min(length, slots); ++b)
					t.fill(b, base + b * 256);
				assert(!cellAudioPortStart(2));
				assert(cellAudioPortStart(2) == CELL_AUDIO_ERROR_PORT_ALREADY_RUN);
				for (u32 b = 0; b < length; ++b)
				{
					t.tick(base + b * 256);
					if (b + slots < length)
						t.fill(slots - 1, base + (b + slots) * 256);
				}
				assert(!cellAudioPortStop(t.ppu, 2));
				t.tick(-1);
			}
		}
	// A sample arrived after the empty verdict but before the silence commit.
	// Repeat the scan instead of discarding the tail or notifying twice.
	assert(!cellAudioPortStart(2));
	for (unsigned repeat = 0; repeat < 32; ++repeat)
	{
		auto tags = a.count_port_buffer_tags();
		assert(std::get<0>(tags) == std::get<2>(tags));
		const auto at = p.cur_pos;
		t.fill(0, 720000);
		assert(!a.consume_empty_ports(53'000'000));
		assert(p.cur_pos == at);
		t.tick(720000);
		tags = a.count_port_buffer_tags();
		assert(std::get<0>(tags) == std::get<2>(tags));
		const auto next = p.position(1);
		t.consumed = a.consume_empty_ports(53'000'000);
		assert(t.consumed && *p.index == next);
		t.fill(0, 730000);
		t.advance(53'000'000);
		assert(p.cur_pos == next);
		t.tick(730000);
	}
	assert(!cellAudioPortStop(t.ppu, 2));
	// Keep ordinary RPCS3 behavior outside the LBP setting.
	a.cfg.uwp_lbp_media = false;
	t.fill(0, 450000);
	assert(!cellAudioPortStart(2));
	t.tick(-1);
	assert(!cellAudioPortStop(t.ppu, 2));
	XAudio2Backend fake(2, 4);
	fake.voice.fail = true;
	fake.SuspendPlayback();
	assert(fake.m_reset_req.observe() && !fake.m_playing);
	XAudio2Backend fake2(2, 4);
	fake2.SuspendPlayback();
	fake2.voice.fail = true;
	fake2.Play();
	assert(fake2.m_reset_req.observe() && !fake2.m_playing);
#else
	assert(retained == 0);
#endif
	std::printf("Start lost %u samples, restart lost %u, post-start control lost %u, stale indices %u, incorrect "
				"timestamps %u, newly started ports advanced without mixing %u, total failures %u, matched %u.\n",
				start_loss, restart_loss, control_loss, stale, bad_time, crossed, t.failed, t.played);
#ifdef TEST_PORT_HANDOFF
	assert(!t.failed && !stale && !bad_time && !crossed && t.played == 6631680);
	a.cfg.uwp_lbp_media = true;
#ifndef TEST_PREVIOUS
	// Only supplied, post-gain quiet primary blocks enter the source
	// breakdown. Empty and audible slots leave all four counts unchanged.
	{
		auto& primary = a.ports[0];
		uwp_source_timing::take();
		for (unsigned i = 0; i < 6; ++i)
		{
			auto* samples = a.get_buffer(primary);
			if (i != 5) std::fill_n(samples, primary.block_size(), 0.f);
			if (i == 0) samples[0] = -0.f;
			if (i == 1) samples[0] = -.0001f;
			if (i == 2 || i == 4) samples[0] = -.25f;
			if (i == 3) samples[0] = std::numeric_limits<float>::quiet_NaN();
			primary.level = i == 2 ? .0001f : 1.f;
			a.count_port_buffer_tags();
			std::array<float, 512> result{};
			const auto now = a.m_last_period_end + 5333;
			const bool mixed = a.mix<AudioChannelCnt::STEREO, AudioChannelCnt::SURROUND_7_1>(result.data(), now);
			assert(mixed && (uwp_audio::quiet_mix(result.data(), 512) == (i != 4)));
			a.advance(now, mixed);
		}
		assert((uwp_source_timing::take() == uwp_source_timing::sample{1, 1, 1, 1}));
		assert(uwp_source_timing::take() == uwp_source_timing::sample{});
	}
	// Single and combined channel activity are counted before downmix.
	// Stereo still follows the ordinary routing and preserves guest mute.
	{
		auto& stats = uwp_audio::totals;
		const auto eight = stats.surround_ports.load();
		const auto sides = stats.side_sound.load();
		const auto bass = stats.bass_sound.load();
		const auto only = stats.bass_only.load();
		const auto muted = stats.muted_sound.load();
		const auto center = stats.center_active.load();
		a.open(2, 8, 8);
		assert(!cellAudioPortStart(2));
		for (unsigned i = 0; i < 4; ++i)
		{
			const auto samples = a.get_buffer(p);
			std::fill_n(samples, p.block_size(), 0.f);
			samples[3] = .5f; // bass
			if (i == 1) samples[8 + 6] = .5f; // left rear
			if (i == 2) samples[8 + 2] = .5f; // center
			p.level = i == 3 ? 0.f : 1.f;
			a.count_port_buffer_tags();
			std::array<float, 512> result{};
			const auto now = a.m_last_period_end + 5333;
			const bool mixed = a.mix<AudioChannelCnt::STEREO, AudioChannelCnt::SURROUND_7_1>(result.data(), now);
			assert(mixed);
			a.advance(now, mixed);
			assert(result[0] == 0.f && result[1] == 0.f);
			if (i == 1) assert(result[2] == .25f && result[3] == 0.f);
			if (i == 2) assert(result[2] > .35f && result[2] == result[3]);
		}
		assert(stats.surround_ports == eight + 4 && stats.side_sound == sides + 1);
		assert(stats.bass_sound == bass + 3 && stats.bass_only == only + 1);
		assert(stats.muted_sound == muted + 1);
		assert(stats.center_active == center + 1);
		p.level = 1.f;
		assert(!cellAudioPortStop(t.ppu, 2));
	}
	// Count post-gain activity once per supplied port, independent of
	// layout. Identical front channels are not stereo differences.
	{
		auto& stats = uwp_audio::totals;
		const auto front = stats.front_active.load();
		const auto center = stats.center_active.load();
		const auto different = stats.stereo_difference.load();
		a.open(2, 8, 8);
		assert(!cellAudioPortStart(2));
		for (u32 j = 0; j < 3; ++j)
		{
			for (const auto id : {0u, 2u})
			{
				auto& port = a.ports[id];
				auto* samples = a.get_buffer(port);
				std::fill_n(samples, port.block_size(), 0.f);
				samples[0] = samples[1] = .25f;
				samples[port.num_channels] = .25f;
				samples[port.num_channels + 1] = j ? -.25f : .25f;
				if (id == 2) samples[2] = .25f;
				port.level = j == 2 ? 0.f : 1.f;
			}
			a.count_port_buffer_tags();
			std::array<float, 2048> result{};
			const auto now = a.m_last_period_end + 5333;
			const bool mixed = a.mix<AudioChannelCnt::SURROUND_7_1, AudioChannelCnt::SURROUND_7_1>(result.data(), now);
			assert(mixed && result[2] == (j == 2 ? 0.f : .25f));
			a.advance(now, mixed);
		}
		assert(stats.front_active == front + 4 && stats.center_active == center + 2);
		assert(stats.stereo_difference == different + 2);
		p.level = a.ports[0].level = 1.f;
		assert(!cellAudioPortStop(t.ppu, 2));
	}
	for (u32 channels : {2u, 8u})
	{
		a.open(2, channels, 8);
		assert(!cellAudioPortStart(2));
		a.count_port_buffer_tags();
		assert(!(a.m_uwp_ahead & 4) && !a.m_uwp_near_wrap);
		// A full write of positive zero is distinct from the untouched
		// tags, even before the first lap through the guest ring.
		std::fill_n(a.get_buffer(p, 1), p.block_size(), 0.f);
		a.count_port_buffer_tags();
		assert((a.m_uwp_ahead & 4) && !a.m_uwp_near_wrap);
		std::fill_n(a.get_buffer(p, 7), p.block_size(), 0.f);
		a.count_port_buffer_tags();
		assert(a.m_uwp_near_wrap && !p.active_counter);
		assert(!cellAudioPortStop(t.ppu, 2));
	}
#endif
	for (u32 prime : {30u, 19u})
		for (u32 delayed : {0u, 55u, 109u}) test_phrases(t, prime, delayed);
#ifndef TEST_PREVIOUS
	test_committed_tags(t);
	test_phrase_meter(t);
	// Exercise the production lookahead with a single polling port.
	// A silent but written third block must clear the last-pair hint.
	assert(!cellAudioPortStop(t.ppu, 0));
	for (u32 channels : {2u, 8u})
	{
		a.open(2, channels, 8);
		assert(!cellAudioPortStart(2));
		const auto pos = p.cur_pos;
		t.fill(0, 1000);
		t.fill(1, 1256);
		a.count_port_buffer_tags();
		assert(a.m_uwp_polling && a.m_uwp_ahead == 4 && !a.m_uwp_lookahead.last_pair);
		a.m_uwp_lookahead.enabled = true;
		a.count_port_buffer_tags();
		assert(a.m_uwp_lookahead.last_pair && p.cur_pos == pos);
		a.open(3, channels, 8);
		assert(!cellAudioPortStart(3));
		a.count_port_buffer_tags();
		assert(!a.m_uwp_lookahead.last_pair && p.cur_pos == pos);
		assert(!cellAudioPortStop(t.ppu, 3));
		a.count_port_buffer_tags();
		assert(a.m_uwp_lookahead.last_pair && p.cur_pos == pos);
		std::fill_n(a.get_buffer(p, 2), p.block_size(), 0.f);
		a.count_port_buffer_tags();
		assert(!a.m_uwp_lookahead.last_pair && p.cur_pos == pos);
		a.m_uwp_lookahead.enabled = false;
		assert(!cellAudioPortStop(t.ppu, 2));
	}
	// Exercise the group classification and read-only lead measurement
	// with two eight-slot producers and a gap in the shorter queue.
	a.open(2, 2, 8);
	a.open(3, 8, 8);
	assert(!cellAudioPortStart(2) && !cellAudioPortStart(3));
	for (unsigned id : {2u, 3u})
	{
		auto& port = a.ports[id];
		for (unsigned n : {0u, 1u, 2u, 3u, 4u})
			if (id != 3 || n != 2)
				std::fill_n(a.get_buffer(port, n), port.block_size(), .125f);
	}
	uwp_diagnostics::game_code = 2;
	a.count_port_buffer_tags();
	assert(!a.m_uwp_lbp1_group);
	uwp_diagnostics::game_code = 1;
	a.count_port_buffer_tags();
	assert(a.m_uwp_lbp1_group == 12 && !a.m_uwp_missing_mask);
	const auto next = p.position(1);
	assert(a.consume_ports(a.m_last_period_end + 5333));
	assert(a.m_uwp_group_lead == 1 && p.cur_pos == next);
	assert(!cellAudioPortStop(t.ppu, 3));
	a.count_port_buffer_tags();
	assert(!a.m_uwp_lbp1_group);
	assert(!cellAudioPortStop(t.ppu, 2));

#endif
#else
	assert(start_loss == 29184 && restart_loss == 29184 && !control_loss && stale == 10 && bad_time == 10 &&
		   crossed == 10 && t.failed == 63488);
#endif
}
