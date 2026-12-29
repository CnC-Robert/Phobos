#include "FastGameLogic.h"

#include <AircraftClass.h>
#include <AStarClass.h>
#include <BuildingClass.h>
#include <CellClass.h>
#include <FootClass.h>
#include <HouseClass.h>
#include <MapClass.h>
#include <TeamClass.h>
#include <TubeClass.h>
#include <UnitClass.h>

#include <Utilities/Debug.h>
#include <Utilities/Patch.h>

#include <algorithm>
#include <vector>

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

// When a unit cannot find a way with the usual search, the game tries again without the rough route over the map that
// normally guides it. If there is no way at all, that visits every cell the unit can get to, which takes milliseconds
// and is repeated for as long as the unit keeps its order. Most of the time the destination is walled in. So this first
// looks from the destination backwards. If that runs into a dead end before it gets to the unit, there is no way and
// the search of the original can be skipped. In all other cases the original does its work as before.
// The outcome has to be exactly the same, so this follows the rules of the original for going from one cell to the next,
// and allows a step whenever the original might. It only asks the unit which cells it can enter, which changes nothing.
namespace PathSearch
{
	constexpr DWORD FindPathCall = 0x42CC02;
	constexpr DWORD FindPathRegular = 0x429A90;

	constexpr int DirectionCount = 8;
	constexpr int BridgeHeight = 4;
	constexpr int MaxPlaces = 128; // to look at before leaving it to the original
	constexpr int MaxChecks = 1024;

	// A cell can be visited on the ground and on a bridge over it.
	struct Place
	{
		CellClass** Slot;
		int Height;
	};

	Place Places[MaxPlaces];
	int PlaceCount;
	int Checks;

	bool HasBridge(const CellClass* pCell)
	{
		return (static_cast<DWORD>(pCell->Flags) & static_cast<DWORD>(CellFlags::BridgeHead)) != 0;
	}

	// The height at which the original arrives in a cell, see 0x42A460.
	int GetArrivalHeight(const CellClass* pTo, const CellClass* pFrom, int fromHeight)
	{
		const int level = pTo->Level;

		if (!HasBridge(pTo))
			return level;

		const bool onBridge = HasBridge(pFrom)
			? fromHeight == pFrom->Level + BridgeHeight
			: std::abs(level - fromHeight + BridgeHeight - 1) <= 1;

		return onBridge ? level + BridgeHeight : level;
	}

	bool IsKnown(CellClass** pSlot, int height)
	{
		for (int i = 0; i < PlaceCount; ++i)
		{
			if (Places[i].Slot == pSlot && Places[i].Height == height)
				return true;
		}

		return false;
	}

	bool IsUnreachable(const AStarClass* pThis, const CellStruct& from, const CellStruct& to, FootClass* pFoot)
	{
		const auto& cells = MapClass::Instance.Cells;
		const auto getSlot = [&cells](const CellStruct& cell) -> CellClass**
		{
			const int index = cell.X + (cell.Y << 9);
			return index >= 0 && index < cells.Capacity ? &cells.Items[index] : nullptr;
		};

		const auto pStart = getSlot(from);
		const auto pGoal = getSlot(to);

		// The last one is what the original uses as the other end of a tunnel that is not there.
		if (!pStart || !pGoal || !*pStart || !*pGoal || pStart == pGoal || *reinterpret_cast<CellClass**>(0x89C2E0))
			return false;

		const auto offsets = reinterpret_cast<const int*>(0x7E3774); // from a cell to the next one in each direction
		const auto what = pFoot->WhatAmI();
		const int goalHeight = (*pGoal)->Level + (what != AbstractType::Aircraft && HasBridge(*pGoal) ? BridgeHeight : 0);
		// The original also accepts a path that ends next to a destination that cannot be entered, except for these.
		const bool mustEnter = what == AbstractType::Unit && static_cast<UnitClass*>(pFoot)->Type->Passive;

		PlaceCount = 0;
		Checks = 0;

		// Adds all places from which the unit can get to this one. Fails if the unit itself is there, or if it takes too long.
		const auto addSources = [&](CellClass** pSlot, int height, bool isGoal)
		{
			const auto pCell = *pSlot;

			for (const auto pTube : TubeClass::Array)
			{
				if (pTube->ExitCell == pCell->MapCoords)
					return false;
			}

			for (int direction = 0; direction < DirectionCount; ++direction)
			{
				const auto pSource = pSlot - offsets[direction];

				if (pSource < cells.Items || pSource >= cells.Items + cells.Capacity || !*pSource)
					continue;

				const auto pSourceCell = *pSource;
				const bool isStart = pSource == pStart;
				// The unit itself can be at either height, whatever the cell looks like.
				const int heights = isStart || HasBridge(pSourceCell) ? 2 : 1;

				for (int i = 0; i < heights; ++i)
				{
					const int sourceHeight = pSourceCell->Level + i * BridgeHeight;

					if (!isStart && IsKnown(pSource, sourceHeight))
						continue;

					const bool arrives = isStart || GetArrivalHeight(pCell, pSourceCell, sourceHeight) == height;
					const bool isNextToGoal = isGoal && !mustEnter && (isStart || std::abs(sourceHeight - goalHeight) <= 1);

					if (!arrives && !isNextToGoal)
						continue;

					if (++Checks > MaxChecks)
						return false;

					const bool canEnter = pFoot->IsCellOccupied(pCell, static_cast<FacingType>(direction), sourceHeight,
						pSourceCell, pThis->UseLocomotorEnterCheck) < Move::No;

					if (canEnter ? !arrives : !isNextToGoal)
						continue;

					if (isStart || PlaceCount >= MaxPlaces)
						return false;

					Places[PlaceCount++] = { pSource, sourceHeight };
				}
			}

			return true;
		};

		if (!addSources(pGoal, goalHeight, true))
			return false;

		for (int i = 0; i < PlaceCount; ++i)
		{
			if (!addSources(Places[i].Slot, Places[i].Height, false))
				return false;
		}

		return true;
	}

	PathFinderData* __fastcall Find(AStarClass* pThis, void*, const CellStruct* pFrom, const CellStruct* pTo,
		FootClass* pFoot, FacingType* pDirections, int maxSteps, bool useHierarchy)
	{
		// With the rough route, the game uses the point where the search got stuck to find another one.
		if (!useHierarchy && IsUnreachable(pThis, *pFrom, *pTo, pFoot))
		{
			// The original marks the cells of units in front before the search and clears them again after it. If there are
			// none it also stops avoiding them.
			if (pThis->FindMode != AStarClass::ObstacleAvoidanceType::None)
				pThis->ApplyPathCollisionAvoidance(pFoot);

			if (pThis->FindMode != AStarClass::ObstacleAvoidanceType::None)
				pThis->ApplyPathCollisionAvoidance(pFoot);

			return nullptr;
		}

		return pThis->FindPathRegular(*pFrom, *pTo, pFoot, pDirections, maxSteps, useHierarchy);
	}
}

// To attack something out of range, a unit tries many places around the target. For each of them, the original looks for
// a rough route over the zones of the map, from there to the target and from the unit to there. If the target cannot be
// reached it does that for every place, although most of them are in the same few zones. The outcome only depends on the
// zones, the unit and the threat its owner sees in each part of the map. None of that changes while a unit is looking,
// so every route has to be calculated only once.
namespace ApproachRoutes
{
	constexpr DWORD GetRouteLength = 0x42D170;
	constexpr DWORD GetRouteLengthCalls[] = { 0x4D679E, 0x4D684A };
	constexpr DWORD FindRouteCall = 0x42D222;
	constexpr DWORD FindRouteOriginal = 0x42C290;
	constexpr DWORD ThreatCheck = 0x42C563;
	constexpr byte ThreatCheckOriginal[] = { 0x84, 0xC0, 0x89, 0x54, 0x24, 0x54, 0x74, 0x33 };

	constexpr int LevelCount = 3;
	constexpr int MaxRoutes = 64;

	struct SubzoneIDs
	{
		WORD Levels[LevelCount];

		bool operator==(const SubzoneIDs&) const = default;
	};

	// Everything that is used of a route to calculate its length.
	struct Route
	{
		SubzoneIDs From;
		SubzoneIDs To;
		int MovementZone;
		bool Found;
		int Count;
		WORD Ends[4]; // the first two and the last two zones
	};

	Route Routes[MaxRoutes];
	int RouteCount = 0;
	bool Enabled = false;

	using FindRouteFunction = bool(__thiscall*)(AStarClass*, const CellStruct*, const CellStruct*, int, FootClass*);
	using GetRouteLengthFunction = int(__thiscall*)(AStarClass*, const CellStruct*, const CellStruct*, FootClass*, bool, bool, int);

	SubzoneIDs GetSubzones(const CellStruct& cell)
	{
		const int index = reinterpret_cast<int(__thiscall*)(const MapClass*, const CellStruct*)>(0x56D3F0)(&MapClass::Instance, &cell);
		return *reinterpret_cast<const SubzoneIDs*>(*reinterpret_cast<const byte* const*>(0x87F858) + index * 10);
	}

	int& GetCount(AStarClass* pThis)
	{
		return *reinterpret_cast<int*>(reinterpret_cast<byte*>(pThis) + 0xC74);
	}

	WORD* GetZones(AStarClass* pThis)
	{
		return reinterpret_cast<WORD*>(reinterpret_cast<byte*>(pThis) + 0xBC);
	}

	bool __fastcall FindRoute(AStarClass* pThis, void*, const CellStruct* pFrom, const CellStruct* pTo, int movementZone, FootClass* pFoot)
	{
		const auto original = reinterpret_cast<FindRouteFunction>(FindRouteOriginal);

		if (!Enabled)
			return original(pThis, pFrom, pTo, movementZone, pFoot);

		const auto from = GetSubzones(*pFrom);
		const auto to = GetSubzones(*pTo);

		for (int i = 0; i < RouteCount; ++i)
		{
			const auto& route = Routes[i];

			if (route.From == from && route.To == to && route.MovementZone == movementZone)
			{
				if (route.Found)
				{
					const auto pZones = GetZones(pThis);
					GetCount(pThis) = route.Count;
					pZones[0] = route.Ends[0];

					if (route.Count > 1)
					{
						pZones[1] = route.Ends[1];
						pZones[route.Count - 2] = route.Ends[2];
						pZones[route.Count - 1] = route.Ends[3];
					}
				}

				return route.Found;
			}
		}

		const bool found = original(pThis, pFrom, pTo, movementZone, pFoot);

		if (RouteCount < MaxRoutes)
		{
			auto& route = Routes[RouteCount++];
			route = { from, to, movementZone, found };

			if (found)
			{
				const auto pZones = GetZones(pThis);
				route.Count = GetCount(pThis);
				route.Ends[0] = pZones[0];

				if (route.Count > 1)
				{
					route.Ends[1] = pZones[1];
					route.Ends[2] = pZones[route.Count - 2];
					route.Ends[3] = pZones[route.Count - 1];
				}
			}
		}

		return found;
	}

	int __fastcall GetLength(AStarClass* pThis, void*, const CellStruct* pFrom, const CellStruct* pTo, FootClass* pFoot,
		bool fromBridge, bool toBridge, int movementZone)
	{
		Enabled = true;
		const int length = reinterpret_cast<GetRouteLengthFunction>(GetRouteLength)(pThis, pFrom, pTo, pFoot, fromBridge, toBridge, movementZone);
		Enabled = false;
		return length;
	}

	// The original calculates the threat for every neighbor of a zone, and only then finds out that the unit cannot go
	// there at all, or that the neighbor is not part of the route found on the level above. This does those checks first.
	__declspec(naked) void CheckBeforeThreat()
	{
		__asm
		{
			mov [esp + 54h], edx
			mov ecx, [esp + 58h]
			cmp dword ptr [ecx + edx * 4], 1
			jne skip
			cmp byte ptr [esp + 12h], 0
			jne allowed
			cmp edx, 1
			je allowed
			mov ecx, [esp + 44h]
			mov ecx, [ecx + esi * 4]
			cmp ecx, [edi + 28h]
			jne skip
		allowed:
			test al, al
			jz noThreat
			mov eax, 42C56Bh
			jmp eax
		noThreat:
			mov eax, 42C59Eh
			jmp eax
		skip:
			mov eax, 42C726h
			jmp eax
		}
	}
}

// An aircraft that loses its airfield or is shot down looks for the nearest building of its owner that has a free place
// close to it. The original searches for a place each time it finds a building that is nearer than those before it. Such
// a search can take a millisecond, and longest where there is none. This starts with the nearest building instead, so the
// first place found is the result. Places only depend on the map and the current frame, so the order does not matter.
namespace NearestDock
{
	constexpr DWORD Find = 0x41A160;
	constexpr byte Expected[] = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8, 0x83, 0xEC, 0x50, 0x53, 0x55, 0x56, 0x57, 0x8B, 0xF9 };

	struct Candidate
	{
		int Distance;
		int Index;
		TechnoClass* Techno;

		// The first one of those at the same distance is used.
		bool operator<(const Candidate& other) const
		{
			return this->Distance != other.Distance ? this->Distance > other.Distance : this->Index > other.Index;
		}
	};

	std::vector<Candidate> Candidates;

	int GetDistance(TechnoClass* pFrom, TechnoClass* pTo)
	{
		const auto to = pTo->GetCoords();
		const auto from = pFrom->GetCoords();
		const CoordStruct difference = { from.X - to.X, from.Y - to.Y, from.Z - to.Z };
		return reinterpret_cast<int(__thiscall*)(const CoordStruct*)>(0x41C380)(&difference);
	}

	// Whether the search below finds anything. It checks every cell at most 31 cells away if it does not, which happens for
	// each building without a way out next to it. The zone of a cell has to be the right one and is quick to look up, so that
	// comes first here.
	bool HasPlace(const CellStruct& position, int zone, int size)
	{
		auto& map = MapClass::Instance;
		const auto pZones = map.MovementZoneIds[static_cast<int>(MovementZone::Normal)];
		const int rowSize = map.MapRect.Width + map.MapRect.Height + 1;
		const int range = std::min(map.MapRect.Width + map.MapRect.Height, 32) - 1;

		for (int y = position.Y - range; y <= position.Y + range; ++y)
		{
			for (int x = position.X - range; x <= position.X + range; ++x)
			{
				CellStruct cell = { static_cast<short>(x), static_cast<short>(y) };
				const int index = std::clamp(cell.X + cell.Y * rowSize, 0, map.ZoneCellCount - 1);

				if (pZones[map.LevelAndPassability[index].ZoneArrayIndex] != zone)
					continue;

				if (reinterpret_cast<bool(__thiscall*)(MapClass*, CellClass*, bool)>(0x578540)(&map, map.GetCellAt(cell), true)
					&& reinterpret_cast<bool(__stdcall*)(CellStruct*, int, int, SpeedType, int, MovementZone, int, bool, bool)>(0x56E7C0)
						(&cell, size, size, SpeedType::Foot, zone, MovementZone::Normal, -1, false, false))
				{
					return true;
				}
			}
		}

		return false;
	}

	CellStruct FindPlace(const CellStruct& position, int size)
	{
		auto& map = MapClass::Instance;
		const int zone = map.GetMovementZoneType(position, MovementZone::Normal, false);

		// These two mean that any zone will do.
		if (zone != -1 && zone != 0xFFFF && !HasPlace(position, zone, size))
			return *reinterpret_cast<const CellStruct*>(0xABD480); // what the search returns as well

		return map.NearByLocation(position, SpeedType::Foot, zone, MovementZone::Normal, false, size, size, false, false, false, true, CellStruct::Empty, false, false);
	}

	// Returns the distance to the nearest one with a free place, or -1 if there is none.
	int FindNearest(CellStruct& place, int size)
	{
		std::make_heap(Candidates.begin(), Candidates.end());

		while (!Candidates.empty())
		{
			std::pop_heap(Candidates.begin(), Candidates.end());
			const auto nearest = Candidates.back();
			Candidates.pop_back();
			const auto found = FindPlace(nearest.Techno->GetMapCoords(), size);

			if (found != *reinterpret_cast<const CellStruct*>(0x889E68))
			{
				place = found;
				return nearest.Distance;
			}
		}

		return -1;
	}

	CellClass* __fastcall FindNearestDock(AircraftClass* pThis)
	{
		auto& map = MapClass::Instance;
		CellStruct place = CellStruct::Empty;
		Candidates.clear();

		if (pThis->Type->Dock.Count > 0)
		{
			const auto pDock = pThis->Type->Dock.Items[0];
			const auto& buildings = pThis->Owner->Buildings;

			for (int i = 0; i < buildings.Count; ++i)
			{
				const auto pBuilding = buildings.Items[i];

				if (!pBuilding || pBuilding->InLimbo)
					continue;

				const int distance = GetDistance(pThis, pBuilding);
				Candidates.push_back({ pBuilding->Type == pDock ? distance / 4 : distance, i, pBuilding });
			}

			const int distance = FindNearest(place, 3);

			if (distance != -1)
				return map.GetCellAt(distance < 256 ? FindPlace(pThis->GetMapCoords(), 1) : place);
		}

		Candidates.clear();
		const auto& objects = ObjectClass::Array;

		for (int i = 0; i < objects.Count; ++i)
		{
			const auto pTechno = abstract_cast<TechnoClass*, true>(objects.Items[i]);

			if (pTechno && !pTechno->InLimbo && pTechno->Owner == pThis->Owner && pTechno != pThis)
				Candidates.push_back({ GetDistance(pThis, pTechno), i, pTechno });
		}

		if (FindNearest(place, 1) != -1)
			return map.GetCellAt(place);

		return map.GetCellAt(pThis->Location);
	}
}

// Each time a wall is placed or destroyed, the game divides the whole map into zones again. A piece of wall changes several
// cells and asks for that more than once, usually with nothing changed in between. The zones only depend on the
// passability and height of the cells and on the bridges. If those and the zones are still the same as after the last time
// in this frame, it is skipped.
namespace ZoneUpdate
{
	constexpr DWORD Update = 0x56C510;
	constexpr DWORD Calls[] = { 0x56D516, 0x56D659 };

	std::vector<CellLevelPassabilityStruct> LastCells;
	std::vector<ZoneConnectionClass> LastConnections;
	const void* LastZones[13];
	int LastFrame = -1;
	int LastResult = 0;

	template <typename T>
	bool IsSame(const std::vector<T>& last, const T* pItems, int count)
	{
		return static_cast<int>(last.size()) == count && !memcmp(last.data(), pItems, count * sizeof(T));
	}

	int __fastcall UpdateOnce(MapClass* pMap)
	{
		static_assert(sizeof(LastZones) == sizeof(pMap->MovementZoneIds));
		const auto pConnections = &pMap->ZoneConnections;

		if (LastFrame == Unsorted::CurrentFrame
			&& !memcmp(LastZones, pMap->MovementZoneIds, sizeof(LastZones))
			&& IsSame(LastConnections, pConnections->Items, pConnections->Count)
			&& IsSame(LastCells, pMap->LevelAndPassability, pMap->ZoneCellCount))
		{
			return LastResult;
		}

		LastResult = reinterpret_cast<int(__thiscall*)(MapClass*)>(Update)(pMap);
		LastFrame = Unsorted::CurrentFrame;
		memcpy(LastZones, pMap->MovementZoneIds, sizeof(LastZones));
		LastConnections.assign(pConnections->Items, pConnections->Items + pConnections->Count);
		LastCells.assign(pMap->LevelAndPassability, pMap->LevelAndPassability + pMap->ZoneCellCount);
		return LastResult;
	}
}

void FastGameLogic::ForgetApproachRoutes()
{
	ApproachRoutes::RouteCount = 0;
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

	if (*reinterpret_cast<const byte*>(PathSearch::FindPathCall) == 0xE8
		&& PathSearch::FindPathCall + 5 + *reinterpret_cast<const DWORD*>(PathSearch::FindPathCall + 1) == PathSearch::FindPathRegular)
	{
		Patch::Apply_CALL(PathSearch::FindPathCall, &PathSearch::Find);
	}
	else
	{
		Debug::Log("[FastGameLogic] The call of the path search is not as expected and is not replaced.\n");
	}

	const auto isCall = [](DWORD address, DWORD target)
	{
		return *reinterpret_cast<const byte*>(address) == 0xE8 && address + 5 + *reinterpret_cast<const DWORD*>(address + 1) == target;
	};

	if (isCall(ApproachRoutes::FindRouteCall, ApproachRoutes::FindRouteOriginal)
		&& isCall(ApproachRoutes::GetRouteLengthCalls[0], ApproachRoutes::GetRouteLength)
		&& isCall(ApproachRoutes::GetRouteLengthCalls[1], ApproachRoutes::GetRouteLength)
		&& matches(ApproachRoutes::ThreatCheck, ApproachRoutes::ThreatCheckOriginal))
	{
		Patch::Apply_CALL(ApproachRoutes::FindRouteCall, &ApproachRoutes::FindRoute);

		for (const auto call : ApproachRoutes::GetRouteLengthCalls)
			Patch::Apply_CALL(call, &ApproachRoutes::GetLength);

		Patch::Apply_LJMP(ApproachRoutes::ThreatCheck, &ApproachRoutes::CheckBeforeThreat);
	}
	else
	{
		Debug::Log("[FastGameLogic] The code for approaching a target is not as expected and is not replaced.\n");
	}

	if (matches(NearestDock::Find, NearestDock::Expected))
		Patch::Apply_LJMP(NearestDock::Find, &NearestDock::FindNearestDock);
	else
		Debug::Log("[FastGameLogic] The code for finding the nearest dock is not as expected and is not replaced.\n");

	if (isCall(ZoneUpdate::Calls[0], ZoneUpdate::Update) && isCall(ZoneUpdate::Calls[1], ZoneUpdate::Update))
	{
		for (const auto call : ZoneUpdate::Calls)
			Patch::Apply_CALL(call, &ZoneUpdate::UpdateOnce);
	}

	Debug::Log("[FastGameLogic] Installed.\n");
}
