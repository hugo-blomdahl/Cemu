#include "Cafe/OS/common/OSCommon.h"
#include "Cafe/OS/libs/vpadbase/vpadbase.h"
#include "Cafe/OS/libs/nsysccr/FakeMeterEngine.h"

namespace vpadbase
{
	void VPADBASEInit()
	{
	}

	void VPADBASEShutdown()
	{
	}

	sint32 VPADBASEIsInit()
	{
		return 1;
	}

	uint32 VPADBASEGetIRCStatus(sint32 chan)
	{
		return FakeMeter::GetIrcStatus();
	}

	void VPADBASEClearIRCEvent(sint32 chan)
	{
		FakeMeter::ClearIrcEvent();
	}

	class : public COSModule
	{
	public:
		std::string_view GetName() override
		{
			return "vpadbase";
		}

		void RPLMapped() override
		{
			cafeExportRegister("vpadbase", VPADBASEInit, LogType::InputAPI);
			cafeExportRegister("vpadbase", VPADBASEShutdown, LogType::InputAPI);
			cafeExportRegister("vpadbase", VPADBASEIsInit, LogType::InputAPI);
			cafeExportRegister("vpadbase", VPADBASEGetIRCStatus, LogType::InputAPI);
			cafeExportRegister("vpadbase", VPADBASEClearIRCEvent, LogType::InputAPI);
		}
	} s_COSvpadbaseModule;

	COSModule* GetModule()
	{
		return &s_COSvpadbaseModule;
	}
}
