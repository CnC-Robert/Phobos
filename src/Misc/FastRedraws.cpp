#include "FastRedraws.h"

#include <BuildingClass.h>
#include <HouseClass.h>
#include <MapClass.h>
#include <TacticalClass.h>

#include <Utilities/AresHelper.h>
#include <Utilities/Debug.h>
#include <Utilities/Macro.h>
#include <Utilities/Patch.h>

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

	Debug::Log("[FastRedraws] Installed.\n");
}
