#include "Cafe/OS/common/OSCommon.h"
#include "Cafe/CafeSystem.h"
#include "Cafe/OS/libs/nsysccr/nsysccr.h"
#include "Cafe/OS/libs/nsysccr/FakeMeterEngine.h"

namespace nsysccr
{
	sint32 CCRCDCPerIrdaControl(uint32 dest, void* request, uint32 requestSize, void* response, uint32 responseSize)
	{
		return FakeMeter::HandleIrdaControl(dest, request, requestSize, response, responseSize);
	}

	class : public COSModule
	{
	public:
		std::string_view GetName() override
		{
			return "nsysccr";
		}

		void RPLMapped() override
		{
			FakeMeter::OnGameStart(CafeSystem::GetForegroundTitleId());
			cafeExportRegister("nsysccr", CCRCDCPerIrdaControl, LogType::InputAPI);
		}

		void RPLUnmapped() override
		{
			FakeMeter::OnGameStop();
		}
	} s_COSnsysccrModule;

	COSModule* GetModule()
	{
		return &s_COSnsysccrModule;
	}
}
