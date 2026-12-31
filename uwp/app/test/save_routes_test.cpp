#include "uwp_save_routes.h"
#include <cassert>
#include <string>
#include <thread>
#include <vector>

using namespace uwp_save_routes;

static void check_paths()
{
	uwp_profiles::begin({1, 10});
	reset_session();
	const auto parse = [](std::string_view path)
	{
		return identify(2, "BCUS98372", path);
	};
	const auto base = "/dev_hdd0/game/BCUS98245_USER10";
	const auto progress = parse(std::string(base) + "/USRDIR/littlefart709");
	const auto creations = parse(std::string(base) + "/USRDIR/bigfart4");
	const auto host = parse("/dev_hdd0/game/BCUS98372_USER1/USRDIR/littlefart10");
	const auto other = parse("/dev_hdd0/game/BCUS98372_USER101/USRDIR/bigfart10");
	assert(progress.user == 10 && progress.alias && progress.little);
	assert(creations.user == 10 && creations.alias && !creations.little);
	assert(host.user == 1 && !host.alias && host.little);
	assert(other.user == 101 && !other.alias && !other.little);
	assert(identify(1, "BCUS98208", "/dev_hdd0/game/BCUS98148_USER00000002/USRDIR/littlefart0").user == 2);
	assert(identify(3, "BCUS98362", "/dev_hdd0/game/BCUS98362_USER99999999/USRDIR/littlefart111111").user == 99999999);
	assert(snapshot(false) == report{});

	identify(2, "BCUS98372", base, true).note(checked | missing_directory | created);
	host.transfer(false, 100, 100);
	other.transfer(true, 100, 16);
	progress.transfer(true, 100, 50);
	creations.transfer(false, 512, 512);
	creations.note(synced_after_write);
	progress.transfer(false, 100, 99); // cannot count a partial write as a completed transfer
	const auto mask = checked | missing_directory | created | little_read | big_write | synced_after_write | transfer_error;
	assert(activity_for(1) == little_write && activity_for(10) == static_cast<word>(mask));
	assert(activity_for(101) == big_read && !activity_for(0));
	assert(progress_updates(1) == 1 && progress_updates(10) == 0 && progress_updates(101) == 0);
	const report expected{little_write | (word(mask | big_read) << 16),
		word(mask) | (word(p2_configured | alternate_sku | other_nonhost) << 16)};
	assert(snapshot(false) == expected && snapshot(true) == expected && snapshot(false) == report{});
	assert(activity_for(10) == static_cast<word>(mask));

	for (auto bad : {
		"/dev_hdd1/game/BCUS98372_USER1/USRDIR/littlefart1",
		"/dev_hdd0/game/BCUS98372_USER1/USRDIR/littlefart1.bak",
		"/dev_hdd0/game/BCUS98372_USER1/USRDIR/else/littlefart1",
		"/dev_hdd0/game/BCUS98372_USER1/USRDIR/littlefart1/bigfart1",
		"/dev_hdd0/game/BCUS98372_USER1/USRDIR/../bigfart1",
		"/dev_hdd0/game/BCUS98372_USER0/USRDIR/bigfart1",
		"/dev_hdd0/game/BCUS98372_USER1a/USRDIR/bigfart1",
		"/dev_hdd0/game/BCUS98372_USER100000000/USRDIR/bigfart1",
		"/dev_hdd0/game/BCUS98148_USER10/USRDIR/littlefart1",
		"/dev_hdd0/game/_GDATA_1801/USRDIR/littlefart1",
		"/dev_hdd0/game/BCUS98372_USER/USRDIR/littlefart1",
		"/dev_hdd0/game/BCUS98372_USER00000001/USRDIR/littlefart",
		"/dev_hdd0/game/BCUS98372_USER1/PARAM.SFO"})
	{
		const auto r = parse(bad);
		assert(!r.user);
		r.note(little_write);
	}
	assert(!identify(4, "BCUS98372", "/dev_hdd0/game/BCUS98372_USER1/USRDIR/littlefart1").user);
	assert(!snapshot(false)[0] && snapshot(true)[1] == ((p2_configured | unresolved_path) << 16));
	reset_session();
	assert(!activity_for(10));
	progress.transfer(true, 0, 0);
	progress.transfer(true, 14, 0); // ordinary EOF
	assert(snapshot(true) == report{});
	progress.transfer(true, 14, 0, true);
	assert(snapshot(true)[0] == (word{transfer_error} << 16));
	assert(!activity_for(1));
	for (unsigned i = 0; i < 70000; ++i) remember(10, little_rename);
	assert(progress_updates(10) == 65535 && !progress_updates(1) && !activity_for(11));
	reset_session();
	assert(!progress_updates(10));

	// Real API events stay distinct from live profile transfers.
	savedata(1, true);
	savedata(10, false);
	savedata(10, true);
	selection(10);
	selection(0, true);
	assert(snapshot(false)[0] == 0);
	assert(snapshot(true)[1] >> 16 == (p2_configured | host_savedata | nonhost_savedata | p2_savedata |
		nonhost_load | p2_load | native_p2 | native_nonhost | fallback_used | fallback_cancel | native_cancel));
}

static void check_existing()
{
	static_assert(reusable_root("BCUS98372", "BCUS98245", 0));
	static_assert(reusable_root("BCUS98372", "BCUS98372", 0));
	static_assert(!reusable_root("BCUS98372", "BCUS98245_USER", 0));
	static_assert(!reusable_root("BCUS98372", "BCUS98245/../OTHER", 0));
	static_assert(!reusable_root("BCUS98245", "BCUS98245", 0));
	static_assert(!reusable_root("BCUS98372", "BCUS98245_USER3", 2));
	static_assert(!reusable_root("BCUS98372", "BCUS98245_USER3/../OTHER", 3));
	static_assert(reusable_root("BCUS98372", "BCUS98245_USER00000003", 3));
	static_assert(!reusable_root("BCUS98362", "BCUS98362_USER1", 1));
	const auto guest = identify(2, "BCUS98372", "/dev_hdd0/game/BCUS98245_USER3", true);
	assert(guest.user == 3 && reusable_root("BCUS98372", "BCUS98245_USER3", guest.user));
	struct entry { std::string name; bool is_directory; };
	struct dir : std::vector<entry>
	{
		bool valid = true;
		explicit operator bool() const { return valid; }
	};
	dir root, content;
	assert(!empty_game_data_stage(root, content));
	root.push_back({".", true});
	root.push_back({"..", true});
	root.push_back({"USRDIR", true});
	assert(empty_game_data_stage(root, content));
	content.push_back({"littlefart1", false});
	assert(!empty_game_data_stage(root, content));
	content.clear();
	content.valid = false;
	assert(!empty_game_data_stage(root, content));
	content.valid = true;
	root.back().is_directory = false;
	assert(!empty_game_data_stage(root, content));
	root.back().is_directory = true;
	root.push_back({"other", false});
	assert(!empty_game_data_stage(root, content));
	uwp_profiles::begin({1, 10, 3});
	reset_session();
	game_data_events.fetch_or(reused_directory);
	route{1}.note(little_write | synced_after_write);
	guest.note(little_write | synced_after_write);
	route{10}.note(little_read);
	route{10}.note(open_error);
	snapshot(true);
	assert(incident_summary() == 0x01010102u);
	reset_session();
	assert(!incident_summary());
}

static void check_metadata()
{
	metadata_update update;
	assert(!update.needed(true));
	update.mark();
	assert(update.needed(true) && !update.needed(false));
	update.reset();
	assert(!update.needed(true));

	struct pending
	{
		struct writer
		{
			bool valid = false, short_write = false;
			unsigned calls = 0;
			explicit operator bool() const { return valid; }
			std::size_t write(const void*, std::size_t size)
			{
				++calls;
				return short_write ? size - 1 : size;
			}
		} file;
		unsigned commits = 0;
		bool success = true, overwrite = false;
		bool commit(bool replace)
		{
			++commits;
			overwrite = replace;
			return success;
		}
	} temp;
	const std::array<unsigned char, 4> bytes{1, 2, 3, 4};
	assert(!publish_metadata(temp, bytes, true) && !temp.file.calls && !temp.commits);
	temp.file.valid = true;
	temp.file.short_write = true;
	assert(!publish_metadata(temp, bytes, true) && temp.file.calls == 1 && !temp.commits);
	temp.file.short_write = false;
	temp.success = false;
	assert(!publish_metadata(temp, bytes, true) && temp.commits == 1);
	temp.success = true;
	assert(publish_metadata(temp, bytes, false) && !temp.overwrite);
	assert(publish_metadata(temp, bytes, true) && temp.overwrite);
}

static void check_staging()
{
	constexpr auto root = "D:/Games/dev_hdd0/game/_GDATA_123";
	static_assert(inside_stage(root, "D:/Games/dev_hdd0/game/_GDATA_123/USRDIR/littlefart2"));
	static_assert(inside_stage(root, "D:\\Games\\dev_hdd0\\game\\_GDATA_123\\USRDIR\\littlefart2"));
	static_assert(inside_stage("D:/folder/", "D:/folder/input"));
	static_assert(!inside_stage(root, "D:/Games/dev_hdd0/game/_GDATA_1234/USRDIR/littlefart2"));
	static_assert(!inside_stage(root, "D:/Games/dev_hdd0/game/BCUS98245_USER2/USRDIR/littlefart2"));
	static_assert(!inside_stage(root, root));
	static_assert(!inside_stage("", "/game"));
}

static void check_fallback()
{
	uwp_profiles::begin({1, 10, 42});
	uwp_profiles::reset_links(true);
	std::vector<unsigned> offered{1, 10, 42};
	auto c = uwp_profiles::choose(UINT32_MAX, offered, 10, 2);
	assert(!c.automatic && fallback_owner(c, 2, offered) == 10);
	assert(fallback_owner(c, 2, std::array{1, 42}) == 0);
	assert(fallback_owner(c, 3, offered) == 0);
	assert(fallback_owner(c, 0, offered) == 0);
	uwp_profiles::clear_join(1);
	assert(fallback_owner(c, 2, offered) == 0);
	c = uwp_profiles::choose(1, offered, 11, 2);
	assert(fallback_owner(c, 2, offered) == 0);
	c = uwp_profiles::choose(UINT32_MAX, offered, 12, 2);
	assert(uwp_profiles::complete_choice(c, 42));
	c = uwp_profiles::choose(1, offered, 13, 2);
	assert(c.automatic && fallback_owner(c, 2, offered) == 42);
	assert(fallback_owner(c, 2, std::array{1, 10}) == 0);
	uwp_profiles::reset_links(false);
	assert(!fallback_owner(c, 2, offered));
	c = uwp_profiles::choose(0, offered, 14);
	assert(fallback_owner(c, 0, offered) == 1);
	assert(fallback_owner(c, 0, std::array{10, 42}) == 0);
}

static void check_concurrent()
{
	reset_session();
	std::array<std::thread, 8> workers;
	for (word i = 0; i < workers.size(); ++i)
		workers[i] = std::thread([i]
		{
			for (word u = 1; u <= 16; ++u)
				for (word k = 0; k < 256; ++k) route{u}.note(1u << i);
		});
	for (auto& worker : workers) worker.join();
	for (word u = 1; u <= 16; ++u) assert(activity_for(u) == 255);
	route{17}.note(little_write);
	assert(!activity_for(17) && activity_for(1) == 255);
	assert(snapshot(true)[0] == 0x08ff00ff);
}

int main()
{
	check_paths();
	check_existing();
	check_metadata();
	check_staging();
	check_fallback();
	check_concurrent();
}
