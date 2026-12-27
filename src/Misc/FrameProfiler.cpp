#include "FrameProfiler.h"
#include "FastBlitters.h"
#include "FastOreSparkles.h"
#include "ThreadedDrawing.h"

#include <BulletClass.h>
#include <CRC.h>
#include <Drawing.h>
#include <FactoryClass.h>
#include <Surface.h>
#include <FootClass.h>
#include <HouseClass.h>
#include <ScenarioClass.h>
#include <TacticalClass.h>
#include <TeamClass.h>
#include <Unsorted.h>

#include <Utilities/Debug.h>
#include <Utilities/Patch.h>

#include <cstdio>
#include <intrin.h>
#include <iterator>
#include <share.h>
#include <utility>

// Splits the time of every game frame into categories and reports it on screen and in a CSV file.
// Time is exclusive: a nested scope pauses the enclosing one, so the categories add up to the frame.
namespace FrameProfilerImpl
{
	enum class Category
	{
		Other,      // everything not covered below: input, network, sound, cleanup
		Logic,      // LogicClass::Update
		Ground,     // tiles, overlays, smudges, shroud, fog
		Objects,    // per-object draw code, without the pixel work
		SpritePixels,
		VoxelPixels,
		VoxelBuild, // rasterizing voxels that were not in the voxel cache
		MapCopy,    // copy of the finished ground image to the frame, done in full for every frame
		Lines,      // lasers, electric bolts, trails, radiation beams, spotlights
		OreSparkles, // sparkling ore and water, which checks every visible cell
		EffectsSetup,  // rest of the tactical view, by the part of the frame it runs in: before the first pass
		EffectsScroll, // first pass, which moves the ground image when the view scrolls
		EffectsGround, // second pass, without the ground itself and the map copy. Includes the sidebar when spectating
		Effects,       // third pass: everything else drawn over the objects, such as selections and timers
		Sidebar,    // sidebar, radar and top bar
		Interface,  // rest of the screen: messages, tooltips
		Present,    // copy to the primary surface, including any wait in the DirectDraw wrapper
		Wait,       // frame limiter, including the extra redraws done while waiting
		Profiler,   // drawing the overlay
		Count
	};

	enum class Counter
	{
		None,
		Pauses,
		Draws,
		Sprites,
		Voxels,
		VoxelBuilds,
		CacheFlushes,
		Count
	};

	constexpr size_t CategoryCount = static_cast<size_t>(Category::Count);
	constexpr size_t CounterCount = static_cast<size_t>(Counter::Count);

	constexpr const char* CategoryColumns[] =
	{
		"other_ms", "logic_ms", "ground_ms", "objects_ms", "sprite_pixels_ms", "voxel_pixels_ms",
		"voxel_build_ms", "map_copy_ms", "lines_ms", "ore_sparkles_ms", "effects_setup_ms", "effects_scroll_ms", "effects_ground_ms", "effects_ms",
		"sidebar_ms", "interface_ms", "present_ms", "wait_ms", "profiler_ms"
	};
	static_assert(std::size(CategoryColumns) == CategoryCount);

	struct Totals
	{
		unsigned __int64 Time[CategoryCount] {};
		unsigned int Counts[CounterCount] {};
		unsigned __int64 Longest = 0;
		unsigned int Frames = 0;

		unsigned __int64 Sum() const
		{
			unsigned __int64 sum = 0;
			for (const auto time : this->Time)
				sum += time;
			return sum;
		}
	};

	constexpr DWORD ReportInterval = 1000; // ms
	constexpr double LongestFrame = 1000.0; // ms, anything longer is a dialog or a loading pause
	constexpr size_t LineCount = 17;

	Totals CurrentFrame;
	Totals Window;
	Category Active = Category::Other;
	unsigned __int64 LastStamp = 0;
	bool FrameStarted = false;
	DWORD GameThread = 0;

	unsigned __int64 FirstStamp = 0;
	LARGE_INTEGER FirstCounter {};
	LARGE_INTEGER CounterFrequency {};
	DWORD WindowStart = 0;

	FILE* Output = nullptr;
	FILE* SpriteOutput = nullptr;
	wchar_t Lines[LineCount][64] {};
	bool HasReport = false;
	bool CompareFastSprites = false;
	bool CompareFastOreSparkles = false;
	bool CompareThreadedDrawing = false;
	bool SyncCheck = false;
	unsigned int PictureChecksum = 0;
	unsigned int Reports = 0;

	void Switch(Category category)
	{
		const auto now = __rdtsc();
		CurrentFrame.Time[static_cast<size_t>(Active)] += now - LastStamp;
		LastStamp = now;
		Active = category;
	}

	class Scope
	{
	public:
		explicit Scope(Category category) : Previous(Active), Entered(Active != Category::Wait)
		{
			// Redraws done while waiting for the next frame use spare time and must not count as rendering.
			if (this->Entered)
				Switch(category);
		}

		~Scope()
		{
			if (this->Entered)
				Switch(this->Previous);
		}

		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		Category Previous;
		bool Entered;
	};

	bool InTacticalView()
	{
		return Active >= Category::EffectsSetup && Active <= Category::Effects;
	}

	void Count(Counter counter)
	{
		if (Active != Category::Wait)
			++CurrentFrame.Counts[static_cast<size_t>(counter)];
	}

	double GetTicksPerMillisecond()
	{
		LARGE_INTEGER counter;
		QueryPerformanceCounter(&counter);
		const double elapsed = (counter.QuadPart - FirstCounter.QuadPart) * 1000.0 / CounterFrequency.QuadPart;
		return elapsed > 0.0 ? (__rdtsc() - FirstStamp) / elapsed : 1.0;
	}

	template<typename T>
	int GetChecksum(const DynamicVectorClass<T*>& objects)
	{
		CRCEngine crc {}; // has no constructor of its own
		for (const auto pObject : objects)
		{
			if constexpr (std::is_same_v<T, TechnoClass>)
			{
				// Offline the checksum includes the player's selection, which must not count as a difference here.
				const bool selected = pObject->IsSelected;
				pObject->IsSelected = false;
				pObject->ComputeCRC(crc);
				pObject->IsSelected = selected;
			}
			else
			{
				pObject->ComputeCRC(crc);
			}
		}
		return crc();
	}

	// The game compares checksums like these between players to detect that they went out of sync. Two runs of the
	// same match must give the same values in every frame, or a change affects more than performance.
	void WriteChecksums()
	{
		const auto& random = ScenarioClass::Instance->Random;
		unsigned int state = random.Next1 * 251 + random.Next2;
		for (const auto value : random.Table)
			state = _rotl(state, 5) ^ value;

		fprintf(Output, ",%d,%d,%08X,%08X,%08X,%08X,%08X", TacticalClass::Instance->TacticalPos.X, TacticalClass::Instance->TacticalPos.Y, PictureChecksum, GetChecksum(TechnoClass::Array),
			GetChecksum(BulletClass::Array), GetChecksum(HouseClass::Array) ^ _rotl(GetChecksum(TeamClass::Array), 7) ^ _rotl(GetChecksum(FactoryClass::Array), 13), state);
	}

	// The finished tactical view, to verify that a change to the drawing code does not affect the picture.
	void UpdatePictureChecksum()
	{
		const auto pSurface = DSurface::Composite;

		if (const auto pixels = static_cast<const byte*>(pSurface->Lock(0, 0)))
		{
			const int pitch = pSurface->GetPitch();
			const auto& view = DSurface::ViewBounds;
			unsigned int checksum = 0;

			for (int y = view.Y; y < view.Y + view.Height; ++y)
			{
				const auto row = reinterpret_cast<const unsigned int*>(pixels + y * pitch);
				unsigned int sum = 0, weighted = 0;

				for (int x = view.X / 2; x < (view.X + view.Width) / 2; ++x)
				{
					sum += row[x];
					weighted += sum;
				}

				checksum = _rotl(checksum, 5) ^ (weighted * 31 + sum);
			}

			PictureChecksum = checksum;
			pSurface->Unlock();
		}
	}

	void WriteFrame(double ticksPerMs)
	{
		if (!Output)
			return;

		fprintf(Output, "%d,%.3f", Unsorted::CurrentFrame, CurrentFrame.Sum() / ticksPerMs);

		for (const auto time : CurrentFrame.Time)
			fprintf(Output, ",%.3f", time / ticksPerMs);

		const auto& counts = CurrentFrame.Counts;
		fprintf(Output, ",%u,%u,%u,%u,%u,%d,%d,%d,%d,%u,%u,%u,%.3f",
			counts[static_cast<size_t>(Counter::Draws)],
			counts[static_cast<size_t>(Counter::Sprites)],
			counts[static_cast<size_t>(Counter::Voxels)],
			counts[static_cast<size_t>(Counter::VoxelBuilds)],
			counts[static_cast<size_t>(Counter::CacheFlushes)],
			TechnoClass::Array.Count,
			FastBlitters::IsEnabled(),
			FastOreSparkles::IsEnabled(), ThreadedDrawing::IsEnabled(), ThreadedDrawing::Statistics.Recorded,
			ThreadedDrawing::Statistics.Direct, ThreadedDrawing::Statistics.Waits, ThreadedDrawing::Statistics.WaitTime / ticksPerMs);
		ThreadedDrawing::Statistics = {};

		if (SyncCheck)
			WriteChecksums();

		fputc('\n', Output);
	}

	void BuildReport(double ticksPerMs)
	{
		const double scale = 1.0 / (ticksPerMs * Window.Frames);
		auto time = [scale](Category category) { return Window.Time[static_cast<size_t>(category)] * scale; };
		auto count = [](Counter counter) { return static_cast<double>(Window.Counts[static_cast<size_t>(counter)]) / Window.Frames; };

		const double frame = Window.Sum() * scale;
		size_t line = 0;
		auto print = [&line](const wchar_t* format, auto... args) { _snwprintf_s(Lines[line++], _TRUNCATE, format, args...); };

		print(L"Frame %.2f ms (%.0f fps), worst %.2f", frame, 1000.0 / frame, Window.Longest / ticksPerMs);
		print(L"Logic %.2f", time(Category::Logic));
		print(L"Ground %.2f", time(Category::Ground));
		print(L"Object code %.2f", time(Category::Objects));
		print(L"Sprite pixels %.2f (%.0f drawn)", time(Category::SpritePixels), count(Counter::Sprites));
		print(L"Voxel pixels %.2f (%.0f drawn)", time(Category::VoxelPixels), count(Counter::Voxels));
		print(L"Voxel build %.2f (%.1f built, %u flushes)", time(Category::VoxelBuild), count(Counter::VoxelBuilds),
			Window.Counts[static_cast<size_t>(Counter::CacheFlushes)]);
		print(L"Map copy %.2f", time(Category::MapCopy));
		print(L"Ore sparkles %.2f", time(Category::OreSparkles));
		print(L"Effects %.2f, lines %.2f", time(Category::EffectsSetup) + time(Category::EffectsScroll)
			+ time(Category::EffectsGround) + time(Category::Effects), time(Category::Lines));
		print(L"Sidebar %.2f, interface %.2f", time(Category::Sidebar), time(Category::Interface));
		print(L"Present %.2f", time(Category::Present));
		print(L"Waiting %.2f", time(Category::Wait));
		print(L"Other %.2f", time(Category::Other) + time(Category::Profiler));
		print(CompareFastSprites ? L"Fast sprites %ls (comparing)" : L"Fast sprites %ls", FastBlitters::IsEnabled() ? L"on" : L"off");
		print(CompareFastOreSparkles ? L"Fast ore sparkles %ls (comparing)" : L"Fast ore sparkles %ls", FastOreSparkles::IsEnabled() ? L"on" : L"off");
		print(CompareThreadedDrawing ? L"Threaded drawing %ls (comparing)" : L"Threaded drawing %ls", ThreadedDrawing::IsEnabled() ? L"on" : L"off");
		HasReport = true;
	}

	// ---- Sprites by drawing routine ----

	struct SpriteStats
	{
		DWORD Blitter = 0; // vtable of the blitter, which identifies the routine
		bool Tinted = false;
		bool DepthShape = false; // buildings use a second shape for their depth
		bool Voxel = false;
		unsigned int Draws = 0;
		unsigned int Rows = 0;
		unsigned __int64 Pixels = 0;
		unsigned __int64 Time = 0;
	};

	SpriteStats Sprites[256];

	void AddSprite(DWORD blitter, bool tinted, bool depthShape, bool voxel, const RectangleStruct& clip, const RectangleStruct& target, unsigned __int64 time)
	{
		// The game draws nothing while paused that is worth knowing, and spare time redraws are not rendering cost.
		if (!blitter || Active == Category::Wait || CurrentFrame.Counts[static_cast<size_t>(Counter::Pauses)])
			return;

		const int width = std::min(target.X + target.Width, clip.Width) - std::max(target.X, 0);
		const int height = std::min(target.Y + target.Height, clip.Height) - std::max(target.Y, 0);
		const DWORD table = *reinterpret_cast<const DWORD*>(blitter);
		size_t index = (table >> 3) * 8 + tinted * 4 + depthShape * 2 + voxel;

		for (size_t i = 0; i < std::size(Sprites); ++i, ++index)
		{
			auto& stats = Sprites[index % std::size(Sprites)];

			if (!stats.Blitter)
			{
				stats.Blitter = table;
				stats.Tinted = tinted;
				stats.DepthShape = depthShape;
				stats.Voxel = voxel;
			}
			else if (stats.Blitter != table || stats.Tinted != tinted || stats.DepthShape != depthShape || stats.Voxel != voxel)
			{
				continue;
			}

			++stats.Draws;
			stats.Time += time;

			if (width > 0 && height > 0)
			{
				stats.Rows += height;
				stats.Pixels += static_cast<unsigned __int64>(width) * height;
			}
			return;
		}
	}

	// The game was built with RTTI, so its blitters know their names: ".?AV?$RLEBlitTransXlat@G@@"
	void GetBlitterName(DWORD table, char (&name)[64])
	{
		_snprintf_s(name, _TRUNCATE, "0x%X", table);

		constexpr DWORD DataBegin = 0x7E1000;
		constexpr DWORD DataEnd = 0xB7A000;
		auto inGame = [](DWORD address) { return address >= DataBegin && address < DataEnd; };

		if (!inGame(table - 4))
			return;

		const DWORD locator = *reinterpret_cast<const DWORD*>(table - 4);
		if (!inGame(locator))
			return;

		const DWORD type = *reinterpret_cast<const DWORD*>(locator + 12);
		if (!inGame(type))
			return;

		constexpr char Prefix[] = ".?AV?$";
		const auto mangled = reinterpret_cast<const char*>(type + 8);
		if (strncmp(mangled, Prefix, std::size(Prefix) - 1) != 0)
			return;

		strncpy_s(name, mangled + std::size(Prefix) - 1, _TRUNCATE);
		if (const auto end = strchr(name, '@'))
			*end = '\0';
	}

	void WriteSprites(double ticksPerMs)
	{
		for (auto& stats : Sprites)
		{
			if (SpriteOutput && stats.Draws)
			{
				char name[64];
				GetBlitterName(stats.Blitter, name);
				fprintf(SpriteOutput, "%d,%u,%s,%d,%d,%d,%u,%u,%I64u,%.3f,%d\n", Unsorted::CurrentFrame, Window.Frames, name,
					stats.Voxel, stats.Tinted, stats.DepthShape, stats.Draws, stats.Rows, stats.Pixels, stats.Time / ticksPerMs,
					FastBlitters::IsEnabled());
			}

			stats = {};
		}

		if (SpriteOutput)
			fflush(SpriteOutput);
	}

	void EndFrame()
	{
		const double ticksPerMs = GetTicksPerMillisecond();

		// Pauses, dialogs and time spent in the background are not frames worth measuring.
		if (!CurrentFrame.Counts[static_cast<size_t>(Counter::Pauses)] && Game::IsFocused
			&& CurrentFrame.Sum() < LongestFrame * ticksPerMs)
		{
			WriteFrame(ticksPerMs);

			for (size_t i = 0; i < CategoryCount; ++i)
				Window.Time[i] += CurrentFrame.Time[i];
			for (size_t i = 0; i < CounterCount; ++i)
				Window.Counts[i] += CurrentFrame.Counts[i];

			Window.Longest = std::max(Window.Longest, CurrentFrame.Sum());
			++Window.Frames;

			const DWORD now = GetTickCount();
			if (now - WindowStart >= ReportInterval)
			{
				BuildReport(ticksPerMs);
				WriteSprites(ticksPerMs);
				Window = {};
				WindowStart = now;

				if (Output)
					fflush(Output);

				// Only between two reports, so that each one covers a single version.
				if (CompareThreadedDrawing)
					ThreadedDrawing::SetEnabled(!ThreadedDrawing::IsEnabled());

				if (CompareFastSprites)
					FastBlitters::SetEnabled(!FastBlitters::IsEnabled());

				// At half the rate if both are compared, so that all four combinations occur.
				if (CompareFastOreSparkles && (!CompareFastSprites || ++Reports % 2 == 0))
					FastOreSparkles::SetEnabled(!FastOreSparkles::IsEnabled());
			}
		}

		CurrentFrame = {};
	}

	void BeginFrame()
	{
		GameThread = GetCurrentThreadId();

		if (FrameStarted)
		{
			Switch(Category::Other);
			EndFrame();
		}

		CurrentFrame = {};
		FrameStarted = true;
		Active = Category::Other;
		LastStamp = __rdtsc(); // leaves the bookkeeping above out of the results
	}

	void DrawOverlay()
	{
		const auto pSurface = DSurface::Composite;
		if (!HasReport || !pSurface)
			return;

		constexpr int LineHeight = 16;
		constexpr int Margin = 6;
		constexpr int Width = 300;

		RectangleStruct surfaceBounds = pSurface->GetRect();
		RectangleStruct box { 10, surfaceBounds.Height / 4, Width, static_cast<int>(LineCount) * LineHeight + 2 * Margin };
		ColorStruct black { 0, 0, 0 };

		if (box.X + box.Width > surfaceBounds.Width || box.Y + box.Height > surfaceBounds.Height)
			return;

		pSurface->FillRectTrans(&box, &black, 60);

		for (size_t i = 0; i < LineCount; ++i)
		{
			Point2D position { box.X + Margin, box.Y + Margin + static_cast<int>(i) * LineHeight };
			pSurface->DrawText(Lines[i], &surfaceBounds, &position, COLOR_WHITE, 0, TextPrintType::NoShadow);
		}
	}

	// ---- Call sites ----

	// What each call site called before it was redirected.
	// This may be another DLL's replacement rather than the game's own function.
	enum class Site
	{
		Logic, WaitForFrame, DrawPaused,
		BeforeDraw, TacticalPhase, Messages,
		Ground0, Ground1, Ground2, Ground3, Ground4, Ground5,
		TerrainObjects, Buildings, Layers,
		SpriteRLE, SpritePlain, VoxelCached, VoxelFresh,
		VoxelObject, VoxelShadow, VoxelAnim, VoxelAnimShadow, VoxelBullet,
		FlushObject, FlushShadow, Present,
		Spotlights, Lasers, Bolts, Trails, Beams, OreSparkles,
		Count
	};

	int TacticalPhases = 0;
	DWORD Originals[static_cast<size_t>(Site::Count)] {};

	template<size_t>
	using StackArgument = DWORD;

	// Forwards ECX, EDX and the stack arguments unchanged. As __fastcall also has the callee clean the stack,
	// this fits every __thiscall, __fastcall and argumentless function no matter what it does with EDX.
	template<Site site, typename Indices>
	struct Forward;

	template<Site site, size_t... I>
	struct Forward<site, std::index_sequence<I...>>
	{
		static DWORD Call(DWORD ecx, DWORD edx, StackArgument<I>... args)
		{
			using Function = DWORD(__fastcall*)(DWORD, DWORD, StackArgument<I>...);
			return reinterpret_cast<Function>(Originals[static_cast<size_t>(site)])(ecx, edx, args...);
		}

		template<Category category, Counter counter>
		static DWORD __fastcall Timed(DWORD ecx, DWORD edx, StackArgument<I>... args)
		{
			Count(counter);
			const Scope scope(category);

			if constexpr (category == Category::OreSparkles)
			{
				// These follow the clock instead of the frame number, which would make every picture different.
				if (SyncCheck)
					return 0;
			}

			return Call(ecx, edx, args...);
		}

		// RLE: target, source, bounds, region, blitter, z, gradient, brightness, warp, depth shape, x, y, tint
		// Plain: target, source, bounds, region, blitter, z, gradient, brightness, tint, warp
		template<Category category, Counter counter, bool rle>
		static DWORD __fastcall Sprite(DWORD ecx, DWORD edx, StackArgument<I>... args)
		{
			if (GetCurrentThreadId() != GameThread) // the game draws the mouse cursor on another one
				return Call(ecx, edx, args...);

			Count(counter);
			const DWORD arguments[] { args... };
			const auto clip = *reinterpret_cast<const RectangleStruct*>(edx);
			const auto target = *reinterpret_cast<const RectangleStruct*>(arguments[0]);
			DWORD result;
			unsigned __int64 time;
			{
				const Scope scope(category);
				const auto start = __rdtsc();
				result = Call(ecx, edx, args...);
				time = __rdtsc() - start;
			}

			const DWORD tint = rle ? arguments[12 % sizeof...(I)] : arguments[8];
			AddSprite(arguments[4], static_cast<WORD>(tint) != 0, rle && arguments[9], category == Category::VoxelPixels, clip, target, time);
			return result;
		}

		static DWORD __fastcall Frame(DWORD ecx, DWORD edx, StackArgument<I>... args)
		{
			BeginFrame();
			const Scope scope(Category::Logic);
			return Call(ecx, edx, args...);
		}

		// GScreenClass::Render has no call site of its own that is free: the CnCNet spawner hooks the call to it, and
		// replaces the tactical calls inside it when spectating. These three calls run in every mode, so the time in
		// between is measured by switching categories at each of them.
		static DWORD __fastcall BeforeDraw(DWORD ecx, DWORD edx, StackArgument<I>... args)
		{
			const auto result = Call(ecx, edx, args...);

			if (Active == Category::Other)
				Switch(Category::EffectsSetup);

			TacticalPhases = 0;
			return result;
		}

		// First call in TacticalClass::Render, which runs three times per frame: scrolling, ground and objects.
		static DWORD __fastcall TacticalPhase(DWORD ecx, DWORD edx, StackArgument<I>... args)
		{
			++TacticalPhases;

			if (InTacticalView())
				Switch(TacticalPhases == 1 ? Category::EffectsScroll : TacticalPhases == 2 ? Category::EffectsGround : Category::Effects);

			return Call(ecx, edx, args...);
		}

		static DWORD __fastcall AfterTactical(DWORD ecx, DWORD edx, StackArgument<I>... args)
		{
			Count(Counter::Draws);

			if (InTacticalView())
				Switch(Category::Interface);

			const auto result = Call(ecx, edx, args...);
			const Scope scope(Category::Profiler);

			if (SyncCheck)
				UpdatePictureChecksum(); // the overlay would make it differ
			else
				DrawOverlay();
			return result;
		}

		static DWORD __fastcall Present(DWORD ecx, DWORD edx, StackArgument<I>... args)
		{
			const auto result = Timed<Category::Present, Counter::None>(ecx, edx, args...);

			if (Active == Category::Interface)
				Switch(Category::Other);

			return result;
		}
	};

	template<Site site, size_t stackArguments>
	using Thunk = Forward<site, std::make_index_sequence<stackArguments>>;

	struct Redirect
	{
		Site Index;
		DWORD Address;
		void* Target;
	};

	template<Site site, size_t stackArguments, Category category, Counter counter = Counter::None>
	Redirect Timed(DWORD address)
	{
		return { site, address, reinterpret_cast<void*>(&Thunk<site, stackArguments>::template Timed<category, counter>) };
	}

	template<Site site, bool rle, Category category, Counter counter>
	Redirect Sprite(DWORD address)
	{
		return { site, address, reinterpret_cast<void*>(&Thunk<site, rle ? 13 : 10>::template Sprite<category, counter, rle>) };
	}

	// ---- Virtual calls, which are too short to redirect without the instructions before them ----

	constexpr DWORD MapCopyAddress = 0x6D45D3;
	constexpr byte MapCopyCode[] = { 0x68, 0xA0, 0x6F, 0x88, 0x00, 0xFF, 0x52, 0x08 }; // push offset ViewBounds; call [edx+8]
	constexpr DWORD SidebarAddress = 0x4F44FD;
	constexpr byte SidebarCode[] = { 0x8B, 0x16, 0x50, 0x8B, 0xCE, 0xFF, 0x52, 0x40 }; // mov edx, [esi]; push eax; mov ecx, esi; call [edx+40h]

	bool __fastcall CopyMap(Surface* pThis, void*, Surface* pSource, RectangleStruct* pSourceRect, bool unknown1, bool unknown2)
	{
		const Scope scope(Category::MapCopy);
		return pThis->CopyFromPart(&DSurface::ViewBounds, pSource, pSourceRect, unknown1, unknown2);
	}

	DWORD __fastcall DrawSidebar(void* pThis, void*, DWORD redraw)
	{
		using Function = DWORD(__thiscall*)(void*, DWORD);
		const Scope scope(Category::Sidebar);
		return (*static_cast<Function**>(pThis))[0x40 / 4](pThis, redraw);
	}

	void Install()
	{
		const Redirect redirects[] =
		{
			// Runs exactly once per game frame, so this is where one frame ends and the next begins
			{ Site::Logic, 0x55DC9E, reinterpret_cast<void*>(&Thunk<Site::Logic, 0>::Frame) },
			Timed<Site::WaitForFrame, 0, Category::Wait>(0x55DE9A),

			Timed<Site::DrawPaused, 0, Category::Interface, Counter::Pauses>(0x55D84F),

			{ Site::BeforeDraw, 0x55D8E8, reinterpret_cast<void*>(&Thunk<Site::BeforeDraw, 0>::BeforeDraw) },
			{ Site::Messages, 0x4F455D, reinterpret_cast<void*>(&Thunk<Site::Messages, 0>::AfterTactical) },

			// TacticalClass::Render
			{ Site::TacticalPhase, 0x6D3D50, reinterpret_cast<void*>(&Thunk<Site::TacticalPhase, 4>::TacticalPhase) },
			Timed<Site::Ground0, 4, Category::Ground>(0x6D4471),
			Timed<Site::Ground1, 4, Category::Ground>(0x6D448B),
			Timed<Site::Ground2, 3, Category::Ground>(0x6D449D),
			Timed<Site::Ground3, 3, Category::Ground>(0x6D44AF),
			Timed<Site::Ground4, 3, Category::Ground>(0x6D44C1),
			Timed<Site::TerrainObjects, 3, Category::Objects>(0x6D44D3),
			Timed<Site::Ground5, 3, Category::Ground>(0x6D44E5),
			Timed<Site::Buildings, 3, Category::Objects>(0x6D44F7),
			Timed<Site::Layers, 1, Category::Objects>(0x6D465F),
			Timed<Site::Spotlights, 0, Category::Lines>(0x6D4664),
			Timed<Site::Lasers, 0, Category::Lines>(0x6D4669),
			Timed<Site::Bolts, 0, Category::Lines>(0x6D466E),
			Timed<Site::Trails, 0, Category::Lines>(0x6D4673),
			Timed<Site::Beams, 0, Category::Lines>(0x6D4678),
			Timed<Site::OreSparkles, 2, Category::OreSparkles>(0x6D492B),

			// Row by row pixel loops
			Sprite<Site::SpriteRLE, true, Category::SpritePixels, Counter::Sprites>(0x4AF1BF),
			Sprite<Site::SpritePlain, false, Category::SpritePixels, Counter::Sprites>(0x4AF269),
			Sprite<Site::VoxelCached, true, Category::VoxelPixels, Counter::Voxels>(0x707736),
			Sprite<Site::VoxelFresh, false, Category::VoxelPixels, Counter::Voxels>(0x4AF323),

			// Voxel rasterization
			Timed<Site::VoxelObject, 9, Category::VoxelBuild, Counter::VoxelBuilds>(0x7068BB),
			Timed<Site::VoxelShadow, 11, Category::VoxelBuild, Counter::VoxelBuilds>(0x706D27),
			Timed<Site::VoxelAnim, 1, Category::VoxelBuild, Counter::VoxelBuilds>(0x749CFA),
			Timed<Site::VoxelAnimShadow, 1, Category::VoxelBuild, Counter::VoxelBuilds>(0x749DE6),
			Timed<Site::VoxelBullet, 0, Category::VoxelBuild, Counter::VoxelBuilds>(0x46B187),

			// The game throws away the entire voxel cache once it is full
			Timed<Site::FlushObject, 0, Category::VoxelBuild, Counter::CacheFlushes>(0x706AE0),
			Timed<Site::FlushShadow, 0, Category::VoxelBuild, Counter::CacheFlushes>(0x706E38),

			{ Site::Present, 0x4F4761, reinterpret_cast<void*>(&Thunk<Site::Present, 1>::Present) },
		};
		static_assert(std::size(redirects) == static_cast<size_t>(Site::Count));

		// Check everything first, so that a conflict leaves the game as it was.
		bool conflict = false;
		for (const auto& redirect : redirects)
		{
			if (*reinterpret_cast<const byte*>(redirect.Address) != 0xE8)
			{
				Debug::Log("[FrameProfiler] Not started: no call instruction at 0x%X.\n", redirect.Address);
				conflict = true;
			}
		}

		if (memcmp(reinterpret_cast<const void*>(MapCopyAddress), MapCopyCode, sizeof(MapCopyCode)) != 0
			|| memcmp(reinterpret_cast<const void*>(SidebarAddress), SidebarCode, sizeof(SidebarCode)) != 0)
		{
			Debug::Log("[FrameProfiler] Not started: the map copy or sidebar call is already replaced.\n");
			conflict = true;
		}

		if (conflict)
			return;

		QueryPerformanceFrequency(&CounterFrequency);
		QueryPerformanceCounter(&FirstCounter);
		FirstStamp = LastStamp = __rdtsc();
		WindowStart = GetTickCount();

		for (const auto& redirect : redirects)
		{
			Originals[static_cast<size_t>(redirect.Index)] = redirect.Address + 5 + *reinterpret_cast<const DWORD*>(redirect.Address + 1);
			Patch::Apply_CALL(redirect.Address, redirect.Target);
		}

		Patch::Apply_CALL(MapCopyAddress, &CopyMap);
		Patch::Apply_TYPED<byte>(MapCopyAddress + 5, { 0x90, 0x90, 0x90 });
		Patch::Apply_TYPED<byte>(SidebarAddress, { 0x50, 0x8B, 0xCE }); // push eax; mov ecx, esi
		Patch::Apply_CALL(SidebarAddress + 3, &DrawSidebar);

		SYSTEMTIME time;
		GetLocalTime(&time);
		char path[MAX_PATH];
		_snprintf_s(path, _TRUNCATE, "debug\\frameprofile.%04u%02u%02u-%02u%02u%02u.csv",
			time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond);
		CreateDirectoryA("debug", nullptr);

		// Shared, so that the file can be read while the game is running.
		Output = _fsopen(path, "w", _SH_DENYWR);

		if (Output)
		{
			setvbuf(Output, nullptr, _IOFBF, 1 << 16);
			fprintf(Output, "frame,total_ms");
			for (const auto column : CategoryColumns)
				fprintf(Output, ",%s", column);
			fprintf(Output, ",draws,sprites,voxels,voxel_builds,cache_flushes,technos,fast_sprites,fast_ore_sparkles,threaded_drawing,threaded_sprites,direct_sprites,threaded_waits,threaded_wait_ms%s\n",
				SyncCheck ? ",view_x,view_y,picture,sync_technos,sync_bullets,sync_houses,sync_random" : "");
			Debug::Log("[FrameProfiler] Started, writing to %s.\n", path);

			strcpy_s(strrchr(path, '.'), 16, "-sprites.csv");
			SpriteOutput = _fsopen(path, "w", _SH_DENYWR);

			if (SpriteOutput)
				fprintf(SpriteOutput, "frame,frames,routine,voxel,tinted,depth_shape,draws,rows,pixels,ms,fast_sprites\n");
		}
		else
		{
			Debug::Log("[FrameProfiler] Started, but %s could not be created.\n", path);
		}
	}
}

void FrameProfiler::Install(bool compareFastSprites, bool compareFastOreSparkles, bool compareThreadedDrawing, bool syncCheck)
{
	static bool installed = false;

	if (!installed)
	{
		installed = true;
		FrameProfilerImpl::SyncCheck = syncCheck;
		FrameProfilerImpl::CompareThreadedDrawing = compareThreadedDrawing && ThreadedDrawing::IsInstalled();

		if (compareThreadedDrawing && !ThreadedDrawing::IsInstalled())
			Debug::Log("[FrameProfiler] Cannot compare threaded drawing: it is not installed.\n");

		FrameProfilerImpl::CompareFastSprites = compareFastSprites && FastBlitters::IsInstalled();

		if (compareFastSprites && !FastBlitters::IsInstalled())
			Debug::Log("[FrameProfiler] Cannot compare fast sprites: they are not installed.\n");

		FrameProfilerImpl::CompareFastOreSparkles = compareFastOreSparkles && FastOreSparkles::IsInstalled();

		if (compareFastOreSparkles && !FastOreSparkles::IsInstalled())
			Debug::Log("[FrameProfiler] Cannot compare fast ore sparkles: they are not installed.\n");

		FrameProfilerImpl::Install();
	}
}
