#include "uwp_audio.h"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <type_traits>

namespace
{
	// A deterministic model of a 48 kHz guest mixing 256-frame blocks.
	// Drain 480 samples every 10 ms. A stopped producer resumes without
	// replaying old blocks. This tests the reserve, not game performance.
	unsigned missing(unsigned target_ms, unsigned stop_us)
	{
		unsigned available = 48 * target_ms;
		unsigned missing_samples = 0;
		unsigned produced = 0;
		for (unsigned t = 10'000; t <= 300'000; t += 10'000)
		{
			const unsigned produced_now = t <= stop_us ? 0 :
				static_cast<unsigned>((t - stop_us) * 48ull / (1000 * 256)) * 256;
			available += produced_now - produced;
			produced = produced_now;
			const unsigned taken = std::min(available, 480u);
			available -= taken;
			missing_samples += 480 - taken;
		}
		return missing_samples;
	}

	template<class T>
	void test_edges(unsigned channels)
	{
		uwp_audio::edges ramp;
		std::array<T, 8 * 480> data{};
		std::array<T, 8> last{};
		const T sample = std::is_same_v<T, float> ? T(0.5) : T(12000);
		auto render = [&](unsigned valid)
		{
			data.fill(sample);
			ramp.finish<T>(reinterpret_cast<std::uint8_t*>(data.data()), reinterpret_cast<std::uint8_t*>(last.data()),
				channels, 48000, 480, valid);
		};
		render(480);
		for (auto v : data) assert(v == sample);
		render(160);
		assert(data[159 * channels] == sample && data[160 * channels] < sample);
		for (unsigned i = 207 * channels; i < 480 * channels; ++i) assert(data[i] == 0);
		render(0);
		for (unsigned i = 0; i < 480 * channels; ++i) assert(data[i] == 0);
		render(480);
		assert(data[0] > 0 && data[0] < sample && data[47 * channels] == sample);
		render(479);
		assert(data[479 * channels] == 0);
		render(1);
		assert(data[479 * channels] == 0);
	}
}

int main()
{
	{
		using namespace uwp_audio;
		assert(finite_sample(NAN) == 0.f && finite_sample(INFINITY) == 0.f && finite_sample(-0.25f) == -0.25f);
		assert(stereo_fold(0.7f, 0, 0, 0) == 0.7f);
		assert(std::abs(stereo_fold(0, 1, 0, 0) - 0.70710678f) < 1e-6f);
		assert(stereo_fold(0, 0, 1, 0) == 0.5f && stereo_fold(0, 0, 0, -1) == -0.5f);
		assert(stereo_fold(0.9f, 1, 1, 0) == 1.f && stereo_fold(-0.9f, -1, 0, -1) == -1.f);
		assert(stereo_fold(0.3f, 0, 1, -1) == 0.3f);
		static_assert(speaker_mask(1) == 0 && speaker_mask(2) == 0 && speaker_mask(3) == 11 &&
			speaker_mask(4) == 51 && speaker_mask(5) == 59 && speaker_mask(6) == 0x60f && speaker_mask(8) == 0x63f);
		float quad[]{1, 2, 4, 5, 3, 6, 7, 9, 10, 8};
		order_quad_lfe(quad, 2);
		for (unsigned i = 0; i < 10; ++i) assert(quad[i] == i + 1.f);
	}
	float samples[512]{};
	assert(uwp_audio::quiet_mix(samples, 512));
	samples[511] = -0.25f;
	assert(!uwp_audio::quiet_mix(samples, 512));
	samples[511] = 0.00001f;
	assert(uwp_audio::quiet_mix(samples, 512));
	samples[0] = 0.001f;
	assert(!uwp_audio::quiet_mix(samples, 512));
	using namespace uwp_audio;
	float marks[16]{};
	assert(!slot_written(marks, 16, 8, false));
	assert(slot_written(marks, 16, 8, true));
	marks[15] = marks[9] = -0.f;
	assert(!slot_written(marks, 16, 8, true) && !slot_written(marks, 16, 2, true));
	marks[9] = 0.2f;
	assert(slot_written(marks, 16, 8, true) && !slot_written(marks, 16, 2, true));
	marks[15] = -0.1f;
	assert(slot_written(marks, 16, 2, false));
	assert(!slot_written(marks, 1, 8, true) && !slot_written(marks, 16, 0, true));
	run_length quiet;
	std::atomic<u32_t> peak{};
	for (int i = 0; i < 5; ++i) quiet.record(true, peak);
	assert(peak.exchange(0) == 5);
	quiet.record(true, peak);
	quiet.record(false, peak);
	quiet.record(true, peak);
	assert(peak == 6 && quiet.length == 1);
	// Only the left channel was written. The right channel markers are
	// still negative zero, even though there is real audio between them.
	std::array<float, 2048> guest{};
	for (unsigned i = 1; i < 512; i += 102) guest[i] = -0.f;
	assert(!unmarked_samples(guest.data(), 512));
	guest[300] = -0.125f;
	assert(unmarked_samples(guest.data(), 512));
	guest[300] = 0.f;
	guest[1026] = 0.25f;
	assert(!unmarked_samples(guest.data(), 512));
	assert(unmarked_samples(guest.data(), 2048));
	for (const float start : {0.f, 1.f})
	{
		float gain = start;
		const float target = 1.f - start;
		const float step = gain_step(gain, target);
		for (unsigned i = 0; i < 625; ++i)
		{
			const float next = next_gain(gain, target, step);
			assert(next >= 0.f && next <= 1.f && std::abs(next - gain) <= .00161f);
			if (i == 311) assert(std::abs(next - .5f) < .0001f);
			gain = next;
		}
		assert(gain == target);
	}
	assert(!front_written(6, false, [](unsigned) { return true; }));
	assert(front_written(6, true, [](unsigned i) { return i == 5; }));
	assert(!front_written(6, true, [](unsigned) { return false; }));
	constexpr unsigned block = 5333;
	static_assert(partial_deadline(block, 50'000) == 7999);
	static_assert(partial_deadline(block, 9000) == block);
	std::printf("Partial port deadline %u -> %llu us\n", block * 4, (unsigned long long) partial_deadline(block, 50'000));
	for (unsigned us : {0u, 50'000u, 75'000u, 95'000u, 121'200u, 200'000u})
	{
		const auto a = missing(34, us), b = missing(default_ms, us);
		assert(b <= a);
		if (us <= 95'000) assert(!b);
		if (us == 121'200) assert(b > 0 && b * 3 < a);
		std::printf("Producer stopped for %.1f ms: %.2f -> %.2f ms of missing output\n", us / 1000., a / 48., b / 48.);
	}
	slot_pool pool;
	for (unsigned i = 0; i < slot_pool::count; ++i) assert(pool.claim() == i);
	assert(pool.claim() == slot_pool::count);
	slot_pool::release(&pool.taken[2]);
	assert(pool.claim() == 2);
	pool.reset();
	assert(pool.claim() == 0);
	stats monitor;
	monitor.output(480, 480, 48000);
	monitor.output(480, 120, 48000);
	assert(monitor.short_callbacks == 1 && monitor.requested_us == 20000 && monitor.missing_us == 7500);
	for (unsigned n : {2u, 6u, 8u})
	{
		test_edges<float>(n);
		test_edges<std::int16_t>(n);
	}
}
