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
	const auto spu = identity(spu_90, spu_90, "next");
	assert(after.lookup(key(spu, "module")) == "object");
	assert(after.lookup(key(spu, "modified module")).empty());
	assert(after.lookup(key(identity(changed, spu_90, "next"), "module")).empty());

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
