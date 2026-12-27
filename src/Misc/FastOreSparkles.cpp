#include "FastOreSparkles.h"

#include <CellClass.h>
#include <MapClass.h>

#include <Utilities/Debug.h>
#include <Utilities/Patch.h>

#include <xmmintrin.h>

namespace FastOreSparklesImpl
{
	// The call to MapClass::In_Radar in the loop over all visible cells, which skips the cell if it returns false.
	constexpr DWORD CallAddress = 0x6D7A28;
	constexpr DWORD InRadar = 0x568300;

	bool Installed = false;
	bool Enabled = false;

	void Prefetch(const CellClass* pCell)
	{
		_mm_prefetch(reinterpret_cast<const char*>(&pCell->OverlayTypeIndex), _MM_HINT_T0);
		_mm_prefetch(reinterpret_cast<const char*>(&pCell->LandType), _MM_HINT_T0);
	}

	// Every visible cell is checked in every frame, thousands of them at high resolutions, and few are in the CPU cache.
	// Only water and ore sparkle, so a cell that has neither is skipped before the more expensive checks. All others,
	// including those outside the map, are left to the original code.
	bool __fastcall CanSparkle(MapClass* pThis, void*, const CellStruct* pCoords)
	{
		// Cells of a row on the screen are X + 1, Y - 1 apart.
		constexpr int NextCell = 1 - 512;
		const int index = pCoords->X + (pCoords->Y << 9);
		const auto cells = pThis->Cells.Items;

		if (index + NextCell * 8 >= 0 && index < MapClass::MaxCells)
		{
			_mm_prefetch(reinterpret_cast<const char*>(cells + index + NextCell * 8), _MM_HINT_T0);

			if (const auto pAhead = cells[index + NextCell * 4])
				Prefetch(pAhead);

			const auto pCell = cells[index];

			if (pCell && pCell->OverlayTypeIndex == -1 && pCell->LandType != LandType::Water)
				return false;
		}

		return reinterpret_cast<bool(__thiscall*)(MapClass*, const CellStruct*)>(InRadar)(pThis, pCoords);
	}
}

void FastOreSparkles::Install()
{
	using namespace FastOreSparklesImpl;

	if (Installed)
		return;

	if (*reinterpret_cast<const byte*>(CallAddress) != 0xE8
		|| CallAddress + 5 + *reinterpret_cast<const DWORD*>(CallAddress + 1) != InRadar)
	{
		Debug::Log("[FastOreSparkles] Not installed: the call at 0x%X is already replaced.\n", CallAddress);
		return;
	}

	Installed = true;
	SetEnabled(true);
	Debug::Log("[FastOreSparkles] Installed.\n");
}

void FastOreSparkles::SetEnabled(bool enabled)
{
	using namespace FastOreSparklesImpl;

	if (!Installed || Enabled == enabled)
		return;

	Patch::Apply_CALL(CallAddress, enabled ? reinterpret_cast<DWORD>(&CanSparkle) : InRadar);
	Enabled = enabled;
}

bool FastOreSparkles::IsInstalled()
{
	return FastOreSparklesImpl::Installed;
}

bool FastOreSparkles::IsEnabled()
{
	return FastOreSparklesImpl::Enabled;
}
