#pragma once

#include <Windows.h>

// Supersampling of vehicles and other objects made of voxels. The game's own code draws the model four more times, each
// time moved by a fraction of a pixel. ThreadedDrawing draws all four pictures on top of the same background and takes
// the average, so that depth, lighting, house colors and translucency keep working. Everything else, such as the size
// and position of the picture and the game's own cache, stays the same.
namespace VoxelSamples
{
	constexpr int Count = 4;

	struct Picture
	{
		const byte* Samples[Count];
		int X; // position in the game's buffer
		int Y;
		int Width;
		int Height;
	};

	// The buffer that the game draws voxels in, one byte for each pixel.
	constexpr int BufferPitch = 256;
	inline byte* const Buffer = reinterpret_cast<byte*>(0xB2FF78);

	// Replaces a call to 0x754510, which draws the prepared model.
	float* __fastcall Render(float* result);

	// The samples that belong to the current contents of the buffer, uncompressed. Nothing if there are none.
	const Picture* GetCurrent();
	void DiscardCurrent();

	// Keeps the current samples for as long as the game keeps its own compressed picture.
	void Store(const void* key);
	bool IsStored(const void* key);
	const Picture* Find(const void* key); // compressed the same way as the game's
	void Remove(const void* key);
	void RemoveAll();

	// Writes the average of four rows. Unchanged pixels are the same in all of them.
	void Average(WORD* target, const WORD* const samples[Count], int length, bool is565);
}
