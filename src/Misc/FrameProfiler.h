#pragma once

class FrameProfiler
{
public:
	// Redirects the measured call sites. Until this is called the game code is untouched.
	// With compareFastSprites, the faster sprite routines are turned on and off every second to measure their effect.
	static void Install(bool compareFastSprites);
};
