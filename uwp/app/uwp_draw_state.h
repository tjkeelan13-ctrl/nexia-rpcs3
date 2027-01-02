#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>
#if defined(__AVX2__)
#include <immintrin.h>
#elif defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif

namespace uwp_draw
{
	// A transfer or overlay can end and reopen a pass without changing
	// the recording. Invalidate hints on every active-pass map mutation.
	inline std::atomic<std::uint64_t> pass_revision{1};

	template <typename Pass, typename Framebuffer>
	struct pass_hint
	{
		std::uint64_t revision{}, recording{};
		Pass pass{};
		Framebuffer fbo{};

		bool matches(std::uint64_t current, std::uint64_t id, Pass requested, Framebuffer target) const
		{
			return current == revision && id && id == recording && requested && requested == pass && target && target == fbo;
		}
	};

	// Both handles were already compared. Descriptor allocation
	// can flush a command list, so check the recording again after binding.
	inline constexpr bool keep_pass(bool matched, bool programmable_blend, std::uint64_t recording,
		std::uint64_t current)
	{
		return matched && !programmable_blend && recording && recording == current;
	}

	// Compiled vertex programs know the exact transform byte count.
	// Map it once, without constructing and copying a type-erased
	// allocator for every draw. Keep the full indexed window and the
	// encoder's relocation order. Never retain a mapping or guest data.
	template<typename Allocator, typename Heap, typename Offset, typename Fill>
	std::size_t upload_transforms(Allocator& allocator, Heap& heap, Offset& offset,
		bool indexed, std::span<const std::uint16_t> ids, Fill fill)
	{
		const std::size_t bytes = indexed ? 8192 : ids.size() * 16;
		if (!bytes) return 0;
		const auto start = allocator.alloc_bytes(bytes);
		auto* dst = heap.map(start, bytes);
		fill(dst, bytes == 8192 ? std::span<const std::uint16_t>{} : ids);
		heap.unmap();
		offset = start;
		return bytes;
	}

	// The upload range has already been calculated for this draw. A
	// divisor or modulo can move its start before the first drawn index.
	// Constant attributes always read element zero and leave the range unset.
	template<typename Block>
	constexpr std::uint32_t stream_address(const Block& block)
	{
		const auto first = block.single_vertex ? 0u : block.vertex_range.first;
		return block.real_offset_address + first * block.attribute_stride;
	}

	// The weak vertex cache checks only the first eight bytes. Small
	// main-memory batches and blended overlays can replace later positions
	// or UVs in the same frame. Keep large meshes on the cached path.
	constexpr bool refresh_lbp3_stream(unsigned bytes, bool main_memory, bool blended, bool writes_depth)
	{
		return (main_memory && bytes <= 4096) || (blended && !writes_depth && bytes <= 16384);
	}

	// Only after prepare_ranges returned a nonzero byte size. The validated
	// persistent blocks already contain their exact ranges for this draw.
	// Keep DMA, stream order, and the original address + byte displacement.
	template<typename Blocks, typename Copy>
	void upload_regular(const Blocks& blocks, void* mapping, Copy copy)
	{
		auto* dst = static_cast<char*>(mapping);
		for (const auto* block : blocks)
		{
			const auto [first, count] = block->vertex_range;
			const auto bytes = count * block->attribute_stride;
			copy(dst, block->real_offset_address, first * block->attribute_stride, bytes);
			dst += bytes;
		}
	}

	// Reuse only the grouping of indexed vertex arrays. Compare active
	// formats (including stride and frequency) and address spaces. Every
	// hit still resolves the base register and the current IO mapping.
	class array_layout
	{
		using word = std::uint32_t;
		std::array<word, 16> formats{}, offsets{};
		std::array<std::int32_t, 32> attributes{};
		std::array<std::uint16_t, 16> preceding_stride{};
		std::array<std::uint8_t, 16> active{};
		word mask{}, dividers{}, stride_sum{}, packed_count{}, packed_limit{}, active_count{};
		bool independent{}, can_pack{}, packed{}, multiple{}, reused{};

		// A single stream has no merge candidates. The complete format
		// vector already matched. Check the displacement and address
		// space of every active input before updating the block in place.
		template<typename Blocks>
		bool move_single(const word* offset, const Blocks& blocks)
		{
			const auto leader = std::countr_zero(mask);
			const word delta = offset[leader] - offsets[leader];
#if defined(__AVX2__)
			// The mask already names exactly the locations in this block.
			// Compare the two register files directly. A matching lane must
			// keep its address space (bit 31) as well as its displacement.
			const auto shift = _mm256_set1_epi32(static_cast<std::int32_t>(delta));
			const auto matches = [&](unsigned start)
			{
				__m256i before, after;
				std::memcpy(&before, offsets.data() + start, sizeof(before));
				std::memcpy(&after, offset + start, sizeof(after));
				const auto same = _mm256_cmpeq_epi32(_mm256_sub_epi32(after, before), shift);
				const auto valid = _mm256_andnot_si256(_mm256_xor_si256(before, after), same);
				return static_cast<word>(_mm256_movemask_ps(_mm256_castsi256_ps(valid)));
			};
			if (((matches(0) | (matches(8) << 8)) & mask) != mask) return false;
#else
			for (const auto& attr : blocks[0]->locations)
			{
				const auto i = attr.index;
				if (((offset[i] ^ offsets[i]) >> 31) || offset[i] - offsets[i] != delta)
					return false;
			}
#endif
			blocks[0]->base_offset += delta;
			relocated = delta != 0;
			std::memcpy(offsets.data(), offset, sizeof(offsets));
			return true;
		}

		template<typename Blocks>
		bool relocate(const word* format, const word* offset, const Blocks& blocks)
		{
			// Moving all locations of a stream by the same signed amount
			// preserves their ordering, distances and minimum. Only streams
			// of equal stride might merge. Require a common move or prove
			// separation. Differences of 31-bit positions are unique in
			// unsigned arithmetic even when a stream moves backwards.
			const auto leader = std::countr_zero(mask);
			const word common = offset[leader] - offsets[leader];
			for (const auto* block : blocks)
			{
				const auto first = block->locations.front().index;
				const word delta = offset[first] - offsets[first];
				if (!independent && delta != common)
				{
					// Two equal-stride streams remain separate if even
					// their widest possible spans cannot touch. A block
					// can extend by at most one stride per added input.
					if (blocks.size() != 2) return false;
					const auto* a = blocks[0];
					const word x = a->base_offset + common;
					const word y = block->base_offset + delta;
					const auto* lower = x < y ? a : block;
					if ((x < y ? y - x : x - y) <= lower->locations.size() * lower->attribute_stride)
						return false;
				}
				for (const auto& attr : block->locations)
				{
					const auto i = attr.index;
					if (formats[i] != format[i] || ((offsets[i] ^ offset[i]) >> 31) ||
						offset[i] - offsets[i] != delta) return false;
				}
			}
			for (auto* block : blocks)
			{
				const auto first = block->locations.front().index;
				const word shift = offset[first] - offsets[first];
				relocated |= shift != 0;
				block->base_offset += shift;
			}
			std::memcpy(offsets.data(), offset, sizeof(offsets));
			std::memcpy(formats.data(), format, sizeof(formats));
			return true;
		}

	public:
		bool enabled{}, relocated{}, lbp3{};

		void invalidate() { mask = 0; }

		template<typename Analyse, typename Blocks>
		bool prepare(word inputs, word referenced, word modulo, const word* format, const word* offset,
			const Blocks& blocks, Analyse analyse)
		{
			relocated = false;
			if (mask && mask == referenced && (inputs & mask) == mask && dividers == modulo)
			{
				const bool same_formats = !std::memcmp(formats.data(), format, sizeof(formats));
				reused = (same_formats && !std::memcmp(offsets.data(), offset, sizeof(offsets))) ||
					(same_formats && !multiple ? move_single(offset, blocks) : relocate(format, offset, blocks));
				if (reused) return true;
			}

			invalidate();
			analyse();
			// A disabled input can fall back to a live register, which
			// is independent of the two register files compared above.
			if (!referenced || (inputs & referenced) != referenced || blocks.empty()) return false;
			word persistent = 0;
			can_pack = independent = true;
			multiple = blocks.size() > 1;
			stride_sum = 0;
			std::array<std::uint64_t, 4> seen{};
			for (const auto* block : blocks)
			{
				if (block->locations.empty()) return false;
				if (block->single_vertex || !block->attribute_stride) can_pack = false;
				if (multiple)
				{
					auto& bin = seen[block->attribute_stride >> 6];
					const auto bit = std::uint64_t{1} << (block->attribute_stride & 63);
					if (bin & bit) independent = false;
					bin |= bit;
				}
				for (const auto& attr : block->locations)
				{
					persistent |= 1u << attr.index;
					if (attr.frequency > 1) can_pack = false;
					if (multiple) preceding_stride[attr.index] = static_cast<std::uint16_t>(stride_sum);
				}
				stride_sum += block->attribute_stride;
			}
			if (persistent != referenced) return false;
			std::memcpy(formats.data(), format, sizeof(formats));
			std::memcpy(offsets.data(), offset, sizeof(offsets));
			mask = referenced;
			dividers = modulo;
			packed = reused = false;
			return false;
		}

		// Every ordinary persistent stream uses exactly the rebased index
		// range. Populate the same per-draw ranges the uploader consumes.
		// The existing span check limits count to 2^20 and strides to 8 bits.
		template<typename Blocks>
		word prepare_ranges(const Blocks& blocks, word first, word count) const
		{
			if (!mask || !can_pack) return 0;
			for (auto* block : blocks) block->vertex_range = {first, count};
			return stride_sum * count;
		}

		// Retain the RSX encoder's flags. For several regular streams each
		// attribute moves by the preceding streams' total stride times the
		// change in vertex count. Keep the original encoder for large
		// streams where a base-zero offset could overlap the flag bits.
		template<typename Fill>
		bool write(std::int32_t* dst, word base, word count, Fill fill, word* packed_streams = nullptr)
		{
			constexpr word low = (1u << 29) - 1;
			// The first draw can write directly into the mapped layout.
			// Build a template only if this layout is actually reused.
			if (!mask || !can_pack || !reused || (multiple && std::uint64_t{stride_sum} * count > low - 4096u))
			{
				fill(dst, base);
				return false;
			}
			if (!packed)
			{
				fill(attributes.data(), 0);
				packed_count = count;
				packed_limit = low;
				active_count = 0;
				for (word refs = mask; refs; refs &= refs - 1)
				{
					const auto attr = std::countr_zero(refs);
					active[active_count++] = static_cast<std::uint8_t>(attr);
					const word limit = low - (attributes[2 * attr + 1] & low);
					if (limit < packed_limit) packed_limit = limit;
				}
				packed = true;
			}
			// Never read a write-combined ring. Increasing count can move
			// later stream offsets by at most the total extra byte size.
			// Decreasing count cannot move any stream before its own base.
			const word change = multiple ? count - packed_count : 0;
			if constexpr (std::endian::native == std::endian::little)
			{
				const word growth = multiple && count > packed_count ? change * stride_sum : 0;
				if (base <= packed_limit && growth <= packed_limit - base)
				{
					const auto store = [&](word attr, word offset)
					{
						std::uint64_t entry;
						std::memcpy(&entry, attributes.data() + 2 * attr, sizeof(entry));
						entry += std::uint64_t{offset} << 32;
						std::memcpy(dst + 2 * attr, &entry, sizeof(entry));
					};
					if (!change)
					{
						for (word j = 0; j < active_count; ++j)
							store(active[j], base);
					}
					else
					{
						for (word j = 0; j < active_count; ++j)
						{
							const auto attr = active[j];
							store(attr, base + change * preceding_stride[attr]);
						}
					}
					if (multiple && packed_streams) ++*packed_streams;
					return !multiple;
				}
			}
			for (word refs = mask; refs; refs &= refs - 1)
			{
				const auto attr = std::countr_zero(refs);
				const auto i = 2 * attr;
				const word position = attributes[i + 1];
				const word offset = (position & low) + base + change * preceding_stride[attr];
				dst[i] = attributes[i];
				dst[i + 1] = static_cast<std::int32_t>((position & ~low) | offset);
			}
			return false;
		}
	};

	// Use the ring base as the bound address and select each draw's slice
	// with firstIndex. A raw binding must also end the previous run.
	template <typename Buffer>
	class index_binding
	{
		struct command
		{
			bool bind;
			std::uint64_t offset;
			std::uint32_t first;
		};
		std::uint64_t m_recording{};
		Buffer m_buffer{};
		unsigned m_width{};

	public:
		void invalidate() { m_recording = 0; }

		[[nodiscard]] command prepare(std::uint64_t recording, Buffer buffer, std::uint64_t capacity,
			unsigned width, std::uint64_t offset, std::uint32_t count, bool direct)
		{
			// The D3D12 index view size is in bytes and limited to UINT32_MAX.
			// Bounding the complete slice also bounds firstIndex + indexCount.
			if (!direct || !recording || !buffer || !count || (width != 2 && width != 4) ||
				(offset & (width - 1)) || capacity > UINT32_MAX || offset >= capacity ||
				std::uint64_t{count} * width > capacity - offset)
			{
				invalidate();
				return {true, offset, 0};
			}

			const bool bind = m_recording != recording || m_buffer != buffer || m_width != width;
			m_recording = recording;
			m_buffer = buffer;
			m_width = width;
			return {bind, 0, static_cast<std::uint32_t>(width == 2 ? offset / 2 : offset / 4)};
		}
	};

	// Native Vulkan fans retain every input index, including incomplete
	// ranges. Only expanded primitives use the generated list length.
	template <typename ExpandedCount>
	inline constexpr std::uint32_t indexed_range_count(bool native_fan, std::uint32_t input,
		std::uint32_t first, std::uint32_t uploaded, ExpandedCount expanded_count)
	{
		if (first >= uploaded) return 0;
		const auto count = native_fan ? input : expanded_count(input);
		return count <= uploaded - first ? count : uploaded - first;
	}

	struct expanded_indices
	{
		std::uint32_t minimum{UINT32_MAX}, maximum{}, written{};
	};

	// analyse_inputs_interleaved only visits the active mask, but the
	// shader can still declare inputs outside it. Never inherit a fetch
	// descriptor from the preceding draw for one of those locations.
	template<typename Slots>
	void clear_disabled(Slots& slots, std::uint16_t referenced, std::uint16_t active)
	{
		for (unsigned missing = referenced & ~active; missing; missing &= missing - 1)
			slots[std::countr_zero(missing)] = {};
	}

	// The direct path only accepts an entire unexpanded triangle list.
	// Keep custom restart handling and all size mismatches in the visitor.
	inline constexpr bool native_list(bool restart, unsigned width, std::uint32_t count, std::size_t bytes)
	{
		return !restart && (width == 2 || width == 4) && count && bytes <= UINT32_MAX &&
			bytes == std::uint64_t{count} * width;
	}

	// The RSX rebases into a 20-bit index space. Bound the span, not the
	// raw maximum: high, tightly packed indices are still representable.
	template <typename Blocks>
	inline bool indexed_span_valid(std::uint32_t first, std::uint32_t count, const Blocks& blocks)
	{
		constexpr std::uint32_t domain = 1u << 20;
		if (first >= domain || !count || count > domain) return false;

		// Frequency modifiers can extend a block back to zero. Even then,
		// 16 blocks of byte-sized strides fit the u32 layout sum throughout
		// the domain. Only a span crossing the boundary needs a wider sum.
		static_assert(16ull * UINT8_MAX * domain <= UINT32_MAX);
		if (first + count <= domain) return true;
		std::uint64_t bytes = 0;
		for (auto* block : blocks)
		{
			const auto range = block->calculate_required_range(first, count);
			bytes += std::uint64_t{range.second} * block->attribute_stride;
		}
		return bytes <= UINT32_MAX;
	}

	// Each additional drawable strip needs a cut and at least three
	// vertices. At most three bridge indices replace that one cut.
	inline constexpr std::uint32_t strip_capacity(std::uint32_t count, unsigned width)
	{
		if (count < 3 || (width != 2 && width != 4)) return 0;
		const auto limit = std::uint64_t{count} + 2ull * ((count - 3) / 4);
		return limit <= UINT32_MAX / width ? static_cast<std::uint32_t>(limit) : 0;
	}

	// Keep one native triangle strip per guest subrange. A degenerate
	// bridge joins complete runs and restores even parity for the next
	// triangle. Read the actual guest marker before any Vulkan remapping.
	template <bool short_runs, typename T, typename Read, typename Ranges>
	expanded_indices expand_restart_strips_impl(std::span<T> dst, std::size_t size, Read read, const Ranges& ranges,
		std::uint32_t marker, std::uint32_t& cuts, std::vector<std::uint32_t>* counts,
		[[maybe_unused]] std::span<const std::byte> big_endian, [[maybe_unused]] bool* accelerated)
	{
		expanded_indices result;
		cuts = 0;
#if defined(__x86_64__) || defined(_M_X64)
		const bool vectorize = sizeof(T) == 2 && size >= 11 && big_endian.size() / 2 == size;
		const auto sign = _mm_set1_epi16(-32768);
		const auto stop = _mm_set1_epi16(static_cast<short>(marker));
		__m128i lowest = _mm_set1_epi16(32767), highest = sign;
		bool used = false;
		const auto load_indices = [&](std::size_t first)
		{
			__m128i src;
			std::memcpy(&src, big_endian.data() + first * 2, sizeof(src));
#if defined(__AVX2__)
			return _mm_shuffle_epi8(src, _mm_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14));
#else
			return _mm_or_si128(_mm_slli_epi16(src, 8), _mm_srli_epi16(src, 8));
#endif
		};
#endif
		if (counts)
		{
			counts->clear();
			counts->reserve(ranges.size());
		}
		const auto emit = [&](T index)
		{
			if (index < result.minimum) result.minimum = index;
			if (index > result.maximum) result.maximum = index;
			dst[result.written++] = index;
		};
		for (const auto& range : ranges)
		{
			if (range.first > size || range.count > size - range.first) return {};
			const auto start = result.written;
			T last{};
			std::uint32_t i = 0;
			// Validate the first triangle before emitting a bridge. The
			// interior of a long strip then needs no per-index run state.
			while (i < range.count)
			{
#if defined(__x86_64__) || defined(_M_X64)
				if (short_runs && vectorize && marker <= UINT16_MAX && range.count - i >= 8 && dst.size() - result.written >= 11)
				{
					const auto values = load_indices(std::size_t{range.first} + i);
					// Two mask bits per index. The extra bit denotes eight
					// valid indices, with no cut in the current load.
					const unsigned mask = _mm_movemask_epi8(_mm_cmpeq_epi16(values, stop));
					const unsigned n = std::countr_zero(mask | 0x10000u) >> 1;
					if (n < 3)
					{
						i += n + 1;
						++cuts;
						continue;
					}
					const auto prior = result.written - start;
					if (prior)
					{
						dst[result.written++] = last;
						if (prior & 1u) dst[result.written++] = last;
						dst[result.written++] = static_cast<T>(_mm_extract_epi16(values, 0));
					}
					auto* out = dst.data() + result.written;
					__m128i run = values;
					if (mask)
					{
						// Exclude the marker and the next run from the vertex
						// span by filling unused lanes with a real index.
#if defined(__AVX2__)
						// The first and last four indices cover any run of 4–7.
						// Pack both stores in one register and reduce that same
						// register for bounds. For three indices repeat the last.
						static constexpr auto shuffles = []
						{
							std::array<std::array<std::uint8_t, 16>, 8> table{};
							for (unsigned length = 3; length <= 7; ++length)
							{
								for (unsigned j = 0; j < 8; ++j)
								{
									const auto lane = length == 3 ? (j < 3 ? j : 2) : (j < 4 ? j : length + j - 8);
									table[length][2 * j] = static_cast<std::uint8_t>(2 * lane);
									table[length][2 * j + 1] = static_cast<std::uint8_t>(2 * lane + 1);
								}
							}
							return table;
						}();
						__m128i shuffle;
						std::memcpy(&shuffle, shuffles[n].data(), sizeof(shuffle));
						run = _mm_shuffle_epi8(values, shuffle);
						last = static_cast<T>(_mm_extract_epi16(run, 7));
						if (n == 3)
						{
							std::memcpy(out, &run, 4);
							out[2] = last;
						}
						else
						{
							const auto tail = _mm_srli_si128(run, 8);
							std::memcpy(out, &run, 8);
							std::memcpy(out + (n - 4), &tail, 8);
						}
#else
						std::uint16_t indices[8];
						std::memcpy(indices, &values, sizeof(values));
						last = indices[n - 1];
						const auto lanes = _mm_setr_epi16(0, 1, 2, 3, 4, 5, 6, 7);
						const auto valid = _mm_cmplt_epi16(lanes, _mm_set1_epi16(static_cast<short>(n)));
						const auto padding = _mm_set1_epi16(static_cast<short>(last));
						run = _mm_or_si128(_mm_and_si128(valid, values), _mm_andnot_si128(valid, padding));
						if (n < 4)
						{
							std::memcpy(out, indices, 4);
							out[2] = last;
						}
						else
						{
							// Two overlapping stores cover exactly 4 to 7 indices.
							// Never read back the write-only GPU ring.
							std::memcpy(out, indices, 8);
							std::memcpy(out + (n - 4), indices + (n - 4), 8);
						}
#endif
					}
					else
					{
						last = static_cast<T>(_mm_extract_epi16(values, 7));
						std::memcpy(out, &values, sizeof(values));
					}
					const auto biased = _mm_xor_si128(run, sign);
					lowest = _mm_min_epi16(lowest, biased);
					highest = _mm_max_epi16(highest, biased);
					used = true;
					i += n;
					result.written += n;
					if (mask)
					{
						++i;
						++cuts;
						continue;
					}
				}
				else
#endif
				{
					const T first = read(range.first + i++);
					if (first == marker) { ++cuts; continue; }
					if (i == range.count) break;
					const T second = read(range.first + i++);
					if (second == marker) { ++cuts; continue; }
					if (i == range.count) break;
					const T third = read(range.first + i++);
					if (third == marker) { ++cuts; continue; }

					const auto prior = result.written - start;
					const auto bridge = prior ? 2u + (prior & 1u) : 0u;
					if (dst.size() - result.written < bridge + 3) return {};
					if (prior)
					{
						dst[result.written++] = last;
						if (prior & 1u) dst[result.written++] = last;
						dst[result.written++] = first;
					}
					emit(first);
					emit(second);
					emit(third);
					last = third;
				}
#if defined(__x86_64__) || defined(_M_X64)
				// Once a run is drawable, consume eight big-endian indices
				// at a time. Stop before the first chunk containing a cut.
				// Keep the last index in a register, never read the GPU ring.
				if (vectorize)
				{
					while (range.count - i >= 8 && dst.size() - result.written >= 8)
					{
						const auto values = load_indices(std::size_t{range.first} + i);
						if (marker <= UINT16_MAX && _mm_movemask_epi8(_mm_cmpeq_epi16(values, stop))) break;
						std::memcpy(dst.data() + result.written, &values, sizeof(values));
						const auto biased = _mm_xor_si128(values, sign);
						lowest = _mm_min_epi16(lowest, biased);
						highest = _mm_max_epi16(highest, biased);
						last = static_cast<T>(_mm_extract_epi16(values, 7));
						i += 8;
						result.written += 8;
						used = true;
					}
				}
#endif
				while (i < range.count)
				{
					const T index = read(range.first + i++);
					if (index == marker) { ++cuts; break; }
					if (result.written == dst.size()) return {};
					emit(index);
					last = index;
				}
			}
			if (counts) counts->push_back(result.written - start);
		}
#if defined(__x86_64__) || defined(_M_X64)
		if (used)
		{
			std::array<std::uint16_t, 8> lo{}, hi{};
			lowest = _mm_xor_si128(lowest, sign);
			highest = _mm_xor_si128(highest, sign);
			std::memcpy(lo.data(), &lowest, sizeof(lowest));
			std::memcpy(hi.data(), &highest, sizeof(highest));
			for (unsigned k = 0; k < 8; ++k)
			{
				if (lo[k] < result.minimum) result.minimum = lo[k];
				if (hi[k] > result.maximum) result.maximum = hi[k];
			}
			if (accelerated) *accelerated = true;
		}
#endif
		return result;
	}

	template <typename T, typename Read, typename Ranges>
	expanded_indices expand_restart_strips(std::span<T> dst, std::size_t size, Read read, const Ranges& ranges,
		std::uint32_t marker, std::uint32_t& cuts, std::vector<std::uint32_t>* counts = nullptr,
		[[maybe_unused]] std::span<const std::byte> big_endian = {}, [[maybe_unused]] bool* accelerated = nullptr)
	{
#if defined(__x86_64__) || defined(_M_X64)
		// Only LBP3 supplies raw indices. Specialize the single-range
		// case when the first cut is already inside the leading triangle
		// and eight-index group. Keep the original loop for long runs.
		if constexpr (sizeof(T) == 2)
		{
			if (size >= 11 && big_endian.size() / 2 == size && marker <= UINT16_MAX &&
				ranges.size() == 1 && ranges[0].first == 0 && ranges[0].count == size)
			{
				__m128i a, b;
				std::memcpy(&a, big_endian.data(), sizeof(a));
				std::memcpy(&b, big_endian.data() + 6, sizeof(b));
				const auto stop = _mm_set1_epi16(static_cast<short>((marker >> 8) | ((marker & 255u) << 8)));
				if (_mm_movemask_epi8(_mm_or_si128(_mm_cmpeq_epi16(a, stop), _mm_cmpeq_epi16(b, stop))))
					return expand_restart_strips_impl<true>(dst, size, read, ranges, marker, cuts, counts, big_endian, accelerated);
			}
		}
#endif
		return expand_restart_strips_impl<false>(dst, size, read, ranges, marker, cuts, counts, big_endian, accelerated);
	}

	enum class expansion { line_loop, quads, fan_first, fan_last };

	// Restart markers can change the size of each generated range. Keep
	// boundaries in the output stream, where the draw commands consume them.
	template <typename T, typename Read, typename Ranges>
	expanded_indices expand_index_ranges(std::span<T> dst, std::size_t size, Read read, const Ranges& ranges,
		expansion mode, bool restart, std::uint32_t marker, std::vector<std::uint32_t>* counts = nullptr)
	{
		expanded_indices result;
		// Incomplete primitives generate no indices and must not widen
		// the vertex upload span of the next independent primitive.
		const auto emit = [&](T index)
		{
			if (index < result.minimum) result.minimum = index;
			if (index > result.maximum) result.maximum = index;
			dst[result.written++] = index;
		};
		if (counts)
		{
			counts->clear();
			counts->reserve(ranges.size());
		}
		const bool loop = mode == expansion::line_loop;
		for (const auto& range : ranges)
		{
			if (range.first > size || range.count > size - range.first)
				return {};

			const auto start = result.written;
			std::uint32_t run = 0;
			T anchor{}, previous{}, third{};
			for (std::uint32_t i = 0; i < range.count; ++i)
			{
				const T index = read(range.first + i);
				if (restart && index == marker)
				{
					if (loop && run)
					{
						if (dst.size() - result.written < 2) return {};
						dst[result.written++] = anchor;
						dst[result.written++] = static_cast<T>(-1);
					}
					run = 0;
					continue;
				}

				if (!run) anchor = index;
				if (loop)
				{
					if (result.written == dst.size()) return {};
					emit(index);
				}
				else if (mode == expansion::quads)
				{
					if (run == 1) previous = index;
					if (run == 2) third = index;
					if (run == 3)
					{
						if (dst.size() - result.written < 6) return {};
						emit(anchor);
						emit(previous);
						emit(third);
						dst[result.written++] = third;
						emit(index);
						dst[result.written++] = anchor;
					}
					run = (run + 1) & 3;
					continue;
				}
				else if (run >= 2)
				{
					if (dst.size() - result.written < 3) return {};
					// Cyclic rotations preserve winding. Vulkan fans use
					// the previous rim vertex first or the new one last.
					if (mode == expansion::fan_first)
					{
						emit(previous);
						emit(index);
						emit(anchor);
					}
					else
					{
						emit(anchor);
						emit(previous);
						emit(index);
					}
				}
				previous = index;
				++run;
			}
			if (loop && run)
			{
				if (result.written == dst.size()) return {};
				dst[result.written++] = anchor;
			}
			if (counts) counts->push_back(result.written - start);
		}
		return result;
	}

	// Actual submitted ranges, including instancing. This measures index
	// or vertex references, not unique vertices or GPU execution time.
	struct geometry_work
	{
		std::uint64_t units{}, peak{};
		std::uint32_t draws{};

		void add(std::uint32_t count, std::uint32_t instances = 1)
		{
			const auto n = std::uint64_t{count} * instances;
			++draws;
			units += n;
			if (n > peak) peak = n;
		}
	};

	struct geometry_batch
	{
		std::uint64_t recording{}, units{};
		std::uint32_t draws{}, pass_draws{};
		bool feedback{};

		template<typename Frame>
		void record(Frame& frame, std::uint64_t id, bool changed, const geometry_work& work)
		{
			if (!work.draws) return;
			if (id != recording || !frame.geometry_draws)
			{
				recording = id;
				units = 0;
				draws = 0;
				changed = true;
			}
			if (changed)
			{
				pass_draws = 0;
				++frame.geometry_passes;
			}
			units += work.units;
			draws += work.draws;
			pass_draws += work.draws;
			frame.geometry_units += work.units;
			frame.geometry_draws += work.draws;
			if (work.peak > frame.geometry_peak) frame.geometry_peak = work.peak;
			if (pass_draws > frame.geometry_run) frame.geometry_run = pass_draws;
		}

		// A sustained high-geometry pass can end before draw 2048.
		// Start its first chunk earlier. Units
		// and draws must both come from this command recording.
		template<typename Frame>
		bool front_loaded(const Frame& frame, unsigned dense_frames, unsigned late) const
		{
			return late && dense_frames >= 2 && !frame.dense_splits && !feedback &&
				draws >= 1024 && units >= (320u << 10) && draws < 2048;
		}

		// The usual target-change budget cannot start GPU work during
		// a long pass. Keep the normal two-split policy and reserve a
		// third opportunity for sustained, late, very large recordings.
		// Always recheck the actual recording after texture/DMA flushes.
		template<typename Frame>
		bool ready(const Frame& frame, unsigned dense_frames, unsigned late, unsigned prior = 0) const
		{
			constexpr std::uint64_t large = 4u << 20;
			if (feedback || frame.dense_splits >= 3) return false;
			if (frame.dense_splits == 2)
			{
				// Avoid leaving 6k–14k draws until the flip. Require both
				// a large frame AND fresh work since the last submission.
				return dense_frames >= 2 && late && prior >= 10'240 &&
					frame.geometry_draws >= 8'192 && draws >= 3'072 && units >= (512u << 10);
			}
			if (front_loaded(frame, dense_frames, late)) return true;
			// Space the second submission out on sustained very dense
			// frames. Preserve the early kick and absolute work limit.
			const auto target = frame.dense_splits && dense_frames >= 2 && prior >= 8192
				? (prior >= 12288 ? 4096u : prior / 3) : 2048u;
			if (draws < target && units < large) return false;
			if (draws >= 8192 || units >= 4 * large) return true;
			return late && (dense_frames >= 2 || units >= large);
		}

		bool same_recording(std::uint64_t id) const
		{
			return recording && id == recording;
		}
	};

	// The draw path always binds its pipeline before consulting this cache.
	// Only eliminate duplicate dynamic commands on consecutive draws. The
	// pipeline contains the stencil masks when the Xbox defaults are active.
	template <typename Pipeline>
	class dynamic_state
	{
		struct writes
		{
			bool blend{}, stencil{};
		};

		std::uint64_t m_recording{};
		Pipeline m_pipeline{};
		writes m_valid{};
		float m_color[4]{};
		std::uint8_t m_front{}, m_back{};
		bool m_two_sided{};
		bool m_depth_pending{};

	public:
		void invalidate()
		{
			m_valid = {};
		}

		// Static depth bias and masks are baked into the pipeline. Line
		// width and stencil references are checked separately on each draw.
		// Leave explicit reloads (including scissor and overlays) alone.
		[[nodiscard]] bool needs_full_reload(bool fixed, bool raster, bool depth, bool viewport)
		{
			m_depth_pending |= depth;
			return viewport || (!fixed && (raster || depth));
		}

		// Consume only when a valid draw reaches update_draw_state. An
		// empty/invalid vertex range must not lose the depth bounds change.
		[[nodiscard]] bool take_depth_update(bool full_reload)
		{
			const bool update = full_reload || m_depth_pending;
			m_depth_pending = false;
			return update;
		}

		template <typename Blend, typename DepthStencil>
		[[nodiscard]] writes prepare(std::uint64_t recording, Pipeline pipeline, bool reload, bool static_masks,
			const Blend& blend, const DepthStencil& depth)
		{
			const writes active{ !!blend.enable_mask, !!depth.stencil_test_enabled };
			if (!static_masks || !recording || !pipeline || (!active.blend && !active.stencil))
			{
				invalidate();
				return active;
			}

			const bool reuse = !reload && m_recording == recording && m_pipeline == pipeline;
			writes needed = active;
			if (active.blend)
			{
				// Keep all four bit patterns, including signed zero and NaN payloads.
				const float* color = blend.constant_color.data();
				if (reuse && m_valid.blend && !std::memcmp(m_color, color, sizeof(m_color)))
					needed.blend = false;
				else
					std::memcpy(m_color, color, sizeof(m_color));
			}
			if (active.stencil)
			{
				// Preserve the original face flags and emit both writes if either
				// reference changes in two-sided mode.
				const bool two_sided = depth.two_sided_stencil_test_enabled;
				const auto front = depth.front.func_ref;
				const auto back = two_sided ? depth.back.func_ref : front;
				if (reuse && m_valid.stencil && m_two_sided == two_sided && m_front == front && m_back == back)
					needed.stencil = false;
				else
				{
					m_two_sided = two_sided;
					m_front = front;
					m_back = back;
				}
			}

			m_recording = recording;
			m_pipeline = pipeline;
			m_valid = active;
			return needed;
		}
	};
}
