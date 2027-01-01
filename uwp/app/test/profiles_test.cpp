#include "uwp_profile_store.h"
#include "uwp_lbp_rejoin.h"
#include "uwp_savedata.h"
#include "uwp_manual_save.h"
#include <cassert>
#include <filesystem>
#include <fstream>
#include <vector>

namespace fs = std::filesystem;
struct disk
{
	bool directory(const std::string& path) const { return fs::is_directory(path); }
	bool file(const std::string& path) const { return fs::is_regular_file(path); }
	bool absent(const std::string& path) const { return !fs::exists(path); }
	std::string fail_mkdir;
	bool mkdir(const std::string& path) const { return path != fail_mkdir && fs::create_directory(path); }
	bool rename_dir(const std::string& from, const std::string& to) const
	{
		if (!absent(to)) return false;
		std::error_code ec;
		fs::rename(from, to, ec);
		return !ec;
	}
	bool plain_dir(const std::string& path) const
	{
		std::error_code ec;
		return fs::is_directory(fs::symlink_status(path, ec)) && !ec;
	}
	bool fail_remove{};
	bool remove_tree(const std::string& path) const
	{
		std::error_code ec;
		return !fail_remove && plain_dir(path) && fs::remove_all(path, ec) && !ec;
	}
	std::vector<std::string> subdirs(const std::string& path) const
	{
		std::vector<std::string> names;
		if (directory(path))
			for (const auto& entry : fs::directory_iterator(path))
				if (entry.is_directory()) names.push_back(entry.path().filename().string());
		return names;
	}
	std::optional<std::string> read(const std::string& path, size_t max) const
	{
		if (!file(path) || fs::file_size(path) > max) return {};
		std::ifstream stream(path);
		return std::string(std::istreambuf_iterator<char>(stream), {});
	}
	bool write(const std::string& path, const std::string& data, bool replace) const
	{
		return (replace || absent(path)) && (std::ofstream(path) << data).good();
	}
};

struct save_disk : disk
{
	bool full{}, change_source{}, fail_publish{}, fail_switch{}, fail_rollback{};

	std::optional<std::vector<uwp_savedata::file>> files(const std::string& dir) const
	{
		std::vector<uwp_savedata::file> out;
		for (const auto& entry : fs::directory_iterator(dir))
		{
			if (entry.is_symlink() || !entry.is_regular_file()) return {};
			out.push_back({entry.path().filename().string(), entry.file_size(),
				static_cast<std::int64_t>(entry.last_write_time().time_since_epoch().count())});
		}
		return out;
	}

	bool valid_sfo(const std::string& dir, const std::string& folder) const
	{
		// The shell checks the SAVEDATA_DIRECTORY value in the real PSF.
		return read(dir + "/PARAM.SFO", 31) == folder;
	}

	bool copy_checked(const std::string& src, const std::string& dst, const uwp_savedata::file& info) const
	{
		if (full)
		{
			write(dst, "partial", false);
			return false;
		}
		if (!fs::copy_file(src, dst)) return false;
		fs::last_write_time(dst, fs::last_write_time(src));
		if (change_source && info.name == "PARAM.SFO")
			write(fs::path(src).parent_path().string() + "/NEW.DAT", "new", false);
		return read(src, info.size) == read(dst, info.size);
	}

	bool rename_dir(const std::string& from, const std::string& to) const
	{
		if (fail_publish && from.find("/.writing-") != std::string::npos) return false;
		if (to.ends_with("/savedata/GAME") && (fail_rollback ||
			(fail_switch && from.find("/.writing-") != std::string::npos))) return false;
		return disk::rename_dir(from, to);
	}
};

static void test_savedata(const std::string& root)
{
	uwp_savedata::store<save_disk> data{{}, root + "savedata/", root + "archive/"};
	const auto save = data.live + "GAME";
	const auto group = data.archive + "GAME";
	const auto progress = save + "/PLAY.DAT";
	const auto read = [&](const std::string& name) { return data.disk.read(name, 256); };
	fs::create_directories(save);
	fs::create_directories(data.archive);
	assert(data.list_saves().empty() && !data.backup("GAME").success);
	std::ofstream(save + "/PARAM.SFO") << "OTHER";
	assert(!data.backup("GAME").success && data.list_saves().empty());
	std::ofstream(save + "/PARAM.SFO") << "GAME";
	std::ofstream(progress) << "first";
	std::ofstream(save + "/EMPTY");
	std::ofstream(save + "/COSTUME.DAT", std::ios::binary).write("abc\0xyz", 7);
	// A real automatic and manual slot under the same title remain
	// individually visible. A later save replaces the same slot in place.
	const std::string auto_slot = "BCUS98119-AUTOSAVE";
	const auto automatic = data.live + auto_slot;
	fs::create_directory(automatic);
	std::ofstream(automatic + "/PARAM.SFO") << auto_slot;
	std::ofstream(automatic + "/LEVEL.DAT") << "one";
	assert(data.list_saves().size() == 2 && data.list_backups().empty());
	std::ofstream(automatic + "/LEVEL.DAT") << "second";
	const auto refreshed = data.list_saves();
	assert(refreshed.size() == 2);
	const auto it = std::find_if(refreshed.begin(), refreshed.end(), [&](const auto& e){ return e.folder == auto_slot; });
	assert(it != refreshed.end() && !it->slot && it->bytes == auto_slot.size() + 6);
	assert(data.backup(auto_slot).success && data.list_backups().size() == 1);
	fs::remove_all(data.archive + auto_slot);
	fs::remove_all(automatic);
	const auto live = data.list_saves();
	assert(live.size() == 1 && live[0].folder == "GAME" && !live[0].slot && live[0].bytes == 16);
	for (const auto& name : {"", "..", "a/b", "a\\b", "a:b", "abc.", ".writing-7", "con", "Lpt1", "bad name"})
	{
		assert(!data.backup(name).success && !data.restore(name, 1).success);
	}
	assert(!data.restore("GAME", 0).success && !data.restore("GAME", 1).success);
	assert(!uwp_savedata::number("01") && !uwp_savedata::number("4294967296"));
	assert(!uwp_savedata::valid_name("nul.DAT", false) && !uwp_savedata::valid_name("..", false));
	fs::create_directory(save + "/NESTED");
	assert(!data.backup("GAME").success);
	fs::remove(save + "/NESTED");
	fs::create_symlink(progress, save + "/LINK");
	assert(!data.backup("GAME").success);
	fs::remove(save + "/LINK");
	fs::create_directory_symlink(save, data.live + "ALIAS");
	assert(data.list_saves().size() == 1 && !data.backup("ALIAS").success);
	fs::remove(data.live + "ALIAS");

	// Fail before publication on a short write or changing source.
	data.disk.full = true;
	assert(!data.backup("GAME").success && data.list_backups().empty() && !fs::exists(group + "/.writing-1"));
	data.disk.full = false;
	data.disk.change_source = true;
	assert(!data.backup("GAME").success && data.list_backups().empty());
	data.disk.change_source = false;
	fs::remove(save + "/NEW.DAT");
	data.disk.fail_publish = true;
	assert(!data.backup("GAME").success && data.list_backups().empty());
	data.disk.fail_publish = false;
	assert(read(progress) == "first");

	const auto a = data.backup("GAME");
	assert(a.success && a.slot == 1 && read(group + "/1/PLAY.DAT") == "first");
	const auto b = data.list_backups();
	assert(b.size() == 1 && b[0].slot == 1 && b[0].modified == live[0].modified && b[0].bytes == 16);
	assert(read(group + "/1/COSTUME.DAT") == std::string("abc\0xyz", 7));
	assert(read(group + "/1/EMPTY") == "");
	std::ofstream(progress) << "second";
	const auto second = data.backup("GAME");
	assert(second.success && second.slot == 2 && read(group + "/1/PLAY.DAT") == "first");
	std::ofstream(progress) << "third";
	data.disk.full = true;
	assert(!data.restore("GAME", 1).success && read(progress) == "third");
	data.disk.full = false;
	data.disk.fail_switch = true;
	assert(!data.restore("GAME", 1).success && read(progress) == "third");
	assert(data.list_backups().size() == 2 && !fs::exists(group + "/3"));
	data.disk.fail_switch = false;
	const auto restored = data.restore("GAME", 1);
	assert(restored.success && restored.slot == 3 && read(progress) == "first");
	assert(read(group + "/3/PLAY.DAT") == "third" && read(group + "/2/PLAY.DAT") == "second");
	const auto backups = data.list_backups();
	assert(backups.size() == 3 && backups[0].slot == 3 && backups[2].slot == 1);

	// A failed rollback keeps the old live folder in a numbered slot.
	// A subsequent restore can recover it even if there is no live save.
	data.disk.fail_rollback = true;
	const auto interrupted = data.restore("GAME", 2);
	assert(!interrupted.success && interrupted.slot == 4 && !fs::exists(save));
	assert(read(group + "/4/PLAY.DAT") == "first");
	data.disk.fail_rollback = false;
	const auto recovered = data.restore("GAME", 4);
	assert(recovered.success && !recovered.slot && read(progress) == "first");
	fs::create_directory(group + "/.writing-5");
	std::ofstream(group + "/.writing-5/PARAM.SFO") << "GAME";
	assert(data.list_backups().size() == 4 && data.backup("GAME").slot == 6);
	assert(read(group + "/.writing-5/PARAM.SFO") == "GAME");
	fs::create_directory_symlink(group + "/1", group + "/7");
	assert(data.list_backups().size() == 5 && !data.restore("GAME", 7).success);
	fs::remove(group + "/7");
	fs::rename(group, group + "-hold");
	fs::create_directory_symlink(group + "-hold", group);
	assert(data.list_backups().empty() && !data.restore("GAME", 1).success && !data.backup("GAME").success);
	assert(read(progress) == "first" && read(group + "-hold/2/PLAY.DAT") == "second");
}

namespace pad_checks
{
	using namespace uwp_couch;
	struct reading
	{
		std::uint16_t wButtons{};
		std::uint8_t bLeftTrigger{}, bRightTrigger{};
		std::int16_t sThumbLX{}, sThumbLY{}, sThumbRX{}, sThumbRY{};
		bool operator==(const reading&) const = default;
	};

	void player_one()
	{
		std::array<bool, ports> live{};
		const std::array<bool, 1> one{true};
		const std::array<bool, 2> two{true, true};
		for (const auto* id : {L"changed", L""})
		{
			reconnect pads;
			pads.playing = true;
			pads.ids = {L"one", L"two"};
			const auto plan = pads.place(live, one, {id}, 1000);
			assert(plan[0].port == 0 && plan[0].replacement && !plan[0].returning);
			assert(pads.ids[0] == id && pads.ids[1] == L"two");
		}

		reconnect pads;
		pads.playing = true;
		pads.ids = {L"one", L"two"};
		// Never move a returning guest to P1 in the middle of play.
		assert(pads.place(live, one, {L"two"}, 1010)[0].port == 1);
		const auto plan = pads.place(live, two, {L"extra", L"one"}, 1020);
		assert(plan[1].port == 0 && plan[1].returning);
		assert(plan[0].port == 2 && !plan[0].returning);
		for (unsigned mask = 0; mask < (1u << ports); ++mask)
		{
			unsigned count = 0, last = ports;
			for (unsigned i = 0; i < ports; ++i)
			{
				live[i] = (mask & (1u << i)) != 0;
				if (live[i]) { ++count; last = i; }
			}
			assert(reconnect::sole_guest(live) == (count == 1 && last ? last : ports));
		}
	}

	void release_controls()
	{
		input_gate gate;
		constexpr unsigned cross = 0x1000, start = 0x10, select = 0x20, combo = start | select;
		const auto read = [&](reading g, unsigned port = 0, bool allowed = true)
		{
			gate.apply(port, g, combo, allowed);
			return g;
		};
		// Attach with a drifting stick and depressed trigger. A fresh
		// button must work even if the pad never returns to full neutral.
		gate.require_release(0);
		assert(read({0, 31, 0, 9001}) == reading{});
		for (unsigned n = 0; n < 500; ++n)
		{
			const std::uint16_t pressed = n % 2 ? cross : start;
			assert(read({pressed, 31, 0, 9001}) == reading{pressed});
		}
		assert((read({cross, 31, 31, -12000, 13000}) == reading{cross, 0, 31, -12000, 13000}));
		assert(read({}) == reading{});
		assert((read({0, 92, 0, 13000}) == reading{0, 92, 0, 13000}));

		gate.set_menu(true);
		const reading held{cross, 255, 255, 30000, -30000, 15000, -15000};
		assert(read(held) == reading{});
		gate.set_menu(false);
		assert(read(held) == reading{});
		assert(read(held) == reading{});
		assert(read({cross | start, 255, 255, 30000, -30000, 15000, -15000}) == reading{start});
		assert(read({combo}) == reading{});
		assert(read({select}) == reading{});
		assert(read({}) == reading{});
		assert(read({select}) == reading{select});
		assert(read(held) == held);
		assert(read({start}, 1) == reading{});
		assert(read({}, 1) == reading{});
		assert(read({combo}, 1, false) == reading{combo});
		assert(read(held, ports) == reading{});
	}
}

static void test_lbp_operators(const uwp_lbp_rows::menu& target, const uwp_lbp_rows::menu& other)
{
	using namespace uwp_lbp_rejoin;
	for (unsigned owner = 1; owner < ports; ++owner)
	for (unsigned actor = 0; actor < ports; ++actor)
	{
		auto state = std::make_unique<session>();
		auto& s = *state;
		ms now = 1000;
		const auto show = [&](const menu& m){ return s.observe(m, now += 33); };
		const auto pad = [&](unsigned p, key k = key::none)
		{
			return s.input(p, k == key::cross, false, k == key::up, k == key::down, false, now);
		};
		const auto first = actor ? owner : 0;
		const auto peer = first ? 0 : owner;
		const auto open = [&](const menu& m)
		{
			s.status(owner, false);
			s.status(owner, true);
			assert(show(m) && show(m));
		};
		const auto close = [&]
		{
			assert(show({}) && !show({}) && !s.players[owner].pending);
		};
		// Every already joined controller can help one new guest.
		// Their own saved routes must remain untouched.
		for (unsigned p = 1; p < ports; ++p)
		{
			if (p == owner) continue;
			s.status(p, true);
			assert(!show(other) && !show(other));
			assert(pad(p, key::cross) == key::none && pad(p) == key::none);
			assert(!show({}) && !show({}) && !s.players[p].pending);
		}
		routes.snapshot(true);
		s.status(owner, true);
		assert(!show(other) && !show(other) && pad(actor, key::down) == key::none);
		assert(pad(actor) == key::none && !show(target) && !show(target));
		assert(pad(actor, key::cross) == key::none && pad(actor) == key::none);
		assert(!show({}) && !show({}));
		const auto& saved = s.players[owner].learned;
		assert(saved.count == 2 && saved.actor == first && matches(saved.rows[1], target.name));
		for (unsigned p = 1; p < ports; ++p)
			if (p != owner) assert(s.players[p].learned.count == 1 && matches(s.players[p].learned.rows[0], other.name));
		const auto expected = 0xc0000000u | (1u << actor) | (1u << (owner + 5));
		assert(routes.snapshot(false) == expected);
		// After release an ignored confirmation can move to the other
		// freshly polled pad once, never to an unrelated helper.
		open(target);
		for (unsigned p = 0; p < ports; ++p) if (p != first) assert(pad(p) == key::none);
		assert(pad(first) == key::cross && pad(first) == key::release);
		for (int frame = 0; frame < 8; ++frame)
		{
			assert(show(target));
			for (unsigned p = 0; p < ports; ++p) assert(pad(p) == key::none);
		}
		assert(show(target));
		for (unsigned p = 0; p < ports; ++p)
			assert(pad(p) == (p == peer ? key::cross : key::none));
		assert(pad(peer) == key::release);
		for (int i = 0; i < 11; ++i) assert(show(target) && pad(first) == key::none && pad(peer) == key::none);
		close();
		const auto combined = expected | (1u << 11) | (1u << (owner + 11)) |
			(1u << (owner + 16)) | (1u << (owner + 21));
		assert(routes.snapshot(false) == combined && routes.snapshot(true) == combined && !routes.snapshot(false));

		// A missing guest poll leaves the first action undelivered.
		open(target);
		for (int i = 0; i < 7; ++i) assert(show(target) && pad(peer) == key::none);
		assert(show(target) && pad(first) == key::none);
		assert(pad(peer) == key::cross && pad(peer) == key::release);
		close();

		// When navigation stalls, the other operator can finish only
		// after the expected destination becomes visible.
		open(other);
		assert(pad(first) == key::down && pad(first) == key::release);
		for (int i = 0; i < 6; ++i) assert(show(other) && pad(peer) == key::none);
		assert(show(other) && pad(first) == key::none && pad(peer) == key::down && pad(peer) == key::release);
		assert(show(target) && show(target) && pad(first) == key::none);
		assert(pad(peer) == key::cross && pad(peer) == key::release);
		close();

		// A clamped end ignores both pads. Reverse on the original one.
		open(other);
		assert(pad(first) == key::down && pad(first) == key::release);
		for (int i = 0; i < 6; ++i) assert(show(other) && pad(peer) == key::none);
		assert(show(other) && pad(peer) == key::down && pad(peer) == key::release);
		for (int i = 0; i < 6; ++i) assert(show(other) && pad(first) == key::none);
		assert(show(other) && pad(peer) == key::none && pad(first) == key::up && pad(first) == key::release);
		assert(show(target) && show(target) && pad(first) == key::cross && pad(first) == key::release);
		close();

		// A busy peer or an old neutral sample grants no authority.
		for (bool busy : {false, true})
		{
			open(target);
			assert(pad(first) == key::cross && pad(first) == key::release);
			assert(show(target) && pad(peer) == key::none);
			for (int i = 0; i < 8; ++i)
			{
				assert(show(target));
				if (busy) assert(s.input(peer, false, false, false, false, true, now) == key::none);
			}
			assert(!s.screen.switched && pad(peer) == key::none);
			assert(pad(first) == key::cross && pad(first) == key::release);
			close();
		}

		// Delayed release, row changes and manual intervention block
		// an otherwise authorized press before it leaves the emulator.
		open(target);
		assert(pad(first) == key::cross);
		for (int i = 0; i < 11; ++i) assert(show(target) && pad(peer) == key::none);
		assert(pad(first) == key::release);
		assert(show(target) && s.screen.transferring);
		assert(!show(other) && pad(peer) == key::none && pad(first) == key::none);
		open(target);
		for (int i = 0; i < 7; ++i) assert(show(target) && pad(peer) == key::none);
		assert(show(target) && s.screen.transferring);
		assert(pad(first, key::cross) == key::none && pad(peer) == key::none && !s.screen.automatic);
		assert(pad(first) == key::none);

		const auto third = owner == 1 ? 2u : 1u;
		open(target);
		assert(pad(third, key::cross) == key::none && !s.screen.automatic);
		assert(pad(first) == key::none && pad(peer) == key::none);
		// Two pending guests cannot claim each other's choice.
		open(target);
		s.status(third, false);
		s.status(third, true);
		assert(pad(first) == key::none && pad(peer) == key::none && !show(target));
		assert(s.players[owner].pending && s.players[third].pending);
	}
	routes.snapshot(true);
	routes.note(route_stage::learned, 0);
	routes.note(route_stage::switched, ports);
	assert(!routes.snapshot(false));
}

static void test_lbp_respawn()
{
	namespace rejoin = uwp_lbp_rejoin;
	using rejoin::key;
	using rejoin::menu;
	// A minimal 16:9 test card. No profile strings, game textures or
	// controller IDs are stored in fixtures.
	std::vector<std::uint8_t> pixels(1280 * 720 * 4);
	const auto box = [&](unsigned x, unsigned y, unsigned w, unsigned h, unsigned rgb)
	{
		for (unsigned j = y; j < y + h; ++j)
		for (unsigned i = x; i < x + w; ++i)
		for (unsigned c = 0; c < 3; ++c)
			pixels[(j * 1280 + i) * 4 + c] = static_cast<std::uint8_t>(rgb >> (8 * c));
	};
	const auto read = [&] { return uwp_lbp_rows::detect(1280, 720, pixels); };
	assert(!read().found);
	box(198, 141, 884, 3, 0xab4eda);
	box(264, 285, 750, 74, 0x9fdc39);
	assert(!read().found);
	for (unsigned x = 340; x < 940; x += 15) box(x, 105, 9, 18, 0xffffff);
	assert(read().found && !read().ready);
	for (unsigned x = 450; x < 550; x += 12) box(x, 313, 6, 18, 0xffffff);
	const menu a = read();
	for (unsigned x = 340; x < 940; x += 15) box(x, 105, 9, 18, 0x99d9ff);
	const auto tinted = read();
	assert(tinted.ready && rejoin::matches(a.heading, tinted.heading));
	for (std::size_t k = 0; k < pixels.size(); k += 4) std::swap(pixels[k], pixels[k + 2]);
	const auto swapped = read();
	assert(swapped.ready && rejoin::matches(a.heading, swapped.heading) && rejoin::matches(a.name, swapped.name));
	for (std::size_t k = 0; k < pixels.size(); k += 4) std::swap(pixels[k], pixels[k + 2]);
	for (unsigned x = 340; x < 940; x += 15) box(x, 105, 9, 18, 0xffffff);
	box(491, 313, 5, 18, 0xffffff);
	const menu b = read();
	box(521, 313, 6, 18, 0xffffff);
	const menu c = read();
	box(921, 105, 9, 18, 0xffffff);
	const menu different = read();
	assert(a.ready && b.ready && c.ready && different.ready);
	test_lbp_operators(b, a);
	assert(!rejoin::matches(a.name, b.name) && !rejoin::matches(b.name, c.name));
	assert(!rejoin::matches(c.heading, different.heading));
	assert(!uwp_lbp_rows::detect(1280, 720, std::span(pixels).subspan(1)).found);
	assert(!uwp_lbp_rows::detect(0, 0, {}).found);
	box(440, 300, 130, 43, 0x9fdc39);
	for (unsigned x = 461; x < 550; x += 12) box(x, 313, 6, 18, 0xffffff);
	const auto clean = read();
	box(412, 301, 45, 42, 0xffffff);
	assert(clean.ready && rejoin::matches(read().name, clean.name));

	auto state = std::make_unique<rejoin::session>();
	auto& s = *state;
	rejoin::ms now = 100;
	const auto view = [&](const menu& m) { return s.observe(m, now += 33); };
	const auto pad = [&](unsigned p, key k = key::none)
	{
		return s.input(p, k == key::cross, false, k == key::up, k == key::down, false, now);
	};
	const auto leave = [&]
	{
		s.status(1, false);
		assert(!s.players[1].online && !s.wanted());
		assert(pad(1) == key::none);
		now += 60'000;
		s.status(1, true);
		assert(s.players[1].returning);
	};
	// P2 really chooses the third row once, using the game's own UI.
	s.status(1, true);
	assert(!view(a) && !view(a));
	assert(pad(1, key::down) == key::none && !view(b) && !view(b));
	assert(pad(1, key::down) == key::none && !view(c) && !view(c));
	assert(pad(1, key::cross) == key::none && !view({}) && !view({}));
	assert(!s.wanted() && s.players[1].learned.count == 3);
	assert(!view(c) && !view(c) && pad(1) == key::none);
	for (unsigned i = 0; i < 50; ++i)
	{
		leave();
		menu heading_only{};
		heading_only.heading = different.heading;
		assert(!view(heading_only));
		heading_only.heading = a.heading;
		assert(view(heading_only) && pad(1) == key::none);
		now += 260;
		assert(!view(heading_only) && pad(1) == key::none);
		if (!(i % 2))
		{
			for (const auto& row : {a, b})
			{
				assert(view(row) && pad(1) == key::none && view(row));
				assert(pad(0, key::up) == key::none);
				assert(pad(1) == key::down && pad(1) == key::release);
				assert(view(row) && pad(1) == key::none);
				assert(view({}) && pad(1) == key::none);
			}
		}
		assert(view(c) && view(c));
		assert(s.input(1, false, false, false, false, true, now) == key::none);
		assert(pad(0) == key::none && pad(1) == key::cross);
		assert(pad(1) == key::release && view(c) && pad(1) == key::none);
		assert(view({}) && !view({}) && !s.wanted());
	}

	// The .38 trace showed confirmation, timeout, then an interruption
	// on the same connection. Fades and pause must not rearm a timeout.
	for (bool pause : {false, true})
	{
		leave();
		assert(view(c) && view(c) && pad(1) == key::cross && pad(1) == key::release);
		now += 600;
		assert(!view(c) && !s.players[1].returning && s.players[1].pending);
		assert(!s.players[1].learned.count);
		if (pause) { s.pause(true); s.pause(false); }
		else { assert(!view({}) && !view({})); }
		assert(!view(c) && !view(c) && pad(1) == key::none && pad(0) == key::none);
		assert(!view(a) && !view(a));
		assert(pad(1, key::down) == key::none && !view(b) && !view(b));
		assert(pad(1, key::down) == key::none && !view(c) && !view(c));
		assert(pad(1, key::cross) == key::none && !view({}) && !view({}));
		assert(!s.wanted() && s.players[1].learned.count);
	}

	// A queued Cross must be cancelled if the latest glyph no longer
	// matches the saved choice, even when it resembles the prior frame.
	leave();
	auto close = c, changed = c;
	close.name.strokes[0] ^= 0xfu;
	changed.name.strokes[0] ^= 0xffu;
	assert(rejoin::matches(close.name, c.name) && rejoin::matches(close.name, changed.name));
	assert(!rejoin::matches(changed.name, c.name));
	assert(view(close) && view(close));
	assert(s.input(1, false, false, false, false, true, now) == key::none);
	assert(view(changed) && pad(1) == key::none);
	assert(view(close) && pad(1) == key::none);
	assert(view(close) && pad(1) == key::cross && pad(1) == key::release);
	assert(view({}) && !view({}));

	// A different heading, a transient row, an interrupted menu or an
	// unrelated press must never turn into a confirmation.
	leave();
	assert(view(c) && view(c) && pad(1) == key::cross && pad(1) == key::release);
	for (int i = 0; i < 8; ++i) assert(view(c) && pad(1) == key::none);
	assert(view(c) && pad(1) == key::cross && pad(1) == key::release);
	for (int i = 0; i < 12; ++i) assert(view(c) && pad(1) == key::none);
	assert(view({}) && !view({}) && !s.wanted());
	leave();
	assert(view(c) && view(c) && pad(1) == key::cross && pad(1) == key::release);
	assert(view({}));
	for (int i = 0; i < 10; ++i) assert(view(c) && pad(1) == key::none);
	assert(view({}) && !view({}) && !s.wanted());
	leave();
	assert(view(different) && !view(different) && pad(1) == key::none);
	leave();
	assert(view(a) && view(a) && pad(1) == key::down && pad(1) == key::release);
	assert(view(c) && view(c) && pad(1) == key::none);
	assert(view(b) && view(b) && pad(1) == key::down && pad(1) == key::release);
	assert(view(c) && view(c) && pad(1) == key::cross && pad(1) == key::release);
	assert(view({}) && !view({}));
	leave();
	assert(view(c) && view(c));
	s.pause(true);
	assert(pad(1) == key::none && !view(c));
	s.pause(false);
	assert(view(c) && view(c));
	assert(pad(1, key::up) == key::none && pad(1) == key::none && !view(c));
	leave();
	assert(view(c) && view(c));
	now += 150;
	assert(pad(1) == key::none);
	assert(!view({}) && !view({}) && pad(1) == key::none);
	leave();
	assert(view(a) && view(a) && pad(1) == key::down && pad(1) == key::release);
	now += 600;
	assert(!view(a) && pad(1) == key::none);
	leave();
	s.forget(1);
	s.status(1, true);
	assert(!view(a) && !view(a) && pad(1, key::down) == key::none);
	assert(pad(1, key::cross) == key::none && !view(b) && !view(b));
	assert(!view({}) && !view({}) && !s.players[1].learned.count);
	assert(pad(1) == key::none);
	assert(!view(c) && !view(c) && pad(1) == key::none);
	assert(pad(0, key::cross) == key::none && !view({}) && !view({}));
	leave();
	assert(view(c) && view(c) && pad(1) == key::none && pad(0) == key::cross);
	assert(pad(0) == key::release && view({}) && !view({}));
	leave();
	s.status(2, true);
	assert(!view(c) && !view(c) && pad(0) == key::none && pad(1) == key::none);
	// A one-frame intervening row during a fast manual selection
	// must not strand the returning pad or become the saved target.
	s.forget(2);
	s.forget(1);
	s.status(1, true);
	assert(!view(a) && !view(a));
	assert(pad(1, key::down) == key::none && !view(b) && !view(c) && !view(c));
	assert(pad(1) == key::none && pad(1, key::cross) == key::none && !view({}) && !view({}));
	assert(s.players[1].learned.count == 2 && s.players[1].learned.skipped[0]);
	leave();
	assert(view(a) && view(a) && pad(1) == key::down && pad(1) == key::release);
	assert(view(b) && view(b) && pad(1) == key::down && pad(1) == key::release);
	assert(view(b) && pad(1) == key::none);
	assert(view(c) && view(c) && pad(1) == key::cross && pad(1) == key::release);
	assert(view({}) && !view({}) && !s.wanted());
	leave();
	assert(view(a) && view(a) && pad(1) == key::down && pad(1) == key::release);
	assert(view(different) && !view(different) && pad(1) == key::none);
	// The user picked a name directly or scrolled past unreadable
	// labels. On return LBP highlights a row never in the saved route.
	// Exercise both actors, a clamped list, wrap and an absent profile.
	for (unsigned actor : {0u, 1u})
	{
		s.forget(1);
		s.status(1, true);
		assert(!view(b) && !view(b));
		assert(pad(actor, key::cross) == key::none && pad(actor) == key::none);
		assert(!view({}) && !view({}) && s.players[1].learned.count == 1);
		const auto reopen = [&](const menu& first)
		{
			leave();
			assert(view(first) && view(first) && pad(actor) == key::none);
			assert(view(first) && pad(1-actor) == key::none);
			assert(pad(actor) == key::down && pad(actor) == key::release);
		};
		const auto accept = [&]
		{
			assert(view(b) && pad(actor) == key::none && view(b));
			assert(pad(1-actor) == key::none && pad(actor) == key::cross && pad(actor) == key::release);
			assert(view({}) && !view({}) && !s.wanted());
		};
		reopen(a);
		assert(view({}) && view({}) && pad(actor) == key::none);
		assert(view(c) && view(c) && pad(actor) == key::down && pad(actor) == key::release);
		accept();
		reopen(c);
		for (key expected : {key::down, key::up})
		{
			for (int i = 0; i < 6; ++i) assert(view(c) && pad(actor) == key::none);
			assert(view(c) && pad(actor) == expected && pad(actor) == key::release);
		}
		accept();
		reopen(a);
		assert(view(c) && view(c) && pad(actor) == key::down && pad(actor) == key::release);
		assert(view(a) && !view(a) && pad(actor) == key::none);
		reopen(a);
		assert(view(different) && !view(different) && pad(actor) == key::none);
		reopen(c);
		assert(pad(actor, key::up) == key::none && !view(b) && !view(b) && pad(actor) == key::none);
	}
	rejoin::begin(true, {1, 2, 3, 4, 5, 6});
	assert(rejoin::enabled());
	rejoin::reported(1, true);
	assert(!rejoin::frame(1280, 720, pixels));
	rejoin::begin(false);
	assert(!rejoin::enabled() && !rejoin::current && !rejoin::frame(1280, 720, pixels));
	// No PS3 disconnect callback, no startup mapping and stale status
	// packets on both edges. Hardware must still despawn and rejoin.
	const std::vector<std::uint8_t> blank(pixels.size());
	for (unsigned slot : {1u, 3u})
	{
		if (slot == 1) rejoin::begin(true, {0, 7, 0, 0, 0, 0});
		else rejoin::begin(true, {1, 4, 3, 2, 5, 6});
		rejoin::physical(slot, true);
		const auto draw = [&]{ return rejoin::frame(1280, 720, pixels); };
		const auto clear = [&]{ return rejoin::frame(1280, 720, blank); };
		const auto button = [](unsigned p, bool press = false)
		{
			return rejoin::poll(p, press, false, false, false, false);
		};
		auto& guest = rejoin::current->players[1];
		assert(guest.online && !draw() && !draw());
		assert(button(1, true) == key::none && button(1) == key::none);
		assert(!clear() && !clear() && guest.learned.count == 1);
		for (int i = 0; i < 4; ++i)
		{
			rejoin::physical(slot, false);
			rejoin::reported(1, true);
			assert(!guest.online && !guest.pending && !draw());
			rejoin::physical(slot, true);
			rejoin::reported(1, false);
			assert(guest.online && guest.returning && draw() && draw());
			assert(button(0) == key::none && button(1) == key::cross);
			assert(button(1) == key::release && button(1) == key::none);
			assert(clear() && !clear() && !guest.pending);
		}
		rejoin::physical(slot, false);
		rejoin::changed(slot);
		rejoin::physical(slot, true);
		assert(!guest.learned.count && !draw() && !draw() && button(1) == key::none);
		rejoin::begin(false);
	}
	rejoin::begin(true, {1, 3, 3, 0, 0, 0});
	rejoin::physical(2, true);
	rejoin::reported(1, true);
	assert(!rejoin::current->wanted());
	rejoin::begin(false);
	// A neutral, unlined picker defeats the legacy colour and rule
	// detectors. Exercise the independent path from a genuine manual
	// selection through a disconnected port to the exact second row.
	const auto card = [&](unsigned change, unsigned row)
	{
		box(0, 0, 1280, 720, 0x303030);
		for (unsigned x = 340; x < 940; x += 15) box(x, 105, 9, 18, 0xdadada);
		box(258, row - 36, 764, 72, 0x848484);
		box(390, row - 30, 52, 60, 0xececec);
		for (unsigned x = 450; x < 530; x += 12) box(x, row - 9, 6, 18, 0xececec);
		if (change) box(469, row - 7, change, 14, 0xececec);
		assert(!read().ready);
		return pixels;
	};
	const auto initial = card(0, 320);
	const auto selected = card(3, 411);
	const auto similar = card(2, 411);
	const auto moved = card(3, 320);
	const auto label = [&](const auto& rgb) { return uwp_lbp_card::inspect(1280, 720, rgb).view; };
	assert(label(initial).ready && label(selected).ready && label(moved).ready);
	assert(!rejoin::matches(label(selected).name, label(similar).name));
	assert(rejoin::matches(label(selected).name, label(moved).name));
	assert(!uwp_lbp_card::inspect(1280, 720, std::span(initial).subspan(1)).view.found);
	assert(!uwp_lbp_card::inspect(UINT32_MAX, UINT32_MAX, {}).view.found);
	rejoin::begin(true);
	rejoin::physical(1, true);
	const auto draw = [](const auto& image){ return rejoin::frame(1280, 720, image); };
	const auto button = [](key k = key::none){return rejoin::poll(1, k == key::cross, false, false, k == key::down, false);};
	assert(!draw(initial) && !draw(initial) && button(key::down) == key::none);
	assert(button() == key::none && !draw(selected) && !draw(selected));
	assert(button(key::cross) == key::none && button() == key::none);
	assert(!draw(blank) && !draw(blank));
	auto& g = rejoin::current->players[1];
	assert(g.learned.card && g.learned.count == 2 && !g.pending);
	rejoin::physical(1, false);
	assert(!g.online && !draw(initial));
	rejoin::physical(1, true);
	assert(draw(initial) && draw(initial) && button() == key::down && button() == key::release);
	assert(draw(selected) && draw(selected) && button() == key::cross && button() == key::release);
	assert(draw(blank) && !draw(blank) && !g.pending);
	rejoin::physical(1, false);
	rejoin::physical(1, true);
	assert(draw(moved) && draw(moved) && button() == key::cross && button() == key::release);
	assert(draw(blank) && !draw(blank) && !g.pending);
	rejoin::physical(1, false);
	rejoin::physical(1, true);
	draw(similar);
	draw(similar);
	assert(button() == key::none);
	assert(draw(similar) && button() == key::down && button() == key::release);
	assert(draw(blank) && button() == key::none);
	assert(draw(initial) && draw(initial) && button() == key::down && button() == key::release);
	assert(draw(moved) && draw(moved) && button() == key::cross && button() == key::release);
	assert(draw(blank) && !draw(blank) && !g.pending);
	const auto signs = uwp_pad_activity::search(false);
	assert(signs & (1u << static_cast<unsigned>(uwp_pad_activity::seek::unfamiliar)));
	assert(signs & (1u << static_cast<unsigned>(uwp_pad_activity::seek::reversed)));
	assert(signs & (1u << static_cast<unsigned>(uwp_pad_activity::seek::wrapped)));
	assert(signs & (1u << static_cast<unsigned>(uwp_pad_activity::seek::dismissed)));
	rejoin::begin(false);
	uwp_pad_activity::rejoin(true);
	uwp_pad_activity::search(true);
	uwp_pad_activity::links(true);
}

static void test_returning_controllers()
{
	using namespace uwp_profiles;
	using uwp_couch::ports;
	using uwp_couch::reconnect;
	reconnect pads{};
	std::array<bool, ports> live{true, false, false, true, false, false};
	pads.ids = {L"first", L"two", L"three", L"four", L"five", L"six"};
	pads.playing = true;
	assert(!pads.hold(0, 100) && !pads.hold(ports, 100));
	assert(pads.hold(2, 100) && pads.hold(2, 30099) && !pads.hold(2, 30100));
	// Reconnect simultaneous pads out of order. A new device listed
	// first cannot claim the original port of a later exact match.
	const std::array<bool, 4> all{true, true, true, true};
	const auto plan = pads.place(live, all, {L"new", L"six", L"two", L"three"}, 30110);
	assert(plan[0].port == 4 && plan[0].replacement && !plan[0].returning && pads.ids[4] == L"new");
	assert(plan[1].port == 5 && plan[2].port == 1 && plan[3].port == 2);
	assert(plan[1].returning && plan[2].returning && plan[3].returning);
	assert(pads.ids[0] == L"first" && pads.ids[3] == L"four");
	pads.ids[2].clear();
	const std::array<bool, 1> one{true};
	const auto spare = pads.place(live, one, {L"spare"}, 30111);
	assert(spare[0].port == 2 && !spare[0].returning && pads.ids[1] == L"two");
	auto copy = pads;
	const auto ambiguous = copy.place(live, all, {L"six", L"six", L"first", L""}, 30112);
	for (const auto result : ambiguous) assert(!result.returning);
	for (const auto& key : copy.ids) assert(key.empty() || key == L"four");
	assert(!copy.hold(2, 1));
	pads.session(false, live);
	assert(!pads.hold(2, 200) && pads.ids[2].empty() && !pads.hold_until[2]);
	assert(!pads.place(live, one, {L"two"}, 30113)[0].returning);
	pads.session(true, live);
	live.fill(true);
	assert(pads.place(live, one, {L"extra"}, 30114)[0].port == ports);
	live[3] = false;
	assert(pads.hold(3, 30114));
	assert(pads.place(live, one, {L"extra"}, 30115)[0].port == ports);
	assert(pads.place(live, one, {L"four"}, 30116)[0].returning);

	const bindings roster{1, 2, 3, 4, 5, 6};
	uwp_profiles::begin(roster);
	// A guest configured in the shell can return even if the game
	// skipped the PS3 chooser during the initial join.
	connected(2, true, 1);
	const auto configured = choose(0, roster, 2);
	assert(configured.automatic && configured.focus == 3);
	assert(complete_choice(configured, 3));
	start_pressed(2, 3);
	assert(!complete_choice(choose(0, roster, 4), 0)); // explicit cancel
	connected(2, true, 5);
	assert(!choose(0, roster, 6).automatic && !signed_in(2));
	const auto first = [&](unsigned p)
	{
		connected(p, false, 10);
		start_pressed(p, 11);
		const auto pick = choose(0, roster, 12);
		assert(pick.focus == roster[p] && !pick.automatic);
		assert(complete_choice(pick, pick.focus));
		assert(!complete_choice(pick, pick.focus));
	};
	first(1);
	first(5);
	clear_join(5);
	connected(5, true, 100);
	const auto again = choose(0, roster, 101);
	assert(again.automatic && again.focus == 6 && again.port == 5 && active == 1);
	assert(!choose(0, roster, 102).automatic);
	assert(complete_choice(again, 6));
	for (unsigned trial = 0; trial < 7; ++trial)
	{
		clear_join(1);
		connected(1, true, 100);
		if (trial == 0) start_pressed(0, 101);
		if (trial == 1) connected(5, true, 101);
		if (trial == 2) clear_joins();
		if (trial == 3) clear_join(1);
		const auto p = choose(trial == 4 ? 3u : 0u, trial == 5 ? bindings{1, 3} : roster, trial == 6 ? 8101 : 102);
		assert(!p.automatic && p.focus == (trial == 4 ? 3u : 0u));
	}
	connected(1, true, 200);
	start_pressed(1, 201);
	const auto rejoin = choose(UINT32_MAX, roster, 202);
	assert(rejoin.automatic && rejoin.focus == 2);
	refresh_guests({1, 0, 3, 4, 5, 6});
	assert(!signed_in(1) && !complete_choice(rejoin, 2));
	connected(1, true, 204);
	assert(!choose(0, roster, 205).automatic);
	connected(5, false, 206, true); // new physical pad replaced a departed player
	connected(5, true, 207);
	assert(!choose(0, roster, 207).automatic);
	first(5);
	reset_links();
	connected(5, false, 208);
	assert(!choose(0, roster, 209).automatic);
	assert(active == 1 && !writes && !reads && !selections);
}

static void test_lbp_prompts()
{
	using uwp_profiles::lbp_controller_number;
	static_assert(lbp_controller_number("Select Profile for Wireless Controller #2") == 2);
	static_assert(lbp_controller_number("Select profile for wireless controller 2") == 2);
	static_assert(lbp_controller_number("  Please SELECT a Profile for the\nWIRELESS Controller ( 4 ).  ") == 4);
	static_assert(lbp_controller_number("Wireless Controller 2.") == 2);
	static_assert(lbp_controller_number("Wireless Controller: #5") == 5);
	static_assert(lbp_controller_number("Choose a user profile for controller [1]") == 1);
	static_assert(lbp_controller_number("Select an USER for Wireless Controller(TM) 1") == 0);
	static_assert(lbp_controller_number("Select an USER for Wireless Controller\xe2\x84\xa2\xc2\xa0" "6") == 6);
	static_assert(lbp_controller_number("Wireless Controller\xc2\xae No. 3") == 3);
	static_assert(lbp_controller_number("Wireless\xe2\x80\xaf" "Controller#2") == 2);
	for (const auto* text : {"", "Profile 2", "Choose profile 3 for controller 2", "User 5",
		"Wireless Controller 2 or 3", "Wireless Controller 2 / Wireless Controller 1",
		"Select a profile for wireless controller 0", "Wireless Controller 7", "Wireless Controller 22",
		"Wireless Controller 01", "Wireless Controller -2", "Wireless Controller +3",
		"Wireless Controller (3", "Wireless Controller 3)", "Wireless Controller (4]",
		"Wireless Controller 4.5", "Wireless Controller2", "Wireless Controller 4abc",
		"SelectWireless Controller 4", "Wireless Controller #", "Controller 1", "Wireless Controller",
		"Choose controller 3", "Select a profile for wireless controller", "Select wireless controller 2",
		"Wireless Controller\303 3", "Select profile for wireless controller \xff"})
		assert(!lbp_controller_number(text));
	assert(!lbp_controller_number(std::string("Wireless Controller 2") + '\0' + " 3"));
	assert(!lbp_controller_number(std::string(160, ' ') + "Wireless Controller 1"));
	for (unsigned port = 1; port <= 6; ++port)
	{
		const auto prefix = std::string("Select\tprofile \nfor wireless\r\ncontroller: ");
		assert(lbp_controller_number(prefix + std::to_string(port)) == port);
		assert(lbp_controller_number(prefix + "(#" + std::to_string(port) + ")") == port);
	}
}

static void test_lbp_session()
{
	using namespace uwp_profiles;
	constexpr bindings roster{1, 2, 3, 4, 5, 6};
	uwp_profiles::begin({1});
	reset_links(true);
	connected(1, false, 150, false, L"guest-a");
	const auto first = choose(0, roster, 200);
	assert(!first.automatic && first.port == 1 && !first.focus);
	assert(complete_choice(first, 4) && !complete_choice(first, 3));
	clear_join(1);
	connected(1, true, 10'000, false, L"guest-a");
	const auto delayed = choose(2, roster, 60'000);
	assert(delayed.automatic && delayed.focus == 4 && complete_choice(delayed, 4));
	assert(!choose(0, roster, 60'001).automatic);
	clear_joins();
	start_pressed(1, 3'600'000);
	const auto rejoin = choose(0, roster, 3'600'001);
	assert(rejoin.automatic && rejoin.focus == 4 && complete_choice(rejoin, 4));
	// A filtered list, cancellation or stop while a dialog is open
	// cannot silently change the assignment or the owner of the save.
	start_pressed(1, 100);
	const auto missing = choose(0, bindings{1, 2, 3}, 101);
	assert(!missing.automatic && !complete_choice(missing, 0));
	start_pressed(1, 105);
	const auto stale = choose(0, roster, 106);
	assert(stale.automatic && stale.focus == 4);
	clear_join(1);
	connected(1, false, 107, true, L"guest-b");
	assert(!complete_choice(stale, 4));
	const auto next = choose(0, roster, 108);
	assert(!next.automatic && complete_choice(next, 2));
	connected(2, false, 109, false, L"guest-a");
	const auto moved = choose(0, roster, 110);
	assert(moved.automatic && moved.port == 2 && moved.focus == 4);
	clear_join(1);
	clear_join(2);
	connected(2, true, 111, false, L"guest-a");
	connected(1, true, 111, false, L"guest-b");
	assert(!choose(0, roster, 112).automatic);
	start_pressed(2, 113);
	assert(choose(0, roster, 114).focus == 4);
	start_pressed(1, 115);
	start_pressed(2, 115);
	assert(!choose(0, roster, 116).automatic);
	connected(3, false, 117, false, L"guest-c");
	start_pressed(1, 118);
	const auto added = choose(0, roster, 119);
	assert(added.port == 1 && added.automatic && added.focus == 2);
	const auto third = choose(0, roster, 120);
	assert(third.port == 3 && !third.automatic && !complete_choice(third, 1));
	refresh_guests(roster);
	start_pressed(2, 121);
	assert(choose(0, roster, 122).focus == 4);
	ambiguous_device(L"guest-a");
	clear_join(2);
	connected(2, false, 123, false, L"guest-a");
	assert(!choose(0, roster, 124).automatic);
	clear_join(2);
	connected(2, false, 125);
	assert(complete_choice(choose(0, roster, 126), 6));
	clear_join(2);
	connected(2, false, 127);
	assert(!choose(0, roster, 128).automatic);
	reset_links(true);
	connected(1, false, 129, false, L"guest-b");
	const auto later = choose(0, roster, 130);
	assert(!later.automatic && later.focus == 2);
	reset_links();
	assert(!complete_choice(later, 3) && active == 1 && !writes && !reads);
	for (unsigned game = 1; game <= 4; ++game)
	{
		uwp_couch::reconnect pads{};
		pads.ids[1] = L"guest";
		pads.session(true, roster, game);
		assert(pads.hold(1, 1) == (game == 4));
		assert(pads.watch_input == (game == 4));
	}
}

static void test_numbered_rejoin()
{
	using namespace uwp_profiles;
	constexpr bindings roster{1, 2, 3, 4, 5, 6};
	constexpr auto second = lbp_controller_number("Select profile for wireless controller 2");
	static_assert(pad_number("XInput Pad #2") == 2 && pad_number("XInput Pad #6") == 6);
	static_assert(pad_number("XInput Pad #12") > 6 && pad_number("XInput Pad #0") > 6);
	static_assert(pad_number("") > 6 && pad_number("XInput Pad #2x") > 6);
	uwp_profiles::begin({1, 2, 3});
	uwp_pad_activity::selection(true);
	for (unsigned game = 1; game <= 3; ++game)
	{
		reset_links(true);
		connected(1, false, 20, false, L"pad2");
		connected(2, false, 20, false, L"pad3");
		start_pressed(0, 21);
		start_pressed(2, 22);
		const auto pick = choose(0, roster, 23, second);
		assert(pick.port == 1 && !pick.automatic && pick.focus == 2);
		assert(complete_choice(pick, 5)); // accepted before the fade finishes
		clear_join(1);
		const auto third = choose(0, roster, 40, 3);
		assert(third.port == 2 && !third.automatic && complete_choice(third, 4));
		connected(1, true, 50, false, L"pad2");
		clear_joins();
		const auto repeat = choose(1, roster, 9'000'000, second);
		assert(repeat.automatic && !repeat.fallback && repeat.focus == 5 && complete_choice(repeat, 5));
		assert(choose(0, roster, 9'000'001, 3).focus == 4);
		assert(!choose(0, roster, 9'000'002, 1).automatic);
		assert(!choose(0, roster, 9'000'003, 7).automatic);
		assert(!choose(0, bindings{1,2,3}, 9'000'004, second).automatic);
		clear_joins();
		assert(choose(0, roster, 9'000'005, second).focus == 5);
		const auto invalidated = choose(0, roster, 100, 3);
		reset_links();
		assert(!complete_choice(invalidated, 4));
		reset_links(true);
		connected(1, false, 20, false, L"pad2");
		assert(!choose(0, roster, 21, second).automatic);

		// Replay a full physical disconnect without a usable hardware ID.
		for (const auto* key : {L"", L"A"})
		for (const auto* replacement : {L"", L"B"})
		{
			uwp_couch::reconnect pads;
			std::array<bool, 6> live{true, true};
			pads.ids = {L"owner", key};
			pads.session(true, live, game);
			reset_links(true);
			connected(1, false, 30, false, key);
			const auto first = choose(0, roster, 31, second);
			assert(!first.automatic && complete_choice(first, 5));
			for (unsigned n = 0; n < 40; ++n)
			{
				live[1] = false;
				pads.vacant[1] = true;
				clear_join(1);
				assert(!pads.hold(1, n));
				const auto plan = pads.place(live, std::array{true}, {replacement}, 60 + n)[0];
				assert(plan.port == 1 && (plan.by_slot || plan.returning));
				live[1] = true;
				connected(1, plan.returning, 61 + n, plan.replacement, pads.ids[1], plan.by_slot);
				start_pressed(0, 65 + n);
				const auto remembered = choose(2, roster, 66 + n, second);
				assert(remembered.automatic && remembered.port == 1 && remembered.focus == 5);
				assert(complete_choice(remembered, 5));
			}
			clear_join(1);
			connected(1, false, 1000, false, L"");
			assert(!choose(0, roster, 1001, second).automatic);
		}
	}

	// Two unidentified returns must never be assigned by list order.
	uwp_couch::reconnect pads;
	std::array<bool, 6> live{true};
	pads.session(true, live, 2);
	pads.vacant[1] = pads.vacant[2] = true;
	const auto plan = pads.place(live, std::array{true, true}, {L"", L""}, 1000);
	assert(!plan[0].by_slot && !plan[1].by_slot);
	reset_links(true);
	connected(1, false, 1001, false, L"");
	assert(complete_choice(choose(0, roster, 1002, second), 4));
	clear_join(1);
	connected(1, false, 1003, false, L"", true);
	const auto old = choose(0, roster, 1004, second);
	assert(old.automatic && old.fallback);
	connected(2, false, 1005, false, L"new");
	assert(complete_choice(choose(0, roster, 1006, 3), 4));
	assert(!complete_choice(old, 4) && !choose(0, roster, 1007, second).automatic);
	reset_links();
	assert(!choose(0, roster, 1100, second).automatic && active == 1);
	const auto flags = uwp_pad_activity::selection(false);
	assert((flags & 0xff00ffffu) == 0xa500ffffu && flags == uwp_pad_activity::selection(true));
	assert(!uwp_pad_activity::selection(false));
}

static void test_change_profile()
{
	using namespace uwp_profiles;
	namespace rejoin = uwp_lbp_rejoin;
	constexpr bindings roster{1,2,3,4,5,6};
	uwp_profiles::begin(roster);
	reset_links(true);
	connected(1, false, 1, false, L"P2");
	connected(2, false, 1, false, L"P3");
	assert(complete_choice(choose(0, roster, 2, 2), 2));
	assert(complete_choice(choose(0, roster, 2, 3), 3));
	const auto old = choose(0, roster, 3, 2);
	assert(old.automatic);
	clear_lbp_choice(1);
	refresh_guests({1,4,3,0,0,0});
	assert(!complete_choice(old, 2));
	clear_join(1);
	connected(1, true, 4, false, L"P2");
	const auto next = choose(0, roster, 5, 2);
	assert(!next.automatic && next.focus == 4);
	assert(choose(0, roster, 5, 3).automatic && active == 1);
	rejoin::begin(true, {1, 4, 3, 2, 5, 6});
	rejoin::physical(1, true);
	auto& target = rejoin::current->players[3];
	auto& untouched = rejoin::current->players[1];
	target.learned.count = untouched.learned.count = 1;
	rejoin::current->screen.owner = 3;
	rejoin::current->screen.next = rejoin::key::cross;
	rejoin::clear_profile(1);
	assert(target.online && !target.learned.count && untouched.learned.count == 1);
	assert(rejoin::current->screen.next == rejoin::key::none);
	rejoin::physical(1, false);
	rejoin::physical(1, true);
	assert(!target.returning && target.pending && target.online);
	rejoin::begin(false);
	reset_links();
}

static void test_p1_read_observations()
{
	using namespace uwp_pad_activity;
	snapshot(true);
	for (unsigned game = 0; game < 7; ++game)
		for (unsigned port = 0; port <= 6; ++port)
			assert(watch_guest(game, port) == (game == 4 && !port));

	// Neutral and unchanged reports cannot indicate returned controls.
	request(true, true);
	observe(guest::unchanged);
	packet(false, 127, 128, 92, 163);
	assert(snapshot(true)[0] == 0x0040c000u);
	packet(true, 127, 128, 127, 128);
	assert(snapshot(true)[0] == 0x40c00000u);
	packet(false, 127, 164, 128, 127);
	assert(snapshot(true)[0] == 0x80c00000u);
	request(false, false);
	assert(snapshot(true)[1] == 0x40u);
	request(true, false);
	assert(snapshot(true)[1] == 0x80u);

	for (unsigned port = 0; port < 7; ++port)
		for (auto e : {attached, polled, active, passed, missing, failed, captured, held}) note(port, e);
	const auto ports = snapshot(false);
	assert(ports[0] == 0x3f3f3f3fu && ports[1] == 0x3f3f3f3fu);
	for (auto why : {guest::listed, guest::absent, guest::unchanged, guest::fake, guest::unreported,
		guest::disconnected, guest::intercepted, guest::ignored, guest::disallowed}) observe(why);
	request(false, false);
	request(true, false);
	packet(true, 91, 128, 128, 127);
	const auto combined = snapshot(false);
	assert(combined[0] == UINT32_MAX && combined[1] == UINT32_MAX);
	assert(snapshot(true) == combined);
	assert(!snapshot(false)[0] && !snapshot(false)[1]);
}

int main()
{
	test_change_profile();
	test_p1_read_observations();
	test_lbp_prompts();
	test_numbered_rejoin();
	pad_checks::player_one();
	pad_checks::release_controls();
	test_lbp_session();
	test_lbp_respawn();
	test_returning_controllers();
	{
		using namespace uwp_manual_save;
		for (int n = 0; n <= 128; ++n)
		{
			assert(display_index(-1, n, true, true, true) == 0);
			assert(display_index(-1, n, true, false, true) == n);
			assert(display_index(-1, n, false, false, false) == 0);
			for (int i = 0; i < n; ++i)
			{
				assert(display_index(i, n, true, true, false) == i + 1);
				assert(display_index(i, n, true, false, false) == i);
				assert(display_index(i, n, false, false, false) == i);
			}
		}
		int starts = 0, shows = 0, ends = 0;
		const auto dialog = [&](int result, bool offer, bool ready = true, bool can_begin = true)
		{
			return choose(2, offer, ready, [&]{ ++starts; return can_begin; },
				[&]{ ++shows; assert(shows == ends + 1); return result; }, [&]{ ++ends; });
		};
		assert(dialog(0, true, false) == -2 && !starts);
		assert(dialog(0, true, true, false) == -2 && !shows && !ends);
		assert(dialog(-1, true) == -1 && dialog(1, false) == 1 && dialog(0, true) == 0);
		assert(dialog(-1, false) == -2 && dialog(-2, true) == -2);
		assert(dialog(-3, true) == -2 && dialog(-4, false) == -2 && dialog(2, true) == -2);
		assert(ends == 8 && shows == ends && starts == ends + 1);
		constexpr auto expected = 7u | 1u << 3 | 2u << 6 | 1u << 9 | 6u << 12;
		assert(activity(false) == expected && activity(true) == expected && !activity(false));
		for (int i = 0; i < 17; ++i) record(event::loaded);
		record(event::saved);
		record(event::declined);
		report(issue::export_request);
		report(issue::no_space);
		report(issue::no_space);
		report(issue::confirmation);
		assert(activity(false) == (0x86000000u | 7u << 21 | 1u << 18 | 1u << 15));
		assert(activity(true) == 0x86e48000u && !activity(true));
		observe(slot_event::auto_commit);
		observe(slot_event::before_filter, 500);
		observe(slot_event::offered, 3);
		observe(slot_event::autosaves_shown, 2);
		assert(slots18(false) == 0x0203ff01 && slots18(true) == 0x0203ff01 && !slots18(false));
		using uwp_savedata::describe;
		const auto profile = "E:/home/00000001/savedata/";
		const std::string folder = "BCUS98119-001";
		uwp_savedata::recent.commit(profile, folder, true);
		assert(uwp_savedata::recent.known("E:\\home\\00000001\\savedata", folder));
		assert(!uwp_savedata::recent.known("E:/home/00000002/savedata", folder));
		assert(!uwp_savedata::recent.known(profile, folder + "A"));
		const auto auto_entry = describe(" inFamous ", " First\n   mission ", folder, true);
		assert(auto_entry.title == "inFamous" && auto_entry.subtitle == "Autosave  /  First mission");
		uwp_savedata::recent.commit(profile, folder, false);
		assert(!uwp_savedata::recent.known(profile, folder));
		assert(describe("LBP", "Auto-Save 1", folder, true).subtitle == "Auto-Save 1");
		assert(describe("LBP", "", "BCUS98119AUTOSAVE0", false).automatic);
		assert(describe("", "Auto Save", folder, false).title == folder);
		assert(!describe("Grand Theft Auto", "Slot 1", folder, false).automatic);
		assert(!describe("Manual", "Autosaver", folder, false).automatic);
		assert(describe("LBP", "LBP", folder, false).subtitle.empty());
		const auto before = generation.load();
		assert(!(before & 1u));
		{
			native_operation op;
			assert(generation.load() & 1u);
		}
		assert(generation.load() == before + 2);
		static_assert(phase_for("Saving VMemory") == 5 && phase_for("Commiting File") == 8);
		static_assert(phase_for("other") == 0 && phase_for("Cleaning snapshots") == 9);
		struct test_file
		{
			unsigned calls{};
			std::size_t write(const void*, std::size_t size) { return ++calls == 2 ? size - 1 : size; }
		} target;
		const std::array<unsigned char, 100> frame{};
		assert(begin(1500) && !phase.load() && !elapsed_seconds(1400));
		phase = phase_for("Saving VMemory");
		snapshot.append(target, frame);
		assert(!begin(5000) && phase == 5 && elapsed_seconds(91'500) == 90);
		assert(!snapshot.failed && snapshot.written == frame.size());
		snapshot.append(target, frame);
		snapshot.append(target, frame);
		assert(snapshot.failed && target.calls == 2 && snapshot.written == frame.size());
		finish(status::storage);
		assert(take() == status::storage);
		assert(begin(2500) && !phase.load() && !snapshot.failed && !snapshot.written.load());
		finish(status::complete);
		assert(take() == status::complete);
		for (auto outcome : {status::spu_busy, status::video_busy, status::game_busy, status::storage,
			status::complete, status::unavailable})
		{
			finish(outcome);
			assert(take() == status::idle);
			assert(begin() && !begin() && take() == status::idle);
			finish(outcome);
			finish(status::complete);
			assert(!begin() && take() == outcome && take() == status::idle);
		}
	}
	using namespace uwp_profiles;
	static_assert(valid_name("Player_2-abc") && valid_name("1234567890123456"));
	static_assert(!valid_name("ab") && !valid_name("a\nb") && !valid_name("../abc") && !valid_name("12345678901234567"));
	static_assert(parse_id("00000001") == 1 && parse_id("0000000x") == 0 && parse_id("100") == 0);
	assert(folder(2) == "00000002" && folder(100'000'000).empty());
	assert(!decode("NX1") && !decode(encode({0,1,2,3})) && !decode(encode({1,2,1,0})));
	assert(!decode(encode(original) + "0") && !decode(encode(original).replace(30, 1, "-")));
	constexpr bindings six{1, 2, 3, 4, 5, 6};
	const std::string legacy = "NX100000001000000020000000300000004";
	assert((decode(legacy) == bindings{1, 2, 3, 4, 0, 0}));
	assert(encode(*decode(legacy)) == legacy);
	const auto extended = encode(six);
	assert(extended.size() == max_binding_bytes && extended.starts_with("NX2") && decode(extended) == six);
	assert(!decode(legacy + "0000000500000006") && !decode(extended.substr(0, 35)));
	assert(!decode(extended.substr(0, 50)) && !decode(extended + "0"));
	assert(!decode(encode({1, 2, 3, 4, 5, 1})) && !decode(encode({1, 2, 3, 4, 5, 5})));
	const std::string root = (fs::temp_directory_path() / ("nexia-profiles-" + std::to_string(
		std::chrono::steady_clock::now().time_since_epoch().count()))).string() + "/";
	assert(fs::create_directory(root));
	test_savedata(root + "manual/");
	// Store all sixteen local PS3 accounts without reassigning a single pad.
	{
		const store<disk> roster{{}, root + "roster/", root + "pad-map"};
		fs::create_directories(roster.path(1) + "savedata");
		std::ofstream(roster.path(1) + "localusername") << "Original";
		for (id user = 2; user <= limit; ++user)
			assert(roster.create(roster.scan(), "Friend" + std::to_string(user)) == user);
		assert(roster.scan().users.size() == limit && !roster.create(roster.scan(), "Overflow"));
		assert(roster.load() == original && roster.save({1, 2, 3, 4}));
		std::ofstream(roster.path(2) + "savedata/keep") << "session";
		auto assigned = *roster.load();
		assert(assign(assigned, 1, limit) && roster.save(assigned));
		assert(roster.scan().users.size() == limit && roster.scan().name(2) == "Friend2");
		assert(roster.disk.read(roster.path(2) + "savedata/keep", 64) == "session");
		assert((roster.load() == bindings{1, limit, 3, 4}));
		assert(!assign(assigned, 6, 5));
		assert(assign(assigned, 1, 2) && roster.save(assigned));
		assert((roster.load() == bindings{1, 2, 3, 4}));
		assert(roster.disk.read(roster.config, 35) == legacy);
		assert(assign(assigned, 4, 5) && assign(assigned, 5, 6) && roster.save(assigned));
		assert(roster.load() == six && roster.disk.read(roster.config, max_binding_bytes) == extended);
		uwp_profiles::begin(*roster.load());
		for (unsigned port = 1; port < six.size(); ++port)
		{
			start_pressed(port, 100);
			assert(preferred(0, six, 110) == six[port] && active == 1);
		}
		start_pressed(4, 120);
		start_pressed(5, 121);
		assert(preferred(0, six, 130) == 0);
		assert(assign(assigned, 5, 5) && roster.save(assigned));
		assert((roster.load() == bindings{1, 2, 3, 4, 6, 5}));
		assert(assign(assigned, 4, 0) && roster.save(assigned));
		assert((roster.load() == bindings{1, 2, 3, 4, 0, 5}));
		assert(assign(assigned, 5, 0) && roster.save(assigned));
		assert(roster.disk.read(roster.config, 35) == legacy);
		assert(roster.disk.read(roster.path(2) + "savedata/keep", 64) == "session");
	}
	const store<disk> users{{}, root + "home/", root + "mapping"};
	assert(!users.load());
	const auto game = users.path(1) + "savedata/GAME/";
	fs::create_directories(game);
	std::ofstream(game + "PARAM.SFO") << "original";
	std::ofstream(game + "COSTUME.DAT") << "player-one-costume";
	std::ofstream(game + "PROGRESS.DAT") << "player-one-level";
	std::ofstream(users.path(1) + "localusername") << "User";
	assert(users.load() == original);
	assert(users.scan().users.at(1).saves == 1);
	fs::create_directories(users.path(2) + "savedata/ORPHAN");
	assert(!users.create(users.scan(), "../bad"));
	assert(users.create(users.scan(), "Maya") == 3);
	assert(!fs::exists(users.path(2) + "localusername"));
	auto slots = original;
	assert(!assign(slots, 1, 1) && !assign(slots, 0, 0) && !assign(slots, 6, 3));
	assert(assign(slots, 1, 3) && users.save(slots) && users.load() == slots);
	assert(users.scan().name(3) == "Maya" && users.scan().name(0) == "Guest");
	assert(fs::is_directory(users.path(3) + "trophy") && fs::is_directory(users.path(3) + "exdata"));
	uwp_profiles::begin(slots);
	set_name("PlayerOne");
	assert(display_name() == "PlayerOne");
	const std::array<id, 2> allowed{1, 3};
	start_pressed(1, 100);
	assert(preferred(0, allowed, 110) == 3 && preferred(0, allowed, 120) == 0);
	start_pressed(1, 100);
	assert(preferred(1, allowed, 110) == 1);
	start_pressed(1, 100);
	assert(preferred(0, std::array<id, 1>{1}, 111) == 0);
	start_pressed(1, 100);
	assert(preferred(0, allowed, 8101) == 0);
	start_pressed(1, 100);
	assert(preferred(UINT32_MAX, allowed, 110) == 3);
	// A second controller or P1 may open the dialog. No guess in ambiguity.
	start_pressed(1, 100);
	start_pressed(2, 101);
	assert(preferred(0, allowed, 110) == 0);
	start_pressed(1, 100);
	start_pressed(0, 101);
	assert(preferred(0, allowed, 110) == 0);
	start_pressed(1, 100);
	clear_join(1);
	assert(preferred(0, allowed, 110) == 0);
	start_pressed(1, 100);
	clear_joins();
	assert(preferred(0, allowed, 110) == 0);
	start_pressed(1, 100);
	assert(preferred(0, allowed, 99) == 0);
	record_selection(3);
	record_load(3);
	record_save(1);
	assert(activity_for(1).writes == 1 && !activity_for(1).reads);
	assert(activity_for(3).selections == 1 && activity_for(3).reads == 1 && !activity_for(3).writes);
	assert(last_selected == 3 && selections == 1 && last_read == 3 && reads == 1);
	assert(assign(slots, 0, 3) && slots[1] == 1 && users.save(slots));
	refresh_guests(slots);
	assert(active == 1 && writes == 1 && last_write == 1);
	start_pressed(1, 100);
	assert(preferred(0, allowed, 110) == 0); // the current owner cannot join a second time
	uwp_profiles::begin(*users.load());
	assert(active == 3 && !writes && !last_write);
	assert(!reads && !selections && !last_read && !last_selected);
	assert(!activity_for(1).writes && !activity_for(3).reads);
	assert(state_root("states/", 1) == "states/" && state_root("states/", 3) == "states/profiles/00000003/");
	fs::create_directories(users.path(3) + "savedata/GAME");
	std::ofstream(users.path(3) + "savedata/GAME/PARAM.SFO") << "other";
	std::ofstream(users.path(3) + "savedata/GAME/COSTUME.DAT") << "maya-costume";
	std::ofstream(users.path(3) + "savedata/GAME/PROGRESS.DAT") << "maya-level";
	assert(users.rename(users.scan(), 1, "PlayerOne"));
	assert(users.scan().name(1) == "PlayerOne" && users.disk.read(game + "PARAM.SFO", 16) == "original");
	assert(!users.save({1,3,3,0}) && !users.save({1,4,0,0}) && users.load() == slots);
	assert(!users.create(users.scan(), "MAYA"));
	assert(users.create(users.scan(), "Friend") == 4);
	assert(users.rename(users.scan(), 4, "Sam")); // not assigned
	assert(users.rename(users.scan(), 3, "MAYA")); // active player's casing
	assert(!users.rename(users.scan(), 4, "maya") && !users.rename(users.scan(), 0, "Bad"));
	assert(!users.rename(users.scan(), 4, "../bad") && !users.rename(users.scan(), 2, "Orphan"));
	assert(users.load() == slots && users.scan().name(4) == "Sam" && users.scan().name(3) == "MAYA");
	assert(assign(slots, 3, 4) && assign(slots, 1, 4) && users.save(slots));
	assert((users.load() == bindings{3,4,0,1}));
	assert(assign(slots, 1, 3) && users.save(slots) && (users.load() == bindings{4,3,0,1}));
	assert(!assign(slots, 2, 4) && assign(slots, 2, 1) && slots[3] == 0);
	assert(assign(slots, 2, 0) && !slots[2] && assign(slots, 0, 3) && users.save(slots));
	assert(users.disk.read(users.path(3) + "savedata/GAME/PARAM.SFO", 16) == "other");
	assert(users.disk.read(game + "PARAM.SFO", 16) == "original");
	assert(users.disk.read(game + "COSTUME.DAT", 64) == "player-one-costume");
	assert(users.disk.read(game + "PROGRESS.DAT", 64) == "player-one-level");
	assert(users.disk.read(users.path(3) + "savedata/GAME/COSTUME.DAT", 64) == "maya-costume");
	assert(users.disk.read(users.path(3) + "savedata/GAME/PROGRESS.DAT", 64) == "maya-level");
	// A reset keeps the user ID, name, bindings, trophies and licenses.
	// Other profiles and the archived costume/progress must remain untouched.
	std::ofstream(users.path(3) + "trophy/keep") << "trophy";
	std::ofstream(users.path(3) + "exdata/keep") << "license";
	const auto before_reset = users.scan();
	assert(!users.reset_savedata(before_reset, 0).success && !users.reset_savedata(before_reset, 2).success);
	auto failing = users;
	failing.disk.fail_mkdir = users.path(3) + "savedata";
	assert(!failing.reset_savedata(before_reset, 3).success);
	assert(users.disk.read(users.path(3) + "savedata/GAME/PROGRESS.DAT", 64) == "maya-level");
	assert(users.disk.absent(users.path(3) + "savedata.nexia-backup-1"));
	const auto reset = users.reset_savedata(before_reset, 3);
	assert(reset.success && reset.backup == "savedata.nexia-backup-1");
	assert(users.load() == slots && users.scan().name(3) == "MAYA" && users.scan().users.at(3).saves == 0);
	assert(users.disk.read(users.path(3) + reset.backup + "/GAME/COSTUME.DAT", 64) == "maya-costume");
	assert(users.disk.read(users.path(3) + reset.backup + "/GAME/PROGRESS.DAT", 64) == "maya-level");
	assert(users.disk.read(game + "PROGRESS.DAT", 64) == "player-one-level");
	assert(users.disk.read(users.path(3) + "trophy/keep", 64) == "trophy");
	assert(users.disk.read(users.path(3) + "exdata/keep", 64) == "license");
	const auto again = users.reset_savedata(users.scan(), 3);
	assert(again.success && again.backup == "savedata.nexia-backup-2");
	assert(users.disk.read(users.path(3) + reset.backup + "/GAME/PROGRESS.DAT", 64) == "maya-level");
	// Permanent deletion is scoped to one user, leaving backup archives,
	// account details, save states, licenses, trophies and assignments intact.
	const auto maya = users.path(3);
	const auto native = maya + "savedata";
	const auto pending = maya + "savedata.nexia-delete-";
	const auto state = state_root(root + "states/", 3);
	fs::create_directories(state);
	std::ofstream(state + "save") << "state";
	fs::create_directories(native + "/GAME/levels");
	std::ofstream(native + "/GAME/PARAM.SFO") << "new";
	std::ofstream(native + "/GAME/levels/item") << "progress";
	const auto live = users.scan();
	assert(!users.delete_savedata(live, 0).success && !users.delete_savedata(live, 2).success);
	assert(!users.delete_savedata(live, max_id + 1).success && !users.delete_savedata({}, 3).success);
	assert(users.rename(live, 3, "Changed"));
	assert(!users.delete_savedata(live, 3).success);
	assert(users.rename(users.scan(), 3, "MAYA"));
	assert(!failing.delete_savedata(live, 3).success);
	assert(users.disk.read(native + "/GAME/levels/item", 64) == "progress" && users.disk.absent(pending + "1"));
	fs::rename(native, native + ".hold");
	fs::create_directory_symlink(users.path(1) + "savedata", native);
	assert(!users.delete_savedata(live, 3).success && fs::is_symlink(native));
	fs::remove(native);
	fs::rename(native + ".hold", native);
	auto interrupted = users;
	interrupted.disk.fail_remove = true;
	const auto partial = interrupted.delete_savedata(live, 3);
	assert(!partial.success && partial.fresh && partial.pending == "savedata.nexia-delete-1");
	assert(users.disk.read(maya + partial.pending + "/GAME/levels/item", 64) == "progress");
	assert(fs::is_empty(native) && users.load() == slots);
	fs::create_directories(native + "/NEWGAME");
	std::ofstream(native + "/NEWGAME/PARAM.SFO") << "next";
	const auto removed = users.delete_savedata(users.scan(), 3);
	assert(removed.success && removed.pending.empty() && removed.fresh);
	assert(users.disk.absent(pending + "2") && fs::is_empty(native));
	assert(users.disk.read(maya + partial.pending + "/GAME/levels/item", 64) == "progress");
	assert(users.disk.read(maya + reset.backup + "/GAME/PROGRESS.DAT", 64) == "maya-level");
	assert(users.disk.read(maya + "trophy/keep", 64) == "trophy" && users.disk.read(maya + "exdata/keep", 64) == "license");
	assert(users.disk.read(game + "PROGRESS.DAT", 64) == "player-one-level" && users.disk.read(state + "save", 64) == "state");
	assert(users.load() == slots && users.scan().name(3) == "MAYA" && users.scan().users.at(3).saves == 0);
	const auto before_removal = users.scan();
	fs::remove(users.path(3) + "localusername");
	assert(!users.rename(before_removal, 3, "Gone"));
	assert(!users.load());
	assert(users.disk.write(users.config, encode({1,3,0,0}), true) && users.load() == original);
	assert(users.disk.write(users.config, "broken", true) && !users.load());
	assert(users.disk.write(users.config, std::string(36, 'x'), true) && !users.load());
	fs::remove_all(root);
}
