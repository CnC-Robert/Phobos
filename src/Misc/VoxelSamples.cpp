#include "VoxelSamples.h"

#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

namespace VoxelSamples
{
	// What the game prepares for every part of a model at 0x7540F0
	struct Section
	{
		DWORD unknown_0[10];
		float Corners[8][3];
	};
	static_assert(sizeof(Section) == 136);

	static Section* const Sections = reinterpret_cast<Section*>(0xB2D958);
	static const int& SectionCount = *reinterpret_cast<const int*>(0xB2D820);
	static const BOOL& UsesDepth = *reinterpret_cast<const BOOL*>(0xB43180);
	static byte* const DepthBuffer = reinterpret_cast<byte*>(0xB1D5E0);

	constexpr int MaxSections = 32;

	struct Stored
	{
		Picture Picture;
		std::unique_ptr<byte[]> Data;
	};

	static std::unordered_map<const void*, Stored> Cache;
	static std::vector<byte> CurrentData;
	static Picture Current;
	static bool HasCurrent = false;

	static void CopyOut(byte* target, const Picture& picture)
	{
		for (int y = 0; y < picture.Height; ++y)
			memcpy(target + y * picture.Width, Buffer + (picture.Y + y) * BufferPitch + picture.X, picture.Width);
	}

	float* __fastcall Render(float* result)
	{
		using Function = float*(__fastcall*)(float*);
		const auto original = reinterpret_cast<Function>(0x754510);

		HasCurrent = false;
		original(result);

		const auto area = reinterpret_cast<const int*>(result) + 2;
		Current.X = area[0];
		Current.Y = area[1];
		Current.Width = area[2];
		Current.Height = area[3];
		const int sections = SectionCount;

		if (sections <= 0 || sections > MaxSections || Current.X < 0 || Current.Y < 0 || Current.Width <= 0 || Current.Height <= 0
			|| Current.X + Current.Width > BufferPitch || Current.Y + Current.Height > BufferPitch)
		{
			return result; // too large for the buffer
		}

		const int size = Current.Width * Current.Height;
		if (static_cast<int>(CurrentData.size()) < size * (Count + 1))
			CurrentData.resize(size * (Count + 1));

		const auto normal = CurrentData.data() + size * Count;
		CopyOut(normal, Current);

		static float corners[MaxSections][8][3];
		for (int i = 0; i < sections; ++i)
			memcpy(corners[i], Sections[i].Corners, sizeof(corners[i]));

		// Every sample has its own row and column, which smooths nearly horizontal and vertical edges best.
		static constexpr float offsets[Count][2] = { { -0.125f, -0.375f }, { 0.375f, -0.125f }, { -0.375f, 0.125f }, { 0.125f, 0.375f } };

		for (int sample = 0; sample < Count; ++sample)
		{
			for (int y = Current.Y; y < Current.Y + Current.Height; ++y)
			{
				memset(Buffer + y * BufferPitch + Current.X, 0, Current.Width);

				if (UsesDepth)
					memset(DepthBuffer + y * BufferPitch + Current.X, 0, Current.Width);
			}

			for (int i = 0; i < sections; ++i)
			{
				for (int corner = 0; corner < 8; ++corner)
				{
					Sections[i].Corners[corner][0] = corners[i][corner][0] + offsets[sample][0];
					Sections[i].Corners[corner][1] = corners[i][corner][1] + offsets[sample][1];
				}
			}

			float unused[6];
			original(unused); // the size and position come from numbers that were not changed

			const auto data = CurrentData.data() + size * sample;
			CopyOut(data, Current);
			Current.Samples[sample] = data;
		}

		// The game still uses its own picture afterwards.
		for (int i = 0; i < sections; ++i)
			memcpy(Sections[i].Corners, corners[i], sizeof(corners[i]));

		for (int y = 0; y < Current.Height; ++y)
			memcpy(Buffer + (Current.Y + y) * BufferPitch + Current.X, normal + y * Current.Width, Current.Width);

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
