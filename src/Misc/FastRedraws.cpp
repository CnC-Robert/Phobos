#include "FastRedraws.h"

#include <BuildingClass.h>
#include <HouseClass.h>
#include <MapClass.h>
#include <TacticalClass.h>

#include <Utilities/AresHelper.h>
#include <Utilities/Debug.h>
#include <Utilities/Macro.h>
#include <Utilities/Patch.h>

#include <utility>

#include <xmmintrin.h>

// A full redraw draws the ground, the shroud and all buildings in view again, which takes tens of milliseconds at high
// resolutions. The game does that for the whole view each time a gap generator starts or stops, and each time a building
// with a radar is lost, wherever that is on the map.
namespace FastRedrawsImpl
{
	constexpr DWORD RequestRedraw = 0x4F42F0;
	constexpr DWORD CreateGapCall = 0x6FB457;
	constexpr DWORD DeleteGapCall = 0x6FB734;
	constexpr DWORD RadarLostCall = 0x44169D;

	// Ares does the last part of its own version of the above with a jump.
	constexpr DWORD AresRadarLostJump = 0x137D5;
	constexpr DWORD AresRequestRedraw = 0x132F0;

	constexpr DWORD UpdateRadar = 0x657CE0;
	constexpr DWORD CreateGapRadarCall = 0x6FB44B;
	constexpr DWORD DeleteGapRadarCall = 0x6FB728;

	bool SidebarRequested = false;
	bool RadarRequested = false;

	void __fastcall RedrawSidebar(MapClass*, void*, GScreenClass::RedrawMode)
	{
		SidebarRequested = true;
	}

	// Same conditions as in the original code, which only changes the shroud if the gap hides something from the player.
	bool ChangesShroud(TechnoClass* pTechno)
	{
		const auto pPlayer = HouseClass::CurrentPlayer;
		return !pTechno->GetOwningHouse()->IsControlledByCurrentPlayer() && !pTechno->Owner->IsAlliedWith(pPlayer) && !pPlayer->Defeated;
	}

	bool IsNearView(TechnoClass* pTechno)
	{
		// The gap is a circle on the ground. The shroud of a cell also depends on the cells next to it, buildings at the
		// edge can be a lot taller than their cell and the view can still move before it is drawn.
		constexpr int ExtraCells = 4;
		constexpr int ExtraDistance = 400;

		const auto& view = DSurface::ViewBounds;
		const int radius = pTechno->GapRadius + ExtraCells;
		const int width = radius * 85 / 2 + ExtraDistance; // cells are 60 pixels wide and 30 high, and diagonal
		const int height = radius * 85 / 4 + ExtraDistance;
		const auto position = TacticalClass::CoordsToScreen(pTechno->Location) - TacticalClass::Instance->TacticalPos;

		return position.X > -width && position.X < view.Width + width && position.Y > -height && position.Y < view.Height + height;
	}

	void __fastcall RedrawGap(MapClass* pMap, TechnoClass* pTechno, GScreenClass::RedrawMode mode)
	{
		if (ChangesShroud(pTechno) && IsNearView(pTechno))
			reinterpret_cast<void(__thiscall*)(MapClass*, GScreenClass::RedrawMode)>(RequestRedraw)(pMap, mode);
		else
			RedrawSidebar(pMap, nullptr, mode);
	}

	// Draws every pixel of the radar again. If the power fails, all gap generators of a player stop in the same frame, and
	// each of them did this.
	void __fastcall RequestRadar(MapClass*)
	{
		RadarRequested = true;
	}

	// The gap generator is in esi at both places.
	__declspec(naked) void GapChanged()
	{
		__asm
		{
			mov edx, esi
			jmp RedrawGap
		}
	}
}

// Every 120 frames the game checks for every cell of the map which part of the shroud belongs on it. Most of the time was
// spent waiting for memory, because the cells are all over the place. This does the same, but asks for them in advance and
// only checks the neighbors in detail if one of them is under the shroud.
namespace ShroudCheckImpl
{
	constexpr DWORD CheckCall = 0x55B2AD;
	constexpr DWORD CheckOriginal = 0x578100;

	// In the same order as MapClass::CellIteratorNext, which goes over the map in diagonal rows.
	class Iterator
	{
	public:
		Iterator() : X { 1 }, Y { MapClass::Instance.MapRect.Width }, Left { Y - 1 }, Position { X + (Y << 9) }
		{ }

		int GetPosition() const
		{
			return this->Position;
		}

		void Next()
		{
			if (this->Left)
			{
				--this->Left;
				++this->X;
				--this->Y;
				this->Position -= 511;
				return;
			}

			const int width = MapClass::Instance.MapRect.Width;
			std::swap(this->X, this->Y);

			if ((this->X - width + this->Y - 1) & 1)
			{
				++this->Y;
				this->Left = width - 1;
			}
			else
			{
				++this->X;
				this->Left = width - 2;
			}

			this->Position = this->X + (this->Y << 9);
		}

	private:
		int X;
		int Y;
		int Left;
		int Position;
	};

	void Prefetch(int position)
	{
		if (position < 0 || position >= MapClass::MaxCells)
			return;

		if (const auto pCell = MapClass::Instance.Cells.Items[position])
		{
			_mm_prefetch(reinterpret_cast<const char*>(&pCell->Visibility), _MM_HINT_T0);
			_mm_prefetch(reinterpret_cast<const char*>(&pCell->Flags), _MM_HINT_T0);
		}
	}

	void ShowChange(CellClass* pCell)
	{
		pCell->VisibilityChanged = true;
		TacticalClass::Instance->RegisterCellAsVisible(pCell);

		if (pCell->Visibility == -2)
			reinterpret_cast<void(__thiscall*)(MapClass*, CellClass*, HouseClass*, bool)>(0x5865F0)(&MapClass::Instance, pCell, HouseClass::CurrentPlayer, true);
	}

	char GetVisibility(CellClass* const* ppCell, int position)
	{
		constexpr int Neighbors[] = { -513, -512, -511, -1, 1, 511, 512, 513 };
		constexpr int Clear = 0x8;
		constexpr int ClearOrEdge = 0x18;
		const int flags = static_cast<int>((*ppCell)->AltFlags);

		if (!(flags & ClearOrEdge))
			return -2;

		if (!(flags & Clear))
			return -1;

		if (position >= 513 && position < MapClass::MaxCells - 513)
		{
			bool allClear = true;

			for (const int neighbor : Neighbors)
			{
				const auto pNeighbor = ppCell[neighbor];
				allClear = allClear && pNeighbor && (static_cast<int>(pNeighbor->AltFlags) & Clear);
			}

			if (allClear)
				return *reinterpret_cast<const char*>(0x7F4194);
		}

		const CellStruct coords = { static_cast<short>(position & 511), static_cast<short>(position >> 9) };
		return static_cast<char>(reinterpret_cast<int(__thiscall*)(TacticalClass*, const CellStruct*, bool)>(0x6D8700)(TacticalClass::Instance, &coords, false));
	}

	void __fastcall Check(MapClass* pMap)
	{
		constexpr int Ahead = 511 * 8;
		const auto cells = pMap->Cells.Items;

		for (Iterator it; const auto pCell = cells[it.GetPosition()]; it.Next())
		{
			Prefetch(it.GetPosition() - Ahead);
			auto& flags = reinterpret_cast<DWORD&>(pCell->Flags);

			if (flags & 0x20)
			{
				reinterpret_cast<DWORD&>(pCell->AltFlags) &= ~0x18u;
				flags &= ~0x23u;
				ShowChange(pCell);
			}
		}

		for (Iterator it; const auto pCell = cells[it.GetPosition()]; it.Next())
		{
			Prefetch(it.GetPosition() - Ahead + 513);
			const char visibility = GetVisibility(cells + it.GetPosition(), it.GetPosition());

			if (visibility != pCell->Visibility)
			{
				pCell->Visibility = visibility;
				ShowChange(pCell);
			}
		}
	}
}

// Before the sidebar is drawn, which is told whether it has to be drawn completely.
DEFINE_HOOK(0x4F44EE, GScreenClass_Render_RedrawSidebar, 0x6)
{
	if (FastRedrawsImpl::RadarRequested)
	{
		FastRedrawsImpl::RadarRequested = false;
		reinterpret_cast<void(__thiscall*)(MapClass*)>(FastRedrawsImpl::UpdateRadar)(&MapClass::Instance);
	}

	if (FastRedrawsImpl::SidebarRequested)
	{
		FastRedrawsImpl::SidebarRequested = false;
		R->Stack8(STACK_OFFSET(0x20, -0x4), 1);
	}

	return 0;
}

void FastRedraws::Install()
{
	using namespace FastRedrawsImpl;

	const auto isBranch = [](DWORD address, byte opcode, DWORD target)
	{
		return *reinterpret_cast<const byte*>(address) == opcode && address + 5 + *reinterpret_cast<const DWORD*>(address + 1) == target;
	};

	if (isBranch(CreateGapCall, 0xE8, RequestRedraw) && isBranch(DeleteGapCall, 0xE8, RequestRedraw))
	{
		Patch::Apply_CALL(CreateGapCall, &GapChanged);
		Patch::Apply_CALL(DeleteGapCall, &GapChanged);
	}
	else
	{
		Debug::Log("[FastRedraws] The code for gap generators is not as expected and is not replaced.\n");
	}

	if (isBranch(CreateGapRadarCall, 0xE8, UpdateRadar) && isBranch(DeleteGapRadarCall, 0xE8, UpdateRadar))
	{
		Patch::Apply_CALL(CreateGapRadarCall, &RequestRadar);
		Patch::Apply_CALL(DeleteGapRadarCall, &RequestRadar);
	}

	if (isBranch(RadarLostCall, 0xE8, RequestRedraw))
		Patch::Apply_CALL(RadarLostCall, &RedrawSidebar);

	if (AresHelper::AresVersion == AresHelper::Version::Ares30p)
	{
		const DWORD jump = AresHelper::AresBaseAddress + AresRadarLostJump;

		if (isBranch(jump, 0xE9, AresHelper::AresBaseAddress + AresRequestRedraw))
			Patch::Apply_LJMP(jump, &RedrawSidebar);
		else
			Debug::Log("[FastRedraws] The code for lost radars is not as expected and is not replaced.\n");
	}

	if (isBranch(ShroudCheckImpl::CheckCall, 0xE8, ShroudCheckImpl::CheckOriginal))
		Patch::Apply_CALL(ShroudCheckImpl::CheckCall, &ShroudCheckImpl::Check);

	Debug::Log("[FastRedraws] Installed.\n");
}
