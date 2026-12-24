#include "VoxelSupersampling.h"

#include <Blitters/Blitter.h>
#include <Drawing.h>
#include <FileFormats/VXL.h>
#include <Surface.h>
#include <UnitClass.h>

#include <Phobos.h>
#include <Utilities/Debug.h>
#include <Utilities/Macro.h>

// Supersampling of vehicle voxels.
//
// The game renders voxels to a 256x256 8-bit buffer and blits that to the screen using ordinary blitters.
// Here the same voxels are also rendered to a buffer 2 or 4 times the size, and the blitter is wrapped so that it is
// executed once for each of the 4 or 16 samples of a pixel, with the results averaged. All of the effects (remap, tint,
// lighting, translucency, Z-buffer) are thus still handled by the game, and edges get blended with whatever is behind.
//
// Units are first composed from body, turret & barrel on another 256x256 8-bit surface, and only that is blitted to
// the screen. Colors there are palette indices and can't be averaged, so samples are kept in separate planes until then.

namespace VoxelSupersampling
{
	// See 0x753D00 & 0x754510.
	struct GameSection
	{
		VoxLib* Voxel;
		int HeaderIndex;
		int LimbIndex;
		int NearestCorner;
		Vector3D<float> Min;
		Vector3D<float> Max;
		Vector3D<float> Corners[8];
	};
	static_assert(sizeof(GameSection) == 136);

	static const auto VoxelBuffer = reinterpret_cast<const byte*>(0xB2FF78);
	static const auto& SectionCount = *reinterpret_cast<const int*>(0xB2D820);
	static const auto SortedSections = reinterpret_cast<const GameSection* const*>(0xB2D824);
	static const auto& ModelMin = *reinterpret_cast<const Vector3D<float>*>(0xB2D5E0);
	static const auto& ModelMax = *reinterpret_cast<const Vector3D<float>*>(0xB2D948);
	static const auto& UseDepthBuffer = *reinterpret_cast<const bool*>(0xB43180);
	static const auto NormalToShade = reinterpret_cast<const byte*>(0xB45990);
	static const auto ShadeTable = reinterpret_cast<const byte*>(0xB41178);
	static const auto& UnitSurface = *reinterpret_cast<BSurface* const*>(0xB1D13C);

	constexpr int LowPixelCount = LowSize * LowSize;

	static Rasterizer VoxelRasterizer;
	static byte UnitPlanes[MaxSampleCount][LowPixelCount];
	static const UnitClass* PlanesOwner = nullptr; // Unit being composed in the planes at the moment

	static void SetVector(float(&out)[3], const Vector3D<float>& from, const Vector3D<float>& to, int divisor)
	{
		out[0] = (to.X - from.X) / divisor;
		out[1] = (to.Y - from.Y) / divisor;
		out[2] = (to.Z - from.Z) / divisor;
	}

	static void RasterizeModel()
	{
		// The model is always centered in the buffer.
		const float offsetX = LowSize / 2 - (ModelMin.X + ModelMax.X) * 0.5f;
		const float offsetY = LowSize / 2 - (ModelMin.Y + ModelMax.Y) * 0.5f;
		const float offsetZ = -(ModelMin.Z + ModelMax.Z) * 0.5f;

		VoxelRasterizer.SetScale(Phobos::Config::VoxelSupersampling_Scale);
		VoxelRasterizer.Begin(ModelMin.X + offsetX, ModelMin.Y + offsetY, ModelMax.X + offsetX, ModelMax.Y + offsetY);

		for (int i = 0; i < SectionCount; ++i)
		{
			const auto pSection = SortedSections[i];
			const auto pTailer = pSection->Voxel->leaSectionTailer(pSection->HeaderIndex, pSection->LimbIndex);

			Section section;
			section.SizeX = static_cast<byte>(pTailer->size_X);
			section.SizeY = static_cast<byte>(pTailer->size_Y);
			section.SizeZ = static_cast<byte>(pTailer->size_Z);

			if (!section.SizeX || !section.SizeY || !section.SizeZ)
				continue;

			// These have been converted from offsets to pointers on load.
			section.SpanStarts = reinterpret_cast<const int*>(pTailer->span_start_off);
			section.SpanData = reinterpret_cast<const byte*>(pTailer->span_data_off);
			section.HasNormals = pTailer->NormalsMode != 0;

			const auto& origin = pSection->Corners[2];
			section.Origin[0] = origin.X + offsetX;
			section.Origin[1] = origin.Y + offsetY;
			section.Origin[2] = origin.Z + offsetZ;
			SetVector(section.AxisX, origin, pSection->Corners[1], section.SizeX);
			SetVector(section.AxisY, origin, pSection->Corners[3], section.SizeY);
			SetVector(section.AxisZ, origin, pSection->Corners[6], section.SizeZ);

			VoxelRasterizer.Draw(section, UseDepthBuffer ? 0 : i, NormalToShade, ShadeTable);
		}
	}

	// Executes the original blitter for each of the samples.
	class SamplingBlitter final : public Blitter
	{
	public:
		enum class SourceType { Voxel, UnitPlanes };

		explicit SamplingBlitter(SourceType source) : Source { source } { }

		Blitter* Wrap(Blitter* pOriginal, BlitterFlags flags, const XSurface* pTarget)
		{
			// Warping reads the neighboring pixels, and writing to Z-buffer would affect the samples that follow.
			constexpr auto unsupported = static_cast<unsigned int>(BlitterFlags::Warp) | static_cast<unsigned int>(BlitterFlags::ZReadWrite);

			if (!pOriginal || (static_cast<unsigned int>(flags) & unsupported))
				return pOriginal;

			const bool composing = this->Source == SourceType::Voxel && pTarget == UnitSurface;

			if (!composing && pTarget->BytesPerPixel != sizeof(WORD))
				return pOriginal;

			if (!this->Logged)
			{
				this->Logged = true;
				Debug::Log("Voxel supersampling (%dx) is active for %s.\n", Phobos::Config::VoxelSupersampling_Scale, this->Source == SourceType::UnitPlanes ? "units" : "voxel models");
			}

			this->Original = pOriginal;
			this->Composing = composing;
			return this;
		}

		virtual void Blit_Copy(void* dst, byte* src, int len, int zval, WORD* zbuf, WORD* abuf, int alvl, int warp) override
		{
			this->Process(dst, src, len, [=, this](void* pDest, byte* pSource)
			{
				this->Original->Blit_Copy(pDest, pSource, len, zval, zbuf, abuf, alvl, warp);
			});
		}

		virtual void Blit_Copy_Tinted(void* dst, byte* src, int len, int zval, WORD* zbuf, WORD* abuf, int alvl, int warp, WORD tint) override
		{
			this->Process(dst, src, len, [=, this](void* pDest, byte* pSource)
			{
				this->Original->Blit_Copy_Tinted(pDest, pSource, len, zval, zbuf, abuf, alvl, warp, tint);
			});
		}

		virtual void Blit_Move(void* dst, byte* src, int len, int zval, WORD* zbuf, WORD* abuf, int alvl, int warp) override
		{
			this->Original->Blit_Move(dst, src, len, zval, zbuf, abuf, alvl, warp);
		}

		virtual void Blit_Move_Tinted(void* dst, byte* src, int len, int zval, WORD* zbuf, WORD* abuf, int alvl, int warp, WORD tint) override
		{
			this->Original->Blit_Move_Tinted(dst, src, len, zval, zbuf, abuf, alvl, warp, tint);
		}

	private:
		// Offset of a run of pixels in a 256x256 8-bit buffer, or -1 if it is not entirely in a single line of it.
		static int GetOffset(const void* pBuffer, const void* pPixels, int length)
		{
			const auto offset = reinterpret_cast<uintptr_t>(pPixels) - reinterpret_cast<uintptr_t>(pBuffer);
			return offset < LowPixelCount && static_cast<int>(offset % LowSize) + length <= LowSize ? static_cast<int>(offset) : -1;
		}

		template <typename TBlit>
		void Process(void* pDest, byte* pSource, int length, TBlit blit)
		{
			if (length <= 0)
				return;

			const void* pUnitBuffer = UnitSurface->Buffer.Buffer;
			const int sourceOffset = GetOffset(this->Source == SourceType::Voxel ? VoxelBuffer : pUnitBuffer, pSource, length);

			if (sourceOffset < 0)
			{
				blit(pDest, pSource);
				return;
			}

			const int sampleCount = Phobos::Config::VoxelSupersampling_Scale * Phobos::Config::VoxelSupersampling_Scale;
			byte sourceLine[LowSize];

			if (this->Composing)
			{
				// Keep the original up to date as well, it is used if the final blit can't be supersampled.
				blit(pDest, pSource);

				const int destOffset = GetOffset(pUnitBuffer, pDest, length);

				if (!PlanesOwner || destOffset < 0)
					return;

				for (int sample = 0; sample < sampleCount; ++sample)
				{
					VoxelRasterizer.ReadSample(sourceLine, sourceOffset, length, sample);
					blit(&UnitPlanes[sample][destOffset], sourceLine);
				}

				return;
			}

			const auto pDestPixels = static_cast<WORD*>(pDest);
			WORD destLines[MaxSampleCount][LowSize];

			for (int sample = 0; sample < sampleCount; ++sample)
			{
				std::memcpy(destLines[sample], pDestPixels, length * sizeof(WORD));

				if (this->Source == SourceType::Voxel)
				{
					VoxelRasterizer.ReadSample(sourceLine, sourceOffset, length, sample);
					blit(destLines[sample], sourceLine);
				}
				else
				{
					blit(destLines[sample], &UnitPlanes[sample][sourceOffset]);
				}
			}

			const uint32_t channelMasks[] =
			{
				(0xFFu >> Drawing::RedShiftRight) << Drawing::RedShiftLeft,
				(0xFFu >> Drawing::GreenShiftRight) << Drawing::GreenShiftLeft,
				(0xFFu >> Drawing::BlueShiftRight) << Drawing::BlueShiftLeft
			};

			const int sharpness = Phobos::Config::VoxelSupersampling_Sharpness * 256 / 100;
			MergeLines(pDestPixels, destLines, sampleCount, length, sharpness, channelMasks);
		}

		SourceType Source;
		Blitter* Original { nullptr };
		bool Composing { false }; // Drawing to the unit surface instead of the screen
		bool Logged { false };
	};

	static SamplingBlitter VoxelBlitter { SamplingBlitter::SourceType::Voxel };
	static SamplingBlitter UnitBlitter { SamplingBlitter::SourceType::UnitPlanes };
}

// Cached voxels are stored in original resolution, so they have to be rendered every time.
DEFINE_HOOK(0x7067E4, TechnoClass_DrawVoxel_SupersamplingSkipCache, 0x8)
{
	enum { DrawUncached = 0x706875 };

	if (!Phobos::Config::VoxelSupersampling)
		return 0;

	R->EBX(0);          // Cache
	R->ESI(0xFFFFFFFF); // Cache key

	return DrawUncached;
}

DEFINE_HOOK(0x706FF4, TechnoClass_RenderVoxelObject_Supersampling, 0x8)
{
	if (Phobos::Config::VoxelSupersampling)
		VoxelSupersampling::RasterizeModel();

	return 0;
}

DEFINE_HOOK(0x707215, TechnoClass_RenderVoxelObject_SupersamplingBlitter, 0x5)
{
	GET(Blitter* const, pBlitter, EAX);
	GET(const BlitterFlags, flags, EBX);

	if (Phobos::Config::VoxelSupersampling)
		R->EAX(VoxelSupersampling::VoxelBlitter.Wrap(pBlitter, flags, DSurface::Temp));

	return 0;
}

DEFINE_HOOK(0x73B586, UnitClass_DrawVXL_SupersamplingBegin, 0x7)
{
	GET(const UnitClass* const, pThis, EBP);

	if (Phobos::Config::VoxelSupersampling)
	{
		const int scale = Phobos::Config::VoxelSupersampling_Scale;
		std::memset(VoxelSupersampling::UnitPlanes, 0, scale * scale * sizeof(VoxelSupersampling::UnitPlanes[0]));
		VoxelSupersampling::PlanesOwner = pThis;
	}

	return 0;
}

DEFINE_HOOK(0x73B2C3, UnitClass_DrawObject_SupersamplingBlitter, 0x6)
{
	GET(const UnitClass* const, pThis, ESI);
	GET(Blitter* const, pBlitter, EAX);
	GET(const BlitterFlags, flags, EDI);
	// DSurface::Temp is still the unit surface here, it is only restored after this function returns.
	GET_STACK(const XSurface* const, pTarget, STACK_OFFSET(0x48, 0x4));

	// Units with SHP body also get here, but only the voxel turret would be in the planes.
	if (VoxelSupersampling::PlanesOwner == pThis)
		R->EAX(VoxelSupersampling::UnitBlitter.Wrap(pBlitter, flags, pTarget));

	VoxelSupersampling::PlanesOwner = nullptr;

	return 0;
}
