#include "uwp_game_uninstall.h"
#include <cassert>
#include <map>
#include <set>

using namespace uwp_game_uninstall;

// Simulate removable volumes, including failure between validation and delete.
struct drive
{
	struct record { bool folder; identity stamp; };
	std::map<std::string, record> files;
	std::set<std::string> links;
	std::string fail, replace;
	unsigned calls{};
	struct item
	{
		identity stamp;
		std::string path;
		drive& disk;
		bool unlink()
		{
			++disk.calls;
			for (const auto& [name, _] : disk.files)
				if (name.starts_with(path + "/")) return false;
			return path != disk.fail && disk.files.erase(path) == 1;
		}
	};

	std::optional<item> open(const std::string& path, bool dir, bool)
	{
		auto f = files.find(path);
		if (f == files.end() || f->second.folder != dir || links.contains(path)) return {};
		const auto before = f->second.stamp;
		if (path == replace) ++f->second.stamp.file;
		return item{before, path, *this};
	}

	bool list(const std::string& path, std::vector<entry>& entries) const
	{
		for (const auto& [name, data] : files)
			if (name.substr(0, name.rfind('/')) == path)
				entries.push_back({name.substr(path.size() + 1), data.folder});
		return true;
	}

	void add(const std::string& path, bool dir = false)
	{
		files[path] = {dir, {23, files.size() + 1, 77, 87, dir ? 0u : 10u}};
	}
};

int main()
{
	const std::string local = "T:/LocalState/", hdd = "E:/RPCS3/dev_hdd0/", serial = "TEST12345";
	const std::string iso = "E:/PS3ISO/" + serial + ".iso", home = hdd + "home/00000001/savedata";
	const std::string disc = "E:/GAMES/My Game", folder = disc + "/PS3_GAME", hdd_game = hdd + "game/" + serial;
	drive disk;
	for (const auto& dir : {"E:/PS3ISO", "E:/GAMES", "E:/RPCS3", "E:/RPCS3/dev_hdd0", "E:/RPCS3/dev_hdd0/game",
		"T:/LocalState/games"}) disk.add(dir, true);
	for (auto dir : {folder, hdd_game})
	{
		disk.add(dir, true);
		disk.add(dir + "/PARAM.SFO");
		disk.add(dir + "/USRDIR", true);
		disk.add(dir + "/USRDIR/EBOOT.BIN");
	}
	disk.add(disc, true);
	disk.add(disc + "/PS3_DISC.SFB");
	disk.add(iso);
	disk.add(iso + ".dkey");
	disk.add(home);
	disk.add(local + "games/a.ISO");

	auto choose = [&](format kind, const std::string& path, const std::string& marker)
	{
		return select(kind, path, local, hdd, serial, disk.files.at(marker).stamp);
	};
	const auto image = choose(format::image, iso, iso);
	assert(image && choose(format::image, "E:/root.iso", iso) && choose(format::image, "F:/GAMES/x.ISO", iso));
	for (const auto& bad : {"E:/PS3ISO/../other.iso", "E:/GAMES/a\\b.iso", "E:/GAMES/aux.iso",
		"E:/game.self", "E:/PS3ISO/x.iso:stream.iso", "T:/PS3ISO/game.iso", "T:/LocalState/games/.iso",
		"E:/RPCS3/dev_hdd0/game/game.iso", "E:/PS3ISO/x.iso.", "E:/PS3ISO/dir/x.iso"})
		assert(!choose(format::image, bad, iso));
	assert(!choose(format::none, iso, iso));
	assert(!choose(format::disc, "E:/GAMES", iso));
	assert(!choose(format::hdd, "E:/GAMES/..", iso));
	assert(!choose(format::hdd, hdd + "game/OTHER1234", iso));
	assert(!choose(format::hdd, home, iso));
	assert(!select(format::image, iso, local, hdd, serial, {}));
	assert(!select(format::image, iso, local, hdd, "?", disk.files.at(iso).stamp));
	for (auto field : {&identity::volume, &identity::file, &identity::created, &identity::modified, &identity::bytes})
	{
		auto changed = disk;
		++(changed.files.at(iso).stamp.*field);
		assert(remove(*image, changed) == result::unchanged && !changed.calls);
	}
	auto disconnected = disk;
	disconnected.files.erase(iso);
	assert(remove(*image, disconnected) == result::unchanged && !disconnected.calls);
	auto switched = disk;
	switched.replace = iso;
	assert(remove(*image, switched) == result::unchanged && !switched.calls);
	assert(remove(*image, disk) == result::removed && !disk.files.contains(iso));
	assert(disk.files.contains(iso + ".dkey") && disk.files.contains(home) && disk.files.contains(hdd_game));
	const auto local_file = local + "games/a.ISO";
	assert(remove(*choose(format::image, local_file, local_file), disk) == result::removed);
	disk.calls = 0;
	const auto game = choose(format::disc, disc, folder + "/PARAM.SFO");
	assert(game);
	for (const auto& link : {std::string("E:/GAMES"), disc, folder, folder + "/USRDIR", folder + "/PARAM.SFO"})
	{
		auto unsafe = disk;
		unsafe.links.insert(link);
		assert(remove(*game, unsafe) == result::unchanged && !unsafe.calls);
	}
	for (const auto& extra : {disc + "/photos", folder + "/savedata", folder + "/other.iso", folder + "/USRDIR/PS3_GAME"})
	{
		auto mixed = disk;
		mixed.add(extra);
		assert(remove(*game, mixed) == result::unchanged && !mixed.calls);
	}
	auto missing = disk;
	missing.files.erase(folder + "/USRDIR/EBOOT.BIN");
	assert(remove(*game, missing) == result::unchanged && !missing.calls);
	auto partial = disk;
	partial.fail = disc;
	assert(remove(*game, partial) == result::incomplete && partial.files.contains(home));
	assert(remove(*game, disk) == result::removed && !disk.files.contains(disc) && disk.files.contains(hdd_game));
	const auto installed = choose(format::hdd, hdd_game, hdd_game + "/PARAM.SFO");
	assert(installed && remove(*installed, disk) == result::removed && !disk.files.contains(hdd_game));
	assert(disk.files.contains(home) && disk.files.contains(iso + ".dkey") && disk.files.contains(hdd + "game"));
}
