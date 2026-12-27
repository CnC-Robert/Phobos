#pragma once

class FrameProfiler
{
public:
	// Redirects the measured call sites. Until this is called the game code is untouched.
	// The comparisons turn a faster routine on and off every second to measure its effect.
	// The sync check adds checksums of the game state, to verify that a change does not affect the simulation.
	static void Install(bool compareFastSprites, bool compareFastOreSparkles, bool compareThreadedDrawing, bool syncCheck);
};
