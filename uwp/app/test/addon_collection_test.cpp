#include "uwp_addon_collection.h"
#include <cassert>
#include <iostream>

namespace
{
	using namespace uwp_addon;
	using files::status;
	using files::entry;
	const std::string hdd = "E:/RPCS3/dev_hdd0/";
	const std::string root = hdd + "game/BCUS98245DLC0";
	const std::string first = "UP9000-BCUS98245_00-TESTCONTENT00001";
	const std::string second = "UP9000-BCUS98245_00-TESTCONTENT00002";

	struct reader
	{
		struct { char title_id[48]{}; std::uint64_t pkg_size{4096}; } header;
		struct { std::string install_dir; unsigned content_type{4}, package_type{}; } meta;
		collection::inventory data;
		bool ok = true, exclusive = false, read = false;
		reader(std::string serial = "BCUS98245", std::string publisher = "UP9000")
		{
			const auto prefix = publisher + "-" + serial + "_00-TESTCONTENT0000";
			const auto id = prefix + "0";
			std::copy(id.begin(), id.end(), header.title_id);
			meta.install_dir = serial + "DLC0";
			data = {{"USRDIR/", ""}, {"USRDIR/A.edat", prefix + "1"}, {"USRDIR/B.EDAT", prefix + "2"},
				{"PARAM.SFO", ""}, {"ICON0.PNG", ""}, {"ICON1.PAM", ""}, {"PS3LOGO.DAT", ""}};
		}
		const auto& get_header() const { return header; }
		const auto& get_metadata() const { return meta; }
		bool is_valid() const { return true; }
		bool inspect_dlc_entries(collection::inventory& out) { read = true; out = data; return ok; }
		void require_new_dlc_files() { exclusive = true; }
	};

	struct disk
	{
		std::map<std::string, status> pins{{root, status::absent}};
		std::vector<entry> metadata{{"USRDIR", true}}, files;
		std::string existing;
		bool readable = true;
		status pin(const std::string& path) const
		{
			const auto i = pins.find(path);
			return i == pins.end() ? status::pinned : i->second;
		}
		bool list(const std::string& path, std::vector<entry>& out) const
		{
			out = path == root ? metadata : files;
			return readable;
		}
		bool inspect(installed_pack& pack) const
		{
			pack.id = existing;
			return !pack.id.empty();
		}
	};
}

int main()
{
	using namespace uwp_addon::collection;
	reader r;
	disk d;
	const auto good = inspect(r, d, hdd);
	assert(good.error.empty() && good.multiple() && good.count == 2 && r.exclusive);
	assert(good.summary().find("LittleBigPlanet 2") != std::string::npos && good.summary().find("US") != std::string::npos);
	assert(good == inspect(r, d, hdd, true));
	reader europe("BCES00141", "EP9000");
	d.pins[hdd + "game/BCES00141DLC0"] = status::absent;
	auto eu = inspect(europe, d, hdd);
	assert(eu.error.empty() && eu.multiple() && eu.summary().find("Europe") != std::string::npos);
	assert(eu.summary().find("LittleBigPlanet DLC") != std::string::npos);

	auto changed = reader{};
	changed.data[1].first = "USRDIR/C.edat";
	assert(good != inspect(changed, d, hdd));
	changed = reader{};
	++changed.header.pkg_size;
	assert(good != inspect(changed, d, hdd));

	auto blocked = [&](reader pkg, const disk& target)
	{
		pkg.exclusive = false;
		assert(!inspect(pkg, target, hdd).error.empty() && !pkg.exclusive);
	};
	changed = reader{};
	changed.ok = false;
	blocked(changed, d);
	for (const auto& name : {"USRDIR/a.EDAT", "USRDIR/../b.edat", "USRDIR/foo\\b.edat", "USRDIR/NUL.edat",
		"USRDIR/COM1.edat", "USRDIR/AB~1.edat", "USRDIR/x:stream.edat", "B.EDAT", "sub/B.edat"})
	{
		changed = reader{};
		changed.data[2].first = name;
		blocked(changed, d);
	}
	for (const auto& id : {"", "UP9000-BCUS98148_00-TESTCONTENT00002", "EP9000-BCUS98245_00-TESTCONTENT00002"})
	{
		changed = reader{};
		changed.data[2].second = id;
		blocked(changed, d);
	}
	changed = reader{};
	changed.data.emplace_back("USRDIR/EBOOT.BIN", "");
	blocked(changed, d);
	changed = reader{};
	changed.meta.install_dir += "/../other";
	blocked(changed, d);
	changed.meta.install_dir = "bcus98245dlc0";
	blocked(changed, d);
	changed = reader{};
	changed.meta.package_type = 0x10;
	blocked(changed, d);
	changed.meta.install_dir = "BCUS98245";
	changed.read = false;
	assert(inspect(changed, d, hdd) == assessment{} && !changed.read);
	changed.meta.package_type = 0;
	assert(inspect(changed, d, hdd) == assessment{} && !changed.read);
	assert(!inspect(changed, d, hdd, true).error.empty());
	reader unrelated("BCUS00000");
	assert(inspect(unrelated, d, hdd, true) == assessment{} && unrelated.read);
	unrelated.data.emplace_back("USRDIR/EBOOT.BIN", "");
	assert(!inspect(unrelated, d, hdd, true).error.empty());
	reader single;
	single.data.erase(single.data.begin() + 2);
	assert(inspect(single, d, hdd) == assessment{} && !single.exclusive);
	assert(inspect(single, d, hdd, true) == assessment{});
	for (const auto& name : {"USRDIR/Eboot.Bin", "USRDIR/EBOOT.bin.ORIG", "USRDIR/EBOOT.BIN. ",
		"USRDIR/../PARAM.SFO", "USRDIR\\EBOOT.BIN", "USRDIR/A.edat.nexia-off", "USRDIR/EBOOT~1.BIN"})
	{
		auto unsafe = single;
		unsafe.data.emplace_back(name, "");
		blocked(unsafe, d);
	}
	single.meta.install_dir = "BCUS98245";
	assert(!inspect(single, d, hdd, true).error.empty()); // shared PARAM.SFO
	single.data.erase(single.data.begin() + 2);
	assert(inspect(single, d, hdd, true) == assessment{});
	single.meta.install_dir.clear(); // falls back to the header serial
	single.data.emplace_back("param.sfo", "");
	assert(!inspect(single, d, hdd, true).error.empty());
	single.data.pop_back();
	single.meta.install_dir = "BCUS98245/USRDIR";
	assert(!inspect(single, d, hdd, true).error.empty());
	single.meta.install_dir = "BCUS98148";
	assert(!inspect(single, d, hdd, true).error.empty());

	d.pins[hdd + "game"] = status::unsafe;
	blocked(r, d);
	d.pins.clear();
	d.readable = false;
	blocked(r, d);
	d.readable = true;
	d.metadata.push_back({"param.sfo", false});
	blocked(r, d);
	d.metadata.pop_back();
	d.files = {{"a.EDAT", false}};
	d.existing = "UP9000-BCUS98245_00-TESTCONTENT00003";
	blocked(r, d);
	d.files = {{"other.edat.nexia-off", false}};
	blocked(r, d);
	d.files = {{"other.edat", false}};
	assert(good == inspect(r, d, hdd));
	d.existing = first;
	blocked(r, d);
	d.existing = second;
	blocked(r, d);
	d.existing.clear();
	blocked(r, d);
	d.files.clear();
	d.pins[root + "/USRDIR"] = status::unsafe;
	blocked(r, d);
	assert(!inspect(r, d, "E:/somewhere/").error.empty());
	std::cout << "DLC collection scope, review, ID, path and overlap checks passed.\n";
}
