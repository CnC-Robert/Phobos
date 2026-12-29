#include <Phobos.h>
#include <Helpers/Macro.h>
#include <SessionClass.h>
#include <GameOptionsClass.h>

#include <algorithm>
#include <cmath>
#include <dwmapi.h>

namespace GameSpeedTemp
{
	static int counter = 0;
}

DEFINE_HOOK(0x69BAE7, SessionClass_Resume_CampaignGameSpeed, 0xA)
{
	GameOptionsClass::Instance.GameSpeed = Phobos::Config::CampaignDefaultGameSpeed;
	return 0x69BAF1;
}

DEFINE_REFERENCE(CDTimerClass, FrameTimer, 0x887348)

DEFINE_HOOK(0x55E160, SyncDelay_Start, 0x6)
{
	//DEFINE_NONSTATIC_REFERENCE(CDTimerClass, NFTTimer, 0x887328);
	if (!Phobos::Misc::CustomGS || SessionClass::IsMultiplayer())
		return 0;
	if ((Phobos::Misc::CustomGS_ChangeInterval[FrameTimer.TimeLeft] > 0)
		&& (GameSpeedTemp::counter % Phobos::Misc::CustomGS_ChangeInterval[FrameTimer.TimeLeft] == 0))
	{
		FrameTimer.TimeLeft = Phobos::Misc::CustomGS_ChangeDelay[FrameTimer.TimeLeft];
		GameSpeedTemp::counter = 1;
	}
	else
	{
		FrameTimer.TimeLeft = Phobos::Misc::CustomGS_DefaultDelay[FrameTimer.TimeLeft];
		GameSpeedTemp::counter++;
	}

	return 0;
}

DEFINE_HOOK(0x55E33B, SyncDelay_End, 0x6)
{
	if (Phobos::Misc::CustomGS && SessionClass::IsSingleplayer())
		FrameTimer.TimeLeft = GameOptionsClass::Instance.GameSpeed;
	return 0;
}

// The game measures its speed in steps of 16 ms, so at 60 FPS it really makes 62.5 frames per second. A 60 Hz screen cannot
// show all of them: it skips one every 0.4 seconds, which is visible as a regular jolt while scrolling.
// This waits for the refreshes of the screen instead. It only changes when a frame starts, never what happens in it.
namespace ScreenPacing
{
	constexpr double TickSeconds = 0.016;

	// Screens that would need a larger change of the game speed than this are left alone.
	constexpr double MaxSpeedChange = 0.1;

	static LONGLONG PreviousStart = 0;

	static bool GetRefresh(LONGLONG& time, LONGLONG& period)
	{
		using TimingInfoFunction = HRESULT(WINAPI*)(HWND, DWM_TIMING_INFO*);

		// Not linked directly, because it may be missing on other systems
		static const auto pGetTimingInfo = []() -> TimingInfoFunction
		{
			const HMODULE dwm = LoadLibraryA("dwmapi.dll");
			return dwm ? reinterpret_cast<TimingInfoFunction>(GetProcAddress(dwm, "DwmGetCompositionTimingInfo")) : nullptr;
		}();

		DWM_TIMING_INFO info {};
		info.cbSize = sizeof(info);

		if (!pGetTimingInfo || FAILED(pGetTimingInfo(nullptr, &info)))
			return false;

		time = static_cast<LONGLONG>(info.qpcVBlank);
		period = static_cast<LONGLONG>(info.qpcRefreshPeriod);
		return time > 0 && period > 0;
	}

	static LONGLONG Now()
	{
		LARGE_INTEGER now;
		QueryPerformanceCounter(&now);
		return now.QuadPart;
	}

	// Returns false if the game has to wait by itself.
	static bool Wait(int ticks)
	{
		LONGLONG refresh, period;

		if (ticks <= 0 || !GetRefresh(refresh, period))
			return false;

		LARGE_INTEGER frequency;
		QueryPerformanceFrequency(&frequency);

		const double wanted = ticks * TickSeconds * frequency.QuadPart;
		const LONGLONG interval = std::max(1LL, std::llround(wanted / period)) * period;

		if (std::abs(interval - wanted) > wanted * MaxSpeedChange)
			return false;

		LONGLONG now = Now();
		LONGLONG start = PreviousStart + interval;

		// A frame that is a little late is caught up with by the next ones, otherwise every late frame would cost an entire
		// refresh. After a longer delay, or when the speed has changed, it starts again from the current time.
		if (now - start > interval || start - now > interval)
			start = now - period / 2;

		// The nearest refresh, so that small differences between the clocks cannot add up
		start = refresh + std::llround(static_cast<double>(start - refresh) / period) * period;
		PreviousStart = start;

		// Sleeping can take a millisecond or two longer than asked for
		const LONGLONG sleepMargin = frequency.QuadPart / 500;

		while (now < start)
		{
			Sleep(start - now > sleepMargin ? 1 : 0);
			now = Now();
		}

		return true;
	}
}

// Only reached in campaigns and skirmishes. The speed of multiplayer games is agreed on by the players.
DEFINE_HOOK(0x55E2B4, SyncDelay_MatchGameSpeedToScreen, 0x6)
{
	enum { SkipWait = 0x55E33B };

	if (!Phobos::Config::MatchGameSpeedToScreen || Phobos::Misc::CustomGS)
		return 0;

	return ScreenPacing::Wait(FrameTimer.TimeLeft) ? SkipWait : 0;
}

// note: currently vanilla code, doesn't do anything, changing PrecalcDesiredFrameRate doesn't effect anything either
/*
void SetNetworkFrameRate()
{
	DEFINE_REFERENCE(int, PrecalcDesiredFrameRate, 0xA8B550u)
	switch (GameOptionsClass::Instance.GameSpeed)
	{
	case 0:
		Game::Network.MaxAhead = 40;
		PrecalcDesiredFrameRate = 60;
		Game::Network.FrameSendRate = 10;
		break;
	case 1:
		Game::Network.MaxAhead = 40;
		PrecalcDesiredFrameRate = 45;
		Game::Network.FrameSendRate = 10;
		break;
	case 2:
		Game::Network.MaxAhead = 30;
		PrecalcDesiredFrameRate = 30;
		break;
	case 3:
		Game::Network.MaxAhead = 20;
		PrecalcDesiredFrameRate = 20;
		break;
	case 4:
		Game::Network.MaxAhead = 20;
		PrecalcDesiredFrameRate = 15;
		break;
	case 5:
		Game::Network.MaxAhead = 20;
		PrecalcDesiredFrameRate = 12;
		break;
	default:
		Game::Network.MaxAhead = 10;
		PrecalcDesiredFrameRate = 10;
		break;
	}
}

DEFINE_HOOK(0x5C49A7, MPCooperative_5C46E0_FPS, 0x9)
{
	SetNetworkFrameRate();
	return 0x5C4A40;
}

DEFINE_HOOK(0x794F7E, Start_Game_Now_FPS, 0x8)
{
	SetNetworkFrameRate();
	return 0x79501F;
}
*/
