#include "FastGameLogic.h"

#include <CellClass.h>
#include <FootClass.h>
#include <MapClass.h>
#include <TeamClass.h>

#include <Utilities/Debug.h>
#include <Utilities/Patch.h>

#include <xmmintrin.h>

// The game asks for the height of the ground at a position many thousands of times per frame, mostly to find out whether
// a unit is in the air. The original calculates it with slow floating point code, even on flat ground.
// The game state depends on the result, so it has to be exactly the same for every position. It is: all values are whole
// numbers divided by 256, so nothing is rounded before the end. Anything unexpected is left to the original code.
namespace FloorHeight
{
	constexpr DWORD CellGetFloorHeight = 0x47B3A0;
	constexpr DWORD MapGetCellFloorHeight = 0x578080;

	constexpr byte CellOriginal[] = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8 };
	constexpr byte MapOriginal[] = { 0x83, 0xEC, 0x08, 0x8B, 0x4C, 0x24, 0x0C };

	// The table of the original, which it fills when it is called for the first time.
	struct SlopePlane
	{
		double X;
		double Y;
		double Base;
		double Max;
		double Offset;
	};
	static_assert(sizeof(SlopePlane) == 0x28);

	// The same in units of 1/256.
	struct Slope
	{
		int X;
		int Y;
		int Base;
		int Max;
	};

	constexpr int SlopeCount = 20;
	Slope Slopes[SlopeCount];
	bool Ready = false;

	__declspec(naked) int __fastcall Original(const CellClass*, void*, const Point2D*)
	{
		__asm
		{
			push ebp
			mov ebp, esp
			and esp, 0FFFFFFF8h
			mov eax, 47B3A6h
			jmp eax
		}
	}

	void Prepare()
	{
		// Bit 2 is set when the original has filled its table.
		if (!(*reinterpret_cast<const byte*>(0x89E770) & 4))
			return;

		const auto planes = reinterpret_cast<const SlopePlane*>(0x81C900);
		const int height = *reinterpret_cast<const int*>(0x89E7C0);

		for (int i = 0; i < SlopeCount; ++i)
		{
			const auto& plane = planes[i];
			Slopes[i] =
			{
				static_cast<int>(plane.X * height),
				static_cast<int>(plane.Y * height),
				static_cast<int>((plane.Base + plane.Offset) * 256),
				static_cast<int>(plane.Max * 256)
			};
		}

		Ready = true;
	}

	__forceinline int Get(const CellClass* pCell, const Point2D* pCoords)
	{
		const int level = pCell->Level;
		const int slope = pCell->SlopeIndex;

		if (!Ready || level < 0 || slope > SlopeCount)
		{
			const int result = Original(pCell, nullptr, pCoords);

			if (!Ready)
				Prepare();

			return result;
		}

		const int height = level * *reinterpret_cast<const int*>(0x89E7C0);

		if (!slope)
			return height;

		const auto& plane = Slopes[slope - 1];
		const int value = (pCoords->X & 0xFF) * plane.X + (pCoords->Y & 0xFF) * plane.Y + plane.Base;
		return height + (Math::min(Math::max(value, 0), plane.Max) >> 8);
	}

	int __fastcall FromCell(const CellClass* pThis, void*, const Point2D* pCoords)
	{
		return Get(pThis, pCoords);
	}

	int __fastcall FromMap(MapClass* pThis, void*, const CoordStruct* pCoords)
	{
		// The original reads the cells of the one map there is and does not use the pointer it is given.
		const CellStruct cell { static_cast<short>(pCoords->X / 256), static_cast<short>(pCoords->Y / 256) };
		const int index = pCoords->X / 256 + ((pCoords->Y / 256) << 9);
		const auto& cells = MapClass::Instance.Cells;
		CellClass* pCell = index >= 0 && index < cells.Capacity ? cells.Items[index] : nullptr;

		if (!pCell)
		{
			pCell = &MapClass::InvalidCell;
			pCell->MapCoords = cell;
		}

		const Point2D coords { pCoords->X, pCoords->Y };
		return Get(pCell, &coords);
	}
}

// Objects are kept sorted from the back to the front of the screen. When one is added, the original goes through the list
// to find its place, and calculates the position of the new object again for every object it passes.
namespace SortedLayer
{
	constexpr DWORD AddSorted = 0x551A90;
	constexpr byte Expected[] = { 0x56, 0x8B, 0xF1, 0x8B, 0x4E, 0x08 };

	int __fastcall Add(LayerClass* pThis, void*, ObjectClass* pObject)
	{
		if (pThis->Count >= pThis->Capacity)
		{
			if ((!pThis->IsAllocated && pThis->Capacity)
				|| pThis->CapacityIncrement <= 0
				|| !pThis->SetCapacity(pThis->Capacity + pThis->CapacityIncrement, nullptr))
			{
				return 0;
			}
		}

		const auto items = pThis->Items;
		const int count = pThis->Count;
		int index = 0;

		if (count > 0)
		{
			constexpr int Ahead = 4;
			const int value = pObject->GetYSort();

			for (; index < count; ++index)
			{
				if (index + Ahead < count)
				{
					const auto pAhead = items[index + Ahead];
					_mm_prefetch(reinterpret_cast<const char*>(pAhead), _MM_HINT_T0);
					_mm_prefetch(reinterpret_cast<const char*>(&pAhead->Location), _MM_HINT_T0);
				}

				if (items[index]->GetYSort() > value)
					break;
			}
		}

		memmove(items + index + 1, items + index, (count - index) * sizeof(ObjectClass*));
		items[index] = pObject;
		++pThis->Count;
		return 1;
	}
}

// AI teams look for the closest unit they can recruit. The original calculates the distance to every unit on the map
// first, and only then finds out that most of them belong to other players, which can never be recruited.
namespace TeamRecruits
{
	constexpr DWORD DistanceSquared = 0x5F6560;

	// Replaces the calls that calculate the distance. The unit is in ECX, the team in EDI and the only argument on the
	// stack. Units of other players continue at the given address, with the next unit. Inline assembler does not take
	// constants or template arguments as numbers, so the addresses have to be written out.
#define RECRUIT_DISTANCE(next) \
	__asm { mov eax, [edi + TeamClass::Owner] } \
	__asm { cmp eax, [ecx + FootClass::Owner] } \
	__asm { jne skip } \
	__asm { mov eax, 5F6560h } \
	__asm { jmp eax } \
	__asm { skip: } \
	__asm { add esp, 8 } \
	__asm { mov eax, next } \
	__asm { jmp eax }

	__declspec(naked) void GetInfantryDistance()
	{
		RECRUIT_DISTANCE(6EAC06h)
	}

	__declspec(naked) void GetAircraftDistance()
	{
		RECRUIT_DISTANCE(6EACD1h)
	}

	__declspec(naked) void GetVehicleDistance()
	{
		RECRUIT_DISTANCE(6EADB3h)
	}

#undef RECRUIT_DISTANCE

	struct Loop
	{
		DWORD Call;
		void(*Replacement)();
	};

	constexpr Loop Loops[] =
	{
		{ 0x6EABCB, &GetInfantryDistance },
		{ 0x6EAC96, &GetAircraftDistance },
		{ 0x6EAD4B, &GetVehicleDistance }
	};
}

void FastGameLogic::Install()
{
	const auto matches = [](DWORD address, const auto& expected)
	{
		return !memcmp(reinterpret_cast<const void*>(address), expected, sizeof(expected));
	};

	if (matches(FloorHeight::CellGetFloorHeight, FloorHeight::CellOriginal)
		&& matches(FloorHeight::MapGetCellFloorHeight, FloorHeight::MapOriginal))
	{
		Patch::Apply_LJMP(FloorHeight::CellGetFloorHeight, &FloorHeight::FromCell);
		Patch::Apply_LJMP(FloorHeight::MapGetCellFloorHeight, &FloorHeight::FromMap);
	}
	else
	{
		Debug::Log("[FastGameLogic] The code for the floor height is not as expected and is not replaced.\n");
	}

	if (matches(SortedLayer::AddSorted, SortedLayer::Expected))
		Patch::Apply_LJMP(SortedLayer::AddSorted, &SortedLayer::Add);
	else
		Debug::Log("[FastGameLogic] The code for sorted layers is not as expected and is not replaced.\n");

	for (const auto& loop : TeamRecruits::Loops)
	{
		if (*reinterpret_cast<const byte*>(loop.Call) == 0xE8
			&& loop.Call + 5 + *reinterpret_cast<const DWORD*>(loop.Call + 1) == TeamRecruits::DistanceSquared)
		{
			Patch::Apply_CALL(loop.Call, loop.Replacement);
		}
		else
		{
			Debug::Log("[FastGameLogic] The call at 0x%X is not as expected and is not replaced.\n", loop.Call);
		}
	}

	Debug::Log("[FastGameLogic] Installed.\n");
}
