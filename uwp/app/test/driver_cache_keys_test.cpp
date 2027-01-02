#include "uwp_driver_cache_keys.h"
#include <cassert>
#include <map>

int main()
{
	using namespace uwp_shader;
	struct properties
	{
		unsigned vendorID, deviceID;
		unsigned char pipelineCacheUUID[16];
	};
	const properties gpu{1, 2, {3, 0, 4}};
	static_assert(!has_driver_payload<properties>(0));
	static_assert(!has_driver_payload<properties>(sizeof(properties)));
	static_assert(!has_driver_payload<properties>(sizeof(properties) + 4));
	static_assert(has_driver_payload<properties>(sizeof(properties) + 16));
	const std::string home = "U:/LocalState/rpcs3/";
	const std::string d = "D:/RPCS3/cache/", e = "E:/RPCS3/cache/", f = "F:/Custom/cache/";
	const std::string relative = "cache/BCUS98148/ppu-" + std::string(28, 'x') +
		"-EBOOT.BIN/shaders_cache/dzn_pipeline_cache.bin";
	// Assign a unique digest to every distinct key, including embedded NULs.
	std::map<std::string, unsigned char> seen;
	const auto hash = [&](std::string_view key, auto& bytes)
	{
		bytes.front() = seen.emplace(std::string(key), static_cast<unsigned char>(seen.size())).first->second;
		return true;
	};
	const auto legacy = [&](const std::string& path) { return driver_cache::path(home, path, hash); };
	const auto from = [&](const std::string& root) { return driver_paths(home, root, root + relative, gpu, hash); };
	const auto paths = from(e);
	const auto& active = paths.front();
	assert(paths.size() == 4 && active == from(d).front() && active == from(f).front());
	assert(active == from(home + "cache/").front());
	assert(paths[1] == legacy(e + relative) && paths[2] == legacy(home + "cache/" + relative));
	assert(paths[3] == legacy(d + relative) && from(f)[1] == legacy(f + relative));
	for (const auto& path : paths) assert(path.starts_with(home + "driver-cache/") && path.ends_with(".bin"));
	assert(compatible_driver(gpu, gpu));
	for (int i = 0; i < 3; ++i)
	{
		auto other = gpu;
		if (!i) ++other.vendorID;
		if (i == 1) ++other.deviceID;
		if (i == 2) ++other.pipelineCacheUUID[15];
		assert(!compatible_driver(other, gpu));
		assert(driver_paths(home, e, e + relative, other, hash).front() != active);
	}
	for (const auto& changed : {std::string(relative).replace(6, 9, "BCUS98372"),
		std::string(relative).replace(20, 1, "A"), std::string(relative).replace(49, 9, "OTHER.BIN")})
	{
		const auto other = driver_paths(home, e, e + changed, gpu, hash);
		assert(other.size() == paths.size());
		for (const auto& path : other) assert(std::find(paths.begin(), paths.end(), path) == paths.end());
	}
	for (const auto& source : {d + relative, e + "cache/vsh/test", e + relative + ".tmp",
		e + relative.substr(0, 49) + "../" + relative.substr(49),
		e + std::string(relative).replace(20, 1, "?"), e + std::string(relative).replace(6, 1, ".")})
	{
		const auto fallback = driver_paths(home, e, source, gpu, hash);
		assert(fallback.size() == 1 && fallback.front() == legacy(source));
	}
	assert(driver_paths(home, e, "", gpu, hash).empty());
	assert(driver_paths("", e, e + relative, gpu, hash).empty());
	assert(driver_paths(home, e, e + relative, gpu, [](auto, auto&) { return false; }).empty());

	const auto disk = e + relative;
	std::map<std::string, int> stamps{{disk, 4}, {paths[3], 3}, {active, 2}, {paths[1], 2}};
	std::vector<std::string> tried;
	const auto restore = [&](const std::string& valid)
	{
		tried.clear();
		return restore_driver_cache(paths, disk, [&](const auto& path, auto& mtime)
		{
			if (!stamps.contains(path)) return false;
			mtime = stamps.at(path);
			return true;
		}, [&](const auto& path, auto limit)
		{
			assert(limit == (path == disk ? driver_cache::legacy_limit : driver_cache::max_file));
			tried.push_back(path);
			return path == valid;
		});
	};
	assert(restore(paths[3]) && tried == std::vector<std::string>({disk, paths[3]}));
	assert(!restore("") && tried == std::vector<std::string>({disk, paths[3], active, paths[1]}));
	stamps[active] = 4;
	assert(restore(active) && tried.size() == 1);
	stamps.clear();
	assert(!restore("") && tried.empty());
}
