// Checks voxel supersampling without starting the game: maps gamemd.exe into this process and runs its own voxel and
// sprite code together with ThreadedDrawing. Nothing is written to the game's folder.
// Build with tests/VoxelSamples.bat, then: VoxelSamples.exe <gamemd.exe> <folder for pictures>
#include "../src/Misc/ThreadedDrawing.cpp"
#include "../src/Misc/VoxelSamples.cpp"

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <string>

// ---- Stand-ins for the parts of Phobos that are not needed ----

static void Write(DWORD address, const void* data, size_t size) { memcpy(reinterpret_cast<void*>(address), data, size); }
static void WriteJump(DWORD address, DWORD pointer, byte code)
{
	byte bytes[5] { code };
	const DWORD offset = pointer - address - 5;
	memcpy(bytes + 1, &offset, 4);
	Write(address, bytes, 5);
}
void Patch::Apply_LJMP(DWORD offset, DWORD pointer) { WriteJump(offset, pointer, 0xE9); }
void Patch::Apply_CALL(DWORD offset, DWORD pointer) { WriteJump(offset, pointer, 0xE8); }
void Patch::Apply() { Write(this->offset, this->pData, this->size); }
void Debug::Log(const char* format, ...) { va_list args; va_start(args, format); vprintf(format, args); va_end(args); }

static int Failures = 0;
static void Check(bool passed, const char* name)
{
	printf("%s  %s\n", passed ? "ok  " : "FAIL", name);
	Failures += !passed;
}

constexpr DWORD GameSize = 0xC00000;

// The game only works at its own address, which has to be reserved before Windows puts something else there.
static int StartWithMemory()
{
	STARTUPINFOA startup { sizeof(startup) };
	PROCESS_INFORMATION process {};
	SetEnvironmentVariableA("VOXELSAMPLES_CHILD", "1");
	if (!CreateProcessA(nullptr, GetCommandLineA(), nullptr, nullptr, TRUE, CREATE_SUSPENDED, nullptr, nullptr, &startup, &process)) return 2;
	if (!VirtualAllocEx(process.hProcess, reinterpret_cast<void*>(0x400000), GameSize, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE))
	{
		printf("the game's address is not free: %lu\n", GetLastError());
		TerminateProcess(process.hProcess, 2);
	}
	ResumeThread(process.hThread);
	WaitForSingleObject(process.hProcess, INFINITE);
	DWORD result = 2;
	GetExitCodeProcess(process.hProcess, &result);
	return static_cast<int>(result);
}

static LONG WINAPI ReportCrash(EXCEPTION_POINTERS* info)
{
	printf("CRASH %08lX at %p, access %08lX\n", info->ExceptionRecord->ExceptionCode, info->ExceptionRecord->ExceptionAddress, info->ExceptionRecord->NumberParameters > 1 ? info->ExceptionRecord->ExceptionInformation[1] : 0);
	TerminateProcess(GetCurrentProcess(), 3);
	return 0;
}

static bool MapGame(const char* path)
{
	FILE* file = fopen(path, "rb");
	if (!file) return false;
	std::vector<byte> data;
	fseek(file, 0, SEEK_END); data.resize(ftell(file)); fseek(file, 0, SEEK_SET);
	fread(data.data(), 1, data.size(), file); fclose(file);
	const auto pe = reinterpret_cast<const IMAGE_NT_HEADERS32*>(data.data() + reinterpret_cast<const IMAGE_DOS_HEADER*>(data.data())->e_lfanew);
	const auto base = reinterpret_cast<byte*>(0x400000); // reserved by StartWithMemory
	if (pe->OptionalHeader.SizeOfImage > GameSize) return false;
	const auto sections = IMAGE_FIRST_SECTION(pe);
	for (int i = 0; i < pe->FileHeader.NumberOfSections; ++i)
		memcpy(base + sections[i].VirtualAddress, data.data() + sections[i].PointerToRawData, std::min(sections[i].SizeOfRawData, sections[i].Misc.VirtualSize));
	return true;
}

static DWORD FindVTable(const char* name)
{
	for (DWORD table = 0x7E5360; table <= 0x7E5B70; table += 4)
	{
		const DWORD locator = *reinterpret_cast<DWORD*>(table - 4);
		if (locator < 0x7F0000 - 0x20000 || locator > 0x810000) continue;
		const DWORD type = reinterpret_cast<DWORD*>(locator)[3];
		if (type < 0x800000 || type > 0xB00000) continue;
		if (strstr(reinterpret_cast<const char*>(type + 8), name) == reinterpret_cast<const char*>(type + 8)) return table;
	}
	printf("no vtable for %s\n", name);
	exit(2);
}

// ---- A tank ----

struct Model
{
	int SX, SY, SZ;
	std::vector<int> Starts, Ends;
	std::vector<byte> Data;
	DWORD Layer[3] {};
	byte Tail[164] {};
	DWORD Library[8] {};

	template<typename T> Model(int sx, int sy, int sz, const T& color) : SX(sx), SY(sy), SZ(sz)
	{
		for (int y = 0; y < sy; ++y) for (int x = 0; x < sx; ++x)
		{
			const auto start = static_cast<int>(Data.size());
			bool any = false;
			for (int z = 0; z < sz;)
			{
				int skip = 0; while (z < sz && !color(x, y, z)) { ++z; ++skip; }
				std::vector<byte> run; while (z < sz && color(x, y, z)) run.push_back(static_cast<byte>(color(x, y, z++)));
				any |= !run.empty();
				Data.push_back(static_cast<byte>(skip)); Data.push_back(static_cast<byte>(run.size()));
				for (byte c : run) { Data.push_back(c); Data.push_back(0); }
				Data.push_back(static_cast<byte>(run.size()));
			}
			if (any) { Starts.push_back(start); Ends.push_back(static_cast<int>(Data.size()) - 1); }
			else { Data.resize(start); Starts.push_back(-1); Ends.push_back(-1); }
		}
		const DWORD pointers[3] { DWORD(Starts.data()), DWORD(Ends.data()), DWORD(Data.data()) };
		memcpy(Tail, pointers, 12);
		Tail[160] = byte(sx); Tail[161] = byte(sy); Tail[162] = byte(sz); Tail[163] = 4;
		Library[4] = DWORD(Layer); Library[5] = DWORD(Tail);
	}
};

static float* const Minimum = reinterpret_cast<float*>(0xB2D5E0);
static float* const Maximum = reinterpret_cast<float*>(0xB2D948);

static void AddSection(Model& model, float ox, float oy, float oz, double yaw, float scale)
{
	const int index = *reinterpret_cast<int*>(0xB2D820);
	auto& section = VoxelSamples::Sections[index];
	auto f = reinterpret_cast<float*>(&section);
	auto d = reinterpret_cast<DWORD*>(&section);
	d[0] = DWORD(model.Library); d[1] = d[2] = 0;
	for (int i = 0; i < 3; ++i) { f[4 + i] = 1e4f; f[7 + i] = -1e4f; }
	const float hx = model.SX * .5f, hy = model.SY * .5f;
	const float px[] { hx, hx, -hx, -hx }, py[] { hy, -hy, -hy, hy };
	for (int c = 0; c < 8; ++c)
	{
		const double x = px[c % 4] + ox, y = py[c % 4] + oy, z = oz + (c >= 4 ? model.SZ : 0);
		const double wx = x * cos(yaw) - y * sin(yaw), wy = x * sin(yaw) + y * cos(yaw);
		const float p[3] { float(wx * scale), float(-(wy * .5 + z * .866) * scale), float((-wy * .866 + z * .5) * scale) };
		for (int i = 0; i < 3; ++i)
		{
			section.Corners[c][i] = p[i];
			if (i == 2 && p[2] < f[6]) d[3] = c;
			f[4 + i] = std::min(f[4 + i], p[i]); f[7 + i] = std::max(f[7 + i], p[i]);
			Minimum[i] = std::min(Minimum[i], p[i]); Maximum[i] = std::max(Maximum[i], p[i]);
		}
	}
	*reinterpret_cast<int*>(0xB2D820) = index + 1;
}

static Model* Hull; static Model* Turret;

static void Prepare(double facing, double turret, float scale = 0.8f)
{
	reinterpret_cast<int(*)()>(0x753E00)();
	AddSection(*Hull, 0, 0, 0, facing, scale);
	AddSection(*Turret, 5, 0, 10, facing + turret, scale);
}

// ---- Drawing ----

constexpr int Width = 640, Height = 256;
static WORD Screen[Width * Height];
static struct { DWORD vtable; int Width, Height, LockLevel, BytesPerPixel; void* Pixels; int Size; bool Allocated; } Depth, Light;
static struct { DWORD vtable; int Width, Height, LockLevel, BytesPerPixel; byte rest[32]; } Target;
static void* __fastcall LockScreen(void*, void*, int x, int y) { return Screen + y * Width + x; }
static bool __fastcall UnlockScreen(void*, void*) { return true; }
static int __fastcall GetPitch(void*, void*) { return Width * 2; }

static std::vector<WORD> DepthPixels(Width* Height), LightPixels(Width* Height);

static void Clear(int depthOffset = 0)
{
	for (int y = 0; y < Height; ++y) for (int x = 0; x < Width; ++x)
		Screen[y * Width + x] = static_cast<WORD>(((x / 8 + y / 8) % 2) ? 0x5386 : 0x4B25);
	std::fill(DepthPixels.begin(), DepthPixels.end(), WORD(0xFFFF));
	std::fill(LightPixels.begin(), LightPixels.end(), WORD(127));
	ZBuffer::Instance->BufferOffset = depthOffset;
}

struct SpriteBlitter { DWORD vtable; const void* Palette; const void* Remapper; DWORD Mask; DWORD Rest[4]; };

using CachedSite = ThreadedDrawingImpl::CallSite<0x707736, 13>;
using StoreSite = ThreadedDrawingImpl::CallSite<0x706A11, 2>;

static VoxelCacheStruct* Store(float* shape)
{
	return reinterpret_cast<VoxelCacheStruct*>(StoreSite::StoreVoxel(0x887460, 0, 0xB2D928, DWORD(shape)));
}

static void DrawCached(VoxelCacheStruct* entry, SpriteBlitter& blitter, int x, int y, WORD tint = 0)
{
	RectangleStruct clip { 0, 0, Width, Height }, to { x + entry->X, y + entry->Y, entry->Width, entry->Height }, all { 0, 0, entry->Width, entry->Height };
	struct { DWORD vtable; int W, H, Lock, Bytes; void* Pixels; int Size; bool Allocated; } source { 0x7E2070, entry->Width, entry->Height, 0, 1, entry->Buffer, entry->Width * entry->Height, false };
	CachedSite::CachedVoxel(DWORD(&Target), DWORD(&clip), DWORD(&to), DWORD(&source), DWORD(&all), DWORD(&all), DWORD(&blitter), 0, 0, 1000, 0, 0, 0, 0, tint);
}

static void DrawFresh(float* shape, SpriteBlitter& blitter, int x, int y, WORD tint = 0)
{
	const auto offset = reinterpret_cast<const int*>(shape);
	RectangleStruct clip { 0, 0, Width, Height };
	Point2D position { x + offset[0], y + offset[1] };
	static byte palette[1024]; // only asked whether it is there
	using Function = DWORD(__fastcall*)(void*, void*, DWORD, const void*, Point2D*, RectangleStruct*, int, SpriteBlitter*, int, int, int, int, int);
	ThreadedDrawingImpl::IsFreshVoxel = true;
	reinterpret_cast<Function>(0x4AF2A0)(&Target, palette, 0xB2D928, offset + 2, &position, &clip, 0, &blitter, 0, 0, 1000, tint, 0);
	ThreadedDrawingImpl::IsFreshVoxel = false;
}

static std::vector<WORD> Finished() { ThreadedDrawing::Finish(); return { Screen, Screen + Width * Height }; }

static void Save(const std::string& path, const std::vector<WORD>& pixels, int width, int height, int zoom)
{
	FILE* file = fopen(path.c_str(), "wb");
	fprintf(file, "P6 %d %d 255\n", width * zoom, height * zoom);
	for (int y = 0; y < height * zoom; ++y) for (int x = 0; x < width * zoom; ++x)
	{
		const WORD c = pixels[y / zoom * Width + x / zoom];
		const byte rgb[3] { byte((c >> 11) * 255 / 31), byte((c >> 5 & 63) * 255 / 63), byte((c & 31) * 255 / 31) };
		fwrite(rgb, 1, 3, file);
	}
	fclose(file);
}

static double Milliseconds()
{
	LARGE_INTEGER time, frequency; QueryPerformanceCounter(&time); QueryPerformanceFrequency(&frequency);
	return time.QuadPart * 1000.0 / frequency.QuadPart;
}

// Lets the caller run code more often and returns the best time in microseconds.
template<typename T> static double Measure(const T& code)
{
	double best = 1e9;
	for (int i = 0; i < 40; ++i)
	{
		const double start = Milliseconds();
		for (int j = 0; j < 32; ++j) code(j);
		best = std::min(best, (Milliseconds() - start) * 1000 / 32);
	}
	return best;
}

int __cdecl main(int count, char** arguments)
{
	setvbuf(stdout, nullptr, _IONBF, 0);
	if (!getenv("VOXELSAMPLES_CHILD")) return StartWithMemory();
	SetUnhandledExceptionFilter(&ReportCrash);
	if (count < 3 || !MapGame(arguments[1])) { printf("could not map the game\n"); return 2; }
	const std::string folder = arguments[2];

	// What the game sets up when it starts
	const DWORD voxelSurface[] { 0x7E2070, 256, 256, 0, 1, 0xB2FF78, 0x10000, 0 };
	Write(0xB2D928, voxelSurface, sizeof(voxelSurface));
	Drawing::GreenShiftRight = 2;
	static byte arena[0x3D0900];
	const DWORD cache[] { DWORD(arena), sizeof(arena), DWORD(arena) };
	Write(0x887460, cache, sizeof(cache));
	Depth = { 0x7E2070, Width, Height, 0, 2, DepthPixels.data(), Width * Height * 2, false };
	Light = { 0x7E2070, Width, Height, 0, 2, LightPixels.data(), Width * Height * 2, false };
	Target = { 0x7E85D4, Width, Height, 0, 2 };
	const DWORD lock = DWORD(&LockScreen), unlock = DWORD(&UnlockScreen), pitch = DWORD(&GetPitch);
	Write(0x7E85D4 + 4 * 23, &lock, 4); Write(0x7E85D4 + 4 * 24, &unlock, 4); Write(0x7E85D4 + 4 * 29, &pitch, 4);
	const DWORD depth[] { 0, 0, Width, Height, 0, DWORD(&Depth), DWORD(DepthPixels.data()), DWORD(DepthPixels.data() + Width * Height), Width * Height * 2, 30000, Width, Height };
	const DWORD light[] { 0, 0, Width, Height, 0, DWORD(&Light), DWORD(LightPixels.data()), DWORD(LightPixels.data() + Width * Height), Width * Height * 2, 254, Width, Height };
	static DWORD depthObject[12], lightObject[12];
	memcpy(depthObject, depth, sizeof(depth)); memcpy(lightObject, light, sizeof(light));
	ZBuffer::Instance = reinterpret_cast<ZBuffer*>(depthObject); ABuffer::Instance = reinterpret_cast<ABuffer*>(lightObject);

	static WORD palette[65536], remapper[256 * 256 + 4];
	for (int i = 0; i < 65536; ++i) palette[i] = 0;
	const int shades[6][3] { { 90, 105, 70 }, { 150, 165, 115 }, { 120, 135, 90 }, { 180, 40, 35 }, { 60, 65, 60 }, { 40, 40, 45 } };
	for (int i = 0; i < 6; ++i) palette[i + 1] = WORD((shades[i][0] >> 3) << 11 | (shades[i][1] >> 2) << 5 | shades[i][2] >> 3);
	SpriteBlitter compressed { FindVTable(".?AV?$RLEBlitTransXlatAlphaZRead@"), palette, remapper };
	SpriteBlitter compressedWrite { FindVTable(".?AV?$RLEBlitTransXlatAlphaZReadWrite@"), palette, remapper };
	SpriteBlitter plain { FindVTable(".?AV?$BlitTransXlatAlphaZRead@"), palette, remapper };
	SpriteBlitter plainWrite { FindVTable(".?AV?$BlitTransXlatAlphaZReadWrite@"), palette, remapper };

	Model hull(44, 24, 10, [](int x, int y, int z) -> int
	{
		if (x - z * 2 < 0 || x > 43 - z / 2) return 0;
		const bool track = y < 5 || y > 18;
		if (track && z < 7) return z == 6 ? 5 : 6;
		if (z < 2) return 0;
		return z == 9 ? (y > 9 && y < 14 && x > 24 ? 4 : 2) : (y == 5 || y == 18 ? 1 : 3);
	});
	Model turret(40, 14, 7, [](int x, int y, int z) -> int
	{
		if (x < 22) return y > 5 && y < 8 && z > 2 && z < 5 ? 5 : 0;
		if ((x < 26 && (y < 3 || y > 10))) return 0;
		return z == 6 ? 2 : y == 0 || y == 13 ? 1 : 3;
	});
	Hull = &hull; Turret = &turret;

	ThreadedDrawing::Install(3);
	ThreadedDrawing::InstallVoxelSupersampling();
	Check(ThreadedDrawingImpl::SamplingInstalled, "all patches fit the game's code");
	using namespace ThreadedDrawingImpl;
	EnterTactical();
	const auto original = reinterpret_cast<float*(__fastcall*)(float*)>(0x754510);
	float shape[6], other[6];

	// The game's own picture and numbers stay the same
	bool sameShape = true, samePicture = true, differs = false, sameStored = true, roundTrip = true;
	for (int depthTest = 0; depthTest < 2; ++depthTest)
	{
		*reinterpret_cast<BOOL*>(0xB43180) = depthTest;
		for (int i = 0; i < 64; ++i)
		{
			static byte before[0x10000];
			Prepare(i * .0982, i * .31);
			original(shape); memcpy(before, VoxelSamples::Buffer, sizeof(before));
			Prepare(i * .0982, i * .31);
			IsCacheable = true; RenderVoxel(other);
			sameShape &= !memcmp(shape, other, sizeof(shape));
			samePicture &= !memcmp(before, VoxelSamples::Buffer, sizeof(before));
			const auto picture = VoxelSamples::GetCurrent();
			if (!picture) { sameShape = false; continue; }
			const int size = picture->Width * picture->Height;
			for (int s = 1; s < 4; ++s) differs |= memcmp(picture->Samples[0], picture->Samples[s], size) != 0;

			const auto entry = Store(shape);
			const auto stored = VoxelSamples::Find(entry->Buffer);
			for (int s = 0; s < 4 && stored; ++s)
			{
				auto data = stored->Samples[s];
				for (int y = 0; y < picture->Height; ++y)
				{
					std::vector<byte> row;
					const auto end = data + *reinterpret_cast<const WORD*>(data);
					for (data += 2; data < end; ++data)
					{
						if (*data) row.push_back(*data);
						else row.insert(row.end(), *++data, byte(0));
					}
					roundTrip &= data == end && row.size() == size_t(picture->Width) && !memcmp(row.data(), picture->Samples[s] + y * picture->Width, row.size());
				}
			}
			sameStored &= stored != nullptr;
		}
	}
	*reinterpret_cast<BOOL*>(0xB43180) = 0;
	Check(sameShape, "size and position are unchanged");
	Check(samePicture, "the game's own picture is unchanged");
	Check(differs, "the samples are not all the same");
	Check(sameStored, "samples are kept with the cached picture");
	Check(roundTrip, "compressing loses nothing");

	auto build = [&](double facing) { Prepare(facing, .5); IsCacheable = true; RenderVoxel(shape); return Store(shape); };

	// Cached and new pictures take different ways and must look the same, also when cut off or partly hidden
	bool same = true, correct = true, depthSame = true, wrapped = true;
	const int places[][2] { { 100, 64 }, { 5, 10 }, { 636, 128 }, { 320, 250 }, { 300, 192 } };
	for (int write = 0; write < 2; ++write) for (const auto& place : places) for (int i = 0; i < 16; ++i)
	{
		auto entry = build(i * .39);
		VoxelSamples::Picture picture = *VoxelSamples::GetCurrent();
		auto hide = [&] { for (int y = 0; y < Height; ++y) for (int x = 0; x < Width; ++x) if ((x + y) % 23 < 6) DepthPixels[y * Width + x] = 0; };
		Clear(); hide(); const auto background = std::vector<WORD>(Screen, Screen + Width * Height); const auto depthBefore = DepthPixels;
		DrawFresh(shape, write ? plainWrite : plain, place[0], place[1]);
		const auto fresh = Finished(); const auto freshDepth = DepthPixels;
		Clear(); hide(); DrawCached(entry, write ? compressedWrite : compressed, place[0], place[1]);
		const auto cached = Finished();
		same &= fresh == cached; depthSame &= freshDepth == DepthPixels;

		// The straightforward calculation
		const auto position = reinterpret_cast<const int*>(shape);
		for (int y = 0; y < Height; ++y) for (int x = 0; x < Width; ++x)
		{
			const int sx = x - place[0] - position[0], sy = y - place[1] - position[1];
			const WORD ground = background[y * Width + x]; WORD expected = ground;
			if (sx >= 0 && sy >= 0 && sx < picture.Width && sy < picture.Height && depthBefore[y * Width + x])
			{
				int r = 2, g = 2, b = 2;
				for (const auto sample : picture.Samples)
				{
					const byte color = sample[sy * picture.Width + sx]; const WORD c = color ? palette[color] : ground;
					r += c >> 11; g += c >> 5 & 63; b += c & 31;
				}
				expected = WORD(r / 4 << 11 | g / 4 << 5 | b / 4);
			}
			correct &= expected == cached[y * Width + x];
		}

		// The depth buffer is a ring whose start moves while scrolling
		Clear((Width * 70 + 311) * 2); DrawCached(entry, write ? compressedWrite : compressed, place[0], place[1]); const auto moved = Finished();
		Clear(); DrawCached(entry, write ? compressedWrite : compressed, place[0], place[1]);
		wrapped &= moved == Finished();
	}
	Check(same, "cached and new pictures look the same");
	Check(depthSame, "cached and new pictures leave the same depth");
	Check(correct, "every pixel is the average of its four samples");
	Check(wrapped, "same picture while scrolling");

	// A new entry at the same place in the cache must not use old samples
	auto entry = build(1);
	Write(0x887468, cache + 2, 4);
	ThreadedDrawingImpl::CallSite<0x706D52, 2>::Original = StoreSite::Original;
	Write(0x887468, &entry, 4);
	CallSite<0x706D52, 2>::StoreShadow(0x887460, 0, 0xB2D928, DWORD(shape));
	Check(!VoxelSamples::Find(entry->Buffer), "a shadow does not inherit samples");
	IsCacheable = false; Prepare(1, 1); RenderVoxel(shape);
	Check(!VoxelSamples::GetCurrent(), "pictures outside the cache are not sampled");

	// Pictures: normal, sampled and what an unlimited number of samples would give
	Write(0x887468, cache + 2, 4); VoxelSamples::RemoveAll();
	Clear();
	const auto ground = std::vector<WORD>(Screen, Screen + Width * Height);
	std::vector<double> reference(Width * Height * 3);
	std::vector<WORD> pictures[2];
	for (int sampled = 0; sampled < 2; ++sampled)
	{
		Clear();
		for (int i = 0; i < 6; ++i)
		{
			Prepare(i * .45 + .2, i * .4); IsCacheable = sampled != 0; RenderVoxel(shape);
			DrawCached(Store(shape), compressed, 32 + i * 52, 32);
		}
		pictures[sampled] = Finished();
	}
	constexpr int Many = 16;
	for (int a = 0; a < Many * Many; ++a)
	{
		Clear(); VoxelSamples::RemoveAll(); Write(0x887468, cache + 2, 4);
		for (int i = 0; i < 6; ++i)
		{
			Prepare(i * .45 + .2, i * .4);
			for (int s = 0; s < VoxelSamples::SectionCount; ++s) for (auto& corner : VoxelSamples::Sections[s].Corners)
				{ corner[0] += (a % Many + .5f) / Many - .5f; corner[1] += (a / Many + .5f) / Many - .5f; }
			IsCacheable = false; RenderVoxel(shape); DrawCached(Store(shape), compressed, 32 + i * 52, 32);
		}
		const auto one = Finished();
		for (int p = 0; p < Width * Height; ++p) { reference[p * 3] += (one[p] >> 11) * 2.0; reference[p * 3 + 1] += one[p] >> 5 & 63; reference[p * 3 + 2] += (one[p] & 31) * 2.0; }
	}
	double errors[2] {}; int pixels = 0;
	for (int p = 0; p < Width * Height; ++p)
	{
		const double r = reference[p * 3] / 256, g = reference[p * 3 + 1] / 256, b = reference[p * 3 + 2] / 256;
		if (pictures[0][p] == ground[p] && pictures[1][p] == ground[p]) continue;
		++pixels;
		for (int s = 0; s < 2; ++s) { const WORD c = pictures[s][p]; errors[s] += pow((c >> 11) * 2 - r, 2) + pow((c >> 5 & 63) - g, 2) + pow((c & 31) * 2 - b, 2); }
	}
	for (auto& e : errors) e = sqrt(e / 3 / pixels) / 63 * 100;
	printf("difference from 256 samples: normal %.2f%%, supersampled %.2f%%\n", errors[0], errors[1]);
	Check(errors[1] < errors[0] * .6, "closer to the ideal picture");
	Save(folder + "/normal.ppm", pictures[0], 330, 64, 4); Save(folder + "/sampled.ppm", pictures[1], 330, 64, 4);

	// Costs
	for (const float scale : { .5f, .8f, 1.2f })
	{
		const double prepare = Measure([&](int j) { Prepare(j * .19, .5, scale); });
		const double once = Measure([&](int j) { Prepare(j * .19, .5, scale); original(shape); }) - prepare;
		const double sampled = Measure([&](int j) { Prepare(j * .19, .5, scale); VoxelSamples::Render(shape); }) - prepare;
		static byte key; const double store = Measure([&](int) { VoxelSamples::Store(&key); }); VoxelSamples::Remove(&key);
		const auto picture = VoxelSamples::GetCurrent();
		printf("%3dx%-3d build: normal %.1f us, supersampled %.1f us + %.1f us to keep it\n", picture->Width, picture->Height, once, sampled, store);
	}
	Write(0x887468, cache + 2, 4); Clear();
	entry = build(.7);
	const auto samples = VoxelSamples::Find(entry->Buffer);
	Job jobs[2] {};
	RectangleStruct unusedRect {}; (void)unusedRect;
	for (int s = 0; s < 2; ++s)
	{
		auto& job = jobs[s];
		job.Blitter = &compressed; job.Function = GetFunction(&compressed, 1); job.Target = reinterpret_cast<byte*>(Screen); job.TargetPitch = Width * 2;
		job.Source = static_cast<const byte*>(entry->Buffer); job.Length = entry->Width; job.Bottom = entry->Height; job.DepthRow = DepthPixels.data(); job.LightRow = LightPixels.data();
		job.Brightness = 1000; job.DepthShape = reinterpret_cast<const char*>(0x89C568); job.SlopeLimit = 1000000;
		if (s) std::copy(std::begin(samples->Samples), std::end(samples->Samples), job.Samples);
	}
	const double drawOnce = Measure([&](int) { DrawRows(jobs[0], 0, INT_MAX); }), drawSampled = Measure([&](int) { DrawRows(jobs[1], 0, INT_MAX); });
	printf("%3dx%-3d drawing, on the extra threads: normal %.1f us, supersampled %.1f us\n", entry->Width, entry->Height, drawOnce, drawSampled);

	printf(Failures ? "%d FAILED\n" : "all passed\n", Failures);
	fflush(stdout);
	TerminateProcess(GetCurrentProcess(), Failures ? 1 : 0);
	return 0;
}
