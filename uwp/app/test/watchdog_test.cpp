#include "uwp_watchdog.h"
#include "uwp_error_classes.h"
#include "uwp_rsx_transfer.h"
#include <cassert>
#include <iostream>

static void check_lbp2_read()
{
	using namespace uwp_diagnostics;
	using context = lbp2_read_context;
	constexpr auto main = "PPU[0x1000000] Thread (main_thread) [0x0013d2fc]";
	constexpr auto exact = "Access violation reading location 0x20 (unmapped memory)";
	assert(context::identify(exact, main) == 3);
	assert(context::identify("Access violation reading location 0xfff (unmapped memory)", main) == 2);
	assert(context::identify(exact, "PPU[0x1000000] Thread (main_thread) [0x0013d2fd]") == 1);
	assert(!context::identify(exact, "PPU[0x1000000] Thread (worker) [0x0013d2fc]"));
	assert(!context::identify(exact, "PPU[0x1000000] Thread (main_thread) [0x0013d2fc0]"));
	assert(!context::identify("Access violation reading location 0x1000 (unmapped memory)", main));
	assert(!context::identify("Access violation reading location 0x20z (unmapped memory)", main));
	assert(!context::identify("Access violation writing location 0x20 (unmapped memory)", main));
	clear_sites();
	flags = 0;
	game_code = 1;
	record_fatal("VM", exact, main, 0);
	assert(!lbp2_read.first);
	flags = 0;
	game_code = 2;
	record_fatal("RSX", "VK_TIMEOUT", {}, 0);
	record_fatal("VM", exact, main, 0);
	assert(!lbp2_read.first);
	flags = 0;
	record_fatal("VM", exact, main, 0);
	record_fatal("VM", "Access violation reading location 0x24 (unmapped memory)", main, 0);
	assert((flags & signature_mask) == context::signature);
	auto sites = last_sites({});
	spu_config = 5;
	uwp_save_routes::reset_session();
	uwp_profiles::begin({1, 2, 3});
	uwp_save_routes::route{3}.note(uwp_save_routes::little_read);
	lbp2_read.annotate(sites);
	assert(sites[23] == context::tag && sites[24] == 3);
	assert(sites[28] == 5 && sites[29] == 1);
	uwp_save_routes::reset_session();
	spu_config = 0;
	const auto body = encode(event::failure, std::string(32, 'a'), "1.4.0.40", flags, 0, detector{}, &sites);
	assert(valid(body) && std::count(body.begin(), body.end(), ',') == 65 && body.find("0x") == body.npos);
	for (auto index : {16, 20, 23, 24, 26, 32})
	{
		auto other = last_sites({});
		other[index] = 16;
		const auto original = other;
		lbp2_read.annotate(other);
		assert(other == original);
	}
	flags = game_code = lbp2_read.first = 0;
}

static void check_fifo_recovery()
{
	using namespace uwp_diagnostics;
	using namespace uwp_fifo;
	clear_sites();
	game_code = 1;
	assert(faults.ordered(1, false));
	assert(!faults.ordered(2, false) && !faults.ordered(3, false));
	assert(faults.ordered(0, true));
	assert(!last_sites({})[23]);

	for (unsigned count = 1; count <= 2047; ++count)
	{
		const unsigned end = 0x1000u + 4u + 4u * count;
		assert(finish_packet(end - 4, end) == end);
		// A method called set_get followed by abort. Keep its new header.
		assert(finish_packet(0x200, 0x200) == 0x200);
	}
	assert(finish_packet(0xfffffffcu, 0) == 0);

	// An active writer past PUT is not changing a submitted command.
	std::array<unsigned char, 128> line{}, other{};
	assert(!same_prefix(line.data(), other.data(), 0));
	assert(!same_prefix(line.data(), other.data(), 2));
	assert(!same_prefix(line.data(), other.data(), 132));
	for (unsigned n = 4; n <= 128; n += 4)
	{
		for (unsigned i = 0; i < 128; ++i)
		{
			other[i] = 1;
			assert(same_prefix(line.data(), other.data(), n) == (i >= n));
			other[i] = 0;
		}
	}
	faults.record(cause::first_argument, false, true, false, false);
	assert(faults.ordered(2, false));
	assert(!last_sites({})[23]);
	for (unsigned i = 1; i < 20; ++i)
		faults.record(cause::header_mapping, true, false, false, false);
	faults.record(cause::malformed_control, true, false, true, true);
	const auto sites = last_sites({});
	assert(sites[32] == 1 && sites[23] == history::tag);
	assert((sites[24] & 255u) == 0x34 && ((sites[24] >> 16) & 255) == 21);
	assert((sites[24] & 0x7f00) == 0x0e00 && (sites[24] >> 24) == 0x85);
	assert(valid(encode(event::failure, std::string(32, 'a'), "1.4.0.38", fatal | graphics, 0, detector{}, &sites)));
	for (unsigned field : {16u, 20u, 23u, 24u, 26u})
	{
		site_sample other_sites{};
		other_sites[field] = 16;
		const auto original = other_sites;
		faults.annotate(other_sites);
		assert(other_sites == original);
	}
	for (unsigned i = 0; i < 300; ++i) faults.record(cause::method, true, true, false, true);
	assert((last_sites({})[24] >> 16 & 255u) == 255u);
	clear_sites();
	game_code = 0;
	assert(!faults.ordered(0, false) && !last_sites({})[23]);
}

int main()
{
	check_lbp2_read();
	check_fifo_recovery();
	using namespace uwp_diagnostics;
	static_assert(identify_game("BCUS98148", "") == 1);
	static_assert(identify_game("BCUS98208", "") == 1);
	static_assert(identify_game("BCUS98372", "") == 2);
	static_assert(identify_game("BCUS98362", "") == 3);
	static_assert(identify_game("BCUS98119", "") == 4);
	static_assert(identify_game("", "LittleBigPlanet 2 Special Edition") == 2);
	static_assert(identify_game("", "LittleBigPlanet 3") == 3);
	static_assert(identify_game("", "inFamous") == 4);
	static_assert(!identify_game("", "inFamous 2"));
	static_assert(!identify_game("", "LittleBigPlanet Karting"));
	static_assert(!identify_game("BCUS98362X", "unknown"));
	static_assert(!identify_game("", ""));
	unsigned delays = 0;
	assert(!allow_snapshot(0, delays, 9000, 8900, 0));
	assert(!allow_snapshot(200, delays, 9000, 8000, 0));
	assert(!allow_snapshot(110, delays, 9000, 8900, 0));
	assert(!allow_snapshot(300, delays, 19000, 18900, 18000));
	assert(allow_snapshot(110, delays, 29000, 28900, 0) && !delays);
	assert(allow_snapshot(250, delays, 39000, 38900, 32000));
	present_error(2);
	assert(vk_failure == 1 && !flags);
	present_error(-2);
	assert(vk_failure == 3 && flags == (graphics | memory_error));
	present_error(-4);
	present_error(2);
	assert(vk_failure == 4 && (flags & device_lost) && !(flags & fatal));
	vk_failure = flags = 0;
	assert(hold_monitor(true, false, exit_step::running));
	assert(!hold_monitor(true, false, exit_step::queued));
	{
		pipeline_failure(0, 499);
		assert(!first_vk_site && !flags);
		constexpr auto state = pipeline_state(4, true, 2, 4, 3, false, true, false, true);
		static_assert(state == ((7u << 24) | (244u << 16) | 0xa34au));
		pipeline_failure(-2, 501, state);
		const auto saved_site = (7u << 24) | (203u << 16) | 501u;
		assert(static_cast<unsigned>(first_vk_site.load()) == saved_site && vk_failure == 3 && flags == (graphics | memory_error));
		renderer_failure(-1, 603, false);
		present_error(-4);
		assert(vk_failure == 4 && !(flags & fatal));
		const auto probe = last_sites({});
		assert(probe[14] == saved_site && !probe[6] && probe[15] == state);
		assert(valid(encode(event::failure, "0123456789abcdef0123456789abcdef",
			"1.4.0.6", flags | fatal, 0x80070057u, detector{}, &probe)));
		clear_sites();
		assert(!last_sites({})[14]);
		renderer_failure(-1, 602, false);
		assert(last_sites({})[14] == ((7u << 24) | (210u << 16) | 602u));
		clear_sites();
		vk_failure = flags = 0;
	}
	assert(vulkan_reason("Out of video memory (VRAM)") == 6);
	assert(vulkan_reason("Vulkan: out of device memory") == 6);
	assert(vulkan_reason("Out of host memory (system RAM)") == 7);
	assert(!vulkan_reason("memory budget, 5120 MiB"));
	const auto multiline = recover_first_fatal("·F {RSX} Vulkan failure\n\nOut of video memory (VRAM)\n·E VK_ERROR_DEVICE_LOST");
	assert(((multiline.bits >> 22) & 31) == 6 && (multiline.bits & memory_error) && !(multiline.bits & device_lost));
	const auto separate = recover_first_fatal("·F {RSX} unknown\n·E VK_ERROR_OUT_OF_HOST_MEMORY");
	assert(((separate.bits >> 22) & 31) == 31 && !(separate.bits & memory_error));
	assert(hold_monitor(false, true, exit_step::joining));
	{
		// Quit entered while the monitor was inside the memory probe.
		// Keep the new phase and marker even if the pause flag is still set.
		const auto previous = last_sites({});
		assert(monitor_snapshot(previous, 0, true, false).hold);
		shutdown_step = exit_step::joining;
		saver_phase = 0x45;
		join_index = 7;
		const auto current = last_sites(previous, 0xab0dcdefu);
		const auto state = monitor_snapshot(current, previous[16] >> 4, true, false);
		assert(state.quitting && !state.hold && state.exit_changed);
		assert((current[16] & 15) == 5 && current[17] == 7 && current[18] == 13);
		assert(!monitor_snapshot(current, current[16] >> 4, true, false).exit_changed);
		assert(monitor_snapshot(current, 0, true, true).hold);
		shutdown_step = exit_step::running;
		saver_phase = join_index = 0;
		assert(!last_sites(current)[18]);
	}
	observation o;
	detector d;
	// Five minutes with no frames but real compilation/link progress.
	for (unsigned i = 0; i < 300; ++i)
	{
		if (i % 60 == 0) ++o.built;
		if (i % 65 == 0) ++o.loaded;
		++o.present;
		assert(d.tick(i, o, false, false) == event::none);
	}
	++o.frame;
	o.busy = 1;
	o.gated = 2;
	o.work = {17, 22, 3, 4, 4416, 5120};
	assert(d.tick(300, o, false, false) == event::none);
	for (unsigned i = 301; i < 390; ++i)
	{
		++o.present;
		assert(d.tick(i, o, false, false) == event::none);
	}
	assert(d.tick(390, o, false, false) == event::stall);
	assert(d.tick(450, o, false, false) == event::none);
	assert(d.current[2] == 150 && d.current[11] == 2 && d.current[12] == 1);
	const std::string id(32, 'b');
	{
		work_sample work{5, 90, 3, 2, 1, 7, {2, 4, 350, 810, 24, 8, 3, 9}, (1200u << 4) | 13u};
		site_sample s{};
		s[32] = 3;
		s[19] = 110;
		s[25] = 125;
		s[27] = 41;
		work.annotate(s, 1500);
		assert(s[23] == (work_sample::tag | 5u) && s[24] == (90u | 3u << 16));
		assert(s[19] == 110 && s[25] == 125 && s[27] == 41);
		assert(s[28] == 350 && s[29] == (3u | 2u << 16) && s[30] == 810 && s[31] == ((300u << 4) | 13u));
		assert(s[35] == (2u | 1u << 16) && s[36] == 8 && s[37] == 7);
		assert(valid(encode(event::failure, id, "1.4.0.23", fatal | spu, 0, d, &s)));
		work.annotate(s, 1800);
		assert(s[31] == ((300u << 4) | 13u));
		for (unsigned i : {16u, 20u, 23u, 26u})
		{
			site_sample busy{};
			busy[32] = 3;
			busy[i] = 16;
			const auto original = busy;
			work.annotate(busy, 1500);
			assert(busy == original);
		}
		site_sample story{};
		story[32] = 2;
		assert(work_sample::needed(story, false, false, false));
		assert(!work_sample::needed(story, true, false, false));
		assert(!work_sample::needed(story, false, true, false));
		work.memory_waiters = 2;
		work.annotate(story, 1500);
		assert(story[23] == (work_sample::tag | 5u) && story[24] == (90u | 3u << 16));
		assert(story[33] == 2 && story[31] == ((300u << 4) | 13u));
		assert(valid(encode(event::interrupted, id, "1.4.0.41", 0, 0, d, &story)));
		for (unsigned tag : {uwp_fifo::history::tag, lbp2_read_context::tag})
		{
			site_sample fault{};
			fault[32] = 2;
			fault[23] = tag;
			fault[24] = 3;
			const auto original = fault;
			work.annotate(fault, 1800);
			assert(fault == original);
		}
		site_sample mk9{};
		work.annotate(mk9, 0);
		assert(!mk9[23]);
		mk9[17] = uwp_impact::tag | 2u;
		assert(work_sample::needed(mk9, false, true, true));
		assert(!work_sample::needed(mk9, false, true, false));
		assert(!work_sample::needed(mk9, true, false, true));
		assert(!work_sample::needed(s, false, true, true));
		assert(!work_sample::driver_site(0xabcdef12u));
		mk9[13] = work_sample::driver_site(0x887a0006u);
		mk9[14] = 0x07d4002cu;
		assert(mk9[13] == 0x07de0004u);
		work.pending = work.active = UINT32_MAX;
		work.annotate(mk9, 1100);
		assert(mk9[24] == UINT32_MAX && !mk9[31] && !mk9[32] && mk9[17] == (uwp_impact::tag | 2u));
		assert(valid(encode(event::interrupted, id, "1.4.0.23", 0, 0, d, &mk9)));
		assert(valid(encode(event::failure, id, "1.4.0.28", fatal | graphics, 0x887a0005u, d, &mk9)));
		spu_config = 6;
		clear_sites();
		assert(!spu_config.load());
	}
	const auto body = encode(event::stall, id, "0.1.35.23", 0, 0, d);
	assert(valid(body) && d.history.size() == 12);
	assert(!valid(body + "\n"));
	assert(!valid(body + ";1,2"));
	assert(!valid(body.substr(0, 18)));
	assert(!valid(encode(event::test, id, "0.1.35.23|user", 0, 0, d)));
	assert(!valid(encode(event::stall, "https://example.com/path?secret=1", "0.1.35.23", 0, 0, d)));
	assert(!valid(encode(event::stall, id, "0.1.35.33", report_mask + 1, 0, d)));
	assert(valid(encode(event::failure, id, "0.1.35.33", report_mask, 0, d)));
	assert(valid(encode(event::interrupted, id, "0.1.35.24", 4095, UINT32_MAX, d)));
	assert(valid(encode(event::previous, id, "0.0.0.0", 64, 0, detector{})));
	std::cout << body << '\n';
	++o.frame;
	++o.present;
	assert(d.tick(451, o, false, false) == event::recovery);
	assert(d.tick(452, o, false, false) == event::none);
	assert(d.tick(800, o, true, false) == event::none);
	assert(d.tick(1200, o, true, false) == event::none);
	assert(d.tick(1201, o, false, false) == event::none);
	assert(d.tick(1202, o, true, true) == event::failure);
	assert(d.tick(1203, o, false, true) == event::none);
	detector display;
	assert(display.tick(0, o, false, false) == event::none);
	++o.frame;
	assert(display.tick(90, o, false, false) == event::stall);
	assert((classify("VK_ERROR_OUT_OF_DEVICE_MEMORY") & memory_error) != 0);
	assert((classify("GPU device was lost") & device_lost) != 0);
	assert((classify("LLVM: Failed to load module E:/private") & link_error) != 0);
	assert((classify("UWP stall: no new frame") & frame_gap) != 0);
	assert(classify("unrelated game message https://private") == 0);
	assert(classify("VK_ERROR_OUT_OF_DATE_KHR") == graphics);
	assert(classify("Unimplemented FP CAL instruction.") == graphics);
	assert(recovered_faults("", "VK_ERROR_OUT_OF_HOST_MEMORY", "") == (memory_error | graphics));
	detector pressure;
	observation mem;
	mem.work = {0,0,0,0,4400,5120};
	assert(pressure.tick(0, mem, false, false) == event::none);
	++mem.work.used_mib;
	assert(pressure.tick(2, mem, false, false) == event::none);
	assert(pressure.history.size() == 2 && pressure.history.back()[7] == 4401);
	assert(classify("Function aborted: cellSslCertificateLoader") == certificate_abort);
	assert(!classify("cellSslCertificateLoader(flag=0)"));
	assert(classify("Access violation writing location 0x00 (unmapped memory)") == guest_access);
	assert(recovered_faults("·F PPU: Function aborted: cellSslCertificateLoader\n·F VM: Access violation reading location 0x00\n", "", "") ==
		(fatal | ppu | guest_access | certificate_abort));
	// Newly supported startup counters are appended after the original pause flag.
	detector startup;
	observation playing{};
	playing.cached = 140;
	playing.prepared = 40;
	playing.queued = 25;
	playing.optimized = 20;
	playing.packets = 121;
	playing.decoded = 119;
	playing.output = 118;
	playing.errors = 1;
	assert(startup.tick(80, playing, false, false) == event::none);
	assert(startup.current[19] == 140 && startup.current[24] == 119 && startup.current[26] == 1);
	++playing.prepared;
	assert(startup.tick(160, playing, false, false) == event::none);
	assert(startup.current[3] == 0);
	{
		static_assert(identify_game("BLUS30522", "") == 5);
		static_assert(identify_game("BLES01508", "") == 6);
		static_assert(!identify_game("BLUS30522X", "Mortal Kombat"));
		static_assert(uwp_error_classes::counts::impact_family("UWPInput", "Gamepad statics unavailable") == 24);
		static_assert(uwp_error_classes::counts::impact_family("UWPInputOther", "") != 24);
		using namespace uwp_impact;
		game_code = 6;
		auto boot = encode(event::interrupted, id, "1.4.0.21", 2048, 0, startup);
		assert(valid(boot));
		record marker{};
		std::memcpy(marker.id, id.data(), 32);
		const auto bytes = [&] { return std::string_view(reinterpret_cast<const char*>(&marker), sizeof(marker)); };
		events.begin(&marker, 6, 1, 1);
		assert((events.read() & 63) == (2 | 4 | 16));
		events.guest_request(false);
		assert(((events.read() >> 6) & 7) == unsigned(motor::idle));
		events.guest_request(true);
		assert(((events.read() >> 6) & 7) == 7 && uwp_impact::unpack(marker, id) == events.read());
		events.frame(events.active(), false, false, false);
		events.guest_request(false);
		assert(((events.read() >> 9) & 15) == 1);
		events.guest_request(true);
		assert(((events.read() >> 9) & 15) == 0);
		assert(!events.request(0, false) && !events.request(32, true));
		const auto ticket = events.request(0, true);
		assert(ticket && !events.request(1, false));
		events.guest_request(true);
		assert(((events.read() >> 6) & 7) == unsigned(motor::starting));
		events.returned(ticket, true);
		assert(((events.read() >> 6) & 7) == unsigned(motor::applied));
		events.shell(unsigned(shell_phase::copy));
		assert(((events.read() >> 24) & 7) == unsigned(shell_phase::copy));
		events.error(13);
		events.frame(ticket, true, false, true);
		assert(uwp_impact::unpack(marker, id) == events.read());
		const auto v = events.read();
		assert(((v >> 9) & 15) == 1 && ((v >> 13) & 31) == 14 && ((v >> 18) & 7) == 1 && ((v >> 21) & 7) == 5);
		auto restored = boot;
		assert(recover_impact(restored, bytes()) && valid(restored) && restored != boot);
		assert(restored == encode(event::interrupted, id, "1.4.0.21", 2048, 0, startup));
		{
			// A launch by path may not be identified until on_run, after the
			// initial checkpoint or a source poll has already been saved.
			game_code = 0;
			detector initial;
			initial.tick(0, {}, false, false);
			const auto unknown = encode(event::interrupted, id, "1.4.0.21", 0, 0, initial);
			assert(valid(unknown) && std::count(unknown.begin(), unknown.end(), ',') == 26);
			const auto unchanged = [&](const std::string& original, std::string_view raw)
			{
				auto copy = original;
				assert(!recover_impact(copy, raw) && copy == original);
			};
			unchanged(unknown, bytes().substr(0, 39));
			unchanged(unknown, std::string(bytes()) + '0');
			unchanged("", bytes());
			unchanged(unknown + ",x", bytes());
			unchanged(unknown + ";" + unknown.substr(unknown.rfind('|') + 1), bytes());
			unchanged(encode(event::interrupted, std::string(32, 'a'), "1.4.0.21", 0, 0, initial), bytes());
			unchanged(encode(event::failure, id, "1.4.0.21", fatal, 0, initial), bytes());
			unchanged(encode(event::interrupted, id, "0.1.35.25", 0, 0, startup), bytes());
			initial.current[18] = 1;
			unchanged(encode(event::interrupted, id, "1.4.0.21", 0, 0, initial), bytes());
			initial.current[18] = 0;
			auto recovered = unknown;
			assert(recover_impact(recovered, bytes()));
			assert(valid(recovered) && std::count(recovered.begin(), recovered.end(), ',') == 65);
			game_code = 6;
			assert(recovered == encode(event::interrupted, id, "1.4.0.21", 0, 0, initial));
			std::string fallback;
			recover_signal(fallback, unknown, native_fault::none);
			assert(fallback.empty());
			const auto suffix = fatal_suffix(fatal, 0);
			assert(recover_signal(fallback, unknown + std::string(suffix.data(), suffix.size()), native_fault::none).bits == fatal);
			assert(recover_impact(fallback, bytes()) && fallback == recovered);
			auto restart = with_faults(unknown, fatal, native_fault::access);
			assert(recover_impact(restart, v) && restart == with_faults(recovered, fatal, native_fault::access));
			site_sample unlabelled{};
			unlabelled[0] = (1u << 24) | (2u << 16) | 56u;
			unlabelled[16] = 7; // active cache saver, still running
			const auto checkpoint = [&] { return encode(event::interrupted, id, "1.4.0.21", 0, 0, startup, &unlabelled); };
			initial.current[18] = 1;
			unchanged(encode(event::interrupted, id, "1.4.0.21", 0, 0, initial, &unlabelled), bytes());
			auto polled = checkpoint();
			assert(recover_impact(polled, bytes()));
			unlabelled[17] = 7; // not a free join slot
			unchanged(checkpoint(), bytes());
			unlabelled[17] = v;
			assert(polled == checkpoint());
			unlabelled[16] = unsigned(exit_step::confirmed) << 4;
			unchanged(checkpoint(), bytes());
			unlabelled[16] = 0;
			unlabelled[32] = 3; // a pre-existing title wins even if the tag matches
			unchanged(checkpoint(), bytes());
			unlabelled[17] = 0;
			unchanged(checkpoint(), bytes());
		}
		assert(!recover_impact(boot, bytes().substr(1)));
		marker.value ^= 1;
		assert(!recover_impact(boot, bytes()));
		marker.value ^= 1;
		marker.id[0] ^= 1;
		assert(!recover_impact(boot, bytes()));
		marker.id[0] ^= 1;
		site_sample quit{};
		quit[16] = unsigned(exit_step::joining) << 4;
		quit[17] = 17;
		label_sites(quit);
		assert(quit[17] == 17 && !quit[32]);
		auto exit = encode(event::interrupted, id, "1.4.0.21", 0, 0, startup, &quit);
		assert(!recover_impact(exit, bytes()));
		assert(!recover_impact(exit, events.read()));
		auto stopping = events.request(0, false);
		assert(stopping && !events.request(1, false));
		events.guest_request(true);
		assert(((events.read() >> 6) & 7) == unsigned(motor::stopping));
		events.returned(stopping, false);
		for (int i = 0; i < 20; ++i) events.frame(ticket, false, true, false);
		assert(((events.read() >> 6) & 7) == unsigned(motor::stop_failed));
		assert(((events.read() >> 9) & 15) == 15 && ((events.read() >> 18) & 7) == 7);
		const auto before_fault = events.read();
		events.freeze();
		events.shell(unsigned(shell_phase::idle));
		events.error(2);
		events.guest_request(true);
		assert(!events.request(0, true) && events.read() == before_fault);
		assert(events.detach() == &marker && !events.active() && !events.read());
		game_code = 5;
		events.begin(nullptr, 5, 2, 2); // map unavailable
		auto different = encode(event::interrupted, id, "1.4.0.21", 0, 0, startup);
		assert(!recover_impact(different, bytes()));
		// In-process restart before the next checkpoint, without a mapping.
		events.guest_request(true);
		events.freeze();
		assert(!recover_impact(boot, events.read()));
		auto restarted = with_faults(different, fatal);
		assert(!recover_impact(restarted, 0u));
		assert(recover_impact(restarted, events.read()));
		restarted.front() = static_cast<char>('0' + number(event::failure));
		assert(valid(restarted) && restarted == encode(event::failure, id, "1.4.0.21", fatal, 0, startup));
		assert(!recover_impact(restarted, events.read()));
		events.detach();
		events.begin(nullptr, 5, 2, 2);
		assert(events.request(1, true) != ticket);
		events.returned(ticket, true); // old call cannot complete in a new session
		assert(((events.read() >> 6) & 7) == unsigned(motor::starting));
		events.returned(events.active(), false);
		assert(((events.read() >> 6) & 7) == unsigned(motor::rejected));
		events.detach();
		game_code = 0;
		events.guest_request(true);
		assert(!events.request(1, true) && !events.read());
	}
	const auto v25 = encode(event::interrupted, id, "0.1.35.25", 2048, 0, startup);
	const auto old = "4|" + id + "|0.1.35.24|0|0|75,541,0,61,0,0,0,2345,5120,0,104,0,0,19,19,0,0,0,0";
	assert(valid(old) && valid(v25));
	assert(!valid(v25 + ";" + old.substr(old.rfind('|') + 1)));
	assert(!valid(old + ",1,2,3,4,5,6,7,8,9"));
	assert(!valid(old.substr(0, old.size() - 1) + "2"));
	assert(!valid(v25 + ",file"));
	assert(recovered_faults("·! SYS: SPU Runtime: 6 workers\n·F PAT: bad patch\n", "", "") == 0);
	assert(recovered_faults("·F {SPU} Compilation failed\n", "", "") == (fatal | spu));
	assert(recovered_faults("", "DXGI_ERROR_DEVICE_REMOVED", "") == (device_lost | graphics));
	assert(recovered_faults("", "", "heap guard: out of memory: details") == (heap_error | memory_error));
	assert(with_faults(v25, 5) == encode(event::interrupted, id, "0.1.35.25", 2053, 0, startup));
	assert(with_faults(old, fatal).find("|0.1.35.24|1|0|") != std::string::npos);
	assert(with_faults("4|bad", 1) == "4|bad");
	assert(with_faults(body, 1) == body);
	{
		// Exercise the full incident size bound after adding a signature,
		// native marker, STOP and SPURS bits to an already dense history.
		detector dense;
		dense.current.fill(UINT32_MAX);
		dense.current[17] = 2;
		dense.current[18] = 1;
		for (unsigned i = 12; i; --i)
		{
			auto row = dense.current;
			row[0] -= i;
			dense.remember(row);
		}
		dense.current[11] = dense.current[12] = 0;
		site_sample full{};
		full.fill(UINT32_MAX);
		std::fill_n(full.begin(), 16, (11u << 24) | 0xffffffu);
		full[16] = 239;
		full[18] = full[22] = full[33] = 255;
		full[20] = full[21] = 10;
		full[32] = full[38] = 4;
		full[34] = 2;
		const auto packed = encode(event::interrupted, id, "65535.65535.65535.65535", 0, UINT32_MAX, dense, &full);
		const auto expanded = with_faults(packed, report_mask, native_fault::guard, zero_stop_seen | spurs_seen);
		assert(valid(expanded) && expanded.size() == 4049 && std::count(expanded.begin(), expanded.end(), ';') == 12);
	}
	assert(incident_version(v25) == "0.1.35.25");
	assert(incident_version("bad").empty());
	assert(incident_version(encode(event::test, id, "0.1.35.62", 0, 0, detector{})).empty());
	{
		const auto make = [&](event kind, const site_sample* sites = nullptr)
		{
			return encode(kind, id, "1.4.0.4", 0, 0, startup, sites);
		};
		const auto plain = make(event::interrupted);
		const auto previous = make(event::previous);
		const auto test = make(event::test);
		for (unsigned code = 1; code <= 4; ++code)
		{
			game_code = code;
			site_sample expected{};
			expected[32] = code;
			for (auto kind : {event::stall, event::recovery, event::failure, event::interrupted})
			{
				const auto wire = make(kind);
				assert(valid(wire) && wire == make(kind, &expected));
				assert(wire.ends_with("," + std::to_string(code) + ",0,0,0,0,0,0"));
			}
			assert(make(event::previous) == previous && make(event::test) == test);
		}
		auto captured = last_sites({});
		game_code = 0;
		assert(make(event::interrupted) == plain && captured[32] == 4);
		const auto labeled = make(event::interrupted, &captured);
		assert(valid(labeled) && labeled.ends_with(",4,0,0,0,0,0,0"));
		assert(with_faults(labeled, fatal, native_fault::execution).ends_with(",4,0,0,0,0,0,0"));
		captured[32] = 5;
		assert(!valid(make(event::interrupted, &captured)));
	}

	const auto bookmark = id + "|4200";
	assert(recovery_offset(v25, bookmark) == 4200);
	assert(recovery_offset(v25, id + "|0") == 0);
	assert(!recovery_offset(body, bookmark));
	assert(!recovery_offset("4|bad", bookmark));
	assert(!recovery_offset(v25, std::string(32, 'c') + "|4200"));
	for (const char* invalid : {"", "-1", "01", "18446744073709551616", "12x", "12|34", "file"})
		assert(!recovery_offset(v25, id + "|" + invalid));
	{
		// Two games shared the process. The previous fatal, device loss
		// and shutdown timeout must not contaminate the new interruption.
		const auto prior = std::string(32, 'c');
		const std::string old_log = "·! UWPIncident: Session " + prior +
			"\n·F PPU: bad_alloc\n·E SYS: Stopping emulator took too long\n";
		const auto prefix = old_log + "·! UWPIncident: Session " + id;
		assert(!session_log_start(prefix, id));
		assert(!session_log_start(prefix + "0\n", id));
		assert(!session_log_start(prefix + "\n", prior));
		const auto clean = prefix + "\r\n·! SYS: Ready\n";
		const auto start = session_log_start(clean, id);
		assert(start && *start == prefix.size() + 2);
		assert(session_log_start(prefix + "\n", id) == prefix.size() + 1);
		assert(!session_faults(std::string_view(clean).substr(*start)).bits);
		const auto crashed = clean + "·E RSX: VK_ERROR_OUT_OF_HOST_MEMORY\n·F SYS: Stopping emulator took too long\n";
		const auto found = session_faults(std::string_view(crashed).substr(*start));
		assert((found.bits & (fatal | memory_error | stop_timeout | ppu)) == (fatal | memory_error | stop_timeout));
		assert(((found.bits >> 22) & 31u) == 18u);
		std::optional<std::uint64_t> mesa;
		const std::string old_mesa = "DXGI_ERROR_DEVICE_REMOVED\n";
		const auto extended = bookmark + "|m=" + std::to_string(old_mesa.size());
		assert(recovery_offset(v25, extended, &mesa) == 4200 && mesa == old_mesa.size());
		assert(!tail_bytes(old_mesa.size(), *mesa, 65536));
		assert(!tail_bytes(1, *mesa, 65536));
		assert(tail_bytes(999999, *mesa, 65536) == 65536);
		const auto driver = old_mesa + "VK_ERROR_OUT_OF_DEVICE_MEMORY\n";
		const auto bytes = tail_bytes(driver.size(), *mesa, 65536);
		assert(recovered_faults({}, std::string_view(driver).substr(driver.size() - bytes), {}) == (memory_error | graphics));
		assert(recovery_offset(v25, bookmark + "|m=0", &mesa) == 4200 && mesa == 0);
		assert(recovery_offset(v25, bookmark, &mesa) == 4200 && !mesa);
		assert(!recovery_offset(v25, prior + "|10|m=22", &mesa) && !mesa);
		for (const char* invalid : {"", "02", "-1", "x", "0|m=1", "18446744073709551616"})
			assert(!recovery_offset(v25, bookmark + "|m=" + invalid, &mesa) && !mesa);
	}

	detector queue;
	observation q{};
	q.pending = 2;
	queue.tick(1, q, false, false);
	assert(queue.current[17] == 2);
	q.pending = 0;
	queue.tick(2, q, false, false);
	assert(queue.current[17] == 2);
	++q.frame;
	queue.tick(3, q, false, false);
	assert(queue.current[17] == 0);
	q.pending = 1;
	queue.tick(4, q, false, false);
	assert(queue.current[17] == 1);
	queue.tick(5, q, true, false);
	assert(queue.current[17] == 0);

	// No carry-over of activity once a frame and Present advance. Keep
	// the observation gap separate from time since the last sampled frame.
	using namespace std::chrono_literals;
	detector snapshots;
	observation live{};
	live.busy = 2;
	live.saver = 5;
	live.frame = live.present = 10;
	poll_timer timer;
	const auto origin = poll_timer::clock::time_point{};
	timer.mark(poll_stage::sleep, origin + 60s);
	live.finish_poll(timer, true);
	assert(live.poll_seconds == 0);
	snapshots.tick(1, live, false, false);
	assert(snapshots.current[12] == 2);
	{
		event_retry retry;
		{
			event_retry second;
			assert(event_retries.load() == 2);
		}
		live.retrying = event_retries.load() != 0;
		uwp_rsx::activity submit(uwp_rsx::queue_submits);
		uwp_rsx::activity present(uwp_rsx::shell_presents);
		assert(uwp_rsx::active_waits() == 18);
		uwp_rsx::activity dma(uwp_rsx::dma_waits);
		uwp_rsx::activity readback(uwp_rsx::readback_waits);
		uwp_rsx::activity copy(uwp_rsx::shell_copies);
		live.waits = uwp_rsx::active_waits();
		assert(live.waits == 31);
		timer.mark(poll_stage::sleep, origin + 60500ms);
		timer.mark(poll_stage::probe, origin + 61s);
		live.finish_poll(timer, false);
		snapshots.tick(2, live, false, false);
		assert(snapshots.current[12] == 2);
		snapshots.tick(3, live, false, false);
		auto busy = poll_context::decode(snapshots.current[12]);
		assert(busy.busy == 2 && busy.waits == 31 && busy.saver == 5 && busy.retrying);
		assert(!busy.seconds && busy.stage == poll_stage::none);
	}
	assert(!uwp_rsx::active_waits());
	assert(event_retries.load() == 0);
	live.retrying = false;
	live.waits = uwp_rsx::active_waits();
	timer.mark(poll_stage::marker, origin + 84s);
	timer.mark(poll_stage::sleep, origin + 84500ms);
	timer.mark(poll_stage::probe, origin + 85s);
	live.finish_poll(timer, false);
	++live.main;
	snapshots.tick(27, live, false, false);
	const auto gap = poll_context::decode(snapshots.current[12]);
	assert(gap.busy == 2 && gap.saver == 5 && !gap.waits && !gap.retrying);
	assert(gap.seconds == 24 && gap.stage == poll_stage::marker && snapshots.current[4] == 0);
	const auto wire = encode(event::interrupted, id, "0.1.35.80", 2048, 0, snapshots);
	assert(valid(wire));
	assert(with_faults(wire, memory_error).find("|2052|0|") != std::string::npos);
	std::cout << wire << '\n';
	timer.mark(poll_stage::sleep, origin + 85500ms);
	live.finish_poll(timer, false);
	++live.frame;
	++live.present;
	snapshots.tick(28, live, false, false);
	assert(snapshots.current[12] == 2);
	assert(snapshots.history.back()[12] == gap.encode());
	timer.mark(poll_stage::sleep, origin + 300s);
	live.finish_poll(timer, false);
	snapshots.tick(243, live, true, false);
	assert(snapshots.current[12] == 2);
	constexpr auto clipped = poll_context::decode(poll_context{70000,32,17,300,poll_stage::sleep}.encode());
	static_assert(clipped.busy == 2047 && !clipped.waits && clipped.saver == 1 && clipped.seconds == 127 && !clipped.retrying);

	// Repeat the .80 monitor gap with actual producer timestamps. The UI
	// ticked only once immediately after the last sample. A pure counter
	// comparison would misreport the UI as freshly responsive at t=409.
	detector timeline;
	observation beats{};
	beats.frame = beats.present = beats.main = beats.overlay = 500;
	beats.stamps = {390000, 389000, 389990, 389990, 389000, 0};
	assert(timeline.tick(390, beats, false, false) == event::none);
	poll_timer delayed{};
	delayed.mark(poll_stage::probe, origin + 390s);
	delayed.reset();
	delayed.mark(poll_stage::sleep, origin + 408500ms);
	delayed.mark(poll_stage::probe, origin + 409s);
	beats.finish_poll(delayed, false);
	++beats.main;
	++beats.overlay;
	main_beat.beat(408996);
	overlay_beat.beat(390010);
	enter_shell(shell_phase::frame_lock, 390020);
	beats.stamps.main = main_beat.read();
	beats.stamps.overlay = overlay_beat.read();
	beats.stamps.shell = shell_beat.read();
	beats.gated = 3;
	beats.fence = true;
	assert(timeline.tick(409, beats, false, false) == event::none);
	assert(timeline.current[2] == 20 && timeline.current[4] == 0 && timeline.current[5] == 18 && timeline.current[6] == 20);
	assert(timeline.current[12] == 308281344); // .80 poll encoding unchanged
	auto host = host_context::decode(timeline.current[11]);
	assert(host.gated == 3 && host.phase == shell_phase::frame_lock && host.phase_seconds == 18);
	assert(host.longest_seconds == 18 && host.fence && !host.flush && !host.lifecycle_bits);
	beats.flush = true;
	beats.fence = false;
	delayed.mark(poll_stage::sleep, origin + 410s);
	beats.finish_poll(delayed, false);
	assert(timeline.tick(410, beats, false, false) == event::none);
	host = host_context::decode(timeline.current[11]);
	assert(!host.fence && host.flush && host.phase_seconds == 19 && !host.longest_seconds);
	assert(timeline.current[12] == 0);
	constexpr auto max_host = host_context::decode(host_context{5000, true, true, shell_phase::present, 60, 600, 7, native_fault::other}.encode());
	static_assert(max_host.gated == 2047 && max_host.phase == shell_phase::present && max_host.phase_seconds == 31 &&
		max_host.longest_seconds == 31 && max_host.lifecycle_bits == 3 && max_host.fault == native_fault::other);

	// Both lifecycle signals can arrive before the monitor next wakes.
	// Mark them even when suspension was never observed in a poll, without
	// calling a known OS pause a stall or letting it extend the next gap.
	lifecycle_edge(true);
	lifecycle_edge(false);
	beats.transitions = lifecycle.load();
	delayed.mark(poll_stage::sleep, origin + 550s);
	beats.finish_poll(delayed, false);
	assert(timeline.tick(550, beats, false, false) == event::none);
	assert(host_context::decode(timeline.current[11]).lifecycle_bits == 3);
	assert(timeline.current[2] == 0 && timeline.current[6] == 0);
	assert(poll_context::decode(timeline.current[12]).seconds == 127);
	auto previous_transition = beats.transitions;
	lifecycle_edge(true);
	lifecycle_edge(false);
	beats.transitions = lifecycle.load();
	assert(beats.transitions != previous_transition && (beats.transitions & 3) == 3);
	delayed.mark(poll_stage::sleep, origin + 660s);
	beats.finish_poll(delayed, false);
	assert(timeline.tick(660, beats, false, false) == event::none);
	delayed.mark(poll_stage::sleep, origin + 661s);
	beats.finish_poll(delayed, false);
	assert(timeline.tick(661, beats, false, false) == event::none && timeline.current[2] == 1);
	++beats.frame;
	++beats.present;
	beats.stamps.frame = beats.stamps.present = beats.stamps.now = 662000;
	assert(timeline.tick(662, beats, false, false) == event::none);
	assert(timeline.current[11] == (3u << 26 | 3u)); // no stale phase or waits
	assert(timeline.current[12] == 0);

	// Allow only the fixed exception categories. No addresses, paths or
	// free text from the native guard log can reach a report.
	assert(read_native_fault("native fault: access\n") == native_fault::access);
	assert(read_native_fault("native fault: execution\n") == native_fault::execution);
	assert(read_native_fault("native fault: stack\n") == native_fault::stack);
	assert(read_native_fault("native fault: other\n") == native_fault::other);
	assert(read_native_fault("native fault: terminate\n") == native_fault::terminate);
	assert(read_native_fault("native fault: terminate\nextra") == native_fault::none);
	assert(read_native_fault("heap guard: canary: block 0") == native_fault::guard);
	assert(recovered_faults("", "", "heap guard: out of memory: new of 4096 bytes") == (fatal | memory_error | heap_error));
	assert(read_native_fault("native fault: stack") == native_fault::none);
	assert(!recovered_faults("", "", "native fault: stack\nextra"));
	assert(recovered_faults("", "", "native fault: execution\n") == fatal);
	assert(recovered_faults("·E RSX: Vulkan device lost, the renderer will be replaced: Timeout event (VK_TIMEOUT)\n", "", "") == (graphics | device_lost));
	assert(!recovered_faults("·E RSX: VK_TIMEOUT\n", "", ""));
	const auto interrupted = encode(event::interrupted, id, "0.1.35.81", rsx_queue_busy, 987, timeline);
	{
		const auto suffix = fatal_suffix(fatal | spu, spurs_seen | zero_stop_seen);
		const auto saved = interrupted + std::string(suffix.begin(), suffix.end());
		std::string current;
		assert(!recover_signal(current, interrupted, native_fault::none).bits && current.empty());
		assert(!recover_signal(current, saved.substr(0, saved.size() - 1), native_fault::none).bits && current.empty());
		const auto signal = recover_signal(current, saved, native_fault::none);
		assert(current == interrupted && signal.bits == (fatal | spu) && signal.spu_bits == 3);
		current[2] = current[2] == 'a' ? 'b' : 'a';
		assert(!recover_signal(current, saved, native_fault::none).bits);
		current.clear();
		recover_signal(current, interrupted, native_fault::terminate);
		assert(current == interrupted);
	}
	{
		clear_sites();
		at(lane::draw, unit::draw, 2, 1480);
		auto before = last_sites({});
		at(lane::draw, unit::draw, 3, 1490);
		auto after = last_sites(before);
		assert((after[0] & 65535) == 1490 && (after[8] & 65535) == 1480);
		for (unsigned op = 66; op <= 83; ++op)
		{
			const auto channel = op < 78 ? lane::draw : op == 78 ? lane::submit : lane::display;
			const auto file = op < 78 ? unit::draw : op == 78 ? unit::present : unit::main;
			at(channel, file, op, 1456);
			const auto marked = last_sites(after, 3u << 16);
			const auto slot = static_cast<unsigned>(channel);
			assert(((marked[slot] >> 16) & 255u) == op && marked[slot + 8] == after[slot]);
			assert(valid(encode(event::interrupted, id, "1.4.0.2", 0, 0, timeline, &marked)));
		}
		const auto evidence = encode(event::interrupted, id, "1.4.0.2", 0, 0, timeline, &after);
		assert(valid(evidence) && !valid(evidence + ",0"));
		auto legacy = evidence;
		for (int i = 0; i < 6; ++i) legacy.resize(legacy.rfind(','));
		assert(valid(legacy)); // 60-field game label
		legacy.resize(legacy.rfind(','));
		assert(valid(legacy) && !valid(legacy + ",5") && !valid(legacy + ",-1") && !valid(legacy + ",LBP"));
		for (int i = 0; i < 12; ++i) legacy.resize(legacy.rfind(','));
		assert(valid(legacy));
		const unsigned shape = 7u | (3u << 8) | (15u << 16);
		const auto one = live_call.enter(71, 1456, shape, 42, 120, 80, 65536, 300, 400, {28, 2, 0, 275, 41, 3});
		const auto entered = last_sites(after, 0, 410);
		assert(entered[26] == one && entered[28] == 10);
		const auto blocked = last_sites(entered, 0, 3400);
		assert(blocked[20] == 7 && blocked[21] == 3 && blocked[22] == 15 && blocked[23] == 42 && blocked[24] == 120);
		assert(!blocked[25] && blocked[26] == one && blocked[27] == one && blocked[28] == 3000);
		assert(blocked[29] == 80 && blocked[30] == 65536 && blocked[31] == 300);
		assert(blocked[33] == 28 && blocked[34] == 2 && !blocked[35] && blocked[36] == 275 && blocked[37] == 41 && blocked[38] == 3);
		const auto stalled = encode(event::interrupted, id, "1.4.0.5", 0, 0, timeline, &blocked);
		for (unsigned i : {33u, 34u, 38u})
		{
			auto bad = blocked;
			bad[i] = i == 33 ? 256u : i == 34 ? 3u : 5u;
			assert(!valid(encode(event::interrupted, id, "1.4.0.5", 0, 0, timeline, &bad)));
		}
		assert(valid(stalled));
		std::cout << stalled << '\n';
		for (unsigned i = 20; i <= 22; ++i)
		{
			auto bad = blocked;
			bad[i] = i == 22 ? 256u : 11u;
			assert(!valid(encode(event::interrupted, id, "1.4.0.4", 0, 0, timeline, &bad)));
		}
		live_call.leave(one);
		assert(!last_sites(blocked)[26] && !last_sites(blocked)[33]);
		const auto two = live_call.enter(71, 1456, shape, 6, 121, 81, 65536, 301, 3500);
		const auto changed = last_sites(blocked, 0, 3499);
		assert(changed[25] == 1 && changed[26] == two && two != one && changed[27] == one && !changed[28]);
		++live_call.serial;
		assert(!last_sites(changed)[26]);
		std::cout << evidence << '\n';
		auto annotated = with_faults(evidence, fatal, native_fault::terminate);
		assert(valid(annotated) && annotated != evidence && annotated.ends_with(evidence.substr(evidence.rfind(',') - 8)));
		after[0] = 0xff001234;
		assert(!valid(encode(event::failure, id, "1.4.0.2", fatal, 0, timeline, &after)));
		clear_sites();
		assert(!last_sites({})[0]);
	}
	auto tagged = with_faults(interrupted, fatal, native_fault::execution);
	timeline.current[11] |= 2u << 28;
	assert(tagged == encode(event::interrupted, id, "0.1.35.81", rsx_queue_busy | fatal, 987, timeline));
	assert(valid(tagged) && with_faults(tagged, fatal, native_fault::execution) == tagged);
	assert(with_faults(old, fatal, native_fault::stack) == with_faults(old, fatal));
	assert(with_faults(body, fatal, native_fault::access) == body);
	assert(with_faults("4|bad", fatal, native_fault::stack) == "4|bad");
	beats.fault = native_fault::stack;
	assert(timeline.tick(663, beats, false, true) == event::failure);
	assert(host_context::decode(timeline.current[11]).fault == native_fault::stack);

	// One terminal incident for a .94 SPURS failure, with the launch ID
	// shared by boot, gameplay and log counters. Ignore near matches.
	assert(fatal_signature("SPU", "Compilation failed.", "MwyCellSpursKernel") == ((1u << 27) | (14u << 22)));
	assert(fatal_signature("SPU", "Unknown STOP code: 0x1730 (op=...)") == ((2u << 27) | (15u << 22)));
	assert(fatal_signature("SPU", "Unknown STOP code: 0x17301 (op=...)") == ((2u << 27) | (2u << 22)));
	assert(fatal_signature("PPU", "Compilation failed") == ((3u << 27) | (31u << 22)));
	assert(fatal_signature("SPU", "vkCreateShaderModule") == ((4u << 27) | (14u << 22)));
	assert((recover_first_fatal("·F {SPU MwyCellSpursKernel} Compilation failed.\n").bits & signature_mask)
		== ((1u << 27) | (14u << 22)));
	constexpr auto stop_message = "Thread terminated due to fatal error: Unknown STOP code: 0x0 (op=0x0, Out_MBox=empty)";
	constexpr auto prefix = "{SPU[0x12345678] Thread (CellSpursKernel0) [0x3f9b0]}";
	assert(spu_failure_context("Unknown STOP code: 0x01 (op=0x0,") == 0);
	assert(spu_failure_context("Unknown STOP code: 0x0 (op=0x01,") == 0);
	assert(spu_failure_context(stop_message) == zero_stop_seen);
	assert(spu_failure_context("SPU runtime", prefix) == spurs_seen);
	observation caught{};
	caught.gated = 2;
	caught.busy = 7;
	caught.spu_detail = spu_failure_context(stop_message, prefix);
	assert(caught.spu_detail == (zero_stop_seen | spurs_seen));
	detector incident;
	assert(incident.tick(1, caught, false, false) == event::none);
	assert(incident.current[11] == 2 && incident.current[12] == 7);
	const auto before = encode(event::interrupted, id, "0.1.35.94", 0, 0, incident);
	assert(incident.tick(1, caught, false, true) == event::failure);
	assert(host_context::decode(incident.current[11]).zero_stop);
	assert(poll_context::decode(incident.current[12]).spurs);
	assert(incident.current[11] == 0x80000002u && incident.current[12] == 0x80000007u);
	const auto fatal_wire = encode(event::failure, id, "0.1.35.94", fatal | spu, 0, incident);
	assert(valid(fatal_wire) && fatal_wire.starts_with("3|" + id + "|0.1.35.94|513|0|"));
	assert(fatal_wire.find("CellSpursKernel") == fatal_wire.npos && fatal_wire.find("0x3f9b0") == fatal_wire.npos);
	assert(incident.tick(2, caught, false, true) == event::none);
	const auto enriched = with_faults(before, fatal, native_fault::none, caught.spu_detail);
	assert(valid(enriched) && enriched.substr(1) == fatal_wire.substr(1));
	const auto combined = with_faults(enriched, fatal, native_fault::stack);
	assert(valid(combined) && combined.find(",2952790018,2147483655,") != combined.npos);
	assert(valid(with_faults(old, fatal, native_fault::none, caught.spu_detail)));
	std::cout << fatal_wire << '\n';
	// Subsequent emulation errors must not obscure the first fatal
	// operation. Preserve the prior non-fatal evidence independently.
	flags.store(rsx_queue_busy);
	record_fatal("SPU", stop_message, prefix, caught.spu_detail);
	const auto first_failure = flags.load();
	assert((first_failure >> 27) == 1 && ((first_failure >> 22) & 31) == 1);
	record_fatal("RSX", "vkCreateShaderModule VK_ERROR_OUT_OF_DEVICE_MEMORY", {}, 0);
	assert((flags.load() & signature_mask) == (first_failure & signature_mask));
	assert((flags.load() & (rsx_queue_busy | spu | memory_error | fatal)) == (rsx_queue_busy | spu | memory_error | fatal));
	const auto report = encode(event::failure, id, "0.1.35.98", flags.load(), 0, incident);
	assert(valid(report) && report.find("Kernel") == report.npos && report.find("0x") == report.npos);
	assert(!valid(encode(event::failure, id, "0.1.35.98", first_failure & ~fatal, 0, incident)));
	assert(!valid(encode(event::failure, id, "0.1.35.98", fatal | (1u << 22), 0, incident)));
	assert(!valid(encode(event::failure, id, "0.1.35.98", fatal | (1u << 27), 0, incident)));
	const auto stamped = with_faults(before, first_failure);
	assert(valid(stamped) && with_faults(stamped, fatal | fatal_signature("RSX", "VK_TIMEOUT")) == stamped);
	assert(fatal_signature("RSX", "vkCreateShaderModule VK_ERROR_OUT_OF_DEVICE_MEMORY") == ((4u << 27) | (6u << 22)));
	assert(fatal_signature("PPU", "Access violation writing location 0x123") == ((3u << 27) | (4u << 22)));
	const auto replay = recover_first_fatal("·E SPU: noise\n·F PAT: bad patch\n"
		"·F {SPU CellSpursKernel0} Unknown STOP code: 0x0 (op=0x0, Out_MBox=empty)\n·F RSX: VK_ERROR_DEVICE_LOST\n");
	assert(replay.spu_bits == (zero_stop_seen | spurs_seen));
	assert(replay.bits == (fatal | spu | (1u << 27) | (1u << 22)));
	assert(!recover_first_fatal("·E RSX: VK_TIMEOUT\n·F PAT: invalid patch\n").bits);
	assert(valid(with_faults(before, replay.bits, native_fault::none, replay.spu_bits)));
	flags.store(0);
	std::cout << report << '\n';

	// Reproduce the .97 LBP2 timing. The marker jumped from second 449
	// to 479 even though the final frame arrived around second 458.
	// Inject synthetic waits and a short memory spike to test retention.
	detector interrupted_game;
	observation run{};
	run.work.limit_mib = 5120;
	for (number sec = 300; sec <= 458; ++sec)
	{
		run.frame = run.present = 11196 + (sec > 449 ? (sec - 449) * 28 : 0);
		run.main = run.overlay = sec;
		run.work.used_mib = sec == 365 ? 4179 : 3670;
		run.waits = sec == 458 ? 5u : 0u;
		run.flush = sec == 458;
		run.saver = sec == 458 ? 2u : 0u;
		const instant ms = sec * 1000ull;
		run.stamps = {ms, ms, ms, ms, ms, (ms << 3) | number(shell_phase::waiting_frame)};
		assert(interrupted_game.tick(sec, run, false, false) == event::none);
	}
	const auto early = interrupted_game.checkpoint();
	assert(early[0] == 458 && host_context::decode(early[11]).flush);
	assert(poll_context::decode(early[12]).waits == 5 && poll_context::decode(early[12]).saver == 2);
	assert(interrupted_game.current[12] == 0);
	run.frame = run.present = 11456;
	run.stamps = {479350, 458100, 459000, 459000, 458100, (459000ull << 3) | number(shell_phase::waiting_frame)};
	run.work.used_mib = 3663;
	run.waits = run.saver = 0;
	run.flush = false;
	run.poll_seconds = run.longest_seconds = 20;
	run.longest_stage = poll_stage::sleep;
	assert(interrupted_game.tick(479, run, false, false) == event::none);
	const auto end = interrupted_game.checkpoint();
	assert(end[2] == 21 && end[4] == 20 && end[5] == 20 && end[6] == 21);
	assert(!host_context::decode(end[11]).flush && !poll_context::decode(end[12]).waits);
	assert(host_context::decode(end[11]).longest_seconds == 20 && poll_context::decode(end[12]).seconds == 20);
	const auto capture = encode(event::interrupted, id, "0.1.35.98", rsx_queue_busy, 0, interrupted_game);
	assert(valid(capture) && std::count(capture.begin(), capture.end(), ';') == 12);
	assert(capture.find("365,11196,") != capture.npos && capture.find(",4179,5120,") != capture.npos);
	assert(capture.find(";458,11448,") < capture.find(";479,11456,"));
	assert(capture.find(";479,11456,") != capture.npos);
	std::cout << capture << '\n';
	// A new game, pause or lifecycle change must not import a stale wait.
	interrupted_game = detector{};
	run.waits = 31;
	run.work.used_mib = 1142;
	run.poll_seconds = run.longest_seconds = 0;
	run.longest_stage = poll_stage::none;
	interrupted_game.tick(0, run, true, false);
	assert(interrupted_game.checkpoint()[12] == 0 && interrupted_game.peak_memory[7] == 0);
	run.transitions = 3;
	interrupted_game.tick(1, run, false, false);
	assert(interrupted_game.checkpoint()[12] == 0);
	run.waits = 0;
	interrupted_game.tick(2, run, false, false);
	const auto clean = encode(event::interrupted, id, "0.1.35.98", 0, 0, interrupted_game);
	assert(valid(clean) && clean.find("4179,5120") == clean.npos);
}
