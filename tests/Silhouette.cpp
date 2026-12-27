// Standalone C++20 regression checks. No game or YRpp headers needed.
#include "../src/Misc/Silhouette.h"
#include <cassert>
#include <cmath>
#include <random>

using namespace Silhouette;

int main()
{
	const Byte row[] = { 8, 0, 0, 2, 7, 42, 0, 1 };
	std::vector<Byte> mask(5);
	assert(DecodeRow(row, sizeof(row), mask.data(), 5));
	assert((mask == std::vector<Byte>{ 0, 0, 1, 1, 0 }));
	assert(!DecodeRow(row, sizeof(row), mask.data(), 4));
	assert(!DecodeRow(row, sizeof(row) - 1, mask.data(), 5));

	assert(Trace(std::vector<Byte>(24, 1), 6, 4).empty());
	assert(Trace({ 1, 0, 0, 0, 1, 0, 0, 0, 1 }, 3, 3).empty());
	const std::vector<Byte> stair {
		0, 0, 0, 0, 1, 1,
		0, 0, 1, 1, 1, 1,
		1, 1, 1, 1, 1, 1,
		1, 1, 1, 1, 1, 1
	};
	auto edges = Trace(stair, 6, 4);
	// The first corner has a one-pixel vertical step. The other two
	// include two-pixel horizontal runs, so the stronger weight wins.
	assert(edges.size() == 3);
	assert(edges[0].X == 4 && edges[0].Y == 0 && edges[0].Weight == 64);
	assert(edges[1].X == 2 && edges[1].Y == 1 && edges[1].Weight == 96);
	assert(edges[2].X == 0 && edges[2].Y == 2 && edges[2].Weight == 96);
	std::vector<Byte> rotated(stair.rbegin(), stair.rend());
	auto opposite = Trace(rotated, 6, 4);
	assert(opposite.size() == edges.size());
	for (size_t i = 0; i < edges.size(); ++i)
	{
		auto e = opposite[edges.size() - i - 1];
		assert(e.X == 5 - edges[i].X && e.Y == 3 - edges[i].Y && e.Weight == edges[i].Weight);
	}

	// Compare fixed-point blending with a floating point reference.
	std::mt19937 random(17);
	for (bool rgb565 : { false, true })
	{
		for (int i = 0; i < 100000; ++i)
		{
			unsigned a = random() & 65535, b = random() & 65535, w = random() % 129;
			const auto channel = [&](int shift, unsigned m)
			{
				double t = w / 256.0;
				return static_cast<unsigned>(std::lerp(double((a >> shift) & m),
					double((b >> shift) & m), t) + 0.5) << shift;
			};
			const auto expected = channel(0, 31) | channel(5, rgb565 ? 63 : 31)
				| channel(rgb565 ? 11 : 10, 31) | (rgb565 ? 0 : a & 0x8000);
			assert(Blend(a, b, w, rgb565) == expected);
		}
	}
}
