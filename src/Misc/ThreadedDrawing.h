#pragma once

// Draws sprites on several processor cores. The game's own thread only records what has to be drawn. The screen is
// divided into horizontal bands, which worker threads fill in independently, each in the original drawing order.
// Rows do not affect each other, so the result is the same as drawing everything in order.
class ThreadedDrawing
{
public:
	// 0 threads chooses a number that fits the processor.
	static void Install(int threads);
};
