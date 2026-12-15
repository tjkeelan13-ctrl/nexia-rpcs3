#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace uwp_spu
{
	// The shell sets this before boot. Never load native objects from the
	// removable game/cache drive or from a game-controlled path.
	inline std::string private_root, package_version;

	inline std::string object_path(std::string_view root, std::string_view id)
	{
		if (root.empty() || (id != "BCUS98148" && id != "BCUS98372")) return {};
		return std::string(root) + "spu-" + std::string(id) + ".objects";
	}

	// One private file per title, limited to large saved functions. A single
	// read before the workers start and an atomic replacement after join keep
	// the compiler threads free of filesystem calls. Objects are relocatable,
	// never copies of executable memory. No live mapping survives shutdown.
	class object_pack
	{
	public:
		using key = std::array<std::uint8_t, 32>;
		static constexpr std::size_t max_file = 24u << 20;
		static constexpr std::size_t max_object = 2u << 20;
		static constexpr std::size_t max_records = 4096;
		static constexpr std::size_t min_words = 128;
	private:
		static constexpr std::string_view magic = "NSPUOBJ1";
		static constexpr std::size_t overhead = sizeof(key) + sizeof(std::uint32_t);
		struct record
		{
			std::string bytes;
			bool used = false;
		};
		std::map<key, record> records;
		std::size_t occupied = magic.size() + sizeof(key), kept{};
		std::mutex mutex;
	public:
		// Read after join only.
		unsigned hits{}, misses{}, added{}, skipped{};

		// Validate the complete archive before exposing any bytes to LLVM.
		template<typename Hash>
		bool load(std::string_view input, Hash hash)
		{
			if (!records.empty() || input.size() > max_file || input.size() <= magic.size() + sizeof(key) ||
				!input.starts_with(magic)) return false;
			key expected{};
			std::memcpy(expected.data(), input.data() + input.size() - expected.size(), expected.size());
			input.remove_suffix(expected.size());
			if (expected == key{} || hash(input) != expected) return false;
			input.remove_prefix(magic.size());

			decltype(records) checked;
			while (!input.empty())
			{
				if (input.size() < overhead || checked.size() >= max_records) return false;
				key id{};
				std::uint32_t size = 0;
				std::memcpy(id.data(), input.data(), id.size());
				std::memcpy(&size, input.data() + id.size(), sizeof(size));
				input.remove_prefix(overhead);
				if (!size || size > max_object || size > input.size()) return false;
				if (!checked.emplace(id, record{std::string(input.substr(0, size)), false}).second) return false;
				input.remove_prefix(size);
			}
			records.swap(checked);
			return true;
		}

		std::string_view lookup(const key& id)
		{
			std::lock_guard lock(mutex);
			const auto it = records.find(id);
			if (it == records.end())
			{
				++misses;
				return {};
			}
			auto& item = it->second;
			// Records remain immutable until all worker threads have joined.
			if (!item.used && occupied + overhead + item.bytes.size() <= max_file && kept < max_records)
			{
				++kept;
				item.used = true;
				occupied += overhead + item.bytes.size();
			}
			++hits;
			return item.bytes;
		}

		void insert(const key& id, std::string_view object)
		{
			std::lock_guard lock(mutex);
			if (object.empty() || object.size() > max_object || occupied + overhead + object.size() > max_file ||
				kept >= max_records)
			{
				++skipped;
				return;
			}
			if (records.emplace(id, record{std::string(object), true}).second)
			{
				occupied += overhead + object.size();
				++kept;
				++added;
			}
		}

		template<typename Hash>
		std::string save(Hash hash) const
		{
			if (!added) return {};
			std::string out(magic);
			out.reserve(occupied);
			for (const auto& [id, item] : records)
			{
				if (!item.used) continue;
				const auto size = static_cast<std::uint32_t>(item.bytes.size());
				out.append(reinterpret_cast<const char*>(id.data()), id.size());
				out.append(reinterpret_cast<const char*>(&size), sizeof(size));
				out.append(item.bytes);
			}
			const auto sum = hash(out);
			if (sum == key{}) return {};
			out.append(reinterpret_cast<const char*>(sum.data()), sum.size());
			return out;
		}
	};
}
