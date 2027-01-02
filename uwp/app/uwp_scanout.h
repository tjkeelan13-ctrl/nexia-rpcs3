#pragma once

#include "uwp_spu_defaults.h"
#include "uwp_rsx_progress.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string_view>
#if defined(__SSSE3__) || defined(__AVX2__)
#include <immintrin.h>
#endif

namespace uwp_rsx
{
	// Only known full releases inherit the graphics default. A display
	// name match is useful for classifying reports, never for overrides.
	inline constexpr bool is_lbp3(std::string_view title)
	{
		return uwp_spu::lbp3_release(title);
	}

	// A forced background load normally transfers the whole guest image
	// before placing the live surfaces over it. Subtract those rectangles
	// without changing their order. Limit both CPU work and Vulkan regions.
	struct atlas_background
	{
		using word = std::uint32_t;
		using size = std::uint64_t;
		struct rect
		{
			word x, y, w, h;
			word offset{}, stride{};
		};
		static constexpr unsigned limit = 12;
		std::array<rect, limit> gaps{};
		word count{}, bytes{}, pixels_bytes{}, saved{};

		template<class Sections>
		bool plan(word w, word h, word pitch, size available, const Sections& sections)
		{
			if (!w || !h || w > 4096 || h > 4096 || pitch < w * 4 || (pitch & 3u) ||
				size{pitch} * (h - 1) + w * 4 > available ||
				!sections.size() || sections.size() > limit || w * h < 65536) return false;

			count = 1;
			gaps[0] = {0, 0, w, h};
			for (const auto& s : sections)
			{
				const word x = s.dst_x, y = s.dst_y, width = s.dst_w, height = s.dst_h;
				if (!width || !height || x >= w || y >= h || width > w - x || height > h - y)
					return false;
				std::array<rect, limit> next{};
				word used = 0;
				const auto emit = [&](word x0, word y0, word x1, word y1)
				{
					if (x0 == x1 || y0 == y1) return true;
					if (used == limit) return false;
					next[used++] = {x0, y0, x1 - x0, y1 - y0};
					return true;
				};
				for (word i = 0; i < count; ++i)
				{
					const auto& r = gaps[i];
					const word x1 = r.x + r.w, y1 = r.y + r.h;
					const word left = x > r.x ? x : r.x, top = y > r.y ? y : r.y;
					const word right = x + width < x1 ? x + width : x1;
					const word bottom = y + height < y1 ? y + height : y1;
					if (left >= right || top >= bottom)
					{
						if (!emit(r.x, r.y, x1, y1)) return false;
						continue;
					}
					if (!emit(r.x, r.y, x1, top) || !emit(r.x, bottom, x1, y1) ||
						!emit(r.x, top, left, bottom) || !emit(right, top, x1, bottom)) return false;
				}
				gaps = next;
				count = used;
			}

			// D3D12 placed footprints need 512-byte offsets and 256-byte
			// pitches. Include all that padding in the break-even check.
			bytes = pixels_bytes = 0;
			for (word i = 0; i < count; ++i)
			{
				auto& r = gaps[i];
				r.offset = (bytes + 511u) & ~511u;
				r.stride = (r.w * 4 + 255u) & ~255u;
				bytes = r.offset + r.h * r.stride;
				pixels_bytes += r.w * r.h * 4;
			}
			saved = w * h * 4 - pixels_bytes;
			return count && bytes <= w * h * 3 && bytes <= (4u << 20);
		}

		// A single linear host image can go straight into fresh upload
		// storage. Match exactly the driver's 2- or 4-byte shuffle units.
		// Keep the full source stride for copy.bufferRowLength. Padding
		// bytes are never sampled, so leave them out of the CPU copy.
		template<class Layout, class Options>
		static bool linear(const Layout& layout, const Options& options, word pitch, word footprint)
		{
			if (!options.require_upload || !options.require_swap || options.require_deswizzle ||
				(options.element_size != 2 && options.element_size != 4) ||
				options.block_length != 4 / options.element_size || options.deferred_cmds.size() != 1 ||
				layout.layer || layout.level || layout.border || layout.depth != 1 ||
				!layout.width_in_texel || !layout.height_in_texel ||
				layout.width_in_block != layout.width_in_texel || layout.height_in_block != layout.height_in_texel ||
				layout.pitch_in_block < layout.width_in_block || size{layout.pitch_in_block} * 4 != pitch ||
				(pitch & 255u) || size{pitch} * layout.height_in_texel != footprint ||
				size{layout.width_in_texel} * layout.height_in_texel * 4 < (512u << 10) ||
				footprint > (4u << 20)) return false;
			const auto [src, length] = layout.data.raw();
			const auto& transfer = options.deferred_cmds.front();
			return src && src == transfer.src && transfer.length == footprint && length >= footprint;
		}

		// Large single-plane, linear images can be staged in a narrower
		// footprint than guest pitch. Validate the exact deferred transfer
		// before using its word size. The swap loop processes whole dwords.
		template<class Layout, class Options>
		static word compact_pitch(const Layout& layout, const Options& options, word pitch, word footprint, word texel)
		{
			if (!options.require_upload || !options.require_swap || options.require_deswizzle ||
				(options.element_size != 2 && options.element_size != 4) ||
				(texel != 2 && texel != 4 && texel != 8 && texel != 16) ||
				static_cast<word>(options.block_length) != texel / options.element_size ||
				options.deferred_cmds.size() != 1 || layout.layer || layout.level || layout.border ||
				layout.depth != 1 || !layout.width_in_texel || !layout.height_in_texel ||
				layout.width_in_block != layout.width_in_texel || layout.height_in_block != layout.height_in_texel ||
				layout.pitch_in_block < layout.width_in_block || size{layout.pitch_in_block} * texel != pitch ||
				size{pitch} * layout.height_in_texel != footprint || footprint > (8u << 20)) return 0;
			const auto row = layout.width_in_texel * texel;
			const word stride = (row + 255u) & ~255u;
			if ((row & 3u) || size{row} * layout.height_in_texel < (512u << 10) ||
				size{stride} * layout.height_in_texel > (4u << 20)) return 0;
			const auto [src, length] = layout.data.raw();
			const auto& transfer = options.deferred_cmds.front();
			return src && src == transfer.src && !transfer.dst && transfer.length == footprint && length >= footprint ? stride : 0;
		}

		// LBP3 can upload three full-size, single-plane images in one
		// frame. Stream whole cache lines directly into fresh mapped
		// storage. Do not touch guest or destination row padding.
		template<unsigned Unit>
		static bool stream_linear(std::uint8_t* dst, const std::uint8_t* src, word row, word height, word pitch, word stride)
		{
			static_assert(Unit == 2 || Unit == 4);
#if defined(__AVX2__)
			if (!dst || !src || (reinterpret_cast<std::uintptr_t>(dst) & 63u) || pitch < row || row != stride ||
				size{pitch} * height > (8u << 20) ||
				!row || (row & 63u) || size{row} * height < (1u << 20) || size{row} * height > (4u << 20))
				return false;
			const auto mask = _mm256_broadcastsi128_si256(Unit == 2 ?
				_mm_setr_epi8(1,0,3,2,5,4,7,6,9,8,11,10,13,12,15,14) :
				_mm_setr_epi8(3,2,1,0,7,6,5,4,11,10,9,8,15,14,13,12));
			const word rows = pitch == row ? 1 : height;
			const word bytes = pitch == row ? row * height : row;
			for (word y = 0; y < rows; ++y)
			for (word i = 0; i < bytes; i += 64)
			{
				__m256i a, b;
				std::memcpy(&a, src + y * pitch + i, 32);
				std::memcpy(&b, src + y * pitch + i + 32, 32);
				_mm256_stream_si256(reinterpret_cast<__m256i*>(dst + y * stride + i), _mm256_shuffle_epi8(a, mask));
				_mm256_stream_si256(reinterpret_cast<__m256i*>(dst + y * stride + i + 32), _mm256_shuffle_epi8(b, mask));
			}
			_mm_sfence();
			return true;
#else
			(void)dst; (void)src; (void)row; (void)height; (void)pitch; (void)stride;
			return false;
#endif
		}

		// Copy raw guest words, preserving float payloads and channel order.
		// Each row ends at its last texel. Do not read alignment padding.
		template<unsigned Unit>
		void stage(std::uint8_t* dst, const std::uint8_t* src, word pitch) const
		{
			static_assert(Unit == 2 || Unit == 4);
			for (word i = 0; i < count; ++i)
			{
				const auto& r = gaps[i];
				for (word y = 0; y < r.h; ++y)
				{
					const auto* in = src + size{r.y + y} * pitch + r.x * 4;
					auto* out = dst + r.offset + y * r.stride;
					word x = 0;
#if defined(__SSSE3__) || defined(__AVX2__)
					// Swap only within each guest scalar. Keep the tail
					// scalar so a row never reads beyond the last pixel.
					const auto mask = Unit == 2 ?
						_mm_setr_epi8(1,0,3,2,5,4,7,6,9,8,11,10,13,12,15,14) :
						_mm_setr_epi8(3,2,1,0,7,6,5,4,11,10,9,8,15,14,13,12);
#ifdef __AVX2__
					for (; x + 32 <= r.w * 4; x += 32)
					{
						__m256i v;
						std::memcpy(&v, in + x, 32);
						v = _mm256_shuffle_epi8(v, _mm256_broadcastsi128_si256(mask));
						std::memcpy(out + x, &v, 32);
					}
#else
					for (; x + 16 <= r.w * 4; x += 16)
					{
						__m128i v;
						std::memcpy(&v, in + x, 16);
						v = _mm_shuffle_epi8(v, mask);
						std::memcpy(out + x, &v, 16);
					}
#endif
#endif
					for (; x < r.w * 4; x += 4)
					{
						word v;
						std::memcpy(&v, in + x, 4);
						v = ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
						if constexpr (Unit == 4) v = (v << 16) | (v >> 16);
						std::memcpy(out + x, &v, 4);
					}
				}
			}
		}
	};

	// A short list of recently created Vulkan views. The regular cache or
	// the current draw owns a watched view until retire() accepts it. A
	// retired image may only be overwritten in a later batch of bindings,
	// in the same recording, through the usual shader -> transfer barriers.
	// This list never serves pixels or keeps references to source surfaces.
	template<class View>
	class temporary_views
	{
		enum class state { watched, pending, ready };
		struct entry
		{
			View view{};
			state stage{};
		};
		std::array<entry, 12> entries{};
		std::uint64_t recording{};
		unsigned cursor{}, retained{};

	public:
		template<class Release>
		void begin(std::uint64_t id, Release release)
		{
			if (recording == id) return;
			for (auto& slot : entries)
			{
				if (slot.stage != state::watched) release(slot.view);
				slot = {};
			}
			cursor = retained = 0;
			recording = id;
		}

		void watch(View view)
		{
			if (!recording || !view) return;
			// Forgetting a watched view just restores normal disposal.
			for (unsigned n = 0; n < entries.size(); ++n)
			{
				auto& slot = entries[cursor];
				if (++cursor == entries.size()) cursor = 0;
				if (slot.stage == state::watched)
				{
					slot.view = view;
					return;
				}
			}
		}

		bool retire(View view)
		{
			if (!recording || !view) return false;
			for (auto& slot : entries)
			{
				if (slot.view != view) continue;
				if (retained >= 4)
				{
					slot = {};
					return false;
				}
				slot.stage = state::pending;
				++retained;
				return true;
			}
			return false;
		}

		void finish_bindings()
		{
			if (!retained) return;
			for (auto& slot : entries)
				if (slot.stage == state::pending) slot.stage = state::ready;
		}

		template<class Matches>
		View take(Matches matches)
		{
			if (retained)
			{
				for (auto& slot : entries)
				{
					if (slot.stage != state::ready || !matches(slot.view)) continue;
					const auto view = slot.view;
					slot = {};
					--retained;
					return view;
				}
			}
			return {};
		}
	};

	// Identify complete, disjoint native 2D snapshots before skipping a
	// clear or grouping copies by input image. No pixels may be reordered
	// if two destination rectangles overlap. Bound the pairwise checks.
	struct color_snapshot
	{
		using word = std::uint32_t;
		static constexpr word limit = 16;

		template<class Region>
		static bool covers(word width, word height, const Region* regions, word count)
		{
			if (!width || !height || !count || count > limit) return false;
			std::uint64_t area = 0;
			for (word i = 0; i < count; ++i)
			{
				const auto& s = regions[i];
				const word x = s.dst_x, y = s.dst_y, w = s.dst_w, h = s.dst_h;
				if (s.level || s.dst_z || !w || !h || x >= width || y >= height ||
					w > width - x || h > height - y || s.src_w != w || s.src_h != h) return false;
				for (word j = 0; j < i; ++j)
				{
					const auto& t = regions[j];
					if (x < word{t.dst_x} + t.dst_w && t.dst_x < x + w &&
						y < word{t.dst_y} + t.dst_h && t.dst_y < y + h) return false;
				}
				area += std::uint64_t{w} * h;
			}
			return area == std::uint64_t{width} * height;
		}
	};

	// Lay out a group of independent color conversions in a single
	// scratch buffer. Every active row has exactly the same byte span
	// before and after conversion. Padding never enters the image.
	struct color_conversion
	{
		using word = std::uint32_t;
		static constexpr word limit = 64;
		static constexpr word capacity = 4u << 20;
		word bytes{};

		// Vulkan regions may still become separate D3D12 commands.
		// Fuse vertically adjacent rows or consecutive volume slices
		// only if the placed footprints are physically adjacent too.
		template<class Copy>
		static word compact(Copy* copies, word count, word texel, bool volume)
		{
			word used = 0;
			for (word i = 0; i < count; ++i)
			{
				const auto& next = copies[i];
				if (used)
				{
					auto& prev = copies[used - 1];
					const auto& pos = prev.imageOffset;
					auto& size = prev.imageExtent;
					const auto span = std::uint64_t{prev.bufferRowLength} * texel * size.height * size.depth;
					if (prev.bufferOffset + span == next.bufferOffset && prev.bufferRowLength == next.bufferRowLength &&
						prev.imageSubresource.mipLevel == next.imageSubresource.mipLevel &&
						prev.imageSubresource.baseArrayLayer == next.imageSubresource.baseArrayLayer &&
						pos.x == next.imageOffset.x && size.width == next.imageExtent.width)
					{
						if (volume && pos.y == next.imageOffset.y && size.height == next.imageExtent.height &&
							pos.z + static_cast<int>(size.depth) == next.imageOffset.z)
						{
							++size.depth;
							continue;
						}
						if (!volume && pos.y + static_cast<int>(size.height) == next.imageOffset.y)
						{
							size.height += next.imageExtent.height;
							continue;
						}
					}
				}
				if (used != i) copies[used] = next;
				++used;
			}
			return used;
		}

		template<class Region>
		bool append(const Region* regions, word i, word width, word height, word slices,
			word src_bytes, word dst_bytes, word& offset, word& pitch)
		{
			if (i >= limit || !src_bytes || src_bytes >= 65536 || src_bytes != dst_bytes || (src_bytes & 3u))
				return false;
			const auto& s = regions[i];
			const word x = s.dst_x, y = s.dst_y, w = s.dst_w, h = s.dst_h;
			if (!w || !h || s.dst_z >= slices || x >= width || y >= height ||
				w > width - x || h > height - y) return false;
			// Distinct slices or mip levels cannot overlap. Otherwise keep
			// the original command order if even one texel is shared.
			for (word j = 0; j < i; ++j)
			{
				const auto& t = regions[j];
				if (t.level == s.level && t.dst_z == s.dst_z &&
					x < word{t.dst_x} + t.dst_w && t.dst_x < x + w &&
					y < word{t.dst_y} + t.dst_h && t.dst_y < y + h) return false;
			}

			// Match D3D12 footprints. Each offset starts on a whole
			// shuffle word even when the previous region was only one row.
			offset = (bytes + 511u) & ~511u;
			pitch = (src_bytes + 255u) & ~255u;
			if (h > (capacity - offset) / pitch) return false;
			bytes = offset + h * pitch;
			return true;
		}

		// A lone 2D copy can use the same placed footprint. Keep small
		// rows on the original path and bound the extra work to at most
		// one row's worth of padding per row. Only whole shuffle words
		// may separate live texels from padding.
		template<class Region>
		word single_pitch(const Region& s, word width, word height, word src_bytes, word dst_bytes)
		{
			word offset, pitch;
			if (bytes || s.level || s.dst_h < 2 || src_bytes < 128 ||
				!append(&s, 0, width, height, 1, src_bytes, dst_bytes, offset, pitch)) return 0;
			return pitch;
		}
	};

	// Additional LBP3 masks outside the small one-level watch. Bound the
	// number of pages protected synchronously even for mipmapped images.
	inline bool watch_mask(bool sampled, bool mask, unsigned width, unsigned height, unsigned levels, std::uint64_t bytes)
	{
		return sampled && mask && width && height && width <= 2048 && height <= 2048 &&
			levels && levels <= 12 && bytes >= 4096 && bytes <= (4u << 20);
	}

	// A send stalled on the guest event queue can outlive the driver's
	// default one-second label timeout. A single pressured LBP3 wait
	// may keep checking the real label while both senders are blocked.
	// Preserve the regular command servicing, stop and pause paths.
	struct label_drain
	{
		using us = std::uint64_t;
		static constexpr us normal = 1'000'000, limit = 6'000'000, tail = 200'000;
		bool checked{}, extended{};
		us until{};

		bool defer(us now, us elapsed, us timeout, bool paired, std::atomic<us>& eligible, bool recent = false)
		{
			if (timeout != normal || elapsed <= normal || elapsed >= limit) return false;
			if (!checked)
			{
				checked = true;
				if (!paired && !recent) return false;
				auto permit = eligible.load(std::memory_order_relaxed);
				if (now < permit || !eligible.compare_exchange_strong(permit, now + 15'000'000, std::memory_order_relaxed))
					return false;
				extended = true;
				until = elapsed + tail;
			}
			if (!extended) return false;
			if (paired) until = elapsed + tail;
			return elapsed < until;
		}
	};

	// Count commands recorded for registered main-memory tiles. The
	// setting alone cannot tell whether any transfers used these paths.
	struct tile_trace
	{
		using word = std::uint32_t;
		static constexpr word active = 32;
		std::atomic<word> flags{}, encodes{}, decodes{};
		std::atomic<word> partial_loads{}, full_loads{}, aliases{};
		std::atomic<std::uint64_t> saved_bytes{};
		std::atomic<word> linear_loads{}, other_loads{};
		std::atomic<std::uint64_t> upload_us{}, temporary_us{};
		std::atomic<word> recycled{}, allocated{};
		std::atomic<std::uint64_t> provision_us{}, refresh_us{};
		std::atomic<std::uint64_t> lookup_us{}, lock_us{}, background_us{}, sections_us{};
		std::atomic<std::uint64_t> typeless_us{}, scaled_us{}, direct_us{}, native_us{};
		std::atomic<word> input_regions{}, saved_commands{}, multi_calls{}, batched_calls{};
		std::atomic<word> color_regions{}, depth_regions{}, merged_regions{}, merged_calls{};
		std::atomic<std::uint64_t> merged_us{}, multi_conversion_us{};
		std::atomic<word> padded_singles{}, aligned_singles{}, peak_single_us{};
		std::atomic<word> remapped{}, protected_masks{};
		std::atomic<word> misses{}, backgrounds{}, compact_loads{};
		std::atomic<std::uint64_t> compact_bytes{};
		std::atomic<word> expired{}, paired{}, extended{}, released{}, peak_extra{};
		std::atomic<std::uint64_t> eligible{};
		std::atomic<word> streamed{}, tiled_targets{}, image_flags{};
		enum image_flag : word
		{
			bad_pitch = 1u << 28, bad_layout = 1u << 29, volume_alias = 1u << 30, display_offset = 1u << 31
		};

		void begin(bool enabled)
		{
			flags = 0;
			encodes = decodes = 0;
			partial_loads = full_loads = aliases = 0;
			saved_bytes = 0;
			linear_loads = other_loads = 0;
			upload_us = temporary_us = 0;
			recycled = allocated = 0;
			provision_us = refresh_us = 0;
			lookup_us = lock_us = background_us = sections_us = 0;
			typeless_us = scaled_us = direct_us = native_us = 0;
			input_regions = saved_commands = multi_calls = batched_calls = 0;
			color_regions = depth_regions = merged_regions = merged_calls = 0;
			merged_us = multi_conversion_us = 0;
			padded_singles = aligned_singles = peak_single_us = 0;
			remapped = protected_masks = 0;
			misses = backgrounds = compact_loads = 0;
			compact_bytes = 0;
			expired = paired = extended = released = peak_extra = 0;
			eligible = 0;
			streamed = tiled_targets = image_flags = 0;
			if (enabled) flags = active;
		}

		bool lbp3() const
		{
			return (flags.load(std::memory_order_relaxed) & active) != 0;
		}

		void extra_time(std::uint64_t elapsed)
		{
			if (elapsed <= label_drain::normal) return;
			const auto units = (elapsed - label_drain::normal - 1) / 25'000 + 1;
			const auto value = units > 255 ? 255u : static_cast<word>(units);
			auto old = peak_extra.load(std::memory_order_relaxed);
			while (old < value && !peak_extra.compare_exchange_weak(old, value, std::memory_order_relaxed)) {}
		}

		std::array<word, 2> detail32() const
		{
			if (!lbp3()) return {};
			const auto bounded = [](const std::atomic<word>& field, word limit)
			{
				const word value = field.load(std::memory_order_relaxed);
				return value > limit ? limit : value;
			};
			return {0xc3000000u | bounded(expired, 15) | (bounded(paired, 15) << 4) |
				(bounded(extended, 15) << 8) | (bounded(released, 15) << 12) | (bounded(peak_extra, 255) << 16),
				bounded(streamed, 65535) | (bounded(tiled_targets, 4095) << 16) | image_flags.load(std::memory_order_relaxed)};
		}

		std::array<word, 2> detail15() const
		{
			constexpr auto order = std::memory_order_relaxed;
			const auto limited = [](std::uint64_t n) { return n < 65535 ? static_cast<word>(n) : 65535u; };
			return {limited(partial_loads.load(order)) | (limited(full_loads.load(order)) << 16),
				limited(saved_bytes.load(order) >> 20) | (limited(aliases.load(order)) << 16)};
		}

		// Per-launch, like the tile counts above. Upload work may be
		// nested within temporary texture work. These times may overlap.
		std::array<word, 2> detail16() const
		{
			constexpr auto order = std::memory_order_relaxed;
			const auto limited = [](std::uint64_t n) { return n < 65535 ? static_cast<word>(n) : 65535u; };
			return {limited(linear_loads.load(order)) | (limited(other_loads.load(order)) << 16),
				limited(upload_us.load(order) / 1000) | (limited(temporary_us.load(order) / 1000) << 16)};
		}

		// Subsets of temporary_us. Storage and view setup exclude pixel
		// copies. A refresh updates an existing dynamic cache entry.
		std::array<word, 2> detail17() const
		{
			constexpr auto order = std::memory_order_relaxed;
			const auto limited = [](std::uint64_t n) { return n < 65535 ? static_cast<word>(n) : 65535u; };
			return {limited(recycled.load(order)) | (limited(allocated.load(order)) << 16),
				limited(provision_us.load(order) / 1000) | (limited(refresh_us.load(order) / 1000) << 16)};
		}

		// Cumulative per launch. Count actual guest pixels, not heap padding.
		// A miss includes a bypass of the temporary cache. Section recording
		// includes any required format conversion and layout transitions.
		std::array<word, 4> detail18() const
		{
			constexpr auto order = std::memory_order_relaxed;
			const auto pair = [](std::uint64_t a, std::uint64_t b)
			{
				return static_cast<word>((a > 65535 ? 65535 : a) | ((b > 65535 ? 65535 : b) << 16));
			};
			return {pair(lookup_us.load(order) / 1000, lock_us.load(order) / 1000),
				pair(background_us.load(order) / 1000, sections_us.load(order) / 1000),
				pair(misses.load(order), backgrounds.load(order)),
				pair(compact_loads.load(order), compact_bytes.load(order) >> 20)};
		}

		// Mutually exclusive groups of section recording time. A conversion
		// takes precedence over scaling when both occur within the same call.
		std::array<word, 4> detail19() const
		{
			constexpr auto order = std::memory_order_relaxed;
			const auto pair = [](std::uint64_t a, std::uint64_t b)
			{
				return static_cast<word>((a > 65535 ? 65535 : a) | ((b > 65535 ? 65535 : b) << 16));
			};
			return {pair(typeless_us.load(order) / 1000, scaled_us.load(order) / 1000),
				pair(direct_us.load(order) / 1000, native_us.load(order) / 1000),
				pair(input_regions.load(order) / 16, saved_commands.load(order)),
				pair(multi_calls.load(order), batched_calls.load(order))};
		}

		std::array<word, 4> detail20() const
		{
			constexpr auto order = std::memory_order_relaxed;
			const auto pair = [](std::uint64_t a, std::uint64_t b)
			{
				return static_cast<word>((a > 65535 ? 65535 : a) | ((b > 65535 ? 65535 : b) << 16));
			};
			return {pair(color_regions.load(order) / 16, depth_regions.load(order) / 16),
				pair(merged_regions.load(order) / 16, merged_calls.load(order)),
				pair(merged_us.load(order) / 1000, multi_conversion_us.load(order) / 1000),
				pair(remapped.load(order), protected_masks.load(order))};
		}

		void observe_single(std::uint64_t elapsed)
		{
			constexpr auto order = std::memory_order_relaxed;
			const word us = elapsed > UINT32_MAX ? UINT32_MAX : static_cast<word>(elapsed);
			word prior = peak_single_us.load(order);
			while (prior < us && !peak_single_us.compare_exchange_weak(prior, us, order)) {}
		}

		// Per launch. The peak covers all single-region conversions,
		// including those which used the original path.
		std::array<word, 2> detail22() const
		{
			constexpr auto order = std::memory_order_relaxed;
			const auto limited = [](word n) { return n < 65535u ? n : 65535u; };
			return {limited(padded_singles.load(order)) | (limited(aligned_singles.load(order)) << 16),
				peak_single_us.load(order)};
		}

		void encode(word rows, bool partial, bool pitch_matches)
		{
			constexpr auto order = std::memory_order_relaxed;
			const word seen = flags.load(order);
			if (!seen) return;
			encodes.fetch_add(1, order);
			const word bits = (rows == 720 ? 1u : 0u) | (partial ? 4u : 0u) | (!pitch_matches ? 8u : 0u);
			if (bits & ~seen) flags.fetch_or(bits, order);
		}

		void decode(word rows, bool unsupported_mipmaps)
		{
			constexpr auto order = std::memory_order_relaxed;
			const word seen = flags.load(order);
			if (!seen) return;
			if (!unsupported_mipmaps) decodes.fetch_add(1, order);
			const word bits = unsupported_mipmaps ? 16u : (rows == 720 ? 2u : 0u);
			if (bits & ~seen) flags.fetch_or(bits, order);
		}

		word counts() const
		{
			const auto limited = [](word n) { return n < 65535u ? n : 65535u; };
			return limited(encodes.load(std::memory_order_relaxed)) |
				(limited(decodes.load(std::memory_order_relaxed)) << 16);
		}
	};

	// Display buffers are in RSX local memory. GCM main-memory tiling
	// does not describe these rows, even if that option is enabled.
	struct scanout_stats
	{
		using word = std::uint32_t;
		using size = std::uint64_t;
		std::atomic<bool> enabled{};
		std::atomic<word> render{}, cached{}, linear{}, pitch_rejected{}, offset_applied{}, invalid{};
		std::atomic<word> width{}, height{}, pitch{};
		tile_trace tiles{};

		// Enable registered *main-memory* tiles before the per-game
		// configuration is applied. Local display memory stays linear.
		static constexpr bool tiled_default(std::string_view title)
		{
			return title == "BCUS98372" || is_lbp3(title);
		}

		void begin(std::string_view title)
		{
			uwp_rsx_progress::reset_pressure();
			tiles.begin(is_lbp3(title));
			enabled = false;
			render = cached = linear = pitch_rejected = offset_applied = invalid = 0;
			width = height = pitch = 0;
			enabled = title == "BCUS98372";
		}

		// BCUS98372 uses the same transfer heap and byte ordering. Only
		// share the exact linear staging path, never the LBP3 title flag.
		bool stage_linear() const
		{
			return tiles.lbp3() || enabled.load(std::memory_order_relaxed);
		}

		bool record(word w, word h, word stride)
		{
			if (!enabled.load(std::memory_order_relaxed)) return false;
			width.store(w, std::memory_order_relaxed);
			height.store(h, std::memory_order_relaxed);
			pitch.store(stride, std::memory_order_relaxed);
			return true;
		}

		// Only replace a known, conflicting *linear* view. The normal
		// invalidate/upload path needs the entire pitch x height range.
		static constexpr bool reject_pitch(word w, word h, word stride, word cached_stride,
			bool swizzled, bool can_upload, word address, word local_base, word local_bytes)
		{
			if (!can_upload || swizzled || !w || h < 2 || !cached_stride || cached_stride == stride ||
				(stride & 3u) || (address & 3u) || size{w} * 4 > stride || address < local_base) return false;
			const size bytes = size{stride} * h;
			return bytes + (address - local_base) <= local_bytes && bytes + address <= (size{1} << 32);
		}

		// Map only the bytes actually written. The final row need not
		// have trailing padding. Check the quotient before multiplying.
		static constexpr size map_bytes(word w, word h, word stride, size offset,
			size row_pitch, size subresource, size allocation)
		{
			const size row = size{w} * 4;
			if (!w || !h || row > stride || row > row_pitch || (stride & 3u) ||
				((row_pitch | offset) & 3u) || offset > allocation) return 0;
			const size remaining = allocation - offset;
			const size limit = remaining < subresource ? remaining : subresource;
			if (row > limit || h - 1 > (limit - row) / row_pitch) return 0;
			return (h - 1) * row_pitch + row;
		}
	};

	inline scanout_stats scanout;
}
