#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

// Draws the parts of a voxel model at a multiple of the game's resolution, in a buffer that covers the same area as the
// game's own one of 256x256 pixels. Every pixel of the game gets Scale x Scale samples that way.
namespace VoxelRasterizer
{
	constexpr int LowSize = 256;

	struct Section
	{
		const int* SpanStarts;     // SizeX * SizeY offsets into SpanData, -1 = empty column
		const uint8_t* SpanData;
		int SizeX;
		int SizeY;
		int SizeZ;
		bool HasNormals;           // voxels are stored as color + normal if set, else only color

		// In the game's pixels, Z grows towards the viewer.
		float Origin[3];
		float AxisX[3];            // step of a single voxel along each of the axes
		float AxisY[3];
		float AxisZ[3];
	};

	template<int Scale>
	class Rasterizer
	{
	public:
		static constexpr int HighSize = LowSize * Scale;

		// Clears an area, in the game's pixels. Nothing may be read outside of it.
		void Begin(int left, int top, int width, int height)
		{
			this->Left = left * Scale;
			this->Top = top * Scale;
			this->Right = (left + width) * Scale;
			this->Bottom = (top + height) * Scale;

			for (int y = this->Top; y < this->Bottom; ++y)
				std::memset(&this->Pixels[y * HighSize + this->Left], 0, (this->Right - this->Left) * sizeof(uint32_t));
		}

		// Sections with a higher order are always drawn over those with a lower one, those with the same order by depth.
		// Without a table for the shades the colors are used as they are.
		void Draw(const Section& section, int order, const uint8_t* pNormalToShade, const uint8_t* pShadeTable)
		{
			const int width = GetSplatSize(section, 0);
			const int height = GetSplatSize(section, 1);

			// The first voxel, and the steps to the next ones. From the center of a voxel to the top left corner of its
			// rectangle, rounded to nearest.
			Position origin, axisX, axisY, axisZ;
			origin.X = ToFixed((section.Origin[0] + (section.AxisX[0] + section.AxisY[0] + section.AxisZ[0]) * 0.5f) * Scale + 0.5f - width * 0.5f);
			origin.Y = ToFixed((section.Origin[1] + (section.AxisX[1] + section.AxisY[1] + section.AxisZ[1]) * 0.5f) * Scale + 0.5f - height * 0.5f);
			origin.Depth = ToFixed(section.Origin[2] + (section.AxisX[2] + section.AxisY[2] + section.AxisZ[2]) * 0.5f);
			axisX = { ToFixed(section.AxisX[0] * Scale), ToFixed(section.AxisX[1] * Scale), ToFixed(section.AxisX[2]) };
			axisY = { ToFixed(section.AxisY[0] * Scale), ToFixed(section.AxisY[1] * Scale), ToFixed(section.AxisY[2]) };
			axisZ = { ToFixed(section.AxisZ[0] * Scale), ToFixed(section.AxisZ[1] * Scale), ToFixed(section.AxisZ[2]) };

			// All voxels are between the corners, so there is nothing to cut off if those are inside.
			bool inside = true;
			for (int corner = 0; corner < 8; ++corner)
			{
				int x = origin.X, y = origin.Y;
				if (corner & 1) { x += axisX.X * (section.SizeX - 1); y += axisX.Y * (section.SizeX - 1); }
				if (corner & 2) { x += axisY.X * (section.SizeY - 1); y += axisY.Y * (section.SizeY - 1); }
				if (corner & 4) { x += axisZ.X * (section.SizeZ - 1); y += axisZ.Y * (section.SizeZ - 1); }

				inside = inside && (x >> FixedBits) >= this->Left && (x >> FixedBits) + width <= this->Right
					&& (y >> FixedBits) >= this->Top && (y >> FixedBits) + height <= this->Bottom;
			}

			auto draw = [&]<int fixedWidth>()
			{
				if (inside)
					this->DrawVoxels<fixedWidth, false>(section, order, width, height, origin, axisX, axisY, axisZ, pNormalToShade, pShadeTable);
				else
					this->DrawVoxels<0, true>(section, order, width, height, origin, axisX, axisY, axisZ, pNormalToShade, pShadeTable);
			};

			switch (width)
			{
			case 2: draw.template operator()<2>(); break;
			case 3: draw.template operator()<3>(); break;
			case 4: draw.template operator()<4>(); break;
			default: draw.template operator()<0>(); break;
			}
		}

		// One of the Scale * Scale samples of every pixel in a row
		void Read(uint8_t* target, int left, int y, int width, int sample) const
		{
			auto pixel = &this->Pixels[(y * Scale + sample / Scale) * HighSize + left * Scale + sample % Scale];

			for (int x = 0; x < width; ++x, pixel += Scale)
				target[x] = static_cast<uint8_t>(*pixel);
		}

	private:
		static constexpr int FixedBits = 16;
		static constexpr int MaxSplatSize = 4 * Scale;

		// A pixel is the order, the depth and the color in one number, so that the highest one is always what is visible.
		static constexpr int DepthBits = 16; // +-512 pixels in steps of 1/64
		static constexpr int DepthMiddle = 1 << (DepthBits - 1);

		struct Position
		{
			int X;
			int Y;
			int Depth;
		};

		static int ToFixed(float value)
		{
			return static_cast<int>(std::floor(value * (1 << FixedBits) + 0.5f));
		}

		// Size of a voxel on the screen. Models only contain the voxels on their surface, so anything smaller would leave
		// holes on slopes, where neighboring voxels only touch by their edges. The game always draws 2x1 pixels instead.
		static int GetSplatSize(const Section& section, int axis)
		{
			const float extent = std::abs(section.AxisX[axis]) + std::abs(section.AxisY[axis]) + std::abs(section.AxisZ[axis]);
			return std::clamp(static_cast<int>(std::lround(extent * Scale)), Scale, MaxSplatSize);
		}

		template<int fixedWidth, bool clipped>
		void DrawVoxels(const Section& section, int order, int width, int height, const Position& origin, const Position& axisX,
			const Position& axisY, const Position& axisZ, const uint8_t* pNormalToShade, const uint8_t* pShadeTable)
		{
			const int stride = section.HasNormals ? 2 : 1;
			const bool shaded = section.HasNormals && pShadeTable;

			for (int y = 0; y < section.SizeY; ++y)
			{
				Position column { origin.X + axisY.X * y, origin.Y + axisY.Y * y, origin.Depth + axisY.Depth * y };

				for (int x = 0; x < section.SizeX; ++x)
				{
					const int start = section.SpanStarts[y * section.SizeX + x];

					if (start >= 0)
					{
						const uint8_t* pData = section.SpanData + start;
						int z = 0;

						// Each span is: voxels to skip, voxel count, voxels, voxel count again (to go through it backwards).
						while (z < section.SizeZ)
						{
							z += *pData++;
							const int count = *pData++;
							Position voxel { column.X + axisZ.X * z, column.Y + axisZ.Y * z, column.Depth + axisZ.Depth * z };
							z += count;

							for (int i = 0; i < count; ++i, pData += stride)
							{
								const uint32_t color = shaded ? pShadeTable[(pNormalToShade[pData[1]] << 8) | pData[0]] : pData[0];
								const int depth = std::clamp((voxel.Depth >> (FixedBits - 6)) + DepthMiddle, 0, (1 << DepthBits) - 1);
								// Color 0 is transparent, and does not hide anything.
								const uint32_t pixel = color ? (static_cast<uint32_t>(order) << DepthBits | depth) << 8 | color : 0;

								this->Splat<fixedWidth, clipped>(voxel.X >> FixedBits, voxel.Y >> FixedBits, width, height, pixel);

								voxel.X += axisZ.X;
								voxel.Y += axisZ.Y;
								voxel.Depth += axisZ.Depth;
							}

							++pData;
						}
					}

					column.X += axisX.X;
					column.Y += axisX.Y;
					column.Depth += axisX.Depth;
				}
			}
		}

		template<int fixedWidth, bool clipped>
		void Splat(int left, int top, int width, int height, uint32_t pixel)
		{
			if constexpr (clipped)
			{
				width = std::min(left + width, this->Right);
				height = std::min(top + height, this->Bottom);
				left = std::max(left, this->Left);
				top = std::max(top, this->Top);
				width -= left;
				height -= top;
			}

			auto row = &this->Pixels[top * HighSize + left];

			for (int y = 0; y < height; ++y, row += HighSize)
			{
				for (int x = 0; x < (fixedWidth ? fixedWidth : width); ++x)
					row[x] = row[x] > pixel ? row[x] : pixel;
			}
		}

		int Left = 0;
		int Top = 0;
		int Right = 0;
		int Bottom = 0;
		uint32_t Pixels[HighSize * HighSize];
	};
}
