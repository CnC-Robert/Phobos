#pragma once

class FastGameLogic
{
public:
	// Replaces slow parts of the game logic with faster code that gives exactly the same results.
	static void Install();

	// Has to be called before a unit starts to look for a place from which it can attack.
	static void ForgetApproachRoutes();
};
