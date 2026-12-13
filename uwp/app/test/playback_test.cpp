#include "uwp_playback.h"
#include "uwp_spu_cache.h"
#include "uwp_firmware_cache.h"
#include <array>
#include <cassert>
#include <numeric>
#include <vector>

int main()
{
	static_assert(!uwp_playback::freed_slot(61, 60));
	static_assert(uwp_playback::freed_slot(60, 60));
	static_assert(!uwp_playback::freed_slot(59, 60));
	// Compare every visible byte with a reference planar image including odd pitches
	// and check that output padding never changes.
	for (const auto width : {2, 16, 1280, 1920})
	{
		const int height = width == 1920 ? 1080 : 720;
		for (const int pad : {0, 1, 32})
		{
			const int stride[3] = {width + pad, width / 2 + pad, width / 2 + pad};
			std::array<std::vector<std::uint8_t>, 3> src;
			std::vector<std::uint8_t> ref;
			const std::uint8_t* planes[3]{};
			for (int p = 0; p < 3; ++p)
			{
				const int rows = p ? height / 2 : height;
				src[p].resize(rows * stride[p], 0xe2);
				planes[p] = src[p].data();
				for (int row = 0; row < rows; ++row)
					for (int x = 0; x < (p ? width / 2 : width); ++x)
						ref.push_back(src[p][row * stride[p] + x] = static_cast<std::uint8_t>(x + 3 * row + 5 * p));
			}
			std::vector<std::uint8_t> actual(ref.size() + 2, 0xa9);
			assert(uwp_playback::copy_yuv420(actual.data() + 1, planes, stride, width, height));
			assert(std::equal(ref.begin(), ref.end(), actual.begin() + 1));
			assert(actual.front() == 0xa9 && actual.back() == 0xa9);
			assert(!uwp_playback::copy_yuv420(actual.data(), planes, stride, width - 1, height));
			const int invalid[] = {stride[0], 0, stride[2]};
			assert(!uwp_playback::copy_yuv420(actual.data(), planes, invalid, width, height));
		}
	}
	static_assert(uwp_playback::picture_duration(3000, 0) == 3000);
	static_assert(uwp_playback::picture_duration(3000, 1) == 4500);
	static_assert(uwp_playback::picture_duration(3000, 2) == 6000);

	// 8192 small SPU records. Exercise split reads, truncated input and EOF.
	std::vector<std::uint8_t> cache(8192 * 28 + 3);
	std::iota(cache.begin(), cache.end(), 0);
	for (const unsigned chunk : {13, 256 * 1024})
	{
		std::size_t cursor = 0, calls = 0;
		uwp_spu::reader in([&](std::uint8_t* out, std::size_t n)
		{
			++calls;
			n = std::min(n, cache.size() - cursor);
			std::memcpy(out, cache.data() + cursor, n);
			cursor += n;
			return n;
		}, chunk);
		std::uint8_t row[28];
		for (int i = 0; i < 8192; ++i)
		{
			assert(in.take(row, 8) && in.take(row + 8, 20));
			assert(!std::memcmp(row, cache.data() + i * 28, 28));
		}
		assert(!in.take(row, 8));
		if (chunk > cache.size()) assert(calls == 2);
	}
	const std::vector<std::uint32_t> entries{16, 48, 88};
	assert(uwp_spu::function_end(entries, 0, 128) == 48);
	assert(uwp_spu::function_end(entries, 1, 68) == 68);
	assert(uwp_spu::function_end(entries, 2, 128) == 128);
	std::array<unsigned, 4> queue{9, 1, 4, 3};
	auto load = [&](unsigned i) { return queue.at(i); };
	assert(uwp_spu::least_loaded(3, 4, load) == 1);
	queue.fill(0);
	assert(uwp_spu::least_loaded(2, 4, load) == 2);
	assert(uwp_spu::least_loaded(6, 1, load) == 0);

	// A new hot item stays eligible until a worker can start it soon.
	queue.fill(2);
	assert(uwp_spu::next_worker(1, 4, load) == 4);
	queue[2] = 1;
	assert(uwp_spu::next_worker(3, 4, load) == 4); // one busy worker is still busy
	queue[2] = 0;
	assert(uwp_spu::next_worker(3, 4, load) == 2);
	queue[2] = 1;
	queue[0] = 0;
	assert(uwp_spu::next_worker(2, 4, load) == 0);
	assert(uwp_spu::next_worker(0, 0, load) == 0);

	uwp_playback::alpha_plane plane;
	const auto* pixels = plane.prepare(1280 * 720, 255);
	assert(pixels && pixels[0] == 255 && pixels[1280 * 720 - 1] == 255);
	assert(plane.prepare(1280 * 720, 255) == pixels);
	assert(plane.prepare(1280 * 720, 0)[300] == 0);
	assert(plane.prepare(1920 * 1080, 128)[1920 * 1080 - 1] == 128);

	// A failed read, cancellation or bad length must never start extraction.
	assert(uwp_firmware::backup_path("E:/RPCS3/", "4.93") == "E:/RPCS3/firmware/Nexia/PS3UPDAT-4.93.PUP");
	constexpr std::uint32_t size = 524299;
	std::uint32_t consumed = 0;
	auto read = [](std::uint8_t* b, std::uint32_t n) { std::memset(b, 42, n); return true; };
	auto hash = [&](const std::uint8_t* b, std::uint32_t n) { consumed += n; return b[n-1] == 42; };
	assert(!uwp_firmware::read_backup(1, size, read, hash));
	assert(!uwp_firmware::read_backup(size + 1, size, read, hash));
	assert(!uwp_firmware::read_backup(size, size, [](auto, auto) { return false; }, hash));
	assert(consumed == 0);
	assert(!uwp_firmware::read_backup(size, size, read, [](auto, auto) { return false; }));
	assert(uwp_firmware::read_backup(size, size, read, hash) && consumed == size);
}
