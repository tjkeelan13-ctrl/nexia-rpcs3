#include "uwp_automatic_reports.h"
#include <cassert>
#include <cstdio>

int main(int argc, char**)
{
	uwp_diagnostics::shutdown_step = uwp_diagnostics::exit_step::joining;
	assert(uwp_diagnostics::exit_status(6) == 86);
	uwp_diagnostics::shutdown_step = uwp_diagnostics::exit_step::running;
	assert(uwp_diagnostics::exit_status(6) == 6);
	using namespace uwp_diagnostics;
	using namespace uwp_trace_upload;
	constexpr std::string_view id = "ab12fedc000000000000000000000000";
	constexpr std::string_view version = "0.1.35.89";
	// Terminal events have a separate sender. Even when a game exits
	// right away, recovery and a live fatal must converge on one ID.
	const auto crash = uwp_diagnostics::encode(uwp_diagnostics::event::failure, id, version, fatal, 0, uwp_diagnostics::detector{});
	const auto stopped = uwp_diagnostics::encode(uwp_diagnostics::event::interrupted, id, version, 0, 0, uwp_diagnostics::detector{});
	assert(uwp_diagnostics::valid(crash) && priority_report(crash));
	assert(uwp_diagnostics::valid(stopped) && priority_report(stopped));
	assert(crash.substr(2, 32) == id && stopped.substr(2, 32) == id);
	for (const auto& ordinary : {"", "1|", "2|", "5|", "6|", "7|", "30|", "43|"})
		assert(!priority_report(ordinary));
	{
		const poll_activity before{420000, 187000, 0, 100, 350, 720, 852, 8963, 2};
		poll_activity after{440000, 187000, 0, 100, 350, 720, 852, 8963, 2};
		const thread_stamps stopped_at{440000, 420001, 420160, 420000, 419990, (420111ull << 3) | 4};
		const auto stopped_io = after.difference(before, stopped_at);
		assert(stopped_io[0] == 20000 && stopped_io[1] == 19999 && stopped_io[9] == 31 && stopped_io[8] == 4);
		assert(!stopped_io[2] && !stopped_io[4] && !stopped_io[6]);
		after.requested += 20'000'000;
		after.missing += 600;
		after.mixed += 3750;
		after.retries += 3200;
		after.sent += 20;
		after.completed += 5;
		after.geometry += 1100;
		after.reads += 4;
		after.chunks += 10;
		auto moving = stopped_at;
		moving.main = 439997;
		const auto audio = after.difference(before, moving);
		assert(audio[2] == 20'000'000 && audio[3] == 600 && audio[4] == 3750);
		assert(audio[5] == 3200 && audio[6] == 20 && audio[7] == 5 && audio[9] == 29);
		assert(audio[10] == 1100 && audio[11] == 4 && audio[12] == 10);
		after.transitions++;
		assert(!after.difference(before, moving)[0]);
		assert(!before.difference(after, stopped_at)[0]);
	}
	automatic_reports a;
	a.begin(id, 1000, 12);
	assert(a.session == 0xab12fedcu);
	assert(a.startup({}).empty());
	const auto boot = encode(id, version, a.startup({1, 900, 5, 4, 3, 2, 2}), format::boot_v1);
	format kind{};
	assert(!boot.empty() && valid(boot, &kind) && kind == format::boot_v1);
	assert(!uwp_trace_upload::valid(boot + "1\n"));
	assert(!uwp_trace_upload::valid(boot + boot.substr(boot.rfind(',', boot.size() - 2) + 1)));
	assert(!uwp_trace_upload::valid(boot.substr(0, boot.size() - 2) + "4294967296\n"));
	assert(!uwp_trace_upload::valid(boot.substr(0, boot.size() - 2) + "player_name\n"));
	assert(encode(id, version, a.startup({4}), format::boot_v1).empty());
	a.published = true;
	assert(a.startup({1}).empty());
	observation o{};
	o.stamps.now = 1000;
	for (int i = 0; i < 80; ++i)
	{
		assert(a.tick(o, 0, false, 0).empty());
		o.stamps.now += 500;
	}
	o.stamps.main = o.stamps.now;
	assert(a.tick(o, 27, false, 0).empty());
	uwp_guest_progress::sample g{};
	g.samples = 2;
	g.ppu_wait = 4;
	g.ppu_media = 3;
	g.rsx = 2;
	g.motion = 18;
	uwp_guest_progress::publish(uwp_guest_progress::generation.load(), g);
	for (int n = 1; n <= 61; ++n)
	{
		o.stamps.now += 500;
		o.waits = n == 3 ? 4 : 0;
		o.optimized += 2;
		o.output = n;
		if (n == 20)
		{
			o.saver = 6;
			shutdown_step = exit_step::joining;
		}
		uwp_spu::live_active = n == 2 ? 3 : 0;
		const auto row = a.tick(o, n == 61 ? 28 : 27, false, 0);
		const auto stage = n == 6 ? 1 : n == 20 ? 2 : n == 60 ? 3 : n == 61 ? 4 : 0;
		if (!stage) { assert(row.empty()); continue; }
		const auto data = encode(id, n == 20 ? "1.4.0.3" : version, row, format::gap_v1);
		if (n == 20)
		{
			shutdown_step = exit_step::running;
			o.saver = 0;
			const auto pos = row.find(",86,", gap_fields.size());
			assert(pos != std::string::npos);
			auto invalid = row;
			invalid.replace(pos + 1, 2, "240");
			assert(!numeric_valid(invalid, format::gap_v1));
			if (argc > 2) std::printf("%s", data.c_str());
		}
		assert(!data.empty() && valid(data, &kind) && kind == format::gap_v1);
		assert(!uwp_trace_upload::valid(data + row.substr(gap_fields.size())));
		const auto prefix = std::to_string(a.session) + "," + std::to_string(stage) + "," + std::to_string(n * 500) + ",1,";
		assert(row.substr(gap_fields.size()).starts_with(prefix));
		if (n == 6)
		{
			assert(row.ends_with(",2,18,3000,0,12,0,0,6,4,0,3,0,0,0,0,0\n"));
			if (argc > 1) std::printf("%s%s", boot.c_str(), data.c_str());
		}
		if (n == 20) assert(row.ends_with(",2,18,7000,0,28,0,0,14,0,0,0,0,0,0,0,0\n"));
	}
	o.stamps.now += 7500;
	assert(a.tick(o, 28, false, 0).empty());
	for (int n = 0; n < 50; ++n)
	{
		o.stamps.now += 500;
		assert(a.tick(o, 28, n % 5 == 0, 0).empty());
	}
	a.begin(id, o.stamps.now, 123);
	assert(!a.published && !a.episode);
}
