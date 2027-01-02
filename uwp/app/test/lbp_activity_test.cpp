#include "uwp_watchdog.h"
#include "uwp_lbp_activity.h"
#include <cassert>
#include <string_view>

int main()
{
	using namespace uwp_save_routes;
	using namespace uwp_gameplay;
	assert(std::string_view(uwp_lbp_activity::describe(little_write)) == "Progress file updated");
	assert(std::string_view(uwp_lbp_activity::describe(big_write)) == "Content file updated");
	assert(std::string_view(uwp_lbp_activity::describe(transfer_error | little_read)) == "File error seen");
	assert(std::string_view(uwp_lbp_activity::describe(missing_file)) == "No file activity seen");
	uwp_profiles::begin({1, 20});
	for (word title = 1; title <= 3; ++title)
	{
		reset_session();
		route{1, true}.transfer(false, 20, 20);
		route{20, true}.transfer(true, 10, 10);
		assert(uwp_lbp_activity::status_for(1).find("Progress file changes 1") != std::string::npos);
		const auto observed = snapshot(false);
		assert(observed[0] == (little_write | (word{little_read} << 16)));
		assert(observed[1] == (little_read | (word{p2_configured} << 16)));
		assert(uwp_lbp_activity::summary().find("P2 Read only so far") != std::string::npos);
		row result{};
		result[523] = title;
		result[351] = 0x4e320900u | title;
		if (title >= 2) { result[351] |= 0x2000u; result[388] = 1280u | (720u << 12); }
		if (title == 3) { result[351] |= 0x1200u; result[390] = 1; }
		const auto original = result;
		assert(uwp_lbp_activity::pack(result, observed));
		assert(!uwp_lbp_activity::pack(result, observed));
		assert(result[392] == observed[0] && result[393] == observed[1]);
		result[351] &= ~0x4000u;
		result[392] = result[393] = 0;
		assert(result == original);
		for (auto index : {387, 392, 393})
		{
			auto conflict = original;
			conflict[index] = 2;
			const auto before = conflict;
			assert(!uwp_lbp_activity::pack(conflict, observed) && conflict == before);
		}
		std::fill_n(result.begin(), 340, UINT32_MAX);
		assert(!uwp_lbp_activity::pack(result, observed));
		uwp_gameplay::window w{};
		w.data[26] = 720;
		const auto saved = uwp_diagnostics::game_code.exchange(title);
		w.add(33'333, 0, 0, {}, {});
		uwp_diagnostics::game_code = saved;
		const auto report_window = [&] {
			auto r = w.summarize(4);
			uwp_window_detail::totals::pack32(r, title, {1});
			return r;
		};
		auto gap = report_window();
		gap[387] = 500;
		w.automatic(gap, true);
		assert(!(gap[351] & 0x4000u) && snapshot(false) == observed);
		auto view = report_window();
		w.automatic(view, false);
		assert(view[392] == observed[0] && view[393] == observed[1] && snapshot(false) == observed);
		auto sent = report_window();
		w.automatic(sent, true);
		assert(sent[392] == observed[0] && sent[393] == observed[1] && snapshot(false) == report{});
		assert(activity_for(20) == little_read);
		const auto body = uwp_diagnostics::encode_gameplay(std::string(32, 'a'), "1.4.0.39", sent);
		assert(uwp_diagnostics::valid(body) && std::count(body.begin(), body.end(), ',') == 567);
	}
	for (unsigned title : {0u, 4u, 5u, 6u})
	{
		row unrelated{};
		unrelated[523] = title;
		unrelated[351] = 0x4e320000 | title;
		assert(!uwp_lbp_activity::pack(unrelated, {1, 2}));
	}
	reset_session();
	assert(!activity_for(20) && !activity_for(1));
}
