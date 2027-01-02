#include "uwp_update_guard.h"

#include <cassert>
#include <map>
#include <vector>

namespace
{
	using namespace uwp_update_guard;
	const std::string hdd = "E:/RPCS3/dev_hdd0/";
	const std::string id = "BCUS98148";
	const std::string title = hdd + "game/" + id;
	const std::string boot = title + "/USRDIR/EBOOT.BIN";

	struct disk
	{
		std::map<std::string, entry> paths{{hdd, entry::directory}, {hdd + "game", entry::directory}};
		prefix data{'S', 'C', 'E', 0, 0, 0, 0, 2, 0, 1, 0, 1};
		bool readable = true;
		entry stat(const std::string& path) const
		{
			const auto found = paths.find(path);
			return found == paths.end() ? entry::absent : found->second;
		}

		bool read(const std::string& path, prefix& out) const
		{
			assert(path == boot);
			out = data;
			return readable;
		}
	};
}

int main()
{
	disk d;
	const auto check = [&] { return inspect(hdd, id, d); };
	assert(check() == executable::clean);
	assert(inspect(hdd, "../S98148", d) == executable::unreadable);
	assert(inspect(hdd, "BCUS9814Z", d) == executable::unreadable);
	assert(inspect("F:/RPCS3/dev_hdd0/", id, d) == executable::unreadable);
	d.paths[title] = entry::directory;
	d.paths[title + "/USRDIR"] = entry::unsafe;
	assert(check() == executable::unreadable);
	d.paths[title + "/USRDIR"] = entry::directory;
	assert(check() == executable::clean);
	d.paths[boot] = entry::file;
	assert(check() == executable::clean);
	d.data[8] = 0x80;
	d.data[9] = 0;
	assert(check() == executable::modified);
	d.data = {0x7f, 'E', 'L', 'F'};
	assert(check() == executable::modified);
	d.readable = false;
	assert(check() == executable::unreadable);
	d.paths[boot + ".ORIG"] = entry::file;
	assert(check() == executable::backup);
	d.paths.erase(boot);
	assert(check() == executable::backup);
	assert(inspect(hdd, "BCUS98245", d) == executable::clean);
	d.paths[boot + ".ORIG"] = entry::unsafe;
	assert(check() == executable::unreadable);
	struct row { bool enabled; };
	std::vector<row> patches;
	assert(!has_patch(patches));
	patches.push_back({false});
	assert(!has_patch(patches));
	patches.push_back({true});
	assert(has_patch(patches));
	const review automatic{}, original{executable::backup}, modified{executable::modified},
		unreadable{executable::unreadable}, patched{executable::clean, true};
	assert(!automatic.held() && automatic.permits(executable::clean));
	for (auto r : {original, modified, unreadable})
	{
		assert(r.held() && !r.warning().empty() && !automatic.permits(r.file));
		assert(!r.permits(executable::unreadable));
	}
	assert(patched.held() && !patched.warning().empty());
	assert(!unreadable.permits(executable::clean));
	assert(modified.permits(executable::modified) && modified.permits(executable::clean));
	assert(!modified.permits(executable::backup));
	assert(original.permits(executable::backup) && !original.permits(executable::modified));
}
