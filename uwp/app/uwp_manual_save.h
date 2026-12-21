#pragma once

#include <atomic>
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
