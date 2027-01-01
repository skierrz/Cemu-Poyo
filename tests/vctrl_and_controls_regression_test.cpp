#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Online/Smash4/Smash4Online.h"
#include "Cafe/Rollback/RollbackHarness.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "wiiunet/smash4/hpad_policy.h"
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{
	int g_failures = 0;
	std::unordered_set<std::string> g_reached;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] line %d: %s\n", line, expr);
			++g_failures;
		}
	}

	void Reached(const char* tag)
	{
		g_reached.emplace(tag);
	}

#define VC_CHECK(expr) Check((expr), #expr, __LINE__)

	std::array<uint8_t, 60> MakeDefaultRetailKeyConfig() noexcept
	{
		std::array<uint8_t, 60> kc{};
		std::copy(Smash4Online::kDefaultSmash4KeyConfigGcSlice.begin(),
		          Smash4Online::kDefaultSmash4KeyConfigGcSlice.end(),
		          kc.begin());
		std::copy(Smash4Online::kDefaultSmash4KeyConfigProSlice.begin(),
		          Smash4Online::kDefaultSmash4KeyConfigProSlice.end(),
		          kc.begin() + 0x21u);
		std::copy(Smash4Online::kDefaultSmash4KeyConfigClassicSlice.begin(),
		          Smash4Online::kDefaultSmash4KeyConfigClassicSlice.end(),
		          kc.begin() + 0x2Eu);
		kc[0x3Bu] = 0xF0u; // AB-Smash ON for all controller tabs
		return kc;
	}

	// Simulates guest BattleMapper::GC action lookup for a single GC shoulder button bit.
	uint8_t SimulateGuestGcShoulderAction(const std::array<uint8_t, 60>& kc, uint16_t gcBtns) noexcept
	{
		if (gcBtns & GameCube::BTN_L) return kc[0x00u];
		if (gcBtns & GameCube::BTN_R) return kc[0x01u];
		if (gcBtns & GameCube::BTN_Z) return kc[0x02u];
		return 0xFFu;
	}

	// -------------------------------------------------------------------------
	// Suite 1: Zero-Bleed 8-Port / 9-Controller VirtualControllerHub
	// -------------------------------------------------------------------------
	void TestVirtualControllerHubZeroBleedAnd8Ports()
	{
		using namespace RollbackHarness;
		VirtualControllerHub hub;

		// Strictly inert on boot (zero offline/production bleed).
		VC_CHECK(!hub.IsActive());
		VC_CHECK(!hub.HasVirtualGcDevice());
		Rollback::PadInput dummyPad{};
		GameCube::PadStatus dummyGc{};
		VC_CHECK(!hub.TryGetInjectedPad(0, 0, 0, false, dummyPad));
		VC_CHECK(!hub.TryGetInjectedGCPad(0, 0, 0, false, dummyGc));

		// "gc" vs "gc_mode" resolver parity.
		VC_CHECK(ResolveGcModeFlag(true, std::nullopt, VirtualDeviceKind::None, false));
		VC_CHECK(ResolveGcModeFlag(std::nullopt, true, VirtualDeviceKind::None, false));
		VC_CHECK(ResolveGcModeFlag(false, true, VirtualDeviceKind::None, false));
		VC_CHECK(!ResolveGcModeFlag(false, std::nullopt, VirtualDeviceKind::None, true));
		VC_CHECK(!ResolveGcModeFlag(std::nullopt, false, VirtualDeviceKind::None, true));
		VC_CHECK(ResolveGcModeFlag(std::nullopt, std::nullopt, VirtualDeviceKind::Wup028Raw, false));
		VC_CHECK(ResolveGcModeFlag(std::nullopt, std::nullopt, VirtualDeviceKind::HpadDirect, false));
		VC_CHECK(!ResolveGcModeFlag(std::nullopt, std::nullopt, VirtualDeviceKind::KpadDirect, true));
		Reached("vctrl:gc_mode_alias");

		// All 10 device_kind string round-trips.
		const std::array<std::pair<const char*, VirtualDeviceKind>, 10> kKinds = {{
			{ "wup028_raw",      VirtualDeviceKind::Wup028Raw },
			{ "mapped_vpad",     VirtualDeviceKind::MappedVpad },
			{ "mapped_pro",      VirtualDeviceKind::MappedPro },
			{ "mapped_classic",  VirtualDeviceKind::MappedClassic },
			{ "mapped_wiimote",  VirtualDeviceKind::MappedWiimote },
			{ "mapped_nunchuk",  VirtualDeviceKind::MappedNunchuk },
			{ "mapped_keyboard", VirtualDeviceKind::MappedKeyboard },
			{ "vpad_direct",     VirtualDeviceKind::VpadDirect },
			{ "kpad_direct",     VirtualDeviceKind::KpadDirect },
			{ "hpad_direct",     VirtualDeviceKind::HpadDirect },
		}};
		for (const auto& [name, kind] : kKinds)
		{
			VC_CHECK(ParseVirtualDeviceKind(name) == kind);
			VC_CHECK(std::string_view(VirtualDeviceKindName(kind)) == name);
		}
		VC_CHECK(ParseWpadDevTypeName("urcc") == kVctrlWpadUrcc);
		VC_CHECK(ParseWpadDevTypeName("classic") == kVctrlWpadClassic);
		VC_CHECK(ParseWpadDevTypeName("core") == kVctrlWpadCore);
		VC_CHECK(ParseWpadDevTypeName("freestyle") == kVctrlWpadFreestyle);
		Reached("vctrl:all_10_device_kinds");

		// 8-port HPAD Adapter 0 (ports 0..3) + Adapter 1 (ports 4..7) independence.
		for (int p = 0; p < kMaxVirtualPorts; ++p)
		{
			VirtualPadSpec spec{};
			spec.gcMode = true;
			spec.buttons = static_cast<uint32_t>(1u << p);
			spec.hasRawSx = true;
			spec.rawSx = static_cast<uint8_t>(100 + p * 10);
			hub.SetPad(p, spec, VirtualDeviceKind::HpadDirect);
		}
		VC_CHECK(hub.IsActive());
		VC_CHECK(hub.HasVirtualGcDevice());
		for (int p = 0; p < kMaxVirtualPorts; ++p)
		{
			GameCube::PadStatus out{};
			VC_CHECK(hub.TryGetInjectedGCPad(p, 10, 10, false, out));
			VC_CHECK(out.IsConnected());
			VC_CHECK(out.buttons == static_cast<uint16_t>(1u << p));
			VC_CHECK(out.stickX == static_cast<uint8_t>(100 + p * 10));
			// HpadDirect must NOT bleed into VPAD/KPAD TryGetInjectedPad!
			Rollback::PadInput vpadLeak{};
			VC_CHECK(!hub.TryGetInjectedPad(p, 10, 10, false, vpadLeak));
		}
		Reached("vctrl:8port_hpad_adapter0_and_1");

		// Explicit raw_tl=0 with BTN_L=1 (springless GC) MUST NOT force triggerL=220!
		{
			VirtualPadSpec springless{};
			springless.gcMode = true;
			springless.buttons = GameCube::BTN_L | GameCube::BTN_R;
			springless.hasRawTl = true;
			springless.rawTl = 0u;
			springless.hasRawTr = true;
			springless.rawTr = 12u;
			springless.hasRawSx = true;
			springless.rawSx = 189u; // B0XX ModX coordinate
			springless.hasRawSy = true;
			springless.rawSy = 156u;
			Rollback::PadInput pad{};
			GameCube::PadStatus gc{};
			BuildPadFromSpec(springless, pad, gc);
			VC_CHECK((gc.buttons & GameCube::BTN_L) != 0u);
			VC_CHECK((gc.buttons & GameCube::BTN_R) != 0u);
			VC_CHECK(gc.triggerL == 0u);
			VC_CHECK(gc.triggerR == 12u);
			VC_CHECK(gc.stickX == 189u);
			VC_CHECK(gc.stickY == 156u);
			Reached("vctrl:raw_springless_tl0");
		}

		// Legacy behavior preserved when raw_tl is NOT explicitly supplied.
		{
			VirtualPadSpec legacy{};
			legacy.gcMode = true;
			legacy.buttons = GameCube::BTN_L;
			Rollback::PadInput pad{};
			GameCube::PadStatus gc{};
			BuildPadFromSpec(legacy, pad, gc);
			VC_CHECK(gc.triggerL == 220u);
		}

		// Hostile floats (NaN / +Inf / -Inf / huge) must sanitize cleanly without UB.
		{
			const float hostileVals[] = {
				std::numeric_limits<float>::quiet_NaN(),
				std::numeric_limits<float>::infinity(),
				-std::numeric_limits<float>::infinity(),
				1e30f,
				-1e30f,
			};
			for (float hv : hostileVals)
			{
				VirtualPadSpec sp{};
				sp.gcMode = true;
				sp.stickX = hv;
				sp.stickY = hv;
				sp.cStickX = hv;
				sp.cStickY = hv;
				sp.triggerL = hv;
				sp.triggerR = hv;
				Rollback::PadInput pad{};
				GameCube::PadStatus gc{};
				BuildPadFromSpec(sp, pad, gc);
				VC_CHECK(std::isfinite(pad.lx) && pad.lx >= -1.0f && pad.lx <= 1.0f);
				VC_CHECK(std::isfinite(pad.ly) && pad.ly >= -1.0f && pad.ly <= 1.0f);
				VC_CHECK(std::isfinite(pad.triggerL) && pad.triggerL >= 0.0f && pad.triggerL <= 1.0f);
				VC_CHECK(gc.IsConnected());
			}
			Reached("vctrl:hostile_float_sanitized");
		}

		// PHOB bootZeroInvalid (-6) countdown + wup028_raw origin + mid-match hotplug.
		hub.Reset();
		VC_CHECK(!hub.IsActive());
		{
			GameCube::PadStatus origin = GameCube::PadStatus::Neutral();
			origin.stickX = 132u;
			origin.stickY = 124u;
			hub.ConfigureSlot(0, VirtualDeviceKind::Wup028Raw, true, kVctrlWpadUrcc, /*bootZeroFrames=*/2u, &origin);
			VC_CHECK(hub.IsActive());
			VC_CHECK(hub.HasRawWup028Slot(0));
			// Wup028Raw ports 0..3 must defer to TrySampleVirtualGcPort (not bypass via TryGetInjectedGCPad).
			GameCube::PadStatus bypassed{};
			VC_CHECK(!hub.TryGetInjectedGCPad(0, 0, 0, false, bypassed));

			VirtualDeviceKind kind = VirtualDeviceKind::None;
			bool conn = false;
			Rollback::PadInput pOut{};
			GameCube::PadStatus gcOut{};
			GameCube::PadStatus origOut{};
			// First 2 samples emit bootZeroInvalid (-6).
			VC_CHECK(hub.TrySampleVirtualGcPort(0, 1, 0, false, kind, conn, pOut, gcOut, origOut));
			VC_CHECK(kind == VirtualDeviceKind::Wup028Raw && conn && gcOut.bootZeroInvalid);
			VC_CHECK(origOut.stickX == 132u && origOut.stickY == 124u);
			VC_CHECK(hub.TrySampleVirtualGcPort(0, 2, 0, false, kind, conn, pOut, gcOut, origOut));
			VC_CHECK(gcOut.bootZeroInvalid);
			// 3rd sample transitions cleanly to live connected pad.
			VirtualPadSpec liveRaw{};
			liveRaw.gcMode = true;
			liveRaw.buttons = GameCube::BTN_L;
			liveRaw.hasRawTl = true;
			liveRaw.rawTl = 0u;
			hub.SetPad(0, liveRaw, VirtualDeviceKind::Wup028Raw);
			VC_CHECK(hub.TrySampleVirtualGcPort(0, 3, 0, false, kind, conn, pOut, gcOut, origOut));
			VC_CHECK(conn && !gcOut.bootZeroInvalid && (gcOut.buttons & GameCube::BTN_L) != 0u && gcOut.triggerL == 0u);

			// Hotplug disconnect then reconnect.
			hub.SetHotplug(0, false);
			VC_CHECK(hub.TrySampleVirtualGcPort(0, 4, 0, false, kind, conn, pOut, gcOut, origOut));
			VC_CHECK(!conn);
			hub.SetHotplug(0, true, 0u);
			VC_CHECK(hub.TrySampleVirtualGcPort(0, 5, 0, false, kind, conn, pOut, gcOut, origOut));
			VC_CHECK(conn && gcOut.IsConnected());
			Reached("vctrl:wup028_phob_hotplug");
		}

		// KPAD 0..6 across ALL WPAD devTypes (URCC, Classic, Core, Freestyle) + VPAD 0..1.
		hub.Reset();
		{
			const std::array<uint8_t, 4> kDevTypes = {
				kVctrlWpadUrcc, kVctrlWpadClassic, kVctrlWpadCore, kVctrlWpadFreestyle
			};
			for (int ch = 0; ch < kMaxVirtualKpadChannels; ++ch)
			{
				const uint8_t dt = kDevTypes[static_cast<size_t>(ch) % kDevTypes.size()];
				hub.ConfigureSlot(ch, VirtualDeviceKind::KpadDirect, true, dt, 0u, nullptr, static_cast<int8_t>(ch));
				VirtualPadSpec sp{};
				sp.buttons = 0x8000u; // A
				sp.stickX = 0.5f;
				hub.SetPad(ch, sp, VirtualDeviceKind::KpadDirect, dt);
			}
			for (int ch = 0; ch < kMaxVirtualKpadChannels; ++ch)
			{
				uint8_t dt = 0u;
				Rollback::PadInput pOut{};
				bool conn = false;
				uint32_t seq = 0u;
				VC_CHECK(hub.TryGetVirtualKpadInfo(ch, dt, conn, seq));
				VC_CHECK(conn && dt == kDevTypes[static_cast<size_t>(ch) % kDevTypes.size()]);
				VC_CHECK(hub.TrySampleVirtualKpad(ch, 10, 0, false, dt, pOut, conn));
				VC_CHECK(conn && pOut.buttons == 0x8000u && std::fabs(pOut.lx - 0.5f) < 1e-4f);
				// KpadDirect must NOT bleed into VPADRead via TryGetInjectedPad!
				Rollback::PadInput leak{};
				VC_CHECK(!hub.TryGetInjectedPad(ch, 10, 0, false, leak));
			}
			// Hotplug unplug on KPAD 3 increments connectSeq and flips connected=false.
			uint8_t dtBefore = 0u, dtAfter = 0u;
			bool cBefore = false, cAfter = true;
			uint32_t seqBefore = 0u, seqAfter = 0u;
			VC_CHECK(hub.TryGetVirtualKpadInfo(3, dtBefore, cBefore, seqBefore));
			hub.SetHotplug(3, false);
			VC_CHECK(hub.TryGetVirtualKpadInfo(3, dtAfter, cAfter, seqAfter));
			VC_CHECK(!cAfter && seqAfter > seqBefore);

			// VPAD 0..1 virtual sampling + hotplug disconnect.
			hub.Reset();
			hub.ConfigureSlot(0, VirtualDeviceKind::VpadDirect, true, kVctrlWpadUrcc, 0u, nullptr, -1, 0);
			hub.ConfigureSlot(1, VirtualDeviceKind::VpadDirect, false, kVctrlWpadUrcc, 0u, nullptr, -1, 1);
			Rollback::PadInput vp0{}, vp1{};
			bool vc0 = false, vc1 = true;
			VC_CHECK(hub.TrySampleVirtualVpad(0, 1, 0, false, vp0, vc0) && vc0);
			VC_CHECK(hub.TrySampleVirtualVpad(1, 1, 0, false, vp1, vc1) && !vc1);
			VC_CHECK(!hub.TryGetInjectedPad(1, 1, 0, false, vp1)); // disconnected VPAD defers to NO_CONTROLLER
			Reached("vctrl:kpad_0_6_all_devtypes_and_vpad_0_1");
		}

		// Reset returns hub to strictly inert zero-bleed state.
		hub.Reset();
		VC_CHECK(!hub.IsActive());
		std::printf("[OK] TestVirtualControllerHubZeroBleedAnd8Ports\n");
	}

	// -------------------------------------------------------------------------
	// Suite 2: Bug #140 - Controller1..7 Resolution & Idle WUP-028 Anti-Hijack
	// -------------------------------------------------------------------------
	void TestBug140ControllerSlotResolutionAndAntiHijack()
	{
		using namespace Rollback;

		// Case A: controller0.xml is empty, Pro/XInput controller lives in controller1.xml!
		{
			std::array<bool, 8> present{ false, true, false, false, false, false, false, false };
			std::array<bool, 8> hasDev{ false, true, false, false, false, false, false, false };
			std::array<uint8_t, 8> kind{ kMappedCtrlKindNone, kMappedCtrlKindPro, 0, 0, 0, 0, 0, 0 };
			VC_CHECK(ResolveMappedHostControllerSlot(present, hasDev, kind, 0, true, kLocalPadSourceKpad) == 1);
			VC_CHECK(ResolveMappedHostControllerSlot(present, hasDev, kind, 0, true, kLocalPadSourceVpad) == 1);
			VC_CHECK(ResolveMappedHostControllerSlot(present, hasDev, kind, 0, true, kLocalPadSourceGameCube) == 1);
			// Offline non-global lookup on port 0 still respects port 0 strictly.
			VC_CHECK(ResolveMappedHostControllerSlot(present, hasDev, kind, 0, false, kLocalPadSourceVpad) == -1);
			VC_CHECK(ResolveMappedHostControllerSlot(present, hasDev, kind, 1, false, kLocalPadSourceKpad) == 1);
			Reached("bug140:controller1_empty_slot0");
		}

		// Case B: controller0.xml has an unmapped placeholder VPAD (hasDevice=false),
		// while user's real XInput Pro controller is in controller1.xml (hasDevice=true)!
		{
			std::array<bool, 8> present{ true, true, false, false, false, false, false, false };
			std::array<bool, 8> hasDev{ false, true, false, false, false, false, false, false };
			std::array<uint8_t, 8> kind{ kMappedCtrlKindVpad, kMappedCtrlKindPro, 0, 0, 0, 0, 0, 0 };
			VC_CHECK(ResolveMappedHostControllerSlot(present, hasDev, kind, 0, true, kLocalPadSourceVpad) == 1);
			VC_CHECK(ResolveMappedHostControllerSlot(present, hasDev, kind, 0, true, kLocalPadSourceKpad) == 1);
			Reached("bug140:unmapped_slot0_picks_bound_slot1");
		}

		// Case C: Both VPAD0 (slot 0) and Pro/Classic/Wiimote (slots 1..3) have bound devices ->
		// activeLocalPadSource picks the right controller!
		{
			std::array<bool, 8> present{ true, true, true, true, false, false, false, false };
			std::array<bool, 8> hasDev{ true, true, true, true, false, false, false, false };
			std::array<uint8_t, 8> kind{ kMappedCtrlKindVpad, kMappedCtrlKindPro, kMappedCtrlKindClassic, kMappedCtrlKindWiimote, 0, 0, 0, 0 };
			VC_CHECK(ResolveMappedHostControllerSlot(present, hasDev, kind, 0, true, kLocalPadSourceVpad) == 0);
			VC_CHECK(ResolveMappedHostControllerSlot(present, hasDev, kind, 0, true, kLocalPadSourceKpad) == 1);
		}

		// Case D: Classic in slot 2 or Wiimote/Nunchuk in slot 5 (only configured controller).
		{
			std::array<bool, 8> present{ false, false, true, false, false, false, false, false };
			std::array<bool, 8> hasDev{ false, false, true, false, false, false, false, false };
			std::array<uint8_t, 8> kind{ 0, 0, kMappedCtrlKindClassic, 0, 0, 0, 0, 0 };
			VC_CHECK(ResolveMappedHostControllerSlot(present, hasDev, kind, 0, true, kLocalPadSourceKpad) == 2);

			present = { false, false, false, false, false, true, false, false };
			hasDev  = { false, false, false, false, false, true, false, false };
			kind    = { 0, 0, 0, 0, 0, kMappedCtrlKindWiimote, 0, 0 };
			VC_CHECK(ResolveMappedHostControllerSlot(present, hasDev, kind, 0, true, kLocalPadSourceKpad) == 5);
			Reached("bug140:classic_and_wiimote_slots");
		}

		// Anti-hijack: idle physical WUP-028 port 0 MUST NOT hijack active VPAD or KPAD players online!
		VC_CHECK(ShouldPreferMappedOverPhysicalGc(true, true, kLocalPadSourceVpad));
		VC_CHECK(ShouldPreferMappedOverPhysicalGc(true, true, kLocalPadSourceKpad));
		VC_CHECK(!ShouldPreferMappedOverPhysicalGc(true, true, kLocalPadSourceGameCube));
		VC_CHECK(!ShouldPreferMappedOverPhysicalGc(false, true, kLocalPadSourceKpad));
		VC_CHECK(!ShouldPreferMappedOverPhysicalGc(true, false, kLocalPadSourceKpad));
		Reached("bug140:idle_wup028_anti_hijack");

		std::printf("[OK] TestBug140ControllerSlotResolutionAndAntiHijack\n");
	}

	// -------------------------------------------------------------------------
	// Suite 3: Bug #141 & #142 - Retail R/ZR Parity, Lossless 4->3 Shoulders,
	//          Digital-Only Triggers, Classic Slice, & Switch Pro A/B Mapping
	// -------------------------------------------------------------------------
	void TestBug141And142ShouldersTriggersAndSwitchPro()
	{
		using namespace Smash4Online;
		using namespace Rollback;

		// 1. Untagged / default MappedShoulderRouting matches retail Smash 4 Pro/GamePad:
		//    L = Shield (GC L), R = Shield (GC R), ZL = Grab (GC Z), ZR = Grab (GC Z)!
		{
			ResetActiveMappedShoulderRouting();
			const auto defRoute = GetActiveMappedShoulderRouting();
			const auto defKc = MakeDefaultRetailKeyConfig();
			VC_CHECK(defRoute.gcBitForL == GameCube::BTN_L);
			VC_CHECK(defRoute.gcBitForR == GameCube::BTN_R);
			VC_CHECK(defRoute.gcBitForZL == GameCube::BTN_Z);
			VC_CHECK(defRoute.gcBitForZR == GameCube::BTN_Z);
			VC_CHECK(SimulateGuestGcShoulderAction(defKc, ApplyMappedShouldersToGcButtons(true, false, false, false, false, defRoute)) == 0x03u); // L -> Shield
			VC_CHECK(SimulateGuestGcShoulderAction(defKc, ApplyMappedShouldersToGcButtons(false, true, false, false, false, defRoute)) == 0x03u); // R -> Shield
			VC_CHECK(SimulateGuestGcShoulderAction(defKc, ApplyMappedShouldersToGcButtons(false, false, true, false, false, defRoute)) == 0x04u); // ZL -> Grab
			VC_CHECK(SimulateGuestGcShoulderAction(defKc, ApplyMappedShouldersToGcButtons(false, false, false, true, false, defRoute)) == 0x04u); // ZR -> Grab
			Reached("bug141:untagged_retail_r_zr_parity");
		}

		// 2. Digital-only mapped trigger gating (re-landed aee612a): partial analog pull
		//    without digital press yields 0 (zero ghost shields); digital press yields 220.
		VC_CHECK(ToDigitalMappedTriggerByte(false) == 0u);
		VC_CHECK(ToDigitalMappedTriggerByte(true) == 220u);
		Reached("bug141:digital_only_mapped_triggers");

		// 3. Bug #142 exact repro: Pro/GamePad tag with L=Jump (0x02), R=Shield (0x03),
		//    ZL=Grab (0x04 default), ZR=Grab (0x04 default).
		//    Offline == Online for ALL 4 shoulders! (Previously ZL collided with L and jumped!)
		{
			auto kc = MakeDefaultRetailKeyConfig();
			kc[0x21u] = 0x02u; // L = Jump
			kc[0x22u] = 0x03u; // R = Shield (default)
			kc[0x23u] = 0x04u; // ZL = Grab (default)
			kc[0x24u] = 0x04u; // ZR = Grab (default)
			VC_CHECK(ResolveLocalKeyConfigForNetplay(kc, /*isForGloryMode=*/true, LocalPadSource::Kpad));
			const auto route = GetActiveMappedShoulderRouting();
			VC_CHECK(SimulateGuestGcShoulderAction(kc, ApplyMappedShouldersToGcButtons(true, false, false, false, false, route)) == 0x02u); // L -> Jump!
			VC_CHECK(SimulateGuestGcShoulderAction(kc, ApplyMappedShouldersToGcButtons(false, true, false, false, false, route)) == 0x03u); // R -> Shield!
			VC_CHECK(SimulateGuestGcShoulderAction(kc, ApplyMappedShouldersToGcButtons(false, false, true, false, false, route)) == 0x04u); // ZL -> Grab!
			VC_CHECK(SimulateGuestGcShoulderAction(kc, ApplyMappedShouldersToGcButtons(false, false, false, true, false, route)) == 0x04u); // ZR -> Grab!
			// Idempotent projection
			const auto once = kc;
			VC_CHECK(ProjectActiveControllerKeyConfigToGc(kc, LocalPadSource::Kpad));
			VC_CHECK(kc == once);
			Reached("bug142:l_jump_zl_grab_exact_parity");
		}

		// 4. Exhaustive 4->3 shoulder equivalence oracle across ALL <=3-distinct-action
		//    configurations from {Attack=0, Special=1, Jump=2, Shield=3, Grab=4}:
		//    EVERY single shoulder button executes its EXACT offline action online!
		{
			const std::array<uint8_t, 5> actions = { 0x00u, 0x01u, 0x02u, 0x03u, 0x04u };
			int verifiedConfigs = 0;
			for (uint8_t aL : actions)
			for (uint8_t aR : actions)
			for (uint8_t aZL : actions)
			for (uint8_t aZR : actions)
			{
				std::unordered_set<uint8_t> uniq = { aL, aR, aZL, aZR };
				if (uniq.size() > 3u)
					continue;
				auto kc = MakeDefaultRetailKeyConfig();
				kc[0x21u] = aL;
				kc[0x22u] = aR;
				kc[0x23u] = aZL;
				kc[0x24u] = aZR;
				VC_CHECK(ResolveLocalKeyConfigForNetplay(kc, true, LocalPadSource::Vpad));
				const auto route = GetActiveMappedShoulderRouting();
				VC_CHECK(SimulateGuestGcShoulderAction(kc, ApplyMappedShouldersToGcButtons(true, false, false, false, false, route)) == aL);
				VC_CHECK(SimulateGuestGcShoulderAction(kc, ApplyMappedShouldersToGcButtons(false, true, false, false, false, route)) == aR);
				VC_CHECK(SimulateGuestGcShoulderAction(kc, ApplyMappedShouldersToGcButtons(false, false, true, false, false, route)) == aZL);
				VC_CHECK(SimulateGuestGcShoulderAction(kc, ApplyMappedShouldersToGcButtons(false, false, false, true, false, route)) == aZR);
				++verifiedConfigs;
			}
			VC_CHECK(verifiedConfigs == 505); // 5^4 - (5*4*3*2) = 625 - 120 = 505 configs!
			Reached("bug142:exhaustive_505_shoulder_configs");
		}

		// 5. Classic Controller [0x2E..0x3A] custom KeyConfig projection (ZL=0x2E, L=0x2F, R=0x30, ZR=0x31).
		{
			auto kc = MakeDefaultRetailKeyConfig();
			kc[0x2Fu] = 0x02u; // Classic L = Jump
			kc[0x2Eu] = 0x04u; // Classic ZL = Grab
			kc[0x30u] = 0x03u; // Classic R = Shield
			kc[0x31u] = 0x04u; // Classic ZR = Grab
			kc[0x37u] = 0x06u; // Classic R-Stick = Tilt
			kc[0x3Au] = 0x00u; // Classic TapJump = OFF
			VC_CHECK(ResolveLocalKeyConfigForNetplay(kc, true, LocalPadSource::Kpad));
			const auto route = GetActiveMappedShoulderRouting();
			VC_CHECK(kc[0x08u] == 0x06u); // C-Stick = Tilt
			VC_CHECK(kc[0x0Bu] == 0x00u); // TapJump = OFF
			VC_CHECK(SimulateGuestGcShoulderAction(kc, ApplyMappedShouldersToGcButtons(true, false, false, false, false, route)) == 0x02u);
			VC_CHECK(SimulateGuestGcShoulderAction(kc, ApplyMappedShouldersToGcButtons(false, false, true, false, false, route)) == 0x04u);
			Reached("bug140_142:classic_keyconfig_projection");
		}

		// 6. Verify Switch Pro Nintendo A/B mapping branch exists in BOTH ProController.cpp
		//    and ClassicController.cpp (plus break; guarding SDLController -> XInput fallthrough).
		{
			const std::filesystem::path thisFile(__FILE__);
			std::filesystem::path repoRoot = thisFile.parent_path().parent_path();
			const std::array<std::filesystem::path, 4> candidates = {
#if defined(CEMU_REPO_ROOT_DIR)
				std::filesystem::path(CEMU_REPO_ROOT_DIR),
#else
				repoRoot,
#endif
				repoRoot,
				std::filesystem::current_path(),
				std::filesystem::current_path().parent_path(),
			};
			for (const auto& cand : candidates)
			{
				if (std::filesystem::exists(cand / "src/input/emulated/ProController.cpp"))
				{
					repoRoot = cand;
					break;
				}
			}
			auto readFileText = [](const std::filesystem::path& p) -> std::string {
				std::ifstream ifs(p, std::ios::binary);
				if (!ifs) return {};
				std::ostringstream ss;
				ss << ifs.rdbuf();
				return ss.str();
			};
			for (const char* rel : { "src/input/emulated/ProController.cpp", "src/input/emulated/ClassicController.cpp" })
			{
				const std::string src = readFileText(repoRoot / rel);
				VC_CHECK(!src.empty());
				const size_t pos = src.find("SDLController::kSwitchProController");
				VC_CHECK(pos != std::string::npos);
				if (pos != std::string::npos)
				{
					const std::string branch = src.substr(pos, 500u);
					VC_CHECK(branch.find("{kButtonId_A, kButton0}") != std::string::npos);
					VC_CHECK(branch.find("{kButtonId_B, kButton1}") != std::string::npos);
					VC_CHECK(branch.find("{kButtonId_X, kButton2}") != std::string::npos);
					VC_CHECK(branch.find("{kButtonId_Y, kButton3}") != std::string::npos);
				}
				const size_t xinputPos = src.find("case InputAPI::XInput:");
				VC_CHECK(xinputPos != std::string::npos && xinputPos > 80u);
				if (xinputPos != std::string::npos && xinputPos > 80u)
				{
					const std::string beforeXinput = src.substr(xinputPos - 80u, 80u);
					VC_CHECK(beforeXinput.find("break;") != std::string::npos);
				}
			}
			Reached("bug141:switch_pro_ab_pro_and_classic");
		}

		ResetActiveMappedShoulderRouting();
		std::printf("[OK] TestBug141And142ShouldersTriggersAndSwitchPro\n");
	}

	// -------------------------------------------------------------------------
	// Suite 4: Bug #147 - Springless GC Digital-Click Passthrough & Auto-Yield
	// -------------------------------------------------------------------------
	void TestBug147SpringlessDigitalClickPassthrough()
	{
		using namespace Rollback;

		SetGuestTriggerPatchAutoYield(false);
		VC_CHECK(IsLocalGcDigitalClickPassthroughAllowed());

		// Springless GCC: digital BTN_L clicked with raw triggerL=0 -> promoted to full retail press (180 -> clamped 150).
		{
			GameCube::PadStatus springless = GameCube::PadStatus::Neutral();
			springless.buttons = GameCube::BTN_L;
			springless.triggerL = 0u;
			springless.triggerR = 0u;
			ApplySpringlessDigitalClickPassthrough(springless, IsLocalGcDigitalClickPassthroughAllowed());
			VC_CHECK(springless.triggerL == 180u);
			VC_CHECK(springless.triggerR == 0u);
#if defined(ENABLE_4GLORY_PLUGIN)
			VC_CHECK(wiiunet::smash4::retail_clamp_trigger(springless.triggerL) == wiiunet::smash4::kTriggerMax);
#endif
			Reached("bug147:springless_promoted");
		}

		// Spring-intact OEM GCC: partial analog (raw 95 -> clamped 65 >= 48) OR full press (raw 210) is 100% untouched!
		{
			GameCube::PadStatus oem = GameCube::PadStatus::Neutral();
			oem.buttons = GameCube::BTN_L;
			oem.triggerL = 95u;
			oem.triggerR = 110u;
			ApplySpringlessDigitalClickPassthrough(oem, IsLocalGcDigitalClickPassthroughAllowed());
			VC_CHECK(oem.triggerL == 95u);
			VC_CHECK(oem.triggerR == 110u);
			Reached("bug147:oem_untouched");
		}

		// Guest trigger-patch mod detected -> auto-yield leaves raw triggerL=0 untouched for the mod.
		{
			SetGuestTriggerPatchAutoYield(true);
			VC_CHECK(!IsLocalGcDigitalClickPassthroughAllowed());
			GameCube::PadStatus modded = GameCube::PadStatus::Neutral();
			modded.buttons = GameCube::BTN_L;
			modded.triggerL = 0u;
			ApplySpringlessDigitalClickPassthrough(modded, IsLocalGcDigitalClickPassthroughAllowed());
			VC_CHECK(modded.triggerL == 0u);
			SetGuestTriggerPatchAutoYield(false);
			Reached("bug147:mod_auto_yield");
		}

		std::printf("[OK] TestBug147SpringlessDigitalClickPassthrough\n");
	}

	// -------------------------------------------------------------------------
	// Suite 5: Non-GC / Mixed Pre-Frame-0 Input Leak Neutralization
	// -------------------------------------------------------------------------
	void TestNonGcPreFrameZeroNeutralization()
	{
		using namespace Rollback;

		// Non-GC VPAD slot during networked pre-Frame-0 window -> MUST neutralize (no live host leak!).
		VC_CHECK(ShouldNeutralizeLiveVpadInRollback(false, true, true, false, false));
		VC_CHECK(ShouldNeutralizeLiveVpadInRollback(true, true, true, false, false));
		// Once rollback delivers input for the slot -> do NOT neutralize.
		VC_CHECK(!ShouldNeutralizeLiveVpadInRollback(true, true, true, false, true));
		// GC slot is handled by VPAD_READ_ERR_NO_CONTROLLER disconnect suppression.
		VC_CHECK(!ShouldNeutralizeLiveVpadInRollback(false, true, true, true, false));
		// Offline play (!isNetConnected) -> NEVER neutralize.
		VC_CHECK(!ShouldNeutralizeLiveVpadInRollback(false, false, true, false, false));
		VC_CHECK(!ShouldNeutralizeLiveVpadInRollback(true, false, true, false, false));
		Reached("leak:vpad_non_gc_pre_frame0");

		// Non-GC KPAD slot during networked pre-Frame-0 window -> stays connected (ShouldSuppress==false)
		// AND neutralizes live host polling (ShouldNeutralize==true)!
		VC_CHECK(!ShouldSuppressLiveKpadInRollback(false, true, true, false, false, false));
		VC_CHECK(ShouldNeutralizeLiveKpadPreFrameZero(false, true, true, false, false, false));
		VC_CHECK(ShouldNeutralizeLiveKpadPreFrameZero(true, true, true, false, false, false));
		// Once rollback input arrives or offline -> NEVER neutralize.
		VC_CHECK(!ShouldNeutralizeLiveKpadPreFrameZero(true, true, true, false, false, true));
		VC_CHECK(!ShouldNeutralizeLiveKpadPreFrameZero(false, false, true, false, false, false));
		VC_CHECK(!ShouldNeutralizeLiveKpadPreFrameZero(true, false, true, false, false, false));
		// GC-mode KPAD continues to be suppressed via ShouldSuppressLiveKpadInRollback.
		VC_CHECK(ShouldSuppressLiveKpadInRollback(false, true, true, true, false, false));
		VC_CHECK(!ShouldNeutralizeLiveKpadPreFrameZero(false, true, true, true, false, false));
		Reached("leak:kpad_non_gc_pre_frame0");

		std::printf("[OK] TestNonGcPreFrameZeroNeutralization\n");
	}

	// -------------------------------------------------------------------------
	// Suite 6: Bug U2 - Direct 1v1 Short-Z Tap (<12f) vs Hold-Z Disconnect (48f)
	// -------------------------------------------------------------------------
	void TestU2DirectCssShortZTapVsHoldZ()
	{
		using namespace Smash4Online;

		// 1. Short Z tap (e.g. 1, 5, and 11 frames) on unlocked Direct CSS ->
		//    NO disconnect, and on release emits a clean 2-frame synthetic Z press + release!
		for (int tapFrames : { 1, 5, 11 })
		{
			CssHoldZTracker holdZ{};
			CssUnlockedZFilterState zState{};
			for (int f = 0; f < tapFrames; ++f)
			{
				const auto r = StepUnlockedCssHoldZ(holdZ, zState, true, true, true, false, false);
				VC_CHECK(!r.fireDisconnect);
				VC_CHECK(r.stripZr);
				VC_CHECK(!r.injectPressZr);
			}
			// Release on next frame -> emits press + trig!
			const auto rel0 = StepUnlockedCssHoldZ(holdZ, zState, true, true, false, false, true);
			VC_CHECK(!rel0.fireDisconnect);
			VC_CHECK(!rel0.stripZr);
			VC_CHECK(rel0.injectPressZr && rel0.injectTrigZr);
			// Duplicate poll within same frame keeps hold steady without double-triggering.
			const auto rel0Sub = StepUnlockedCssHoldZ(holdZ, zState, true, false, false, false, false);
			VC_CHECK(rel0Sub.injectPressZr && !rel0Sub.injectTrigZr);
			// Next frame holds 2nd frame of pulse.
			const auto rel1 = StepUnlockedCssHoldZ(holdZ, zState, true, true, false, false, false);
			VC_CHECK(rel1.injectPressZr && !rel1.injectTrigZr);
			// Next frame emits clean release edge.
			const auto rel2 = StepUnlockedCssHoldZ(holdZ, zState, true, true, false, false, false);
			VC_CHECK(!rel2.injectPressZr && rel2.injectReleaseZr);
			// Following frame is back to completely neutral.
			const auto rel3 = StepUnlockedCssHoldZ(holdZ, zState, true, true, false, false, false);
			VC_CHECK(!rel3.stripZr && !rel3.injectPressZr && !rel3.injectReleaseZr && !rel3.fireDisconnect);
		}
		Reached("u2:short_z_tap_passes_through");

		// 2. Aborted hold (12..47 frames) -> NO disconnect AND NO accidental color tap on release!
		for (int abortFrames : { 12, 24, 47 })
		{
			CssHoldZTracker holdZ{};
			CssUnlockedZFilterState zState{};
			for (int f = 0; f < abortFrames; ++f)
			{
				const auto r = StepUnlockedCssHoldZ(holdZ, zState, true, true, true, false, false);
				VC_CHECK(!r.fireDisconnect && r.stripZr);
			}
			const auto rel = StepUnlockedCssHoldZ(holdZ, zState, true, true, false, false, true);
			VC_CHECK(!rel.fireDisconnect);
			VC_CHECK(!rel.injectPressZr);
			VC_CHECK(rel.stripZr);
		}
		Reached("u2:aborted_hold_swallowed");

		// 3. Full Hold-Z (48 frames) -> fires disconnect on exact 48th frame, no tap on subsequent release!
		{
			CssHoldZTracker holdZ{};
			CssUnlockedZFilterState zState{};
			for (int f = 1; f < kCssDisconnectHoldFrames; ++f)
			{
				const auto r = StepUnlockedCssHoldZ(holdZ, zState, true, true, true, false, false);
				VC_CHECK(!r.fireDisconnect && r.stripZr);
			}
			const auto fire = StepUnlockedCssHoldZ(holdZ, zState, true, true, true, false, false);
			VC_CHECK(fire.fireDisconnect && fire.stripZr && !fire.injectPressZr);
			// Releasing after disconnect fired must NOT emit a synthetic short-Z tap.
			const auto afterRel = StepUnlockedCssHoldZ(holdZ, zState, true, true, false, false, true);
			VC_CHECK(!afterRel.fireDisconnect && !afterRel.injectPressZr && afterRel.stripZr);
			Reached("u2:hold_z_disconnect_48f");
		}

		// 4. Combo cancel (another button held with Z) resets hold counter; ineligible mode never strips Z.
		{
			CssHoldZTracker holdZ{};
			CssUnlockedZFilterState zState{};
			for (int f = 0; f < 20; ++f)
				(void)StepUnlockedCssHoldZ(holdZ, zState, true, true, true, false, false);
			VC_CHECK(holdZ.holdFrames == 20);
			(void)StepUnlockedCssHoldZ(holdZ, zState, true, true, true, /*otherButtonsHeld=*/true, false);
			VC_CHECK(holdZ.holdFrames == 0);

			const auto inelig = StepUnlockedCssHoldZ(holdZ, zState, /*zEligible=*/false, true, true, false, false);
			VC_CHECK(!inelig.stripZr && !inelig.fireDisconnect && !inelig.injectPressZr);
		}

		// 5. Vanilla / 4xM 1.8.2 vs 4xM Dev PortColors short-Z button resolution:
		//    - Vanilla & 4xM 1.8.2 (no PortColors patch): short Z/ZR tap returns 0u and strips
		//      raw ZR (0x0040) without cycling costumes or port colors.
		//    - 4xM Dev (PortColors patch active): short Z/ZR tap injects canonical ZR/Z (0x0040)
		//      strictly on release to cycle port color natively without disturbing fighter costume.
		{
			VC_CHECK(ResolveUnlockedCssShortZInjectButton(/*hasPortColorPatch=*/false) == 0u);
			VC_CHECK(ResolveUnlockedCssShortZInjectButton(/*hasPortColorPatch=*/true) == kCssShortZCanonicalBtnZr);

			// Simulate Vanilla / 4xM 1.8.2 Direct CSS short ZR tap (8f hold + release) -> stripped cleanly (0u).
			CssHoldZTracker holdZ{};
			CssUnlockedZFilterState zState{};
			const uint32_t vanillaBtn = ResolveUnlockedCssShortZInjectButton(false);
			for (int f = 0; f < 8; ++f)
			{
				const auto r = StepUnlockedCssHoldZ(holdZ, zState, true, true, true, false, false);
				VC_CHECK(r.stripZr && !r.injectPressZr && !r.fireDisconnect);
			}
			const auto press = StepUnlockedCssHoldZ(holdZ, zState, true, true, false, false, true);
			VC_CHECK(press.injectPressZr && press.injectTrigZr && !press.fireDisconnect);
			uint32_t hold = 0u, trig = 0u, release = kCssShortZCanonicalBtnZr;
			if (vanillaBtn == 0u)
			{
				hold &= ~kCssShortZCanonicalBtnZr;
				trig &= ~kCssShortZCanonicalBtnZr;
				release &= ~kCssShortZCanonicalBtnZr;
			}
			else
			{
				hold |= vanillaBtn;
				if (press.injectTrigZr)
					trig |= vanillaBtn;
				release &= ~vanillaBtn;
			}
			VC_CHECK(hold == 0u && trig == 0u && release == 0u);

			// Simulate 4xM Dev (PortColors patch active) short ZR tap -> injects canonical ZR (0x0040) on release.
			const uint32_t devBtn = ResolveUnlockedCssShortZInjectButton(true);
			uint32_t devHold = 0u, devTrig = 0u, devRelease = kCssShortZCanonicalBtnZr;
			devHold |= devBtn;
			if (press.injectTrigZr)
				devTrig |= devBtn;
			devRelease &= ~devBtn;
			VC_CHECK(devHold == kCssShortZCanonicalBtnZr && devTrig == kCssShortZCanonicalBtnZr && devRelease == 0u);
			Reached("u2:vanilla_short_z_noop_and_4xm_dev_cycles_zr");
		}

		// 6. Unthrottled VSync=0 menu framerates (60Hz, 120Hz, 144Hz, 180Hz):
		//    A 100ms short Z/ZR tap (real_input_nav.py hold_sec=0.10) would exceed 12 raw swap
		//    frames at 140-180 FPS without CssHoldZClock; with CssHoldZClock paced at 60Hz,
		//    every framerate keeps 100ms under kCssShortZTapMaxFrames (6 ticks < 12), holds the
		//    injected ZR (4xM Dev) pulse solidly across 2 full 60Hz ticks (~33.3ms,
		//    spanning ~6 swap frames at 180Hz) + clean release, maps cleanly to VPAD/Pro/GC bits,
		//    strips Z/ZR cleanly on Vanilla/4xM 1.8.2 (0u), ignores VPAD stick-emulation high bits
		//    (0x40000000), swallows 350ms aborted holds, and fires Hold-Z disconnect at real ~800ms
		//    (never prematurely at 266ms).
		{
			// Demonstrate pre-fix failure mode without CssHoldZClock at 180Hz (100ms = 18 swap frames >= 12).
			{
				CssHoldZTracker rawHoldZ{};
				CssUnlockedZFilterState rawZState{};
				for (int f = 0; f < 18; ++f)
					(void)StepUnlockedCssHoldZ(rawHoldZ, rawZState, true, true, true, false, false);
				const auto rawRel = StepUnlockedCssHoldZ(rawHoldZ, rawZState, true, true, false, false, true);
				VC_CHECK(!rawRel.injectPressZr && rawRel.stripZr && !rawRel.fireDisconnect);
			}

			for (const int fps : { 60, 120, 144, 180 })
			{
				const int64_t dtUs = 1000000 / fps;
				// 6a) 100ms short ZR tap with VPAD left-stick emulation bit set -> injects ZR on 4xM Dev, 0u on Vanilla/4xM 1.8.2!
				{
					CssHoldZTracker holdZ{};
					CssUnlockedZFilterState zState{};
					CssHoldZClock clock{};
					int64_t nowUs = 1000000;
					const int holdSwapFrames = std::max(1, static_cast<int>((100000 + dtUs / 2) / dtUs));
					for (int f = 0; f < holdSwapFrames; ++f, nowUs += dtUs)
					{
						const uint32_t rawHold = kCssShortZCanonicalBtnZr | 0x40000000u; // ZR + VPAD stick-left emu bit
						const bool rawZ = (rawHold & kCssShortZCanonicalBtnZr) != 0u;
						const bool rawOther = ((rawHold & kCssHoldZButtonMask) & ~kCssShortZCanonicalBtnZr) != 0u;
						const bool pulseAct = (zState.shortTapPulseFrames > 0) || zState.releasePulsePending;
						const bool step = clock.ShouldStep(true, rawZ, rawOther, pulseAct, nowUs);
						const auto r = StepUnlockedCssHoldZ(holdZ, zState, true, step, rawZ, rawOther, false);
						VC_CHECK(!r.fireDisconnect && !r.injectPressZr && r.stripZr);
					}
					VC_CHECK(holdZ.holdFrames > 0 && holdZ.holdFrames < kCssShortZTapMaxFrames);

					// Release at 100ms -> immediate press+trig pulse held across >= 33ms (~2 60Hz ticks).
					int pressFrames = 0;
					int trigFrames = 0;
					int releaseFrames = 0;
					int64_t pressStartUs = -1;
					int64_t pressEndUs = -1;
					const uint32_t vanillaBtn = ResolveUnlockedCssShortZInjectButton(/*hasPortColorPatch=*/false);
					const uint32_t devBtn = ResolveUnlockedCssShortZInjectButton(/*hasPortColorPatch=*/true);
					VC_CHECK(vanillaBtn == 0u);
					for (int f = 0; f < fps / 5; ++f, nowUs += dtUs)
					{
						const bool pulseAct = (zState.shortTapPulseFrames > 0) || zState.releasePulsePending;
						const bool step = clock.ShouldStep(true, false, false, pulseAct, nowUs);
						const auto r = StepUnlockedCssHoldZ(holdZ, zState, true, step, false, false, f == 0);
						VC_CHECK(!r.fireDisconnect);
						if (r.injectPressZr)
						{
							if (pressStartUs < 0)
								pressStartUs = nowUs;
							pressEndUs = nowUs;
							++pressFrames;
							if (r.injectTrigZr)
								++trigFrames;
							// Verify exact VPAD (0x0040), Pro (0x0004), and GC (BTN_Z = 0x0010) bits for 4xM Dev.
							VC_CHECK(devBtn == 0x0040u);
							const uint16_t gcBit = (devBtn == 0x2000u) ? GameCube::BTN_X : GameCube::BTN_Z;
							const uint32_t proBit = (devBtn == 0x2000u) ? 0x0008u : 0x0004u;
							VC_CHECK(gcBit == GameCube::BTN_Z && proBit == 0x0004u);
						}
						else if (r.injectReleaseZr)
						{
							++releaseFrames;
						}
					}
					VC_CHECK(trigFrames == 1);
					VC_CHECK(pressFrames >= std::max(2, (fps / 60) * 2));
					VC_CHECK(pressStartUs >= 0 && (pressEndUs - pressStartUs + dtUs) >= 2 * kCssHoldZTickPeriodUs);
					VC_CHECK(releaseFrames >= 1);
				}

				// 6b) 350ms aborted hold at fps -> NO disconnect, NO accidental color tap.
				{
					CssHoldZTracker holdZ{};
					CssUnlockedZFilterState zState{};
					CssHoldZClock clock{};
					int64_t nowUs = 2000000;
					const int abortFrames = static_cast<int>(350000 / dtUs);
					for (int f = 0; f < abortFrames; ++f, nowUs += dtUs)
					{
						const bool step = clock.ShouldStep(true, true, false, false, nowUs);
						const auto r = StepUnlockedCssHoldZ(holdZ, zState, true, step, true, false, false);
						VC_CHECK(!r.fireDisconnect && r.stripZr);
					}
					const bool stepRel = clock.ShouldStep(true, false, false, false, nowUs);
					const auto rel = StepUnlockedCssHoldZ(holdZ, zState, true, stepRel, false, false, true);
					VC_CHECK(!rel.fireDisconnect && !rel.injectPressZr && rel.stripZr);
				}

				// 6c) Hold-Z disconnect fires around 800ms (~48 60Hz ticks), NEVER prematurely at < 700ms!
				{
					CssHoldZTracker holdZ{};
					CssUnlockedZFilterState zState{};
					CssHoldZClock clock{};
					const int64_t startUs = 3000000;
					int64_t nowUs = startUs;
					int64_t firedAtUs = -1;
					for (int f = 0; f < fps * 2; ++f, nowUs += dtUs)
					{
						const bool step = clock.ShouldStep(true, true, false, false, nowUs);
						const auto r = StepUnlockedCssHoldZ(holdZ, zState, true, step, true, false, false);
						if (r.fireDisconnect)
						{
							firedAtUs = nowUs - startUs;
							break;
						}
					}
					VC_CHECK(firedAtUs >= 700000 && firedAtUs <= 950000);
				}
			}
			Reached("u2:high_fps_60hz_paced_short_z_and_hold_z");
		}

		std::printf("[OK] TestU2DirectCssShortZTapVsHoldZ\n");
	}

	// -------------------------------------------------------------------------
	// Suite 7: Cross-Source CSS START Lock-In Edge Reset & No Dual-Fire Cancel
	// -------------------------------------------------------------------------
	void TestCrossSourceCssStartEdgeResetAndNoDualCancel()
	{
		using namespace Smash4Online;

		constexpr uint32_t kBtnB = 0x4000u;
		constexpr uint32_t kBtnZR = 0x0040u;
		constexpr uint32_t kBtnPlus = 0x0008u;

		// 1. Cross-source START lock-in: when VPAD locks CSS into Searching and sets resetEdgesPending,
		//    GameCube polling the SAME held START on the same or next frame MUST observe ZERO edgePress
		//    AND ZERO fake edgeRelease (never fake B or ZR release like prevHold=0xFFFFFFFF caused!).
		{
			uint32_t gcPrevHold = 0u;
			uint32_t gcPrevDir = 0u;
			int gcDirHold = 0;

			// Frame N: resetEdgesPending=true while START is held -> latches prevHold=kBtnPlus, zero edges.
			const auto s0 = StepCanonicalSourceInputEdges(kBtnPlus, 0u, true, gcPrevHold, gcPrevDir, gcDirHold);
			VC_CHECK(s0.consumedReset);
			VC_CHECK(s0.edgePress == 0u);
			VC_CHECK(s0.edgeRelease == 0u);
			VC_CHECK((s0.edgeRelease & (kBtnB | kBtnZR)) == 0u);
			VC_CHECK(gcPrevHold == kBtnPlus);

			// Frame N+1: START still held -> still zero edges.
			const auto s1 = StepCanonicalSourceInputEdges(kBtnPlus, 0u, false, gcPrevHold, gcPrevDir, gcDirHold);
			VC_CHECK(s1.edgePress == 0u && s1.edgeRelease == 0u);

			// Frame N+2: START released -> only kBtnPlus release (no B/ZR release, no press).
			const auto s2 = StepCanonicalSourceInputEdges(0u, 0u, false, gcPrevHold, gcPrevDir, gcDirHold);
			VC_CHECK(s2.edgePress == 0u && s2.edgeRelease == kBtnPlus);

			// Frame N+3: fresh intentional START press -> edgePress == kBtnPlus.
			const auto s3 = StepCanonicalSourceInputEdges(kBtnPlus, 0u, false, gcPrevHold, gcPrevDir, gcDirHold);
			VC_CHECK(s3.edgePress == kBtnPlus && s3.edgeRelease == 0u);
			Reached("flow2:edge_reset_no_fake_start_or_b_release");
		}

		// 2. Searching START cancel debounce blocks 0..199ms duplicate/bounce self-cancel (e.g. 4ms)
		//    and permits intentional cancel >= 200ms later.
		VC_CHECK(!CanCancelSearchingOnCssStartPress(0, true));
		VC_CHECK(!CanCancelSearchingOnCssStartPress(4, true));
		VC_CHECK(!CanCancelSearchingOnCssStartPress(199, true));
		VC_CHECK(CanCancelSearchingOnCssStartPress(200, true));
		VC_CHECK(!CanCancelSearchingOnCssStartPress(500, false));
		Reached("flow2:search_start_cancel_debounce");

		// 3. Virtual Mapped* devices (MappedVpad / MappedPro / etc.) must NEVER project into HPAD
		//    GC ports when allowMappedFallback==false (menus/CSS), while projecting cleanly when
		//    allowMappedFallback==true (in-match rollback capture or explicit map_controllers).
		VC_CHECK(!Rollback::ShouldAllowVirtualMappedGcProjection(false));
		VC_CHECK(Rollback::ShouldAllowVirtualMappedGcProjection(true));
		Reached("flow2:mapped_vpad_no_menu_gc_dual_fire");

		std::printf("[OK] TestCrossSourceCssStartEdgeResetAndNoDualCancel\n");
	}

	// -------------------------------------------------------------------------
	// Suite 8: Crash #101 (MenuCommonMgr Full-Mode Invariant + Intro Abort Gate)
	// -------------------------------------------------------------------------
	void TestCrash101MenuCommonMgrAndIntroAbortGate()
	{
		using namespace Smash4Online;

		// 1. Layer 1A: Exhaustive MenuCommonMgr (state, minimalMode) restoration matrix.
		//    SystemIngameCallScene::OnEnter sets minimalMode=1 (destroying MenuBackgroundController).
		//    If a forced SceneReplace bypasses SystemIngameCallScene::OnExit, (state=2, minimalMode=1)
		//    MUST trigger SwitchToFullMode (MenuCommonMgr::SwitchMode(mgr, 0) @ 0x0309BC84);
		//    unloaded/loading/unloading states MUST trigger LoadSyncFullMode (@ 0x0309BFAC);
		//    already-full (state=2, minimalMode=0) MUST be a zero-cost no-op.
		for (uint32_t st = 0u; st <= 4u; ++st)
		{
			for (uint8_t minMode = 0u; minMode <= 2u; ++minMode)
			{
				const auto act = ResolveMenuCommonRestoreAction(st, minMode);
				if (st == 2u && minMode == 0u)
					VC_CHECK(act == MenuCommonRestoreAction::None);
				else if (st == 2u && minMode != 0u)
					VC_CHECK(act == MenuCommonRestoreAction::SwitchToFullMode);
				else
					VC_CHECK(act == MenuCommonRestoreAction::LoadSyncFullMode);
			}
		}
		Reached("crash101:menu_common_restore_matrix");

		// 2. Layer 1B-1: Preserve BattleFreeze mask (0x10496A48) once inside MeleePause's
		//    quit pipeline, while still clearing it when aborting from normal paused/unpaused states.
		VC_CHECK(ShouldClearGlobalPauseMaskOnAbort(0u));
		VC_CHECK(ShouldClearGlobalPauseMaskOnAbort(0x02FC5D54u)); // State_Unpaused
		VC_CHECK(ShouldClearGlobalPauseMaskOnAbort(0x02FC5A24u)); // State_Paused
		VC_CHECK(!ShouldClearGlobalPauseMaskOnAbort(0x02FC6300u)); // State_LrasDone
		VC_CHECK(!ShouldClearGlobalPauseMaskOnAbort(0x02FC6374u)); // State_CheckLRAS
		VC_CHECK(!ShouldClearGlobalPauseMaskOnAbort(0x02FC647Cu)); // State_BeginQuit
		VC_CHECK(!ShouldClearGlobalPauseMaskOnAbort(0x02FC6570u)); // State_QuitEnd
		VC_CHECK(IsMeleePauseInQuitPipeline(0x02FC6374u));
		VC_CHECK(!IsMeleePauseInQuitPipeline(0x02FC5D54u));
		Reached("crash101:pause_mask_preserved_in_quit_pipeline");

		// 3. Layer 1B-2: Countdown LRAS (e.g. Game 2 frame 50 during MeleeScene::State_IntroWait)
		//    defers MeleePause abort flags until State_Battle enters, while bounding deferral at
		//    kMaxIntroAbortDeferFrames (270f) so stalled mod intros still exit cleanly.
		{
			MeleeIntroAbortGate gate{};
			VC_CHECK(!gate.IsDeferring());
			gate.OnIntroWaitTick();
			VC_CHECK(gate.IsDeferring());

			int firstLogCount = 0;
			for (uint32_t f = 0u; f < 156u; ++f)
			{
				bool firstLog = false;
				VC_CHECK(gate.StepPendingAbortHostTick(firstLog));
				if (firstLog)
					++firstLogCount;
			}
			VC_CHECK(firstLogCount == 1);
			VC_CHECK(gate.IsDeferring());

			uint32_t deferred = 0u;
			VC_CHECK(gate.OnBattleEntered(deferred));
			VC_CHECK(deferred == 156u);
			VC_CHECK(!gate.IsDeferring());

			// Stalled intro cap check: after kMaxIntroAbortDeferFrames ticks, stops deferring.
			gate.Reset();
			gate.OnIntroWaitTick();
			for (uint32_t f = 0u; f < kMaxIntroAbortDeferFrames; ++f)
			{
				bool firstLog = false;
				VC_CHECK(gate.StepPendingAbortHostTick(firstLog));
			}
			VC_CHECK(!gate.IsDeferring());
			bool extraLog = false;
			VC_CHECK(!gate.StepPendingAbortHostTick(extraLog));
			Reached("crash101:intro_wait_defers_until_state_battle_with_cap");
		}

		std::printf("[OK] TestCrash101MenuCommonMgrAndIntroAbortGate\n");
	}

	// -------------------------------------------------------------------------
	// Suite 9: Flow 26 High-FPS Modal Stick Auto-Repeat & Cross-Source Dedup
	// -------------------------------------------------------------------------
	void TestFlow26ModalHighFpsStickRepeatAndCrossSourceDedup()
	{
		using namespace Smash4Online;

		constexpr uint32_t kBtnA = 0x8000u;
		constexpr uint32_t kBtnDown = 0x0100u;

		// 1. Demonstrate pre-fix failure mode: unpaced frame counter at 180 FPS (140ms = 25 frames)
		//    emits 3 dirSteps (frames 0, 18, 23) and wraps the 3-item With Friends menu back to 0!
		{
			uint32_t prevHold = 0u, prevDir = 0u;
			int dirHold = 0;
			int cursor = 0;
			int steps = 0;
			for (int f = 0; f < 25; ++f)
			{
				const auto s = StepCanonicalSourceInputEdges(0u, kBtnDown, false, prevHold, prevDir, dirHold);
				if (s.dirStep & kBtnDown)
				{
					cursor = (cursor + 1) % 3;
					++steps;
				}
			}
			VC_CHECK(steps == 3);
			VC_CHECK(cursor == 0); // Wrapped back to 0 on every single 140ms tilt!
		}

		// 2. Fixed StepCanonicalSourceInputEdgesTimed: across 60..360 FPS, a 140ms stick tilt
		//    ALWAYS steps With Friends EXACTLY ONCE (0 -> 1), a second 140ms tilt steps 1 -> 2,
		//    and a sustained 500ms hold repeats smoothly at nominal 60Hz (~300ms delay, ~83ms rate).
		const std::array<int, 6> kTestFps = { 60, 120, 144, 180, 240, 360 };
		for (int fps : kTestFps)
		{
			const int64_t dtUs = 1000000 / fps;
			uint32_t prevHold = 0u, prevDir = 0u;
			int dirHoldTicks = 0;
			int64_t dirLastTickUs = -1;
			int cursor = 0;
			int64_t nowUs = 1'000'000;

			// Tilt #1: hold DOWN for 140ms -> must step EXACTLY once (0 -> 1).
			int steps1 = 0;
			for (int64_t elapsed = 0; elapsed < 140'000; elapsed += dtUs, nowUs += dtUs)
			{
				const auto s = StepCanonicalSourceInputEdgesTimed(
					0u, kBtnDown, false, nowUs, prevHold, prevDir, dirHoldTicks, dirLastTickUs);
				if (s.dirStep & kBtnDown)
				{
					cursor = (cursor + 1) % 3;
					++steps1;
				}
			}
			VC_CHECK(steps1 == 1);
			VC_CHECK(cursor == 1);

			// Neutral release for 50ms.
			for (int64_t elapsed = 0; elapsed < 50'000; elapsed += dtUs, nowUs += dtUs)
			{
				const auto s = StepCanonicalSourceInputEdgesTimed(
					0u, 0u, false, nowUs, prevHold, prevDir, dirHoldTicks, dirLastTickUs);
				VC_CHECK(s.dirStep == 0u);
			}

			// Tilt #2: hold DOWN for 140ms -> must step EXACTLY once (1 -> 2).
			int steps2 = 0;
			for (int64_t elapsed = 0; elapsed < 140'000; elapsed += dtUs, nowUs += dtUs)
			{
				const auto s = StepCanonicalSourceInputEdgesTimed(
					0u, kBtnDown, false, nowUs, prevHold, prevDir, dirHoldTicks, dirLastTickUs);
				if (s.dirStep & kBtnDown)
				{
					cursor = (cursor + 1) % 3;
					++steps2;
				}
			}
			VC_CHECK(steps2 == 1);
			VC_CHECK(cursor == 2);

			// Neutral release then 500ms hold -> initial step + repeats at 18, 23, 28 ticks = 4 steps.
			(void)StepCanonicalSourceInputEdgesTimed(
				0u, 0u, false, nowUs, prevHold, prevDir, dirHoldTicks, dirLastTickUs);
			nowUs += dtUs;
			int stepsLong = 0;
			for (int64_t elapsed = 0; elapsed < 500'000; elapsed += dtUs, nowUs += dtUs)
			{
				const auto s = StepCanonicalSourceInputEdgesTimed(
					0u, kBtnDown, false, nowUs, prevHold, prevDir, dirHoldTicks, dirLastTickUs);
				if (s.dirStep & kBtnDown)
					++stepsLong;
			}
			VC_CHECK(stepsLong >= 3 && stepsLong <= 4);
		}
		Reached("flow26:modal_60hz_repeat_single_step_all_fps");

		// 3. Cross-source modal deduper: GameCubeAdapterMapControllers=true dual-firing VPAD (src=0)
		//    and GC/HPAD (src=2) on the same frame or within <25ms MUST collapse to 1 step / 1 press,
		//    while same-source intentional taps and distinct buttons pass immediately.
		{
			ModalInputCrossSourceDeduper dedup{};
			int cursor = 0;

			// Same boot frame: VPAD DOWN passes (0 -> 1), mirrored GC DOWN suppressed.
			uint32_t d0 = kBtnDown, p0 = 0u;
			dedup.Filter(0u, 100u, 1'000'000, d0, p0);
			VC_CHECK(d0 == kBtnDown);
			cursor = (cursor + 1) % 3;

			uint32_t d1 = kBtnDown, p1 = 0u;
			dedup.Filter(2u, 100u, 1'000'500, d1, p1);
			VC_CHECK(d1 == 0u);
			VC_CHECK(cursor == 1);

			// Adjacent swap boundary (+5ms < 25ms): mirrored GC DOWN still suppressed.
			uint32_t d2 = kBtnDown, p2 = 0u;
			dedup.Filter(2u, 101u, 1'005'000, d2, p2);
			VC_CHECK(d2 == 0u);

			// Distinct button (A press) on same frame from GC passes, duplicate VPAD A within 5ms suppressed.
			uint32_t d3 = 0u, p3 = kBtnA;
			dedup.Filter(2u, 101u, 1'006'000, d3, p3);
			VC_CHECK(p3 == kBtnA);

			uint32_t d4 = 0u, p4 = kBtnA;
			dedup.Filter(0u, 102u, 1'011'000, d4, p4);
			VC_CHECK(p4 == 0u);

			// Same source (src=0) tapping DOWN quickly is NEVER suppressed.
			uint32_t d5 = kBtnDown, p5 = 0u;
			dedup.Filter(0u, 103u, 1'012'000, d5, p5);
			VC_CHECK(d5 == kBtnDown);

			// After >=25ms on a new frame, cross-source press passes cleanly.
			uint32_t d6 = kBtnDown, p6 = 0u;
			dedup.Filter(2u, 110u, 1'050'000, d6, p6);
			VC_CHECK(d6 == kBtnDown);

			// Reset clears prior state immediately (e.g. opening/closing modal).
			dedup.Reset();
			uint32_t d7 = kBtnDown, p7 = 0u;
			dedup.Filter(0u, 110u, 1'050'100, d7, p7);
			VC_CHECK(d7 == kBtnDown);
			Reached("flow26:modal_cross_source_deduper_blocks_gc_vpad_double_step");
		}

		std::printf("[OK] TestFlow26ModalHighFpsStickRepeatAndCrossSourceDedup\n");
	}

	// -------------------------------------------------------------------------
	// Suite 10 [0.3.18 P0-4]: Pre-Frame-0 HPAD/KPAD/VPAD Input Isolation
	// During State::LaunchingMatch WITHOUT Waiting for Rollback::IsNetConnected()
	// -------------------------------------------------------------------------
	void TestV0318P04PreFrameZeroInputIsolationWithoutNetConnected()
	{
		using namespace Rollback;

		// Ensure baseline starts disarmed (CSS / offline / Training Mode unaffected!).
		SetPreFrameZeroRollbackIsolationActive(false);
		VC_CHECK(!IsPreFrameZeroRollbackIsolationActive());
		{
			std::array<GameCube::PadStatus, GameCube::kNumPorts> ports{};
			VC_CHECK(!FillPreFrameZeroRollbackGcPorts(false, false, true, 0x03u, 0x03u, ports));
			VC_CHECK(!ShouldSuppressLiveKpadInRollback(false, false, true, true, false, false));
			VC_CHECK(!ShouldNeutralizeLiveVpadInRollback(false, false, true, false, false));
			VC_CHECK(!ShouldNeutralizeLiveVpadInRollback(false, false, true, true, false));
			VC_CHECK(!ShouldNeutralizeLiveKpadPreFrameZero(false, false, true, false, false, false));
			Reached("p0_4:offline_and_css_stay_live");
		}

		// 1. Explicit isNetMatchLaunching=true with isNetConnected=false && isSessionRunning=false:
		//    All 4 RollbackInputPolicy helpers enforce deterministic topology BEFORE handshake finishes!
		{
			std::array<GameCube::PadStatus, GameCube::kNumPorts> ports{};
			const bool blocked = FillPreFrameZeroRollbackGcPorts(
				/*isSessionRunning=*/false,
				/*isNetConnected=*/false,
				/*isGameplayRollbackEligible=*/true,
				/*netActiveSlotMask=*/0x03u,
				/*gcModeSlotMask=*/0x03u,
				ports,
				/*isNetMatchLaunching=*/true);
			VC_CHECK(blocked);
			VC_CHECK(ports[0].IsConnected() && ports[0] == GameCube::PadStatus::Neutral());
			VC_CHECK(ports[1].IsConnected() && ports[1] == GameCube::PadStatus::Neutral());
			VC_CHECK(!ports[2].IsConnected());
			VC_CHECK(!ports[3].IsConnected());

			VC_CHECK(ShouldSuppressLiveKpadInRollback(
				false, false, true, /*isGcMode=*/true, false, false, /*isNetMatchLaunching=*/true));
			VC_CHECK(ShouldNeutralizeLiveVpadInRollback(
				false, false, true, /*isSlotGc=*/false, false, /*isNetMatchLaunching=*/true));
			VC_CHECK(ShouldNeutralizeLiveVpadInRollback(
				false, false, true, /*isSlotGc=*/true, false, /*isNetMatchLaunching=*/true));
			VC_CHECK(ShouldNeutralizeLiveKpadPreFrameZero(
				false, false, true, /*isGcMode=*/false, false, false, /*isNetMatchLaunching=*/true));
			Reached("p0_4:explicit_launching_isolates_without_net_connected");
		}

		// 2. Armed global PreFrameZeroRollbackIsolationActive (covers unedited vpad.cpp + nn_hpad + padscore):
		{
			SetPreFrameZeroRollbackIsolationActive(true);
			VC_CHECK(IsPreFrameZeroRollbackIsolationActive());

			std::array<GameCube::PadStatus, GameCube::kNumPorts> ports{};
			const bool blocked = FillPreFrameZeroRollbackGcPorts(
				false, false, true, 0x0Fu, 0x0Fu, ports);
			VC_CHECK(blocked);
			for (size_t p = 0u; p < GameCube::kNumPorts; ++p)
				VC_CHECK(ports[p].IsConnected() && ports[p] == GameCube::PadStatus::Neutral());

			// Even 5-arg vpad.cpp call (isNetConnected=false) neutralizes BOTH non-GC and GC slots!
			VC_CHECK(ShouldNeutralizeLiveVpadInRollback(false, false, true, false, false));
			VC_CHECK(ShouldNeutralizeLiveVpadInRollback(false, false, true, true, false));
			// Once rollback input arrives, neutralization yields cleanly!
			VC_CHECK(!ShouldNeutralizeLiveVpadInRollback(true, false, true, false, true));

			// GC-mode KPAD suppressed; non-GC KPAD neutralized!
			VC_CHECK(ShouldSuppressLiveKpadInRollback(false, false, true, true, false, false));
			VC_CHECK(!ShouldSuppressLiveKpadInRollback(false, false, true, false, false, false));
			VC_CHECK(ShouldNeutralizeLiveKpadPreFrameZero(false, false, true, false, false, false));
			VC_CHECK(!ShouldNeutralizeLiveKpadPreFrameZero(false, false, true, true, false, false));

			// Disarm on disengage -> live host controllers restored cleanly!
			SetPreFrameZeroRollbackIsolationActive(false);
			VC_CHECK(!IsPreFrameZeroRollbackIsolationActive());
			VC_CHECK(!ShouldNeutralizeLiveVpadInRollback(false, false, true, false, false));
			VC_CHECK(!ShouldSuppressLiveKpadInRollback(false, false, true, true, false, false));
			Reached("p0_4:armed_isolation_covers_all_4_helpers_and_disarms");
		}

		std::printf("[OK] TestV0318P04PreFrameZeroInputIsolationWithoutNetConnected\n");
	}

	// -------------------------------------------------------------------------
	// Suite 11 [0.3.21]: Virtual GameCube HPAD E2E Self-Test Env Parser
	// (FORGLORY_SELFTEST_PAD=gc_port1..gc_port8|mapped_kpad)
	// -------------------------------------------------------------------------
	void TestV0321VirtualHpadSelfTestPadEnv()
	{
		using namespace Smash4Online;

		// 1. Default / unset / invalid values MUST stay strictly inert (SelfTestPadMode::Off).
		for (const char* offVal : { static_cast<const char*>(nullptr), "", "   ", "0", "off", "none", "gc_port0", "gc_port9", "gc_port10", "vpad", "garbage" })
		{
			const SelfTestPadConfig cfg = ParseSelfTestPadEnv(offVal);
			VC_CHECK(cfg.mode == SelfTestPadMode::Off);
			VC_CHECK(!ShouldSuppressVpadKpadForVirtualGcSelfTest(cfg));
		}
		Reached("v0321:selftest_pad_inert_by_default");

		// 2. gc_port1..gc_port8 map cleanly to 0..7, enable virtual HPAD, and suppress VPAD/KPAD dual-fire.
		for (uint32_t port1Based = 1u; port1Based <= 8u; ++port1Based)
		{
			const std::string lower = "gc_port" + std::to_string(port1Based);
			const std::string upper = "  GC_PORT" + std::to_string(port1Based) + "\n";
			const SelfTestPadConfig c1 = ParseSelfTestPadEnv(lower.c_str());
			const SelfTestPadConfig c2 = ParseSelfTestPadEnv(upper.c_str());
			VC_CHECK(c1.mode == SelfTestPadMode::GcPort && c1.gcPort == port1Based - 1u);
			VC_CHECK(c2.mode == SelfTestPadMode::GcPort && c2.gcPort == port1Based - 1u);
			VC_CHECK(ShouldSuppressVpadKpadForVirtualGcSelfTest(c1));
			// Verify Smash 4 GC padSlot mapping (Ports 1..8 -> padSlot 9..16)
			VC_CHECK(ResolveLocalPracticePadSlot(LocalPadSource::GameCube, c1.gcPort) == (9u + c1.gcPort));
		}
		Reached("v0321:selftest_pad_gc_ports_1_to_8");

		// 3. mapped_kpad selects KPAD explicitly without suppressing VPAD/KPAD.
		for (const char* kpadVal : { "mapped_kpad", "MAPPED_KPAD", " kpad " })
		{
			const SelfTestPadConfig cfg = ParseSelfTestPadEnv(kpadVal);
			VC_CHECK(cfg.mode == SelfTestPadMode::MappedKpad);
			VC_CHECK(!ShouldSuppressVpadKpadForVirtualGcSelfTest(cfg));
		}
		Reached("v0321:selftest_pad_mapped_kpad");

		std::printf("[OK] TestV0321VirtualHpadSelfTestPadEnv\n");
	}

	// -------------------------------------------------------------------------
	// Suite 15: Report #325 Step 2 - Unified 4xM Pre-Wire Stock Trigger Emulation
	// -------------------------------------------------------------------------
	void TestUnified4xmPrewireStockTriggerEmulation()
	{
		using ForGloryOnline::Hygiene::GcTriggerFixRuntimeMode;
		using ForGloryOnline::Hygiene::ResolveGcTriggerFixRuntimePolicy;

#if defined(ENABLE_4GLORY_PLUGIN)
		// 1. Vanilla hard-locked OFF even if stockEmulationRequested=true -> light analog press untouched.
		{
			const auto pol = ResolveGcTriggerFixRuntimePolicy(
				/*isVanillaManifest=*/true, /*baseHostFixEffective=*/false,
				wiiunet::smash4::kTriggerLine, /*guestTriggerPatchDetected=*/false,
				/*stockEmulationRequested=*/true);
			VC_CHECK(pol.mode == GcTriggerFixRuntimeMode::Off);
			VC_CHECK(!pol.effectiveHostPrewireFix);
			wiiunet::smash4::Smash4Pad pad{};
			pad.tl = 55u;
			pad.buttons = 0u;
			wiiunet::smash4::apply_local_gc_trigger_fix(pad, pol.effectiveHostPrewireFix, pol.threshold);
			VC_CHECK((pad.buttons & wiiunet::smash4::kBtnL) == 0u);
			VC_CHECK(pad.tl == 55u);
			Reached("report325:vanilla_hard_off");
		}

		// 2. Peer A on unified CDN 4xM (af58749fc80a) with Trigger Fix = Auto -> GuestAutoYield:
		//    analog light-press (tl=55, no digital click) stays un-promoted on wire so Melee/P+
		//    analog light-press separation works natively!
		{
			const auto pol = ResolveGcTriggerFixRuntimePolicy(
				/*isVanillaManifest=*/false, /*baseHostFixEffective=*/false,
				wiiunet::smash4::kTriggerLine, /*guestTriggerPatchDetected=*/true,
				/*stockEmulationRequested=*/false);
			VC_CHECK(pol.mode == GcTriggerFixRuntimeMode::GuestAutoYield);
			VC_CHECK(!pol.effectiveHostPrewireFix);
			VC_CHECK(pol.guestTriggerAutoYield);
			wiiunet::smash4::Smash4Pad peerA{};
			peerA.tl = 55u;
			peerA.tr = 60u;
			peerA.buttons = 0u;
			wiiunet::smash4::apply_local_gc_trigger_fix(peerA, pol.effectiveHostPrewireFix, pol.threshold);
			VC_CHECK((peerA.buttons & wiiunet::smash4::kBtnL) == 0u);
			VC_CHECK((peerA.buttons & wiiunet::smash4::kBtnR) == 0u);
			VC_CHECK(peerA.tl == 55u);
			VC_CHECK(peerA.tr == 60u);
			Reached("report325:4xm_auto_yield");
		}

		// 3. Peer B on unified CDN 4xM (af58749fc80a) with Trigger Fix = Off -> StockEmulation:
		//    pre-wire apply_local_gc_trigger_fix promotes tl >= 48 to BTN_L (and tr >= 48 to BTN_R)
		//    ONLY on Peer B's outgoing local GC pad -> 100% stock Smash 4 trigger feel on unified
		//    af58749fc80a guest code with 0 desyncs while Peer A keeps Melee/P+ light-press separation!
		{
			const auto pol = ResolveGcTriggerFixRuntimePolicy(
				/*isVanillaManifest=*/false, /*baseHostFixEffective=*/false,
				wiiunet::smash4::kTriggerLine, /*guestTriggerPatchDetected=*/true,
				/*stockEmulationRequested=*/true);
			VC_CHECK(pol.mode == GcTriggerFixRuntimeMode::StockEmulation);
			VC_CHECK(pol.effectiveHostPrewireFix);
			VC_CHECK(!pol.guestTriggerAutoYield);

			// Analog light-press at threshold (tl=48, tr=55, no digital click) -> promotes BTN_L and BTN_R!
			wiiunet::smash4::Smash4Pad peerBLight{};
			peerBLight.tl = 48u;
			peerBLight.tr = 55u;
			peerBLight.buttons = 0u;
			wiiunet::smash4::apply_local_gc_trigger_fix(peerBLight, pol.effectiveHostPrewireFix, pol.threshold);
			VC_CHECK((peerBLight.buttons & wiiunet::smash4::kBtnL) != 0u);
			VC_CHECK((peerBLight.buttons & wiiunet::smash4::kBtnR) != 0u);
			VC_CHECK(peerBLight.tl == 48u);
			VC_CHECK(peerBLight.tr == 55u);

			// Sub-threshold analog (tl=47, tr=20) -> stays unpressed!
			wiiunet::smash4::Smash4Pad peerBSub{};
			peerBSub.tl = 47u;
			peerBSub.tr = 20u;
			peerBSub.buttons = 0u;
			wiiunet::smash4::apply_local_gc_trigger_fix(peerBSub, pol.effectiveHostPrewireFix, pol.threshold);
			VC_CHECK((peerBSub.buttons & wiiunet::smash4::kBtnL) == 0u);
			VC_CHECK((peerBSub.buttons & wiiunet::smash4::kBtnR) == 0u);

			// Springless digital click (BTN_L=1, tl=0) -> promotes tl to kTriggerMax (150)!
			wiiunet::smash4::Smash4Pad peerBSpringless{};
			peerBSpringless.tl = 0u;
			peerBSpringless.buttons = wiiunet::smash4::kBtnL;
			wiiunet::smash4::apply_local_gc_trigger_fix(peerBSpringless, pol.effectiveHostPrewireFix, pol.threshold);
			VC_CHECK((peerBSpringless.buttons & wiiunet::smash4::kBtnL) != 0u);
			VC_CHECK(peerBSpringless.tl == wiiunet::smash4::kTriggerMax);

			Reached("report325:4xm_off_stock_emulation");
		}
#endif
		std::printf("[OK] TestUnified4xmPrewireStockTriggerEmulation\n");
	}

	void TestBug408BaseSnapshotWpadReconnectAndCssBatteryGuard()
	{
		using namespace Rollback;

		// 1. Exact Bug #408 scenario:
		//    BaseSnapshot captured with VPAD only -> user adds Pro Controller (KPAD ch 0)
		//    -> host m_status consumed to None -> RestoreBaseSnapshot rewinds guest RAM
		//    (g_wpadTable[0].connected=0, batteryLevel=0 -> 5% low-battery popup) AND
		//    padscore::g_guestChannelState[0] -> match runs with live host suppressed ->
		//    DisengageGameplayMatchRollback -> padscore immediately reconnects even though
		//    host m_status is None, and CSS never binds padSlot 2 before guest connect!
		{
			struct FakeGuestWpadTableEntry
			{
				bool connected = false;
				uint8_t batteryLevel = 0u; // Smash 4 .bss default: 0 -> 5% (triggers "Wii Remote battery is running low")
				uint8_t extDevType = kPadscoreWpadDevNotFound;
			};

			FakeGuestWpadTableEntry guestRam{};
			PadscoreGuestChannelState guestTrack{};
			bool disconnectCalled = false;
			bool hostStatusReportConnect = false;
			bool hostExtReportConnect = false;

			auto runTick = [&](bool hasHost, uint8_t hostDevType, bool suppressLive, bool isVirtualPro) {
				PadscoreChannelSyncInput in{};
				in.hasConnectCallback = true;
				in.hasExtensionCallback = true;
				in.disconnectCalled = disconnectCalled;
				in.isVirtualRollbackPro = isVirtualPro;
				in.suppressLiveHost = suppressLive;
				in.hasHostController = (!suppressLive && hasHost);
				in.hostDevType = in.hasHostController ? hostDevType : kPadscoreWpadDevNotFound;
				in.hostStatusReportConnect = in.hasHostController && hostStatusReportConnect;
				in.hostExtReportConnect = in.hasHostController && hostExtReportConnect;

				const auto cAct = ResolvePadscoreChannelConnectStep(in, guestTrack);
				if (cAct.setDisconnectCalled)
					disconnectCalled = true;
				if (cAct.clearHostStatus)
					hostStatusReportConnect = false;
				if (cAct.setHostStatusReportConnect)
					hostStatusReportConnect = true;
				if (cAct.fireConnectCallback)
				{
					if (cAct.connectErr == kPadscoreWpadErrNone)
					{
						// Mirrors cross_f.rpx WPADConnectCallback at 0x033712E0:
						// sets connected=1 and wpadInfo.batteryLevel=4 (100%).
						guestRam.connected = true;
						guestRam.batteryLevel = 4u;
					}
					else
					{
						guestRam.connected = false;
					}
				}
				const auto eAct = ResolvePadscoreChannelExtStep(in, guestTrack);
				if (eAct.clearHostExtStatus)
					hostExtReportConnect = false;
				if (eAct.fireExtensionCallback)
					guestRam.extDevType = eAct.extensionDevType;
				return std::pair<PadscoreChannelConnectAction, PadscoreChannelExtAction>{ cAct, eAct };
			};

			// Boot with GamePad only (no KPAD ch 0).
			auto [c0, e0] = runTick(false, kPadscoreWpadDevNotFound, false, false);
			VC_CHECK(disconnectCalled);
			VC_CHECK(c0.fireConnectCallback && c0.connectErr == kPadscoreWpadErrNoController);
			VC_CHECK(!e0.fireExtensionCallback);
			VC_CHECK(!guestTrack.connected && guestRam.batteryLevel == 0u);

			// Capture BaseSnapshot on Online CSS (VPAD only).
			const FakeGuestWpadTableEntry baseGuestRam = guestRam;
			const PadscoreGuestChannelState baseGuestTrack = guestTrack;

			// User adds Wii U Pro Controller (gc.xml) on CSS AFTER BaseSnapshot.
			hostStatusReportConnect = true;
			hostExtReportConnect = true;
			auto [c1, e1] = runTick(true, kPadscoreWpadDevUrcc, false, false);
			VC_CHECK(c1.fireConnectCallback && c1.connectErr == kPadscoreWpadErrNone);
			VC_CHECK(e1.fireExtensionCallback && e1.extensionDevType == kPadscoreWpadDevUrcc);
			VC_CHECK(!hostStatusReportConnect && !hostExtReportConnect); // consumed to None!
			VC_CHECK(guestTrack.connected && guestRam.connected && guestRam.batteryLevel == 4u);

			// Match found -> RestoreBaseSnapshot rewinds guest RAM AND padscore state,
			// while host ProController still has m_status == None (hostStatusReportConnect == false).
			guestRam = baseGuestRam;
			guestTrack = baseGuestTrack;
			VC_CHECK(!guestRam.connected && guestRam.batteryLevel == 0u);
			VC_CHECK(!guestTrack.connected);

			// During PreFrameZero + active GC-mode match: live host callbacks MUST be suppressed.
			const bool suppressMatch = ShouldSuppressLiveHostWpadCallbacks(
				/*isSessionRunning=*/true,
				/*isNetConnected=*/true,
				/*isGameplayRollbackEligible=*/true,
				/*isGcMode=*/true,
				/*isVirtualRollbackPro=*/false,
				/*isNetMatchLaunching=*/true,
				/*isReplayOrSpectatePlayback=*/false);
			VC_CHECK(suppressMatch);
			auto [cMatch, eMatch] = runTick(true, kPadscoreWpadDevUrcc, suppressMatch, false);
			VC_CHECK(!cMatch.fireConnectCallback && !eMatch.fireExtensionCallback);
			VC_CHECK(!guestRam.connected && guestRam.batteryLevel == 0u);

			// Match ends -> DisengageGameplayMatchRollback.
			// Sub-5ms window BEFORE TickFunction fires: CSS MUST NOT bind padSlot 2 while guestTrack.connected==false!
			VC_CHECK(Smash4Online::IsRetailPadSlotKpad(2));
			VC_CHECK(Smash4Online::IsRetailPadSlotKpad(8));
			VC_CHECK(!Smash4Online::IsRetailPadSlotKpad(0));
			VC_CHECK(!Smash4Online::IsRetailPadSlotKpad(9));
			VC_CHECK(!Smash4Online::CanBindCssCursorToPadSlot(2, guestTrack.connected));
			VC_CHECK(Smash4Online::ResolveSafeCssEntryPadSlot(2, guestTrack.connected) == 0);
			VC_CHECK(Smash4Online::CanBindCssCursorToPadSlot(0, false));
			VC_CHECK(Smash4Online::CanBindCssCursorToPadSlot(9, false));

			// Next 5ms tick after DisengageGameplayMatchRollback:
			// Even with hostStatusReportConnect == false (m_status == None), level-triggered sync
			// immediately delivers WPADConnectCallback(0, WPAD_ERR_NONE) -> batteryLevel = 4 (100%)!
			const bool suppressPost = ShouldSuppressLiveHostWpadCallbacks(
				false, false, true, true, false, false, false);
			VC_CHECK(!suppressPost);
			auto [cPost, ePost] = runTick(true, kPadscoreWpadDevUrcc, suppressPost, false);
			VC_CHECK(cPost.fireConnectCallback && cPost.connectErr == kPadscoreWpadErrNone);
			VC_CHECK(ePost.fireExtensionCallback && ePost.extensionDevType == kPadscoreWpadDevUrcc);
			VC_CHECK(guestTrack.connected && guestRam.connected && guestRam.batteryLevel == 4u);

			// Now CSS cursor promotion to KPAD padSlot 2 is safe with batteryLevel == FULL (4)!
			VC_CHECK(Smash4Online::CanBindCssCursorToPadSlot(2, guestTrack.connected));
			VC_CHECK(Smash4Online::ResolveSafeCssEntryPadSlot(2, guestTrack.connected) == 2);
			Reached("bug408:basesnapshot_postmatch_reconnect");
		}

		// 2. Host controller deletion, device-type swap, and Home-button force reconnect.
		{
			PadscoreGuestChannelState st{ true, true, kPadscoreWpadDevUrcc };
			PadscoreChannelSyncInput in{};
			in.hasConnectCallback = true;
			in.hasExtensionCallback = true;
			in.disconnectCalled = true;

			// Host deletes Pro Controller (switches back to GamePad) -> guest gets disconnect.
			in.hasHostController = false;
			const auto delAct = ResolvePadscoreChannelConnectStep(in, st);
			VC_CHECK(delAct.fireConnectCallback && delAct.connectErr == kPadscoreWpadErrNoController);
			VC_CHECK(!st.connected);

			// Connect as Wiimote (devType=0), then swap to Pro Controller (devType=31).
			in.hasHostController = true;
			in.hostDevType = 0u;
			const auto wConn = ResolvePadscoreChannelConnectStep(in, st);
			const auto wExt = ResolvePadscoreChannelExtStep(in, st);
			VC_CHECK(wConn.fireConnectCallback && wConn.connectErr == kPadscoreWpadErrNone);
			VC_CHECK(wExt.fireExtensionCallback && wExt.extensionDevType == 0u);
			VC_CHECK(st.connected && st.devType == 0u && st.extReported);

			in.hostDevType = kPadscoreWpadDevUrcc;
			const auto swapDisc = ResolvePadscoreChannelConnectStep(in, st);
			VC_CHECK(swapDisc.fireConnectCallback && swapDisc.connectErr == kPadscoreWpadErrNoController);
			VC_CHECK(!st.connected);
			const auto swapConn = ResolvePadscoreChannelConnectStep(in, st);
			const auto swapExt = ResolvePadscoreChannelExtStep(in, st);
			VC_CHECK(swapConn.fireConnectCallback && swapConn.connectErr == kPadscoreWpadErrNone);
			VC_CHECK(swapExt.fireExtensionCallback && swapExt.extensionDevType == kPadscoreWpadDevUrcc);
			VC_CHECK(st.connected && st.devType == kPadscoreWpadDevUrcc && st.extReported);

			// Home button / ReportDisconnect forces 2-tick disconnect -> reconnect cycle.
			in.hostForceReconnect = true;
			const auto homeDisc = ResolvePadscoreChannelConnectStep(in, st);
			VC_CHECK(homeDisc.fireConnectCallback && homeDisc.connectErr == kPadscoreWpadErrNoController);
			VC_CHECK(homeDisc.setHostStatusReportConnect && !st.connected);
			in.hostForceReconnect = false;
			in.hostStatusReportConnect = true;
			const auto homeConn = ResolvePadscoreChannelConnectStep(in, st);
			VC_CHECK(homeConn.fireConnectCallback && homeConn.connectErr == kPadscoreWpadErrNone);
			VC_CHECK(homeConn.clearHostStatus && st.connected);
			Reached("bug408:host_delete_and_type_swap");
		}

		// 3. Virtual rollback Pro connect & post-match disconnect cleanup.
		{
			PadscoreGuestChannelState st{};
			PadscoreChannelSyncInput in{};
			in.hasConnectCallback = true;
			in.hasExtensionCallback = true;
			in.disconnectCalled = true;
			in.isVirtualRollbackPro = true;

			const auto vConn = ResolvePadscoreChannelConnectStep(in, st);
			const auto vExt = ResolvePadscoreChannelExtStep(in, st);
			VC_CHECK(vConn.fireConnectCallback && vConn.connectErr == kPadscoreWpadErrNone);
			VC_CHECK(vExt.fireExtensionCallback && vExt.extensionDevType == kPadscoreWpadDevUrcc);
			VC_CHECK(st.connected && st.devType == kPadscoreWpadDevUrcc && st.extReported);

			// Match ends, no host controller -> virtual Pro cleanly disconnects (no ghost pad).
			in.isVirtualRollbackPro = false;
			in.hasHostController = false;
			const auto vDisc = ResolvePadscoreChannelConnectStep(in, st);
			VC_CHECK(vDisc.fireConnectCallback && vDisc.connectErr == kPadscoreWpadErrNoController);
			VC_CHECK(!st.connected);
			Reached("bug408:virtual_pro_cleanup");
		}

		// 4. Rollback / PreFrameZero / Replay / Spectate suppression matrix.
		{
			VC_CHECK(ShouldSuppressLiveHostWpadCallbacks(true, true, true, true, false, false, false));
			VC_CHECK(ShouldSuppressLiveHostWpadCallbacks(true, true, true, false, false, false, false));
			VC_CHECK(ShouldSuppressLiveHostWpadCallbacks(false, false, true, true, false, true, false));
			VC_CHECK(ShouldSuppressLiveHostWpadCallbacks(false, false, true, false, false, true, false));
			VC_CHECK(ShouldSuppressLiveHostWpadCallbacks(false, false, false, false, false, false, true));
			VC_CHECK(!ShouldSuppressLiveHostWpadCallbacks(true, true, true, false, true, true, false));
			VC_CHECK(!ShouldSuppressLiveHostWpadCallbacks(false, false, true, true, false, false, false));
			VC_CHECK(!ShouldSuppressLiveHostWpadCallbacks(false, false, false, false, false, false, false));
			Reached("bug408:rollback_isolation");
		}

		// 5. Exhaustive state-space convergence & fixed-point proof (all initial x target states).
		{
			const std::array<uint8_t, 4> kDevTypes = { 0u, 2u, kPadscoreWpadDevUrcc, kPadscoreWpadDevNotFound };
			const std::array<std::pair<bool, uint8_t>, 4> kTargets = {{
				{ false, kPadscoreWpadDevNotFound },
				{ true, 0u },
				{ true, 2u },
				{ true, kPadscoreWpadDevUrcc },
			}};
			for (int initConn = 0; initConn <= 1; ++initConn)
			{
				for (int initExt = 0; initExt <= 1; ++initExt)
				{
					for (uint8_t initDev : kDevTypes)
					{
						for (auto [wantConn, wantDev] : kTargets)
						{
							PadscoreGuestChannelState st{ initConn != 0, initExt != 0, initDev };
							PadscoreChannelSyncInput in{};
							in.hasConnectCallback = true;
							in.hasExtensionCallback = true;
							in.disconnectCalled = true;
							in.hasHostController = wantConn;
							in.hostDevType = wantDev;

							// Must converge within <= 2 ticks.
							for (int tick = 0; tick < 2; ++tick)
							{
								(void)ResolvePadscoreChannelConnectStep(in, st);
								(void)ResolvePadscoreChannelExtStep(in, st);
							}
							VC_CHECK(st.connected == wantConn);
							if (wantConn)
							{
								VC_CHECK(st.devType == wantDev);
								VC_CHECK(st.extReported);
							}
							else
							{
								VC_CHECK(!st.extReported);
							}

							// Tick 3 must be a pure fixed point (zero spurious callbacks).
							const auto fpConn = ResolvePadscoreChannelConnectStep(in, st);
							const auto fpExt = ResolvePadscoreChannelExtStep(in, st);
							VC_CHECK(!fpConn.fireConnectCallback);
							VC_CHECK(!fpExt.fireExtensionCallback);
						}
					}
				}
			}
			Reached("bug408:exhaustive_convergence");
		}
		std::printf("[OK] TestBug408BaseSnapshotWpadReconnectAndCssBatteryGuard\n");
	}
} // namespace

int main()
{
	TestVirtualControllerHubZeroBleedAnd8Ports();
	TestBug140ControllerSlotResolutionAndAntiHijack();
	TestBug141And142ShouldersTriggersAndSwitchPro();
	TestBug147SpringlessDigitalClickPassthrough();
	TestNonGcPreFrameZeroNeutralization();
	TestU2DirectCssShortZTapVsHoldZ();
	TestCrossSourceCssStartEdgeResetAndNoDualCancel();
	TestCrash101MenuCommonMgrAndIntroAbortGate();
	TestFlow26ModalHighFpsStickRepeatAndCrossSourceDedup();
	TestV0318P04PreFrameZeroInputIsolationWithoutNetConnected();
	TestV0321VirtualHpadSelfTestPadEnv();
	TestUnified4xmPrewireStockTriggerEmulation();
	TestBug408BaseSnapshotWpadReconnectAndCssBatteryGuard();

	const std::array<const char*, 42> kRequiredReach = {
		"vctrl:gc_mode_alias",
		"vctrl:all_10_device_kinds",
		"vctrl:8port_hpad_adapter0_and_1",
		"vctrl:raw_springless_tl0",
		"vctrl:hostile_float_sanitized",
		"vctrl:wup028_phob_hotplug",
		"vctrl:kpad_0_6_all_devtypes_and_vpad_0_1",
		"bug140:controller1_empty_slot0",
		"bug140:unmapped_slot0_picks_bound_slot1",
		"bug140:classic_and_wiimote_slots",
		"bug140:idle_wup028_anti_hijack",
		"bug141:untagged_retail_r_zr_parity",
		"bug141:digital_only_mapped_triggers",
		"bug141:switch_pro_ab_pro_and_classic",
		"bug142:l_jump_zl_grab_exact_parity",
		"bug142:exhaustive_505_shoulder_configs",
		"bug147:springless_promoted",
		"u2:short_z_tap_passes_through",
		"u2:vanilla_short_z_noop_and_4xm_dev_cycles_zr",
		"u2:high_fps_60hz_paced_short_z_and_hold_z",
		"flow2:edge_reset_no_fake_start_or_b_release",
		"flow2:search_start_cancel_debounce",
		"flow2:mapped_vpad_no_menu_gc_dual_fire",
		"crash101:menu_common_restore_matrix",
		"crash101:pause_mask_preserved_in_quit_pipeline",
		"crash101:intro_wait_defers_until_state_battle_with_cap",
		"flow26:modal_60hz_repeat_single_step_all_fps",
		"flow26:modal_cross_source_deduper_blocks_gc_vpad_double_step",
		"p0_4:offline_and_css_stay_live",
		"p0_4:explicit_launching_isolates_without_net_connected",
		"p0_4:armed_isolation_covers_all_4_helpers_and_disarms",
		"v0321:selftest_pad_inert_by_default",
		"v0321:selftest_pad_gc_ports_1_to_8",
		"v0321:selftest_pad_mapped_kpad",
		"report325:vanilla_hard_off",
		"report325:4xm_auto_yield",
		"report325:4xm_off_stock_emulation",
		"bug408:basesnapshot_postmatch_reconnect",
		"bug408:host_delete_and_type_swap",
		"bug408:virtual_pro_cleanup",
		"bug408:rollback_isolation",
		"bug408:exhaustive_convergence",
	};
	for (const char* tag : kRequiredReach)
	{
		if (g_reached.find(tag) == g_reached.end())
		{
			std::fprintf(stderr, "[FAIL] required reachability marker not reached: %s\n", tag);
			++g_failures;
		}
	}

	if (g_failures != 0)
	{
		std::fprintf(stderr, "FAILED: %d check(s) failed\n", g_failures);
		return 1;
	}
	std::printf("ALL vctrl_and_controls_regression_test checks PASSED (%zu reachability markers).\n", g_reached.size());
	return 0;
}
