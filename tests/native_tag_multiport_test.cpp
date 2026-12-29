// Regression & property test suite for native Smash 4 USA v304 multi-port online
// navigation (VPAD 0..1, KPAD ch 0..6, GC Adapter #1/#2 ports 0..7) and non-destructive
// per-slot nametag persistence across Local Smash, Training, Online 1v1, and Rooms.

#include "Cafe/Online/ForGlory/ForGloryOnline.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Online/Smash4/Smash4Online.h"
#include "Cafe/Online/Smash4/Smash4Persistence.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
			++g_failures;
		}
	}

#define NTMP_CHECK(x) Check((x), #x, __LINE__)

	// 1. LocalOnlinePadBinding atomic pack/unpack + retail 0..25 PadManager bidirectional parity (P1..P5, P8)
	void TestLocalOnlinePadBindingAndRetailPadSlots()
	{
		using namespace Smash4Online;

		// Exhaustive pack/unpack round-trip across all valid VPAD/KPAD/GC ports & explicit flag.
		for (uint8_t srcRaw = 0u; srcRaw <= 2u; ++srcRaw)
		{
			for (uint8_t gc = 0u; gc < 8u; ++gc)
			{
				for (uint8_t kp = 0u; kp < 7u; ++kp)
				{
					for (uint8_t vp = 0u; vp < 2u; ++vp)
					{
						for (int exp = 0; exp < 2; ++exp)
						{
							LocalOnlinePadBinding b{};
							b.source = static_cast<LocalPadSource>(srcRaw);
							b.gcPort = gc;
							b.kpadChannel = kp;
							b.vpadChannel = vp;
							b.explicitlyChosen = (exp != 0);
							const LocalOnlinePadBinding rt = LocalOnlinePadBinding::Unpack(b.Pack());
							NTMP_CHECK(rt == b);
						}
					}
				}
			}
		}

		// Retail USA v304 PadManager 0..25 table verification:
		//   0      = VPAD 0
		//   1      = dummy (must reject)
		//   2..8   = KPAD 0..6
		//   9..16  = HPAD 0..7 (GC Adapter #1 ports 1..4 = 9..12; Adapter #2 ports 5..8 = 13..16)
		//   17..25 = 3DS/dummy (must reject)
		{
			LocalOnlinePadBinding dec{};
			NTMP_CHECK(DecodeRetailPadSlot(0, dec));
			NTMP_CHECK(dec.source == LocalPadSource::Vpad && dec.vpadChannel == 0u && dec.explicitlyChosen);
			NTMP_CHECK(ResolveRetailPadSlot(dec) == 0);

			NTMP_CHECK(!DecodeRetailPadSlot(-1, dec));
			NTMP_CHECK(!DecodeRetailPadSlot(1, dec));
			NTMP_CHECK(!DecodeRetailPadSlot(17, dec));
			NTMP_CHECK(!DecodeRetailPadSlot(25, dec));
			NTMP_CHECK(!DecodeRetailPadSlot(26, dec));

			for (int32_t ch = 0; ch < 7; ++ch)
			{
				const int32_t slot = 2 + ch;
				NTMP_CHECK(DecodeRetailPadSlot(slot, dec));
				NTMP_CHECK(dec.source == LocalPadSource::Kpad);
				NTMP_CHECK(dec.kpadChannel == static_cast<uint8_t>(ch));
				NTMP_CHECK(dec.explicitlyChosen);
				NTMP_CHECK(ResolveRetailPadSlot(dec) == slot);
				NTMP_CHECK(ResolveLocalPracticePadSlot(LocalPadSource::Kpad, 0u, static_cast<uint32_t>(ch)) == slot);
			}

			for (int32_t p = 0; p < 8; ++p)
			{
				const int32_t slot = 9 + p;
				NTMP_CHECK(DecodeRetailPadSlot(slot, dec));
				NTMP_CHECK(dec.source == LocalPadSource::GameCube);
				NTMP_CHECK(dec.gcPort == static_cast<uint8_t>(p));
				NTMP_CHECK(dec.explicitlyChosen);
				NTMP_CHECK(ResolveRetailPadSlot(dec) == slot);
				NTMP_CHECK(ResolveLocalPracticePadSlot(LocalPadSource::GameCube, static_cast<uint32_t>(p), 0u) == slot);
			}
		}

		// BuildPostMatchCssPadSlots / BuildRoomCssPadSlots / BuildOnlineCssEntryPadSlots for KPAD 0..6 & GC 0..7
		for (int localSlot = 0; localSlot < 4; ++localSlot)
		{
			for (uint32_t ch = 0u; ch < 7u; ++ch)
			{
				const auto slots = BuildPostMatchCssPadSlots(localSlot, LocalPadSource::Kpad, 0u, ch);
				for (int s = 0; s < 8; ++s)
				{
					const uint8_t expected = (s == localSlot) ? static_cast<uint8_t>(2u + ch) : 0xFFu;
					NTMP_CHECK(slots[static_cast<size_t>(s)] == expected);
				}
				const auto entryHuman = BuildOnlineCssEntryPadSlots(localSlot, true, LocalPadSource::Kpad, 0u, ch);
				NTMP_CHECK(entryHuman == slots);
				const auto entryEmpty = BuildOnlineCssEntryPadSlots(localSlot, false, LocalPadSource::Kpad, 0u, ch);
				for (uint8_t v : entryEmpty)
					NTMP_CHECK(v == 0xFFu);
			}

			for (uint32_t gp = 0u; gp < 8u; ++gp)
			{
				const auto slots = BuildRoomCssPadSlots(localSlot, LocalPadSource::GameCube, gp, 0u);
				for (int s = 0; s < 8; ++s)
				{
					const uint8_t expected = (s == localSlot) ? static_cast<uint8_t>(9u + gp) : 0xFFu;
					NTMP_CHECK(slots[static_cast<size_t>(s)] == expected);
				}
			}
		}
		const auto pendingGuest = BuildRoomCssPadSlots(-1, LocalPadSource::GameCube, 5u, 0u);
		for (uint8_t v : pendingGuest)
			NTMP_CHECK(v == 0xFFu);
	}

	// 2. Initial pad resolution, Adapter #2 ports 4..7, KPAD ch 0..6, and CSS auto-join parity (P1, P3)
	void TestInitialPadAndAutoJoinParity()
	{
		using namespace Smash4Online;

		// Adapter #2 ports 4..7 must NOT wrap to 0..3 via & 3u.
		for (uint32_t p = 0u; p < 8u; ++p)
		{
			const auto selAuto = ResolveInitialLocalPadSource(false, LocalPadSource::Vpad, 0u, true, p, true, true, 0u, 0u);
			NTMP_CHECK(selAuto.source == LocalPadSource::GameCube);
			NTMP_CHECK(selAuto.gcPort == p);

			const auto selExplicit = ResolveInitialLocalPadSource(true, LocalPadSource::GameCube, p, false, 0u, true, true, 0u, 0u);
			NTMP_CHECK(selExplicit.source == LocalPadSource::GameCube);
			NTMP_CHECK(selExplicit.gcPort == p);
		}

		// Cold-boot fallback with no VPAD0 and KPAD configured on channels 1..6 (including 4..6).
		for (uint32_t ch = 0u; ch < 7u; ++ch)
		{
			const auto selKp = ResolveInitialLocalPadSource(false, LocalPadSource::Vpad, 0u, false, 0u, false, true, 0u, ch);
			NTMP_CHECK(selKp.source == LocalPadSource::Kpad);
			NTMP_CHECK(selKp.kpadChannel == ch);

			const auto selExpKp = ResolveStageSelectPadLock(true, LocalPadSource::Kpad, 0u, true, 0u, true, true, ch, 0u);
			NTMP_CHECK(selExpKp.source == LocalPadSource::Kpad);
			NTMP_CHECK(selExpKp.kpadChannel == ch);
		}

		// Auto-join A injection matches exact GC port (0..7) and exact KPAD channel (0..6) without collision.
		for (uint32_t p = 0u; p < 8u; ++p)
		{
			for (uint32_t q = 0u; q < 8u; ++q)
			{
				const bool inj = ShouldInjectCssAutoJoinA(
					LocalPadSource::GameCube, q, LocalPadSource::GameCube, p, true, false, 0u);
				NTMP_CHECK(inj == (p == q));
			}
		}
		for (uint32_t ch = 0u; ch < 7u; ++ch)
		{
			for (uint32_t callCh = 0u; callCh < 7u; ++callCh)
			{
				const bool inj = ShouldInjectCssAutoJoinA(
					LocalPadSource::Kpad, 0u, LocalPadSource::Kpad, 0u, true, false, 0u, callCh, ch);
				NTMP_CHECK(inj == (callCh == ch));
			}
		}
	}

	// 3. KPAD ch 1..6 & VPAD ch 1 Online CSS/SSS/Practice routing + Stage Strike lock parity (P1, P5)
	void TestKpadAndVpadOnlineRoutingAndStageStrikeLock()
	{
		using namespace Smash4Online;

		for (uint8_t activeCh = 1u; activeCh < 7u; ++activeCh)
		{
			LocalOnlinePadBinding activeB{ LocalPadSource::Kpad, 0u, activeCh, 0u, true };

			// Online CSS: active KPAD ch 1..6 routes cleanly; idle KPAD ch 0 is neutralized.
			NTMP_CHECK(EvaluatePadChannelOnlineRoute(
				LocalPadSource::Kpad, static_cast<int>(activeCh), activeB,
				/*onlineCssSession=*/true, /*inStageStrike=*/false, /*inPracticeQueue=*/false,
				CodePromptKind::None, /*isLaunchingMatch=*/false, /*hasActiveInputNow=*/false,
				/*canSwitchToThisChannel=*/false) == PadChannelOnlineRoute::RouteToOnlineFilter);

			NTMP_CHECK(EvaluatePadChannelOnlineRoute(
				LocalPadSource::Kpad, 0, activeB,
				true, false, false, CodePromptKind::None, false, false, false) ==
				PadChannelOnlineRoute::NeutralizeSecondary);

			// Offline Local Smash: non-active KPAD channels are NEVER neutralized!
			NTMP_CHECK(EvaluatePadChannelOnlineRoute(
				LocalPadSource::Kpad, 0, activeB,
				false, false, false, CodePromptKind::None, false, false, false) !=
				PadChannelOnlineRoute::NeutralizeSecondary);
			const int otherOfflineCh = (activeCh == 5u) ? 6 : 5;
			NTMP_CHECK(EvaluatePadChannelOnlineRoute(
				LocalPadSource::Kpad, otherOfflineCh, activeB,
				false, false, false, CodePromptKind::None, false, false, false) ==
				PadChannelOnlineRoute::PassThroughOffline);

			// Stage Strike lock on KPAD ch activeCh: allows ONLY activeCh, blocks all other KPAD, VPAD, GC 0..7.
			bool startNeedRel = false;
			bool prevPlus = false;
			const auto okRes = EvaluateStageSelectControllerFilter(
				LocalPadSource::Kpad, static_cast<int>(activeCh),
				LocalPadSource::Kpad, 0u, /*anyonePicks=*/true, /*plusHeldNow=*/true,
				startNeedRel, prevPlus, false, true, false, false, activeCh, 0u);
			NTMP_CHECK(!okRes.blockAll);
			NTMP_CHECK(okRes.triggerRandom);

			for (int otherCh = 0; otherCh < 7; ++otherCh)
			{
				if (otherCh == static_cast<int>(activeCh))
					continue;
				bool s2 = false, p2 = false;
				const auto blocked = EvaluateStageSelectControllerFilter(
					LocalPadSource::Kpad, otherCh,
					LocalPadSource::Kpad, 0u, false, false, s2, p2, false, true, false, false, activeCh, 0u);
				NTMP_CHECK(blocked.blockAll);
			}
			for (int gp = 0; gp < 8; ++gp)
			{
				bool s2 = false, p2 = false;
				const auto blocked = EvaluateStageSelectControllerFilter(
					LocalPadSource::GameCube, gp,
					LocalPadSource::Kpad, 0u, false, false, s2, p2, false, true, false, false, activeCh, 0u);
				NTMP_CHECK(blocked.blockAll);
			}
		}

		// Stage Strike lock on GC Adapter #2 Port 5..8 (ports 4..7): must NOT collide with Ports 1..4 (0..3)!
		for (uint32_t lockedGc = 4u; lockedGc < 8u; ++lockedGc)
		{
			for (int testPort = 0; testPort < 8; ++testPort)
			{
				bool s = false, p = false;
				const auto res = EvaluateStageSelectControllerFilter(
					LocalPadSource::GameCube, testPort,
					LocalPadSource::GameCube, lockedGc, false, false, s, p);
				NTMP_CHECK(res.blockAll == (testPort != static_cast<int>(lockedGc)));
			}
		}

		// Stage Strike lock on VPAD ch 1: allows ch 1, blocks ch 0.
		{
			bool s = false, p = false;
			NTMP_CHECK(!EvaluateStageSelectControllerFilter(
				LocalPadSource::Vpad, 1, LocalPadSource::Vpad, 0u, false, false, s, p,
				false, true, false, false, 0u, 1u).blockAll);
			NTMP_CHECK(EvaluateStageSelectControllerFilter(
				LocalPadSource::Vpad, 0, LocalPadSource::Vpad, 0u, false, false, s, p,
				false, true, false, false, 0u, 1u).blockAll);
		}
	}

	// 4. Simultaneous plugged Port 1 drift/bump resistance + deliberate idle switch (P2, P4)
	void TestMultiPortDriftAndBumpResistance()
	{
		using namespace Smash4Online;

		// Port 1 stick drift (candidateDigitalButtonPressed == false): NEVER hijacks Port 2, even if idle forever!
		NTMP_CHECK(!CanSwitchOnlineActivePad(true, false, 10000u, 10u, false));
		NTMP_CHECK(!CanSwitchOnlineActivePad(false, false, 10000u, 10u, false));

		// Port 2 actively pressed right now: Port 1 digital bump MUST NOT hijack!
		NTMP_CHECK(!CanSwitchOnlineActivePad(true, true, 500u, 400u, true));

		// Port 2 active within last < kOnlinePadSwitchIdleFrames (e.g. 5 frames ago): Port 1 bump MUST NOT hijack!
		NTMP_CHECK(!CanSwitchOnlineActivePad(true, false, 505u, 500u, true));
		NTMP_CHECK(!CanSwitchOnlineActivePad(true, false, 500u + kOnlinePadSwitchIdleFrames - 1u, 500u, true));

		// Port 2 idle >= kOnlinePadSwitchIdleFrames AND deliberate digital button press on Port 1: switch allowed!
		NTMP_CHECK(CanSwitchOnlineActivePad(true, false, 500u + kOnlinePadSwitchIdleFrames, 500u, true));

		// Port 2 physically unplugged AND deliberate digital button press on Port 1: immediate switch allowed!
		NTMP_CHECK(CanSwitchOnlineActivePad(false, false, 501u, 500u, true));

		// Secondary GC ports MUST be neutralized during Online Practice Queue even when blockOthers == false
		// (matches EvaluatePadChannelOnlineRoute for VPAD/KPAD), while offline 2P-8P stays unblocked!
		NTMP_CHECK(ShouldNeutralizeInactiveGcPort(/*blockOthers=*/false, /*inPracticeQueue=*/true));
		NTMP_CHECK(ShouldNeutralizeInactiveGcPort(/*blockOthers=*/true, /*inPracticeQueue=*/false));
		NTMP_CHECK(ShouldNeutralizeInactiveGcPort(/*blockOthers=*/true, /*inPracticeQueue=*/true));
		NTMP_CHECK(!ShouldNeutralizeInactiveGcPort(/*blockOthers=*/false, /*inPracticeQueue=*/false));
	}

	// 5. OfflineInputDelayControllerBank 8-port GC + 7-channel KPAD parity (P3)
	void TestOfflineInputDelayEightGcSevenKpad()
	{
		using namespace ForGloryOnline;

		OfflineInputDelayControllerBank bank;

		// All 8 GC ports (including Adapter #2 ports 4..7) delay independently across 2f guest-frame stepping.
		for (int p = 0; p < 8; ++p)
		{
			OfflineGcPadSample s0{};
			s0.connected = true;
			s0.buttons = static_cast<uint16_t>(0x0100u + p);
			NTMP_CHECK(bank.ApplyGcPortAtFrame(p, 2u, 10u, s0));
			NTMP_CHECK(s0.buttons == static_cast<uint16_t>(0x0100u + p)); // warmup emits frame 10

			OfflineGcPadSample s1{};
			s1.connected = true;
			s1.buttons = static_cast<uint16_t>(0x0200u + p);
			NTMP_CHECK(bank.ApplyGcPortAtFrame(p, 2u, 11u, s1));
			NTMP_CHECK(s1.buttons == static_cast<uint16_t>(0x0100u + p)); // delayed 2f -> still frame 10

			OfflineGcPadSample s2{};
			s2.connected = true;
			s2.buttons = static_cast<uint16_t>(0x0300u + p);
			NTMP_CHECK(bank.ApplyGcPortAtFrame(p, 2u, 12u, s2));
			NTMP_CHECK(s2.buttons == static_cast<uint16_t>(0x0100u + p)); // frame 12 emits frame 10

			OfflineGcPadSample s3{};
			s3.connected = true;
			s3.buttons = static_cast<uint16_t>(0x0400u + p);
			NTMP_CHECK(bank.ApplyGcPortAtFrame(p, 2u, 13u, s3));
			NTMP_CHECK(s3.buttons == static_cast<uint16_t>(0x0200u + p)); // frame 13 emits frame 11!
		}

		// Subframe burst delay on Adapter #2 Port 7 (global index 7).
		OfflineInputDelayControllerBank subframeBank;
		{
			OfflineGcFramePacket p10{};
			p10.connected = true;
			p10.count = 2u;
			p10.samples[0].connected = true;
			p10.samples[0].buttons = 0x0001u;
			p10.samples[1].connected = true;
			p10.samples[1].buttons = 0x0002u;
			NTMP_CHECK(subframeBank.ApplyGcSubframePacketAtFrame(7, 1u, 100u, p10));
			NTMP_CHECK(p10.count == 2u && p10.samples[1].buttons == 0x0002u);

			OfflineGcFramePacket p11{};
			p11.connected = true;
			p11.count = 1u;
			p11.samples[0].connected = true;
			p11.samples[0].buttons = 0x0004u;
			NTMP_CHECK(subframeBank.ApplyGcSubframePacketAtFrame(7, 1u, 101u, p11));
			NTMP_CHECK(p11.samples[0].buttons == 0x0002u); // steady tail of frame 100
		}

		// Out-of-range GC ports fail closed.
		{
			OfflineGcPadSample bad{};
			bad.connected = true;
			NTMP_CHECK(!bank.ApplyGcPortAtFrame(-1, 2u, 10u, bad));
			NTMP_CHECK(!bank.ApplyGcPortAtFrame(8, 2u, 10u, bad));
		}

		// All 7 KPAD channels (0..6, including 4..6 for 5P-8P local Smash) delay independently.
		for (int ch = 0; ch < 7; ++ch)
		{
			uint32_t hold = static_cast<uint32_t>(1u << ch), trig = hold, rel = 0u;
			float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f;
			NTMP_CHECK(bank.ApplyKpadAtFrame(ch, 1u, 20u, hold, trig, rel, lx, ly, rx, ry));
			NTMP_CHECK(hold == static_cast<uint32_t>(1u << ch));

			hold = 0x8000u;
			trig = 0x8000u;
			rel = 0u;
			NTMP_CHECK(bank.ApplyKpadAtFrame(ch, 1u, 21u, hold, trig, rel, lx, ly, rx, ry));
			NTMP_CHECK(hold == static_cast<uint32_t>(1u << ch)); // delayed 1f -> frame 20

			hold = 0u;
			trig = 0u;
			rel = 0u;
			NTMP_CHECK(bank.ApplyKpadAtFrame(ch, 1u, 22u, hold, trig, rel, lx, ly, rx, ry));
			NTMP_CHECK(hold == 0x8000u); // frame 22 emits frame 21!
		}
		{
			uint32_t h = 1u, t = 1u, r = 0u;
			float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f;
			NTMP_CHECK(!bank.ApplyKpadAtFrame(-1, 1u, 20u, h, t, r, lx, ly, rx, ry));
			NTMP_CHECK(!bank.ApplyKpadAtFrame(7, 1u, 20u, h, t, r, lx, ly, rx, ry));
		}
	}

	// 6. Non-destructive per-slot appState + 0xDBC[0..7] tag persistence across Local <-> Online (T1, T2)
	void TestNonDestructivePerSlotTagPersistence()
	{
		using namespace ForGloryOnline::Hygiene;

		// Scenario A: 8P Local Smash -> Online 1v1 -> Exit back to Local Smash (ALL 8 slots preserved!)
		{
			OnlinePersistentTagOverlay ov{};
			const std::array<uint8_t, 8> local8p{ 3u, 7u, 12u, 25u, 40u, 51u, 62u, 73u };
			uint8_t remIdx = kNoNameTagIdx;
			NTMP_CHECK(ov.SnapshotOnOnlineEnter(local8p, remIdx, false));
			NTMP_CHECK(remIdx == 3u);

			std::array<uint8_t, 8> restored{};
			NTMP_CHECK(ov.BuildOfflineRestoreTable(remIdx, true, restored));
			NTMP_CHECK(restored == local8p);
		}

		// Scenario B: 4P Local Smash -> Online Room Guest (slot 2) -> Guest changes tag to 19 -> Exit to Local Smash
		{
			OnlinePersistentTagOverlay ov{};
			const std::array<uint8_t, 8> local4p{ 3u, 7u, 12u, 25u, 120u, 120u, 120u, 120u };
			uint8_t remIdx = kNoNameTagIdx;
			NTMP_CHECK(ov.SnapshotOnOnlineEnter(local4p, remIdx, false));
			NTMP_CHECK(remIdx == 3u);

			// Guest changes tag to 19 while sitting in Room slot 2.
			ov.OnOnlineLocalTagChanged(19u);
			remIdx = 19u;

			std::array<uint8_t, 8> restored{};
			NTMP_CHECK(ov.BuildOfflineRestoreTable(remIdx, true, restored));
			NTMP_CHECK(restored[0] == 19u);
			NTMP_CHECK(restored[1] == 7u);
			NTMP_CHECK(restored[2] == 12u);
			NTMP_CHECK(restored[3] == 25u);
		}

		// Scenario C: Online player switches to Tag 12 (which P3 held in Local Smash) -> retail uniqueness 0x03021370
		{
			OnlinePersistentTagOverlay ov{};
			const std::array<uint8_t, 8> local4p{ 3u, 7u, 12u, 25u, 120u, 120u, 120u, 120u };
			uint8_t remIdx = 3u;
			(void)ov.SnapshotOnOnlineEnter(local4p, remIdx, false);
			ov.OnOnlineLocalTagChanged(12u);

			std::array<uint8_t, 8> restored{};
			NTMP_CHECK(ov.BuildOfflineRestoreTable(12u, true, restored));
			NTMP_CHECK(restored[0] == 12u);
			NTMP_CHECK(restored[1] == 7u);
			NTMP_CHECK(restored[2] == kNoNameTagIdx); // deduped cleanly
			NTMP_CHECK(restored[3] == 25u);
		}

		// Scenario D: Offline Local Smash / Training slot 0 change overrides stale Online tag (T2)
		{
			OnlinePersistentTagOverlay ov{};
			uint8_t remIdx = 3u; // stale Online tag from previous visit
			ov.OnOfflineSlotTagSelected(0, 9u); // user picked Tag 9 in Local Smash / Training
			ov.OnOfflineSlotTagSelected(2, 44u); // P3 changed offline; must NOT affect slot 0
			const std::array<uint8_t, 8> liveOffline{ 9u, 7u, 44u, 25u, 120u, 120u, 120u, 120u };
			NTMP_CHECK(ov.SnapshotOnOnlineEnter(liveOffline, remIdx, false));
			NTMP_CHECK(remIdx == 9u);

			// User goes back offline, switches slot 0 explicitly to "No Name" (120), then enters Online.
			std::array<uint8_t, 8> restored{};
			NTMP_CHECK(ov.BuildOfflineRestoreTable(remIdx, true, restored));
			NTMP_CHECK(restored == liveOffline);

			ov.OnOfflineSlotTagSelected(0, kNoNameTagIdx);
			const std::array<uint8_t, 8> liveNoName{ kNoNameTagIdx, 7u, 44u, 25u, 120u, 120u, 120u, 120u };
			NTMP_CHECK(ov.SnapshotOnOnlineEnter(liveNoName, remIdx, false));
			NTMP_CHECK(remIdx == kNoNameTagIdx);
		}
	}

	// 7. Cross-boot tag-selection.json persistence & SyncCssNameTagFrame name-only boot lookup (T4)
	void TestCrossBootTagPersistenceAndBootLookup()
	{
		using namespace ForGloryOnline::Hygiene;

		// 7a. SyncCssNameTagFrame resolves cross-boot name-only tag (idx == 120, nameTag == "CLARK").
		{
			RememberedNameTagState rem{};
			rem.idx = kNoNameTagIdx;
			rem.nameTag = "CLARK";
			rem.restoredThisCssVisit = false;
			uint8_t liveIdx = kNoNameTagIdx;

			auto lookup = [](uint8_t prefIdx, const std::string& expName, uint8_t& outIdx,
			                 std::array<uint8_t, 60>& outKc, std::string& outName) noexcept -> bool {
				(void)prefIdx;
				if (expName == "CLARK")
				{
					outIdx = 17u;
					outKc.fill(0x05u);
					outName = "CLARK";
					return true;
				}
				return false;
			};

			NTMP_CHECK(SyncCssNameTagFrame(liveIdx, 2u, rem, false, lookup));
			NTMP_CHECK(liveIdx == 17u);
			NTMP_CHECK(rem.idx == 17u);
			NTMP_CHECK(rem.hasKeyConfig && rem.keyConfig[0] == 0x05u);
			NTMP_CHECK(rem.restoredThisCssVisit);
		}

		// 7b. Missing/deleted saved tag clears cleanly on settle without spinning.
		{
			RememberedNameTagState rem{};
			rem.idx = kNoNameTagIdx;
			rem.nameTag = "DELETED";
			rem.restoredThisCssVisit = false;
			uint8_t liveIdx = kNoNameTagIdx;
			auto lookupNone = [](uint8_t, const std::string&, uint8_t&, std::array<uint8_t, 60>&, std::string&) noexcept -> bool {
				return false;
			};
			NTMP_CHECK(!SyncCssNameTagFrame(liveIdx, 2u, rem, false, lookupNone));
			NTMP_CHECK(liveIdx == kNoNameTagIdx);
			NTMP_CHECK(rem.idx == kNoNameTagIdx && rem.nameTag.empty());
			NTMP_CHECK(rem.restoredThisCssVisit);
		}

		// 7c. Smash4Persistence tag-selection.json atomic round-trip, mode preservation, legacy fallback, dirty signal.
		const auto tmpRoot = std::filesystem::temp_directory_path() /
			("cemu_native_tag_multiport_test_" + std::to_string(
				std::chrono::steady_clock::now().time_since_epoch().count()));
		std::error_code ec;
		std::filesystem::remove_all(tmpRoot, ec);
		std::filesystem::create_directories(tmpRoot, ec);

		const std::string dirStr = tmpRoot.string();
		const std::string uid = "usr_001";

		// Legacy last-tag.json backward compatibility
		{
			const auto legacyDir = tmpRoot / uid;
			std::filesystem::create_directories(legacyDir, ec);
			std::ofstream ofs(legacyDir / "last-tag.json", std::ios::binary | std::ios::trunc);
			ofs << R"({"tag":"LEGACY"})";
			ofs.close();

			Smash4Persistence::SavedTagSelection sel{};
			NTMP_CHECK(Smash4Persistence::LoadTagSelection(dirStr, uid, sel));
			NTMP_CHECK(sel.mode == Smash4Persistence::TagSelectionMode::Last);
			NTMP_CHECK(sel.EffectiveInitialTag() == "LEGACY");
		}

		// Pinned mode preserved when UpdateLastTagSelection updates lastTag on CSS pick!
		{
			Smash4Persistence::SavedTagSelection pinned{};
			pinned.mode = Smash4Persistence::TagSelectionMode::Pinned;
			pinned.pinnedTag = "MAIN";
			pinned.lastTag = "ALT";
			NTMP_CHECK(Smash4Persistence::SaveTagSelection(dirStr, uid, pinned));
			NTMP_CHECK(Smash4Persistence::UpdateLastTagSelection(dirStr, uid, "SECOND"));

			Smash4Persistence::SavedTagSelection loaded{};
			NTMP_CHECK(Smash4Persistence::LoadTagSelection(dirStr, uid, loaded));
			NTMP_CHECK(loaded.mode == Smash4Persistence::TagSelectionMode::Pinned);
			NTMP_CHECK(loaded.pinnedTag == "MAIN");
			NTMP_CHECK(loaded.lastTag == "SECOND");
			NTMP_CHECK(loaded.EffectiveInitialTag() == "MAIN");
		}

		// None mode returns empty initial tag even if lastTag/pinnedTag exist.
		{
			Smash4Persistence::SavedTagSelection noneSel{};
			noneSel.mode = Smash4Persistence::TagSelectionMode::None;
			noneSel.pinnedTag = "MAIN";
			noneSel.lastTag = "SECOND";
			NTMP_CHECK(Smash4Persistence::SaveTagSelection(dirStr, uid, noneSel));
			Smash4Persistence::SavedTagSelection loaded{};
			NTMP_CHECK(Smash4Persistence::LoadTagSelection(dirStr, uid, loaded));
			NTMP_CHECK(loaded.mode == Smash4Persistence::TagSelectionMode::None);
			NTMP_CHECK(loaded.EffectiveInitialTag().empty());
		}

		// 10-UTF-16-unit clamping + ASCII control/BiDi/surrogate/overlong stripping + whitespace trim.
		{
			NTMP_CHECK(Smash4Persistence::UpdateLastTagSelection(dirStr, uid, "AB\x01\x02" "CDEFGHIJKLMNO"));
			Smash4Persistence::SavedTagSelection loaded{};
			NTMP_CHECK(Smash4Persistence::LoadTagSelection(dirStr, uid, loaded));
			NTMP_CHECK(loaded.lastTag == "ABCDEFGHIJ");

			// Reject overlong NUL (C0 80), UTF-16 surrogate (ED A0 80), BiDi override (U+202E),
			// BOM (U+FEFF), 4-byte emoji, and trim leading/trailing spaces (lockstep with TS/libs).
			NTMP_CHECK(Smash4Persistence::UpdateLastTagSelection(
				dirStr, uid, " \xEF\xBB\xBF\xE2\x80\xAE" "FOO" "\xC0\x80\xED\xA0\x80\xF0\x9F\x98\x80" "BAR\x7F "));
			Smash4Persistence::SavedTagSelection cleanLoaded{};
			NTMP_CHECK(Smash4Persistence::LoadTagSelection(dirStr, uid, cleanLoaded));
			NTMP_CHECK(cleanLoaded.lastTag == "FOOBAR");
		}

		// Legacy root <onlineDir>/last-tag.json fallback for empty/local UID (isolated from named UIDs).
		{
			const auto rootFallbackDir = tmpRoot / "root_fallback_case";
			std::filesystem::create_directories(rootFallbackDir, ec);
			std::ofstream ofs(rootFallbackDir / "last-tag.json", std::ios::binary | std::ios::trunc);
			ofs << R"({"tag":"ROOT_LOCAL"})";
			ofs.close();

			Smash4Persistence::SavedTagSelection localSel{};
			NTMP_CHECK(Smash4Persistence::LoadTagSelection(rootFallbackDir.string(), "", localSel));
			NTMP_CHECK(localSel.EffectiveInitialTag() == "ROOT_LOCAL");

			Smash4Persistence::SavedTagSelection otherSel{};
			NTMP_CHECK(!Smash4Persistence::LoadTagSelection(rootFallbackDir.string(), "acct_b", otherSel));

			// Explicit clear on empty UID writes <onlineDir>/local/tag-selection.json and MUST NOT resurrect ROOT_LOCAL.
			NTMP_CHECK(Smash4Persistence::UpdateLastTagSelection(rootFallbackDir.string(), "", ""));
			Smash4Persistence::SavedTagSelection afterClear{};
			NTMP_CHECK(Smash4Persistence::LoadTagSelection(rootFallbackDir.string(), "", afterClear));
			NTMP_CHECK(afterClear.EffectiveInitialTag().empty());
		}

		// Corrupt primary tag-selection.json fails closed cleanly (MUST NOT resurrect stale last-tag.json).
		{
			const auto corruptDir = tmpRoot / "corrupt_case";
			const auto uidDir = corruptDir / "usr_corrupt";
			std::filesystem::create_directories(uidDir, ec);
			{
				std::ofstream leg(uidDir / "last-tag.json", std::ios::binary | std::ios::trunc);
				leg << R"({"tag":"STALE"})";
				std::ofstream bad(uidDir / "tag-selection.json", std::ios::binary | std::ios::trunc);
				bad << "{corrupt";
			}
			Smash4Persistence::SavedTagSelection sel{};
			NTMP_CHECK(!Smash4Persistence::LoadTagSelection(corruptDir.string(), "usr_corrupt", sel));
		}

		// Clearing a persisted tag to "" ("No Name") while logged out (uid == "") MUST NOT be skipped!
		{
			const std::string emptyUid;
			Smash4Persistence::SavedTagSelection seed{};
			seed.mode = Smash4Persistence::TagSelectionMode::Last;
			seed.lastTag = "CLARK";
			NTMP_CHECK(Smash4Persistence::SaveTagSelection(dirStr, emptyUid, seed));

			Smash4Persistence::TagSaveDedupTracker dedup{};
			// Fresh boot: dedup.hasSaved == false, so clearing to "" under uid == "" MUST execute.
			NTMP_CHECK(!dedup.ShouldSkip("", emptyUid));
			dedup.RecordSaved("", emptyUid);
			NTMP_CHECK(Smash4Persistence::UpdateLastTagSelection(dirStr, emptyUid, ""));

			Smash4Persistence::SavedTagSelection reloaded{};
			NTMP_CHECK(Smash4Persistence::LoadTagSelection(dirStr, emptyUid, reloaded));
			NTMP_CHECK(reloaded.lastTag.empty());
			NTMP_CHECK(reloaded.EffectiveInitialTag().empty());

			// Duplicate "" write for same emptyUid IS skipped once recorded; switching uid writes cleanly.
			NTMP_CHECK(dedup.ShouldSkip("", emptyUid));
			NTMP_CHECK(!dedup.ShouldSkip("", uid));
			dedup.Reset();
			NTMP_CHECK(!dedup.ShouldSkip("", emptyUid));
		}

		// Controls dirty signal file creation + rapid atomic overwrite stress (zero .tmp.* leaks).
		{
			const std::string cjkTag = "\xE3\x82\xB9\xE3\x83\x9E\xE3\x83\x96\xE3\x83\xA9";
			for (int r = 0; r < 15; ++r)
			{
				const std::string val = (r % 2 == 0) ? cjkTag : ("TAG_" + std::to_string(r));
				NTMP_CHECK(Smash4Persistence::UpdateLastTagSelection(dirStr, uid, val));
			}
			Smash4Persistence::SavedTagSelection cjkLoaded{};
			NTMP_CHECK(Smash4Persistence::LoadTagSelection(dirStr, uid, cjkLoaded));
			NTMP_CHECK(cjkLoaded.lastTag == cjkTag);

			size_t tmpLeftovers = 0u;
			for (const auto& entry : std::filesystem::directory_iterator(tmpRoot / uid))
			{
				if (entry.path().filename().string().find(".tmp.") != std::string::npos)
					++tmpLeftovers;
			}
			NTMP_CHECK(tmpLeftovers == 0u);

			NTMP_CHECK(Smash4Persistence::TouchControlsDirtySignal(dirStr, uid));
			const auto sigPath = tmpRoot / uid / "controls-dirty.signal";
			NTMP_CHECK(std::filesystem::is_regular_file(sigPath, ec) && !ec);
			NTMP_CHECK(std::filesystem::file_size(sigPath, ec) > 0u && !ec);
		}

		std::filesystem::remove_all(tmpRoot, ec);
	}

	// 7d. SaveData readiness gate, Offline/Training appState+0xDBC[0] boot seed, async account reload,
	//     and live Options > Controls / Names reconciliation (edit, index shift, rename, delete).
	void TestBootReadinessAccountReloadAndSaveDataReconcile()
	{
		using namespace ForGloryOnline::Hygiene;

		// A. Boot SaveData header readiness gate: zeroed sys_buf before FSReadFile MUST NOT pass!
		NTMP_CHECK(!IsSaveDataSystemHeaderValid(0u, 0u));
		NTMP_CHECK(!IsSaveDataSystemHeaderValid(kSystemDataHeaderSizeV304, 0u));
		NTMP_CHECK(!IsSaveDataSystemHeaderValid(0u, kSystemDataFormatVersionV304));
		NTMP_CHECK(IsSaveDataSystemHeaderValid(kSystemDataHeaderSizeV304, kSystemDataFormatVersionV304));

		// B. Offline Smash & Training Mode appState+0xDBC[0] boot seed gate (multi-port safe).
		{
			// Before InitAppStateAll: slot 0 == 0 (not 0x78) -> wait!
			std::array<uint8_t, 8> uninitDbc{};
			NTMP_CHECK(!ShouldSeedOfflineAppDbcSlot0(false, false, false, 5u, uninitDbc));

			// After InitAppStateAll: all 8 slots == 0x78 -> seed slot 0 cleanly!
			std::array<uint8_t, 8> freshDbc{};
			freshDbc.fill(kNoNameTagIdx);
			NTMP_CHECK(ShouldSeedOfflineAppDbcSlot0(false, false, false, 5u, freshDbc));
			// Respect explicit user "No Name" clear, testOverride, and onlineCssSession.
			NTMP_CHECK(!ShouldSeedOfflineAppDbcSlot0(false, false, true, 5u, freshDbc));
			NTMP_CHECK(!ShouldSeedOfflineAppDbcSlot0(false, true, false, 5u, freshDbc));
			NTMP_CHECK(!ShouldSeedOfflineAppDbcSlot0(true, false, false, 5u, freshDbc));
			// Multi-port invariant: NEVER steal a tag already held by Offline P2-P8 (slots 1..7)!
			for (size_t s = 1u; s < 8u; ++s)
			{
				std::array<uint8_t, 8> multiDbc = freshDbc;
				multiDbc[s] = 5u;
				NTMP_CHECK(!ShouldSeedOfflineAppDbcSlot0(false, false, false, 5u, multiDbc));
				// Another non-colliding tag (slot 6) IS still allowed on slot 0 while P2-P8 keep slot 5!
				NTMP_CHECK(ShouldSeedOfflineAppDbcSlot0(false, false, false, 6u, multiDbc));
			}
		}

		// C. Async account UID transition (""/"local" -> logged-in account) vs explicit user CSS pick.
		{
			// Cold boot: empty state, disk has "CLARK" -> SeedNewBootTag.
			NTMP_CHECK(EvaluateAccountTagReloadDecision(false, false, false, kNoNameTagIdx, true, true, true) ==
			           AccountTagReloadAction::SeedNewBootTag);
			// Pre-login "local" seeded "LOCAL" (idx=2); async login loads account's "CLARK" -> SeedNewBootTag!
			NTMP_CHECK(EvaluateAccountTagReloadDecision(false, false, true, 2u, false, true, true) ==
			           AccountTagReloadAction::SeedNewBootTag);
			// Pre-login "local" seeded "LOCAL"; async login account has mode=None / empty -> ClearPreLoginBootSeed!
			NTMP_CHECK(EvaluateAccountTagReloadDecision(false, false, true, 2u, false, true, false) ==
			           AccountTagReloadAction::ClearPreLoginBootSeed);
			// User ALREADY explicitly picked a tag on CSS before async login finished -> KeepCurrent!
			NTMP_CHECK(EvaluateAccountTagReloadDecision(false, true, false, 9u, false, true, true) ==
			           AccountTagReloadAction::KeepCurrent);
			NTMP_CHECK(EvaluateAccountTagReloadDecision(false, true, false, kNoNameTagIdx, true, true, true) ==
			           AccountTagReloadAction::KeepCurrent);
		}

		// D. Live Options > Controls / Names reconciliation (controls edit, CJK/ASCII index shift, rename, delete).
		{
			struct FakeSlot {
				std::string name;
				std::array<uint8_t, 60> kc{};
			};
			std::array<FakeSlot, 120> table{};
			std::array<uint8_t, 60> kcOld{};
			kcOld.fill(0x01u);
			std::array<uint8_t, 60> kcEdited{};
			kcEdited.fill(0x09u);
			std::array<uint8_t, 60> kcStranger{};
			kcStranger.fill(0x07u);

			auto lookupByIdxAndName = [&](uint8_t prefIdx, const std::string& expName, uint8_t& outIdx,
			                              std::array<uint8_t, 60>& outKc, std::string& outName) noexcept -> bool {
				if (prefIdx < kNoNameTagIdx && !table[prefIdx].name.empty() &&
				    (expName.empty() || table[prefIdx].name == expName))
				{
					outIdx = prefIdx;
					outKc = table[prefIdx].kc;
					outName = table[prefIdx].name;
					return true;
				}
				if (!expName.empty())
				{
					for (uint8_t i = 0u; i < kNoNameTagIdx; ++i)
					{
						if (!table[i].name.empty() && table[i].name == expName)
						{
							outIdx = i;
							outKc = table[i].kc;
							outName = table[i].name;
							return true;
						}
					}
				}
				return false;
			};
			auto lookupByIdxOnly = [&](uint8_t idxOnly, uint8_t& outIdx,
			                           std::array<uint8_t, 60>& outKc, std::string& outName) noexcept -> bool {
				return lookupByIdxAndName(idxOnly, std::string{}, outIdx, outKc, outName);
			};

			// D1. Controls edited in Options > Controls: KeyConfig refreshes from live RAM!
			const std::string cjkName = "\xE3\x82\xB9\xE3\x83\x9E\xE3\x83\x96\xE3\x83\xA9";
			table[5] = { cjkName, kcEdited };
			RememberedNameTagState rem{};
			rem.idx = 5u;
			rem.hasKeyConfig = true;
			rem.keyConfig = kcOld;
			rem.nameTag = cjkName;
			bool persistRenamed = false;
			uint8_t updatedDbc0 = kUnchangedAppDbcSlot;
			NTMP_CHECK(ReconcileRememberedTagAfterSaveDataEdit(
				rem, 5u, lookupByIdxAndName, lookupByIdxOnly, persistRenamed, updatedDbc0));
			NTMP_CHECK(rem.idx == 5u && rem.nameTag == cjkName && rem.keyConfig == kcEdited);
			NTMP_CHECK(!persistRenamed);
			NTMP_CHECK(updatedDbc0 == kUnchangedAppDbcSlot);

			// D2. Earlier tag deleted -> CJK tag shifted from index 5 to index 3!
			table[5] = { "OTHER", kcStranger };
			table[3] = { cjkName, kcEdited };
			NTMP_CHECK(ReconcileRememberedTagAfterSaveDataEdit(
				rem, 5u, lookupByIdxAndName, lookupByIdxOnly, persistRenamed, updatedDbc0));
			NTMP_CHECK(rem.idx == 3u && rem.nameTag == cjkName && rem.keyConfig == kcEdited);
			NTMP_CHECK(!persistRenamed);
			NTMP_CHECK(updatedDbc0 == 3u);

			// D3. Active tag renamed in place ("スマブラ" -> "Éclair") while retail kept appState+0xDBC[0] == 3!
			table[3] = { "\xC3\x89" "clair", kcOld };
			NTMP_CHECK(ReconcileRememberedTagAfterSaveDataEdit(
				rem, 3u, lookupByIdxAndName, lookupByIdxOnly, persistRenamed, updatedDbc0));
			NTMP_CHECK(rem.idx == 3u && rem.nameTag == "\xC3\x89" "clair" && rem.keyConfig == kcOld);
			NTMP_CHECK(persistRenamed);
			NTMP_CHECK(updatedDbc0 == kUnchangedAppDbcSlot);

			// D4. Active tag deleted in Options > Names (retail 0x0302141C cleared appState+0xDBC[0] = 0x78)
			//     even when a stranger's tag "BOB" shifted into old slot 3! MUST fall back to "No Name"!
			table[3] = { "BOB", kcStranger };
			NTMP_CHECK(ReconcileRememberedTagAfterSaveDataEdit(
				rem, kNoNameTagIdx, lookupByIdxAndName, lookupByIdxOnly, persistRenamed, updatedDbc0));
			NTMP_CHECK(rem.idx == kNoNameTagIdx && !rem.hasKeyConfig && rem.nameTag.empty());
			NTMP_CHECK(!persistRenamed);
		}
	}

	// 8. Randomized 500-round state-machine property test for OnlinePersistentTagOverlay
	void TestPersistentTagOverlayPropertyRounds()
	{
		using namespace ForGloryOnline::Hygiene;

		uint64_t rng = 0x464C4F5259303332ULL;
		auto nextU32 = [&]() noexcept -> uint32_t {
			rng ^= rng << 13u;
			rng ^= rng >> 7u;
			rng ^= rng << 17u;
			return static_cast<uint32_t>(rng);
		};

		OnlinePersistentTagOverlay ov{};
		std::array<uint8_t, 8> offlineTable{};
		offlineTable.fill(kNoNameTagIdx);
		uint8_t remIdx = kNoNameTagIdx;

		auto assignOfflineRetailUnique = [&](int slot, uint8_t tag) {
			if (tag < kNoNameTagIdx)
			{
				for (int i = 0; i < 8; ++i)
				{
					if (i != slot && offlineTable[static_cast<size_t>(i)] == tag)
						offlineTable[static_cast<size_t>(i)] = kNoNameTagIdx;
				}
			}
			offlineTable[static_cast<size_t>(slot)] = tag;
			ov.OnOfflineSlotTagSelected(slot, tag);
		};

		for (int round = 0; round < 500; ++round)
		{
			// Offline phase: 0..4 random Local Smash 8P tag edits across slots 0..7.
			const int edits = static_cast<int>(nextU32() % 5u);
			bool offlineTouchedSlot0 = false;
			for (int e = 0; e < edits; ++e)
			{
				const int slot = static_cast<int>(nextU32() % 8u);
				const uint8_t tag = ((nextU32() % 6u) == 0u)
					? kNoNameTagIdx
					: static_cast<uint8_t>(nextU32() % 40u);
				assignOfflineRetailUnique(slot, tag);
				if (slot == 0)
					offlineTouchedSlot0 = true;
			}

			const std::array<uint8_t, 8> preOnlineSnapshot = offlineTable;
			const uint8_t expectedOnlineStart = offlineTouchedSlot0
				? preOnlineSnapshot[0]
				: ((remIdx < kNoNameTagIdx) ? remIdx : preOnlineSnapshot[0]);

			(void)ov.SnapshotOnOnlineEnter(preOnlineSnapshot, remIdx, false);
			NTMP_CHECK(remIdx == expectedOnlineStart);

			// Online phase: optional explicit tag switch (including Room Guest slot 1..3).
			uint8_t expectedSlot0AfterExit = preOnlineSnapshot[0];
			if ((nextU32() % 2u) == 0u)
			{
				const uint8_t onlinePick = ((nextU32() % 5u) == 0u)
					? kNoNameTagIdx
					: static_cast<uint8_t>(nextU32() % 40u);
				ov.OnOnlineLocalTagChanged(onlinePick);
				remIdx = onlinePick;
				expectedSlot0AfterExit = onlinePick;
			}
			else if (remIdx < kNoNameTagIdx)
			{
				expectedSlot0AfterExit = remIdx;
			}

			std::array<uint8_t, 8> restored{};
			NTMP_CHECK(ov.BuildOfflineRestoreTable(remIdx, remIdx < kNoNameTagIdx, restored));
			NTMP_CHECK(restored[0] == expectedSlot0AfterExit);

			// Invariant 1: Every Local Smash P2-P8 tag NOT equal to slot 0's final tag is 100% invariant.
			for (int s = 1; s < 8; ++s)
			{
				const uint8_t before = preOnlineSnapshot[static_cast<size_t>(s)];
				if (expectedSlot0AfterExit < kNoNameTagIdx && before == expectedSlot0AfterExit)
					NTMP_CHECK(restored[static_cast<size_t>(s)] == kNoNameTagIdx);
				else
					NTMP_CHECK(restored[static_cast<size_t>(s)] == before);
			}

			// Invariant 2: Retail global uniqueness across all 8 restored slots.
			for (int a = 0; a < 8; ++a)
			{
				const uint8_t ta = restored[static_cast<size_t>(a)];
				if (ta >= kNoNameTagIdx)
					continue;
				for (int b = a + 1; b < 8; ++b)
					NTMP_CHECK(restored[static_cast<size_t>(b)] != ta);
			}

			offlineTable = restored;
		}
	}

	void TestReplayAndSpectateTagPersistenceIsolation()
	{
		using ForGloryOnline::Hygiene::ShouldAllowLocalTagPersistenceMutation;
		NTMP_CHECK(ShouldAllowLocalTagPersistenceMutation(false, false, false, false, false));
		NTMP_CHECK(!ShouldAllowLocalTagPersistenceMutation(true, false, false, false, false));
		NTMP_CHECK(!ShouldAllowLocalTagPersistenceMutation(false, true, false, false, false));
		NTMP_CHECK(!ShouldAllowLocalTagPersistenceMutation(false, false, true, false, false));
		NTMP_CHECK(!ShouldAllowLocalTagPersistenceMutation(false, false, false, true, false));
		NTMP_CHECK(!ShouldAllowLocalTagPersistenceMutation(false, false, false, false, true));
	}

	// 9. Bug #343 regression suite:
	//    (A) Cold Boot-to-Online default UiPadManager padSlot == 0 must NEVER poison explicitlyChosen = true
	//        (preserving ResolveInitialLocalPadSource for WUP-028 GC Ports 1..8 and mapped KPAD 0..6, while
	//        still honoring explicit human VPAD 0 presses).
	//    (B) Post-RestoreBaseSnapshot reconciliation must rebind live CSS cursor[0..3] whenever host epoch
	//        is invalidated (kUnappliedCssCursorEpoch) OR live guest cursor->+0x38 disagrees with wantPadSlot
	//        even when livePadEpoch == appliedCssCursorEpoch == 1 (including Ranked Blind Pick / G2+ locked CSS),
	//        while preserving RSO-INV-5 / G8.5 1v1 CSS pad-slot safety.
	void TestBug343BootToOnlineAndBaseSnapshotCursorReconcile()
	{
		using namespace Smash4Online;

		// (A1) Cold Boot-to-Online default padSlot == 0 with unchosen binding MUST be rejected.
		{
			const LocalOnlinePadBinding coldDefault{};
			NTMP_CHECK(!coldDefault.explicitlyChosen);
			LocalOnlinePadBinding dec{};
			NTMP_CHECK(!ShouldAdoptRetailUiPadSlot(0, coldDefault, dec));

			// Because explicitlyChosen remains false, ResolveInitialLocalPadSource selects KPAD 0..6
			// (e.g. DirectInput MAGIC-NS mapped as Wii U Pro Controller with zero VPAD0 configured)
			// BEFORE CursorManager::Init & BaseSnapshot capture.
			for (uint32_t ch = 0u; ch < 7u; ++ch)
			{
				const auto sel = ResolveInitialLocalPadSource(
					coldDefault.explicitlyChosen, coldDefault.source, coldDefault.gcPort,
					/*hasPhysicalGc=*/false, 0u, /*hasConfiguredVpad0=*/false, /*hasConfiguredKpad=*/true,
					coldDefault.kpadChannel, ch);
				NTMP_CHECK(sel.source == LocalPadSource::Kpad);
				NTMP_CHECK(sel.kpadChannel == ch);
				LocalOnlinePadBinding seeded{ sel.source, 0u, static_cast<uint8_t>(sel.kpadChannel), 0u, false };
				NTMP_CHECK(ResolveRetailPadSlot(seeded) == static_cast<int8_t>(2 + ch));
				// Subsequent SyncActiveLocalPadFromRetailUiPadManager with default padSlot 0 still rejects!
				NTMP_CHECK(!ShouldAdoptRetailUiPadSlot(0, seeded, dec));
			}

			// Connected WUP-028 GC Adapter Ports 1..8 (even when VPAD0 IS configured!) stay selected.
			for (uint32_t gp = 0u; gp < 8u; ++gp)
			{
				const auto sel = ResolveInitialLocalPadSource(
					coldDefault.explicitlyChosen, coldDefault.source, coldDefault.gcPort,
					/*hasPhysicalGc=*/true, gp, /*hasConfiguredVpad0=*/true, /*hasConfiguredKpad=*/true,
					0u, 0u);
				NTMP_CHECK(sel.source == LocalPadSource::GameCube);
				NTMP_CHECK(sel.gcPort == gp);
				LocalOnlinePadBinding seeded{ sel.source, static_cast<uint8_t>(sel.gcPort), 0u, 0u, false };
				NTMP_CHECK(ResolveRetailPadSlot(seeded) == static_cast<int8_t>(9 + gp));
				NTMP_CHECK(!ShouldAdoptRetailUiPadSlot(0, seeded, dec));
			}

			// Explicit human VPAD 0 press (already marked explicitlyChosen=true by FilterVpadInput)
			// stays honored!
			const LocalOnlinePadBinding explicitVpad0{ LocalPadSource::Vpad, 0u, 0u, 0u, true };
			NTMP_CHECK(ShouldAdoptRetailUiPadSlot(0, explicitVpad0, dec));
			NTMP_CHECK(dec == explicitVpad0);

			// Explicit human VPAD ch 1 must not be overwritten by default VPAD 0.
			const LocalOnlinePadBinding explicitVpad1{ LocalPadSource::Vpad, 0u, 0u, 1u, true };
			NTMP_CHECK(!ShouldAdoptRetailUiPadSlot(0, explicitVpad1, dec));

			// Explicit human KPAD 0..6 and GC 0..7 must never be overwritten by retail default padSlot 0.
			for (uint8_t ch = 0u; ch < 7u; ++ch)
			{
				const LocalOnlinePadBinding explicitKp{ LocalPadSource::Kpad, 0u, ch, 0u, true };
				NTMP_CHECK(!ShouldAdoptRetailUiPadSlot(0, explicitKp, dec));
			}
			for (uint8_t gp = 0u; gp < 8u; ++gp)
			{
				const LocalOnlinePadBinding explicitGc{ LocalPadSource::GameCube, gp, 0u, 0u, true };
				NTMP_CHECK(!ShouldAdoptRetailUiPadSlot(0, explicitGc, dec));
			}

			// Real non-zero retail UiPadManager slots (KPAD 2..8, GC 9..16) adopt cleanly with explicitlyChosen=true.
			for (int32_t slot = 2; slot <= 16; ++slot)
			{
				NTMP_CHECK(ShouldAdoptRetailUiPadSlot(slot, coldDefault, dec));
				NTMP_CHECK(dec.explicitlyChosen);
				NTMP_CHECK(ResolveRetailPadSlot(dec) == slot);
			}

			// Dummy/3DS/invalid retail slots are rejected.
			for (int32_t bad : { -1, 1, 17, 25, 26 })
				NTMP_CHECK(!ShouldAdoptRetailUiPadSlot(bad, explicitVpad0, dec));
		}

		// (B1) Post-RestoreBaseSnapshot reconciliation across 1v1 (slot 0) and Room (slots 0..3):
		//      Rebinds even when livePadEpoch == appliedCssCursorEpoch == 1 if guest cursor->+0x38
		//      was rewound to 0 while host binding wants KPAD (2..8) or WUP-028 GC (9..16).
		{
			for (int localSlot = 0; localSlot < 4; ++localSlot)
			{
				for (int32_t wantPad : { 2, 3, 8, 9, 10, 12, 13, 16 })
				{
					// Exact #343 deadlock condition: host epoch == applied epoch == 1, guest RAM rewound to 0.
					NTMP_CHECK(ShouldRebindLiveOnlineCssCursor(
						localSlot, /*cursorActive=*/true, /*guestCursorPadSlot=*/0, wantPad,
						/*livePadEpoch=*/1u, /*appliedCssCursorEpoch=*/1u));

					// Invalidated applied epoch after RestoreBaseSnapshot or fresh CSS entry.
					NTMP_CHECK(ShouldRebindLiveOnlineCssCursor(
						localSlot, /*cursorActive=*/true, wantPad, wantPad,
						/*livePadEpoch=*/1u, kUnappliedCssCursorEpoch));

					// Steady-state after verified rebind: exact 2-word match -> false (zero guest calls).
					NTMP_CHECK(!ShouldRebindLiveOnlineCssCursor(
						localSlot, /*cursorActive=*/true, wantPad, wantPad,
						/*livePadEpoch=*/1u, /*appliedCssCursorEpoch=*/1u));

					// Live controller switch on CSS bumps bindingEpoch (1 -> 2) -> rebinds immediately.
					NTMP_CHECK(ShouldRebindLiveOnlineCssCursor(
						localSlot, /*cursorActive=*/true, wantPad, wantPad,
						/*livePadEpoch=*/2u, /*appliedCssCursorEpoch=*/1u));

					// Inactive cursor (pre-CursorManager::Init or Room sit-out) -> must wait (false).
					NTMP_CHECK(!ShouldRebindLiveOnlineCssCursor(
						localSlot, /*cursorActive=*/false, 0, wantPad,
						/*livePadEpoch=*/1u, kUnappliedCssCursorEpoch));
				}
			}

			// Out-of-range localSlot (-1 awaiting RoomReply, 4) or invalid wantPadSlot -> false.
			NTMP_CHECK(!ShouldRebindLiveOnlineCssCursor(-1, true, 0, 2, 1u, kUnappliedCssCursorEpoch));
			NTMP_CHECK(!ShouldRebindLiveOnlineCssCursor(4, true, 0, 2, 1u, kUnappliedCssCursorEpoch));
			NTMP_CHECK(!ShouldRebindLiveOnlineCssCursor(0, true, 0, -1, 1u, kUnappliedCssCursorEpoch));
			NTMP_CHECK(!ShouldRebindLiveOnlineCssCursor(0, true, 0, 26, 1u, kUnappliedCssCursorEpoch));
		}

		// (B2) End-to-end #343 Ranked Blind Pick & Unranked Waiting Room Cancel state-machine replay:
		//      Even if BaseSnapshot was captured with guest cursor[0]->+0x38 == 0 (e.g. dual VPAD+Pro
		//      user who switched to Pro/GC after BaseSnapshot), RestoreBaseSnapshot invalidates
		//      appliedCssCursorEpoch, exitPracticeToCss writes post-Init Human pad slots (preserving
		//      RSO-INV-5 / G8.5), and HookCssUpdate reconciles cursor[0] immediately even when lockedNow=true.
		{
			const std::array<LocalOnlinePadBinding, 3> targets = {
				LocalOnlinePadBinding{ LocalPadSource::Kpad, 0u, 0u, 0u, true },
				LocalOnlinePadBinding{ LocalPadSource::GameCube, 0u, 0u, 0u, true },
				LocalOnlinePadBinding{ LocalPadSource::GameCube, 5u, 0u, 0u, true },
			};
			for (const auto& activePad : targets)
			{
				const int32_t wantPad = static_cast<int32_t>(ResolveRetailPadSlot(activePad));
				uint64_t bindingEpoch = 1u;
				uint64_t appliedEpoch = 1u;
				int32_t guestCursorPad = wantPad;
				int32_t baseSnapshotCursorPad = 0; // VPAD 0 frozen in BaseSnapshot

				// Practice Waiting Room -> Match Found (Ranked Blind Pick) or CancelMatchmaking -> RestoreBaseSnapshot:
				guestCursorPad = baseSnapshotCursorPad;
				appliedEpoch = kUnappliedCssCursorEpoch;

				// exitPracticeToCss post-Init Human slot0 table sync (RSO-INV-5: Human kind==2 -> bound; Empty -> 0xFF).
				const auto humanSlots = BuildOnlineCssEntryPadSlots(
					0, /*slotAlreadyHuman=*/true, activePad.source, activePad.gcPort, activePad.kpadChannel);
				NTMP_CHECK(humanSlots[0] == static_cast<uint8_t>(wantPad));
				for (size_t s = 1u; s < 8u; ++s)
					NTMP_CHECK(humanSlots[s] == 0xFFu);

				const auto emptySlots = BuildOnlineCssEntryPadSlots(
					0, /*slotAlreadyHuman=*/false, activePad.source, activePad.gcPort, activePad.kpadChannel);
				for (uint8_t v : emptySlots)
					NTMP_CHECK(v == 0xFFu);

				// First CSS frame back (even with lockedNow==true in Ranked Blind Pick / G2+ wait):
				NTMP_CHECK(ShouldRebindLiveOnlineCssCursor(0, true, guestCursorPad, wantPad, bindingEpoch, appliedEpoch));
				guestCursorPad = wantPad;
				appliedEpoch = bindingEpoch;

				// Subsequent steady-state CSS frames: zero guest calls.
				NTMP_CHECK(!ShouldRebindLiveOnlineCssCursor(0, true, guestCursorPad, wantPad, bindingEpoch, appliedEpoch));
			}
		}
	}
} // namespace

int main()
{
	TestLocalOnlinePadBindingAndRetailPadSlots();
	TestInitialPadAndAutoJoinParity();
	TestKpadAndVpadOnlineRoutingAndStageStrikeLock();
	TestMultiPortDriftAndBumpResistance();
	TestOfflineInputDelayEightGcSevenKpad();
	TestNonDestructivePerSlotTagPersistence();
	TestCrossBootTagPersistenceAndBootLookup();
	TestBootReadinessAccountReloadAndSaveDataReconcile();
	TestPersistentTagOverlayPropertyRounds();
	TestReplayAndSpectateTagPersistenceIsolation();
	TestBug343BootToOnlineAndBaseSnapshotCursorReconcile();

	if (g_failures != 0)
	{
		std::cerr << "[CemuNativeTagMultiportTest] FAILED with " << g_failures << " error(s)\n";
		return 1;
	}
	std::cout << "[CemuNativeTagMultiportTest] ALL CHECKS PASSED\n";
	return 0;
}
