#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace uwp_manual_save
{
	// The PS3 API serializes these operations with savedata_manager.
	// Observe them without taking a guest lock from the Xbox UI thread.
	inline std::atomic<std::uint64_t> generation{};
	struct native_operation
	{
		native_operation() { generation.fetch_add(1); }
		~native_operation() { generation.fetch_add(1); }
		native_operation(const native_operation&) = delete;
	};

	// Distinguish a choice in the native list from an actual PS3 commit.
	// No slot names, paths or save content are reported.
	enum class event { requested, created_slot, existing, canceled, unavailable, declined, saved, loaded };
	inline std::array<std::atomic<std::uint32_t>, 8> events{};

	// Per-window counts only. No profile IDs or save names.
	enum class slot_event { auto_commit, before_filter, offered, autosaves_shown };
	inline std::array<std::atomic<std::uint32_t>, 4> slot_counts{};

	inline void observe(slot_event e, std::size_t count = 1)
	{
		slot_counts[static_cast<unsigned>(e)].fetch_add(static_cast<std::uint32_t>(count), std::memory_order_relaxed);
	}

	inline std::uint32_t slots18(bool consume)
	{
		std::uint32_t result = 0;
		for (unsigned i = 0; i < slot_counts.size(); ++i)
		{
			auto& count = slot_counts[i];
			const auto n = consume ? count.exchange(0, std::memory_order_relaxed) : count.load(std::memory_order_relaxed);
			result |= (n > 255 ? 255 : n) << (8 * i);
		}
		return result;
	}

	inline void record(event e)
	{
		events[static_cast<unsigned>(e)].fetch_add(1, std::memory_order_relaxed);
	}

	enum class issue { import_request, export_request, no_space, failed, broken, no_data, invalid, confirmation };
	inline std::atomic<std::uint32_t> issues{};

	inline void report(issue problem)
	{
		issues.fetch_or(1u << (24 + static_cast<unsigned>(problem)), std::memory_order_relaxed);
	}

	inline std::uint32_t activity(bool consume)
	{
		auto result = consume ? issues.exchange(0, std::memory_order_relaxed) : issues.load(std::memory_order_relaxed);
		for (unsigned i = 0; i < events.size(); ++i)
		{
			auto& n = events[i];
			const auto count = consume ? n.exchange(0, std::memory_order_relaxed) : n.load(std::memory_order_relaxed);
			result |= (count > 7 ? 7 : count) << (3 * i);
		}
		return result;
	}

	// The overlay expects a display index, but returns a game entry index.
	inline int display_index(int entry, std::size_t count, bool has_new, bool first, bool focus_new)
	{
		if (has_new && focus_new) return first ? 0 : static_cast<int>(count);
		if (entry < 0 || !count) return 0;
		const int last = static_cast<int>(count) - 1;
		return (entry > last ? last : entry) + (has_new && first ? 1 : 0);
	}

	template <class Begin, class Show, class End>
	int choose(std::size_t count, bool has_new, bool available, Begin start, Show show, End finish_drawing)
	{
		record(event::requested);
		if (!available || !start())
		{
			record(event::unavailable);
			return -2;
		}
		// Release DRAWING_BEGIN even on interruption, before the separate
		// yes/no confirmation takes ownership of the system dialog.
		const int choice = [&]()
		{
			struct drawing_scope
			{
				End& end;
				~drawing_scope() { end(); }
			} drawing{finish_drawing};
			return show();
		}();
		if (choice == -1 && has_new) record(event::created_slot);
		else if (choice >= 0 && static_cast<std::size_t>(choice) < count) record(event::existing);
		else
		{
			record(choice == -2 ? event::canceled : event::unavailable);
			return -2;
		}
		return choice;
	}

	enum class status { idle, pending, spu_busy, video_busy, game_busy, storage, complete, unavailable };
	inline std::atomic<status> state{status::idle};

	inline bool begin()
	{
		auto expected = status::idle;
		return state.compare_exchange_strong(expected, status::pending);
	}

	inline void finish(status result)
	{
		auto expected = status::pending;
		state.compare_exchange_strong(expected, result);
	}

	inline status take()
	{
		auto s = state.load();
		if (s == status::pending || s == status::idle) return status::idle;
		return state.compare_exchange_strong(s, status::idle) ? s : status::idle;
	}
}
