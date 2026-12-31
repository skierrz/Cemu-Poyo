#include "input/api/DirectInput/DirectInputControllerProvider.h"

#include "input/api/DirectInput/DirectInputController.h"
#include "input/api/DirectInput/DirectInputEnumPolicy.h"

#include <objbase.h>
#include <utility>

DirectInputControllerProvider::DirectInputControllerProvider()
{
	const auto r = DirectInput8Create(GetModuleHandle(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8W, (void**)&m_dinput8, nullptr);
	if (FAILED(r))
	{
		const auto error = GetLastError();
		throw std::runtime_error(fmt::format("can't create direct input object (error: {:#x})", error));
	}
}

DirectInputControllerProvider::~DirectInputControllerProvider()
{
}

std::vector<std::shared_ptr<ControllerBase>> DirectInputControllerProvider::get_controllers()
{
	std::vector<std::shared_ptr<ControllerBase>> result;
	if (!m_dinput8)
		return result;

	using FoundDevice = std::pair<GUID, std::string>;
	std::vector<FoundDevice> found;
	// AddRef'd ComPtr captured by value so a hung driver detached after the 3s timeout
	// can never UAF `this` even if DirectInputControllerProvider is destroyed.
	Microsoft::WRL::ComPtr<IDirectInput8W> dinputRef = m_dinput8;
	const bool completed = DirectInputEnumPolicy::RunBoundedEnumWithTimeout(
		DirectInputEnumPolicy::kDefaultEnumTimeoutMs,
		[dinputRef = std::move(dinputRef)](std::vector<FoundDevice>& out) mutable {
			DirectInputEnumPolicy::RunWithScopedComRelease(
				std::move(dinputRef),
				[]() { return SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); },
				[&out](Microsoft::WRL::ComPtr<IDirectInput8W>& di) {
					if (!di)
						return;
					di->EnumDevices(
						DI8DEVCLASS_GAMECTRL,
						[](LPCDIDEVICEINSTANCEW lpddi, LPVOID pvRef) -> BOOL
						{
							auto* devices = static_cast<std::vector<FoundDevice>*>(pvRef);
							if (lpddi && devices)
								devices->emplace_back(lpddi->guidInstance, boost::nowide::narrow(lpddi->tszProductName));
							return DIENUM_CONTINUE;
						},
						&out,
						DIEDFL_ALLDEVICES);
				},
				[](Microsoft::WRL::ComPtr<IDirectInput8W>& di) { di.Reset(); },
				[]() { CoUninitialize(); });
		},
		found);

	if (!completed)
	{
		cemuLog_log(LogType::Force,
			"DirectInputControllerProvider: EnumDevices timed out after {} ms; skipping DirectInput enumeration",
			DirectInputEnumPolicy::kDefaultEnumTimeoutMs);
		return result;
	}

	result.reserve(found.size());
	for (const auto& [guid, display_name] : found)
		result.emplace_back(std::make_shared<DirectInputController>(guid, display_name));

	return result;
}

LPCDIDATAFORMAT DirectInputControllerProvider::get_data_format() const
{
	return GetdfDIJoystick();
}
