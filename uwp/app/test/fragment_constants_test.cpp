#include "uwp_fragment_constants.h"
#include <array>
#include <cassert>

int main()
{
	using uwp_shader::check_constants;
	std::array<float, 10> allocation{};
	const auto dst = std::span(allocation).subspan(1, 8);
	std::uint8_t program[64]{};
	const std::uint32_t valid[]{16, 48}, stale[]{16, 49}, wrapped[]{0xfffffffcu};
	allocation.fill(1.f);
	assert(check_constants(dst, program, sizeof(program), valid));
	assert(check_constants({}, nullptr, 0, {}));
	assert(dst.front() == 1.f && dst.back() == 1.f);
	assert(!check_constants(dst, program, sizeof(program), stale));
	for (float f : dst) assert(f == 0.f);
	assert(allocation.front() == 1.f && allocation.back() == 1.f);
	assert(!check_constants(dst, program, sizeof(program), wrapped));
	assert(!check_constants(dst, nullptr, sizeof(program), valid));
	assert(!check_constants(dst, program, 15, valid));
	allocation.fill(2.f);
	assert(!check_constants(dst.first(4), program, sizeof(program), valid));
	assert(dst[3] == 0.f && dst[4] == 2.f);
}
