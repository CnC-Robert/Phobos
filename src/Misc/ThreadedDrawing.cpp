#include "ThreadedDrawing.h"
#include "VoxelSamples.h"

#include <Drawing.h>
#include <Surface.h>

#include <FootClass.h>
#include <TechnoClass.h>
#include <TechnoTypeClass.h>

#include <Utilities/Debug.h>
#include <Utilities/Macro.h>
#include <Utilities/Patch.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <intrin.h>
#include <tuple>
#include <utility>
#include <vector>

struct ThreadedDrawing::Statistics ThreadedDrawing::Statistics = {};

namespace ThreadedDrawingImpl
{
	constexpr int BandHeight = 64;
	constexpr int MaxBands = 64;
	constexpr unsigned int QueueSize = 4096; // must be a power of two
	constexpr int MaxThreads = 8;
	constexpr int CopySize = 0x400000;

	// A voxel picture that belongs to a vehicle. The game puts the body, turret and barrel together on a surface of its
	// own before it draws the result, which would lose the samples. Every row is put together again with them instead.
	struct Part
	{
		const byte* Samples[VoxelSamples::Count];
		const byte* Colors; // from the picture to the game's surface
		int Pitch;          // 0 for compressed pictures
		int Skip;           // pixels to the left of the visible part, compressed pictures only
		int Left;           // position on the game's surface
		int Top;
		int Length;
		int Rows;
	};

	constexpr int MaxParts = 8;

	// Everything that the game's row loops at 0x437D9D and 0x437889 keep track of.
	struct Job
	{
		void* Blitter;       // nullptr to copy whole rows
		void* Function;
		byte* Target;
		const byte* Source;
		int TargetPitch;
		int SourcePitch;     // 0 for compressed sprites, whose rows start with their size
		int Length;
		int Skip;            // pixels to the left of the visible part, compressed sprites only
		int Depth;
		WORD* DepthRow;
		WORD* LightRow;
		int Brightness;
		int Warp;
		const char* DepthShape;
		int DepthShapePitch; // 0 without a depth shape, then the depth changes by a fixed slope
		int SlopeError;
		int SlopeAdd;
		int SlopeLimit;
		int SlopeStep;
		int Top;
		int Bottom;
		WORD Tint;
		const byte* Samples[VoxelSamples::Count]; // replace the source if there are any
		const Part* Parts;   // the same for a vehicle, nullptr if there are none
		int PartCount;
		int PartsLeft;       // where the visible part of the vehicle starts
		int PartsTop;
	};

	// Written by the game thread: Jobs, Recorded. Written by the thread that has claimed the band: Drawn.
	// The counters keep increasing, so that a thread that looks at them at a bad time never sees old jobs as new.
#pragma warning(push)
#pragma warning(disable: 4324) // padded on purpose, so that threads do not share cache lines
	struct alignas(64) Band
	{
		std::atomic<unsigned int> Recorded;
		alignas(64) std::atomic<unsigned int> Drawn;
		std::atomic<bool> Claimed;
		alignas(64) unsigned short Jobs[QueueSize];
	};
#pragma warning(pop)

	Job Queue[QueueSize];
	Band Bands[MaxBands];
	unsigned int QueueEnd = 0;
	unsigned int QueueStart = 0;

	std::atomic<bool> Active = false; // inside TacticalClass::Draw
	std::atomic<DWORD> GameThread = 0; // the only one that may use the queue
	std::atomic<int> Sleeping = 0;
	HANDLE WakeUp = nullptr;
	int Threads = 0;

	bool Installed = false;
	bool Enabled = false;
	bool Started = false;
	bool SamplingInstalled = false;
	bool SamplingEnabled = false; // can be switched during the game
	int SpriteCalls = 0; // only the game's sprite functions may lock surfaces without waiting
	bool SourceIsTemporary = false;

	// Copies of temporary pictures, such as a tank put together from its body and turret, or the depth of a building.
	byte Copies[CopySize];
	int CopiesEnd = 0;

	Surface* Target = nullptr;
	Surface* CopiedSurface = nullptr;
	bool HasSprites = false; // otherwise there are only copies, which do not need the depth and light

	// ---- Drawing ----

	// Part of a row in the depth buffer, which can continue at the start of the buffer.
	struct DepthPart
	{
		WORD* First;
		int FirstLength;
		WORD* Second;
		int SecondLength;

		DepthPart(const ZBuffer* pBuffer, WORD* row, int length)
		{
			const int room = static_cast<int>((reinterpret_cast<DWORD>(pBuffer->BufferTail) - reinterpret_cast<DWORD>(row)) / sizeof(WORD));
			First = row;
			FirstLength = std::min(length, room);
			Second = reinterpret_cast<WORD*>(reinterpret_cast<DWORD>(row + FirstLength) - pBuffer->BufferSize);
			SecondLength = length - FirstLength;
		}

		void Read(WORD* target) const
		{
			memcpy(target, First, FirstLength * sizeof(WORD));
			if (SecondLength > 0)
				memcpy(target + FirstLength, Second, SecondLength * sizeof(WORD));
		}

		void Write(const WORD* source) const
		{
			memcpy(First, source, FirstLength * sizeof(WORD));
			if (SecondLength > 0)
				memcpy(Second, source + FirstLength, SecondLength * sizeof(WORD));
		}
	};

	// Draws a row once with every sample, each time on the original background, and keeps the average.
	template<typename T>
	void DrawSamples(byte* target, WORD* depthRow, int length, const T& draw)
	{
		constexpr int count = VoxelSamples::Count;
		WORD background[VoxelSamples::BufferPitch];
		WORD depths[VoxelSamples::BufferPitch];
		WORD colors[count][VoxelSamples::BufferPitch];
		WORD newDepths[count][VoxelSamples::BufferPitch];
		const DepthPart depth { ZBuffer::Instance, depthRow, length };
		const size_t size = length * sizeof(WORD);
		memcpy(background, target, size);
		depth.Read(depths);
		bool depthChanged = false;

		for (int i = 0; i < count; ++i)
		{
			draw(i);
			memcpy(colors[i], target, size);
			memcpy(target, background, size);
			depth.Read(newDepths[i]);

			if (memcmp(newDepths[i], depths, size))
			{
				depth.Write(depths);
				depthChanged = true;
			}
		}

		const WORD* const samples[count] = { colors[0], colors[1], colors[2], colors[3] };
		VoxelSamples::Average(reinterpret_cast<WORD*>(target), samples, length, Drawing::GreenShiftRight == 2);

		if (!depthChanged)
			return;

		// A pixel that is covered for at least a half hides what is behind it.
		for (int x = 0; x < length; ++x)
		{
			int changed = 0;
			WORD newDepth = depths[x];

			for (const auto& row : newDepths)
			{
				if (row[x] != depths[x])
				{
					++changed;
					newDepth = row[x];
				}
			}

			if (changed * 2 >= count)
				depths[x] = newDepth;
		}

		depth.Write(depths);
	}

	const byte* GetNextRow(const byte* row, int pitch)
	{
		return row + (pitch ? pitch : *reinterpret_cast<const WORD*>(row));
	}

	// Adds a row of a part to a row of the whole vehicle, the same way as the game's functions at 0x491820 and 0x4914C0.
	void AddPart(byte* target, const Part& part, const byte* row)
	{
		target += part.Left;

		if (part.Pitch)
		{
			for (int x = 0; x < part.Length; ++x)
			{
				if (row[x])
					target[x] = part.Colors[row[x]];
			}

			return;
		}

		const auto end = GetNextRow(row, 0);
		row += sizeof(WORD);

		for (int x = -part.Skip; x < part.Length && row < end; ++row)
		{
			if (!*row)
			{
				x += *++row;
				continue;
			}

			if (x >= 0)
				target[x] = part.Colors[*row];

			++x;
		}
	}

	void DrawRows(const Job& job, int top, int bottom)
	{
		using Compressed = void(__thiscall*)(void*, byte*, const byte*, int, int, int, WORD*, WORD*, int, int, const char*);
		using CompressedTinted = void(__thiscall*)(void*, byte*, const byte*, int, int, int, WORD*, WORD*, int, int, const char*, DWORD);
		using Plain = void(__thiscall*)(void*, byte*, const byte*, int, int, WORD*, WORD*, int, int);
		using PlainTinted = void(__thiscall*)(void*, byte*, const byte*, int, int, WORD*, WORD*, int, int, DWORD);

		bottom = std::min(bottom, job.Bottom);

		if (!job.Blitter)
		{
			for (int y = std::max(top, job.Top); y < bottom; ++y)
				memcpy(job.Target + (y - job.Top) * job.TargetPitch, job.Source + (y - job.Top) * job.SourcePitch, job.Length);

			return;
		}

		const auto pDepthBuffer = ZBuffer::Instance;
		const auto pLightBuffer = ABuffer::Instance;
		const bool compressed = !job.SourcePitch;
		auto target = job.Target;
		auto source = job.Source;
		auto depthRow = job.DepthRow;
		auto lightRow = job.LightRow;
		auto depthShape = job.DepthShape;
		int depth = job.Depth;
		int slopeError = job.SlopeError;
		int warp = job.Warp;
		const bool sampled = job.Samples[0] != nullptr;
		const byte* samples[VoxelSamples::Count];
		std::copy(std::begin(job.Samples), std::end(job.Samples), samples);
		Part parts[MaxParts];
		byte vehicle[VoxelSamples::Count][VoxelSamples::BufferPitch];

		for (int i = 0; i < job.PartCount; ++i)
		{
			parts[i] = job.Parts[i];

			for (int y = parts[i].Top; y < std::min(job.PartsTop, parts[i].Top + parts[i].Rows); ++y)
			{
				for (auto& sample : parts[i].Samples)
					sample = GetNextRow(sample, parts[i].Pitch);
			}
		}

		auto drawRow = [&](const byte* row)
		{
			if (compressed)
			{
				if (job.Tint)
					reinterpret_cast<CompressedTinted>(job.Function)(job.Blitter, target, row + 2, job.Length, job.Skip, depth, depthRow, lightRow, job.Brightness, warp, depthShape, job.Tint);
				else
					reinterpret_cast<Compressed>(job.Function)(job.Blitter, target, row + 2, job.Length, job.Skip, depth, depthRow, lightRow, job.Brightness, warp, depthShape);
			}
			else
			{
				if (job.Tint)
					reinterpret_cast<PlainTinted>(job.Function)(job.Blitter, target, row, job.Length, depth, depthRow, lightRow, job.Brightness, warp, job.Tint);
				else
					reinterpret_cast<Plain>(job.Function)(job.Blitter, target, row, job.Length, depth, depthRow, lightRow, job.Brightness, warp);
			}
		};

		for (int y = job.Top; y < bottom; ++y)
		{
			if (job.PartCount)
			{
				const int vehicleRow = job.PartsTop + y - job.Top;

				if (y >= top)
					memset(vehicle, 0, sizeof(vehicle));

				for (int i = 0; i < job.PartCount; ++i)
				{
					auto& part = parts[i];
					if (vehicleRow < part.Top || vehicleRow >= part.Top + part.Rows)
						continue;

					for (int sample = 0; sample < VoxelSamples::Count; ++sample)
					{
						if (y >= top)
							AddPart(vehicle[sample], part, part.Samples[sample]);

						part.Samples[sample] = GetNextRow(part.Samples[sample], part.Pitch);
					}
				}
			}

			if (y >= top)
			{
				if (job.PartCount)
					DrawSamples(target, depthRow, job.Length, [&](int i) { drawRow(vehicle[i] + job.PartsLeft); });
				else if (sampled)
					DrawSamples(target, depthRow, job.Length, [&](int i) { drawRow(samples[i]); });
				else
					drawRow(source);
			}

			if (sampled)
			{
				for (auto& sample : samples)
					sample = GetNextRow(sample, job.SourcePitch);
			}

			target += job.TargetPitch;
			source += compressed ? *reinterpret_cast<const WORD*>(source) : job.SourcePitch;
			warp ^= 3;

			depthRow += pDepthBuffer->Width;
			if (reinterpret_cast<DWORD>(depthRow) >= reinterpret_cast<DWORD>(pDepthBuffer->BufferTail))
				depthRow = reinterpret_cast<WORD*>(reinterpret_cast<DWORD>(depthRow) - pDepthBuffer->BufferSize);

			lightRow += pLightBuffer->Width;
			if (reinterpret_cast<DWORD>(lightRow) >= reinterpret_cast<DWORD>(pLightBuffer->BufferTail))
				lightRow = reinterpret_cast<WORD*>(reinterpret_cast<DWORD>(lightRow) - pLightBuffer->BufferSize);

			if (job.DepthShapePitch)
			{
				depthShape += job.DepthShapePitch;
			}
			else
			{
				slopeError += job.SlopeAdd;
				if (slopeError >= job.SlopeLimit)
				{
					depth += job.SlopeStep;
					slopeError -= job.SlopeLimit;
				}
			}
		}
	}

	// Returns whether there was anything to draw.
	bool DrawBand(int index)
	{
		auto& band = Bands[index];

		if (band.Drawn.load(std::memory_order_relaxed) == band.Recorded.load(std::memory_order_acquire)
			|| band.Claimed.load(std::memory_order_relaxed)
			|| band.Claimed.exchange(true, std::memory_order_acquire))
		{
			return false;
		}

		auto drawn = band.Drawn.load(std::memory_order_relaxed);
		const auto first = drawn;
		const int top = index * BandHeight;
		const int bottom = index == MaxBands - 1 ? INT_MAX : top + BandHeight;

		while (drawn != band.Recorded.load(std::memory_order_acquire))
		{
			DrawRows(Queue[band.Jobs[drawn % QueueSize]], top, bottom);
			band.Drawn.store(++drawn, std::memory_order_release);
		}

		band.Claimed.store(false, std::memory_order_release);
		return drawn != first;
	}

	bool DrawBands(int first)
	{
		bool drew = false;
		for (int i = 0; i < MaxBands; ++i)
			drew |= DrawBand((first + i) % MaxBands);
		return drew;
	}

	DWORD WINAPI Worker(LPVOID parameter)
	{
		const int first = reinterpret_cast<int>(parameter);
		int idle = 0;

		while (true)
		{
			if (DrawBands(first))
			{
				idle = 0;
				continue;
			}

			// More is probably coming very soon while the game is drawing, so do not go to sleep then.
			if (++idle < 64)
			{
				for (int i = 0; i < 32; ++i)
					_mm_pause();
			}
			else if (Active.load())
			{
				SwitchToThread();
			}
			else
			{
				Sleeping.fetch_add(1);
				WaitForSingleObject(WakeUp, INFINITE); // AddJob takes it off the count again
				idle = 0;
			}
		}
	}

	// The game redraws the mouse cursor on a thread of its own, with the same functions as everything else.
	// It only touches the screen and the cursor's own surfaces, so it neither has to wait nor to be recorded.
	bool IsGameThread()
	{
		return GetCurrentThreadId() == GameThread.load(std::memory_order_relaxed);
	}

	bool IsPending()
	{
		return QueueStart != QueueEnd;
	}

	void __fastcall Finish()
	{
		if (!IsPending())
			return;

		const auto start = __rdtsc();
		++ThreadedDrawing::Statistics.Waits;

		for (int i = 0; i < MaxBands; ++i)
			DrawBand(i);

		for (auto& band : Bands)
		{
			while (band.Drawn.load(std::memory_order_acquire) != band.Recorded.load(std::memory_order_relaxed))
			{
				DrawBand(static_cast<int>(&band - Bands));
				_mm_pause();
			}
		}

		QueueStart = QueueEnd;
		CopiesEnd = 0;
		CopiedSurface = nullptr;
		HasSprites = false;
		ThreadedDrawing::Statistics.WaitTime += __rdtsc() - start;
	}

	// ---- Recording ----

	bool Start()
	{
		Started = true;

		// The CnCNet spawner can restrict the game to one core, which it does after this DLL was loaded.
		DWORD_PTR processMask = 0, systemMask = 0;
		GetProcessAffinityMask(GetCurrentProcess(), &processMask, &systemMask);
		const int cores = std::popcount(static_cast<unsigned int>(processMask));

		if (cores < 2)
		{
			Debug::Log("[ThreadedDrawing] Not used: the game may only use one processor core.\n");
			Enabled = false;
			return false;
		}

		// Many processors count two for every real core. The game and the graphics driver need some as well.
		int threads = Threads > 0 ? std::min(Threads, cores - 1) : std::clamp(cores / 2, 1, 4);
		threads = std::min(threads, MaxThreads);
		WakeUp = CreateSemaphoreA(nullptr, 0, 1024, nullptr);
		int started = 0;

		for (int i = 0; WakeUp && i < threads; ++i)
		{
			if (const auto thread = CreateThread(nullptr, 0, &Worker, reinterpret_cast<LPVOID>(i * MaxBands / threads), 0, nullptr))
			{
				CloseHandle(thread);
				++started;
			}
		}

		Debug::Log("[ThreadedDrawing] Using %d extra threads, %d logical cores available.\n", started, cores);
		Enabled = started > 0;
		return Enabled;
	}

	bool IsSupported(const void* pBlitter)
	{
		const DWORD table = *static_cast<const DWORD*>(pBlitter);

		if (table < 0x7E5360 || table > 0x7E5B70)
			return false;

		// The game's cloaking effect moves pixels around, possibly between rows.
		return !(table >= 0x7E53B0 && table <= 0x7E53D0)
			&& !(table >= 0x7E54E0 && table <= 0x7E5500)
			&& !(table >= 0x7E5648 && table <= 0x7E5678)
			&& !(table >= 0x7E58B8 && table <= 0x7E58E8);
	}

	// Whether it uses the depth or light buffer. The others can only affect the recorded sprites through their target.
	bool UsesDepth(const void* pBlitter)
	{
		const DWORD table = *static_cast<const DWORD*>(pBlitter);
		return !(table >= 0x7E59A8 && table <= 0x7E5A48) && !(table >= 0x7E5AD0 && table <= 0x7E5B70);
	}

	// Pushed by pushad, followed by the stack of the game's function.
	struct Registers
	{
		DWORD EDI, ESI, EBP, ESP, EBX, EDX, ECX, EAX;

		template<typename T>
		const T& Stack(int offset) const
		{
			return *reinterpret_cast<const T*>(reinterpret_cast<const byte*>(this + 1) + offset);
		}
	};

	// Whether the recorded sprites need this surface. Their sources never change while the game is drawing.
	bool IsInUse(const Surface* pSurface)
	{
		return pSurface == Target || pSurface == CopiedSurface
			|| (HasSprites && ZBuffer::Instance && pSurface == ZBuffer::Instance->Surface)
			|| (HasSprites && ABuffer::Instance && pSurface == ABuffer::Instance->Surface);
	}

	// Prepares the next job. Returns nothing if the game has to draw this one itself.
	Job* GetJob(Surface* pTarget, void* pBlitter, byte* target, int pitch, int height)
	{
		if (Enabled && Active.load(std::memory_order_relaxed) && SpriteCalls > 0
			&& ZBuffer::Instance && ABuffer::Instance
			&& *reinterpret_cast<const DWORD*>(pTarget) == 0x7E85D4 // DSurface
			&& IsSupported(pBlitter) && (Started || Start()))
		{
			// The start of the picture is known while the surface is locked, which it is here.
			const int offset = target - reinterpret_cast<byte* const*>(pTarget)[5];

			if (pitch > 0 && offset >= 0)
			{
				if ((IsPending() && Target != pTarget) || QueueEnd - QueueStart == QueueSize)
					Finish();

				Target = pTarget;
				HasSprites = true;
				auto& job = Queue[QueueEnd % QueueSize];
				job.Blitter = pBlitter;
				job.Target = target;
				job.TargetPitch = pitch;
				job.Top = offset / pitch;
				job.Bottom = job.Top + height;
				job.Samples[0] = nullptr;
				job.PartCount = 0;
				return &job;
			}
		}

		if ((HasSprites && UsesDepth(pBlitter)) || IsInUse(pTarget))
			Finish();

		++ThreadedDrawing::Statistics.Direct;
		return nullptr;
	}

	void AddJob(const Job& job)
	{
		const auto index = static_cast<unsigned short>(QueueEnd % QueueSize);
		++QueueEnd;
		++ThreadedDrawing::Statistics.Recorded;

		const int last = std::min((job.Bottom - 1) / BandHeight, MaxBands - 1);
		for (int i = std::min(job.Top / BandHeight, MaxBands - 1); i <= last; ++i)
		{
			auto& band = Bands[i];
			const auto recorded = band.Recorded.load(std::memory_order_relaxed);
			band.Jobs[recorded % QueueSize] = index;
			band.Recorded.store(recorded + 1, std::memory_order_release);
		}

		if (Sleeping.load(std::memory_order_relaxed))
			ReleaseSemaphore(WakeUp, Sleeping.exchange(0), nullptr);
	}

	void* GetFunction(const void* pBlitter, int index)
	{
		return (*static_cast<void* const* const*>(pBlitter))[index];
	}

	// Copies a picture whose memory the game uses again right after drawing it.
	const byte* CopyRows(const byte* source, int pitch, int length, int rows)
	{
		const auto copy = Copies + CopiesEnd;
		for (int y = 0; y < rows; ++y)
			memcpy(copy + y * length, source + y * pitch, length);

		CopiesEnd += length * rows;
		return copy;
	}

	// Makes room for a copy. Has to be done before preparing the job.
	bool ReserveCopy(int size)
	{
		if (CopiesEnd + size > CopySize)
			Finish();

		return size <= CopySize;
	}

	const VoxelSamples::Picture* StoredSamples = nullptr; // of the cached voxel picture that is being drawn
	bool IsFreshVoxel = false; // drawing what is in the game's voxel buffer now

	// The game has already skipped the rows above the visible part.
	bool GetStoredSamples(const byte* (&samples)[VoxelSamples::Count], const byte* first, const byte* source, int length, int rows)
	{
		const auto pPicture = StoredSamples;

		if (!pPicture || length > VoxelSamples::BufferPitch)
			return false;

		int skipped = 0;
		for (; first < source && skipped < pPicture->Height; ++skipped)
			first = GetNextRow(first, 0);

		if (first != source || skipped + rows > pPicture->Height)
			return false;

		for (int i = 0; i < VoxelSamples::Count; ++i)
		{
			samples[i] = pPicture->Samples[i];
			for (int y = 0; y < skipped; ++y)
				samples[i] = GetNextRow(samples[i], 0);
		}

		return true;
	}

	// Where the visible part starts within the samples, or -1 if there are none for it.
	int GetFreshOffset(const byte* source, int pitch, int length, int rows)
	{
		const auto pPicture = IsFreshVoxel ? VoxelSamples::GetCurrent() : nullptr;
		const int position = source - VoxelSamples::Buffer;

		if (!pPicture || pitch != VoxelSamples::BufferPitch || position < 0 || position >= pitch * pitch)
			return -1;

		const int x = position % pitch - pPicture->X;
		const int y = position / pitch - pPicture->Y;

		if (x < 0 || y < 0 || x + length > pPicture->Width || y + rows > pPicture->Height)
			return -1;

		return y * pPicture->Width + x;
	}

	const byte* StoredPicture = nullptr;

	// ---- Vehicles ----

	Part Parts[MaxParts];
	std::vector<byte> PartData[MaxParts]; // of pictures that are not in the cache
	int PartCount = 0;
	bool IsAssembling = false; // the game is putting a vehicle together, and all parts so far are known
	bool HasSampledPart = false;

	const Surface* GetVehicleSurface()
	{
		return *reinterpret_cast<const Surface* const*>(0xB1D13C);
	}

	void StartVehicle()
	{
		PartCount = 0;
		HasSampledPart = false;
		IsAssembling = SamplingEnabled && Enabled && Active.load(std::memory_order_relaxed);
	}

	// Where something starts on the surface that vehicles are put together on, or -1 if it is somewhere else.
	int GetVehicleOffset(const byte* pixels, int length, int rows)
	{
		constexpr int size = VoxelSamples::BufferPitch;
		const auto pSurface = GetVehicleSurface();

		if (!pSurface || length <= 0 || rows <= 0)
			return -1;

		const auto offset = reinterpret_cast<DWORD>(pixels) - reinterpret_cast<DWORD>(static_cast<const BSurface*>(pSurface)->Buffer.Buffer);
		return offset < size * size && static_cast<int>(offset % size) + length <= size && static_cast<int>(offset / size) + rows <= size
			? static_cast<int>(offset) : -1;
	}

	// The next part, if the game draws one. Its samples still have to be set. Without all parts there can be no samples.
	Part* AddVehiclePart(const Surface* pTarget, const byte* target, int pitch, const void* pBlitter, DWORD expectedBlitter, int length, int rows)
	{
		if (!IsAssembling || pTarget != GetVehicleSurface())
			return nullptr;

		const int offset = GetVehicleOffset(target, length, rows);

		if (offset < 0 || pitch != VoxelSamples::BufferPitch || PartCount == MaxParts || *static_cast<const DWORD*>(pBlitter) != expectedBlitter)
		{
			IsAssembling = false;
			return nullptr;
		}

		auto& part = Parts[PartCount];
		PartData[PartCount++].clear();
		part.Colors = static_cast<const byte* const*>(pBlitter)[1];
		part.Left = offset % VoxelSamples::BufferPitch;
		part.Top = offset / VoxelSamples::BufferPitch;
		part.Length = length;
		part.Rows = rows;
		return &part;
	}

	int GetPartsSize()
	{
		size_t size = sizeof(Part) * PartCount + alignof(Part);
		for (int i = 0; i < PartCount; ++i)
			size += PartData[i].size();

		return static_cast<int>(size);
	}

	// Keeps the parts until the vehicle has been drawn. There has to be room for them.
	void AddParts(Job& job, int offset)
	{
		CopiesEnd = (CopiesEnd + alignof(Part) - 1) & ~(alignof(Part) - 1);
		const auto parts = reinterpret_cast<Part*>(Copies + CopiesEnd);
		CopiesEnd += sizeof(Part) * PartCount;

		for (int i = 0; i < PartCount; ++i)
		{
			parts[i] = Parts[i];

			if (const auto& data = PartData[i]; !data.empty())
			{
				const auto copy = CopyRows(data.data(), 0, static_cast<int>(data.size()), 1);
				for (auto& sample : parts[i].Samples)
					sample = copy + (sample - data.data());
			}
		}

		job.Parts = parts;
		job.PartCount = PartCount;
		job.PartsLeft = offset % VoxelSamples::BufferPitch;
		job.PartsTop = offset / VoxelSamples::BufferPitch;
	}

	bool __fastcall RecordCompressed(const Registers& game)
	{
		if (!IsGameThread())
			return false;

		const auto pBlitter = game.Stack<void*>(0x90);
		const int length = game.Stack<int>(0x74);
		const bool hasDepthShape = game.Stack<void*>(0xA4) != nullptr;

		const int depthRows = hasDepthShape ? static_cast<int>(game.EAX) : 1;

		if (length <= 0 || !ReserveCopy(length * depthRows))
		{
			Finish();
			return false;
		}

		const auto pJob = GetJob(game.Stack<Surface*>(0x1C), pBlitter, game.Stack<byte*>(0x88), game.Stack<int>(0x94), game.EAX);

		if (!pJob)
		{
			if (const auto pPart = AddVehiclePart(game.Stack<Surface*>(0x1C), game.Stack<byte*>(0x88), game.Stack<int>(0x94), pBlitter, 0x7E5B00, length, game.EAX))
			{
				const auto source = reinterpret_cast<const byte*>(game.EDI);
				pPart->Pitch = 0;
				pPart->Skip = game.Stack<int>(0x98);

				if (GetStoredSamples(pPart->Samples, StoredPicture, source, length, game.EAX))
					HasSampledPart = true;
				else
					std::fill(std::begin(pPart->Samples), std::end(pPart->Samples), source);
			}

			return false;
		}

		pJob->Tint = game.Stack<WORD>(0xB0);
		pJob->Function = GetFunction(pBlitter, pJob->Tint ? 2 : 1);
		pJob->Source = reinterpret_cast<const byte*>(game.EDI);
		pJob->SourcePitch = 0;
		pJob->Length = length;
		pJob->Skip = game.Stack<int>(0x98);
		pJob->Depth = game.ESI;
		pJob->DepthRow = game.Stack<WORD*>(0x14);
		pJob->LightRow = game.Stack<WORD*>(0x18);
		pJob->Brightness = game.Stack<int>(0x9C);
		pJob->Warp = game.EBX;
		// Without a depth shape every row uses the same one, but its contents do not stay the same either.
		pJob->DepthShape = reinterpret_cast<const char*>(CopyRows(game.Stack<const byte*>(0x10), game.Stack<int>(0x30), length, depthRows));
		pJob->DepthShapePitch = hasDepthShape ? length : 0;
		pJob->SlopeError = game.Stack<int>(0x8C);
		pJob->SlopeAdd = game.Stack<int>(0x20);
		pJob->SlopeLimit = game.Stack<int>(0x24);
		pJob->SlopeStep = game.Stack<const int*>(0x38)[4];

		if (!GetStoredSamples(pJob->Samples, StoredPicture, pJob->Source, length, game.EAX))
			pJob->Samples[0] = nullptr;

		AddJob(*pJob);
		return true;
	}

	bool __fastcall RecordPlain(const Registers& game)
	{
		if (!IsGameThread())
			return false;

		const auto pBlitter = game.Stack<void*>(0x70);
		const int sourcePitch = game.Stack<int>(0x74);
		const int length = game.Stack<int>(0x54);
		const int rows = game.ESI;
		const int freshOffset = GetFreshOffset(game.Stack<const byte*>(0x60), sourcePitch, length, rows);
		const auto source = game.Stack<const byte*>(0x60);
		const bool isVehicle = IsAssembling && HasSampledPart && sourcePitch == VoxelSamples::BufferPitch;
		const int vehicleOffset = isVehicle ? GetVehicleOffset(source, length, rows) : -1;
		const int pictures = freshOffset >= 0 ? VoxelSamples::Count : 1;
		const int size = vehicleOffset >= 0 ? GetPartsSize() : SourceIsTemporary ? length * rows * pictures : 0;

		if (sourcePitch <= 0 || length <= 0 || !ReserveCopy(size))
		{
			Finish();
			return false;
		}

		const auto pJob = GetJob(game.Stack<Surface*>(0x30), pBlitter, reinterpret_cast<byte*>(game.EDX), game.Stack<int>(0x68), game.ESI);

		if (!pJob)
		{
			if (const auto pPart = AddVehiclePart(game.Stack<Surface*>(0x30), reinterpret_cast<const byte*>(game.EDX), game.Stack<int>(0x68), pBlitter, 0x7E5B58, length, rows))
			{
				// The game will use this memory again for the next part.
				auto& data = PartData[PartCount - 1];
				const auto pPicture = freshOffset >= 0 ? VoxelSamples::GetCurrent() : nullptr;
				const int pitch = pPicture ? pPicture->Width : sourcePitch;
				data.resize(length * rows * pictures);

				for (int i = 0; i < pictures; ++i)
				{
					const auto rowsBegin = pPicture ? pPicture->Samples[i] + freshOffset : source;
					for (int y = 0; y < rows; ++y)
						memcpy(data.data() + (i * rows + y) * length, rowsBegin + y * pitch, length);
				}

				for (int i = 0; i < VoxelSamples::Count; ++i)
					pPart->Samples[i] = data.data() + (pPicture ? i * rows * length : 0);

				pPart->Pitch = length;
				pPart->Skip = 0;
				HasSampledPart |= pPicture != nullptr;
			}

			return false;
		}

		pJob->Tint = game.Stack<WORD>(0x80);
		pJob->Function = GetFunction(pBlitter, pJob->Tint ? 2 : 1);
		pJob->Source = source;
		pJob->SourcePitch = sourcePitch;
		pJob->Length = length;

		if (vehicleOffset >= 0)
		{
			AddParts(*pJob, vehicleOffset);
		}
		else if (size && freshOffset >= 0)
		{
			const auto pPicture = VoxelSamples::GetCurrent();
			for (int i = 0; i < VoxelSamples::Count; ++i)
				pJob->Samples[i] = CopyRows(pPicture->Samples[i] + freshOffset, pPicture->Width, length, rows);

			pJob->Source = pJob->Samples[0];
			pJob->SourcePitch = length;
		}
		else if (size)
		{
			pJob->Source = CopyRows(pJob->Source, sourcePitch, length, game.ESI);
			pJob->SourcePitch = length;
		}

		pJob->Skip = 0;
		pJob->Depth = game.EBP;
		pJob->DepthRow = game.Stack<WORD*>(0x18);
		pJob->LightRow = game.Stack<WORD*>(0x10);
		pJob->Brightness = game.Stack<int>(0x7C);
		pJob->Warp = game.EBX;
		pJob->DepthShape = nullptr;
		pJob->DepthShapePitch = 0;
		pJob->SlopeError = game.Stack<int>(0x1C);
		pJob->SlopeAdd = game.Stack<int>(0x28);
		pJob->SlopeLimit = game.Stack<int>(0x2C);
		pJob->SlopeStep = game.Stack<const int*>(0x78)[4];
		AddJob(*pJob);
		return true;
	}

	// Copies one picture to another of the same size, such as the terrain, which the game keeps on a surface of its own,
	// to where everything else is drawn on top.
	bool RecordCopy(Surface* pTarget, const RectangleStruct& area, Surface* pSource, const RectangleStruct& sourceArea)
	{
		auto isInside = [](Surface* pSurface, const RectangleStruct& part)
		{
			return part.X >= 0 && part.Y >= 0 && part.Width > 0 && part.Height > 0
				&& part.X + part.Width <= pSurface->GetWidth() && part.Y + part.Height <= pSurface->GetHeight();
		};

		if (!Enabled || (!Started && !Start())
			|| *reinterpret_cast<const DWORD*>(pTarget) != 0x7E85D4 || *reinterpret_cast<const DWORD*>(pSource) != 0x7E85D4 // DSurface
			|| pTarget->GetBytesPerPixel() != 2 || pSource->GetBytesPerPixel() != 2
			|| area.Width != sourceArea.Width || area.Height != sourceArea.Height
			|| !isInside(pTarget, area) || !isInside(pSource, sourceArea))
		{
			return false;
		}

		Finish();
		const auto target = static_cast<byte*>(pTarget->Lock(area.X, area.Y));
		const auto source = target ? static_cast<const byte*>(pSource->Lock(sourceArea.X, sourceArea.Y)) : nullptr;

		if (source)
		{
			Target = pTarget;
			CopiedSurface = pSource;
			auto& job = Queue[QueueEnd % QueueSize];
			job.Blitter = nullptr;
			job.Target = target;
			job.TargetPitch = pTarget->GetPitch();
			job.Source = source;
			job.SourcePitch = pSource->GetPitch();
			job.Length = area.Width * 2;
			job.Top = area.Y;
			job.Bottom = area.Y + area.Height;
			AddJob(job);

			if (pTarget == DSurface::Primary)
				Finish(); // it goes to the screen once it is unlocked

			pSource->Unlock();
		}

		if (target)
			pTarget->Unlock();

		return source != nullptr;
	}


	// ---- Code that replaces parts of the game's functions ----

	// BSurface_DrawSHPFrame, once everything is known: eax = rows
	_declspec(naked) void CompressedRows()
	{
		__asm
		{
			test eax, eax
			jle done
			pushad
			mov ecx, esp
			call RecordCompressed
			test al, al
			popad
			jnz done
			mov edx, 0x437D8F
			jmp edx
		done:
			mov edx, 0x437EE4
			jmp edx
		}
	}

	// The same for uncompressed sprites: esi = rows
	_declspec(naked) void PlainRows()
	{
		__asm
		{
			test esi, esi
			jle done
			pushad
			mov ecx, esp
			call RecordPlain
			test al, al
			popad
			jnz done
			mov eax, 0x437874
			jmp eax
		done:
			mov eax, 0x43797A
			jmp eax
		}
	}

	void __fastcall EnterTactical()
	{
		GameThread = GetCurrentThreadId();
		Active = Enabled;
	}

	// The battlefield is drawn in three passes. The second one ends with the copy of the terrain, after which the game
	// draws the sidebar, on a surface of its own. There is no need to wait for the terrain meanwhile.
	void __fastcall LeaveTactical(int pass)
	{
		if (pass != 1)
			Finish();

		Active = false;
	}

	_declspec(naked) void TacticalDraw_Begin()
	{
		__asm
		{
			pushad
			call EnterTactical
			popad
			mov ebp, ecx
			sub esp, 0x10
			mov eax, 0x6D3D1F
			jmp eax
		}
	}

	_declspec(naked) void TacticalDraw_End()
	{
		__asm
		{
			pushad
			mov ecx, [esp + 0x130] // third argument
			call LeaveTactical
			popad
			pop edi
			pop esi
			pop ebp
			pop ebx
			add esp, 0xF4
			ret 0x0C
		}
	}

	// ---- Everything else that touches the picture, depth or light has to wait ----

	using CopyFromPart = bool(__fastcall*)(Surface*, DWORD, RectangleStruct*, Surface*, RectangleStruct*, bool, bool);
	CopyFromPart OriginalCopy = nullptr;

	// With cnc-ddraw the screen is ordinary memory, which any thread can write to. Otherwise it may be on the graphics card.
	bool IsScreenInMemory = false;

	bool __fastcall CopySurface(Surface* pTarget, DWORD edx, RectangleStruct* pArea, Surface* pSource, RectangleStruct* pSourceArea, bool unknown1, bool unknown2)
	{
		if (!IsGameThread())
			return OriginalCopy(pTarget, edx, pArea, pSource, pSourceArea, unknown1, unknown2);

		const bool isTerrain = pArea == &DSurface::ViewBounds && pSourceArea == pArea && pTarget != pSource && Active.load(std::memory_order_relaxed);
		const bool isScreen = IsScreenInMemory && pTarget == DSurface::Primary && pSource == DSurface::Composite && pArea && pSourceArea;

		if (isTerrain && RecordCopy(pTarget, *pArea, pSource, *pSourceArea))
			return true;

		if (isScreen)
		{
			// The mouse thread locks the screen as well, and a surface can not be locked by two threads at once.
			const auto mouseMutex = *reinterpret_cast<const HANDLE*>(0xB78168);
			const auto wait = mouseMutex ? WaitForSingleObject(mouseMutex, 10) : WAIT_FAILED;

			if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED)
			{
				const bool copied = RecordCopy(pTarget, *pArea, pSource, *pSourceArea);
				ReleaseMutex(mouseMutex);

				if (copied)
					return true;
			}
		}

		if (IsInUse(pTarget) || IsInUse(pSource))
			Finish();

		return OriginalCopy(pTarget, edx, pArea, pSource, pSourceArea, unknown1, unknown2);
	}

	// Forwards a call unchanged, like the frame profiler does.
	template<size_t>
	using StackArgument = DWORD;

	template<DWORD entry, bool lock, typename Indices>
	struct Virtual;

	template<DWORD entry, bool lock, size_t... I>
	struct Virtual<entry, lock, std::index_sequence<I...>>
	{
		using Function = DWORD(__fastcall*)(DWORD, DWORD, StackArgument<I>...);
		static inline Function Original = nullptr;

		static DWORD __fastcall Replacement(DWORD ecx, DWORD edx, StackArgument<I>... args)
		{
			if (IsPending() && IsGameThread() && !(lock && SpriteCalls > 0))
			{
				bool inUse = IsInUse(reinterpret_cast<const Surface*>(ecx));

				if constexpr (sizeof...(I) == 7) // copies from another surface
					inUse = inUse || IsInUse(reinterpret_cast<const Surface*>(std::get<2>(std::tie(args...))));

				if (inUse)
					Finish();
			}

			return Original(ecx, edx, args...);
		}

		static void Install()
		{
			Original = *reinterpret_cast<const Function*>(entry);
			Patch::Apply_VTABLE(entry, reinterpret_cast<DWORD>(&Replacement));
		}
	};

	template<DWORD table, int index, size_t stackArguments, bool lock = false>
	using SurfaceFunction = Virtual<table + 4 * index, lock, std::make_index_sequence<stackArguments>>;

	template<DWORD address, typename Indices>
	struct Call;

	template<DWORD address, size_t... I>
	struct Call<address, std::index_sequence<I...>>
	{
		using Function = DWORD(__fastcall*)(DWORD, DWORD, StackArgument<I>...);
		static inline Function Original = nullptr;

		static DWORD __fastcall Sprite(DWORD ecx, DWORD edx, StackArgument<I>... args)
		{
			if (!IsGameThread())
				return Original(ecx, edx, args...);

			++SpriteCalls;
			const auto result = Original(ecx, edx, args...);
			--SpriteCalls;
			return result;
		}

		static DWORD __fastcall TemporarySprite(DWORD ecx, DWORD edx, StackArgument<I>... args)
		{
			if (!IsGameThread())
				return Original(ecx, edx, args...);

			SourceIsTemporary = true;
			const auto result = Sprite(ecx, edx, args...);
			SourceIsTemporary = false;
			return result;
		}

		// A vehicle that was just put together, or the last piece of it
		static DWORD __fastcall Vehicle(DWORD ecx, DWORD edx, StackArgument<I>... args)
		{
			const auto result = TemporarySprite(ecx, edx, args...);

			if (IsGameThread())
				IsAssembling = false;

			return result;
		}

		// A voxel picture from the game's cache
		static DWORD __fastcall CachedVoxel(DWORD ecx, DWORD edx, StackArgument<I>... args)
		{
			if (!IsGameThread())
				return Original(ecx, edx, args...);

			const auto pSource = reinterpret_cast<BSurface*>(std::get<1>(std::tie(args...)));
			StoredPicture = static_cast<const byte*>(pSource->Buffer.Buffer);
			StoredSamples = SamplingEnabled ? VoxelSamples::Find(StoredPicture) : nullptr;
			const auto result = Sprite(ecx, edx, args...);
			StoredSamples = nullptr;
			return result;
		}

		// A voxel picture that was not in the cache
		static DWORD __fastcall FreshVoxel(DWORD ecx, DWORD edx, StackArgument<I>... args)
		{
			IsFreshVoxel = true;
			const auto result = Original(ecx, edx, args...);
			IsFreshVoxel = false;
			return result;
		}

		// The game compresses the picture of a shadow into its cache, possibly where another picture used to be.
		static DWORD __fastcall StoreShadow(DWORD ecx, DWORD edx, StackArgument<I>... args)
		{
			VoxelSamples::DiscardCurrent();
			return StoreVoxel(ecx, edx, args...);
		}

		// The same for the picture of an object. Its samples are kept as well.
		static DWORD __fastcall StoreVoxel(DWORD ecx, DWORD edx, StackArgument<I>... args)
		{
			const auto result = Original(ecx, edx, args...);

			if (const auto pEntry = reinterpret_cast<const VoxelCacheStruct*>(result))
			{
				if (VoxelSamples::IsStored(pEntry->Buffer))
				{
					Finish();
					IsAssembling = false; // its parts may be gone
					VoxelSamples::Remove(pEntry->Buffer);
				}

				VoxelSamples::Store(pEntry->Buffer);
			}

			return result;
		}

		static DWORD __fastcall AfterFlush(DWORD ecx, DWORD edx, StackArgument<I>... args)
		{
			Finish();
			IsAssembling = false; // its parts are gone
			VoxelSamples::RemoveAll();
			return Original(ecx, edx, args...);
		}

		static void Install(Function replacement)
		{
			Original = reinterpret_cast<Function>(address + 5 + *reinterpret_cast<const DWORD*>(address + 1));
			Patch::Apply_CALL(address, reinterpret_cast<DWORD>(replacement));
		}
	};

	template<DWORD address, size_t stackArguments>
	using CallSite = Call<address, std::make_index_sequence<stackArguments>>;

	bool IsCacheable = false; // otherwise the game builds the picture again in every frame

	float* __fastcall RenderVoxel(float* result)
	{
		if (IsCacheable && SamplingEnabled && Enabled && IsGameThread())
			return VoxelSamples::Render(result);

		VoxelSamples::DiscardCurrent();
		return reinterpret_cast<float*(__fastcall*)(float*)>(0x754510)(result);
	}

	bool IsUnchanged()
	{
		struct Code
		{
			DWORD Address;
			std::initializer_list<byte> Bytes;
		};

		static const Code codes[] =
		{
			{ 0x437D87, { 0x85, 0xC0, 0x0F, 0x8E } }, // test eax, eax; jle
			{ 0x43786C, { 0x85, 0xF6, 0x0F, 0x8E } }, // test esi, esi; jle
			{ 0x6D3D1A, { 0x8B, 0xE9, 0x83, 0xEC, 0x10 } }, // mov ebp, ecx; sub esp, 10h
			{ 0x6D4B3E, { 0x5F, 0x5E, 0x5D, 0x5B, 0x81, 0xC4 } }, // pop edi, esi, ebp, ebx; add esp
			{ 0x4AF1BF, { 0xE8 } }, { 0x4AF269, { 0xE8 } }, { 0x4AF323, { 0xE8 } }, { 0x707736, { 0xE8 } },
			{ 0x706AE0, { 0xE8 } }, { 0x706E38, { 0xE8 } },
			{ 0x73B377, { 0xE8 } }, { 0x73B3E5, { 0xE8 } }, { 0x73B446, { 0xE8 } },
		};

		for (const auto& code : codes)
		{
			if (!std::equal(code.Bytes.begin(), code.Bytes.end(), reinterpret_cast<const byte*>(code.Address)))
			{
				Debug::Log("[ThreadedDrawing] Not installed: the code at 0x%X is already replaced.\n", code.Address);
				return false;
			}
		}

		return true;
	}
}

void ThreadedDrawing::Install(int threads)
{
	using namespace ThreadedDrawingImpl;

	if (Installed || !IsUnchanged())
		return;

	Threads = threads;

	Patch::Apply_LJMP(0x437D87, &CompressedRows);
	Patch::Apply_LJMP(0x43786C, &PlainRows);
	Patch::Apply_LJMP(0x6D3D1A, &TacticalDraw_Begin);
	Patch::Apply_LJMP(0x6D4B3E, &TacticalDraw_End);

	// Sprites from SHP files, cached voxel pictures, and pictures that were just put together in memory.
	CallSite<0x4AF1BF, 13>::Install(&CallSite<0x4AF1BF, 13>::Sprite);
	CallSite<0x4AF269, 10>::Install(&CallSite<0x4AF269, 10>::Sprite);
	CallSite<0x707736, 13>::Install(&CallSite<0x707736, 13>::CachedVoxel);
	CallSite<0x4AF323, 10>::Install(&CallSite<0x4AF323, 10>::TemporarySprite);
	CallSite<0x73B377, 10>::Install(&CallSite<0x73B377, 10>::TemporarySprite);
	CallSite<0x73B3E5, 10>::Install(&CallSite<0x73B3E5, 10>::Vehicle);
	CallSite<0x73B446, 10>::Install(&CallSite<0x73B446, 10>::Vehicle);

	// These throw away the cached voxel pictures when the cache is full.
	CallSite<0x706AE0, 0>::Install(&CallSite<0x706AE0, 0>::AfterFlush);
	CallSite<0x706E38, 0>::Install(&CallSite<0x706E38, 0>::AfterFlush);

	const auto wrapper = GetModuleHandleA("ddraw.dll");
	IsScreenInMemory = wrapper && GetProcAddress(wrapper, "GameHandlesClose") && GetProcAddress(wrapper, "pvBmpBits");

	// DSurface: copies and fills go through DirectDraw, all else through Lock.
	OriginalCopy = *reinterpret_cast<const CopyFromPart*>(0x7E85D4 + 4 * 2);
	Patch::Apply_VTABLE(0x7E85D4 + 4 * 2, reinterpret_cast<DWORD>(&CopySurface));
	SurfaceFunction<0x7E85D4, 3, 7>::Install();
	SurfaceFunction<0x7E85D4, 4, 3>::Install();
	SurfaceFunction<0x7E85D4, 5, 2>::Install();
	SurfaceFunction<0x7E85D4, 6, 1>::Install();
	SurfaceFunction<0x7E85D4, 7, 3>::Install();
	SurfaceFunction<0x7E85D4, 23, 2, true>::Install();
	// BSurface: the depth and light buffers and temporary pictures.
	SurfaceFunction<0x7E2070, 23, 2, true>::Install();

	Installed = true;
	Enabled = true;
	Debug::Log("[ThreadedDrawing] Installed.\n");
}

DEFINE_HOOK(0x706640, TechnoClass_DrawVoxel_Supersampling, 0x5)
{
	using namespace ThreadedDrawingImpl;

	if (SamplingInstalled)
	{
		GET(TechnoClass*, pThis, ECX);
		GET_STACK(const int, key, 0xC);
		GET_STACK(const void*, pCache, 0x10);

		VoxelSamples::DiscardCurrent();
		IsCacheable = key != -1 && pCache && !pThis->GetTechnoType()->DisableVoxelCache;
	}

	return 0;
}

// The game is about to put the parts of a vehicle together.
DEFINE_HOOK(0x73B586, UnitClass_DrawVXL_Supersampling, 0x7)
{
	ThreadedDrawingImpl::StartVehicle();
	return 0;
}

void ThreadedDrawing::InstallVoxelSupersampling()
{
	using namespace ThreadedDrawingImpl;

	if (!Installed || SamplingInstalled)
		return;

	for (const DWORD address : { 0x706FEF, 0x707235, 0x706A11, 0x706AFD, 0x706D52, 0x706E51 })
	{
		if (*reinterpret_cast<const byte*>(address) != 0xE8)
		{
			Debug::Log("[ThreadedDrawing] No voxel supersampling: the code at 0x%X is already replaced.\n", address);
			return;
		}
	}

	Patch::Apply_CALL(0x706FEF, &RenderVoxel);
	CallSite<0x707235, 11>::Install(&CallSite<0x707235, 11>::FreshVoxel);
	// Vehicles, twice because the game tries again after emptying a full cache, and shadows, which have no samples
	// but can take the place of a picture that had them.
	CallSite<0x706A11, 2>::Install(&CallSite<0x706A11, 2>::StoreVoxel);
	CallSite<0x706AFD, 2>::Install(&CallSite<0x706AFD, 2>::StoreVoxel);
	CallSite<0x706D52, 2>::Install(&CallSite<0x706D52, 2>::StoreShadow);
	CallSite<0x706E51, 2>::Install(&CallSite<0x706E51, 2>::StoreShadow);

	SamplingInstalled = true;
	SamplingEnabled = true;
	Debug::Log("[ThreadedDrawing] Voxel supersampling installed.\n");
}

bool ThreadedDrawing::IsVoxelSupersamplingInstalled()
{
	return ThreadedDrawingImpl::SamplingInstalled;
}

bool ThreadedDrawing::IsVoxelSupersamplingEnabled()
{
	return ThreadedDrawingImpl::SamplingEnabled;
}

void ThreadedDrawing::SetVoxelSupersamplingEnabled(bool enabled)
{
	using namespace ThreadedDrawingImpl;

	if (!SamplingInstalled || enabled == SamplingEnabled)
		return;

	Finish();
	IsAssembling = false;
	VoxelSamples::DiscardCurrent();
	VoxelSamples::RemoveAll();

	// Pictures that were made without samples stay that way, so the game has to make all of them again.
	if (enabled)
		reinterpret_cast<void(__cdecl*)()>(0x5F99E0)();

	SamplingEnabled = enabled;
}

void ThreadedDrawing::SetEnabled(bool enabled)
{
	using namespace ThreadedDrawingImpl;

	if (!Installed || (Started && !WakeUp))
		return;

	Finish();
	Enabled = enabled;
}

bool ThreadedDrawing::IsInstalled()
{
	return ThreadedDrawingImpl::Installed;
}

bool ThreadedDrawing::IsEnabled()
{
	return ThreadedDrawingImpl::Enabled;
}

void ThreadedDrawing::Finish()
{
	ThreadedDrawingImpl::Finish();
}
