#pragma once

class FastOreSparkles
{
public:
	// Speeds up the search for cells with sparkling ore or water. The sparkles themselves stay the same.
	static void Install();

	// Switches between the faster search and the original one. Does nothing if not installed.
	static void SetEnabled(bool enabled);
	static bool IsInstalled();
	static bool IsEnabled();
};
