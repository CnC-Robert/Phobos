#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

// Game-independent part of the voxel supersampling: rasterizing voxel sections at 2x or 4x the
// resolution of the vanilla 256x256 voxel buffer, and merging the resulting samples.
// The glue between this and the game is in Hooks.VoxelSupersampling.cpp.
namespace VoxelSupersampling
{
	constexpr int MaxScale = 4;
	constexpr int MaxSampleCount = MaxScale * MaxScale;
	constexpr int LowSize = 256; // Dimensions of vanilla voxel buffer
	constexpr int MaxHighSize = LowSize * MaxScale;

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
		// Has to be called before anything else. The scale has to be a power of 2, up to MaxScale.
		void SetScale(int scale)
		{
			this->Scale = scale;
			this->HighSize = LowSize * scale;
		}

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
				std::memset(&this->Color[y * this->HighSize + left], 0, right - left);
				std::fill_n(&this->Depth[y * this->HighSize + left], right - left, INT32_MIN);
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
								static_cast<int>(std::floor((base[0] + z * section.AxisZ[0]) * this->Scale + offsetX)),
								static_cast<int>(std::floor((base[1] + z * section.AxisZ[1]) * this->Scale + offsetY)),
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

		// Extracts one of the samples for a run of pixels in a single line, starting from given offset in vanilla voxel buffer.
		void ReadSample(uint8_t* pOut, int offset, int length, int sample) const
		{
			const int sampleX = sample % this->Scale;
			const int sampleY = sample / this->Scale;

			const int x = offset % LowSize;
			const int y = offset / LowSize;
			const uint8_t* pColor = &this->Color[(y * this->Scale + sampleY) * this->HighSize + x * this->Scale + sampleX];

			for (int i = 0; i < length; ++i)
				pOut[i] = pColor[i * this->Scale];
		}

	private:
		static constexpr float DepthPrecision = 256.0f;
		static constexpr int DepthOrderStep = 1 << 20; // Fits 64 sections with depth in range of +-2048 pixels
		static constexpr int MaxSplatScale = 4; // In vanilla pixels

		int ToHigh(float value) const
		{
			return std::clamp(static_cast<int>(value * this->Scale), 0, this->HighSize);
		}

		// Size of the projected voxel along given axis of the screen. Models only contain the voxels on their surface, so
		// anything smaller would leave holes on slopes, where neighboring voxels only touch by their edges.
		// The game draws every voxel as 2x1 pixels instead, regardless of the scale and rotation of the model.
		int GetSplatSize(const Section& section, int axis) const
		{
			const float extent = std::abs(section.AxisX[axis]) + std::abs(section.AxisY[axis]) + std::abs(section.AxisZ[axis]);
			return std::clamp(static_cast<int>(std::lround(extent * this->Scale)), this->Scale, MaxSplatScale * this->Scale);
		}

		void Splat(int left, int top, int width, int height, int depth, uint8_t color)
		{
			const int right = std::min(left + width, this->HighSize);
			const int bottom = std::min(top + height, this->HighSize);

			for (int y = std::max(top, 0); y < bottom; ++y)
			{
				for (int x = std::max(left, 0); x < right; ++x)
				{
					const int index = y * this->HighSize + x;

					if (depth > this->Depth[index])
					{
						this->Depth[index] = depth;
						this->Color[index] = color;
					}
				}
			}
		}

		int Scale;
		int HighSize;
		uint8_t Color[MaxHighSize * MaxHighSize];
		int Depth[MaxHighSize * MaxHighSize];
	};

	// Merges lines of 16-bit colors, amount of which has to be a power of 2, into one that initially contains the background.
	// Channel masks depend on pixel format of the display.
	//
	// Average of the samples is the smoothest, but it blurs small details and makes anything thinner than a pixel fade into
	// the background. Sharpness (0-256) blends it with a single sample, or the background if most of the pixel is empty.
	// Voxels are never drawn smaller than a pixel, so always using the same sample doesn't skip any of them.
	inline void MergeLines(uint16_t* pPixels, const uint16_t(*pLines)[LowSize], int lineCount, int length, int sharpness, const uint32_t(&channelMasks)[3])
	{
		int shift = 0;

		while ((1 << shift) < lineCount)
			++shift;

		for (int i = 0; i < length; ++i)
		{
			const uint32_t background = pPixels[i];
			uint32_t sharp = background;
			int covered = 0;

			for (int line = lineCount - 1; line >= 0; --line)
			{
				if (pLines[line][i] != background)
				{
					sharp = pLines[line][i];
					++covered;
				}
			}

			if (!covered)
				continue;

			if (covered * 2 < lineCount)
				sharp = background;

			uint32_t result = 0;

			for (const uint32_t mask : channelMasks)
			{
				const uint32_t unit = mask & (0u - mask);
				uint32_t sum = unit * (lineCount / 2); // Round to nearest

				for (int line = 0; line < lineCount; ++line)
					sum += pLines[line][i] & mask;

				const uint32_t average = (sum >> shift) & mask;
				result |= ((average * (256 - sharpness) + (sharp & mask) * sharpness + unit * 128) >> 8) & mask;
			}

			pPixels[i] = static_cast<uint16_t>(result);
		}
	}
}
