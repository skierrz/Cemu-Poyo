#include "input/GcUsbIsolationPolicy.h"

#include <cstdio>
#include <cstdlib>
#include <string>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
			++g_failures;
		}
	}

#define CHECK(expr) Check((expr), #expr, __LINE__)

	void TestDefaultsAndNormalPlayEnabled()
	{
		CHECK(!ShouldDisablePhysicalGcUsb(nullptr, nullptr, nullptr, nullptr));
		CHECK(!ShouldDisablePhysicalGcUsb("", "", "", ""));
		CHECK(!ShouldDisablePhysicalGcUsb("1", "1", "0", "0"));
		CHECK(!ShouldDisablePhysicalGcUsb("true", "on", "false", "off"));
		CHECK(!ShouldDisablePhysicalGcUsb("  1 ", " TRUE ", " 0 ", " FALSE "));
		std::printf("[OK] TestDefaultsAndNormalPlayEnabled\n");
	}

	void TestEnvVarIsolationTokens()
	{
		// CEMU_GC_ADAPTER=0 / false / off
		CHECK(ShouldDisablePhysicalGcUsb("0", nullptr, nullptr, nullptr));
		CHECK(ShouldDisablePhysicalGcUsb("false", nullptr, nullptr, nullptr));
		CHECK(ShouldDisablePhysicalGcUsb("FALSE", nullptr, nullptr, nullptr));
		CHECK(ShouldDisablePhysicalGcUsb("off", nullptr, nullptr, nullptr));
		CHECK(ShouldDisablePhysicalGcUsb("  Off  ", nullptr, nullptr, nullptr));

		// SM4SHNET_GC_USB=0 / false / off
		CHECK(ShouldDisablePhysicalGcUsb(nullptr, "0", nullptr, nullptr));
		CHECK(ShouldDisablePhysicalGcUsb(nullptr, "false", nullptr, nullptr));
		CHECK(ShouldDisablePhysicalGcUsb(nullptr, "OFF", nullptr, nullptr));
		CHECK(ShouldDisablePhysicalGcUsb("1", "0", "0", "0"));

		// FORGLORY_PLAYBACK_ISOLATED=1 / true / on
		CHECK(ShouldDisablePhysicalGcUsb(nullptr, nullptr, "1", nullptr));
		CHECK(ShouldDisablePhysicalGcUsb(nullptr, nullptr, "true", nullptr));
		CHECK(ShouldDisablePhysicalGcUsb(nullptr, nullptr, "TRUE", nullptr));
		CHECK(ShouldDisablePhysicalGcUsb(nullptr, nullptr, "  on ", nullptr));
		CHECK(!ShouldDisablePhysicalGcUsb(nullptr, nullptr, "0", nullptr));
		CHECK(!ShouldDisablePhysicalGcUsb(nullptr, nullptr, "false", nullptr));

		// FORGLORY_RENDER_MODE=1 / true / on
		CHECK(ShouldDisablePhysicalGcUsb(nullptr, nullptr, nullptr, "1"));
		CHECK(ShouldDisablePhysicalGcUsb(nullptr, nullptr, nullptr, "true"));
		CHECK(ShouldDisablePhysicalGcUsb(nullptr, nullptr, nullptr, "True"));
		CHECK(ShouldDisablePhysicalGcUsb(nullptr, nullptr, nullptr, "on"));
		CHECK(!ShouldDisablePhysicalGcUsb(nullptr, nullptr, nullptr, "0"));
		CHECK(!ShouldDisablePhysicalGcUsb(nullptr, nullptr, nullptr, "false"));

		std::printf("[OK] TestEnvVarIsolationTokens\n");
	}

	void TestClassifyGcAdapterErrorCode()
	{
		CHECK(ClassifyGcAdapterErrorCode(false, "Access denied (insufficient permissions)").empty());
		CHECK(ClassifyGcAdapterErrorCode(true, "").empty());
		CHECK(ClassifyGcAdapterErrorCode(true, "   ").empty());
		CHECK(ClassifyGcAdapterErrorCode(true, "Access denied (insufficient permissions)") == "access_denied");
		CHECK(ClassifyGcAdapterErrorCode(true, "LIBUSB_ERROR_ACCESS") == "access_denied");
		CHECK(ClassifyGcAdapterErrorCode(true, "Resource busy") == "busy");
		CHECK(ClassifyGcAdapterErrorCode(true, "No such device (it may have been disconnected)") == "not_found");
		CHECK(ClassifyGcAdapterErrorCode(true, "Operation not supported or unimplemented on this platform") == "not_supported");
		CHECK(ClassifyGcAdapterErrorCode(true, "Input/Output Error") == "error");
		std::printf("[OK] TestClassifyGcAdapterErrorCode\n");
	}
} // namespace

int main()
{
	TestDefaultsAndNormalPlayEnabled();
	TestEnvVarIsolationTokens();
	TestClassifyGcAdapterErrorCode();
	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuGcUsbIsolationPolicyTest: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("CemuGcUsbIsolationPolicyTest: ALL PASSED\n");
	return 0;
}
