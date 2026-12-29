#pragma once

// Draws sprites on several processor cores. The game's own thread only records what has to be drawn. The screen is
// divided into horizontal bands, which worker threads fill in independently, each in the original drawing order.
// Rows do not affect each other, so the result is the same as drawing everything in order.
class ThreadedDrawing
{
public:
	// 0 threads chooses a number that fits the processor.
	static void Install(int threads);
	// Smooths vehicles and other cached voxel objects. Only works with threaded drawing.
	static void InstallVoxelSupersampling();
	static bool IsVoxelSupersamplingInstalled();
	static bool IsVoxelSupersamplingEnabled();
	// Not while the game is drawing.
	static void SetVoxelSupersamplingEnabled(bool enabled);
	static void SetEnabled(bool enabled);
	static bool IsInstalled();
	static bool IsEnabled();

	// Waits until everything recorded so far has been drawn.
	static void Finish();

	struct Statistics
	{
		unsigned int Recorded; // sprites drawn by the worker threads
		unsigned int Direct;   // sprites the game drew itself
		unsigned int Waits;    // times that other code needed the picture halfway
		unsigned __int64 WaitTime;
	};
	static Statistics Statistics;
};
