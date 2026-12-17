#pragma once
#include "Common/precompiled.h"

#include <string>

namespace FakeMeterFtp
{
	void UpdateFromConfig();
	void Stop();

	bool IsRunning();
	uint16 GetBoundPort();
	std::string GetStatusText();
}
