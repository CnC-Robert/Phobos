#include "SpriteAA.h"
#include "Silhouette.h"

#include <FootClass.h>
#include <CCINIClass.h>
#include <Drawing.h>
#include <Utilities/Macro.h>
#include <unordered_map>
#include <intrin.h>

namespace SpriteAA
{
	using Silhouette::Edge;
	using Silhouette::Byte;
	using Silhouette::Blend;
	using Silhouette::DecodeRow;
	using Silhouette::Trace;

	struct Settings
	{
		bool Enabled = false;
		double Strength = 0.75;
		bool Infantry = true, Units = true, Buildings = true, Aircraft = true;
		bool Animations = true, Shadows = false, Voxels = false;
	} Config;

	struct Frame
	{
		int Width, Height;
		bool RLE;
		std::vector<Edge> Edges;
	};

	// Only immutable SHP pixels have stable identities. Voxel scratch surfaces
	// are reused across facings and objects, so trace those on demand.
	std::unordered_map<const Byte*, Frame> Cache;
	size_t CacheBytes = 0;
	constexpr size_t Budget = 16 * 1024 * 1024;

	void ClearCache()
	{
		Cache.clear();
		CacheBytes = 0;
	}

	// Released SHP data can be replaced by a different frame at the same address.
	DEFINE_HOOK_AGAIN(0x69E500, SHPStruct_Release_SpriteAA, 0x7)
	DEFINE_HOOK(0x69E100, SHPStruct_Release_SpriteAA, 0x7)
	{
		if (!Cache.empty())
			ClearCache();
		return 0;
	}

	void Read(CCINIClass& ini, const char* section)
	{
		Config = {};
		ini.GetBool(section, "SpriteAntiAliasing", Config.Enabled);
		ini.GetDouble(section, "SpriteAntiAliasing.Strength", Config.Strength);
		Config.Strength = std::clamp(Config.Strength, 0.0, 1.0);
		ini.GetBool(section, "SpriteAntiAliasing.Infantry", Config.Infantry);
		ini.GetBool(section, "SpriteAntiAliasing.Units", Config.Units);
		ini.GetBool(section, "SpriteAntiAliasing.Buildings", Config.Buildings);
		ini.GetBool(section, "SpriteAntiAliasing.Aircraft", Config.Aircraft);
		ini.GetBool(section, "SpriteAntiAliasing.Animations", Config.Animations);
		ini.GetBool(section, "SpriteAntiAliasing.Shadows", Config.Shadows);
		ini.GetBool(section, "SpriteAntiAliasing.Voxels", Config.Voxels);
	}

	bool Enabled(AbstractType type)
	{
		switch (type)
		{
		case AbstractType::Infantry: return Config.Infantry;
		case AbstractType::Unit: return Config.Units;
		case AbstractType::Building: return Config.Buildings;
		case AbstractType::Aircraft: return Config.Aircraft;
		default: return false;
		}
	}

	// Return addresses in gamemd. Restrict the shared shape routine to world
	// draws so cursors, pips, terrain and sidebar icons are never filtered.
	bool TechnoEnabled = false;
	bool ShapeEnabled = false;
	bool VoxelEnabled = false;

	DEFINE_HOOK(0x705E00, TechnoClass_DrawShape_SpriteAA, 0x7)
	{
		GET(TechnoClass*, object, ECX);
		TechnoEnabled = Config.Enabled && Enabled(object->WhatAmI());
		return 0;
	}

	DEFINE_HOOK(0x4AED70, CC_Draw_Shape_SpriteAA, 0x6)
	{
		ShapeEnabled = false;
		if (!Config.Enabled)
			return 0;

		GET_STACK(DWORD, caller, 0);
		GET_STACK(DWORD, flags, 0x14);
		if ((flags & 1) && !Config.Shadows)
			return 0;

		switch (caller)
		{
		case 0x70645D: case 0x706532: case 0x706602:
			ShapeEnabled = TechnoEnabled;
			break;
		case 0x519211: case 0x51958A:
			ShapeEnabled = Config.Infantry;
			break;
		case 0x73C7AC: case 0x73D288: case 0x73D408:
			ShapeEnabled = Config.Units;
			break;
		case 0x4233EE: case 0x4236FC: case 0x42382C: case 0x4238A3:
			ShapeEnabled = Config.Animations;
			break;
		}
		return 0;
	}

	DEFINE_HOOK(0x707480, TechnoClass_DrawCachedVoxel_SpriteAA, 0x6)
	{
		GET_STACK(DWORD, flags, 0x10);
		GET(TechnoClass*, object, ECX);
		VoxelEnabled = Config.Enabled && Config.Voxels && (!(flags & 1) || Config.Shadows)
			&& Enabled(object->WhatAmI());
		return 0;
	}

	DEFINE_HOOK(0x4AF2A0, DrawVoxelSurface_SpriteAA, 0x7)
	{
		GET_STACK(DWORD, caller, 0);
		VoxelEnabled = false;
		if (Config.Enabled && Config.Voxels)
		{
			if (caller == 0x70723A)
			{
				GET(TechnoClass*, object, EBP);
				VoxelEnabled = Enabled(object->WhatAmI());
			}
			else if (caller == 0x707437)
			{
				GET(TechnoClass*, object, EBX);
				VoxelEnabled = Config.Shadows && Enabled(object->WhatAmI());
			}
			else if (caller == 0x749D73 || caller == 0x749EE9)
				VoxelEnabled = Config.Animations && (caller == 0x749EE9 || Config.Shadows);
		}
		return 0;
	}

	const std::vector<Edge>& Lookup(const Byte* pixels, int width, int height,
		int pitch, bool rle, bool voxel, std::vector<Edge>& scratch)
	{
		if (!voxel)
		{
			auto it = Cache.find(pixels);
			if (it != Cache.end())
			{
				const auto& frame = it->second;
				if (frame.Width == width && frame.Height == height && frame.RLE == rle)
					return frame.Edges;
				CacheBytes -= frame.Edges.capacity() * sizeof(Edge);
				Cache.erase(it);
			}
		}

		std::vector<Byte> mask(width * height);
		auto row = pixels;
		for (int y = 0; y < height; ++y)
		{
			auto out = mask.data() + y * width;
			if (rle)
			{
				const int length = row[0] | (row[1] << 8);
				if (length < 2 || length > 2 * width + 2 || !DecodeRow(row, length, out, width))
					return scratch;
				row += length;
			}
			else
			{
				for (int x = 0; x < width; ++x)
					out[x] = row[x] != 0;
				row += pitch;
			}
		}

		scratch = Trace(mask, width, height);
		if (voxel)
			return scratch;

		const auto bytes = scratch.capacity() * sizeof(Edge);
		if (CacheBytes + bytes > Budget || Cache.size() >= 8192)
			ClearCache();
		CacheBytes += bytes;
		return Cache.emplace(pixels, Frame { width, height, rle, std::move(scratch) }).first->second.Edges;
	}

	struct Sample
	{
		int Offset;
		WORD Background;
		Byte Weight;
	};

	// Both native blitters use coordinates relative to their clipping rectangles.
	// Snapshot just the inside edge, release the lock, and let the original
	// renderer handle depth, remaps, lighting, tint and translucency.
	template<typename Draw>
	char Filter(Surface* dst, RectangleStruct* clip, RectangleStruct* target,
		BSurface* src, RectangleStruct* bounds, RectangleStruct* region,
		bool rle, bool voxel, Draw draw)
	{
		if (!(Config.Strength > 0) || dst->GetBytesPerPixel() != 2 || src->BytesPerPixel != 1
			|| !src->Buffer.Buffer || target->Width != region->Width || target->Height != region->Height)
			return draw();

		const int w = src->Width, h = src->Height;
		if (w <= 0 || h <= 0 || w > 2048 || h > 2048 || w * h > 1024 * 1024)
			return draw();

		// The RLE path skips rows relative to the source bounds (0x437AD6).
		const int sx = rle ? region->X - bounds->X : bounds->X + region->X;
		const int sy = rle ? region->Y - bounds->Y : bounds->Y + region->Y;
		const int dx = clip->X + target->X - sx, dy = clip->Y + target->Y - sy;
		const int left = std::max({ sx, clip->X - dx, -dx });
		const int top = std::max({ sy, clip->Y - dy, -dy });
		const int right = std::min({ sx + region->Width, clip->X + clip->Width - dx, dst->Width - dx });
		const int bottom = std::min({ sy + region->Height, clip->Y + clip->Height - dy, dst->Height - dy });
		if (left >= right || top >= bottom)
			return draw();

		// Live voxels occupy a small rectangle in the shared rendering surface.
		// Ignore stale pixels outside that rectangle, even on a cache miss.
		const bool crop = voxel && !rle;
		const int originX = crop ? sx : 0, originY = crop ? sy : 0;
		const int width = crop ? region->Width : w, height = crop ? region->Height : h;
		const int stride = src->GetPitch();
		if (!rle && (stride < w || originX < 0 || originY < 0
			|| width > w - originX || height > h - originY))
			return draw();
		const auto pixels = static_cast<const Byte*>(src->Buffer.Buffer) + originY * stride + originX;
		std::vector<Edge> scratch;
		const auto& edges = Lookup(pixels, width, height, stride, rle, voxel, scratch);
		if (edges.empty())
			return draw();

		std::vector<Sample> samples;
		samples.reserve(edges.size());
		auto base = static_cast<WORD*>(dst->Lock(0, 0));
		if (!base)
			return draw();
		const int pitch = dst->GetPitch();
		const int strength = static_cast<int>(Config.Strength * 256 + 0.5);
		for (const auto& edge : edges)
		{
			const int x = originX + edge.X, y = originY + edge.Y;
			if (x < left || x >= right || y < top || y >= bottom)
				continue;
			const int offset = (dy + y) * (pitch / 2) + dx + x;
			const auto weight = static_cast<Byte>((edge.Weight * strength + 128) >> 8);
			samples.push_back({ offset, base[offset], weight });
		}
		dst->Unlock();

		const auto result = draw();
		if (result && !samples.empty())
		{
			if (auto output = static_cast<WORD*>(dst->Lock(0, 0)))
			{
				if (pitch == dst->GetPitch())
				{
					const bool rgb565 = Drawing::GreenShiftRight == 2;
					for (const auto& s : samples)
					{
						auto& color = output[s.Offset];
						if (color != s.Background)
							color = Blend(color, s.Background, s.Weight, rgb565);
					}
				}
				dst->Unlock();
			}
		}
		return result;
	}

	char __fastcall DrawRLE(Surface* dst, RectangleStruct* clip, RectangleStruct* target,
		BSurface* src, RectangleStruct* bounds, RectangleStruct* region, void* blitter,
		int z, int gradient, int brightness, int warp, void* zShape, int x, int y, int tint)
	{
		auto draw = [&]()
		{
			return reinterpret_cast<decltype(&DrawRLE)>(0x437A10)(dst, clip, target, src, bounds,
				region, blitter, z, gradient, brightness, warp, zShape, x, y, tint);
		};
		const bool voxel = reinterpret_cast<uintptr_t>(_ReturnAddress()) == 0x70773B;
		if (!(voxel ? VoxelEnabled : ShapeEnabled))
			return draw();
		return Filter(dst, clip, target, src, bounds, region, true, voxel, draw);
	}

	char __fastcall DrawPlain(Surface* dst, RectangleStruct* clip, RectangleStruct* target,
		BSurface* src, RectangleStruct* bounds, RectangleStruct* region, void* blitter,
		int z, int gradient, int brightness, int tint, int warp)
	{
		auto draw = [&]()
		{
			return reinterpret_cast<decltype(&DrawPlain)>(0x4373B0)(dst, clip, target, src, bounds,
				region, blitter, z, gradient, brightness, tint, warp);
		};
		const bool voxel = reinterpret_cast<uintptr_t>(_ReturnAddress()) == 0x4AF328;
		if (!(voxel ? VoxelEnabled : ShapeEnabled))
			return draw();
		return Filter(dst, clip, target, src, bounds, region, false, voxel, draw);
	}

	DEFINE_FUNCTION_JUMP(CALL, 0x4AF1BF, DrawRLE);
	DEFINE_FUNCTION_JUMP(CALL, 0x707736, DrawRLE);
	DEFINE_FUNCTION_JUMP(CALL, 0x4AF269, DrawPlain);
	DEFINE_FUNCTION_JUMP(CALL, 0x4AF323, DrawPlain);
}
