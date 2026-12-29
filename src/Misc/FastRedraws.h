#pragma once

class FastRedraws
{
public:
	// Keeps changes that do not affect the whole battlefield from redrawing all of it. The picture stays the same.
	static void Install();
};
