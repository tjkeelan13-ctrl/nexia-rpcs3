#pragma once
#include <algorithm>
#include <cstdint>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace uwp_shader
{
	// Renderer-local first-use order. Only non-executable scheduling hints
	// are written to disk. Never deserialize driver keys or shader handles.
	class scene_plan
	{
	public:
		using id = std::uint64_t;
		static constexpr unsigned capacity = 4096, ahead = 64;
		static constexpr id signature = 0x314e414c50535852ull; // RXSPLAN1
		static constexpr unsigned max_bytes = (capacity + 2) * sizeof(id);
	private:
		std::vector<id> prior, used;
		std::unordered_map<id, unsigned> index;
		std::unordered_set<id> seen;
		unsigned cursor{}, seek{}, matched{}, gaps{};
		bool locked = false;
		static id checksum(std::span<const id> data)
		{
			id value = 14695981039346656037ull;
			for (const auto word : data) value = (value ^ word) * 1099511628211ull;
			return value;
		}
	public:
		bool enabled{};
		unsigned scheduled{}, ready_hits{}, reclaims{};
		bool restore(std::span<const id> data)
		{
			if (data.size() < 4 || data.size() > capacity + 2 || data.front() != signature ||
				checksum(data.first(data.size() - 1)) != data.back() || !prior.empty()) return false;
			auto entries = data.subspan(1, data.size() - 2);
			decltype(index) fresh;
			for (unsigned i = 0; i < entries.size(); ++i)
				if (!entries[i] || !fresh.emplace(entries[i], i).second) return false;
			index.swap(fresh);
			prior.assign(entries.begin(), entries.end());
			return true;
		}

		std::vector<id> save() const
		{
			// A menu-only launch should not displace a longer route.
			if (used.size() < 2 || used == prior) return {};
			std::vector<id> data{signature};
			data.insert(data.end(), used.begin(), used.end());
			for (auto token : prior)
			{
				if (data.size() > capacity) break;
				if (!seen.contains(token)) data.push_back(token);
			}
			if (data.size() == prior.size() + 1 && std::equal(prior.begin(), prior.end(), data.begin() + 1)) return {};
			data.push_back(checksum(data));
			return data;
		}

		bool known(id token) const { return index.contains(token); }
		unsigned previous() const { return static_cast<unsigned>(prior.size()); }
		unsigned recorded() const { return static_cast<unsigned>(used.size()); }

		// Only the RSX producer feeds real lookups. Loading order and worker
		// completion order have no effect on the recording. Seek from two
		// nearby forward matches so a scene cut can quickly resynchronize.
		void observe(id token)
		{
			if (!token || used.size() >= capacity || !seen.insert(token).second) return;
			used.push_back(token);
			auto it = index.find(token);
			if (it == index.end())
			{
				if (++gaps >= 8) { locked = false; matched = 0; }
				return;
			}
			gaps = 0;
			const unsigned pos = it->second;
			if (matched && pos >= cursor && pos - cursor < ahead)
			{
				locked = true;
				++matched;
			}
			else if (locked && pos < cursor && cursor - pos <= 8) return;
			else { locked = false; matched = 1; }
			cursor = pos + 1;
			seek = cursor;
		}

		// Soft retention only. A predicted entry can still be evicted if
		// necessary, and pressure overrides all preferences.
		unsigned rank(id token) const
		{
			if (!locked) return 0;
			const auto it = index.find(token);
			if (it == index.end() || it->second < cursor || it->second - cursor >= ahead) return 0;
			return ahead - (it->second - cursor);
		}

		bool pending() const { return locked && seek < prior.size() && seek < cursor + ahead; }
		template<typename Missing>
		id next(Missing missing)
		{
			// Even a table full of resident entries costs at most eight probes
			// per eligible flip. The caller serializes with the live cache.
			for (unsigned i = 0; i < 8 && pending(); ++i)
			{
				const auto token = prior[seek++];
				if (!seen.contains(token) && missing(token)) return token;
			}
			return 0;
		}
	};

	inline bool predict_when_idle(unsigned free_mib, unsigned reserve, unsigned queued,
		bool pressure, bool audio, bool late, unsigned active, unsigned limit)
	{
		return limit && active < limit && !queued && !pressure && !audio && !late &&
			free_mib >= 1344 && free_mib - 64 >= reserve;
	}
}
