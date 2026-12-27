#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace Silhouette
{
	using Byte = std::uint8_t;
	struct Edge
	{
		std::uint16_t X, Y;
		Byte Weight;
	};

	// SHP and cached voxel rows start with a little-endian inclusive length.
	// A zero byte introduces a transparent run. Trailing blanks may be omitted.
	inline bool DecodeRow(const Byte* row, int length, Byte* mask, int width)
	{
		int x = 0;
		for (int i = 2; i < length; ++i)
		{
			if (x >= width)
				return false;
			if (row[i])
				mask[x++] = 1;
			else
			{
				if (++i == length || !row[i] || row[i] > width - x)
					return false;
				x += row[i];
			}
		}
		return true;
	}

	// Follow each exposed horizontal/vertical run from a convex corner.
	// Only a turn in the opposite direction at the far end forms a stair.
	// Taper the background contribution over the first half of the run.
	inline std::vector<Edge> Trace(const std::vector<Byte>& mask, int width, int height)
	{
		std::vector<Byte> weights(mask.size());
		auto solid = [&](int x, int y)
		{
			return x >= 0 && x < width && y >= 0 && y < height && mask[y * width + x];
		};
		auto trace = [&](int x, int y, int dx, int dy, int nx, int ny)
		{
			if (solid(x - dx, y - dy) || solid(x + nx, y + ny)
				|| !solid(x - nx, y - ny))
				return;

			for (int n = 1; n <= 16; ++n)
			{
				const int u = x + n * dx;
				const int v = y + n * dy;
				if (!solid(u, v))
					return;
				if (!solid(u + nx, v + ny))
					continue;

				for (int i = 0; i * 2 < n; ++i)
				{
					const int index = (y + i * dy) * width + x + i * dx;
					const auto weight = static_cast<Byte>(128 - (128 * i + 64) / n);
					weights[index] = std::max(weights[index], weight);
				}
				return;
			}
		};

		for (int y = 0; y < height; ++y)
		{
			for (int x = 0; x < width; ++x)
			{
				if (!solid(x, y))
					continue;
				for (int sx : { -1, 1 })
				{
					if (solid(x + sx, y))
						continue;
					for (int sy : { -1, 1 })
					{
						if (!solid(x, y + sy))
						{
							trace(x, y, -sx, 0, 0, sy);
							trace(x, y, 0, -sy, sx, 0);
						}
					}
				}
			}
		}

		std::vector<Edge> edges;
		for (int i = 0; i < width * height; ++i)
		{
			if (weights[i])
				edges.push_back({ static_cast<std::uint16_t>(i % width),
					static_cast<std::uint16_t>(i / width), weights[i] });
		}
		return edges;
	}

	inline std::uint16_t Blend(unsigned drawn, unsigned background, unsigned weight, bool rgb565)
	{
		// Isolate each channel before multiplying by 8-bit coverage.
		auto mix = [&](unsigned shift, unsigned mask)
		{
			const unsigned a = (drawn >> shift) & mask;
			const unsigned b = (background >> shift) & mask;
			return ((a * (256 - weight) + b * weight + 128) >> 8) << shift;
		};
		return static_cast<std::uint16_t>(mix(0, 31) | mix(5, rgb565 ? 63 : 31)
			| mix(rgb565 ? 11 : 10, 31) | (rgb565 ? 0 : drawn & 0x8000));
	}
}
