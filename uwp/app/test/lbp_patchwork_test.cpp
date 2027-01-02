// c++ -std=c++20 -I.. lbp_patchwork_test.cpp && ./a.out
#include "uwp_lbp_patchwork_store.h"

#include <cassert>
#include <map>

using namespace uwp_lbp::patchwork;

namespace
{
	struct disk
	{
		std::map<std::string, std::string> files{
			{"patchwork_url.txt", "http://lighthouse.lbpunion.com/LITTLEBIGPLANETPS3_XML"},
			{"patchwork_lobby_password.txt", "private-key"},
			{"unrelated", "keep"}
		};
		bool recognized = true;
		bool unreadable = false;
		int operations = 0;
		int fail_on = 0;
		bool disconnect = false;

		bool ready() const { return recognized; }

		std::optional<std::string> read(const char* name, std::size_t limit) const
		{
			assert(std::string_view(name) != "patchwork_lobby_password.txt");
			if (unreadable) return {};
			const auto it = files.find(name);
			if (it == files.end()) return std::string{};
			if (it->second.empty() || it->second.size() > limit) return {};
			return it->second;
		}

		std::optional<std::size_t> key_size(const char* name) const
		{
			const auto it = files.find(name);
			if (it == files.end()) return 0;
			if (it->second.empty()) return {};
			return it->second.size();
		}

		std::optional<bool> key_staged() const
		{
			return files.contains(detail::next_key);
		}

		bool fail()
		{
			++operations;
			return operations == fail_on || (disconnect && operations > fail_on);
		}

		bool create(const char* name, std::string_view value)
		{
			if (fail() || files.contains(name)) return false;
			files[name] = value;
			return true;
		}

		bool stage_key(std::string_view value)
		{
			assert(!files.contains(detail::next_key));
			files[detail::next_key] = "";
			if (fail()) return false; // interrupted before first byte
			files[detail::next_key] = value;
			return true;
		}

		bool move(const char* src, const char* dest)
		{
			if (fail() || !files.contains(src) || files.contains(dest)) return false;
			files[dest] = files.at(src);
			files.erase(src);
			return true;
		}

		bool remove(const char* name)
		{
			return !fail() && files.erase(name) == 1;
		}
	};

	void expect_locked(disk d)
	{
		d.operations = 0;
		auto initial = d.files;
		detail::store<disk> s{d};
		assert(!s.load().info.editable);
		assert(!s.select(provider::bonsai).empty());
		assert(!s.select(provider::beacon).empty());
		assert(!s.select(provider::infinite).empty());
		assert(!s.set_key("replacement").empty() && !s.set_key("").empty());
		assert(!s.load().info.needs_repair && !s.recover().empty());
		assert(d.files == initial && d.operations == 0);
	}

	void test_unrecognized()
	{
		disk d;
		d.recognized = false;
		expect_locked(d);
		d.recognized = true;
		d.unreadable = true;
		expect_locked(d);
		for (const auto& bad : {"", "https://lbp.lbpbonsai.com/lbp", "http://lbp.lbpbonsai.com/lbp",
			"http://lbp.lbpbonsai.com/lbp?query", "http://lbp.lbpbonsai.com.example.org/lbp",
			"http://lbp.lbpbonsai.com@other/lbp", "http://lighthouse.lbpunion.com/LITTLEBIGPLANETPS3_XML\n",
			"http://infinitelbp.com.example.org/LITTLEBIGPLANETPS3_XML", "http://infinitelbp.com/LITTLEBIGPLANETPS3_XML/"})
		{
			d = {};
			d.files[detail::url_file] = bad;
			expect_locked(d);
		}
		d.files.erase(detail::url_file);
		expect_locked(d);
		for (const auto& bad : {"", "CustomServerDigest", "other"})
		{
			d = {};
			d.files[detail::digest_file] = bad;
			expect_locked(d);
		}
		d = {};
		for (auto name : {detail::key_marker, detail::saved_key, detail::next_key, detail::saved_url})
		{
			d = {};
			d.files[name] = "unrecognized";
			expect_locked(d);
		}
		d = {};
		d.files[detail::key_file] = "0123456789abcdef";
		expect_locked(d);
	}

	void test_settings()
	{
		disk d;
		detail::store<disk> s{d};
		const auto initial = d.files;
		const auto info = s.load().info;
		assert(info.editable && info.server == provider::beacon && info.join_key_set);
		assert(info.message.find("private-key") == std::string::npos);
		assert(!s.select(provider::unknown).empty());
		assert(s.select(provider::beacon).empty() && d.operations == 0);
		assert(s.select(provider::bonsai).empty());
		assert(d.files.at("patchwork_url.txt") == "http://lbp.lbpbonsai.com/lbp");
		assert(d.files.at("patchwork_digest.txt") == "CustomServerDigest");
		assert(d.files.at("patchwork_lobby_password.txt") == "private-key");
		assert(s.load().info.server == provider::bonsai);
		assert(s.select(provider::infinite).empty());
		assert(s.load().info.server == provider::infinite);
		assert(d.files.at(detail::url_file) == "http://infinitelbp.com/LITTLEBIGPLANETPS3_XML");
		assert(!d.files.contains(detail::digest_file));
		d.files[detail::digest_file] = detail::bonsai_digest;
		expect_locked(d);
		d.files.erase(detail::digest_file);
		assert(s.select(provider::beacon).empty());
		assert(d.files == initial);

		for (const auto& invalid : {"key\n", "abc def", "abc!", "0123456789abcdef", "\xC2\xA0"})
			assert(!s.set_key(invalid).empty());
		assert(!s.set_key(std::string_view("ok\0bad", 6)).empty());
		assert(d.files == initial);
		d.fail_on = d.operations + 1;
		assert(!s.set_key("NewKey").empty() && d.files == initial);
		d.fail_on = d.operations + 1;
		assert(!s.set_key("").empty() && d.files == initial);
		assert(s.set_key("").empty() && !s.load().info.join_key_set);
		assert(!d.files.contains(detail::key_file));
		assert(s.set_key("").empty());
		assert(s.set_key("AZaz-_123456789").empty());
		assert(d.files.at(detail::key_file) == "AZaz-_123456789");
		assert(s.set_key("private-key").empty() && d.files == initial);
	}

	void test_interruptions()
	{
		// Switching Beacon <-> Infinite has no digest operation. A drive
		// loss at any step must leave the old or the new complete setup.
		for (auto source : providers)
		for (auto target : providers)
		for (auto retry : providers)
		for (bool unplug : {false, true})
		for (int failure = 1; failure <= 4; ++failure)
		{
			const int last = source == provider::bonsai || target == provider::bonsai ? 4 : 3;
			if (source == target || failure > last) continue;
			disk d;
			detail::store<disk> s{d};
			assert(s.select(source).empty());
			const auto initial = d.files;
			d.operations = 0;
			d.fail_on = failure;
			d.disconnect = unplug;
			assert(!s.select(target).empty());
			if (!unplug && failure < last) assert(d.files == initial);
			d.fail_on = 0;
			d.disconnect = false;
			if (d.files != initial)
			{
				const auto info = s.load().info;
				assert(!info.editable && info.needs_repair && info.server == provider::unknown);
				assert(!s.set_key("").empty());
				assert(!s.select(target).empty());
				assert(s.recover().empty());
				if (failure < last) assert(d.files == initial);
			}
			assert(s.load().info.server == (failure == last ? target : source));
			assert(s.select(retry).empty());
			assert(s.load().info.server == retry);
			assert(!d.files.contains(detail::saved_url));
			assert(d.files.at(detail::key_file) == "private-key" && d.files.at("unrelated") == "keep");
		}
	}

	void test_key_interruptions()
	{
		for (bool replacing : {false, true})
		for (bool unplug : {false, true})
		for (int failure = 1; failure <= (replacing ? 6 : 4); ++failure)
		{
			disk d;
			if (!replacing) d.files.erase(detail::key_file);
			const auto initial = d.files;
			detail::store<disk> s{d};
			d.fail_on = failure;
			d.disconnect = unplug;
			assert(!s.set_key("new-key").empty());
			d.fail_on = 0;
			d.disconnect = false;
			if (d.files != initial)
			{
				assert(s.load().info.needs_repair && !s.load().info.editable);
				assert(!s.set_key("another").empty());
				assert(!s.select(provider::bonsai).empty());
				// Recovery can itself be interrupted, then resumed.
				d.fail_on = d.operations + 1;
				assert(!s.recover().empty());
				d.fail_on = 0;
				assert(s.recover().empty());
			}
			assert(s.load().info.editable && !s.load().info.needs_repair);
			auto expected = initial;
			if (failure > (replacing ? 4 : 3)) expected[detail::key_file] = "new-key";
			assert(d.files == expected);
		}
	}
}

int main()
{
	test_settings();
	test_unrecognized();
	test_interruptions();
	test_key_interruptions();
}
