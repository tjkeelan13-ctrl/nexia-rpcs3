#include "uwp_addon_files.h"
#include <cassert>
#include <set>

using namespace uwp_addon;

// A removable disk, with the same pin/list/inspect/no-replace contract as
// the Xbox adapter. No real game data, license files or device required.
struct drive
{
	struct record
	{
		files::identity stamp;
		std::string bytes;
		bool writable = true;
		bool operator==(const record&) const = default;
	};
	std::map<std::string, record> data;
	std::set<std::string> dirs, links;
	bool late_collision = false;
	unsigned moves{};

	void add(const std::string& path, const std::string& id)
	{
		for (auto i = path.find('/', 3); i != path.npos; i = path.find('/', i + 1))
			dirs.insert(path.substr(0, i));
		std::string bytes(256, '\0');
		bytes.replace(0, 3, "NPD");
		bytes.replace(0x10, id.size(), id);
		data[path] = {{57, data.size() + 1, 15, 24, bytes.size()}, bytes};
	}

	files::status pin(const std::string& path) const
	{
		if (links.contains(path)) return files::status::unsafe;
		return dirs.contains(path) ? files::status::pinned : files::status::absent;
	}

	bool list(const std::string& path, std::vector<files::entry>& entries) const
	{
		for (const auto& dir : dirs)
			if (dir.substr(0, dir.rfind('/')) == path)
				entries.push_back({dir.substr(path.size() + 1), true});
		for (const auto& [file, _] : data)
			if (file.substr(0, file.rfind('/')) == path)
				entries.push_back({file.substr(path.size() + 1), false});
		return true;
	}

	bool inspect(installed_pack& pack) const
	{
		if (links.contains(pack.path)) return false;
		const auto& f = data.at(pack.path);
		pack.id = edat_id(f.bytes);
		pack.stamp = f.stamp;
		pack.manageable = f.writable;
		return !pack.id.empty();
	}

	bool move(const installed_pack& pack, const std::string& to)
	{
		++moves;
		if (late_collision) data.emplace(to, record{{}, "new data"});
		if (dirs.contains(to) || !data.emplace(to, data.at(pack.path)).second) return false;
		return data.erase(pack.path) == 1;
	}
};

int main()
{
	const std::string hdd = "E:/RPCS3/dev_hdd0/", game = hdd + "game/";
	const std::string dir = game + "BCUS98245DLC0/USRDIR/", file = dir + "Toy.eDat";
	const std::string off = file + std::string(files::suffix), title = "BCUS98372";
	const std::string toy = "UP9000-BCUS98245_00-LBPDLCDSTSLK0001";
	const std::string metal = "UP9000-BCUS98148_00-PLITTLEBIG000034";
	drive disk;
	disk.add(file, toy);
	disk.add(dir + "other.edat", metal);
	disk.add(dir + "other.rap", toy);
	disk.add(game + "BCUS98245/USRDIR/patch.edat", toy);
	disk.add(hdd + "home/00000001/savedata/user.edat", toy);
	disk.add(hdd + "home/00000001/exdata/" + toy + ".rap", toy);
	disk.add(game + "BCUS98148DLC0/USRDIR/kit.edat", metal);
	const auto before = disk.data;
	const auto packs = files::scan(disk, hdd, title);
	assert(packs.size() == 1);
	const auto& pack = packs.front();
	assert(pack.id == toy && !pack.disabled && pack.manageable && pack.path == file);
	assert(files::scan(disk, hdd, "BCUS98245") == packs);
	assert(files::scan(disk, hdd, "BCUS98208").at(0).id == metal);
	assert(files::scan(disk, hdd, "BCES01693").empty());
	assert(files::scan(disk, hdd, "../98245").empty());
	assert(files::scan(disk, "E:/other/../RPCS3/dev_hdd0/", title).empty());
	assert(!files::toggle(disk, hdd, title, pack, true));
	assert(!files::toggle(disk, hdd, "BCUS98208", pack, false));
	auto forged = pack;
	forged.path = hdd + "home/00000001/savedata/user.edat";
	assert(!files::toggle(disk, hdd, title, forged, false));
	assert(!disk.moves);
	assert(files::toggle(disk, hdd, title, pack, false));
	assert(!disk.data.contains(file) && disk.data.at(off) == before.at(file));
	assert(!files::toggle(disk, hdd, title, pack, false));
	const auto disabled = files::scan(disk, hdd, title).at(0);
	assert(disabled.disabled && disabled.manageable && disabled.id == toy && disabled.path == off);
	auto reinstalled = disk;
	reinstalled.add(file, toy);
	assert(!files::toggle(reinstalled, hdd, title, disabled, true));
	assert(!files::scan(reinstalled, hdd, title).at(0).manageable);
	reinstalled.add(file, metal);
	assert(!files::scan(reinstalled, hdd, title).at(0).manageable);
	assert(!files::toggle(reinstalled, hdd, title, disabled, true));
	assert(files::toggle(disk, hdd, title, disabled, true));
	assert(disk.moves == 2 && disk.data == before);

	disk.moves = 0;
	for (auto field : {&files::identity::volume, &files::identity::file, &files::identity::created,
		&files::identity::modified, &files::identity::bytes})
	{
		auto changed = disk;
		++(changed.data.at(file).stamp.*field);
		assert(!files::toggle(changed, hdd, title, pack, false) && !changed.moves);
	}
	for (auto path : {std::string("E:/RPCS3"), hdd + "game", game + "BCUS98245DLC0", dir.substr(0, dir.size() - 1), file})
	{
		auto linked = disk;
		linked.links.insert(path);
		assert(!files::toggle(linked, hdd, title, pack, false) && !linked.moves);
	}
	for (auto path : {dir + "duplicate.EDAT", dir + "folder/kit.edat", dir + "bad:stream.edat",
		dir + "NUL.edat", game + title + "DLC0/USRDIR/duplicate.edat"})
	{
		auto ambiguous = disk;
		ambiguous.add(path, toy);
		assert(!files::scan(ambiguous, hdd, title).at(0).manageable);
		assert(!files::toggle(ambiguous, hdd, title, pack, false) && !ambiguous.moves);
	}
	auto invalid = disk;
	invalid.data.at(file).writable = false;
	assert(!files::toggle(invalid, hdd, title, pack, false) && !invalid.moves);
	invalid.data.at(file).bytes[0] = 'X';
	assert(files::scan(invalid, hdd, title).empty());
	disk.late_collision = true;
	assert(!files::toggle(disk, hdd, title, pack, false));
	assert(disk.moves == 1 && disk.data.at(file) == before.at(file) && disk.data.at(off).bytes == "new data");

	const std::string local = "T:/LocalState/rpcs3/dev_hdd0/";
	drive internal;
	internal.add(local + "game/BCUS98245DLC0/USRDIR/Toy.EDAT", toy);
	assert(files::scan(internal, local, title).at(0).manageable);
	assert(!files::toggle(internal, local, title, pack, false));
}
