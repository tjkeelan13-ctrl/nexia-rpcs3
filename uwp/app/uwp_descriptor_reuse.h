#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <variant>
#include <vector>

namespace uwp_descriptors
{
	// Test the live slot, including its resource ID, before constructing
	// a Vulkan descriptor. An overlay, another program or a pool reset
	// must never inherit a decision about a previously bound set. These
	// checks do not replace command-level pipeline or descriptor binds.
	template<typename Descriptor, typename Table, typename View, typename Sampler>
	inline void bind_image(Table& table, unsigned slot, const View& view, const Sampler& sampler)
	{
		const auto* bound = std::get_if<Descriptor>(&table.m_descriptor_slots[slot]);
		if (bound && bound->imageView == view.value && bound->sampler == sampler.value &&
			bound->uwp_view == view.uwp_id && bound->uwp_sampler == sampler.uwp_id)
		{
			const auto* image = view.image();
			if (bound->resourceId == image->uid() && bound->imageLayout == image->current_layout)
				return;
		}
		Descriptor next{view, sampler};
		next.uwp_view = view.uwp_id;
		next.uwp_sampler = sampler.uwp_id;
		table.notify_descriptor_slot_updated(slot, next);
	}

	template<typename Descriptor, typename Table, typename View>
	inline void bind_view(Table& table, unsigned slot, const View& view)
	{
		const auto* bound = std::get_if<Descriptor>(&table.m_descriptor_slots[slot]);
		if (bound && bound->resourceId == view.uid() && bound->view == view.value) return;
		table.notify_descriptor_slot_updated(slot, Descriptor{view});
	}

	template<typename Table, typename Descriptor>
	inline void bind_buffer(Table& table, unsigned slot, const Descriptor& data)
	{
		const auto* bound = std::get_if<Descriptor>(&table.m_descriptor_slots[slot]);
		if (bound && bound->resourceId == data.resourceId && bound->buffer == data.buffer &&
			bound->offset == data.offset && bound->range == data.range) return;
		table.notify_descriptor_slot_updated(slot, data);
	}

	// Only fixed, non-array graphics layouts qualify. Each normal commit can
	// append at most one descriptor per binding to any staging array. Flush
	// at the threshold and allow a whole extra commit without reallocating
	// memory referenced by queued VkWriteDescriptorSet pointers.
	inline constexpr unsigned max_bindings = 32;
	inline constexpr unsigned flush_at = 512;
	inline constexpr unsigned capacity = flush_at + max_bindings;

	constexpr bool eligible(bool graphics, unsigned slots, unsigned descriptors)
	{
		return graphics && slots && slots <= max_bindings && slots == descriptors;
	}

	// If even one binding cannot be updated after bind, the old path
	// stages and flushes every write before the draw. Such fixed tables
	// can instead borrow their slot data just for vkUpdateDescriptorSets.
	constexpr bool immediate(std::uint64_t required, std::uint64_t deferred)
	{
		return (required & ~deferred) != 0;
	}

	// Layout and slot type are fixed by the owning table. Include resource IDs
	// as Vulkan handles can be recycled, and compare the entire key on a hit.
	using binding = std::array<std::uint64_t, 4>;
	inline std::atomic<std::uint64_t> recorded{}, reused{};

	// A fixed slot vector owns the actual descriptor data. Assigning the
	// same variant alternative updates that object in place. If a slot
	// changes type or the table is reinitialized, rebuild all pointers.
	// This template is only for synchronous updates to newly allocated sets.
	template<typename Write>
	class immediate_writes
	{
		std::vector<Write> records;
	public:
		void reset() { records.clear(); }

		template<typename Slot, typename Value>
		void assign(Slot& slot, const Value& value)
		{
			const auto type = slot.index();
			slot = value;
			if (type != slot.index()) reset();
		}

		template<typename Handle, typename Init>
		const Write* prepare(unsigned slots, Handle destination, Init init)
		{
			if (records.size() != slots)
			{
				records.resize(slots);
				for (unsigned i = 0; i < slots; ++i) init(i, records[i]);
			}
			for (auto& record : records) record.dstSet = destination;
			return records.data();
		}
	};

	// A graphics draw generally changes the vertex set or the fragment
	// set, but not both. Only retain neighbors under the identical layout.
	// Each command recording and each pipeline bind point has its own state.
	template<typename Layout, typename Handle>
	class bound_sets
	{
		Layout layout{};
		std::array<Handle, 2> last{};
		unsigned size{};

	public:
		struct range { unsigned first{}, count{}; };

		// This is the exact no-command case of bind_pipeline followed
		// by update() for two graphics sets. Never infer clean bindings
		// from program identity. A commit can replace the command buffer,
		// so even one dirty table must take the full bind path.
		template<typename Pipeline, typename Table>
		bool keep_draw(bool open, Pipeline bound, Pipeline requested, Layout next,
			const Table& vertex, const Table& fragment) const
		{
			if (!open || !requested || requested != bound || size != 2 || layout != next) return false;
			if (vertex.m_any_descriptors_dirty || fragment.m_any_descriptors_dirty ||
				!vertex.m_device || !fragment.m_device) return false;
			return last[0] && last[1] && last[0] == vertex.m_descriptor_set.value() &&
				last[1] == fragment.m_descriptor_set.value();
		}

		range update(Layout next, std::span<const Handle> sets)
		{
			const auto n = static_cast<unsigned>(sets.size());
			if (!n || n > last.size() || !next)
			{
				size = 0;
				return {0, n};
			}

			const bool same = layout == next && size == n;
			const bool vertex = !same || last[0] != sets[0];
			const bool fragment = n == 2 && (!same || last[1] != sets[1]);
			layout = next;
			size = n;
			if (vertex) last[0] = sets[0];
			if (fragment) last[1] = sets[1];
			return {vertex ? 0u : 1u, unsigned(vertex) + unsigned(fragment)};
		}
	};

	// Rebuild only slots dirtied since the last lookup. Template dirtiness
	// is separate: it persists across cache hits until a real write occurs.
	class draw_key
	{
		std::vector<binding> values;
		std::uint32_t dirty = ~0u;
		std::uint64_t signature{};

		static constexpr std::uint64_t mix(unsigned slot, const binding& b)
		{
			// Keep this linear-time in changed slots. This is only a bucket
			// selector, never an identity check.
			const auto v = b[0] ^ std::rotl(b[1], 13) ^ std::rotl(b[2], 29) ^ std::rotl(b[3], 47);
			return std::rotl(v * 0x9e3779b97f4a7c15ull, static_cast<int>(slot));
		}

	public:
		void changed(unsigned slot)
		{
			if (slot < max_bindings) dirty |= std::uint32_t{1} << slot;
		}

		template<typename Read>
		bool refresh(unsigned count, Read read)
		{
			if (!count || count > max_bindings) return false;
			if (values.size() != count)
			{
				values.assign(count, binding{});
				signature = 0;
				dirty = ~0u >> (max_bindings - count);
			}

			while (dirty)
			{
				const unsigned i = std::countr_zero(dirty);
				binding next;
				if (i >= count || !read(i, next)) return false;
				signature ^= mix(i, values[i]) ^ mix(i, next);
				values[i] = next;
				dirty &= dirty - 1;
			}
			return true;
		}

		std::span<const binding> data() const { return values; }
		std::uint64_t tag() const { return signature; }
	};

	// Raw image handles can be recycled independently of the parent image.
	// A direct draw supplies IDs for all three non-movable wrappers. Keep
	// generic bindings (including nulls, attachments and stencil mirrors)
	// scoped to their command. Tag the two namespaces independently.
	inline bool material_key(binding& key, std::uint64_t parent, std::uint64_t view,
		std::uint64_t sampler, std::uint32_t layout, std::uint64_t view_id, std::uint64_t sampler_id)
	{
		if (parent && view && sampler && view_id && sampler_id)
		{
			key = {parent, view_id, sampler_id, layout | (1ull << 63)};
			return true;
		}
		key = {parent, view, sampler, layout};
		return false;
	}

	inline constexpr bool track_draws(unsigned title) { return title >= 1 && title <= 6; }

	// A fixed table can cross command boundaries only for immediate
	// writes with stable identities for every resource in the set.
	inline bool reusable_resources(bool tracked, bool immediate, std::span<const binding> key)
	{
		if (!tracked || !immediate || key.empty()) return false;
		for (const auto& b : key)
			if (!b[0] || !b[1]) return false;
		return true;
	}

	template<typename Handle>
	class recent_sets
	{
		static constexpr unsigned ways = 4, groups = 4;
		struct group
		{
			std::array<Handle, ways> handles{};
			std::array<std::uint64_t, ways> tags{};
			unsigned count{};
			std::array<unsigned, ways> order{0, 1, 2, 3};

			// Only move indices. Keep the descriptor snapshots in place.
			unsigned promote(unsigned at)
			{
				const auto i = order[at];
				for (; at; --at) order[at] = order[at - 1];
				return order[0] = i;
			}
		};
		std::array<group, groups> buckets{};
		std::vector<group> expanded;
		unsigned evictions{};
		bool dense_materials{};
		std::vector<binding> snapshots;
		std::uint64_t command{}, generation{};
		bool persistent{};

		// The owning layout and pool are fixed for the table lifetime.
		// A pool rollover advances generation before the old subpool
		// can be reset. An immutable set can be rebound in another list
		// only when both lookups permit it and the entire key matches.
		bool compatible(std::uint64_t recording, std::uint64_t pool, bool share) const
		{
			return recording && pool == generation && persistent == share &&
				(recording == command || (share && pool));
		}

		std::span<group> rows()
		{
			if (expanded.empty()) return buckets;
			return expanded;
		}

		static constexpr unsigned bucket(std::uint64_t tag, std::size_t count)
		{
			return static_cast<unsigned>((tag ^ (tag >> 16) ^ (tag >> 32) ^ (tag >> 48)) & (count - 1));
		}

	public:
		void track_material_pressure() { dense_materials = true; }

		Handle find(std::uint64_t recording, std::uint64_t pool, std::span<const binding> key, std::uint64_t tag = 0, bool share = false)
		{
			const auto table = rows();
			if (!compatible(recording, pool, share) ||
				key.empty() || snapshots.size() != table.size() * ways * key.size()) return {};

			const auto index = bucket(tag, table.size());
			auto& row = table[index];
			for (unsigned n = 0; n < row.count; ++n)
			{
				const auto i = row.order[n];
				if (row.tags[i] == tag &&
					!std::memcmp(snapshots.data() + (index * ways + i) * key.size(), key.data(), key.size_bytes()))
					return row.handles[n ? row.promote(n) : i];
			}
			return {};
		}

		void remember(std::uint64_t recording, std::uint64_t pool, std::span<const binding> key, Handle set, std::uint64_t tag = 0, bool share = false)
		{
			if (!recording || key.empty() || key.size() > max_bindings || !set) return;
			auto table = rows();
			// Dense recordings can contain thousands of draws. Once a
			// full cache of materials has been evicted, let the same list
			// benefit from expansion. Only discard lookup hints. Previous
			// immutable sets remain allocated in the same pool.
			const bool grow = evictions >= groups * ways;
			if (grow || !compatible(recording, pool, share) || snapshots.size() != table.size() * ways * key.size())
			{
				// Keep four probes and the 32 KiB snapshot cap per layout.
				if (grow || (!expanded.empty() && snapshots.size() != table.size() * ways * key.size()))
				{
					expanded.resize(key.size() <= 8 ? 32 : key.size() <= 16 ? 16 : 8);
					table = rows();
				}
				evictions = 0;
				command = recording;
				persistent = share;
				generation = pool;
				for (auto& row : table) row.count = 0;
				snapshots.resize(table.size() * ways * key.size());
			}

			const auto index = bucket(tag, table.size());
			auto& row = table[index];
			if (row.count == ways && dense_materials && expanded.empty()) ++evictions;
			const unsigned i = row.promote(row.count < ways ? row.count++ : ways - 1);
			std::memcpy(snapshots.data() + (index * ways + i) * key.size(), key.data(), key.size_bytes());
			row.tags[i] = tag;
			row.handles[i] = set;
		}
	};
}
