#include "uwp_cache_compat.h"
#include "uwp_spirv_cache.h"
#include "uwp_spu_objects.h"
#include <cassert>

// Match the built-in retry and pack paths with a deterministic test hash.
// The Xbox uses SHA-256 and real glslang/LLVM output.
using digest = uwp_spu::object_pack::key;
static digest hash_bytes(std::string_view bytes)
{
	digest result{};
	std::size_t i = 0;
	for (unsigned char c : bytes)
	{
		auto& b = result[i++ % result.size()];
		b = static_cast<unsigned char>(33u * b + c);
	}
	return result;
}

static bool shader_hash(std::string_view bytes, digest& out)
{
	out = hash_bytes(bytes);
	return true;
}

int main()
{
	using namespace uwp_cache;
	const std::string old = "0.1.35.90/0.0.43-1-2c688b73 Alpha | xbox/first-run-and-cache | local_build";
	const std::string changed(64, 'f');
	assert(identity(spu_90, spu_90, "new package") == old);
	assert(identity(spu_92_admission, spu_90, "next") == old);
	assert(identity(spu_92_admission, glsl_90, "next") != old);
	assert(identity(spu_94_dispatch, spu_90, "next") == old);
	assert(identity(spu_94_dispatch, glsl_90, "next") != old);
	assert(identity(spu_1406_startup, spu_90, "next") == old);
	assert(identity(spu_1406_startup, glsl_90, "next") != old);
	assert(identity(spu_14010_pack, spu_90, "next") == old);
	assert(identity(spu_14010_pack, glsl_90, "next") != old);
	assert(identity(spu_14011_timer, spu_90, "next") == old);
	assert(identity(spu_14011_timer, glsl_90, "next") != old);
	assert(identity(spu_14012_cleanup, spu_90, "next") == old);
	assert(identity(spu_14012_cleanup, glsl_90, "next") != old);
	for (const auto reviewed : {spu_92_admission, spu_94_dispatch, spu_1406_startup, spu_14010_pack,
		spu_14011_timer, spu_14012_cleanup})
	{
		auto altered = std::string(reviewed);
		altered.back() = altered.back() == 'f' ? 'e' : 'f';
		assert(identity(altered, spu_90, "next") != old);
	}
	const auto current = identity(spu_14037, spu_90, "prior");
	assert(current != old && current == "xbox-codegen-v1/" + std::string(spu_14037));
	assert(identity(spu_14038_updates, spu_90, "next") == current);
	assert(identity(spu_14038_updates, glsl_90, "next") != current);
	assert(identity(spu_14041_dispatch, spu_90, "next") == current);
	assert(identity(spu_14041_dispatch, glsl_90, "next") != current);
	assert(identity(spu_14042_finish, spu_90, "next") == current);
	assert(identity(spu_14042_finish, glsl_90, "next") != current);
	auto altered_dispatch = std::string(spu_14042_finish);
	altered_dispatch[0] = altered_dispatch[0] == '0' ? '1' : '0';
	assert(identity(altered_dispatch, spu_90, "other") != current);
	auto modified = std::string(spu_14038_updates);
	modified.back() = modified.back() == 'f' ? 'e' : 'f';
	assert(identity(modified, spu_90, "next") != current);
	assert(identity(glsl_90, glsl_90, "new package") == old);
	assert(identity(changed, glsl_90, "one") != old);
	assert(identity(changed, glsl_90, "one") == identity(changed, glsl_90, "two"));
	assert(identity("", spu_90, "one") != identity("", spu_90, "two"));
	assert(identity(std::string(64, 'z'), spu_90, "one") != old);

	const auto key = [](const std::string& abi, const std::string& ir)
	{
		return hash_bytes("xbox-spu-gameplay-v1\n" + abi + "\nLLVM\nCPU\nfeatures\n" + ir);
	};
	uwp_spu::object_pack before, after;
	before.insert(key(old, "module"), "object");
	assert(after.load(before.save(hash_bytes), hash_bytes));
	const auto spu = identity(spu_14012_cleanup, spu_90, "next");
	// Even with the same object ABI a literal pointer cannot match the
	// external symbol, and different clock calibrations must miss.
	const auto timer = key(spu, "load i64, ptr @spu_timebase_offset; udiv i64 %tsc, 3800000000");
	assert(timer == key(identity(spu_14011_timer, spu_90, "previous"),
		"load i64, ptr @spu_timebase_offset; udiv i64 %tsc, 3800000000"));
	assert(timer != key(old, "load i64, ptr inttoptr (i64 1234 to ptr); udiv i64 %tsc, 3800000000"));
	assert(timer != key(spu, "load i64, ptr @spu_timebase_offset; udiv i64 %tsc, 3799999000"));
	assert(after.lookup(key(spu, "module")) == "object");
	assert(after.lookup(key(spu, "modified module")).empty());
	assert(after.lookup(key(identity(changed, spu_90, "next"), "module")).empty());
	// Tiny programs retain distinct full-IR keys, including the entry
	// address and the smallest change in an embedded immediate.
	const auto first = key(spu, "__spu-0x00004:ret 1");
	const auto second = key(spu, "__spu-0x00004:ret 2");
	const auto third = key(spu, "__spu-0x00008:ret 1");
	assert(first != second && first != third && second != third);
	after.insert(first, "tiny one", 1);
	after.insert(second, "tiny two", 1);
	after.insert(third, "tiny three", 1);
	uwp_spu::object_pack upgraded;
	assert(upgraded.load(after.save(hash_bytes), hash_bytes));
	assert(upgraded.lookup(key(old, "module")) == "object");
	assert(upgraded.lookup(first, 1) == "tiny one");
	assert(upgraded.lookup(second, 1) == "tiny two");
	assert(upgraded.lookup(third, 1) == "tiny three");
	assert(upgraded.lookup(key(identity(changed, spu_90, "next"), "__spu-0x00004:ret 1"), 1).empty());
	assert(upgraded.save(hash_bytes).empty());

	using cache = uwp_shader::spirv_cache;
	const auto shader = [](const std::string& abi, const std::string& title)
	{
		return hash_bytes("glslang/vk12/spv15/no-opt/1/" + abi + "/" + title);
	};
	cache previous("private", shader(old, "BCUS98148"), shader_hash);
	cache::code words;
	unsigned builds = 0;
	const auto translate = [&] {
		++builds;
		words = {0x07230203, 0x00010500, 0, 2, 0, 0x0005000f, 0, 1, 0x6e69616d, 0};
		return true;
	};
	const auto create = [&] { return words.size() == 10; };
	assert(previous.resolve(0, "source", words, translate, create));
	const auto saved = previous.snapshot();
	const auto check = [&](const std::string& abi, const std::string& title, bool hit)
	{
		cache next("private", shader(abi, title), shader_hash);
		assert(next.restore(saved));
		words.clear();
		const auto prior = builds;
		assert(next.resolve(0, "source", words, translate, create));
		assert(builds == prior + (hit ? 0u : 1u));
	};
	check(identity(glsl_90, glsl_90, "next"), "BCUS98148", true);
	check(identity(changed, glsl_90, "next"), "BCUS98148", false);
	check(old, "BCUS98372", false);
}
