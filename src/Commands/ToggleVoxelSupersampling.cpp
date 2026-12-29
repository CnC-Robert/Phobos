#include "ToggleVoxelSupersampling.h"

#include <MapClass.h>
#include <MessageListClass.h>

#include <Misc/ThreadedDrawing.h>
#include <Utilities/GeneralUtils.h>

const char* ToggleVoxelSupersamplingCommandClass::GetName() const
{
	return "Toggle Voxel Supersampling";
}

const wchar_t* ToggleVoxelSupersamplingCommandClass::GetUIName() const
{
	return GeneralUtils::LoadStringUnlessMissing("TXT_VOXEL_SUPERSAMPLING", L"Toggle Voxel Supersampling");
}

const wchar_t* ToggleVoxelSupersamplingCommandClass::GetUICategory() const
{
	return CATEGORY_INTERFACE;
}

const wchar_t* ToggleVoxelSupersamplingCommandClass::GetUIDescription() const
{
	return GeneralUtils::LoadStringUnlessMissing("TXT_VOXEL_SUPERSAMPLING_DESC", L"Switch between smooth and normal vehicles.");
}

void ToggleVoxelSupersamplingCommandClass::Execute(WWKey eInput) const
{
	const bool enable = !ThreadedDrawing::IsVoxelSupersamplingEnabled();
	ThreadedDrawing::SetVoxelSupersamplingEnabled(enable);
	MapClass::Instance.MarkNeedsRedraw(GScreenClass::RedrawMode::Tactical);

	MessageListClass::Instance.PrintMessage(enable
		? GeneralUtils::LoadStringUnlessMissing("MSG:VoxelSupersamplingOn", L"Voxel supersampling: on")
		: GeneralUtils::LoadStringUnlessMissing("MSG:VoxelSupersamplingOff", L"Voxel supersampling: off"));
}
