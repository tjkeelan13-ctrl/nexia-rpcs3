#include "uwp_descriptor_reuse.h"

#include <cassert>
#include <cstdio>
#include <cstdint>
#include <limits>
#include <variant>

namespace draw_inputs
{
	struct resource
	{
		unsigned value{}, id{}, current_layout{}, uwp_id{};
		unsigned uid() const { return id; }
	};
	struct view
	{
		unsigned value;
		resource* target;
		unsigned uwp_id{};
		resource* image() const { return target; }
	};
	struct texture
	{
		unsigned imageView{}, sampler{}, resourceId{}, imageLayout{}, uwp_view{}, uwp_sampler{};
		static inline unsigned builds{};
		texture() = default;
		texture(const view& v, const resource& s)
			: imageView(v.value), sampler(s.value), resourceId(v.image()->uid()), imageLayout(v.image()->current_layout)
		{
			++builds;
		}
	};
	struct stream
	{
		unsigned resourceId{}, view{};
		static inline unsigned builds{};
		explicit stream(const resource& r) : resourceId(r.uid()), view(r.value) { ++builds; }
	};
	struct buffer
	{
		unsigned resourceId, buffer, offset, range;
	};
	struct table
	{
		std::array<std::variant<texture, stream, buffer>, 3> m_descriptor_slots{};
		unsigned writes{};
		void notify_descriptor_slot_updated(unsigned i, const auto& data)
		{
			m_descriptor_slots[i] = data;
			++writes;
		}
	};

	void test()
	{
		table current, overlay;
		resource image{1, 2, 3}, sampler{4}, attributes{5, 6};
		view sampled{7, &image};
		buffer constants{8, 9, 10, 11};
		const auto bind = [&](table& set)
		{
			uwp_descriptors::bind_image<texture>(set, 0, sampled, sampler);
			uwp_descriptors::bind_view<stream>(set, 1, attributes);
			uwp_descriptors::bind_buffer(set, 2, constants);
		};
		for (unsigned i = 0; i < 10'000; ++i) bind(current);
		assert(current.writes == 3 && texture::builds == 1 && stream::builds == 1);
		bind(overlay);
		assert(overlay.writes == 3);
		for (auto* field : {&image.id, &image.current_layout, &sampled.value, &sampler.value,
			&attributes.id, &attributes.value, &constants.resourceId, &constants.buffer, &constants.offset, &constants.range})
		{
			const auto before = current.writes;
			++*field;
			bind(current);
			bind(current);
			assert(current.writes == before + 1);
		}
		// The caller can replace the slot without changing the next draw.
		current.m_descriptor_slots[0] = constants;
		current.m_descriptor_slots[1] = texture{};
		current.m_descriptor_slots[2] = texture{};
		bind(current);
		assert(current.writes == 16 && texture::builds == 7 && stream::builds == 5);
	}
}

static void test_immediate_writes()
{
	struct image { unsigned handle; };
	struct buffer { unsigned offset; };
	struct write
	{
		unsigned dstSet{}, index{};
		const image* tex{};
		const buffer* data{};
	};
	using slot = std::variant<image, buffer>;
	std::vector<slot> resources(32);
	uwp_descriptors::immediate_writes<write> writes;
	unsigned builds = 0;
	const auto prepare = [&](unsigned destination)
	{
		const auto* records = writes.prepare(32, destination, [&](unsigned i, write& w)
		{
			w = {0, i, std::get_if<image>(&resources[i]), std::get_if<buffer>(&resources[i])};
			++builds;
		});
		for (unsigned i = 0; i < 32; ++i)
		{
			assert(records[i].dstSet == destination && records[i].index == i);
			assert(records[i].tex == std::get_if<image>(&resources[i]));
			assert(records[i].data == std::get_if<buffer>(&resources[i]));
		}
		return records;
	};
	writes.assign(resources[31], buffer{1});
	for (unsigned i = 1; i <= 10000; ++i)
	{
		writes.assign(resources[i % 31], image{i});
		writes.assign(resources[31], buffer{2 * i});
		if (i % 4 == 0) continue; // An intervening immutable set hit.
		auto* records = prepare(i);
		assert(records[i % 31].tex->handle == i && records[31].data->offset == 2 * i);
	}
	assert(builds == 32);
	writes.assign(resources[31], image{55});
	assert(prepare(10001)[31].tex->handle == 55 && builds == 64);
	writes.reset();
	resources = std::vector<slot>(32, buffer{123});
	assert(prepare(10002)[0].data->offset == 123 && builds == 96);
}

static void test_clean_draw()
{
	struct table
	{
		bool m_device, m_any_descriptors_dirty;
		struct handle
		{
			unsigned set;
			unsigned value() const { return set; }
		} m_descriptor_set;
	};

	// Compare against the original bind path for all combinations of
	// missing, dirty and changed tables, recordings, layouts and pipelines.
	using state = uwp_descriptors::bound_sets<unsigned, unsigned>;
	state graphics, compute;
	const std::array<unsigned, 2> bound{17, 23};
	compute.update(4, bound);
	for (unsigned previous = 0; previous <= 2; ++previous)
	{
		graphics.update(4, {bound.data(), previous});
		for (unsigned flags = 0; flags < 2048; ++flags)
		{
			const bool open = !(flags & 1);
			const unsigned pipeline = flags & 2 ? 10 : 9;
			const unsigned layout = flags & 4 ? 5 : 4;
			const std::array<unsigned, 2> next{
				flags & 8 ? 0u : bound[0] + unsigned(!!(flags & 16)),
				flags & 32 ? 0u : bound[1] + unsigned(!!(flags & 64))};
			const table vertex{!(flags & 128), bool(flags & 256), {next[0]}};
			const table fragment{!(flags & 512), bool(flags & 1024), {next[1]}};
			auto reference = graphics;
			const bool clean = vertex.m_device && fragment.m_device && next[0] && next[1] &&
				!vertex.m_any_descriptors_dirty && !fragment.m_any_descriptors_dirty;
			const bool expected = open && pipeline == 9 && clean && !reference.update(layout, next).count;
			assert(graphics.keep_draw(open, 9u, pipeline, layout, vertex, fragment) == expected);
		}
	}
	const table vertex{true, false, {17}}, fragment{true, false, {23}};
	assert(!graphics.keep_draw(true, 0u, 0u, 4, vertex, fragment));
	graphics = {}; // Dynamic offsets or a new command recording.
	assert(!graphics.keep_draw(true, 9u, 9u, 4, vertex, fragment));
	assert(compute.keep_draw(true, 9u, 9u, 4, vertex, fragment));
}

static void test_cross_recording_buffer_sets()
{
	using namespace uwp_descriptors;
	std::array<binding, 3> key{{{41,101,0,4096}, {42,102,256,8192}, {43,103,0,0}}};
	assert(!reusable_resources(false, true, key));
	assert(!reusable_resources(true, false, key));
	assert(!reusable_resources(true, true, {}));
	assert(reusable_resources(true, true, key));
	for (unsigned i : {0u, 1u})
	{
		auto missing = key;
		missing.back()[i] = 0;
		assert(!reusable_resources(true, true, missing));
	}
	recent_sets<unsigned> cache;
	cache.remember(6, 1, key, 100, 1, true);
	assert(cache.find(7, 1, key, 1, true) == 100);
	assert(!cache.find(7, 1, key, 1));
	assert(!cache.find(0, 1, key, 1, true));
	assert(!cache.find(7, 2, key, 1, true));
	for (auto& slot : key)
	for (auto& value : slot)
	{
		++value;
		assert(!cache.find(7, 1, key, 1, true));
		--value;
	}
	cache.remember(7, 1, key, 101, 1, false);
	assert(!cache.find(8, 1, key, 1, true));
	assert(!cache.find(8, 1, key, 1, false));
	cache.remember(8, 0, key, 102, 1, true);
	assert(!cache.find(9, 0, key, 1, true));
	cache.remember(9, 3, key, 103, 1, true);
	assert(!cache.find(9, 1, key, 1, true));
	assert(cache.find(10, 3, key, 1, true) == 103);

	// Replay two changing vertex windows and two views per pass.
	// Never carry even an identical resource through a pool rollover.
	for (bool share : {false, true})
	{
		cache = {};
		unsigned created = 0;
		for (unsigned recording = 1; recording <= 128; ++recording)
		for (unsigned window = 0; window < 4; ++window)
		{
			const unsigned pool = 1 + (recording - 1) / 32;
			key[0][2] = (window & 1) * 4096;
			key[2][0] = 43 + window / 2;
			key[2][1] = 103 + window / 2;
			const auto expected = pool * 100 + window;
			const auto found = cache.find(recording, pool, key, 1, share);
			if (!found)
			{
				cache.remember(recording, pool, key, expected, 1, share);
				++created;
			}
			else assert(found == expected);
		}
		assert(created == (share ? 16u : 512u));
	}
}

static void test_material_pressure()
{
	using namespace uwp_descriptors;
	// Repeatedly walk 48 distinct materials, changing one texture and
	// sampler at a time. Exercise the real incremental key and compare
	// with the ordinary table. A new recording always starts cold.
	const auto replay = [](bool dense, unsigned recordings)
	{
		recent_sets<unsigned> cache;
		if (dense) cache.track_material_pressure();
		std::array<binding, 8> slots{};
		draw_key key;
		unsigned allocations = 0;
		for (unsigned recording = 1; recording <= recordings; ++recording)
		for (unsigned pass = 0; pass < 16; ++pass)
		for (unsigned i = 0; i < 48; ++i)
		{
			slots[4] = {1000 + i, 0x400000u + i * 4096, 0x8000u + (i % 3) * 256, 5};
			key.changed(4);
			assert(key.refresh(8, [&](unsigned ix, binding& out) { out = slots[ix]; return true; }));
			const auto expected = recording * 100 + i;
			const auto hit = cache.find(recording, 7, key.data(), key.tag());
			if (!hit)
			{
				++allocations;
				cache.remember(recording, 7, key.data(), expected, key.tag());
			}
			else assert(pass && hit == expected);
			assert(!cache.find(recording, 8, key.data(), key.tag()));
			assert(!cache.find(recording + 1, 7, key.data(), key.tag()));
			++slots[4][0]; // A recycled handle with a colliding tag.
			assert(!cache.find(recording, 7, slots, key.tag()));
		}
		return allocations;
	};
	// A long initial command buffer must benefit before any reset.
	for (unsigned recordings : {1u, 4u})
	{
		const auto standard = replay(false, recordings);
		const auto expanded = replay(true, recordings);
		assert(expanded * 2 < standard);
	}

	// A change of shape, recording or pool invalidates every old set,
	// including entries outside the first four buckets. Visit both
	// sides of each snapshot budget boundary and force collisions.
	recent_sets<unsigned> cache;
	cache.track_material_pressure();
	std::array<binding, max_bindings> resources{};
	for (unsigned slots : {8u, 9u, 16u, 17u, 32u, 1u})
	{
		auto key = std::span(resources).first(slots);
		for (unsigned i = 0; i < 128; ++i)
		{
			key.back()[2] = i;
			cache.remember(10, slots, key, 1 + i, i);
			assert(cache.find(10, slots, key, i) == i + 1);
		}
		const unsigned groups = slots <= 8 ? 32 : slots <= 16 ? 16 : 8;
		for (unsigned i = 0; i < groups * 4; ++i)
		{
			key.back()[2] = i;
			cache.remember(11, slots, key, 1000 + i, i);
		}
		for (unsigned i = 0; i < groups * 4; ++i)
		{
			key.back()[2] = i;
			assert(cache.find(11, slots, key, i) == 1000 + i);
			assert(!cache.find(10, slots, key, i));
			assert(!cache.find(11, slots + 1, key, i));
		}
	}
}

static void test_material_lifetime()
{
	using namespace uwp_descriptors;
	using namespace draw_inputs;
	for (unsigned game = 0; game < 8; ++game)
		assert(track_draws(game) == (game >= 1 && game <= 6));

	// Correctness also matters when the current table is otherwise clean.
	// Keep the handles and the parent fixed and recycle the two wrappers.
	table state;
	resource image{4, 5, 6}, sampler{20, 0, 0, 21};
	view tex{42, &image, 43};
	const auto bind = [&] { bind_image<texture>(state, 0, tex, sampler); };
	bind();
	bind();
	assert(state.writes == 1);
	++tex.uwp_id;
	bind();
	bind();
	assert(state.writes == 2);
	++sampler.uwp_id;
	bind();
	assert(state.writes == 3);
	state.notify_descriptor_slot_updated(0, texture(tex, sampler));
	bind();
	assert(state.writes == 5);

	std::array<binding, 2> slots{{{1, 10, 0, 65536}, {}}};
	const auto encode = [&](unsigned parent, unsigned layout, unsigned v, unsigned s)
	{
		return material_key(slots[1], parent, 42, 20, layout, v, s);
	};
	assert(encode(5, 6, 42, 20));
	recent_sets<unsigned> cache;
	cache.remember(1, 2, slots, 99, 7, true);
	assert(cache.find(3, 2, slots, 7, true) == 99);
	assert(!cache.find(3, 3, slots, 7, true));
	assert(!cache.find(3, 2, slots, 7, false));
	for (unsigned i = 0; i < 4; ++i)
	{
		assert(encode(5u + (i == 0), 6u + (i == 1), 42u + (i == 2), 20u + (i == 3)));
		assert(!cache.find(3, 2, slots, 7, true));
	}
	// An untracked descriptor must never collide with an identified one
	// even if all raw handles have the same numeric values as those IDs.
	for (unsigned i = 0; i < 3; ++i)
	{
		assert(!encode(i ? 5u : 0u, 6, i == 1 ? 0u : 42u, i == 2 ? 0u : 20u));
		assert(!cache.find(3, 2, slots, 7, true));
	}

	// Twenty-four recurring materials, eight short command lists per pool.
	// Walk four pools and change each view ID after a partial pass.
	const auto replay = [&](bool share)
	{
		recent_sets<unsigned> sets;
		sets.track_material_pressure();
		draw_key key;
		unsigned allocated = 0;
		for (unsigned rec = 1; rec <= 32; ++rec)
		for (unsigned n = 0; n < 24; ++n)
		{
			const auto gen = 1 + (rec - 1) / 8;
			const auto view_id = 100u + n + (rec > 5 ? 100u : 0u);
			const auto handle = gen * 1000 + view_id;
			assert(encode(n + 1, 5, view_id, 10 + n % 3));
			key.changed(1);
			assert(key.refresh(2, [&](unsigned i, binding& b) { b = slots[i]; return true; }));
			if (const auto hit = sets.find(rec, gen, key.data(), key.tag(), share)) assert(hit == handle);
			else
			{
				sets.remember(rec, gen, key.data(), handle, key.tag(), share);
				++allocated;
			}
		}
		return allocated;
	};
	const auto previous = replay(false);
	const auto shared = replay(true);
	assert(previous == 32 * 24 && shared < previous / 2 && shared >= 24 * 5);
	std::printf("Material replay: %u allocations -> %u, equal identities through four pools\n", previous, shared);
}

int main()
{
	test_material_pressure();
	test_cross_recording_buffer_sets();
	test_clean_draw();
	draw_inputs::test();
	test_material_lifetime();
	test_immediate_writes();
	using namespace uwp_descriptors;
	static_assert(!immediate(0, 0));
	static_assert(immediate(1, 0));
	static_assert(immediate(0b1100, 0b1000));
	static_assert(!immediate(0b1100, 0b1100));
	static_assert(!immediate(0b1100, 0b1111));
	static_assert(!eligible(false, 4, 4));
	static_assert(!eligible(true, 0, 0));
	static_assert(!eligible(true, 8, 9));
	static_assert(!eligible(true, max_bindings + 1, max_bindings + 1));
	static_assert(eligible(true, max_bindings, max_bindings));
	for (unsigned slots = 1; slots <= max_bindings; ++slots)
	{
		// No outstanding descriptor pointer may be invalidated by a
		// reallocation, including the update that triggers a flush.
		assert(flush_at - 1 + slots <= capacity);
	}

	recent_sets<unsigned> cache;
	std::array<binding, 3> a{{{1, 2, 3, 4}, {5, 6, 7, 8}, {9, 10, 11, 12}}};
	auto b = a;
	++b.back()[0]; // Same Vulkan handles reused for a new resource.
	assert(!cache.find(1, 1, a));
	cache.remember(1, 1, a, 101);
	cache.remember(1, 1, b, 102);
	assert(cache.find(1, 1, a) == 101 && cache.find(1, 1, b) == 102);
	assert(!cache.find(2, 1, a) && !cache.find(1, 2, a));
	assert(!cache.find(1, 1, {a.data(), 2}));
	assert(!cache.find(1, 1, {}));
	for (auto& slot : a)
	{
		for (auto& value : slot)
		{
			value ^= std::numeric_limits<std::uint64_t>::max();
			assert(!cache.find(1, 1, a));
			value ^= std::numeric_limits<std::uint64_t>::max();
		}
	}

	cache.remember(2, 1, b, 103);
	assert(!cache.find(2, 1, a) && !cache.find(1, 1, b));
	cache.remember(2, 2, a, 104);
	assert(!cache.find(2, 2, b) && !cache.find(2, 1, b));
	for (unsigned i = 1; i <= 4; ++i)
	{
		b.front()[0] = 200 + i;
		cache.remember(2, 2, b, 300 + i);
	}
	assert(!cache.find(2, 2, a));
	assert(cache.find(2, 2, b) == 304);
	std::array<binding, max_bindings + 1> oversized{};
	cache.remember(2, 2, oversized, 999);
	assert(!cache.find(2, 2, oversized));

	// Model a recurring material intermixed with image changes. The
	// latest template still refers to its last written slots, even when
	// the previous draw rebound an older immutable set.
	std::array<binding, 3> committed{};
	std::array<bool, 3> dirty{};
	auto current = a;
	auto draw = [&](std::array<binding, 3> next, unsigned handle)
	{
		for (unsigned i = 0; i < current.size(); ++i)
		{
			if (current[i] != next[i]) dirty[i] = true;
		}
		current = next;
		if (auto hit = cache.find(7, 3, current)) return hit;
		for (unsigned i = 0; i < current.size(); ++i)
		{
			if (dirty[i]) committed[i] = current[i];
		}
		assert(committed == current);
		dirty.fill(false);
		cache.remember(7, 3, current, handle);
		return handle;
	};
	dirty.fill(true);
	assert(draw(a, 1) == 1);
	assert(draw(b, 2) == 2);
	assert(draw(a, 3) == 1);
	++a[1][1];
	assert(draw(a, 4) == 4);

	// The two sets bind at different locations. Updating vertex resources
	// must leave an unchanged fragment set alone (and vice versa).
	bound_sets<unsigned, unsigned> graphics, compute;
	std::array<unsigned, 2> pair{42, 43};
	auto check = [&](unsigned layout, unsigned first, unsigned count)
	{
		const auto r = graphics.update(layout, pair);
		assert(r.count == count && (!count || r.first == first));
	};
	check(1, 0, 2);
	check(1, 0, 0);
	assert(compute.update(1, pair).count == 2);
	++pair[0];
	check(1, 0, 1);
	++pair[1];
	check(1, 1, 1);
	check(2, 0, 2);
	assert(graphics.update(2, {pair.data(), 1}).count == 1);
	check(2, 0, 2);
	graphics = {}; // Dynamic offsets or new recording.
	check(2, 0, 2);
	assert(!graphics.update(2, {}).count);
	check(2, 0, 2);

	draw_key key;
	std::array<binding, max_bindings> desired{};
	unsigned reads = 0;
	auto read = [&](unsigned i, binding& out)
	{
		out = desired[i];
		++reads;
		return true;
	};
	assert(!key.refresh(0, read) && !key.refresh(max_bindings + 1, read));
	assert(key.refresh(max_bindings, read) && reads == max_bindings);
	assert(key.refresh(max_bindings, read) && reads == max_bindings);
	const auto initial = key.tag();
	key.changed(31);
	key.changed(31);
	desired[31][0] = 3;
	assert(key.refresh(max_bindings, read) && reads == max_bindings + 1 && key.tag() != initial);
	assert(key.data()[31] == desired[31]);
	key.changed(31);
	desired[31][0] = 0;
	assert(!key.refresh(max_bindings, [](unsigned, binding&) { return false; }));
	assert(key.refresh(max_bindings, read) && key.tag() == initial);
	assert(key.refresh(4, read) && key.data().size() == 4);

	// All tags deliberately collide within each group. A hit still needs
	// a complete resource match. Pressure in one row leaves others intact.
	for (unsigned i = 0; i < 16; ++i)
	{
		desired[3][0] = i;
		cache.remember(9, 1, desired, 1000 + i, i % 4);
	}
	for (unsigned i = 0; i < 16; ++i)
	{
		desired[3][0] = i;
		assert(cache.find(9, 1, desired, i % 4) == 1000 + i);
		assert(!cache.find(9, 2, desired, i % 4));
		assert(!cache.find(10, 1, desired, i % 4));
	}
	desired[3][0] = 16;
	cache.remember(9, 1, desired, 1016, 0);
	desired[3][0] = 0;
	assert(!cache.find(9, 1, desired, 0));
	desired[3][0] = 1;
	assert(cache.find(9, 1, desired, 1) == 1001);
	for (unsigned cold = 17; cold <= 40; ++cold)
	{
		auto other = desired;
		other[3][0] = cold;
		cache.remember(9, 1, other, 1000 + cold, 1);
		assert(cache.find(9, 1, desired, 1) == 1001);
		assert(!cache.find(9, 2, desired, 1));
	}

	// Replay an alternating material/vertex workload with changing offsets.
	// Check the incremental key against a complete rebuild and replay each
	// partial bind against a reference that always emits both sets.
	unsigned commands = 0;
	std::array<unsigned, 2> simulated{};
	graphics = {};
	for (unsigned i = 1; i <= 10170; ++i)
	{
		const auto index = (i * 7) % 12;
		desired[index][i % 4] ^= i * 256ull;
		key.changed(index);
		assert(key.refresh(12, read));
		draw_key reference;
		assert(reference.refresh(12, read) && reference.tag() == key.tag());
		assert(!std::memcmp(key.data().data(), desired.data(), key.data().size_bytes()));

		if (i % 47 == 0) graphics = {};
		pair[i % 2] = i + 100;
		const auto r = graphics.update(i / 53 + 1, pair);
		for (unsigned j = r.first; j < r.first + r.count; ++j)
			simulated[j] = pair[j];
		assert(simulated == pair);
		commands += r.count;
	}
	assert(commands < 11000);
}
