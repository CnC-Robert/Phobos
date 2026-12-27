#pragma once

class FastBlitters
{
public:
	// Replaces the sprite drawing routines that take the most time with faster ones that draw the same pixels.
	static void Install();

	// Switches between the faster routines and the ones that were there before. Does nothing if not installed.
	static void SetEnabled(bool enabled);
	static bool IsInstalled();
	static bool IsEnabled();
};
