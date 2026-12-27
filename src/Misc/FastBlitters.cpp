#include "FastBlitters.h"

#include <AlphaLightingRemapClass.h>
#include <Drawing.h>

#include <Utilities/Debug.h>
#include <Utilities/Patch.h>

#include <algorithm>
#include <emmintrin.h>
#include <intrin.h>

namespace FastBlittersImpl
{
	struct RLEBlitTransXlatAlphaZRead
	{
		void* VTable;
		const WORD* PaletteData;
		const AlphaLightingRemapClass* AlphaRemapper;
	};

	inline void PrefetchRow(const void* row, int bytes)
	{
		const DWORD end = reinterpret_cast<DWORD>(row) + bytes;
		for (DWORD line = reinterpret_cast<DWORD>(row) & ~63u; line < end; line += 64)
			_mm_prefetch(reinterpret_cast<const char*>(line), _MM_HINT_T0);
	}

	// Pixels left until the end of the ring buffer. The game always draws at least one before wrapping around.
	template<typename T>
	inline int GetRoom(const T* buffer, const WORD* position)
	{
		return std::max(1, static_cast<int>(static_cast<const WORD*>(buffer->BufferTail) - position));
	}

	// Draws one row of a compressed sprite with depth test and lighting. This is what nearly all units, buildings and
	// trees use. Replaces RLEBlitTransXlatAlphaZRead::Blit_Copy at 0x497FD0, which handles one pixel at a time.
	void __fastcall Blit_Copy(const RLEBlitTransXlatAlphaZRead* pThis, void*, WORD* dest, const byte* src, int len, int line,
		int zbase, WORD* zbuf, WORD* abuf, int alvl, int warp, const char* zadjust)
	{
		const auto pZBuffer = ZBuffer::Instance;
		const auto pABuffer = ABuffer::Instance;
		const auto palette = pThis->PaletteData;
		// convert alvl from [0, 2000] into [0, 254]
		const auto light = pThis->AlphaRemapper->Table[std::min(254, 261 * std::max(0, alvl) >> 11)];

		// Rows follow each other, so the distance to the previous one tells where the next ones will be.
		// A wrong guess only wastes the prefetch.
		static thread_local const WORD* previousRow = nullptr;
		const int pitch = reinterpret_cast<int>(dest) - reinterpret_cast<int>(previousRow);
		previousRow = dest;

		if (line > 0)
		{
			int off = -line;
			do
			{
				if (*src++)
					++off;
				else
					off += *src++;
			}
			while (off < 0);

			dest += off;
			len -= off;
			zbuf += off;
			pZBuffer->AdjustPointer(zbuf);
			abuf += off;
			pABuffer->AdjustPointer(abuf);
		}

		if (len <= 0)
			return;

		// At high resolutions these three do not fit in the CPU cache, and sprites are too narrow for it to see the pattern.
		constexpr int RowsAhead = 2;
		const int bytes = len * static_cast<int>(sizeof(WORD));
		auto zbufAhead = zbuf + pZBuffer->Width * RowsAhead;
		pZBuffer->AdjustPointer(zbufAhead);
		PrefetchRow(zbufAhead, bytes);
		auto abufAhead = abuf + pABuffer->Width * RowsAhead;
		pABuffer->AdjustPointer(abufAhead);
		PrefetchRow(abufAhead, bytes);
		PrefetchRow(reinterpret_cast<const void*>(reinterpret_cast<DWORD>(dest) + pitch * RowsAhead), bytes);

		const __m128i zero = _mm_setzero_si128();
		const __m128i zbases = _mm_set1_epi32(zbase);

		do
		{
			if (!*src)
			{
				const int off = src[1];
				src += 2;
				len -= off;
				dest += off;
				zbuf += off;
				abuf += off;
				zadjust += off;
			}
			else
			{
				int room = std::min({ len, GetRoom(pZBuffer, zbuf), GetRoom(pABuffer, abuf) });

				// The compressed row can be shorter than eight bytes here. Reading a bit too far is
				// harmless within a memory page, but the next page may not exist.
				while (room >= 8 && (reinterpret_cast<DWORD>(src) & 4095) <= 4096 - 8)
				{
					const __m128i colors = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(src));
					const int gaps = _mm_movemask_epi8(_mm_cmpeq_epi8(colors, zero)) & 0xFF;
					unsigned long count;
					_BitScanForward(&count, gaps | 0x100);

					if (!count)
						break;

					// visible = zbase - zadjust < zbuf
					__m128i adjust = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(zadjust));
					adjust = _mm_unpacklo_epi8(adjust, adjust);
					const __m128i zlow = _mm_sub_epi32(zbases, _mm_srai_epi32(_mm_unpacklo_epi16(adjust, adjust), 24));
					const __m128i zhigh = _mm_sub_epi32(zbases, _mm_srai_epi32(_mm_unpackhi_epi16(adjust, adjust), 24));
					const __m128i depths = _mm_loadu_si128(reinterpret_cast<const __m128i*>(zbuf));
					const __m128i mask = _mm_packs_epi32(
						_mm_cmplt_epi32(zlow, _mm_unpacklo_epi16(depths, zero)),
						_mm_cmplt_epi32(zhigh, _mm_unpackhi_epi16(depths, zero)));
					unsigned long visible = _mm_movemask_epi8(_mm_packs_epi16(mask, mask)) & ((1 << count) - 1);

					if (visible == 0xFF)
					{
						// Light is the same for all eight unless a light source is near.
						const __m128i lights = _mm_loadu_si128(reinterpret_cast<const __m128i*>(abuf));
						const __m128i first = _mm_shufflelo_epi16(lights, 0);

						if (_mm_movemask_epi8(_mm_cmpeq_epi16(lights, _mm_unpacklo_epi64(first, first))) == 0xFFFF)
						{
							const DWORD shade = light[*abuf];
							for (int i = 0; i < 8; i += 2)
								*reinterpret_cast<DWORD*>(dest + i) = palette[shade | src[i]] | (palette[shade | src[i + 1]] << 16);
						}
						else
						{
							for (int i = 0; i < 8; i += 2)
								*reinterpret_cast<DWORD*>(dest + i) = palette[light[abuf[i]] | src[i]] | (palette[light[abuf[i + 1]] | src[i + 1]] << 16);
						}
					}
					else
					{
						while (visible)
						{
							unsigned long i;
							_BitScanForward(&i, visible);
							visible &= visible - 1;
							dest[i] = palette[light[abuf[i]] | src[i]];
						}
					}

					src += count;
					dest += count;
					zbuf += count;
					abuf += count;
					zadjust += count;
					len -= count;
					room -= count;

					if (count < 8)
						break;
				}

				while (room > 0 && *src)
				{
					if (zbase - *zadjust < *zbuf)
						*dest = palette[light[*abuf] | *src];

					++src;
					++dest;
					++zbuf;
					++abuf;
					++zadjust;
					--len;
					--room;
				}
			}

			pZBuffer->AdjustPointer(zbuf);
			pABuffer->AdjustPointer(abuf);
		}
		while (len > 0);
	}
}

namespace FastBlittersImpl
{
	// The class' virtual function table. Going through it also bypasses the replacement that the CnCNet spawner
	// puts at the start of the original function.
	constexpr DWORD Entry = 0x7E5424;
	constexpr DWORD Original = 0x497FD0;

	bool Installed = false;
	bool Enabled = false;
}

void FastBlitters::Install()
{
	using namespace FastBlittersImpl;

	if (Installed)
		return;

	if (*reinterpret_cast<const DWORD*>(Entry) != Original)
	{
		Debug::Log("[FastBlitters] Not installed: 0x%X is already replaced.\n", Original);
		return;
	}

	Installed = true;
	SetEnabled(true);
	Debug::Log("[FastBlitters] Installed.\n");
}

void FastBlitters::SetEnabled(bool enabled)
{
	using namespace FastBlittersImpl;

	if (!Installed || Enabled == enabled)
		return;

	Patch::Apply_VTABLE(Entry, enabled ? reinterpret_cast<DWORD>(&Blit_Copy) : Original);
	Enabled = enabled;
}

bool FastBlitters::IsInstalled()
{
	return FastBlittersImpl::Installed;
}

bool FastBlitters::IsEnabled()
{
	return FastBlittersImpl::Enabled;
}
