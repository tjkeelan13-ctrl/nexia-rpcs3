#pragma once

#include <string>
#include <string_view>

namespace uwp_cache
{
	// .90 used the release label as its key. Keep its exact bytes for
	// the two reviewed sets of compiler inputs, including the cache-key
	// change itself. Never move these constants to a newer fingerprint.
	inline constexpr std::string_view spu_90 = "548919226f48863624a06881f9d1434ca0703e130ed5dafe035460a5741f6d28";
	// .92 only changes admission and retention of short SPU objects. The
	// existing record format, digest, IR and compiler inputs remain compatible.
	inline constexpr std::string_view spu_92_admission = "2f8392b22a3e535f6522b66c9f6a6591a59a8a90a6a9099b0306da7c0fcd492f";
	// .94 changes background dispatch and cold speculation eligibility.
	// No analysis, generated code, object key or archive changes.
	inline constexpr std::string_view spu_94_dispatch = "c58800ad8b274e0b034a5ae8e669a441c2854af14d360f1388b91270f8587d12";
	// 1.4.0.6 retains parsed PPU objects, admits more short SPU objects
	// and skips store analysis only when neither pass can modify IR.
	// Same LLVM, relocatable object format and full verified IR key.
	inline constexpr std::string_view spu_1406_startup = "e174551e8cdb8018d2df9d260286157c8c9a4e6cc2f27123c768b519a9d05a31";
	// 1.4.0.10 changes only object retention, decoder reuse and counters.
	// The verified optimized IR, cache key and relocatable format are unchanged.
	inline constexpr std::string_view spu_14010_pack = "8ac782fa952f3537ce87248b12894568d3a027f39e0097d25f8e8d105875de6a";
	// 1.4.0.11 binds the timebase as an external in archived code.
	// Timer modules get a distinct verified IR key. Other modules keep
	// the same code generator, object format and launcher ABI.
	inline constexpr std::string_view spu_14011_timer = "b38ec292e76f60aeb6af4fec487fdec8af2181ebeba8b42b647707d6c592118d";
	// 1.4.0.12 elides only empty loop and dead-code passes on fully
	// live, straight-line replay functions. The complete verified IR key,
	// object format, target, LLVM build and launcher ABI are unchanged.
	inline constexpr std::string_view spu_14012_cleanup = "17580638c465b7f9f61a9e7f85bea84d9832491f51a475ba740bca7b9ec3bfec";
	// 1.4.0.38 adds a separately validated SPU update file. The compiler,
	// IR key, LLVM SDK and base object representation match .37 exactly.
	inline constexpr std::string_view spu_14037 = "676e9919096f5f78246d3985fea9d211349e83c88a526c5133a5294b7bae5c54";
	inline constexpr std::string_view spu_14038_updates = "e0eb861d035a108fbfb5d5643ef12c4132c441a838935b8fb2307024aa37c2a4";
	// 1.4.0.41 changes dispatch limits and rejects a missing symbol before
	// publication. The verified IR, object format, target and SDK match .38.
	inline constexpr std::string_view spu_14041_dispatch = "264d192ab36954844d15dc93dc13bfcf76e8bb021624475f5bd7c95f04e1a901";
	// .42 changes worker completion and the traversal of already sorted
	// dispatch prefixes only. The archived LLVM objects are unchanged.
	inline constexpr std::string_view spu_14042_finish = "9b13cc86428b97c50952b1c33b01c5ae820ed8bbff29597d4c15a8e09d65eb7f";
	inline constexpr std::string_view glsl_90 = "0e456f0b1202b4784848b8ecd24d68043c6852533f406719f0f80b79a256ddc3";
	inline constexpr std::string_view legacy_90 =
		"0.1.35.90/0.0.43-1-2c688b73 Alpha | xbox/first-run-and-cache | local_build";

	inline std::string identity(std::string_view inputs, std::string_view baseline, const std::string& isolated)
	{
		if (inputs.size() != 64 || inputs.find_first_not_of("0123456789abcdef") != inputs.npos)
			return "isolated/" + isolated;
		if (inputs == baseline || (baseline == spu_90 && (inputs == spu_92_admission ||
			inputs == spu_94_dispatch || inputs == spu_1406_startup || inputs == spu_14010_pack ||
			inputs == spu_14011_timer || inputs == spu_14012_cleanup)))
			return std::string(legacy_90);
		if (baseline == spu_90 && (inputs == spu_14038_updates || inputs == spu_14041_dispatch || inputs == spu_14042_finish)) inputs = spu_14037;
		return "xbox-codegen-v1/" + std::string(inputs);
	}
}
