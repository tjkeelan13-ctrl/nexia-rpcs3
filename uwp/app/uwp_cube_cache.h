#pragma once

#include <array>
#include <atomic>
#include <cstdint>

namespace uwp_cube_cache
{
	using word = std::uint32_t;
	using sample = std::array<word, 2>;
	inline std::atomic<word> adjusted{}, aliases{};

	inline sample read()
	{
		return {adjusted.load(std::memory_order_relaxed), aliases.load(std::memory_order_relaxed)};
	}

	// Layout generation includes cross-face alignment, block rounding and
	// borders. A sum of the pixel counts alone can omit the end of face 5.
	// Use the final supplied byte, never the padding after the last face.
	template<class Layouts, class Readable>
	word upload_span(const Layouts& parts, word levels, word base, word estimate, Readable readable)
	{
		if (!levels || levels > 16 || parts.size() != 6 * levels) return 0;
		const auto& first = parts.front();
		const auto& last = parts.back();
		if (first.layer || first.level || last.layer != 5 || last.level != levels - 1) return 0;
		const auto begin = reinterpret_cast<std::uintptr_t>(first.data.raw().first);
		const auto [tail, length] = last.data.raw();
		const auto end = reinterpret_cast<std::uintptr_t>(tail);
		if (!begin || end < begin || !length || length > UINT32_MAX || end - begin > UINT32_MAX - length) return 0;
		const auto bytes = static_cast<word>(end - begin + length);
		if (bytes - 1 > UINT32_MAX - base) return 0;
		if (bytes > estimate && !readable(base + estimate, bytes - estimate)) return 0;
		if (bytes != estimate) adjusted.fetch_add(1, std::memory_order_relaxed);
		return bytes;
	}

	// Matching only the dimensions and format allows a 3D texture of
	// depth six, or a cube with a different per-face mip stride, to hit.
	template<class Section, class Attr>
	bool compatible(const Section& section, const Attr& attr, bool want_cube, bool have_cube)
	{
		if (!want_cube && !have_cube) return true;
		if (have_cube == want_cube && section.get_mipmaps() == attr.mipmaps &&
			section.is_swizzled() == attr.swizzled && section.get_rsx_pitch() == attr.pitch)
			return true;
		aliases.fetch_add(1, std::memory_order_relaxed);
		return false;
	}

	// Reconstructed faces can share an address and dimensions but have
	// different contributors. Compare identities only, never dereference
	// a source carried by an older snapshot.
	template<class Desc>
	bool same_faces(const Desc& a, const Desc& b)
	{
		if (a.external_handle != b.external_handle || a.force_bg_load != b.force_bg_load ||
			a.pitch != b.pitch || a.slice_h != b.slice_h || a.swizzled != b.swizzled ||
			a.sections_to_copy.size() != b.sections_to_copy.size()) return false;
		for (unsigned i = 0; i < a.sections_to_copy.size(); ++i)
		{
			const auto& x = a.sections_to_copy[i];
			const auto& y = b.sections_to_copy[i];
			if (x.src != y.src || x.xform != y.xform || x.base_addr != y.base_addr || x.level != y.level ||
				x.src_x != y.src_x || x.src_y != y.src_y || x.src_w != y.src_w || x.src_h != y.src_h ||
				x.dst_x != y.dst_x || x.dst_y != y.dst_y || x.dst_z != y.dst_z || x.dst_w != y.dst_w || x.dst_h != y.dst_h)
				return false;
		}
		return true;
	}
}
