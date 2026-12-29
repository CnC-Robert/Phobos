#include "VoxelSamples.h"
#include "VoxelRasterizer.h"

#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

namespace VoxelSamples
{
	// What the game prepares for every part of a model at 0x7540F0
	struct Section
	{
		const DWORD* Library;
		int Header;
		int Limb;
		int NearestCorner;
		float Minimum[3];
		float Maximum[3];
		float Corners[8][3];
	};
	static_assert(sizeof(Section) == 136);

	// The part of a voxel file that describes one section, its offsets are pointers in memory.
	struct SectionInfo
	{
		const int* SpanStarts;
		const int* SpanEnds;
		const byte* SpanData;
		byte unknown_C[148];
		byte SizeX;
		byte SizeY;
		byte SizeZ;
		byte NormalsMode;
	};
	static_assert(sizeof(SectionInfo) == 164);

	static Section* const Sections = reinterpret_cast<Section*>(0xB2D958);
	static const Section* const* const SortedSections = reinterpret_cast<const Section* const*>(0xB2D824); // farthest first
	static const int& SectionCount = *reinterpret_cast<const int*>(0xB2D820);
	static const float* const ModelMinimum = reinterpret_cast<const float*>(0xB2D5E0);
	static const float* const ModelMaximum = reinterpret_cast<const float*>(0xB2D948);
	static const BOOL& UsesDepth = *reinterpret_cast<const BOOL*>(0xB43180);
	static const BOOL& UsesShades = *reinterpret_cast<const BOOL*>(0xB43184);
	static const byte* const NormalToShade = reinterpret_cast<const byte*>(0xB45990);
	static const byte* const ShadeTable = reinterpret_cast<const byte*>(0xB41178);

	constexpr int MaxSections = 64;

	static VoxelRasterizer::Rasterizer<Scale> Rasterizer; // only the game thread uses it

	struct Stored
	{
		Picture Picture;
		std::unique_ptr<byte[]> Data;
	};

	static std::unordered_map<const void*, Stored> Cache;
	static std::vector<byte> CurrentData;
	static Picture Current;
	static bool HasCurrent = false;

	// Draws the model that the game has just prepared and drawn, in the same place.
	template<int scale>
	static void DrawModel(VoxelRasterizer::Rasterizer<scale>& rasterizer, const Picture& area)
	{
		rasterizer.Begin(area.X, area.Y, area.Width, area.Height);

		// The game always puts the middle of the model in the middle of the buffer.
		float offset[3];
		for (int i = 0; i < 3; ++i)
			offset[i] = (i < 2 ? BufferPitch / 2 : 0) - (ModelMinimum[i] + ModelMaximum[i]) * 0.5f;

		for (int i = 0; i < SectionCount; ++i)
		{
			const auto& section = *SortedSections[i];
			const auto header = reinterpret_cast<const int*>(section.Library[4]) + 3 * section.Header;
			const auto& info = reinterpret_cast<const SectionInfo*>(section.Library[5])[section.Limb + *header];

			if (!info.SizeX || !info.SizeY || !info.SizeZ)
				continue;

			VoxelRasterizer::Section target;
			target.SpanStarts = info.SpanStarts;
			target.SpanData = info.SpanData;
			target.SizeX = info.SizeX;
			target.SizeY = info.SizeY;
			target.SizeZ = info.SizeZ;
			target.HasNormals = info.NormalsMode != 0;

			const auto& origin = section.Corners[2];
			for (int axis = 0; axis < 3; ++axis)
			{
				target.Origin[axis] = origin[axis] + offset[axis];
				target.AxisX[axis] = (section.Corners[1][axis] - origin[axis]) / info.SizeX;
				target.AxisY[axis] = (section.Corners[3][axis] - origin[axis]) / info.SizeY;
				target.AxisZ[axis] = (section.Corners[6][axis] - origin[axis]) / info.SizeZ;
			}

			rasterizer.Draw(target, UsesDepth ? 0 : i, NormalToShade, UsesShades ? ShadeTable : nullptr);
		}
	}

	float* __fastcall Render(float* result)
	{
		HasCurrent = false;
		reinterpret_cast<float*(__fastcall*)(float*)>(0x754510)(result);

		const auto area = reinterpret_cast<const int*>(result) + 2;
		Current.X = area[0];
		Current.Y = area[1];
		Current.Width = area[2];
		Current.Height = area[3];

		if (SectionCount <= 0 || SectionCount > MaxSections || Current.X < 0 || Current.Y < 0 || Current.Width <= 0 || Current.Height <= 0
			|| Current.X + Current.Width > BufferPitch || Current.Y + Current.Height > BufferPitch)
		{
			return result; // too large for the buffer
		}

		const int size = Current.Width * Current.Height;
		if (static_cast<int>(CurrentData.size()) < size * Count)
			CurrentData.resize(size * Count);

		DrawModel(Rasterizer, Current);

		for (int sample = 0; sample < Count; ++sample)
		{
			const auto data = CurrentData.data() + size * sample;
			for (int y = 0; y < Current.Height; ++y)
				Rasterizer.Read(data + y * Current.Width, Current.X, Current.Y + y, Current.Width, sample);

			Current.Samples[sample] = data;
		}

		HasCurrent = true;
		return result;
	}

	const Picture* GetCurrent()
	{
		return HasCurrent ? &Current : nullptr;
	}

	void DiscardCurrent()
	{
		HasCurrent = false;
	}

	// The same format as 0x661590: the size of the row, then colors, with a count after every zero.
	static void Compress(std::vector<byte>& target, const byte* row, int width)
	{
		const size_t start = target.size();
		target.resize(start + 2);

		for (int x = 0; x < width;)
		{
			if (row[x])
			{
				target.push_back(row[x++]);
				continue;
			}

			int count = 1;
			while (count < 255 && x + count < width && !row[x + count])
				++count;

			target.push_back(0);
			target.push_back(static_cast<byte>(count));
			x += count;
		}

		const WORD size = static_cast<WORD>(target.size() - start);
		memcpy(target.data() + start, &size, sizeof(size));
	}

	void Store(const void* key)
	{
		if (!key || !HasCurrent)
			return;

		static std::vector<byte> data;
		data.clear();
		size_t starts[Count];

		for (int sample = 0; sample < Count; ++sample)
		{
			starts[sample] = data.size();
			for (int y = 0; y < Current.Height; ++y)
				Compress(data, Current.Samples[sample] + y * Current.Width, Current.Width);
		}

		Stored stored { Current, std::make_unique<byte[]>(data.size()) };
		memcpy(stored.Data.get(), data.data(), data.size());
		for (int sample = 0; sample < Count; ++sample)
			stored.Picture.Samples[sample] = stored.Data.get() + starts[sample];

		Cache.insert_or_assign(key, std::move(stored));
	}

	bool IsStored(const void* key)
	{
		return Cache.contains(key);
	}

	const Picture* Find(const void* key)
	{
		const auto it = Cache.find(key);
		return it != Cache.end() ? &it->second.Picture : nullptr;
	}

	void Remove(const void* key)
	{
		Cache.erase(key);
	}

	void RemoveAll()
	{
		Cache.clear();
	}

	void Average(WORD* target, const WORD* const samples[Count], int length, bool is565)
	{
		// Green moves to the upper half, which leaves enough room above every color for the sum.
		const DWORD mask = is565 ? 0x07E0F81F : 0x03E07C1F;
		const DWORD half = is565 ? 0x00401002 : 0x00400802;

		for (int x = 0; x < length; ++x)
		{
			const WORD first = samples[0][x];

			if (first == samples[1][x] && first == samples[2][x] && first == samples[3][x])
			{
				target[x] = first;
				continue;
			}

			DWORD sum = half;
			for (int sample = 0; sample < Count; ++sample)
				sum += (samples[sample][x] * 0x10001u) & mask;

			sum = (sum >> 2) & mask;
			target[x] = static_cast<WORD>(sum | (sum >> 16));
		}
	}
}
