#pragma once
#include "Common/precompiled.h"

namespace FakeMeter
{
	void OnGameStart(uint64 titleId);
	void OnGameStop();
	void EnsureFtpRootInitialized();

	bool IsActive();
	bool IsEnabled();

	sint32 HandleIrdaControl(uint32 dest, void* request, uint32 requestSize, void* response, uint32 responseSize);
	uint32 GetIrcStatus();
	void ClearIrcEvent();
	void IdleTick();
}
