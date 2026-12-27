#pragma once

class FrameProfiler
{
public:
	// Redirects the measured call sites. Until this is called the game code is untouched.
	// The comparisons turn a faster routine on and off every second to measure its effect.
	static void Install(bool compareFastSprites, bool compareFastOreSparkles);
};
