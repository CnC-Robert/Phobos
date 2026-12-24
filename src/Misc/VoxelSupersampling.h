#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

// Game-independent part of the voxel supersampling: rasterizing voxel sections at twice the
// resolution of the vanilla 256x256 voxel buffer, and averaging the resulting samples.
// The glue between this and the game is in Hooks.VoxelSupersampling.cpp.
namespace VoxelSupersampling
{
	constexpr int Scale = 2;
	constexpr int SampleCount = Scale * Scale;
	constexpr int LowSize = 256; // Dimensions of vanilla voxel buffer
	constexpr int HighSize = LowSize * Scale;

	struct Section
	{
		const int* SpanStarts;     // SizeX * SizeY offsets into SpanData, -1 = empty column
		const uint8_t* SpanData;
		int SizeX;
		int SizeY;
		int SizeZ;
		bool HasNormals;           // Voxels are stored as color + normal if set, else only color

		// In vanilla voxel buffer pixels, Z grows towards the viewer.
		float Origin[3];
		float AxisX[3];            // Step of a single voxel along each of the axes
		float AxisY[3];
		float AxisZ[3];
	};

	class Rasterizer
	{
	public:
		// Clears the area the model is going to cover. Coordinates are in vanilla buffer pixels.
		void Begin(float minX, float minY, float maxX, float maxY)
		{
			// The game reads 4 pixels more than the model covers on each side.
			constexpr float margin = 8.0f;

			const int left = ToHigh(minX - margin);
			const int top = ToHigh(minY - margin);
			const int right = ToHigh(maxX + margin);
			const int bottom = ToHigh(maxY + margin);

			for (int y = top; y < bottom && left < right; ++y)
			{
				std::memset(&this->Color[y * HighSize + left], 0, right - left);
				std::fill_n(&this->Depth[y * HighSize + left], right - left, INT32_MIN);
			}
		}

		// Sections with higher order are always drawn over those with lower one, those with equal order are depth tested.
		void Draw(const Section& section, int order, const uint8_t* pNormalToShade, const uint8_t* pShadeTable)
		{
			const int width = GetSplatSize(section, 0);
			const int height = GetSplatSize(section, 1);
			const int stride = section.HasNormals ? 2 : 1;
			const int orderBias = order * DepthOrderStep;
			// Moves from center of the voxel to top left corner of the splat, and rounds to nearest.
			const float offsetX = 0.5f - width * 0.5f;
			const float offsetY = 0.5f - height * 0.5f;

			for (int y = 0; y < section.SizeY; ++y)
			{
				for (int x = 0; x < section.SizeX; ++x)
				{
					const int start = section.SpanStarts[y * section.SizeX + x];

					if (start < 0)
						continue;

					float base[3];

					for (int i = 0; i < 3; ++i)
					{
						base[i] = section.Origin[i] + (x + 0.5f) * section.AxisX[i]
							+ (y + 0.5f) * section.AxisY[i] + 0.5f * section.AxisZ[i];
					}

					const uint8_t* pData = section.SpanData + start;
					int z = 0;

					// Each span is: voxels to skip, voxel count, voxels, voxel count again (for backwards traversal).
					while (z < section.SizeZ)
					{
						z += *pData++;
						const int count = *pData++;

						for (int i = 0; i < count; ++i, ++z, pData += stride)
						{
							const uint8_t color = section.HasNormals
								? pShadeTable[(pNormalToShade[pData[1]] << 8) | pData[0]]
								: pData[0];

							this->Splat(
								static_cast<int>(std::floor((base[0] + z * section.AxisZ[0]) * Scale + offsetX)),
								static_cast<int>(std::floor((base[1] + z * section.AxisZ[1]) * Scale + offsetY)),
								width,
								height,
								static_cast<int>((base[2] + z * section.AxisZ[2]) * DepthPrecision) + orderBias,
								color);
						}

						++pData;
					}
				}
			}
		}

		// Extracts one of the samples for a run of pixels, starting from given offset in vanilla voxel buffer.
		void ReadSample(uint8_t* pOut, int offset, int length, int sample) const
		{
			const int sampleX = sample % Scale;
			const int sampleY = sample / Scale;

			for (int i = 0; i < length; ++i)
			{
				const int x = (offset + i) % LowSize;
				const int y = (offset + i) / LowSize;
				pOut[i] = this->Color[(y * Scale + sampleY) * HighSize + x * Scale + sampleX];
			}
		}

	private:
		static constexpr float DepthPrecision = 256.0f;
		static constexpr int DepthOrderStep = 1 << 20; // Fits 64 sections with depth in range of +-2048 pixels
		static constexpr int MaxSplatSize = 8;

		static int ToHigh(float value)
		{
			return std::clamp(static_cast<int>(value * Scale), 0, HighSize);
		}

		// Size of the projected voxel along given axis of the screen. Models only contain the voxels on their surface, so
		// anything smaller would leave holes on slopes, where neighboring voxels only touch by their edges.
		// The game draws every voxel as 2x1 pixels instead, regardless of the scale and rotation of the model.
		static int GetSplatSize(const Section& section, int axis)
		{
			const float extent = std::abs(section.AxisX[axis]) + std::abs(section.AxisY[axis]) + std::abs(section.AxisZ[axis]);
			return std::clamp(static_cast<int>(std::lround(extent * Scale)), Scale, MaxSplatSize);
		}

		void Splat(int left, int top, int width, int height, int depth, uint8_t color)
		{
			const int right = std::min(left + width, HighSize);
			const int bottom = std::min(top + height, HighSize);

			for (int y = std::max(top, 0); y < bottom; ++y)
			{
				for (int x = std::max(left, 0); x < right; ++x)
				{
					const int index = y * HighSize + x;

					if (depth > this->Depth[index])
					{
						this->Depth[index] = depth;
						this->Color[index] = color;
					}
				}
			}
		}

		uint8_t Color[HighSize * HighSize];
		int Depth[HighSize * HighSize];
	};

	// Averages 16-bit colors. Channel masks depend on pixel format of the display.
	inline uint16_t AverageSamples(const uint16_t(&samples)[SampleCount], const uint32_t(&channelMasks)[3])
	{
		uint32_t result = 0;

		for (const uint32_t mask : channelMasks)
		{
			uint32_t sum = (mask & (0u - mask)) * (SampleCount / 2); // Round to nearest

			for (const uint16_t sample : samples)
				sum += sample & mask;

			result |= (sum / SampleCount) & mask;
		}

		return static_cast<uint16_t>(result);
	}
}
