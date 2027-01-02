#include "uwp_watchdog.h"
#include "uwp_guest_trace.h"
#include "uwp_trace_upload.h"
#include "uwp_frame_timing.h"
#include "uwp_output.h"
#include "uwp_clarity.h"
#include "uwp_viewport_timing.h"
#include <cassert>
#include <cstdio>
#include <thread>
#include "trophy_test.h"

static void test_lbp_views()
{
	using namespace uwp_gameplay;
	using frame = uwp_graphics::frame;
	frame a{};
	a.source_extent = 1280 | (720u << 16);
	a.view_flags = frame::view_measured | frame::gamma | frame::auto_aa;
	a.observe_color(256, 144, 999, true, true);
	a.observe_color(1024, 1024, 999, true, true);
	assert(!a.smaller_draws && !a.full_draws && !(a.view_flags & frame::host_msaa));
	a.observe_color(1280, 720, 60, false, false);
	a.observe_color(1024, 576, 90, true, false);
	a.observe_color(1024, 576, 50, true, false);
	view_window v{};
	v.add(a);
	assert(v.smaller == 1 && !v.full && v.peak == 140 && v.representative == (1024 | (576u << 12)));
	frame b{};
	b.source_extent = 1920 | (1080u << 16);
	b.view_flags = frame::view_measured | frame::limited;
	b.observe_color(1280, 720, 100, true, true);
	v.add(b);
	assert(v.full == 1 && v.varied && v.peak == 140);
	frame mixed{};
	mixed.source_extent = b.source_extent;
	mixed.view_flags = frame::view_measured;
	mixed.observe_color(640, 360, 10, false, false);
	mixed.observe_color(960, 540, 10, false, false);
	mixed.observe_color(1280, 720, 300, false, false);
	view_window ambiguous{};
	ambiguous.add(mixed);
	assert(ambiguous.full == 1 && !ambiguous.representative);
	frame blank{};
	blank.source_extent = b.source_extent;
	ambiguous = {};
	ambiguous.add(blank);
	assert(!ambiguous.source);
	blank.view_flags = frame::view_measured;
	blank.observe_color(1280, 720, 63, true, true);
	ambiguous.add(blank);
	row r{};
	r[351] = 0x4e321b03u;
	r[523] = 3;
	r[390] = 123;
	r[391] = 456;
	auto copy = r;
	assert(ambiguous.pack(copy) && copy[389] == 0x7f000000u);
	for (unsigned slot : {387, 388, 389})
	{
		copy = r;
		copy[slot] = 7;
		auto before = copy;
		assert(!v.pack(copy) && copy == before);
	}
	copy = r;
	std::fill_n(copy.begin(), 340, UINT32_MAX);
	assert(!v.pack(copy));
	assert(v.pack(r) && r[351] == 0x4e323b03u && r[390] == 123 && r[391] == 456);
	assert(r[388] == (1920u | (1080u << 12) | 0xfb000000u));
	assert(r[389] == (1024u | (576u << 12) | 0xb2000000u));
	assert(!v.pack(r));
	for (unsigned id : {2u, 3u})
	{
		window w{};
		w.data[26] = 720;
		counters f{};
		f.rsx.graphics = a;
		f.rsx.graphics.uniforms = {100, 80, 100, 60};
		const auto saved = uwp_diagnostics::game_code.exchange(id);
		w.add(33'333, 0, 0, {}, f);
		uwp_diagnostics::game_code = saved;
		auto result = w.summarize(4);
		// A real .32 publication tag is required for the optional fields.
		uwp_window_detail::totals::pack32(result, id, {1});
		w.automatic(result);
		assert((result[351] & 0x2800u) == 0x2800u && result[216] == 100);
		assert(result[388] == (1280u | (720u << 12) | 0x59000000u));
		assert(result[389] == (1024u | (576u << 12) | 0x64000000u));
		const auto body = uwp_diagnostics::encode_gameplay(std::string(32, 'f'), "1.4.0.38", result);
		assert(uwp_diagnostics::valid(body) && std::count(body.begin(), body.end(), ',') == 567);
	}
}

static void test_flash_probe()
{
	using probe = uwp_loading_probe::flash_probe;
	probe scan{};
	std::array<std::uint8_t, 12 * 8 * 4> image{};
	uwp_window_detail::totals t{};
	uwp_gameplay::counters counters{};
	unsigned ms = 100;
	const auto step = [&](unsigned cells, unsigned level, bool skip = false, unsigned epoch = 1)
	{
		image.fill(20);
		std::fill_n(image.begin(), cells * 4, level);
		ms += 33;
		counters.flash = scan.sample(epoch, ms, 12, 8, image, skip);
		t.count_extra({}, counters);
		return counters.flash;
	};
	assert(step(0, 0) == probe::none);
	assert(step(3, 200) == probe::none);
	assert(step(0, 0) == probe::checked);
	assert(step(0, 0) == probe::checked);
	assert(step(4, 60, true) == probe::checked);
	assert(step(0, 0) == probe::with_skip);
	assert(step(0, 0) == probe::checked);
	assert(step(96, 90) == probe::checked);
	assert(step(96, 30) == probe::reversal);
	assert(step(96, 60) == probe::checked);
	ms += 200;
	assert(step(96, 30) == probe::none);
	assert(step(96, 85) == probe::none);
	assert(step(96, 30, false, 2) == probe::none);
	assert(scan.sample(2, ms, UINT32_MAX, 0, image, false) == probe::none);
	assert(step(96, 85, false, 2) == probe::none);
	uwp_gameplay::row r{};
	r[523] = 3;
	t.write(r, {}, {});
	assert(uwp_window_detail::totals::has20(r[220]) && r[268] == 0xa0101008u);
}

static void test_picture_probe()
{
	using probe = uwp_loading_probe::picture_probe;
	probe p{};
	std::array<std::uint8_t, 24 * 14 * 4> image{};
	const auto sample = [&](unsigned ms) { return p.sample(1, ms, 24, 14, image); };
	assert(p.sample(1, 0, 23, 14, image) == probe::none);
	assert(p.sample(1, 0, 24, 13, image) == probe::none);
	assert(p.sample(1, 0, UINT32_MAX, UINT32_MAX, image) == probe::none);
	assert(sample(10) == probe::none);
	image.fill(12);
	assert(sample(1009) == probe::none);
	assert(p.sample(1, 1010, 24, 14, std::span(image).subspan(1)) == probe::none);
	assert(sample(1010) == probe::still);
	std::fill_n(image.begin(), 33 * 4, 25);
	assert(sample(2010) == probe::local);
	std::fill_n(image.begin(), 34 * 4, 64);
	assert(sample(3010) == probe::broad);
	for (unsigned i = 3; i < image.size(); i += 4) image[i] = 255;
	assert(sample(4010) == probe::still); // Ignore alpha.
	assert(sample(6510) == probe::still && sample(9011) == probe::none);
	assert(sample(10) == probe::none); // Clock reset.
	assert(p.sample(2, 1010, 24, 14, image) == probe::none);
	std::array<std::uint8_t, 48 * 14 * 4> large{};
	assert(p.sample(2, 2010, 48, 14, large) == probe::none);

	// A dark scene and a bright scene with the same changes must produce
	// identical reports, including every extended word.
	const auto report = [](std::uint8_t level)
	{
		probe scan{};
		std::array<std::uint8_t, 24 * 14 * 4> pixels{};
		pixels.fill(level);
		uwp_window_detail::totals detail{};
		uwp_gameplay::counters c{};
		for (unsigned i = 0; i < 4; ++i)
		{
			if (i == 2) pixels[1] += 48;
			if (i == 3) pixels.fill(level + 32);
			c.picture = scan.sample(7, i * 1000, 24, 14, pixels);
			detail.count_extra({}, c);
		}
		uwp_gameplay::row row{};
		row[523] = 3;
		detail.write(row, {}, {});
		assert((row[220] & uwp_window_detail::totals::extra_detail) && row[159] == 0xba010101u);
		return row;
	};
	assert(report(3) == report(169));
}

static void test_session_detail()
{
	using totals = uwp_window_detail::totals;
	using uwp_gameplay::row;
	using uwp_loading_probe::net_op;
	uwp_window_detail::discard_pending();
	auto& net = uwp_loading_probe::network;
	net.observe(net_op::connect, 30, 0);
	net.observe(net_op::receive, 230, 1025);
	net.observe(net_op::receive, 1, -1, true);
	net.observe(net_op::send, 1, 1024);
	net.observe(net_op::send, 4, -1);
	for (unsigned i = 0; i < 300; ++i) net.observe(net_op::wait, 70'000, 0);
	auto& a = uwp_protected_park::audio_detail;
	a.paced32 = 0x1234;
	a.gaps32 = 0x5678;
	a.tracks32[0] = 0x9a;
	a.tracks32[2] = 0xbc;
	a.causes32[0] = 0xde;
	a.causes32[3] = 0xf0;
	uwp_pad_activity::routes.note(uwp_pad_activity::route_stage::manual, 0);
	uwp_work::dispatch32.finish(2'000'000, true, false, false);
	uwp_work::dispatch32.finish(400'000, false, true, true);
	uwp_read_peak::flushes.drained = 5;
	totals t{};
	row r{};
	r[523] = 2;
	for (unsigned i = 0; i < totals::low32.size(); ++i)
	{
		r[totals::low32[i]] = 10 + i;
		r[totals::high32[i]] = 50 + i;
	}
	row upper = r;
	upper[191] = 0x12345678u; // physical ports must survive
	t.write(upper, {}, {});
	assert(upper[191] == 0x12345678u && upper[363] == 0xc0000001u);
	row snap = r;
	t.write(snap, {}, {});
	row sent = r;
	t.write(sent, {}, {}, true);
	assert(snap == sent && sent[311] == 0xc0000001u && sent[313] == (2000u | (400u << 16)));
	constexpr std::array<uwp_window_detail::word, 10> fields{0x4e320002u, 0x56781234u,
		0x00bc009au, 0xf00000deu, 0xc0000001u, 0x05010102u, 0x10002u, 0x400e6u, 0xffff001eu, 0x010101ffu};
	for (unsigned i = 0; i < fields.size(); ++i)
	{
		assert(sent[totals::high32[i]] == fields[i] && upper[totals::high32[i]] == fields[i]);
		assert(sent[totals::low32[i]] == (10 + i + ((50 + i) << 16)));
		row overflow = r;
		overflow[totals::high32[i]] = 65536;
		const auto original = overflow;
		totals::pack32(overflow, 2, {1});
		assert(overflow == original);
	}
	assert(!totals::any(net.snapshot(false)) && !totals::any(a.recovery32(false)));
	assert(!uwp_read_peak::flushes.drained && !uwp_pad_activity::routes.snapshot(false));
	assert(!totals::any(uwp_work::dispatch32.snapshot(false)));
}

static void test_load_audio_and_connect()
{
	using totals = uwp_window_detail::totals;
	using uwp_gameplay::row;
	auto& gpu = uwp_protected_park::overlay33;
	auto& audio = uwp_protected_park::audio_detail;
	auto& net = uwp_loading_probe::network;
	uwp_window_detail::discard_pending();
	totals t{};
	row r{};
	r[523] = 4;
	const auto initial = gpu.losses.load();
	gpu.commit(10, 1, 1, 0, 1, 0);
	gpu.publish(100, 99);
	gpu.commit(101, 1, 1, 0, 0, 1);
	gpu.commit(102, 1, 1, 0, 1, 0);
	gpu.commit(103, 0, 1, 0, 1, 0);
	gpu.commit(104, 1, 1, 1, 1, 0);
	gpu.commit(105, 1, 3, 0, 1, 2);
	gpu.commit(2'500'101, 1, 1, 0, 1, 0);
	gpu.publish(2'500'102, 98);
	gpu.commit(2'500'103, 1, 1, 0, 1, 0);
	audio.thin_waits = 3; audio.thin_returns = 1;
	auto copy = r;
	t.write(copy, {}, {});
	t.write(r, {}, {}, true);
	assert(copy == r);
	assert(r[351] == 0x4e320004u && r[400] == 0x10001 && r[411] == 0x10003 &&
		r[419] == 0x20002 && r[364] == 0x10003);
	assert(!totals::any(gpu.snapshot(false)) && !totals::any(audio.recovery33(false)));

	assert(gpu.losses == initial + 4);
	uwp_gameplay::window frames{};
	frames.data[523] = 4;
	uwp_gameplay::counters a{}, b{};
	a.rsx.time = 100;
	b.rsx.time = 33'100;
	b.rsx.idle = 330;
	b.whole_losses = 1;
	frames.sample_gpu(34'000, 0, a, b);
	a = b;
	b.rsx.time += 50'000;
	b.rsx.idle += 501;
	b.whole_losses += 3;
	frames.sample_gpu(50'000, 0, a, b);
	frames.sample_gpu(510'000, 0, b, b); // stale RSX interval
	r = {};
	r[523] = 4;
	frames.diagnostics.write(r, {}, {}, true);
	assert(r[351] == 0x4e320104 && r[412] == 0x10001 && r[438] == 0x30002 && r[374] == 0x10001);
	frames.diagnostics.delivery(2, 65535, false);
	assert(frames.diagnostics.cadence[0] == 0xffff0002);
	auto& recovery = uwp_shell_recovery::backend;
	recovery.discovery = 3;
	recovery.first_result = 0xfffffffdu;
	r = {};
	t.extended_game = 5;
	t.write(r, {}, {}, true);
	assert(r[351] == 0x4e320105 && r[412] == 3 && r[438] == 0xfffffffdu && !r[374]);
	recovery.reset();
	t.extended_game = 0;

	net.connected(99, -61, false);
	assert(!net.connection(false));
	net.connected(21'017, -60, true);
	net.connected(800, 0, false);
	for (unsigned i = 0; i < 7; ++i) uwp_recovery::pressure34.record(i < 3);
	audio.pressure_gaps = 9;
	audio.pressure_blocks = 37;
	r = {};
	r[523] = 2;
	r[407] = 900; r[412] = 5; r[432] = 80; r[438] = 2600;
	r[383] = 123; r[374] = 10; r[566] = 607; r[567] = 22;
	copy = r;
	t.write(copy, {}, {});
	t.write(r, {}, {}, true);
	assert(r == copy && !net.connection(false));
	assert(r[351] == 0x4e320102 && r[407] == (900u | (5u << 16)));
	assert(r[432] == (80u | (2600u << 16)) && r[383] == (123u | (10u << 16)));
	assert(r[412] == ((21'017u << 16) | 0xc03cu));
	assert(r[438] == (9u | (37u << 16)) && r[374] == (7u | (3u << 16)));
	assert(r[566] == 607 && r[567] == 22 && !uwp_recovery::pressure34.snapshot(false));
	r = {};
	r[523] = 3;
	uwp_pacing::flow34.partial = 81;
	uwp_pacing::flow34.boundary = 4;
	uwp_pacing::flow34.forced = 2;
	uwp_pacing::transition33.quiet = 3;
	uwp_pacing::transition33.matched = 2;
	t.write(r, {}, {}, true);
	assert(r[351] == 0x4e320103u && r[438] == 0x20003 && r[374] == 0x02040051);
	// A pre-existing queue wait and a fresh wait with a changing
	// stamp are excluded. The new, stationary semaphore is retained.
	uwp_stall_calls::sleep_observer sleepers;
	sleepers.baseline(4, 1000);
	for (unsigned id = 1; id <= 3; ++id) sleepers.running(id, 100);
	auto& q = uwp_stall_calls::quiet35;
	for (unsigned scan = 1; scan <= 3; ++scan)
	{
		sleepers.begin(4, 1000 + 2000 * scan, scan);
		sleepers.observe(1, 100, uwp_stall_calls::classify("sys_event_queue_receive"), true, false);
		sleepers.observe(2, 200, uwp_stall_calls::classify("sys_semaphore_wait"), true, false);
		sleepers.observe(3, 200 + scan, uwp_stall_calls::classify("sys_mutex_lock"), true, false);
		q.record(sleepers.read());
	}
	uwp_pacing::transition33.workers = 2;
	uwp_pacing::transition33.transfers = 500;
	r = {};
	r[523] = 3;
	r[407] = 63; r[412] = 7;
	copy = r;
	t.write(copy, {}, {});
	t.write(r, {}, {}, true);
	assert(r == copy && r[351] == 0x4e320303u && r[412] == 0xff021040u);
	assert(r[407] == (63u | (7u << 16)));
	assert(!q.mask && !q.samples && !uwp_pacing::transition33.workers && !uwp_pacing::transition33.transfers);
	net.connected(500, 0, true);
	q.samples = 20;
	r = {};
	r[523] = 3;
	t.write(r, {}, {}, true);
	assert(r[351] == 0x4e320103u && r[412] == ((500u << 16) | 0x8000u));
	assert(!q.samples);
	for (unsigned pos : {407u, 412u, 432u, 438u, 383u, 374u})
	{
		row over{};
		over[pos] = 65536;
		totals::pack32(over, 2, {3}, {1, 2, 3});
		assert(over[pos] == 65536 && over[351] == 0x4e320002 && over[353] == 3);
	}
	net.connected(100'000, INT32_MIN, true);
	assert(net.connection(true) == UINT32_MAX);
	uwp_window_detail::discard_pending();
}

static void test_title_reports()
{
	using totals = uwp_window_detail::totals;
	using uwp_gameplay::row;
	auto& audio = uwp_protected_park::audio_detail;
	const auto observe = [&]
	{
		uwp_pad_activity::note_link(uwp_pad_activity::link::list);
		uwp_pad_activity::note_link(uwp_pad_activity::link::p2);
		uwp_pad_activity::note_link(uwp_pad_activity::link::learned);
		uwp_pad_activity::note_link(uwp_pad_activity::link::accept);
		uwp_pad_activity::note_link(uwp_pad_activity::link::timeout);
		audio.batch(true, false);
		audio.batch(true, false);
		audio.batch(false, true);
		uwp_work::note_burst(false, false);
		uwp_work::note_burst(true, true);
		uwp_work::lbp3_claims.record(30'001, true);
		uwp_work::lbp3_claims.record(25'000, false);
	};
	uwp_window_detail::discard_pending();
	// Quiet window. No picker or audio counter requires a .19 extension,
	// but the LBP3 queue summary in .20 still needs it as a prerequisite.
	{
		totals t{};
		row r{};
		r[523] = 3;
		for (unsigned i = 0; i < 260; ++i) uwp_work::lbp3_claims.record(UINT32_MAX, true);
		t.write(r, {}, {}, true);
		assert((r[220] & totals::detail19) && totals::has20(r[220]) && r[266] == 0xbfffffffu);
		for (auto i : totals::pairs19) assert(r[i + 1] == 0);
	}
	for (unsigned game : {1u, 2u, 3u, 4u})
	{
		totals t{};
		row snap{}, sent{};
		snap[523] = sent[523] = game;
		uwp_read_peak::mutations.observe(10, 3010, 25'540'010, uwp_read_peak::mount::hdd0, uwp_read_peak::operation::write);
		t.write(snap, {}, {});
		t.write(sent, {}, {}, true);
		assert(snap == sent);
		assert(sent[280] == (game <= 2 ? 0xbf00030au : 0u));
		assert(sent[282] == (game <= 2 ? 25'540'000u : 0u));
		assert(!uwp_read_peak::mutations.snapshot(false)[0]);
	}
	for (unsigned game : {2u, 5u, 6u})
	{
		totals t{};
		row snap{}, sent{};
		if (game >= 5) t.extended_game = game;
		else snap[523] = sent[523] = game;
		uwp_pad_activity::checkpoint(uwp_pad_activity::stage::scanning);
		uwp_pad_activity::record(uwp_pad_activity::seek::unfamiliar);
		uwp_pad_activity::record(uwp_pad_activity::seek::dismissed);
		uwp_read_peak::flushes.shared = 10;
		uwp_read_peak::flushes.overlap = 291;
		uwp_read_peak::flushes.reacquired = 2;
		uwp_read_peak::mix_io.rejected(true, false);
		uwp_read_peak::mix_io.rejected(true, true);
		uwp_read_peak::mix_io.rejected(false, false);
		uwp_iso::stats.requests = 32;
		uwp_iso::stats.hits = 22;
		uwp_iso::stats.record_read(860689, true);
		t.write(snap, {}, {});
		t.write(sent, {}, {}, true);
		assert(snap == sent);
		assert(sent[111] == (game == 2 ? 0xbc000100u : 0u));
		assert(sent[266] == (game >= 5 ? 0xd0058020u : 0xbd004001u));
		assert(!uwp_pad_activity::search(false));
		assert(sent[274] == (game == 2 ? 0xbe02ff0au : 0u));
		assert(sent[276] == (game == 2 ? 0xf0004002u : 0u));
		assert(!uwp_read_peak::mix_io.snapshot(false));
		assert(!uwp_read_peak::flushes.snapshot(false));
		assert(sent[268] == (game >= 5 ? 0xe0158001u : 0u));
		assert(!uwp_pad_activity::rejoin(false) && !totals::any(uwp_iso::stats.snapshot(false)));
	}
	for (unsigned game = 1; game <= 6; ++game)
	for (bool legacy : {false, true})
	{
		totals t{};
		t.pictures = {300, 4, 1};
		t.comparisons = t.reversals = t.skipped_reversals = 5000;
		if (game >= 5) t.extended_game = game;
		row snap{}, sent{};
		snap[523] = sent[523] = game <= 4 ? game : 0;
		observe();
		uwp_pad_activity::record(uwp_pad_activity::seek::advanced);
		if (legacy)
		{
			audio.ring_returns = 7;
			audio.funded_waits = 8;
			audio.tagged_ends = 10;
			audio.burst_limits = 9;
		}
		t.write(snap, {}, {});
		t.write(sent, {}, {}, true);
		assert(snap == sent && (sent[220] & totals::detail19));
		assert(((sent[127] >> 4) & 15u) == game);
		assert(sent[109] == (legacy ? 7u : game <= 3 ? 0xb7a48001u : game == 4 ? 0xc7001002u : 0xb9010102u));
		assert(sent[266] == (legacy ? 8u : game == 3 ? 0xb0040102u : game <= 2 ? 0xbd000002u : 0u));
		assert(sent[268] == (legacy ? 10u : game == 3 ? 0xafffffffu : 0u));
		assert(sent[159] == (legacy ? 9u : game == 3 ? 0xba0104ffu : 0u));
		if (legacy || game == 3)
			assert(totals::has20(sent[220]) && (sent[220] & totals::extra_detail));
		assert(!uwp_pad_activity::links(false) && !uwp_work::burst_snapshot(false));
		assert(!audio.recovery27(false) && !totals::any(uwp_work::lbp3_claims.snapshot(false)));
	}
	// Preserve original columns when neighboring measurements cannot be packed.
	for (unsigned blocked : {108u, 158u, 265u, 199u})
	{
		observe();
		totals t{};
		t.pictures = {1, 2, 3};
		row r{};
		r[523] = 3;
		r[blocked] = 65536;
		r[109] = 23;
		r[266] = 17;
		r[159] = 12;
		t.write(r, {}, {}, true);
		assert(r[blocked] == 65536);
		if (blocked == 108 || blocked == 199) assert(r[109] == 23 && !(r[220] & totals::detail19));
		if (blocked != 158) assert(r[266] == 17 && !totals::has20(r[220]));
		if (blocked == 158 || blocked == 199) assert(r[159] == 12 && !(r[220] & totals::extra_detail));
	}
	observe();
	uwp_window_detail::discard_pending();
	assert(!uwp_pad_activity::links(false) && !uwp_work::burst_snapshot(false));
	assert(!audio.recovery27(false) && !totals::any(uwp_work::lbp3_claims.snapshot(false)));
}

static void test_fight_report()
{
	using namespace uwp_fight_report;
	using uwp_gameplay::row;
	uwp_gameplay::counters prev{}, now{};
	timings t;
	t.add(1'000'000, 150, 0, 0, prev, now);
	auto& g = now.rsx.graphics;
	g.geometry_draws = 320;
	t.add(16'667, 90, 0, 0, prev, now);
	t.add(18'000, 600, 0, 0, prev, now);
	g.skipped_draws = 33;
	g.feedback_sent = g.feedback_armed = true;
	now.missing = 1;
	g.setup_us = 4800;
	g.vertex_us = 4000;
	now.rsx.detail.longest_read = 4200;
	now.loading.spu_active = 1;
	t.add(25'001, 3500, 4000, 999, prev, now);
	auto extra = t.collect({1}, {2}, {3});
	assert(extra[0] == pair(3, 2) && extra[1] == pair(1, 1) && extra[2] == pair(1, 0));
	assert(extra[3] == pair(0, 33) && extra[4] == 59'668 && extra[5] == 9667);
	assert(extra[6] == pair(1, 1) && extra[7] == pair(1, 1) && extra[8] == 1 && extra[9] == pair(0, 1));
	assert(extra[10] == 1 && extra[11] == pair(1, 1) && extra[12] == 4190 && extra[13] == 3500);
	assert(extra[14] == 25'001 && extra[15] == pair(1, 320) && extra[16] == 25'001);
	assert(extra[17] == 4800 && extra[18] == 0 && extra[19] == 4);
	assert(extra[20] == 1 && extra[28] == 2 && extra[36] == 3);
	assert(pair(UINT64_MAX, UINT32_MAX) == UINT32_MAX);

	for (unsigned game = 1; game <= 6; ++game)
	{
		row r{};
		r[351] = 0x4e320100 | game;
		for (unsigned i = 0; i < 128; ++i)
			if (i % 3) r[column(i)] = UINT32_MAX;
		r[220] = 123;
		const auto before = r;
		assert(attach(r, extra) == (game >= 5));
		if (game >= 5)
		{
			assert(r[351] == (before[351] | marker));
			assert(!attach(r, extra));
			unsigned n = 0;
			for (unsigned i = 0; i < 128; ++i)
			{
				if (!(r[216 + i / 32] & (1u << (i % 32)))) continue;
				assert(n < extra.size() && r[column(i)] == extra[n++]);
				r[column(i)] = 0;
			}
			assert(n == extra.size());
			std::fill_n(r.begin() + 216, 4, 0);
			r[351] &= ~marker;
		}
		assert(r == before);
		for (unsigned block = 0; block < 6; ++block)
		{
			auto occupied = before;
			if (block < 4) occupied[216 + block] = 1;
			if (block == 4) std::fill_n(occupied.begin() + 108, 108, 1);
			if (block == 5)
			{
				std::fill_n(occupied.begin(), 108, UINT32_MAX);
				std::fill(occupied.begin() + 352, occupied.end(), UINT32_MAX);
			}
			const auto copy = occupied;
			assert(!attach(occupied, extra) && occupied == copy);
		}
	}

	const auto original = uwp_diagnostics::game_code.exchange(6);
	uwp_window_detail::discard_pending();
	uwp_gameplay::window w{};
	w.data[26] = 720;
	uwp_gameplay::counters clean{};
	clean.rsx.graphics.geometry_draws = 320;
	for (unsigned i = 0; i < 300; ++i) w.add(20'000, 3500, 30, clean, clean);
	uwp_work::mk36.publish(400'000, 1'500'000);
	uwp_iso::stats.queued.store(4);
	auto a = w.summarize(4), b = a;
	w.automatic(a);
	assert(a[351] == 0x4e320406 && uwp_iso::stats.queued.load() == 4);
	assert(uwp_work::mk36_snapshot(false)[5] == 1500);
	w.automatic(b, true);
	assert(a == b && !uwp_iso::stats.queued.load() && !uwp_work::mk36_snapshot(false)[5]);
	const auto body = uwp_diagnostics::encode_gameplay(std::string(32, 'c'), "1.4.0.36", b);
	assert(uwp_diagnostics::valid(body) && std::count(body.begin(), body.end(), ',') == 567);
	uwp_diagnostics::game_code.store(original);
}

static void test_measurements_37()
{
	using namespace uwp_fight_report;
	uwp_floor::probe p{};
	std::vector<std::uint8_t> pixels(1280 * 720 * 4, 32);
	assert(!p.inspect(1, 100, 1281, 720, pixels).tested);
	assert(!p.inspect(1, 100, 1920, 1080, pixels).tested);
	auto a = p.inspect(1, 100, 1280, 720, pixels);
	assert(a.tested && !a.tiles);
	assert(!p.inspect(1, 599, 1280, 720, pixels).tested);
	for (unsigned y = 360; y < 600; ++y)
	for (unsigned x = 0; x < 1280; ++x)
		pixels[(y * 1280 + x) * 4 + 2] = 230;
	assert(!p.inspect(1, 600, 1280, 720, pixels).tiles);
	for (unsigned y = 360; y < 600; ++y)
	for (unsigned x = 0; x < 1280; ++x)
	{
		auto* px = pixels.data() + 4 * (y * 1280 + x);
		px[2] = 32;
		px[(x / 6) % 3] = 245;
	}
	const auto copy = pixels;
	assert(p.inspect(2, 610, 1280, 720, pixels).tiles == 130);
	assert(pixels == copy);
	// Separate bands of color with no individually multicolored tile.
	// Two hues are insufficient, as are three hues on different rows.
	std::fill(pixels.begin(), pixels.end(), 90);
	const auto band = [&](unsigned row, unsigned col, unsigned color)
	{
		for (unsigned i = 0; i < 6; ++i)
			pixels[4 * ((360 + row * 48) * 1280 + 16 + 48 * col + 6 * i) + color] = 176;
	};
	band(1, 3, 0);
	band(1, 6, 1);
	band(1, 10, 0);
	band(2, 14, 2);
	assert(!p.inspect(3, 700, 1280, 720, pixels).tiles);
	band(1, 16, 2);
	assert(p.inspect(3, 1200, 1280, 720, pixels).tiles == 4);
	pixels.assign(1920 * 1080 * 4, 0);
	assert(p.inspect(2, 1200, 1920, 1080, pixels).tested);

	const std::array<word, 4> uses{100, 80, 200, 120};
	for (unsigned title = 1; title <= 6; ++title)
	{
		uwp_gameplay::window w{};
		w.data[26] = 720;
		uwp_gameplay::counters f{};
		f.rsx.graphics.geometry_draws = 324;
		f.rsx.graphics.uniforms = uses;
		f.rsx.graphics.feedback_tail = true;
		f.rsx.graphics.skipped_draws = 1;
		f.colors = {1, 5};
		const auto saved = uwp_diagnostics::game_code.exchange(title);
		w.add(20'000, 1200, 30, {}, f);
		uwp_diagnostics::game_code.store(saved);
		auto row = w.summarize(4);
		row[351] = 0x4e320100 | title;
		if (title <= 4)
		{
			auto blocked = row;
			blocked[219] = 22;
			assert(!attach_uniforms(blocked, uses) && blocked[219] == 22);
			assert(attach_uniforms(row, uses));
			assert(std::equal(uses.begin(), uses.end(), row.begin() + 216));
			assert(row[351] == (0x4e320900u | title));
		}
		else
		{
			assert(w.followups == 1 && w.late_followups == 1 && w.tested == 1 && w.most_tiles == 5);
			assert(w.colorful == 1 && w.with_skips == 1 && w.uniforms == uses);
			const auto values = w.fight.collect({}, {}, {});
			auto busy = row;
			for (unsigned i = 0; i < 128; ++i) busy[column(i)] = i >= 40;
			assert(attach(busy, values, uses));
			assert(busy[351] == (0x4e320500u | title)); // fits .36 only
			assert(attach(row, values, uses, {5, 6, 7}));
			assert(row[351] == (0x4e320d00u | title));
			unsigned n = 0;
			for (unsigned i = 0; i < 128; ++i)
			{
				if (!(row[216 + i / 32] & (1u << (i % 32)))) continue;
				const auto expect = n < 40 ? values[n] : n < 44 ? uses[n - 40] : n - 39;
				assert(row[column(i)] == expect);
				++n;
			}
			assert(n == 47);
		}
		assert(uwp_diagnostics::valid(uwp_diagnostics::encode_gameplay(std::string(32, 'a'), "1.4.0.37", row)));
	}
}

static void test_transition_semaphores()
{
	using namespace uwp_transition_semaphore;
	using uwp_gameplay::row;
	auto& sem = trace;
	sem.begin(true);
	uwp_stall_calls::sleep_observer scans;
	scans.baseline(5, 1'000);
	for (word id = 1; id <= 3; ++id) scans.running(id, 100);
	sem.enter(1, 100, false);
	sem.enter(2, 202, true);
	sem.enter(3, 301, false);
	sem.note(2, observer::other);
	// Pre-existing idle threads and re-entered syscalls never arm.
	for (word i = 1; i <= 3; ++i)
	{
		scans.begin(5, 1'000 + 2'000 * i, i);
		for (word id = 1; id <= 3; ++id)
		{
			const word stamp = id == 1 ? 100 : id == 2 ? 202 : 300 + i;
			const auto fresh = scans.observe(id, stamp, 1u << 18, true, false);
			sem.sample(id, stamp, fresh, false);
		}
	}
	const auto initial = sem.snapshot(false);
	assert(initial[0] == 1 && initial[1] == 0x10129);
	// Stamp mismatch after a thread's reuse cannot claim stale metadata.
	sem.sample(2, 204, false, true);
	assert(sem.snapshot(true) == initial);
	// Follow the same sleep past the end of the quiet detector. A real
	// post chose this waiter, yet the shell still observed it parked.
	sem.note(2, observer::selected);
	sem.sample(2, 202, false, false);
	sem.note(2, observer::returned);
	sem.sample(2, 202, false, false);
	const auto after = sem.snapshot(true);
	assert(after[0] == 0x01000100 && after[1] == 0x01010169);
	sem.enter(2, 411, false);
	sem.sample(2, 411, true, true);
	sem.note(2, observer::expired);
	sem.sample(2, 411, false, true);
	const auto timed = sem.snapshot(true);
	assert(timed[0] == 0x10001 && timed[1] == 0x116);
	sem.enter(3, 0, false);
	sem.sample(3, 0, true, false);
	sem.enter(3, UINT64_MAX, false);
	sem.sample(3, UINT64_MAX, true, false);
	assert(sem.snapshot(true)[1] == 128);
	sem.enter(3, 504, true);
	sem.note(3, observer::selected);
	for (word i = 0; i < 300; ++i) sem.sample(3, 504, true, false);
	auto ready = sem.snapshot(false);
	assert(ready[0] == 257 && ready[1] == 0xff00ff49);
	row r{};
	r[523] = 3;
	r[351] = 0x4e320b03;
	r[412] = 0x9040;
	r[438] = 0xa1053;
	r[216] = 3456;
	auto v = r;
	assert(pack(v, ready));
	assert(v[351] == 0x4e321b03 && v[390] == ready[0] && v[391] == ready[1]);
	assert(v[412] == r[412] && v[438] == r[438] && v[216] == r[216]);
	assert(!pack(v, timed));
	for (word k : {351, 387, 390, 391, 523})
	{
		v = r;
		v[k] = 1;
		const auto before = v;
		assert(!pack(v, ready) && v == before);
	}
	v = r;
	std::fill_n(v.begin(), 340, UINT32_MAX);
	assert(!pack(v, ready));
	uwp_window_detail::discard_pending();
	assert(sem.snapshot(false) == report{});
	// Validate a later window with returns but no fresh observations.
	sem.enter(1, 722, true);
	sem.sample(1, 722, true, false);
	sem.snapshot(true);
	sem.note(1, observer::selected);
	sem.note(1, observer::returned);
	uwp_stall_calls::quiet35.samples = 9;
	uwp_stall_calls::quiet35.mask = 0x40;
	uwp_gameplay::window w{};
	w.uniforms = {500, 400, 300, 200};
	uwp_gameplay::counters f{};
	f.rsx.graphics.geometry_draws = 340;
	for (unsigned i = 0; i < 300; ++i) w.add(20'000, 1200, 30, f, f);
	auto live = w.summarize(4);
	live[523] = 3;
	live[26] = 720;
	live[356] = 45;
	live[357] = 63;
	auto checkpoint = live;
	w.automatic(checkpoint, false);
	w.automatic(live, true);
	assert(live == checkpoint && live[351] == 0x4e321b03u && live[412] == 0x9040);
	assert(live[216] == 500 && live[219] == 200 && live[356] == 45 && live[357] == 63);
	assert(live[390] == 0x01000100 && !live[391]);
	assert(sem.snapshot(false) == report{});
	assert(uwp_diagnostics::valid(uwp_diagnostics::encode_gameplay(std::string(32, 'a'), "1.4.0.38", live)));
	sem.begin(false);
	assert(!sem.enabled);
}

int main()
{
	test_transition_semaphores();
	test_measurements_37();
	test_fight_report();
	trophy_test();
	test_flash_probe();
	test_lbp_views();
	test_picture_probe();
	test_load_audio_and_connect();
	test_title_reports();
	test_session_detail();
	{
		using totals = uwp_window_detail::totals;
		using uwp_gameplay::row;
		for (auto base : {totals::tag, totals::timing_tag})
		for (unsigned type : {1, 2, 3})
		for (unsigned version : {18, 19, 20})
		{
			row original{};
			original[220] = base | totals::extra_flags | totals::stream_detail | totals::activity_detail | 511u;
			for (unsigned i : {104, 105, 114, 115}) original[i] = 65535 - (i - 104);
			totals::pack18(original, type, {1});
			if (version >= 19) totals::pack19(original, {1});
			if (version >= 20) totals::pack20(original, {1});
			for (unsigned i : {104, 105, 114, 115})
			{
				auto overflow = original;
				overflow[i] = 65536;
				auto test = overflow;
				totals::pack22(test, {1, 2});
				assert(test == overflow);
			}
			auto test = original;
			totals::pack22(test, {});
			assert(test == original);
			totals::pack22(test, {12, UINT32_MAX});
			if (type == 1) { assert(test == original); continue; }
			assert(!(test[220] & totals::legacy22) && test[105] == 12 && test[115] == UINT32_MAX);
			assert(totals::has20(test[220]) == (version == 20));
			totals::pack22(test, {3, 4});
			assert(test[105] == 12 && test[115] == UINT32_MAX);
			for (unsigned i : {104, 114})
			{
				test[i + 1] = test[i] >> 16;
				test[i] &= 65535;
			}
			test[220] |= totals::legacy22;
			assert(test == original);
		}
		totals t{};
		uwp_gameplay::counters c{};
		c.rsx.graphics.spaced_geometry = true;
		t.add(c, 50'000, 4500);
		t.add(c, 50'001, 1000);
		c.rsx.graphics.spaced_geometry = false;
		t.add(c, 60'000, 8000);
		row frame{};
		frame[523] = 4;
		t.write(frame, {}, {});
		assert(!(frame[220] & totals::legacy22) && frame[105] == 65538 && frame[115] == 5500);
		auto& trace = uwp_rsx::scanout.tiles;
		trace.begin(true);
		trace.aligned_singles = 7;
		trace.padded_singles = 9;
		trace.observe_single(345);
		row tile{};
		tile[523] = 3;
		t.write(tile, {}, {});
		assert(!(tile[220] & totals::legacy22) && tile[105] == (9u | 7u << 16) && tile[115] == 345);
		trace.begin(false);
	}
	{
		// Durations come from the same job, even if a faster job had a
		// longer driver call. Ignore private work and inconsistent clocks.
		using totals = uwp_window_detail::totals;
		using uwp_gameplay::row;
		auto& peak = uwp_work::publication;
		peak.observe(100, 0, 0, 1, 900);
		peak.observe(100, 99, 0, 1, 900);
		peak.observe(100, 800, 701, 1, 900);
		peak.observe(100, 800, 0, 1, 799);
		peak.observe(100, 800, 0, 1, std::uint64_t{UINT32_MAX} + 101);
		assert(!totals::any(peak.read(false)));
		peak.observe(100, 200, 50, 500, 750);
		peak.observe(100, 800, 600, 75, 900);
		peak.observe(100, 201, 35, 550, 760);
		for (unsigned edition : {5u, 6u})
		{
			totals t{};
			t.extended_game = edition;
			uwp_work::mk9_claims.record(2'700'000, true);
			uwp_work::mk9_claims.record(60'000, false);
			row snap{}, sent{};
			t.write(snap, {}, {});
			t.write(sent, {}, {}, true);
			assert(snap == sent && (sent[220] & totals::flags18) == totals::flags18);
			assert(sent[523] == 0 && ((sent[127] >> 4) & 15) == edition);
			assert(sent[175] == 800 && sent[177] == 100 && sent[179] == 600 && sent[181] == 75);
			assert((sent[220] & totals::detail19) && sent[133] == (2u | 1u << 16) && sent[137] == 2'700'000);
			assert(!totals::any(uwp_work::mk9_claims.snapshot(false)));
			assert(!totals::any(peak.read(false)));
			peak.observe(100, 800, 600, 75, 900);
		}
		uwp_window_detail::discard_pending();
		assert(!totals::any(peak.read(false)));
	}
	{
		using namespace uwp_pad_activity;
		using totals = uwp_window_detail::totals;
		totals t{};
		uwp_gameplay::row r{}, sent{};
		r[523] = sent[523] = 4;
		note(1, attached);
		note(1, polled);
		note(1, active);
		note(1, passed);
		note(0, missing);
		note(3, failed);
		note(4, captured);
		note(5, held);
		note(8, active);
		t.write(r, {}, {});
		t.write(sent, {}, {}, true);
		assert(r == sent && (r[220] & totals::detail19));
		assert(r[133] == 0x02020202 && r[137] == 0x20100801);
		assert(!totals::any(snapshot(false)));
		note(0, active);
		uwp_window_detail::discard_pending();
		assert(!totals::any(snapshot(false)));
	}
	{
		using totals = uwp_window_detail::totals;
		using uwp_gameplay::row;
		totals::measures20 samples{};
		for (unsigned j = 0; j < samples.size(); ++j) samples[j] = UINT32_MAX - j;
		for (auto base : {totals::tag, totals::timing_tag})
		for (unsigned type : {1, 2, 3})
		{
			row raw{};
			raw[220] = base | totals::extra_flags | totals::stream_detail | totals::activity_detail | 511u;
			totals::pack18(raw, type, {1});
			auto test = raw;
			totals::pack20(test, samples);
			assert(raw == test);
			totals::pack19(raw, {1});
			for (auto i : totals::pairs20)
			{
				raw[i] = i;
				raw[i + 1] = 65535;
			}
			for (auto i : totals::pairs20)
			for (auto j : {i, i + 1})
			{
				auto overflow = raw;
				overflow[j] = 65536;
				test = overflow;
				totals::pack20(test, samples);
				assert(test == overflow);
			}
			test = raw;
			totals::pack20(test, {});
			assert(test == raw && !totals::has20(raw[220]));
			totals::pack20(test, samples);
			const auto once = test;
			totals::pack20(test, {2});
			assert(once == test && totals::has20(test[220]));
			for (unsigned j = 0; j < samples.size(); ++j)
			{
				const auto i = totals::pairs20[j];
				assert(test[i + 1] == samples[j]);
				test[i + 1] = test[i] >> 16;
				test[i] &= 65535;
			}
			test[220] |= totals::legacy_bit;
			assert(test == raw);
		}
		totals t{};
		uwp_gameplay::counters c{};
		auto& g = c.rsx.graphics;
		g.streams19 = 1;
		g.triangles20 = 100000;
		g.glyphs20 = 7;
		t.add(c);
		uwp_cube_cache::streaming.upload(1, 3501, 6101);
		uwp_protected_park::audio_detail.funded_waits = 22;
		uwp_protected_park::audio_detail.funded_returns = 17;
		row peek{}, sent{};
		peek[523] = sent[523] = 4;
		t.write(peek, {}, {});
		t.write(sent, {}, {}, true);
		assert(sent == peek && totals::has20(sent[220]));
		assert(sent[266] == (22u | (17u << 16)) && sent[270] == 100000 && sent[272] == 7);
		assert(sent[311] == (3u | (2u << 16)) && sent[313] == (1u | (6u << 16)));
		assert(!totals::any(uwp_cube_cache::streaming.read(false)));
		assert(!totals::any(uwp_protected_park::audio_detail.recovery20(false)));
	}
	{
		using totals = uwp_window_detail::totals;
		using uwp_gameplay::row;
		totals::measures19 sample{};
		for (unsigned j = 0; j < sample.size(); ++j) sample[j] = UINT32_MAX - j;
		for (auto base : {totals::tag, totals::timing_tag})
		{
			row initial{};
			initial[220] = base | totals::extra_flags | totals::stream_detail | totals::activity_detail | 511u;
			for (auto i : totals::pairs19)
			{
				initial[i] = i;
				initial[i + 1] = 65535;
			}
			auto raw = initial;
			totals::pack19(raw, sample);
			assert(raw == initial);
			for (unsigned type : {1, 2, 3})
			{
				raw = initial;
				totals::pack18(raw, type, {1});
				for (auto i : totals::pairs19)
				{
					for (auto column : {i, i + 1})
					{
						auto overflow = raw;
						overflow[column] = 65536;
						auto copy = overflow;
						totals::pack19(copy, sample);
						assert(copy == overflow);
					}
				}
				auto packed = raw;
				totals::pack19(packed, {});
				assert(packed == raw);
				totals::pack19(packed, sample);
				const auto once = packed;
				totals::pack19(packed, {2});
				assert(once == packed && packed[220] == (raw[220] | totals::detail19));
				for (unsigned j = 0; j < sample.size(); ++j)
				{
					const auto i = totals::pairs19[j];
					assert(packed[i + 1] == sample[j]);
					packed[i + 1] = packed[i] >> 16;
					packed[i] &= 65535u;
				}
				packed[220] &= ~totals::detail19;
				assert(packed == raw);
			}
		}
		totals t{};
		uwp_gameplay::counters c{};
		auto& g = c.rsx.graphics;
		g.streams19 = 150000;
		g.uploads19 = 42;
		g.first_cap = 1664;
		g.first_retired = 23;
		t.add(c);
		g.first_cap = 1024;
		t.add(c);
		uwp_protected_park::audio_detail.ring_returns = 7;
		uwp_protected_park::audio_detail.lead_gaps = 2;
		row snap{}, sent{};
		snap[523] = sent[523] = 1;
		t.write(snap, {}, {});
		t.write(sent, {}, {}, true);
		assert(sent == snap && (sent[220] & totals::detail19));
		assert(sent[109] == 7 && sent[111] == 2u << 16 && sent[129] == 300000 && sent[131] == 84);
		assert(sent[133] == (1024u | (1664u << 16)) && sent[137] == 23);
		assert(!totals::any(uwp_protected_park::audio_detail.recovery19(false)));
	}
	{
		using namespace uwp_window_detail;
		totals t{};
		uwp_gameplay::counters c{};
		auto& g = c.rsx.graphics;
		g.pipeline_cap = 2688;
		g.postponed = 972;
		g.late_links = 397;
		g.prediction_jobs = 192;
		g.prediction_adoptions = 11;
		t.add(c);
		t.add(c);
		uwp_gameplay::row snap{}, sent{};
		snap[523] = sent[523] = 2;
		snap[132] = sent[132] = 3;
		snap[133] = sent[133] = 17;
		snap[136] = sent[136] = 28;
		snap[137] = sent[137] = 12;
		t.write(snap, {}, {});
		t.write(sent, {}, {}, true);
		assert(sent == snap && (sent[220] & totals::detail19) && (sent[220] & totals::type18) == (1u << 20));
		assert(sent[133] == (972u | (397u << 16)) && sent[137] == (192u | (11u << 16)));
		assert(sent[132] == (3u | (17u << 16)) && sent[136] == (28u | (12u << 16)));
		sent = {};
		sent[523] = 2;
		sent[133] = 65536;
		t.write(sent, {}, {});
		assert(!(sent[220] & totals::detail19) && sent[133] == 65536 && !sent[137]);
		g.first_cap = 1024;
		g.first_retired = 5;
		t.add(c);
		sent = {};
		sent[523] = 2;
		t.write(sent, {}, {});
		assert(sent[133] == (1024u | (1024u << 16)) && sent[137] == 5);
	}
	for (unsigned game : {1u, 2u, 3u, 4u})
	{
		using namespace uwp_pad_activity;
		uwp_window_detail::totals t{};
		uwp_gameplay::row snap{}, sent{};
		snap[523] = sent[523] = game;
		count(picker::numbered);
		count(picker::manual);
		count(picker::numbered);
		count(picker::fallback);
		mark(second);
		mark(no_id);
		t.write(snap, {}, {});
		t.write(sent, {}, {}, true);
		assert(sent == snap && !selection(false));
		if (game < 4)
		{
			assert(sent[220] & uwp_window_detail::totals::detail19);
			assert(sent[111] == 0xa5121012u);
		}
		else assert(!sent[111]);
		count(picker::manual);
		uwp_protected_park::audio_detail.lead_limits = 7;
		sent = {};
		sent[523] = game;
		t.write(sent, {}, {}, true);
		assert(sent[111] == 7 && !selection(false));
	}
	{
		using totals = uwp_window_detail::totals;
		using uwp_gameplay::row;
		totals::readings sample{};
		for (unsigned j = 0; j < sample.size(); ++j) sample[j] = UINT32_MAX - j;
		for (auto base : {totals::tag, totals::timing_tag})
		{
			row raw{};
			raw[220] = base | totals::activity_detail | totals::extra_flags | totals::stream_detail | 511u;
			for (auto i : totals::pairs18)
			{
				raw[i] = 65535;
				raw[i + 1] = i;
			}
			for (auto i : totals::pairs18)
			{
				for (auto column : {i, i + 1})
				{
					auto overflow = raw;
					overflow[column] = 65536;
					auto copy = overflow;
					totals::pack18(copy, 1, sample);
					assert(copy == overflow);
				}
			}
			for (unsigned type : {1, 2, 3})
			{
				auto packed = raw;
				totals::pack18(packed, type, {});
				assert(packed == raw);
				totals::pack18(packed, type, sample);
				const auto once = packed;
				totals::pack18(packed, 1, sample);
				assert(once == packed && ((packed[220] & totals::type18) >> 20) == type);
				for (unsigned j = 0; j < sample.size(); ++j)
				{
					const auto i = totals::pairs18[j];
					assert(packed[i+1] == sample[j]);
					packed[i+1] = packed[i] >> 16;
					packed[i] &= 65535u;
				}
				packed[220] &= ~totals::flags18;
				assert(packed == raw);
			}
		}
		namespace ch = uwp_error_classes;
		ch::counts labels;
		for (unsigned j = 0; j < 270; ++j) labels.record("sys_fs", "failed with CELL_ENOENT");
		labels.record("cellFs", "CELL_ENOSPC");
		labels.record("RSX", "pipeline");
		labels.record("VK", "VK_ERROR_OUT_OF_DEVICE_MEMORY");
		labels.record("RSX", "texture");
		labels.record("HLE");
		labels.record("FS");
		labels.record("abc");
		const auto fields = labels.detail18(false);
		assert(fields == labels.detail18(true) && !totals::any(labels.detail18(false)));
		assert(fields[0] == 270u << 8 && fields[1] == 0x100ff && fields[2] == 0x010101);
		assert(fields[3] == 0x1000000 && fields[4] == 0x1000001);
		uwp_manual_save::observe(uwp_manual_save::slot_event::auto_commit);
		totals t{};
		uwp_gameplay::counters c{};
		c.rsx.graphics.packed18 = 123456;
		c.rsx.graphics.fast18 = 234567;
		t.add(c);
		row snap{}, sent{};
		snap[523] = sent[523] = 4;
		t.write(snap, {}, {});
		t.write(sent, {}, {}, true);
		assert(sent == snap && (sent[220] & totals::detail18) && sent[123] == 1);
		assert(sent[127] == 64 && sent[171] == 123456 && sent[173] == 234567 && !uwp_manual_save::slots18(false));
	}
	{
		using totals = uwp_window_detail::totals;
		using uwp_gameplay::row;
		for (auto layout : {totals::tag, totals::timing_tag})
		{
			row raw{};
			raw[220] = layout | totals::activity_detail | totals::channels | totals::stream_detail;
			for (unsigned i = 156; i < 164; ++i) raw[i] = 65535 - (i - 156);
			auto packed = raw;
			totals::pack_extra(packed, 0, 0, totals::draw_path, {});
			assert(packed == raw);
			for (unsigned i = 156; i < 164; ++i)
			{
				auto overflow = raw;
				overflow[i] = 65536;
				packed = overflow;
				totals::pack_extra(packed, 42, 12, totals::draw_path, {3,4});
				assert(packed == overflow);
			}
			packed = raw;
			totals::pack_extra(packed, 42, 12, totals::draw_path, {3,4});
			const auto once = packed;
			totals::pack_extra(packed, 1, 2, totals::cache_path, {5,6});
			assert(once == packed && packed[157] == 42 && packed[159] == 12);
			assert(packed[161] == 3 && packed[163] == 4 && (packed[220] & totals::extra_detail));
			for (unsigned i = 156; i < 164; i += 2)
			{
				packed[i + 1] = packed[i] >> 16;
				packed[i] &= 65535;
			}
			packed[220] &= ~totals::extra_flags;
			assert(packed == raw);
		}
		uwp_gameplay::counters c{};
		auto& g = c.rsx.graphics;
		totals pipeline{}, draw{};
		g.dense17 = 1;
		g.reuse17 = 12345;
		draw.add(c);
		draw.add(c);
		g.pipeline_cap = 2304;
		pipeline.add(c);
		g.pipeline_cap = 512;
		g.pipeline_retired = 101;
		pipeline.add(c);
		uwp_manual_save::record(uwp_manual_save::event::requested);
		for (bool consume : {false, true})
		{
			row r{};
			pipeline.write(r, {}, {}, consume);
			assert((r[220] & totals::extra_flags) == (totals::extra_detail | totals::cache_path));
			assert(r[157] == 1 && r[161] == (512 | (2304u << 16)) && r[163] == 101);
		}
		row r{};
		draw.write(r, {}, {});
		assert(r[157] == 0 && r[161] == 2 && r[163] == 24690);
		auto& tile = uwp_rsx::scanout.tiles;
		tile.begin(true);
		tile.allocated = 17;
		tile.recycled = 19;
		tile.provision_us = 2030;
		tile.refresh_us = 7899;
		r = {};
		r[306] = uwp_rsx::tile_trace::active;
		draw.write(r, {}, {});
		assert((r[220] & totals::extra_flags) == (totals::extra_detail | totals::tile_path));
		assert(r[161] == (19 | 17u << 16) && r[163] == (2 | 7u << 16));
		tile.begin(false);
	}
	{
		using totals = uwp_window_detail::totals;
		using uwp_gameplay::row;
		row raw{};
		constexpr unsigned fields[] = {244,245,246,247,250,251,252,253};
		for (auto i : fields) raw[i] = 65535;
		auto test = raw;
		totals::pack_stream(test, 4, 3, {2,1});
		assert(test == raw);
		for (auto layout : {totals::tag, totals::timing_tag})
		{
			raw[220] = layout | totals::activity_detail | totals::channels;
			for (auto i : fields)
			{
				auto overflow = raw;
				++overflow[i];
				test = overflow;
				totals::pack_stream(test, 4, 3, {2,1});
				assert(test == overflow);
			}
			test = raw;
			totals::pack_stream(test, 0, 0, {});
			assert(test == raw);
			totals::pack_stream(test, 4, 3, {2,1});
			assert(test[220] == (raw[220] | totals::stream_detail));
			for (auto i : fields) if (!(i & 1u)) assert(test[i] == UINT32_MAX);
			const auto saved = test;
			totals::pack_stream(test, 8, 7, {6,5});
			assert(test == saved && test[245] == 4 && test[247] == 3 && test[251] == 2 && test[253] == 1);
		}
		auto& audio = uwp_protected_park::audio_detail;
		auto& tiles = uwp_rsx::scanout.tiles;
		tiles.begin(true);
		tiles.linear_loads = 5;
		tiles.other_loads = 6;
		tiles.upload_us = 7123;
		tiles.temporary_us = 8976;
		audio.group_probes = 300;
		audio.group_rescues = 9;
		audio.single_probes = 11;
		audio.single_rescues = 8;
		uwp_gameplay::counters c{};
		c.rsx.graphics.stream_leads = 2;
		c.rsx.graphics.stream_dense = 3;
		totals t{};
		t.add(c);
		t.add(c);
		for (bool consume : {false, true})
		{
			row r{};
			r[306] = uwp_rsx::tile_trace::active;
			r[250] = 7;
			r[251] = 9;
			t.write(r, {}, {}, consume);
			assert(r[220] & totals::stream_detail);
			assert(r[245] == 0x080b09ff && r[247] == (4 | 6u << 16));
			assert(r[250] == (7 | 9u << 16) && r[251] == (5 | 6u << 16) && r[253] == (7 | 8u << 16));
		}
		assert(!audio.recovery16(false));
		tiles.begin(false);
		uwp_window_detail::discard_pending();
	}
	{
		using uwp_gameplay::row;
		using totals = uwp_window_detail::totals;
		row raw{};
		constexpr unsigned fields[] = {233,234,235,239,240,241};
		for (auto i : fields) raw[i] = 65535;
		auto unchanged = raw;
		totals::pack_activity(unchanged, 1, {1,2});
		assert(unchanged == raw);
		for (auto layout : {totals::tag, totals::timing_tag})
		{
			raw[220] = layout | (7u << 28);
			for (auto i : fields)
			{
				auto overflow = raw;
				overflow[i]++;
				auto copy = overflow;
				totals::pack_activity(copy, 1, {1,2});
				assert(copy == overflow);
			}
			auto packed = raw;
			totals::pack_activity(packed, 0, {});
			assert(packed == raw);
			totals::pack_activity(packed, 17, {19,21});
			assert(packed[220] == (raw[220] | totals::activity_detail));
			assert(packed[233] == UINT32_MAX && packed[235] == UINT32_MAX && packed[240] == UINT32_MAX);
			assert(packed[234] == 17 && packed[239] == 19 && packed[241] == 21);
			auto copy = packed;
			totals::pack_activity(copy, 8, {9,10});
			assert(copy == packed);
		}
		uwp_window_detail::discard_pending();
		totals t{};
		uwp_gameplay::counters c{};
		c.rsx.graphics.layout_relocations = 70000;
		c.rsx.graphics.clean_bind_reuses = UINT32_MAX;
		t.add(c);
		t.add(c);
		auto& sound = uwp_protected_park::audio_detail;
		sound.steady_us = 110;
		sound.phrase_matches = 2;
		row peek{}, done{};
		for (auto r : {&peek, &done})
		{
			(*r)[233] = 5;
			(*r)[234] = 6;
			(*r)[235] = 7;
			(*r)[239] = 8;
			(*r)[240] = 9;
			(*r)[241] = 10;
			t.write(*r, {}, {}, r == &done);
			assert((*r)[220] & totals::activity_detail);
			assert((*r)[233] == (5u | 6u << 16) && (*r)[234] == (11u | 2u << 16));
			assert((*r)[235] == (7u | 8u << 16) && (*r)[239] == 140000);
			assert((*r)[240] == (9u | 10u << 16) && (*r)[241] == UINT32_MAX);
		}
		assert(!sound.recovery15(false));
		auto& tiles = uwp_rsx::scanout.tiles;
		tiles.begin(true);
		tiles.partial_loads = 3;
		tiles.full_loads = 11;
		tiles.saved_bytes = 7u << 20;
		tiles.aliases = 8;
		for (unsigned profile = 0; profile < 4; ++profile)
		{
			row report{};
			report[288] = profile;
			report[306] = uwp_rsx::tile_trace::active;
			t.write(report, {}, {});
			assert(report[239] == (profile ? 140000u : (3u | 11u << 16)));
			assert(report[241] == (profile ? UINT32_MAX : (7u | 8u << 16)));
		}
		tiles.begin(false);
		uwp_window_detail::discard_pending();
	}
	{
		namespace calls = uwp_stall_calls;
		using uwp_gameplay::row;
		using totals = uwp_window_detail::totals;
		calls::sleep_observer watch;
		constexpr auto wait = calls::classify("sys_semaphore_wait");
		constexpr auto poll = calls::classify("sys_net_bnet_poll");
		constexpr auto queue = calls::classify("sys_event_queue_receive");
		watch.baseline(2, 1000);
		watch.running(128, 100);
		watch.running(129, 201);
		watch.running(130, 300);
		for (unsigned n = 1; n <= 3; ++n)
		{
			watch.begin(2, 1000 + n * 1000, n);
			watch.observe(128, 102, wait, true, true); // newly blocked, first slot
			watch.observe(129, 201, poll, true, false); // pre-existing timed poll
			watch.observe(130, 300 + 2 * n, queue, true, false); // same call, restarted
			watch.observe(131, 401, wait, false, false); // signaled
			watch.observe(132, 0, queue, true, false); // no LV2 sample
			if (n < 3) assert(!watch.read().counts);
		}
		const auto gap = watch.read();
		assert(gap.recent_calls == wait);
		assert(gap.counts == (0x80000000u | 2 | 1u << 6 | 1u << 12 | 1u << 18 | 19u << 24));
		watch.begin(2, 5000, 4);
		watch.observe(256, 102, wait, true, true); // recycled slot
		assert(watch.read().counts == 0x80000000u);
		watch.begin(2, 6000, 5);
		watch.observe(129, 201, poll, true, false); // missed sample
		assert(watch.read().counts == 0x80000000u);
		for (auto epoch : {2u,3u})
		{
			watch.baseline(2, 1);
			watch.running(128, 100);
			for (unsigned n = 1; n <= 3; ++n)
			{
				watch.begin(epoch, (epoch == 2 ? 5000 : 0) + 1000 * n, n);
				watch.observe(128, 102, wait, true, true);
			}
			assert(!watch.read().recent_calls); // stale or different boot
		}
		calls::gaps.reset();
		calls::gaps.observe(wait | poll | queue, true, 56'052, gap);
		calls::gaps.observe(queue, true, 1000);
		auto& sound = uwp_protected_park::audio_detail;
		sound.event_covered = 123;
		sound.softened = 70000;
		totals t{};
		row a{}, b{};
		t.write(a, {}, {});
		t.write(b, {}, {}, true);
		assert(a == b && (a[220] & totals::audio_edges) && (a[220] & totals::sleep_detail));
		assert(a[371] == 0xffff007bu && a[372] == wait && a[373] == gap.counts);
		assert(a[214] == 56'052 && a[213] == (wait | poll | queue));
		assert(!sound.recovery14(false));
		uwp_gameplay::counters c{};
		c.rsx.graphics.layout_checks = 11;
		c.rsx.graphics.layout_reuses = 7;
		t.add(c);
		t.add(c);
		row fresh{};
		t.write(fresh, {}, {});
		assert((fresh[220] & totals::vertex_layout) && !(fresh[220] & totals::sleep_detail));
		assert(fresh[372] == 22 && fresh[373] == 14 && !fresh[371]);
		row busy{};
		busy[372] = 10; // preserve original audio fields
		t.write(busy, {}, {});
		assert(!(busy[220] & (totals::extended | totals::vertex_layout)) && busy[372] == 10);
		t.cube_paths = {1,2,3,4};
		row cubes{};
		t.write(cubes, {}, {});
		assert(!(cubes[220] & totals::vertex_layout) && cubes[372] == 131073 && cubes[373] == 262147);
		sound.event_covered = 5;
		uwp_window_detail::discard_pending();
		assert(!sound.recovery14(false));
		calls::gaps.reset();
	}
	{
		using uwp_gameplay::row;
		using uwp_window_detail::totals;
		row full{};
		full[220] = totals::timing_tag;
		const std::array<unsigned, 9> fields{1,2,3,4,5,6,7,8,UINT32_MAX};
		for (unsigned i = 365; i <= 373; ++i)
		{
			auto busy = full;
			busy[i] = 1;
			const auto original = busy;
			totals::extend(busy, fields);
			assert(busy == original);
		}
		totals::extend(full, fields);
		assert(full[220] == (totals::timing_tag | totals::extended));
		assert(std::equal(fields.begin(), fields.end(), full.begin() + 365));

		uwp_gameplay::collector c;
		c.begin();
		const auto id = uwp_trophy::stats.begin(123);
		uwp_trophy::stats.advance(id, uwp_trophy::phase::install, 150);
		uwp_trophy::stats.verified(id, {uwp_trophy::result::current, 113}, 188);
		uwp_trophy::stats.advance(id, uwp_trophy::phase::done, 188);
		uwp_read_peak::waits queue{100, 4100, 14000};
		uwp_read_peak::stats.observe(100, 15000, 32100, 16384, 16384, uwp_read_peak::mount::hdd1, 0, false, &queue);
		auto& audio = uwp_protected_park::audio_detail;
		audio.limited(true);
		audio.wrapped.store(3);
		audio.refund_us.store(200);
		auto& recv = uwp_queue_trace::receiver_peak;
		auto key = recv.begin(7, 100);
		recv.observe(recv.snapshot(), 200);
		recv.end(key);
		totals t{};
		row peek{}, end{}, next{};
		t.write(peek, {}, {});
		t.write(end, {}, {}, true);
		assert(peek == end && end[220] == (totals::timing_tag | totals::extended | totals::flags18));
		assert(end[121] == (17u | 1u << 16));
		assert(end[365] == 38 && end[366] == ((38u << 16) | (113u << 4) | 1u));
		assert(end[236] == 9900 && (end[238] & 128) && end[367] == ((17u << 16) | 4));
		assert(end[368] == ((100u << 14) | 1u));
		assert(end[369] == 65537 && end[370] == ((20u << 16) | 3));
		t.write(next, {}, {}, true);
		assert(next[365] == 38 && !next[367] && !next[368] && !next[369] && !next[370]);
		c.begin();
	}
	{
		using uwp_window_detail::totals;
		using uwp_gameplay::row;
		// All nine pairs must survive unsigned packing without losing a bit.
		const uwp_window_detail::timing timing{{1,2}, {3,4}, {5,6}, {7,8,UINT32_MAX}};
		constexpr unsigned low[]  = {202,204,221,223,225,227,229,231,237};
		constexpr unsigned high[] = {203,205,222,224,226,228,236,232,238};
		row before{};
		before[220] = totals::tag | 0x1ffu;
		for (unsigned i = 0; i < 9; ++i)
		{
			before[low[i]] = 65535 - i;
			before[high[i]] = 65527 + i;
		}
		auto r = before;
		totals::pack_timing(r, timing);
		assert(r[220] == (totals::timing_tag | 0x1ffu));
		assert(r[203] == 1 && r[205] == 2 && r[222] == 3 && r[224] == 4 && r[226] == 5 && r[228] == 6);
		assert(r[232] == 7 && r[236] == 8 && r[238] == UINT32_MAX);
		for (unsigned i = 0; i < 9; ++i)
		{
			assert((r[low[i]] & 65535u) == before[low[i]] && (r[low[i]] >> 16) == before[high[i]]);
			for (auto field : {low[i],high[i]})
			{
				auto overflow = before;
				overflow[field] = 65536;
				auto original = overflow;
				totals::pack_timing(overflow, timing);
				assert(overflow == original);
			}
		}
		// A checkpoint should match the final sample. A launch measurement
		// survives a window but never a new game. Busy upper ports win.
		uwp_gameplay::collector c;
		c.begin();
		const auto id = uwp_trophy::stats.begin(1);
		uwp_trophy::stats.advance(id, uwp_trophy::phase::install, 20);
		uwp_trophy::stats.advance(id, uwp_trophy::phase::done, 40);
		const auto record = []{
			uwp_read_peak::stats.observe(100, 300, 50'100, 4096, 4096, uwp_read_peak::mount::bdvd, 0, false);
			uwp_protected_park::stats.record(uwp_protected_park::path::preventive, 25'000, 30'000);
		};
		record();
		totals t{};
		row peek{}, end{}, next{};
		t.write(peek, {}, {});
		t.write(end, {}, {}, true);
		assert(end == peek && end[220] == totals::timing_tag);
		assert(end[203] == 65537 && end[205] == ((2500u << 16) | 0x8000 | 300));
		assert(end[222] == 20 && (end[224] & 65535u) == 19);
		assert(end[232] == 50'000 && end[236] == 200 && end[238] == (4096u << 8 | 1));
		t.write(next, {}, {}, true);
		assert(next[222] == 20 && !next[203] && !next[232]);
		uwp_shader_exit::stats.publish({1025, 16000, 1, 0}, 144);
		uwp_gameplay::counters counters{};
		auto& graphics = counters.rsx.graphics;
		graphics.host_upload_bytes = 3u << 20;
		graphics.texture_bind_us = 923;
		graphics.query_lead = graphics.entry_lead = true;
		t.add(counters);
		row shutdown{};
		uwp_teardown::sample state{};
		state.phase = uwp_teardown::done;
		t.write(shutdown, state, {}, true);
		assert(shutdown[220] == (totals::timing_tag | totals::exiting));
		assert(shutdown[222] == 0x100002 && shutdown[224] == 0x81000090);
		assert(shutdown[226] == 923 && shutdown[228] == ((1u << 10) | (1u << 20)));
		t = {};
		c.begin();
		assert(uwp_shader_exit::stats.read()[1] == 0);
		record();
		row busy{};
		busy[190] = 17;
		t.write(busy, {}, {}, true);
		assert(busy[190] == 17 && !busy[220] && !busy[232]);
		next = {};
		t.write(next, {}, {});
		assert(next[220] == totals::tag);
	}
	{
		namespace probe = uwp_loading_probe;
		probe::begin(100);
		probe::instant next{};
		assert(probe::due(300100,next) && !probe::due(302099,next) && probe::due(302100,next));
		uwp_guest_progress::sample w{};
		w.ppu_sync = w.ppu_wait = w.spu_wait = w.ppu_file = 1;
		w.motion = uwp_guest_progress::ppu_changed;
		probe::publish(w);
		probe::busy();
		assert((probe::take_detail() == probe::detail{1,1,0,0,0,0,0,1,1,1,1,0,0,0,1,0}));
		assert((probe::take() == probe::sample{1,1,0}));
		for (unsigned i = 0; i < 1300; ++i) probe::publish(w);
		assert((probe::take() == probe::sample{1023,1023,0}));
		assert((probe::take_detail() == probe::detail{15,15,0,0,0,0,0,15,15,0,15,0,0,0,15,0}));
	}
	{
		namespace quit = uwp_quit_progress;
		namespace obj = uwp_teardown;
		quit::clear();
		quit::mark(quit::device_idle, 0, 10);
		quit::mark(quit::workers, 4, 25);
		quit::worker worker{3};
		worker.set(quit::compiling);
		auto status = quit::read(51);
		assert(status.since_ms == 26 && status.peak_ms == 15);
		assert(status.position == (quit::workers | (4u << 8) | (quit::compiling << 16)));
		{
			obj::scope watch;
			auto* active = obj::scope::claim(7);
			assert(active && !obj::scope::claim(4));
			active->mark(obj::destroying, 3, "named_thread<cell_audio_thread>");
			const auto o = obj::read();
			assert(o.family == 1 && o.total == 7 && o.ordinal == 3);
			uwp_diagnostics::site_sample sites{};
			sites[16] = 9 << 4;
			sites[32] = 2;
			quit::annotate(sites, o, status);
			assert(sites[23] == quit::incident_tag && sites[25] == o.type && sites[32] == 2 && sites[35] == status.position);
			const auto body = uwp_diagnostics::encode(uwp_diagnostics::event::interrupted, std::string(32, 'a'),
				"1.4.0.9", 0, 0, uwp_diagnostics::detector{}, &sites);
			assert(uwp_diagnostics::valid(body));
			uwp_diagnostics::site_sample draw{};
			draw[26] = 1;
			quit::annotate(draw, o, status);
			assert(!draw[23] && draw[26] == 1);
			active->mark(obj::storage);
		}
		assert(obj::read().phase == obj::done);
		quit::mark(quit::complete, 0, 125);
		status = quit::read(300);
		assert(status.peak_ms == 100 && (status.peak_position >> 8) == 4 && !status.since_ms);
		uwp_gameplay::counters c{};
		c.rsx.graphics.queries = {2,1,0,2034,124,1};
		c.rsx.graphics.sky = {3,2,1,2};
		c.source_detail = {800,12,9,0};
		c.mixer_detail = {401,5,0,8};
		c.guest_detail[1] = 2;
		c.guest_detail[4] = 178;
		uwp_window_detail::totals t{};
		t.add(c);
		t.add(c);
		uwp_gameplay::row row{};
		row[189] = 13;
		t.write(row, obj::read(), status);
		assert(row[220] == (t.tag | t.cubes | t.exiting) && row[189] == 13 && row[190] == 1024 && row[191] == 255 && row[194] == 6);
		assert(row[198] == 1600 && row[205] == 16 && row[209] == 4068 && row[219] == 100);
		row = {};
		row[219] = 4;
		const auto original = row;
		t.write(row, obj::read(), status);
		assert(row == original);
		quit::clear();
		assert(obj::read().phase == obj::idle && !quit::read().position);
	}
	{
		using namespace uwp_queue_trace;
		// Retain only state and duration. A scan that crossed a drain or
		// queue replacement cannot attribute a wait to a later consumer.
		receiver_observer probe;
		const auto first = probe.begin(0x12345678, UINT32_MAX - 9);
		auto s = probe.snapshot();
		assert(s.id() == 0x12345678);
		s.match(true, true, false, false, false, false, uwp_stall_calls::classify("sceNpTrophyRegisterContext"));
		probe.observe(s, UINT32_MAX - 10);
		assert(!probe.read(false));
		probe.observe(s, 10);
		const word expected = (20u << 14) | (12u << 8) | 15u;
		assert(probe.read(false) == expected);
		const auto second = probe.begin(0x11223344, 100);
		probe.end(first);
		assert(probe.snapshot().id() == 0x11223344);
		probe.observe(s, 300);
		probe.observe(probe.snapshot(), 103);
		assert(probe.read(true) == expected && !probe.read(false));
		probe.observe(probe.snapshot(), 120);
		assert(probe.read(true) == ((20u << 14) | 1u));
		probe.end(second);
		probe.begin(0, 1);
		probe.observe(probe.snapshot(), 500'000);
		assert(probe.read(true) == (0x3ffffu << 14));
	}
	{
		using namespace uwp_queue_trace;
		// A receive before the waiting thread has parked is still a wake.
		// MIX receives and forced discards never count as VBlank receives.
		pending q;
		const auto ticket = blank_space.ticket();
		{
			const source_scope mark{source::mix};
			q.full([]{ return 1u; });
			q.removed([]{ return 2u; });
		}
		assert(ticket == blank_space.ticket());
		{
			const source_scope mark{source::vblank};
			q.full([]{ return 10u; });
			q.removed([]{ return 20u; }, 123);
			wait_for_blank(ticket);
			q.full([]{ return 50u; });
			assert(receiver_peak.snapshot().id() == 123);
			const auto before = blank_space.ticket();
			std::thread receiver([&]{ q.discard(); });
			blank_space.wait(before);
			receiver.join();
			assert(before != blank_space.ticket());
			assert(!receiver_peak.snapshot().ticket);
		}
		const auto events = take();
		assert(events[0] == 2 && events[1] == 1 && events[2] == 10);
		wait_for_blank(blank_space.ticket()); // Timeout permits revalidation on shutdown.
		assert(notified == 1 && expired == 1);
	}
	{
		namespace calls = uwp_stall_calls;
		static_assert(calls::classify("_sys_fs_read") == 4);
		static_assert(calls::classify("cellSaveDataAutoSave2") == 256);
		static_assert(calls::classify("sceNpTrophyRegisterContext") == 2048);
		static_assert(calls::classify("sys_fs_disk_free") != calls::classify("sys_fs_fcntl"));
		static_assert(calls::classify("sys_net_bnet_select") != calls::classify("sceNpInit"));
		uwp_spu::startup_report boot{};
		boot.miss_profile = 44;
		boot.overflow = 129;
		boot.backend_ms = 706;
		uwp_spu::publish_startup_report(uwp_spu::startup_generation(), boot);
		calls::gaps.observe(3, true, 1'000);
		calls::gaps.observe(5, false, 2'001);
		calls::gaps.observe(8, true, 1'002);
		uwp_window_detail::totals t{};
		t.count_polling({UINT32_MAX,2,5,1}, {1,5,9,6});
		uwp_gameplay::row row{};
		t.write(row, {}, {});
		assert(row[220] == (t.tag | t.stalled | t.boot_in_query) && row[206] == 44 && row[207] == 129 && row[208] == 706);
		assert(row[212] == 7 && row[213] == 1 && row[214] == 2001 && row[215] == 65537);
		assert(row[216] == 2 && row[217] == 3 && row[218] == 4 && row[219] == 5);
		uwp_gameplay::counters c{};
		c.rsx.graphics.queries = {1,0,1,2,8,1};
		c.rsx.graphics.query_cost = {4,3,8,144};
		t.add(c);
		c.rsx.graphics.query_cost = {3,2,6,183};
		t.add(c);
		row = {};
		t.write(row, {}, {}, true);
		assert(row[220] == (t.tag | t.stalled) && row[206] == 2 && row[208] == 2 && row[214] == 2001);
		assert(row[194] == 7 && row[195] == 5 && row[196] == 8 && row[197] == 144);
		row = {};
		t.sky = {5,3,0x1000000,1};
		t.cube_checks = {500,1};
		t.write(row, {}, {});
		assert(row[220] == (t.tag | t.cubes) && row[195] == 0xff000003 && row[196] == 0x1ffffff);
		assert(row[212] == 44 && row[213] == 129 && row[214] == 706 && !row[215]);
		uwp_spu::reset_startup_report();
		uwp_spu::checkpoint(uwp_spu::boot_step::dispatch, 1495, 5973);
		row = {};
		t.write(row, {}, {});
		assert(row[212] == 0x53500002u && row[213] == 1495 && row[214] == 5973);
		uwp_spu::reset_startup_report();
	}
	{
		using errors = uwp_error_classes::counts;
		static_assert(errors::classify_network("cellHttp", "error 0x80710a06.") == (errors::http_ssl | errors::handshake));
		static_assert(errors::classify_network("cellHttp", "error 0x80710a060") == errors::http_ssl);
		static_assert(errors::classify_network("cellSsl", "CELL_HTTPS_ERROR_HANDSHAKE_MORE") == errors::http_ssl);
		static_assert(errors::classify_network("sys_net", "0x80710a06") == errors::transport);
		static_assert(!errors::classify_network("TTY", "0x80710a06"));
		uwp_error_classes::errors.record("sys_net");
		uwp_error_classes::errors.record("cellHttp", "failed (CELL_HTTPS_ERROR_HANDSHAKE)");
		uwp_window_detail::totals t{};
		uwp_gameplay::row a{}, b{};
		t.write(a, {}, {});
		t.write(b, {}, {}, true);
		assert(a == b && (b[220] & 0x70000000u) == 0x70000000u && !uwp_error_classes::errors.evidence(false));
	}
	{
		namespace ch = uwp_error_classes;
		static_assert(ch::category("sys_rsx") == ch::graphics && ch::category("sceNpTrophy") == ch::trophy);
		static_assert(ch::category("unknown") == ch::other);
		static_assert(ch::counts::impact_family("SPU", "test") == ch::spu);
		static_assert(ch::counts::impact_family("cellPad", "unsupported") == 24);
		static_assert(ch::counts::impact_family("LLVM", "unsupported") == 25);
		static_assert(ch::counts::impact_family("cellExample", "Unimplemented") == 28);
		static_assert(ch::counts::impact_family("unknown", "TODO") == 30);
		static_assert(ch::counts::impact_family("unknown", "unsupported") == 21);
		static_assert(ch::counts::impact_family("", "") == 16);
		ch::errors.record("RSX");
		ch::errors.record("cellFs");
		ch::errors.record("sys_fs");
		uwp_window_detail::totals t{};
		t.source = {3, 4, 6, 9};
		uwp_gameplay::row row{};
		t.write(row, {}, {});
		assert((row[220] & ~t.flags18) == (t.tag | t.channels) && row[198] == 0x40003 && row[199] == 0x90006);
		assert(row[200] == 0x10012 && row[201] == 0x204);
		t.source[1] = 65536;
		row = {};
		t.write(row, {}, {}, true);
		assert((row[220] & ~t.flags18) == t.tag && row[199] == 65536 && !ch::errors.read(false)[0]);
	}
	{
		namespace calls = uwp_stall_calls;
		static_assert(calls::classify("_sys_net_bnet_poll") == 0x20002000);
		static_assert(calls::classify("sys_net_bnet_recvfrom") == 0x40002000);
		static_assert(calls::classify("sys_net_bnet_sendto") == 0x80002000);
		static_assert(calls::classify("sys_net_bnet_connect") == 0x10002000);
		static_assert(calls::classify("sceNpManagerInit") == 0x1000);
		calls::gaps.reset();
		calls::gaps.observe(0x20002000, true, 4'012);
		calls::gaps.observe(0x20006000, false, 80'001);
		uwp_window_detail::totals t{};
		uwp_gameplay::row row{};
		t.write(row, {}, {}, true);
		assert(row[212] == 0x20006000 && row[213] == 0x20002000 && row[214] == 80'001);
		for (unsigned i = 1; i < 7; ++i)
		{
			row = {};
			t.write(row, {}, {}, true);
			assert(!(row[220] & t.stalled));
		}
		for (const bool consume : {false, true})
		{
			row = {};
			t.write(row, {}, {}, consume);
			assert(row[220] == (t.tag | t.stalled | t.prior_stall | t.boot_in_query));
			assert(row[214] == 80'001);
		}
		calls::gaps.reset();
		bool repeated = true;
		assert(!calls::gaps.read(false, &repeated).age_ms && !repeated);
	}
	{
		uwp_gameplay::counters a{}, b{};
		uwp_gameplay::row row{};
		uwp_window_detail::totals t{};
		uwp_spu::startup_report boot{};
		boot.ir_cost = 0x10002;
		boot.object_cost = 0x80000003;
		uwp_spu::publish_startup_report(uwp_spu::startup_generation(), boot);
		t.write(row, {}, {});
		assert(row[220] == (t.tag | t.boot_cost) && row[209] == boot.ir_cost && row[210] == boot.object_cost);
		a.cube_cache = {UINT32_MAX, 9};
		b.cube_cache = {1, 10};
		a.polling_extra = {UINT32_MAX, 5, 7, 10};
		b.polling_extra = {1, 6, 12, 11};
		t.count_extra(a, b);
		t.polling = {8,5,20,80};
		auto& g = b.rsx.graphics;
		g.sky = {9, 0, 0, 87};
		namespace clips = uwp_viewport_timing;
		clips::count(g.sky_detail, false, false, false, 0.f, 10.f);
		clips::count(g.sky_detail, false, true, false, 1.f, 1.f);
		clips::count(g.sky_detail, false, true, false, 1.f, 0.f);
		clips::count(g.sky_detail, false, true, true, 0.f, .9f);
		clips::count(g.sky_detail, true, false, false, 0.f, 10.f);
		clips::count(g.sky_detail, false, false, false, 0.f, 1.f);
		t.add(b);
		row = {};
		t.write(row, {}, {});
		assert(row[220] == (t.tag | t.cubes | t.graphics_detail | t.poll_detail));
		assert(row[206] == 2 && row[207] == 1 && row[208] == 1 && row[209] == 2 && row[210] == 1 && row[211] == 1);
		assert(row[216] == 0x20008 && row[217] == 0x10005 && row[218] == 0x50014 && row[219] == 0x10050);
		t.polling[1] = 65536;
		t.queries[0] = 51;
		row = {};
		t.write(row, {}, {});
		assert(row[220] == (t.tag | t.cubes) && row[217] == 65536 && row[206] == 51);
		t = {};
		g.cube_paths = {5, 2, 17, 70'000};
		t.add(b);
		row = {};
		t.write(row, {}, {});
		assert((row[220] & t.extended) && row[372] == ((2u << 16) | 5) && row[373] == 0xffff0011);
		uwp_spu::reset_startup_report();
	}
	{
		uwp_window_detail::totals t{};
		uwp_gameplay::counters sample{};
		auto& g = sample.rsx.graphics;
		g.queries = {30,2,3,17,99,26};
		g.query_cost = {22,3,71,0x80000006};
		g.query_tail = {0x80000323,123};
		t.add(sample);
		g.query_cost[2] = 50;
		g.query_tail = {100,99};
		t.add(sample);
		uwp_gameplay::row row{};
		t.write(row, {}, {});
		assert(row[220] == (t.tag | t.graphics_detail) && row[196] == 71 && row[197] == 0x80000006);
		assert(row[206] == 0x4003c && row[207] == 0x80000323 && row[208] == 0x340006 && row[211] == 123);
		assert(row[209] == 34 && row[210] == 198);
		row = {};
		t.queries[0] = 65536;
		t.write(row, {}, {});
		assert(row[220] == t.tag && row[206] == 65536 && row[207] == 4 && row[211] == 52);
	}
	{
		uwp_writer_timing::tracker writer;
		using uwp_writer_timing::take;
		using readings = uwp_writer_timing::sample;
		take();
		// A missing start alone does not interrupt audio. A later gap
		// in both voices counts once, even across a sampling boundary.
		writer.commit(1, 3, 3, 3, 0, 0, 0, false, false, false);
		writer.commit(2, 3, 0, 0, 3, 0, 0, false, false, false);
		writer.delayed = true;
		writer.commit(25'000, 3, 0, 3, 0, 1, 1'000, false, false, true);
		assert((take() == readings{1,1,1,1,0,0,1,0,0,0}));
		for (unsigned i = 1; i < 8; ++i)
			writer.commit(25'000 + i * 5'333, 3, 0, 3, 0, 0, 0, true, i < 3, false);
		writer.commit(67'666, 3, 0, 0, 3, 0, 0, false, false, false);
		assert((take() == readings{0,0,0,0,7,2,0,0,1,66'666}));
		// A silent supplied slot on the original port ends its gap
		// even when another port produces sound on the next index.
		writer.commit(80'000, 3, 0, 1, 2, 1, 70'000, false, true, false);
		writer.commit(85'000, 3, 0, 0, 2, 0, 0, false, false, false);
		writer.commit(90'000, 3, 0, 0, 3, 0, 0, false, false, false);
		assert((take() == readings{1,0,0,0,0,1,1,0,0,0}));
		writer.commit(120'000, 3, 0, 1, 2, 1, 96'000, false, false, false);
		writer.commit(125'000, 3, 0, 0, 1, 0, 0, false, false, false);
		assert((take() == readings{1,0,0,0,0,0,1,1,0,29'000}));
		writer.commit(130'000, 1, 0, 1, 0, 1, 128'000, false, false, false);
		writer.commit(140'000, 1, 1, 0, 1, 0, 0, false, false, false);
		assert((take() == readings{1,1,0,0,0,0,1,0,0,0}));
		writer.reset();
		writer.commit(141'000, 1, 0, 1, 0, 0, 0, false, false, false);
		assert(take() == readings{});
	}
	{
		using namespace uwp_device_timing;
		std::array<std::atomic<bool>, 4> slots{};
		voice<4> v;
		v.sent(100, 112, 480, 48000);
		v.sending(0, 500);
		v.started(&slots[0], slots, 1200);
		v.started(&slots[0], slots, 3500);
		v.sent(12100, 12128, 240, 48000);
		v.sent(19101, 19120, 220, 44100);
		v.sending(2, 19120);
		v.failed(2);
		v.started(&slots[2], slots, 1000000);
		assert((take() == sample{3,1,12000,28,700,1}));
		assert(take() == sample{});
		v.sending(0, 50'000);
		v.reset();
		v.started(&slots[0], slots, 15'000'000);
		v.sent(1010000, 1010005, 480, 48000);
		assert((take() == sample{1,0,0,5,0,0}));
	}
	{
		using namespace uwp_gameplay;
		namespace obs = uwp_audio_observations;
		collector c;
		c.begin(42, 1000);
		counters v{};
		v.rsx.graphics.scale = 100;
		v.writer_detail[0] = 99; // discard the pre-session baseline
		c.frame(0, 0, 0, v, 720);
		v.writer_detail = {1,1,0,1,1,1,1,0,0,0};
		v.device_detail = {8,1,12010,50,2000,0};
		v.requested = 80'000;
		v.sound[uwp_continuity::device_quiet_us] = 80'000;
		v.empty = 8;
		v.events = {1,1,75'000,1,1,70'000};
		v.rsx.detail.semaphore = 20'000;
		v.rsx.detail.longest_read = 21'000;
		v.pipelines = 2;
		v.loading.now = 1080;
		c.frame(80'000, 0, 0, v, 720);
		v.writer_detail = {0,0,0,0,0,0,0,0,1,67'000};
		v.device_detail = {4,0,10'000,90,1600,0};
		v.events = {};
		v.rsx.detail.longest_read = 0;
		v.requested += 40'000;
		v.nonquiet_us += 40'000;
		v.mixed = 7;
		v.primary_sound = 7;
		v.loading.now = 1120;
		c.frame(40'000, 0, 0, v, 720);
		const auto checkpoint = c.checkpoint(nullptr, true).value();
		assert(c.checkpoint(nullptr, true).value() == checkpoint);
		assert(checkpoint[220] == uwp_window_detail::totals::tag && checkpoint[221] == 1 && checkpoint[229] == 1 && checkpoint[230] == 67'000);
		assert(checkpoint[231] == 12 && checkpoint[232] == 1 && checkpoint[233] == 12010 && checkpoint[234] == 90 && checkpoint[235] == 2000);
		assert(checkpoint[237] == 2 && checkpoint[238] == 1 && checkpoint[239] == 120 && checkpoint[240] == 80 && checkpoint[241] == 120);
		const auto flags = obs::mix_wait | obs::vblank_wait | obs::audible_lost | obs::sync | obs::graphics | obs::read_slow;
		assert(checkpoint[242] == 80 && (checkpoint[243] & flags) == flags);
		assert(uwp_diagnostics::valid(uwp_diagnostics::encode_gameplay(std::string(32, 'a'), "1.4.0.9", checkpoint)));
		c.boundary(true);
		obs::timeline t{};
		assert(c.take(nullptr, &t).value() == checkpoint && !c.take());
		assert(t.with_sync == 1 && t.with_io == 1 && t.with_gfx == 1);
		assert((t.last[1].flags & obs::returned) && t.last[1].previous_us == 80'000);
		assert(t.last[1].gap_returns == 1 && t.last[1].peak_return_us == 67'000);

		// Preserve the manual five-second bins on both checkpoints and completion.
		c.begin();
		c.start_test();
		v = {};
		c.frame(0, 0, 0, v, 720);
		for (unsigned i = 1; i <= 600; ++i)
		{
			++v.empty;
			c.frame(50'000, 0, 0, v, 720);
			if (i == 100) assert(c.checkpoint().value()[220] == 100);
		}
		const auto trial = c.take().value();
		assert(trial[29] == 5 && trial[220] == 100 && trial[240] == 100);
	}
	{
		using namespace uwp_gameplay;
		namespace obs = uwp_audio_observations;
		counters prev{}, now{};
		obs::timeline t{};
		now.sound[uwp_continuity::device_quiet_us] = 120'000;
		now.requested = 120'000;
		t.add(120'000, 120'000, prev, now);
		assert(t.count == 0 && !t.first_output_ms);
		prev = now;
		now.primary_sound = 20;
		now.mixed = 20;
		now.requested += 110'000;
		now.sound[uwp_continuity::device_quiet_us] += 110'000;
		t.add(230'000, 110'000, prev, now);
		assert(t.count == 0); // normal startup reserve can still be silent
		prev = now;
		now.primary_sound += 75;
		now.mixed += 75;
		now.requested += 400'000;
		now.sound[uwp_continuity::device_quiet_us] += 400'000;
		t.add(630'000, 400'000, prev, now);
		assert(t.first.flags & obs::output_quiet);
		prev = now;
		now.mixed += 25;
		t.add(755'000, 125'000, prev, now);
		assert(t.last[1].flags & obs::output_idle);
		prev = now;
		now.requested += 30'000;
		now.nonquiet_us += 30'000;
		t.add(785'000, 30'000, prev, now);
		prev = now;
		now.primary_sound += 20;
		now.requested += 100'000;
		now.sound[uwp_continuity::device_quiet_us] += 100'000;
		t.add(885'000, 100'000, prev, now);
		assert(t.count == 3 && (t.last[2].flags & obs::output_quiet));
		// Two frame reads straddling one silent callback must not
		// fabricate a nonquiet onset. A real signal survives wrap.
		obs::timeline split{};
		counters a0{}, a1{};
		a0.nonquiet_us = a1.nonquiet_us = UINT32_MAX - 900;
		a1.sound[uwp_continuity::device_quiet_us] += 10'000;
		split.add(10'000, 10'000, a0, a1);
		a0 = a1;
		a1.requested += 10'000;
		split.add(20'000, 10'000, a0, a1);
		assert(!split.first_output_ms && split.first_submit_ms == 20);
		a0 = a1;
		a1.nonquiet_us += 1'000;
		split.add(30'000, 10'000, a0, a1);
		assert(split.first_output_ms == 30);
		t = {};
		for (unsigned i = 1; i <= 17; ++i)
		{
			prev = now;
			++now.empty;
			if (i == 3) now.missing += 2400;
			t.add(i * 400, 400, prev, now);
		}
		std::array<unsigned,8> frames{};
		unsigned seen = 0;
		t.visit([&](const obs::incident& e) { assert(seen < frames.size()); frames[seen++] = e.frame; });
		assert((frames == std::array<unsigned,8>{1,3,12,13,14,15,16,17}));
		auto a = obs::gap_sample::read(), b = a;
		b.requests += 21;
		b.demand += 210'000;
		b.full += 37;
		b.inserted += 40;
		const auto d = b.since(a);
		assert(d.requests == 21 && d.demand == 210'000 && d.full == 37 && d.inserted == 40 && !d.missing);
	}
	{
		using namespace uwp_gameplay;
		uwp_queue_trace::pending q{};
		{
			const uwp_queue_trace::source_scope source{uwp_queue_trace::source::mix};
			q.full([]{ return 3u; });
			q.full([]{ return 7u; });
		}
		q.removed([]{ return 17u; });
		uwp_guest_progress::sample waits{};
		uwp_loading_probe::observe(waits, "sceNpTrophyRegisterContext");
		uwp_loading_probe::observe(waits, "sys_fs_read");
		uwp_loading_probe::publish(waits);
		counters a{}, b{};
		b.events = uwp_queue_trace::take();
		b.loading_waits = uwp_loading_probe::take();
		assert((b.events == uwp_queue_trace::sample{0,0,0,1,1,14}));
		assert((b.loading_waits == uwp_loading_probe::sample{1,1,0}));
		b.rsx.graphics.blit_us = 42;
		b.audio_health = {4,5,6,7,8,9,10,11,12};
		window w{};
		w.measure_progress(a, b);
		row r{};
		r[288] = 17; r[300] = 200;
		w.report_progress(r);
		assert(r[300] == 200 && r[310] == 1 && r[313] == 4 && r[315] == 6);
		r = {}; r[288] = 6; r[307] = 500;
		w.report_progress(r);
		assert(r[307] == 500 && r[294] == 14 && r[296] == 1 && r[300] == 5 && r[305] == 10);
		r = {};
		w.report_progress(r);
		assert(r[305] == 42 && r[298] == 4 && r[307] == 5 && r[314] == 12);
		r = {}; r[288] = 3;
		const auto prior = r;
		w.report_progress(r);
		assert(r == prior);
	}
	{
		using namespace uwp_gameplay;
		window probe{};
		counters start{}, mid{}, end{};
		start.rsx.time = 1000;
		mid.rsx.time = 317750;
		mid.rsx.graphics.texture_us = 178000;
		mid.rsx.graphics.host_upload_bytes = 7372800;
		mid.rsx.graphics.geometry_draws = 1100;
		mid.mixed = 59;
		end.rsx.time = 330000;
		end.rsx.graphics.geometry_draws = 7328;
		end.rsx.graphics.early_dense = 1;
		end.rsx.graphics.stream_splits = 1;
		end.mixed = mid.mixed;
		probe.add(316600, 168, 502, start, mid);
		probe.add(600000, 586000, 900, mid, end);
		const auto& r = probe.data;
		assert(r[402] == 316750 && r[405] == 178000 && r[407] == 1100 && r[409] == 7372800);
		assert(r[324] == 7328 && r[63] == 586000 && r[416] == 1 && r[417] == 1);
		assert(r[423] == 1 && r[426] == 1 && r[430] == 1 && r[431] == 1);
	}
	{
		using namespace uwp_gameplay;
		window probe{};
		counters values{};
		auto& g = values.rsx.graphics;
		g.geometry_draws = 128;
		g.fan_ranges = 9;
		g.indexed_single = 13;
		g.expanded_fans = 2;
		g.quad_draws = 7;
		g.reused_index = 5;
		g.pipeline_skips = 11;
		g.pipeline_binds = 17;
		g.ranges_peak = 117;
		for (unsigned i = 0; i < g.primitives.size(); ++i) g.primitives[i] = i + 1;
		values.pipelines = 3;
		probe.add(85'000, 0, 0, {}, values);
		g.ranges_peak = 37;
		probe.add(20'000, 0, 0, values, values);
		const auto& d = probe.data;
		assert(d[500] == 18 && d[503] == 26 && d[504] == 4 && d[505] == 14 && d[506] == 10);
		assert(d[507] == 22 && d[508] == 34 && d[509] == 117);
		for (unsigned i = 0; i < g.primitives.size(); ++i) assert(d[513 + i] == 2 * (i + 1));
		assert(!d[510] && !d[511] && !d[512]);
		// No guest geometry, including a skipped draw. Include the
		// 50 ms boundary in the frame count only. A reset of the
		// completion counter cannot masquerade as a new completion.
		g = {};
		g.skipped_draws = 1;
		probe.add(50'000, 0, 0, {}, values);
		probe.add(50'001, 0, 0, {}, values);
		probe.add(60'000, 0, 0, values, values);
		probe.add(70'000, 0, 0, values, {});
		assert(d[510] == 4 && d[511] == 30'001 && d[512] == 1 && d[28] == 2);
		probe.data[26] = 720;
		const auto body = uwp_diagnostics::encode_gameplay(std::string(32, 'a'), "1.4.0.5", probe.summarize(4));
		assert(uwp_diagnostics::valid(body) && std::count(body.begin(), body.end(), ',') == 567);
		g.indexed_single = g.primitives.back() = UINT32_MAX;
		probe.add(10'000, 0, 0, values, values);
		assert(d[503] == UINT32_MAX && d[522] == UINT32_MAX);
	}
	{
		using namespace uwp_gameplay;
		window probe{};
		counters values{};
		auto& g = values.rsx.graphics;
		constexpr word large = 3u << 20;
		g.geometry_draws = 4096;
		g.host_upload_bytes = large;
		g.setup_us = 2300;
		g.vertex_us = 2100;
		g.texture_us = 29000;
		g.draw_us = 9500;
		g.skipped_draws = 12;
		g.joined_strips = 44;
		g.strip_cuts = 120;
		g.cut_strips = 14;
		g.host_restart_draws = 3;
		g.primitives[5] = 44;
		g.descriptor_changes = 204;
		g.postponed = 8;
		g.late_links = 4;
		values.loading.gfx_queue = 3;
		probe.add(60'000, 500, 0, {}, values);
		// Uploads take precedence over both dense geometry and empty flips.
		g = {};
		g.host_upload_bytes = large;
		g.skipped_draws = 1;
		g.postponed = 6;
		g.late_links = 5;
		values.pipelines = 1;
		probe.add(50'001, 300, 0, {}, values);
		g = {};
		g.host_upload_bytes = large - 1;
		g.geometry_draws = 4096;
		g.joined_strips = 1;
		g.primitives[5] = 1;
		g.descriptor_changes = 230;
		probe.add(50'000, 2700, 0, values, values);
		g = {};
		g.geometry_draws = 4095;
		g.skipped_draws = 3;
		probe.add(49'000, 2300, 0, values, values);
		// Empty flips with unrelated waits and with pipeline completions.
		probe.add(59'000, 20, 0, values, {});
		g = {};
		probe.add(25'000, 30, 0, {}, values);
		const auto& d = probe.data;
		assert(d[524] == 45 && d[525] == 120 && d[526] == 14 && d[527] == 3);
		assert(d[528] == 2 && d[529] == 110'001 && d[530] == 2300 && d[531] == 2100);
		assert(d[532] == 29000 && d[533] == 9500 && d[534] == 800 && d[535] == 2);
		assert(d[536] == 1 && d[537] == 50'000 && d[542] == 2700 && !d[543]);
		assert(d[544] == 1 && d[545] == 49'000 && d[550] == 2300 && d[551] == 1);
		assert(d[552] == 2 && d[553] == 84'000 && d[558] == 50 && !d[559]);
		assert(d[560] == 2 && d[561] == 10'001 && d[562] == 2 && d[563] == 2);
		assert(d[564] == 1 && d[565] == 434 && d[566] == 8 && d[567] == 5);
		assert(d[1] == 6 && d[259] == 3 && d[64] == 5850 && d[510] == 3);
		probe.data[26] = 720;
		const auto valid = [](const row& r)
		{
			return uwp_diagnostics::valid(uwp_diagnostics::encode_gameplay(std::string(32, 'c'), "1.4.0.5", r));
		};
		const auto saved = probe.summarize(4);
		assert(valid(saved));
		for (const auto& [key, value] : {std::pair{524, 13}, {525, 13}, {528, 3}, {534, 801}, {535, 1},
			{560, 4}, {561, 19'002}, {562, 3}, {563, 0}, {563, 4}, {564, 9002}})
		{
			auto invalid = saved;
			invalid[key] = value;
			assert(!valid(invalid));
		}
		// Preserve partial totals at saturation, including 64-bit stage timers.
		g.host_upload_bytes = large;
		g.setup_us = UINT64_MAX;
		g.texture_us = UINT32_MAX;
		g.joined_strips = g.strip_cuts = g.descriptor_changes = UINT32_MAX;
		probe.add(75'000, 500, 0, values, values);
		assert(d[524] == UINT32_MAX && d[525] == UINT32_MAX && d[565] == UINT32_MAX);
		assert(d[530] == UINT32_MAX && d[532] == UINT32_MAX);
	}
	{
		using namespace uwp_guest_trace;
		recorder trace;
		trace.begin();
		start();
		const auto generation = current();
		us now = 100;
		{ span wait(spu_reservation, [&] { return now; }); now += 32'000; }
		record(ppu_event, generation, 2000);
		record(ppu_park, generation, 999);
		record(registration_full, generation, 0);
		const auto ticket = make_ticket(generation, 0xfffffff0ull);
		finish_ticket(event_delivery, ticket, 0x100000820ull);
		gate_observer gate;
		gate.observe(generation, 1000, true);
		gate.observe(generation, 2000, true);
		gate.observe(generation, 9000, false);
		trace.cpu.interval = 100'000;
		trace.cpu.ppu_valid = 1;
		trace.add(frame{});
		assert(trace.rows.size() == 1);
		assert(trace.totals[spu_reservation].peak == 32'000 && trace.totals[spu_reservation].severe == 1);
		assert(trace.totals[ppu_event].total == 2000 && !trace.totals[ppu_park].count);
		assert(trace.totals[registration_full].count == 1);
		assert(trace.totals[event_delivery].count == 1 && trace.totals[event_delivery].total == 2096);
		assert(trace.totals[scheduler_barrier].count == 1 && trace.totals[scheduler_barrier].total == 8000);
		assert(trace.rows[0].cpu.ppu_valid == 1);
		stop();
		record(ppu_event, generation, 3000);
		start();
		record(ppu_event, generation, 3000);
		trace.add(frame{});
		assert(trace.totals[ppu_event].total == 2000);
		const auto table = csv(trace.rows, false);
		writer_report writers;
		auto& f = trace.rows[0];
		writers.add(f);
		assert(!writers.frames);
		f.observed = 2;
		writers.add(f);
		f.writer = writer_site::make(5, 0x3fffc);
		assert(f.writer.worker() == 5 && f.writer.pc() == 0x3fffc);
		assert(!writer_site::make(0, 0x10a).value && !writer_site::make(0, 0x40000).value);
		assert(!writer_site::make(255, 0).value);
		assert(table == csv(trace.rows, false)); // writer identity remains local
		f.label_before = 29'500;
		f.duration = 50'000;
		writers.add(f);
		f.label_before = 40'500;
		f.duration = 50'001;
		writers.add(f);
		assert(writers.observed == 6 && writers.frames == 3 && writers.unknown == 1);
		const auto& primary = writers.sites[0];
		assert(primary.site.value == f.writer.value && primary.count == 2 && primary.total == 70'000);
		assert(primary.peak == 40'500 && primary.slow == 1);
		for (word i = 0; i < writers.sites.size(); ++i)
		{
			f.writer = writer_site::make(0, i * 4);
			writers.add(f);
		}
		assert(writers.overflow == 1);
		f.writer = primary.site;
		writers.add(f);
		assert(primary.count == 3 && writers.overflow == 1);
		const std::string id(32, 'a');
		const auto wire = uwp_trace_upload::encode(id, "0.1.35.58", table);
		assert(!wire.empty() && uwp_trace_upload::valid(wire));
		assert(uwp_trace_upload::encode("bad", "0.1.35.58", table).empty());
		assert(uwp_trace_upload::encode(id, "0.1.35.58/path", table).empty());
		assert(uwp_trace_upload::encode(id, "0.1.35.58", table + "user@example.com\n").empty());
		assert(uwp_trace_upload::encode(id, "0.1.35.58", table.substr(0, table.size() - 1)).empty());
		assert(uwp_trace_upload::encode(id, "0.1.35.58", csv({}, false)).empty());
		const auto first = table.find('\n');
		const auto second = table.find('\n', first + 1);
		assert(first != std::string::npos && second != std::string::npos);
		assert(std::count(table.begin(), table.begin() + first, ',') == 29 + stages * 4);
		assert(std::count(table.begin() + first, table.begin() + second, ',') == 29 + stages * 4);
		// An idle reset contributes only its visible tail. Other clock resets
		// cannot wrap, and the draw counters are already per submission.
		uwp_gameplay::submission prior{10'000, 8'000, 800, 900};
		prior.detail.fifo = 100;
		prior.detail.jump = 200;
		prior.graphics.skipped_draws = 99;
		auto next = prior;
		next.time += 42'001;
		next.idle = 502;
		next.wait += 303;
		next.submit += 104;
		next.detail.fifo += 805;
		next.detail.jump += 606;
		next.detail.longest_read = 2'707;
		next.detail.enabled = true;
		next.graphics.draws = 458;
		next.graphics.batches = 2;
		next.graphics.skipped_draws = 31;
		next.graphics.pipeline_requests = 7;
		next.graphics.spare_jobs = 3;
		const auto upload = csv(trace.rows, true);
		f.render = uwp_gameplay::render_interval(prior, next);
		const auto local = csv(trace.rows, true, csv_format::local);
		assert(csv(trace.rows, true) == upload);
		assert(!uwp_trace_upload::encode(id, "0.1.35.77", upload).empty());
		assert(uwp_trace_upload::encode(id, "0.1.35.77", local).empty());
		const auto header = local.find('\n');
		const auto row = local.find('\n', header + 1);
		assert(header != std::string::npos && row != std::string::npos);
		assert(std::count(local.begin(), local.begin() + header, ',') == 29 + stages * 4 + 13);
		assert(std::count(local.begin() + header, local.begin() + row, ',') == 29 + stages * 4 + 13);
		assert(local.substr(0, header).ends_with(",submit_gap_us,rsx_idle_us,gpu_wait_us,gpu_submit_us,fifo_us,jump_us,"
			"file_read_max_us,draws,batches,skipped_draws,pipeline_requests,spare_jobs,pacing_enabled"));
		assert(local.substr(0, row).ends_with(",42001,502,303,104,805,606,2707,458,2,31,7,3,1"));
		assert(local.ends_with(",0,0,0,0,0,0,0,0,0,0,0,0,0\n"));
		const auto initial = uwp_gameplay::render_interval({}, next);
		assert(!initial.submit_gap && !initial.idle && !initial.gpu_wait && !initial.gpu_submit &&
			!initial.fifo && !initial.jump && initial.draws == 458);
		next.idle = prior.idle + 17;
		next.wait = next.submit = next.detail.fifo = next.detail.jump = 0;
		const auto reset = uwp_gameplay::render_interval(prior, next);
		assert(reset.idle == 17 && !reset.gpu_wait && !reset.gpu_submit && !reset.fifo && !reset.jump);
		for (unsigned i = 0; i < recorder::capacity; ++i) trace.add(frame{});
		assert(trace.truncated && trace.rows.size() == recorder::capacity);
		stop();
	}

	{
		using namespace uwp_continuity;
		port_history stream;
		port_gaps gaps;
		stream.push(7, 0, 5, 0);
		gaps.resume(stream);
		// No sound on the third port inside the test yet. Never
		// count a quiet companion just because another port plays.
		for (int i = 0; i < 10; ++i) stream.push(7, 0, 1, 0);
		gaps.collect(stream);
		assert(!gaps.longest.length);
		stream.push(7, 0, 5, 0);
		for (int i = 0; i < 500; ++i)
		{
			if (i % 23 == 0) gaps.collect(stream);
			stream.push(7, i < 15 ? 4 : 0, 1, 0);
		}
		gaps.collect(stream);
		assert(gaps.longest.length == 500 && gaps.longest.port == 2);
		assert(gaps.longest.missing_blocks == 15 && !gaps.incomplete);
		stream.push(7, 4, 1, 4);
		stream.push(7, 0, 1, 0);
		gaps.collect(stream);
		assert(!gaps.live[2].length && gaps.longest.length == 500);
		stream.push(7, 0, 5, 0);
		stream.push(7, 4, 1, 0);
		stream.push(7, 7, 0, 0);
		gaps.collect(stream);
		assert(!gaps.live[2].length);
		for (unsigned i = 0; i <= stream.capacity; ++i) stream.push(7, 0, 5, 0);
		gaps.collect(stream);
		assert(gaps.incomplete);
	}
	{
		uwp_gameplay::window w;
		uwp_timing::meter m;
		uwp_gameplay::counters a{};
		m.start_test();
		m.frame(1, 0, 0, 0, 0, {}, 0, &a);
		for (unsigned j = 0; j < 600; j++)
		{
			auto b = a;
			b.empty += 1;
			b.partial += 2;
			b.media_ticks += 9;
			for (unsigned i = 0; i < b.dispatch.size(); ++i) b.dispatch[i] += i + 1;
			for (unsigned i = 0; i < b.sound.size(); ++i) b.sound[i] += i + 1;
			b.sound[uwp_continuity::device_peak_us] = 500u - (j % 500);
			w.add(50'000, 0, 0, a, b);
			m.frame(1 + (j + 1) * 50'000, 0, 0, 0, 0, {}, 0, &b);
			a = b;
		}
		auto r = w.summarize(5);
		assert(m.trial.empty == r[22] && m.trial.partial == r[23] && m.trial.media == r[140]);
		assert(m.trial.rescued_sound == r[160] && m.trial.quiet_us == r[167] && r[168] == 500);
		assert(r[219] == 600 * 64 && r[172] == 600 * 17);
		for (unsigned i = 0; i < a.dispatch.size(); ++i) assert(r[244 + i] == (i + 1) * 600);
		for (unsigned i = 220; i < 244; i += 4)
			assert(r[i] == 100 && r[i + 1] == 200 && r[i + 2] == 500 && r[i + 3] == 1200);
	}
	{
		uwp_gameplay::collector c;
		c.begin();
		uwp_gameplay::counters values{};
		c.frame(0, 0, 0, values, 720);
		assert(!c.checkpoint());
		for (unsigned i = 0; i < 160; ++i) c.frame(33'333, 0, 0, values, 720);
		const auto before = c.checkpoint();
		assert(before && (*before)[29] == 4 && (*before)[1] == 160);
		assert(c.checkpoint() == before && !c.take());
		for (unsigned i = 0; i < 800; ++i) c.frame(33'333, 0, 0, values, 720);
		const auto complete = c.take();
		assert(complete && (*complete)[29] == 1);
	}
	using namespace uwp_gameplay;
	{
		collector c;
		c.begin(42, 10'000);
		counters x{};
		x.loading.promotions = 500; // Initial process total, including a prior launch.
		c.frame(0, 0, 0, x, 720);
		x.rsx.graphics.skipped_draws = 20;
		x.rsx.graphics.pipeline_requests = 3;
		x.rsx.detail.longest_read = 25'000;
		x.loading.promotions += 2;
		x.loading.ready_us = 130'000;
		x.loading.hits = 115;
		x.loading.misses = 9;
		x.loading.scans = 7;
		x.loading.wakes = 3;
		x.loading.gfx_queue = 70;
		x.loading.spu_queue = 260;
		x.loading.recovered = 3;
		++x.interrupted;
		c.frame(1'000'000, 0, 0, x, 720);
		x.rsx.graphics.draws = 22;
		x.rsx.graphics.pipeline_requests = 0;
		x.rsx.detail.longest_read = 0;
		c.frame(45'000, 0, 0, x, 720);
		x.rsx.graphics.skipped_draws = 0;
		x.loading.ready_us = 0;
		x.loading.gfx_queue = 0;
		c.frame(40'000, 0, 0, x, 720);
		x.loading.now = 16'085;
		uwp_diagnostics::game_code = 4;
		for (int i = 0; i < 150; ++i) c.frame(33'333, 0, 0, x, 720);
		uwp_diagnostics::game_code = 0;
		auto snap = c.checkpoint();
		assert(snap && (*snap)[523] == 4);
		auto r = *snap;
		assert(r[256] == 42 && r[257] == 6085 && r[258] == 40 && r[259] == 2 && r[260] == 2);
		assert(r[261] == 85'000 && r[262] == 1 && r[263] == 3 && r[264] == 130'000 && r[265] == 2);
		assert(r[268] == 115 && r[269] == 9 && r[272] == 7 && r[273] == 3 && r[277] == 1);
		assert(r[278] == 3 && r[279] == 70 && r[280] == 260 && r[283] == 3 && r[284] == 1 && r[285] == 1);
		assert(r[286] == 1000 && r[287] == 1045);
		const auto encode = [&] { return uwp_diagnostics::encode_gameplay("0123456789abcdef0123456789abcdef", "0.1.35.90", r); };
		const auto body = encode();
		assert(uwp_diagnostics::valid(body) && body.size() < 4096);
		auto legacy = body;
		for (std::size_t i = 320; i < r.size(); ++i) legacy.resize(legacy.rfind(','));
		assert(uwp_diagnostics::valid(legacy));
		r[259] = r[258] + 1;
		assert(!uwp_diagnostics::valid(encode()));
		c.begin(54, 20'000);
		x.loading.now = 26'085;
		for (int i = 0; i < 160; ++i) c.frame(33'333, 0, 0, x, 720);
		auto next = c.checkpoint();
		assert(next && (*next)[256] == 54 && !(*next)[259] && !(*next)[265] && !(*next)[283] && !(*next)[523]);
	}
	for (const unsigned code : {5u, 6u})
	{
		uwp_gameplay::window game{};
		uwp_diagnostics::game_code = code;
		uwp_gameplay::counters before{}, a{}, b{};
		before.filtered_frames = UINT32_MAX;
		a.rsx.graphics.source_extent = 1280 | (720u << 16);
		a.rsx.graphics.observe_view(512, 288, 1000);
		a.rsx.graphics.observe_view(1024, 1024, 1000);
		assert(!a.rsx.graphics.smaller_draws && !a.rsx.graphics.full_draws);
		a.rsx.graphics.observe_view(1024, 576, 63);
		a.rsx.graphics.observe_view(1280, 720, 1);
		a.clarity = true;
		game.add(33'333, 0, 0, before, a);
		b.rsx.graphics.source_extent = 1024 | (576u << 16);
		b.rsx.graphics.observe_view(1280, 720, 1200);
		b.original = true;
		game.add(33'333, 0, 0, a, b);
		uwp_diagnostics::game_code = 4; // delayed serialization after a game switch
		auto r = game.summarize(4);
		r[26] = 720;
		game.automatic(r);
		assert(!r[523] && (r[220] & uwp_window_detail::totals::detail18) && ((r[127] >> 4) & 15) == code);
		assert(!(r[220] & uwp_window_detail::totals::legacy22));
		assert(r[105] == b.rsx.graphics.source_extent && r[115] == 0xc0010001u);
		assert((r[220] & uwp_window_detail::totals::detail19) && r[111] == 0xd0004001u);
		assert(uwp_diagnostics::valid(uwp_diagnostics::encode_gameplay(std::string(32, 'a'), "1.4.0.26", r)));
		assert(uwp_diagnostics::valid(uwp_diagnostics::encode_gameplay(std::string(32, 'a'), "1.4.0.22", r)));
		uwp_diagnostics::game_code = 0;
	}
	static_assert(uwp_output::choose(true, false).height == 720);
	{
		using namespace uwp_output;
		for (unsigned game = 0; game <= 7; ++game)
		for (unsigned mask = 0; mask < 8; ++mask)
			assert(apply_clarity(game, mask & 1, mask & 2, mask & 4) == (mask == 3 && (game == 5 || game == 6)));
#if defined(__x86_64__) || defined(_M_X64)
		constexpr unsigned stride = 1280 * 4;
		std::vector<std::uint8_t> pixels(stride * 720);
		for (unsigned i = 0; i < pixels.size(); ++i)
			pixels[i] = static_cast<std::uint8_t>((i * 1337u + (i >> 13)) ^ (i >> 7));
		const auto source = pixels;
		assert(!clarity_720(std::span(pixels).first(pixels.size() - 1)));
		assert(source == pixels);
		assert(clarity_720(pixels));
#if defined(__GNUC__) || defined(__clang__)
		if (__builtin_cpu_supports("avx2"))
		{
			auto wide = source;
			assert(!clarity_720(std::span(wide).subspan(1), true));
			assert(clarity_720(wide, true) && wide == pixels);
		}
#endif
		unsigned changed = 0;
		for (unsigned i = 0; i < pixels.size(); ++i)
		{
			const int c = source[i];
			int expected = c;
			if (i % 4 != 3 && i >= stride && i < pixels.size() - stride && i % stride >= 4 && i % stride < stride - 4)
			{
				const int l = source[i-4], r = source[i+4], u = source[i-stride], d = source[i+stride];
				const int mean = ((l+r+1)/2 + (u+d+1)/2 + 1)/2;
				const int delta = c > mean ? c - mean - 1 : c < mean ? c - mean + 1 : 0;
				expected = std::clamp(c + delta, std::max(c-8, std::min({c,l,r,u,d})),
					std::min(c+8, std::max({c,l,r,u,d})));
			}
			assert(pixels[i] == expected);
			changed += pixels[i] != c;
		}
		assert(changed);
		std::fill(pixels.begin(), pixels.end(), 64);
		clarity_720(pixels);
		assert(std::all_of(pixels.begin(), pixels.end(), [](auto c) { return c == 64; }));
		// A soft edge receives greater contrast, while a one-level
		// difference beside a slope remains unchanged.
		for (unsigned y = 0; y < 720; ++y)
		{
			pixels[y*stride + 16] = 80;
			pixels[y*stride + 20] = 124;
			pixels[y*stride + 24] = 140;
			pixels[y*stride + 40] = 68;
			pixels[y*stride + 44] = 76;
		}
		assert(clarity_720(pixels));
		assert(pixels[stride + 16] == 74 && pixels[stride + 20] == 130);
		assert(pixels[stride + 40] == 68);
#endif
	}
	static_assert(!uwp_output::choose(true, true).direct && !uwp_output::choose(false, false).direct);
	uwp_audio::totals.target_ms = 100;
	counters before{{1'000, 100, 200, 300}};
	counters after{{121'100, 30, 3'300, 1'500}, 120'000, 26'000, 3, 0, 18, 3, 1, 2, 0};
	after.rsx.detail = {51'000, 12'000, 90, 20'000, true, {2, 70, 20, 5, 40, 2, 30, 1, 1, true}};
	auto steady = after;
	steady.rsx.detail.waits = {};
	after.rsx.graphics = {100, 1100, 1536, 516, 2, 810, true, true};
	after.recovered = 2;
	after.grace = 3;
	after.quiet = 4;
	steady.rsx.graphics = {100, 980, 1536, 40};
	steady.recovered = 2;
	steady.grace = 3;
	steady.quiet = 4;
	window w;
	w.add(121'200, 3200, 1100, before, after);
	for (unsigned i = 0; i < 98; ++i) w.add(33'333, 0, 0, steady, steady);
	w.add(50'000, 0, 0, steady, steady);
	auto s = w.summarize(1);
	assert(s[1] == 100 && s[2] == 1 && s[3] == 1 && s[4] == 34 && s[5] == 50 && s[6] == 121'200);
	assert(s[9] == 120'100 && s[10] == 30 && s[11] == 3100 && s[12] == 1200 && s[13] == 3200 && s[14] == 1100);
	assert(s[15] == 2 && !s[16] && s[17] == 120 && s[18] == 26000 && s[19] == 3 && !s[20]);
	assert(s[21] == 18 && s[22] == 3 && s[23] == 1 && s[24] == 100 && s[27] == 1 && s[28] == 1);
	assert(s[30] && s[31] == 51'000 && s[32] == 12'000 && s[33] == 90 && s[34] == 20'000);
	assert(!s[35] && !s[36] && s[37] == 1 && !s[38] && s[39] == 1 && s[40] == 1 && s[41] == 71'200);
	assert(s[42] == 2 && s[43] == 70 && s[44] == 20 && s[45] == 5 && s[46] == 40 && s[47] == 2 && s[48] == 30);
	assert(s[53] == 1 && s[54] == 1 && s[55] == 1);
	assert(s[56] == 90 && s[57] == 70 && !s[58] && !s[59]);
	assert(s[60] == 100 && !s[61] && !s[62] && s[63] == 3200 && s[64] == 3200);
	assert(s[65] == 1100 && s[66] == 1536 && s[67] == 1 && s[68] == 810);
	assert(s[71] == 1 && s[72] == 2 && s[73] == 516 + 99*40 && s[77] == 1);
	assert(s[74] == 2 && s[75] == 3 && s[76] == 4);
	auto extra = after;
	auto& waits = extra.rsx.detail.waits;
	waits.observed = 2;
	waits.before_max = 31000;
	waits.after_max = 2000;
	waits.before_late = waits.after_late = 1;
	waits.attempted = 3;
	waits.changed = 2;
	extra.rsx.graphics.overlapped = extra.rsx.graphics.padded = true;
	extra.rsx.graphics.queued = extra.rsx.graphics.rgba = true;
	extra.rsx.graphics.handoff_us = 400;
	extra.bridged = 2;
	extra.fades = 3;
	extra.front_mix = 4;
	extra.delayed_periods = 5;
	extra.shallow = 9;
	extra.interrupted = 2;
	extra.delay_us = 65'000;
	extra.catchup = 8;
	extra.unmarked = 5;
	extra.accelerated = 13;
	extra.inserted = 1;
	extra.empty_peak = 2;
	extra.quiet_peak = 3;
	extra.guarded = 5;
	extra.rescued = 4;
	extra.queue_full = 6;
	waits.spurs = 7;
	waits.assisted = 8;
	extra.extended = 4;
	extra.returned = 2;
	extra.advanced = 11;
	extra.hold_peak = 24'000;
	extra.partial_peak = 12;
	extra.partial_quiet = 6;
	waits.rechecks = 7;
	waits.second_changes = 5;
	extra.period_peak = 40001;
	extra.oversleep_peak = 35780;
	extra.advance_peak = 873;
	extra.send_peak = 612;
	extra.tag_peak = 47;
	extra.long_sleeps = 4;
	extra.long_sends = 3;
	waits.early = 11;
	extra.partial_covered = 3;
	extra.starvation_skips = 17;
	extra.direct_blocks = 22;
	extra.queue_samples = 28;
	extra.queue_us = 28 * 94'213;
	extra.stamp_exits = 12;
	extra.short_monitors = 113;
	extra.late_timers = 9;
	extra.media_ticks = 40;
	extra.multi_ticks = 41;
	extra.media_limited = 42;
	extra.center_blocks = 43;
	extra.primary_sound = 44;
	extra.other_sound = 45;
	extra.other_written = 46;
	extra.other_muted = 47;
	extra.surround_ports = 90;
	extra.side_sound = 37;
	extra.bass_sound = 28;
	extra.bass_only = 9;
	extra.muted_sound = 6;
	extra.pcm_ready = 48;
	extra.pcm_taken = 49;
	extra.pcm_errors = 50;
	extra.pcm_empty = 51;
	extra.video_decoded = 52;
	extra.video_output = 53;
	extra.extra_checks = 54;
	extra.extra_hits = 55;
	extra.rsx.graphics.idle_overlay = extra.rsx.graphics.direct = true;
	waits.ppu = 4;
	waits.wakes = 7;
	waits.known = 3;
	waits.confirmed = 2;
	window more;
	more.add(40'000, 500, 400, before, extra);
	const auto t = more.summarize(1);
	assert(t[360] == 90 && t[361] == 37 && t[362] == 28 && t[363] == 9 && t[364] == 6);
	assert(t[78] == 2 && t[79] == 31000 && t[80] == 2000 && t[81] == 1 && t[82] == 1);
	assert(t[83] == 3 && t[84] == 2 && t[85] == 1 && t[86] == 1 && !t[87]);
	assert(t[88] == 2 && t[89] == 3 && t[90] == 4 && t[91] == 5);
	assert(t[92] == 1 && t[93] == 400 && t[94] == 400 && t[95] == 1);
	assert(t[96] == 9 && t[97] == 2 && t[98] == 65'000 && t[99] == 8);
	assert(t[100] == 7 && t[101] == 3 && t[102] == 2 && !t[103]);
	assert(t[104] == 4 && t[105] == 5 && t[106] == 13 && t[107] == 1);
	assert(t[108] == 1 && t[109] == 2 && t[110] == 3 && t[111] == 5);
	assert(t[112] == 4 && t[113] == 6 && t[114] == 7 && t[115] == 8);
	assert(t[116] == 4 && t[117] == 2 && t[118] == 11 && t[119] == 24'000);
	assert(t[120] == 12 && t[121] == 6 && t[122] == 7 && t[123] == 5);
	assert(t[124] == 40001 && t[125] == 35780 && t[126] == 873 && t[127] == 612);
	assert(t[128] == 47 && t[129] == 4 && t[130] == 3 && t[131] == 11);
	assert(t[132] == 3 && t[133] == 17 && t[134] == 22 && t[135] == 94'213);
	for (unsigned i = 140; i < 156; ++i) assert(t[i] == i - 100);
	assert(t[136] == 28 && t[137] == 12 && t[138] == 113 && t[139] == 9);
	more.add(50'001, 0, 0, before, extra);
	more.add(60'000, 0, 0, extra, extra);
	assert(more.data[103] == 1);
	assert(more.data[108] == 2 && more.data[109] == 2 && more.data[110] == 3 && more.data[115] == 24);
	// The excess belongs to one bucket even when two queues waited together.
	{
		window losses;
		for (unsigned i = 0; i < 8; ++i)
		{
			counters v{};
			auto& d = v.rsx.detail;
			auto& g = v.rsx.graphics;
			if (i < 2 || i == 7) d.fifo = 20'000, d.jump = 11'000;
			if (!i) d.longest_read = 20'000;
			if (i == 5) d.semaphore = 31'000;
			if (i == 2 || i == 7) g.host_upload_bytes = 3u << 20;
			if (i == 2 || i == 3 || i == 7) g.geometry_draws = 4096;
			g.setup_us = i; g.texture_us = 100 + i; g.draw_us = 200 + i;
			g.dma_event_us = 300 + i; g.dma_submit_us = 400 + i; g.submits = i;
			g.fan_ranges = 2; g.dense_deferrals = 3; g.mixed_dense = 1; g.dense_splits = 1;
			v.io = {3, 2, 25'000 + i, 4, 1000 - i, 1};
			losses.add(60'000 + i, (i >= 2 && i <= 4) || i == 7 ? 31'000 : 0, 0, {}, v);
			assert(losses.data[481+i] == 10'000+i);
		}
		const auto& d = losses.data;
		assert(d[41] == 80'028 && d[473] == 4096 && d[474] == (3u << 20));
		assert(d[475] == 7 && d[476] == 107 && d[477] == 207 && d[478] == 307 && d[479] == 407 && d[480] == 7);
		assert(d[489] == 24 && d[490] == 16 && d[491] == 25007 && d[492] == 32 && d[493] == 1000 && d[494] == 8);
		assert(d[500] == 16 && d[501] == 24 && d[502] == 8);
	}
	window stalls;
	uwp_timing::window screen;
	for (const auto& [gap, fence] : {std::pair{266'675, 266'168}, {50'000, 50'000},
		{50'001, 25'000}, {50'001, 25'001}, {300'000, 100}})
	{
		stalls.add(gap, fence, 0, steady, steady);
		screen.add(gap, fence);
	}
	assert(stalls.data[61] == 2 && stalls.data[62] == 1 && stalls.data[63] == 266'168);
	assert(screen.max_fence == stalls.data[63] && screen.fence_late == stalls.data[61] && screen.fence_us == 100);
	window boundary;
	uwp_timing::window display;
	auto next = after;
	next.rsx.detail.semaphore += 25'001;
	next.rsx.detail.waits = {1, 25'001, 25'001, 0, 25'001, 1, 25'001};
	next.rsx.detail.longest_read = 19'999;
	for (unsigned us : {49'999, 50'000, 50'001, 100'000, 100'001})
	{
		boundary.add(us, 0, 0, after, next);
		display.add(us);
		assert(display.longest == boundary.data[6] && display.slow == boundary.data[2] && display.severe == boundary.data[3]);
		if (us <= 50'000) assert(!display.slow);
		if (us == 50'001) assert(display.slow == 1 && boundary.data[41] == 1);
	}
	assert(display.slow == 3 && display.severe == 1 && boundary.data[38] == 1);
	assert(!boundary.data[37] && !boundary.data[39] && !boundary.data[40] && boundary.data[41] == 100'002);
	assert(boundary.data[49] == 1 && boundary.data[50] == 1 && !boundary.data[51] && boundary.data[52] == 1);
	window overflow;
	overflow.add(2'001'234, 0, 0, after, before);
	assert(overflow.percentile(99) == 1000 && !overflow.data[19] && !overflow.data[9]);

	collector c;
	c.begin();
	c.sample_memory(4096);
	c.frame(0, 0, 0, before, 720);
	c.sample_memory(2620);
	c.sample_memory(2608);
	c.frame(121'200, 3200, 1100, after, 720);
	for (unsigned i = 0; i < 896; ++i) c.frame(33'333, 0, 0, steady, 720);
	assert(!c.take());
	c.frame(33'333, 0, 0, steady, 720);
	auto data = c.take();
	assert(data && (*data)[69] == 2620 && (*data)[70] == 2);
	assert(data && (*data)[29] == 1 && (*data)[1] == 898 && (*data)[18] == 26'000 && !c.take());
	// Pauses exclude both wall time and any callbacks during the pause.
	c.boundary(false);
	c.frame(60'000'000, 0, 0, before, 1080);
	for (unsigned i = 0; i < 600; ++i) c.frame(50'000, 0, 0, before, 1080);
	c.boundary(false);
	auto paused = c.take();
	assert(paused && (*paused)[29] == 3 && (*paused)[0] == 30'000 && !(*paused)[2] && !(*paused)[18]);
	c.frame(0, 0, 0, after, 1080);
	for (unsigned i = 0; i < 6000; ++i) c.frame(50'000, 0, 0, after, 1080);
	auto periodic = c.take();
	assert(periodic && (*periodic)[29] == 2 && (*periodic)[26] == 1080);
	for (unsigned i = 0; i < 100; ++i) c.frame(50'000, 0, 0, after, 1080);
	c.boundary(true);
	assert(c.take().value()[29] == 4);
	c.begin();
	for (unsigned i = 0; i < 110; ++i) c.frame(50'000, 0, 0, before, 720);
	c.boundary(true);
	c.clear();
	assert(!c.take());

	// The explicit test must measure the same intervals on the Xbox and in
	// the inbox, even when the user pauses halfway through the run.
	c.begin();
	c.start_test();
	uwp_timing::meter meter;
	meter.start_test();
	for (unsigned part = 0; part < 2; ++part)
	{
		for (unsigned i = 0; i <= 300; ++i)
		{
			c.frame(i ? 50'000 : 60'000'000, 0, 0, before, 720);
			meter.frame(1 + part * 75'000'000 + i * 50'000);
		}
		if (!part) assert(!c.take() && meter.trial.time == 15'000'000);
		meter.gap();
		c.boundary(false);
	}
	auto trial = c.take();
	assert(trial && (*trial)[29] == 5 && (*trial)[0] == 30'000 && (*trial)[1] == 600 && !(*trial)[2]);
	assert(meter.trial.time == 30'000'000 && meter.trial.count == 600 && meter.trial.fps() == 20.0);
	meter.frame(99'000'000);
	meter.frame(99'200'000);
	assert(meter.trial.time == 30'000'000);
	// Local-only timing exposes independent maxima, not a fabricated
	// decomposition of the single worst stall. Ignore paused intervals.
	{
		uwp_timing::meter local;
		uwp_gameplay::counters observation{};
		local.start_test();
		observation.sound[uwp_continuity::peak_us] = 120'000;
		local.frame(1, 0, 0, 0, 0, observation.rsx, 0, &observation);
		observation.sound[uwp_continuity::peak_us] = 12'000;
		observation.rsx.detail.waits.observed = 2;
		observation.rsx.detail.waits.before_max = 30'000;
		observation.rsx.detail.waits.after_max = 1000;
		local.frame(33'334, 0, 0, 0, 0, observation.rsx, 0, &observation);
		observation.sound[uwp_continuity::peak_us] = 6000;
		observation.rsx.detail.waits.observed = 1;
		observation.rsx.detail.waits.before_max = 1000;
		observation.rsx.detail.waits.after_max = 20'000;
		local.frame(66'667, 0, 0, 0, 0, observation.rsx, 0, &observation);
		assert(local.trial.writer_hold_max == 12'000);
		assert(local.trial.label_observed == 3 && local.trial.label_before_max == 30'000 && local.trial.label_after_max == 20'000);
		local.gap();
		observation.sound[uwp_continuity::peak_us] = 100'000;
		local.frame(9'000'000, 0, 0, 0, 0, observation.rsx, 0, &observation);
		assert(local.trial.writer_hold_max == 12'000 && local.trial.label_observed == 3);
		local.start_test();
		assert(!local.trial.writer_hold_max && !local.trial.label_observed);
	}
	// Distinguish raw block loss overlapping slow frames from device
	// rejection and decode failure; ignore counts before the trial or
	// across pause/resume. The existing cloud row stays unchanged.
	{
		uwp_timing::meter local;
		uwp_gameplay::counters observed{};
		local.start_test();
		observed.empty = 10;
		observed.ring_rejected = 9;
		local.frame(1, 0, 0, 0, 0, observed.rsx, 0, &observed);
		observed.empty += 3;
		observed.partial += 2;
		observed.ring_rejected += 1;
		observed.pcm_empty += 2;
		observed.engine_queries += 1;
		local.frame(80'001, 0, 0, 0, 0, observed.rsx, 0, &observed);
		observed.partial += 1;
		observed.engine_glitches += 2;
		observed.callback_lock_misses += 1;
		observed.rejected += 2;
		local.frame(113'334, 0, 0, 0, 0, observed.rsx, 0, &observed);
		assert(local.trial.empty == 3 && local.trial.partial == 3);
		assert(local.trial.audio_stutters == 1 && local.trial.audio_regular == 1);
		assert(local.trial.ring_rejected == 1 && local.trial.pcm_empty == 2);
		assert(local.trial.engine_queries == 1 && local.trial.engine_glitches == 2);
		assert(local.trial.callback_lock_misses == 1 && local.trial.device_rejected == 2);
		local.gap();
		observed.empty += 100;
		observed.engine_glitches += 100;
		local.frame(10'000'000, 0, 0, 0, 0, observed.rsx, 0, &observed);
		assert(local.trial.empty == 3 && local.trial.engine_glitches == 2);
	}
	// The largest semaphore delay need not be in the longest frame.
	// Sum by frame, count only values over 30 ms, and ignore paused time.
	meter.start_test();
	c.start_test();
	counters signal{};
	std::uint64_t now = 1;
	auto emit = [&](unsigned interval, unsigned waited, unsigned longest)
	{
		now += interval;
		signal.rsx.detail.semaphore += waited;
		signal.rsx.detail.waits.longest = longest;
		signal.rsx.detail.waits.dma = waited ? 1 : 0;
		meter.frame(now, 0, 0, 0, 0, signal.rsx);
		c.frame(interval, 0, 0, signal, 720);
	};
	emit(0, 0, 0);
	emit(33'333, 30'000, 30'000);
	emit(40'000, 30'001, 16'000);
	c.boundary(false);
	meter.gap();
	emit(10'000'000, 8'000'000, 8'000'000);
	emit(49'000, 40'000, 20'000);
	emit(80'000, 10'000, 10'000);
	while (meter.trial.time < 30'000'000) emit(33'333, 0, 0);
	const auto sync = c.take().value();
	assert(sync[6] == 80'000 && sync[33] == 10'000 && sync[43] == 10'000);
	assert(sync[56] == 40'000 && sync[57] == 30'000 && sync[58] == 2 && sync[59] == 4);
	assert(sync[56] == meter.trial.sync_max && sync[57] == meter.trial.single_max && sync[58] == meter.trial.sync_misses);
	using namespace uwp_diagnostics;
	const std::string id(32, 'a');
	{
		collector tail;
		tail.begin(42, 1000);
		counters now{};
		now.loading.now = 1000;
		tail.frame(0, 0, 0, now, 720);
		now.mixed = now.quiet = 7;
		now.loading.now = 1040;
		tail.frame(40'000, 20, 0, now, 720);
		now.mixed += 15;
		now.tag_hits = 2;
		now.tag_corrections = 1;
		now.tag_correction_peak = 68'968;
		now.repeat_blocks = now.repeat_peak = 3;
		now.first_loops = 3;
		now.other_loops = 2;
		now.port_lag = 501;
		now.queue_peak = 91234;
		now.phrase_repeats = 8;
		now.phrase_lag = 187;
		now.front_active = 15;
		now.center_active = 4;
		now.stereo_difference = 14;
		now.rsx.detail.small_reads = 9;
		now.rsx.detail.small_us = 7'100;
		now.rsx.graphics.batches = now.rsx.graphics.mixed_splits = 1;
		now.loading.now = 1120;
		tail.frame(80'000, 1000, 0, now, 720);
		uwp_diagnostics::render(uwp_diagnostics::render_phase::upload, 512, 13000);
		tail.monitor_gap({20'000,19'995,0,0,0,0,0,0,4,31,123,44,9});
		uwp_diagnostics::render(uwp_diagnostics::render_phase::returned, 4, 0);
		tail.monitor_gap({2'000,0,0,0,0,0,0,0,1,0});
		assert(!tail.checkpoint());
		const auto saved = tail.checkpoint(nullptr, true).value();
		assert(saved[0] == 120 && saved[1] == 2 && saved[29] == 4 && saved[257] == 120);
		assert(saved[365] == 2 && saved[366] == 1 && saved[367] == 68'968 && saved[368] == 3 && saved[369] == 3);
		assert(saved[376] == 1 && saved[379] == 2 && saved[380] == 6000 && saved[381] == 1 && saved[382] == 1);
		assert(saved[383] == 9 && saved[384] == 7100 && saved[385] == 1 && saved[386] == 1);
		assert(saved[455] == 2 && saved[457] == 512 && saved[458] == 13000);
		assert(saved[441] == 2 && saved[442] == 120000 && saved[443] == 80000 && saved[454] == 1000);
		assert(saved[387] == 20000 && saved[395] == 4 && saved[396] == 31);
		assert(saved[418] == 3 && saved[419] == 2 && saved[420] == 501 && saved[421] == 1 && saved[422] == 91234);
		assert(saved[400] == 8 && saved[401] == 187);
		assert(saved[495] == 123 && saved[496] == 44 && saved[497] == 9);
		assert(saved[397] == 15 && saved[398] == 4 && saved[399] == 14);
		auto encode_short = [&](row r) { return encode_gameplay(id, "0.1.35.99", r); };
		assert(valid(encode_short(saved)));
		assert(saved[510] == 2 && saved[511] == 30'000 && !saved[512]);
		for (const auto& [key, value] : {std::pair{510, 3}, {511, 30'001}, {512, 1}})
		{
			auto invalid = saved;
			invalid[key] = value;
			assert(!valid(encode_short(invalid)));
		}
		for (const auto& [key,value] : {std::pair{29, 2}, {378, 1}, {379, 32}, {381, 3}, {382, 2}, {385, 2}, {386, 2}, {395, 8}, {396, 32}, {401, 376}, {416, 1}, {417, 1}, {420, 751}, {421, 2}, {423, 1}, {426, 2}, {433, 3}, {440, 6}, {441, 17}, {455, 16}, {463, 8}, {464, 4}, {465, 1}, {466, 1}, {467, 3}, {470, 1}, {472, 3}, {481, 1}, {502, 1}})
		{
			auto invalid = saved;
			invalid[key] = value;
			assert(!valid(encode_short(invalid)));
		}
		row maximum{};
		maximum.fill(UINT32_MAX);
		const auto fallback = encode_short(maximum);
		assert(fallback.size() <= 4096 && std::count(fallback.begin(),fallback.end(),',') == 364);
		tail.boundary(true);
		assert(tail.take().value() == saved);
		tail.begin(43, 2000);
		assert(!tail.checkpoint(nullptr, true));
	}
	const auto encode_row = [&](row values) { return encode_gameplay(id, "0.1.35.50", values); };
	const auto body = encode_row(*data);
	{
		auto extended = *data;
		extended[220] = uwp_window_detail::totals::tag;
		uwp_window_detail::totals::pack_timing(extended, {{0,UINT32_MAX}, {1,2}, {3,4}, {5,6,7}});
		assert(extended[220] == uwp_window_detail::totals::timing_tag);
		const auto encoded = encode_gameplay(id, "1.4.0.12", extended);
		assert(valid(encoded) && std::count(encoded.begin(), encoded.end(), ',') == 567);
		std::fill(extended.begin() + 365, extended.begin() + 374, 0);
		uwp_window_detail::totals::extend(extended, {81'119,77,UINT32_MAX,UINT32_MAX,5,6,7,8,9});
		const auto packet = encode_gameplay(id, "1.4.0.13", extended);
		assert(valid(packet) && std::count(packet.begin(), packet.end(), ',') == 567);
		assert(extended[220] == (uwp_window_detail::totals::timing_tag | uwp_window_detail::totals::extended));
	}
	auto legacy = body;
	assert(valid(encode_row(sync)));
	assert(sync[317] == 2 && !sync[319]);
	assert(std::count(body.begin(), body.end(), ',') == 567);
	for (unsigned i = 0; i < 44; ++i) legacy.resize(legacy.rfind(','));
	assert(valid(legacy) && !valid(legacy + ",0"));
	assert(std::count(legacy.begin(), legacy.end(), ',') == 523);
	legacy.resize(legacy.rfind(','));
	assert(valid(legacy) && !valid(legacy.substr(0, legacy.rfind(','))));
	for (unsigned code = 0; code <= 4; ++code) assert(valid(legacy + "," + std::to_string(code)));
	assert(!valid(legacy + ",5") && !valid(legacy + ",-1") && !valid(legacy + ",LBP"));
	for (unsigned trailing : {20, 30, 8, 32, 31, 37, 5, 40, 32, 32, 12, 88, 16, 8, 8, 8, 8, 4, 8, 4, 14, 18, 18, 12})
	{
		for (unsigned i = 0; i < trailing; ++i) legacy.resize(legacy.rfind(','));
		assert(valid(legacy) && !valid(legacy + ",1") && !valid(legacy.substr(0, legacy.rfind(','))));
	}
	assert(valid(encode_gameplay(id, "0.1.35.32", *trial)));
	(*trial)[0] = 29'999;
	assert(!valid(encode_row(*trial)));
	assert(valid(body) && valid(encode_row(*paused)) && valid(encode_row(*periodic)));
	assert(!valid("1" + body.substr(1)) && !valid(body + ",1") && !valid(body + ";1") && !valid(body + "/private"));
	assert(!valid(body.substr(0, body.size() - 1)) && !valid(encode_gameplay(id, "0.1.35.31/name", *data)));
	for (const auto& [index, n] : {std::pair{25, 2}, {26, 480}, {4, 1001}, {27, 5}, {3, 50}, {29, 0}, {29, 6},
		{30, 2}, {35, 1}, {36, 10}, {37, 2}, {38, 2}, {39, 2}, {40, 2}, {41, 1}, {48, 41},
		{49, 2}, {50, 2}, {51, 2}, {52, 2}, {55, 2}, {56, 89}, {57, 69}, {58, 1},
		{60, 24}, {60, 801}, {61, 2}, {62, 1}, {63, 3199}, {64, 1000}, {67, 0},
		{69, 0}, {70, 0}, {71, 899}, {72, 3}, {77, 0}, {81, 1}, {82, 1}, {85, 2}, {86, 2}, {87, 64}, {92, 899}, {93, 1}, {95, 2},
		{102, 1}, {103, 1}, {107, 2}, {288, 32}, {299, 65}, {306, 64}, {316, 5}, {316, 1793}, {317, 899}, {318, 899}, {319, 899}})
	{
		auto bad = *data;
		bad[index] = n;
		assert(!valid(encode_row(bad)));
	}
	// A late GPU signal can occur on a different frame from the longest
	// FIFO gap. Never mix the two workloads or carry one into a new window.
	{
		window burst{};
		counters a{}, b{}, d{};
		a.rsx.time = 1;
		a.rsx.graphics.geometry_units = 413;
		a.rsx.graphics.host_upload_bytes = 8192;
		b.rsx.time = 414021;
		auto& g = b.rsx.graphics;
		g.geometry_draws = 10320;
		g.geometry_passes = 49;
		g.geometry_run = 3000;
		g.geometry_units = (1ull << 33);
		g.geometry_peak = 4096;
		g.dense_splits = 2;
		g.host_upload_bytes = 20480;
		g.display_source = 2;
		g.dma_event_us = 125;
		g.dma_event_attempts = 1;
		g.dma_submit_us = 42;
		g.dma_submit_attempts = 1;
		g.batches = g.transfer_only_splits = 1;
		g.reclaims = 61;
		g.preload_reclaims = 44;
		b.loading.cache_full = 189;
		b.loading.cache_bytes = 8387900;
		burst.add(3983976, 3983546, 399, a, b);
		d.rsx.time = 7284021;
		d.rsx.graphics.dma_event_us = 3300000;
		d.rsx.graphics.dma_event_attempts = 2;
		d.rsx.graphics.display_source = 3;
		burst.add(6870152, 222, 416, b, d);
		auto r = burst.summarize(2);
		r[26] = 720;
		assert(r[6] == 6870152 && r[13] == 222 && r[63] == 3983546 && r[320] == 3983);
		assert(r[321] == 3983976 && r[322] == 414020 && r[324] == 10320 && r[325] == UINT32_MAX);
		assert(r[327] == 49 && r[330] == 2 && r[331] == 20480 && r[332] == 2 && r[333] == 125);
		assert(r[337] == 413 && r[338] == 8192 && r[340] == 3300000 && r[341] == 2 && r[342] == 42);
		assert(r[344] == 2 && r[345] == 1 && r[346] == 1 && r[352] == 189 && r[355] == 8387900);
		assert(r[356] == 44 && r[357] == 61 && valid(encode_row(r)));
		for (auto [index, value] : std::initializer_list<std::pair<unsigned, unsigned>>{
			{320, 11000}, {321, 7000000}, {328, 10321}, {329, 3}, {330, 3}, {332, 4},
			{341, 5}, {343, 5}, {344, 5}, {345, 2}, {346, 3}, {347, 0}, {356, 62}})
		{
			auto invalid = r;
			invalid[index] = value;
			assert(!valid(encode_row(invalid)));
		}
		burst = {};
		burst.add(30000, 3000, 95, a, a);
		assert(!burst.data[344] && !burst.data[352] && !burst.data[356]);
	}
	std::puts(body.c_str());
}
