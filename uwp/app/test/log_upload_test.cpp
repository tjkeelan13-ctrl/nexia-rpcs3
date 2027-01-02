#include "uwp_log_upload.h"
#include <cassert>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>

namespace
{
	std::string line(std::string_view at, std::string_view text, char level = '!')
	{
		return std::string("\xc2\xb7") + level + " " + std::string(at) + " " + std::string(text) + "\r\n";
	}
	std::size_t validate(const std::string& data, bool exit)
	{
		assert(data.starts_with(uwp_log_upload::header));
		assert(data.back() == '\n');
		const auto rows = data.substr(uwp_log_upload::header.size());
		assert(rows.find_first_not_of("0123456789,\n") == std::string::npos);
		std::istringstream s(rows);
		std::string row;
		std::size_t count = 0;
		while (std::getline(s, row))
		{
			std::istringstream r(row);
			assert(std::count(row.begin(), row.end(), ',') == 7);
			std::uint64_t fields[8]{};
			for (auto& n : fields)
			{
				std::string t;
				assert(std::getline(r, t, ',') && !t.empty());
				n = std::stoull(t);
			}
			assert(fields[0] <= 54 && ((fields[0] == 0) == (count == 0)));
			if (fields[0] >= 46) assert(!fields[1] && !fields[5] && !fields[6]);
			assert(fields[4] <= fields[3] && fields[5] <= fields[6] && fields[7] == static_cast<unsigned>(exit));
			assert(++count <= 4096);
		}
		return count;
	}
}

int main(int argc, char** argv)
{
	using uwp_log_upload::csv;
	using uwp_log_upload::first_driver_error;
	constexpr auto first = "MESA: error: dzn: CreatePipelineState for a pipeline variant failed: 0x80070057 (strip cut 2)\r\n"
		"dzn: CreatePipelineState for a graphics pipeline failed: 0x8007000e\n";
	assert(first_driver_error(first) == 0x80070057u);
	assert(first_driver_error("dzn: CreatePipelineState for a graphics pipeline failed: 0x8007000e\n") == 0x8007000eu);
	assert(!first_driver_error("dzn: CreatePipelineState for a graphics pipeline failed: 0xdeadbeef\n"
		"dzn: CreatePipelineState for a graphics pipeline failed: 0x8007000e extra\n"
		"dzn: CreatePipelineState for a pipeline variant failed: 0x80070057 (strip cut 3)\n"
		"dzn: ID3D12GraphicsCommandList::Close failed: 0x887a0005"));

	std::uint32_t hints{};
	const std::string first_pso = "MESA: error: dzn: CreatePipelineState for a graphics pipeline failed: 0x80070057\n";
	const std::string blend_ok = "MESA: error: dzn:   retry with no blend: 0x00000000\n";
	assert(first_driver_error(first_pso + blend_ok + first_pso +
		"MESA: error: dzn:   retry with no pixel shader: 0x00000000\n", &hints) == 0x80070057u);
	assert(hints == ((7u << 24) | (220u << 16) | 8u));
	assert(first_driver_error(first_pso + "dzn:   retry with no flags: 0x80070057\n", &hints));
	assert(hints == ((7u << 24) | (221u << 16) | 1u));
	assert(!first_driver_error(blend_ok, &hints) && !hints);
	using uwp_log_upload::rejected_pixel_stage;
	const std::string without_ps = "MESA: error: dzn:   retry with no pixel shader: 0x00000000\r\n";
	const std::string sample = first_pso +
		"dzn:   retry with only root signature, VS, topology: 0x00000000\n"
		"dzn:   retry with only root signature, VS, PS, topology, RT formats: 0x80070057\n" + without_ps;
	assert(rejected_pixel_stage(sample));
	assert(first_driver_error(sample, &hints) == 0x80070057u && (hints & 65535u) == 0x4080u);
	assert(!rejected_pixel_stage(first_pso + blend_ok));
	assert(!rejected_pixel_stage(without_ps));
	assert(!rejected_pixel_stage(first + without_ps));
	assert(!rejected_pixel_stage(sample + first_pso));
	assert(!rejected_pixel_stage(sample + "MESA: error: dzn: ID3D12GraphicsCommandList::Close failed: 0x887a0005\n"));
	assert(!rejected_pixel_stage(sample.substr(0, sample.size() - 1)));
	assert(!rejected_pixel_stage("dzn: CreatePipelineState for a graphics pipeline failed: 0x8007000e\n" + without_ps));
	assert(!rejected_pixel_stage("dzn: CreatePipelineState for a pipeline variant failed: 0x80070057 (strip cut 2)\n" + without_ps));
	assert(!rejected_pixel_stage(sample + "dzn:   retry with no flags: 0x8007000e\n"));
	static_assert(uwp_log_upload::columns == 8);
	assert(csv({}, false) == std::string(uwp_log_upload::header) + "0,0,0,0,0,0,0,0\n");
	std::string text = line("0:00:02.123000","SYS: private heading password=98413283", 'E');
	text += line("0:00:02.234000","UWPUI: UWP: booting 'D:/private'");
	text += line("0:00:03.123456","{RSX Worker 2} RSX: Add program (vp id = 98413283, fp id = 98413283)");
	text += line("0:00:03.148420","{RSX Worker 2} RSX: VK: graphics pipeline took 0.127s (1 pipelines, 0.127s total)");
	text += line("0:00:04.000000","{RSX.W1} RSX: VK: graphics pipeline took 1.218s (98413283 pipelines, 12.220s total)");
	text += line("0:00:04.096000","SYS: UWP: app memory 4.125 GB of 5.000 GB (running)");
	text += line("0:00:04.140000","RSX: UWP VRAM: heap 0: blocks 1152 MB, used 802 MB, budget 1228 MB | pools MB: foo | texture cache 120 MB (33 unreleased), surface cache 2 MB | 6 descriptor pools | 312 pipelines (92 evicted)");
	text += line("0:00:04.150000","RSX: UWP pipelines: async requests=176 spare jobs=14 peak outstanding before dispatch=26 skipped draws none=1 even=2 odd=3 both=4 other=23420");
	text += line("0:00:04.190000","RSX: UWP optimizer: 1 waiting, no compiler running, target 192, retired 48 cold pipelines");
	text += line("0:00:04.280000","RSX: UWP optimizer: 1 waiting, no compiler running, target 256, retired 48 cold pipelines");
	text += line("0:00:04.330000","ppu_loader: UWP SPU MLAA: Fast, SPU-98413283, existing patch entries=0");
	text += line("0:00:04.340000","RSX: UWP: saved the pipeline cache (11924 KB, 357 pipelines made this session) in 361407 ms (7 ms getting it, 69 ms checking it, 361330 ms writing it, 1 ms committing it) on LocalState");
	text += line("0:00:04.450000","SYS: UWP PPU poll timing (30 s): 365 us inside LV2 sleep handoff, 35 deadlines reached in handoff, 1002343 zero yields sampled (1/16), 50983 pending");
	text += line("0:00:04.550000","RSX: UWP: pipeline cache: loaded 11859 KB from C:/Users/98413283");
	text += line("0:00:04.650000","{SPU Worker 1} SPU: SPU on-demand compile [0x04d70] took 0.012s (64 compiles, 0.000s total)");
	text += line("0:00:04.680000","UWPPRESENT:  30.0 fps avg, frame interval avg 33.4 ms max 57.0 ms, RSX readback handoff 0.01 ms, pixel copy 0.47 ms");
	text += line("0:00:04.790000","SYS: UWP stall: frames resumed after 6.71s");
	text += line("0:00:05.400000","{TID: 10} RSX: Something private <98413283>", 'W');
	text += line("0:00:06.400000","{TID: 10} RSX: Something private <98413283>", 'W');
	text += line("0:00:06.555000","RPCN: RSX: VK: graphics pipeline took 98413283s (64 pipelines, 0s total)");
	text += line("0:00:06.600000","someuser: My token is 98413283");
	text += line("0:00:06.700000","RSX: UWP pipelines: async requests=98413283x spare jobs=14 peak outstanding before dispatch=26 skipped draws none=0 even=0 odd=0 both=0 other=23430");
	text += line("0:00:06.900000","SYS: UWP: app memory 18446744073709551615.777 GB of 5.000 GB (running)");
	text += line("0:00:06.988000","{unclosed brace SYS: UWP: app memory 4.125 GB of 5.000 GB (running)");
	text += line("0:77:00.252000","SYS: UWP: app memory 4.125 GB of 5.000 GB (running)");
	text += line("0:40:00.000000","RSX: UWP: the pipeline cache saver is stuck writing the file (181395 ms), leaving it to finish in the background", 'W');
	text += line("0:40:00.123000","SYS: UWP: compile waits for memory (3.80 GB of 5.00 GB in use, 0 jobs running)", 'W');
	text += "\xc2\xb7! 0:40:00.456000 SYS: UWP: compile waits for memory (";
	const auto report = csv(text, true);
	assert(validate(report, true) > 20);
	assert(report.find("98413283") == std::string::npos);
	for (const auto pattern : {
		"1,3166,2,2,1,5400,6400,1","5,889,1,1,1,3123,3123,1","7,914,1,127,127,3148,3148,1",
		"8,1766,1,1218,1218,4000,4000,1","9,1956,2,96,48","10,2397889,1,1,1","11,1862,1,4224,4224",
		"12,1906,1,802,802","13,1906,1,1228,1228","14,1906,1,120,120","15,1906,1,312,312","16,1906,1,92,92",
		"17,1916,1,176,176","18,1916,1,14,14","19,1916,1,26,26","20,1916,1,23430,23430",
		"25,2316,1,11859,11859","26,2106,1,361407,361407","27,2397766,1,181395,181395","28,2556,1,6710,6710",
		"30,2416,1,12,12","31,2096,1,1,1","33,2446,1,57000,57000","35,2216,1,1002343,1002343"})
	{
		if (report.find(std::string("\n") + pattern) == std::string::npos)
		{
			std::cerr << "Missing: " << pattern << "\n" << report;
			return 1;
		}
	}
	const auto unknown = csv(line("0:00:00.123000", "SYS: UWP: unknown field 5555"), false);
	assert(unknown == std::string(uwp_log_upload::header) + "0,0,1,1,1,123,123,0\n");
	std::string worst;
	const auto times = [](int x) { return std::to_string(x / 10) + std::to_string(x % 10); };
	for (int i = 0; i != 3600; ++i)
		worst += line("0:" + times(i / 60) + ":" + times(i % 60) + ".010000", "RSX: error", 'E');
	assert(validate(csv(worst, false), false) == 1 + 2 * 61);
	const auto extra = csv(line("0:00:00.100000", "RSX: UWP: gameplay pipeline queue: 424 claimed, 52 by helpers, 63 from beyond first 64, 11 normal priority, peak 180 waiting, longest queue wait 123.7 ms") +
		line("0:00:00.200000", "RSX: UWP VRAM: heap 0: blocks 512 MB, used 450 MB, budget 1228 MB | pools MB: system 256 | texture cache 7 MB (2 unreleased), surface cache 11 MB | 1 descriptor pools, 8 sets, 30 descriptors, recent sets reused 20 / 36 changed tables since last report | 459 pipelines (16 evicted)") +
		line("0:00:00.300000", "RSX: UWP: last local pipeline snapshot saved (15000 KB)"), true);
	assert(extra.find("38,0,1,63,63,") != std::string::npos);
	assert(extra.find("41,0,1,124,124,") != std::string::npos);
	assert(extra.find("42,100,1,20,20,") != std::string::npos);
	assert(extra.find("44,200,1,1,1,") != std::string::npos);
	// Xbox Dozen diagnostics have no timestamps. Aggregate them independently
	// of core bins and never include driver-supplied text or result codes.
	const std::string mesa =
		"MESA: warning: dzn: PSO variant made at draw time: 0.1 ms (compiled)\r\n"
		"MESA: warning: dzn: PSO variant made at draw time: 1204.5 ms (compiled, not in the PSO library)\n"
		"MESA: warning: dzn: PSO variant made at draw time: 2.7 ms (from the PSO library)\n"
		"MESA: error: dzn: CreatePipelineState for a pipeline variant failed: 0x80070057 (strip cut 0)\n"
		"MESA: error: dzn: CreatePipelineState for a pipeline variant failed: 0x80070057 (strip cut 1)\n"
		"MESA: error: dzn: CreatePipelineState for a pipeline variant failed: 0x80070057 (strip cut 2)\n"
		"MESA: error: dzn: CreatePipelineState for a graphics pipeline failed: 0x887a0005\n"
		"MESA: error: dzn: ID3D12GraphicsCommandList::Close failed: 0x887a0005\r\n"
		"dzn: ID3D12GraphicsCommandList::Reset failed: 0x887a0005 (list type 0)\n"
		"dzn: ID3D12CommandAllocator::Reset failed: 0x8007000e\n";
	const auto drivers = csv(text, true, mesa);
	assert(validate(drivers, true) == validate(report, true) + 9);
	assert(drivers == report +
		"46,0,2,1204600,1204500,0,0,1\n"
		"47,0,1,2700,2700,0,0,1\n"
		"48,0,1,1,1,0,0,1\n"
		"49,0,1,1,1,0,0,1\n"
		"50,0,1,1,1,0,0,1\n"
		"51,0,1,1,1,0,0,1\n"
		"52,0,1,1,1,0,0,1\n"
		"53,0,1,1,1,0,0,1\n"
		"54,0,1,1,1,0,0,1\n");
	assert(csv({}, false, mesa + mesa).ends_with("54,0,2,2,1,0,0,0\n"));
	assert(csv(mesa, false) == csv({}, false));
	assert(csv(text, true,
		"C:/private/98413283 MESA: error: dzn: ID3D12GraphicsCommandList::Close failed: 0x887a0005\n"
		"dzn: PSO variant made at draw time: 12345678.9 ms (compiled)\n"
		"dzn: PSO variant made at draw time: 1.25 ms (compiled)\n"
		"dzn: PSO variant made at draw time: 3.1 ms (compiled) token=98413283\n"
		"dzn: CreatePipelineState for a pipeline variant failed: 0x80070057 (strip cut 3)\n"
		"dzn: ID3D12GraphicsCommandList::Close failed: 0x00000000\n"
		"dzn: ID3D12GraphicsCommandList::Close failed: 0x8007\n"
		"dzn: ID3D12GraphicsCommandList::Close failed: 0x80070057") == report);
	if (argc > 1)
	{
		std::ifstream file(argv[1], std::ios::binary);
		assert(file);
		const std::string source{std::istreambuf_iterator<char>(file), {}};
		const auto summary = csv(source, true);
		validate(summary, true);
		std::cout << summary;
	}
}
