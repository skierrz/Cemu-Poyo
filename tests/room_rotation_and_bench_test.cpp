// Unit & integration tests for Phase B 8-Player Room Rotation (WinnerStays, LoserStays,
// RoundRobin, Manual) and Smash 4 8P Room CSS Bench Strip geometry, status lines, and codecs.

#include "TestEnv.h"
#include "Cafe/Online/BrawlOnlineCoreAdapter.h"
#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/Smash4/Smash4Online.h"
#include "smash4_online/room_rotation.h"
#include "wiiunet/udp_socket.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#define CHECK(expr)                                                                         \
	do                                                                                      \
	{                                                                                       \
		if (!(expr))                                                                        \
		{                                                                                   \
			std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);            \
			std::exit(1);                                                                   \
		}                                                                                   \
	} while (0)

namespace
{
	BrawlOnlineCore::RoomSnapshot MakeSixPlayerKothRoom()
	{
		BrawlOnlineCore::RoomSnapshot rm{};
		rm.inRoom = true;
		rm.code = "K7TH8B";
		rm.maxPlayers = 8u;
		rm.hostSlot = 0;
		rm.localSlot = 2;
		rm.rotationPolicy = 1u; // WinnerStays
		rm.activeSeatCap = 2u;
		rm.maxWinStreak = 3u;
		rm.winStreakSlot = 0u;
		rm.winStreakCount = 2u;
		rm.benchQueueSlots = { 2u, 3u, 4u, 5u };
		rm.slots.resize(8u);
		for (int s = 0; s < 7; ++s)
		{
			auto& sl = rm.slots[static_cast<size_t>(s)];
			sl.open = true;
			sl.occupied = true;
			sl.host = (s == 0);
			sl.sittingOut = (s >= 2);
			sl.watching = (s == 2);
			sl.name = "Player" + std::to_string(s + 1);
		}
		// Slot 6 is voluntarily sitting out (not in benchQueueSlots).
		rm.slots[6].sittingOut = true;
		rm.slots[6].watching = false;
		return rm;
	}

	void TestBenchEntriesAndStatusLines()
	{
		// 1. Plain 4P Manual room -> zero bench entries, bench strip completely hidden.
		BrawlOnlineCore::RoomSnapshot manual4p{};
		manual4p.inRoom = true;
		manual4p.maxPlayers = 4u;
		manual4p.localSlot = 0;
		manual4p.rotationPolicy = 0u;
		manual4p.activeSeatCap = 4u;
		manual4p.slots.resize(4u);
		for (int s = 0; s < 4; ++s)
		{
			manual4p.slots[static_cast<size_t>(s)].open = true;
			manual4p.slots[static_cast<size_t>(s)].occupied = true;
			manual4p.slots[static_cast<size_t>(s)].name = "Manual" + std::to_string(s + 1);
		}
		const auto manualBench = Smash4Online::BuildRoomBenchEntries(manual4p);
		CHECK(manualBench.empty());
		const auto hiddenLay = Smash4Online::ComputeRoomBenchStripLayout(
			true, true, true, false, false,
			manual4p.rotationPolicy, manualBench.size(),
			Smash4Online::CssChromePlacementMode::NativeBtn08,
			0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f);
		CHECK(!hiddenLay.visible);

		// 2. 7-player WinnerStays room (2 active, 4 queued, 1 voluntary sit-out).
		auto koth = MakeSixPlayerKothRoom();
		const auto entries = Smash4Online::BuildRoomBenchEntries(koth);
		CHECK(entries.size() == 5u);
		CHECK(entries[0].slot == 2u && entries[0].isUpNext && entries[0].queuePosition == 1u && entries[0].watching && entries[0].isLocal);
		CHECK(entries[1].slot == 3u && !entries[1].isUpNext && entries[1].queuePosition == 2u);
		CHECK(entries[2].slot == 4u && entries[2].queuePosition == 3u);
		CHECK(entries[3].slot == 5u && entries[3].queuePosition == 4u);
		CHECK(entries[4].slot == 6u && entries[4].queuePosition == 0u && entries[4].voluntarySitOut);

		// Status lines for watching, Up Next, Queue #3, and voluntary sit-out.
		CHECK(Smash4Online::BuildRoomCssStatusLine(koth, false, false) == "Watching match - Press B to return");
		koth.slots[2].watching = false;
		CHECK(Smash4Online::BuildRoomCssStatusLine(koth, false, false) == "Up next - waiting for current match");
		koth.localSlot = 4;
		CHECK(Smash4Online::BuildRoomCssStatusLine(koth, false, false) == "In queue (#3) - waiting for your turn");
		koth.localSlot = 6;
		CHECK(Smash4Online::BuildRoomCssStatusLine(koth, false, false) == "Sitting out - Press START to join queue");

		// Manual sitting out keeps original plain prompt.
		manual4p.slots[0].sittingOut = true;
		CHECK(Smash4Online::BuildRoomCssStatusLine(manual4p, false, false) == "Sitting out - Press START to play");
	}

	void TestBenchStripGeometrySafeZonesAndLiveHide()
	{
		// Standard 1080p Vanilla CSS: full-width flush-bottom 40px ticker bar (x=0..1920, y=1040..1080),
		// strictly below all 4 native card corner icons with zero bottom bleed or overhang.
		const auto lay1080 = Smash4Online::ComputeRoomBenchStripLayout(
			true, true, true, false, false,
			1u, 6u,
			Smash4Online::CssChromePlacementMode::NativeBtn08,
			0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f);
		CHECK(lay1080.visible);
		CHECK(!lay1080.liftedAboveBottomTicker);
		CHECK(lay1080.barX0 == 0.0f && lay1080.barX1 == 1920.0f);
		CHECK(lay1080.barY0 == 1040.0f && lay1080.barY1 == 1080.0f);
		CHECK(lay1080.maxVisibleChips + lay1080.overflowCount == 6u);

		// Manual room with active RoomWatch offer still displays the unified bottom ticker bar.
		const auto layOfferOnly = Smash4Online::ComputeRoomBenchStripLayout(
			true, true, true, false, false,
			0u, 0u,
			Smash4Online::CssChromePlacementMode::NativeBtn08,
			0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f,
			/*showRoomWatchOffer=*/true);
		CHECK(layOfferOnly.visible);
		CHECK(layOfferOnly.barX0 == 0.0f && layOfferOnly.barX1 == 1920.0f);
		CHECK(layOfferOnly.barY0 == 1040.0f && layOfferOnly.barY1 == 1080.0f);

		// BottomTickerFallback (custom mod CSS ticker occupies 0.950..1.000): strip lifts cleanly above 0.946.
		const auto layTicker = Smash4Online::ComputeRoomBenchStripLayout(
			true, true, true, false, false,
			3u, 4u,
			Smash4Online::CssChromePlacementMode::BottomTickerFallback,
			0.0f, 0.0f, 1280.0f, 720.0f, 1.0f);
		CHECK(layTicker.visible);
		CHECK(layTicker.liftedAboveBottomTicker);
		CHECK(layTicker.barY1 <= 720.0f * 0.9465f);
		CHECK(layTicker.barY0 > 720.0f * 0.86f);

		// Live match, RoomWatch, modal/chat open, or non-Room CSS MUST hide bench strip completely.
		CHECK(!Smash4Online::ComputeRoomBenchStripLayout(
			true, true, true, true, false, 1u, 4u,
			Smash4Online::CssChromePlacementMode::NativeBtn08,
			0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f, true).visible);
		CHECK(!Smash4Online::ComputeRoomBenchStripLayout(
			true, true, true, false, true, 1u, 4u,
			Smash4Online::CssChromePlacementMode::NativeBtn08,
			0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f, true).visible);
		CHECK(!Smash4Online::ComputeRoomBenchStripLayout(
			false, true, true, false, false, 1u, 4u,
			Smash4Online::CssChromePlacementMode::NativeBtn08,
			0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f, true).visible);
	}

	void TestOutcomeResolutionAndWireCodecs()
	{
		std::array<Smash4Online::PlayerSetup, 8> players{};
		for (int s = 0; s < 4; ++s)
		{
			players[static_cast<size_t>(s)].active = true;
			players[static_cast<size_t>(s)].teamId = (s < 2) ? 0u : 1u;
		}

		// 1. 4P FFA normal finish preserves placement rank ordering.
		const auto ffa = Smash4Online::ResolveRoomRotationMatchOutcome(
			false, players, 2u, 0xFFu, true, false, false, 0u, { 3u, 1u, 0u, 2u });
		CHECK(ffa.outcomeKind == static_cast<uint8_t>(smash4_online::RoomMatchOutcomeKind::kNormal));
		CHECK(ffa.winnerMask == 0x04u);
		CHECK(ffa.winnerTeam == 0xFFu);
		CHECK(ffa.placements[2] == 0u && ffa.placements[1] == 1u && ffa.placements[3] == 2u && ffa.placements[0] == 3u);

		// 2. 2v2 Team Battle finish marks both winners on Team 1.
		const auto teams = Smash4Online::ResolveRoomRotationMatchOutcome(
			true, players, 3u, 1u, true, false, false, 0u, { 1u, 1u, 0u, 0u });
		CHECK(teams.outcomeKind == static_cast<uint8_t>(smash4_online::RoomMatchOutcomeKind::kNormal));
		CHECK(teams.winnerTeam == 1u);
		CHECK(teams.winnerMask == 0x0Cu);
		CHECK(teams.placements[0] == 1u && teams.placements[1] == 1u && teams.placements[2] == 0u && teams.placements[3] == 0u);

		// 3. Draw/Tie produces Normal with zero winnerMask.
		const auto draw = Smash4Online::ResolveRoomRotationMatchOutcome(
			false, players, 0xFFu, 0xFFu, false, false, false, 0u, { 0u, 0u, 0u, 0u });
		CHECK(draw.outcomeKind == static_cast<uint8_t>(smash4_online::RoomMatchOutcomeKind::kNormal));
		CHECK(draw.winnerMask == 0u);

		// 4. No Contest / LRAS / Desync abort produces kNoContestOrAbort.
		const auto nc = Smash4Online::ResolveRoomRotationMatchOutcome(
			false, players, 0xFFu, 0xFFu, false, true, false, 0u, { 0xFFu, 0xFFu, 0xFFu, 0xFFu });
		CHECK(nc.outcomeKind == static_cast<uint8_t>(smash4_online::RoomMatchOutcomeKind::kNoContestOrAbort));
		CHECK(nc.winnerMask == 0u && nc.forfeiterMask == 0u);

		// 5. Disconnect forfeit (slot 1 dropped in 1v1).
		players[2].active = false;
		players[3].active = false;
		const auto disc = Smash4Online::ResolveRoomRotationMatchOutcome(
			false, players, 0xFFu, 0xFFu, false, false, true, 0x02u, { 0xFFu, 0xFFu, 0xFFu, 0xFFu });
		CHECK(disc.outcomeKind == static_cast<uint8_t>(smash4_online::RoomMatchOutcomeKind::kDisconnectForfeit));
		CHECK(disc.forfeiterMask == 0x02u && disc.winnerMask == 0x01u);

		// 6. CoreBackend DecodeRoomRoster accepts BOTH legacy 0B-trailer (0.3.30/0.3.31)
		//    and Phase B 16B RoomRosterRotationExt trailer seamlessly!
		using namespace ForGloryOnline::CoreBackend::Detail;
		RoomRosterPacket legacyPkt{};
		legacyPkt.roomCode = "K7TH8B";
		legacyPkt.hostSlot = 0u;
		legacyPkt.rosterSeq = 11u;
		legacyPkt.members.resize(2u);
		legacyPkt.members[0].slot = 0u;
		legacyPkt.members[0].flags = kMmRosterFlagOccupied | kMmRosterFlagIsHost;
		legacyPkt.members[0].fighterId = 10u;
		legacyPkt.members[0].displayName = "HostOne";
		legacyPkt.members[1].slot = 1u;
		legacyPkt.members[1].flags = kMmRosterFlagOccupied;
		legacyPkt.members[1].fighterId = 14u;
		legacyPkt.members[1].displayName = "GuestTwo";

		std::vector<uint8_t> legacyWire;
		CHECK(EncodeRoomRoster(legacyPkt, legacyWire));
		RoomRosterPacket decLegacy{};
		CHECK(DecodeRoomRoster(legacyWire.data(), legacyWire.size(), decLegacy));
		CHECK(!decLegacy.hasRotationExt);
		CHECK(decLegacy.members.size() == 2u);

		RoomRosterPacket extPkt = legacyPkt;
		extPkt.rosterSeq = 12u;
		extPkt.hasRotationExt = true;
		extPkt.rotationExt.rotation_policy = smash4_online::RoomRotationMode::kWinnerStays;
		extPkt.rotationExt.active_seat_cap = 2u;
		extPkt.rotationExt.max_win_streak = 3u;
		extPkt.rotationExt.queue_len = 2u;
		extPkt.rotationExt.win_streak_slot = 0u;
		extPkt.rotationExt.win_streak_count = 2u;
		extPkt.rotationExt.queue_order[0] = 2u;
		extPkt.rotationExt.queue_order[1] = 3u;

		std::vector<uint8_t> extWire;
		CHECK(EncodeRoomRoster(extPkt, extWire));
		CHECK(extWire.size() == legacyWire.size() + smash4_online::kRoomRosterRotationExtBytes);
		RoomRosterPacket decExt{};
		CHECK(DecodeRoomRoster(extWire.data(), extWire.size(), decExt));
		CHECK(decExt.hasRotationExt);
		CHECK(decExt.rotationExt.rotation_policy == smash4_online::RoomRotationMode::kWinnerStays);
		CHECK(decExt.rotationExt.active_seat_cap == 2u);
		CHECK(decExt.rotationExt.max_win_streak == 3u);
		CHECK(decExt.rotationExt.queue_len == 2u);
		CHECK(decExt.rotationExt.queue_order[0] == 2u && decExt.rotationExt.queue_order[1] == 3u);
	}

	void TestBenchedHostPanelClickNoAlias()
	{
		// Finding #3 regression: benched host at localSlot=5 clicking Panel 0 (rslot=0) must NEVER
		// alias localSlot to 0 (which would hijack Host force-sit-out/kick on P1 into local toggle).
		auto rm = MakeSixPlayerKothRoom();
		rm.hostSlot = 5;
		rm.localSlot = 5;
		rm.isHost = true;
		const int localSlot = Smash4Online::ResolveRoomPanelClickLocalSlot(rm);
		CHECK(localSlot == 5);
		CHECK(localSlot != 0);
		// Bench guest at localSlot=4 also does not alias to panel 0.
		rm.localSlot = 4;
		rm.isHost = false;
		const int guestLocalSlot = Smash4Online::ResolveRoomPanelClickLocalSlot(rm);
		CHECK(guestLocalSlot == 4);
		CHECK(!(guestLocalSlot >= 0 && guestLocalSlot < 4));
	}

	void TestCoreBackendLoopbackBenchedHostRetryAndLegacyDowngrade()
	{
		using namespace ForGloryOnline::CoreBackend::Detail;
		wiiunet::udp::ensure_wsa();

		const auto tmpDir = std::filesystem::temp_directory_path() / "4glory_rot_loopback_test";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);

		wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		CHECK(mockMm != wiiunet::udp::kBadSock);
		wiiunet::udp::set_nonblocking(mockMm);
		sockaddr_in bindAddr{};
		bindAddr.sin_family = AF_INET;
		bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		bindAddr.sin_port = 0;
		CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == 0);
		sockaddr_in bound{};
		wiiunet::udp::SockLen blen = sizeof(bound);
		CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&bound), &blen) == 0);
		const uint16_t mmPort = ntohs(bound.sin_port);
		CHECK(mmPort != 0u);

		sockaddr_in clientAddr{};
		bool haveClientAddr = false;
		uint64_t clientId = 0ull;
		std::string roomCode;
		int rotCfgCount = 0;
		int outcomeCount = 0;

		auto pumpMockMm = [&](int polls, int sleepMs) {
			std::array<uint8_t, 2048> buf{};
			for (int i = 0; i < polls; ++i)
			{
				(void)ForGloryOnline::CoreBackend::GetRoomSnapshot();
				for (;;)
				{
					sockaddr_in from{};
					wiiunet::udp::SockLen flen = sizeof(from);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()),
						static_cast<int>(buf.size()), 0, reinterpret_cast<sockaddr*>(&from), &flen);
					if (n <= 0)
						break;
					smash4_online::MmPacket pkt{};
					if (smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), pkt))
					{
						if (pkt.type == smash4_online::MmMsgType::kRoomCreate ||
						    pkt.type == smash4_online::MmMsgType::kRoomJoin)
						{
							clientAddr = from;
							haveClientAddr = true;
							clientId = pkt.client_id;
							if (!pkt.room_code.empty())
								roomCode = pkt.room_code;
						}
					}
					else if (n >= 12)
					{
						const uint8_t mtype = buf[5];
						if (mtype == smash4_online::kMmMsgRoomRotationConfig)
						{
							smash4_online::RoomRotationConfigWire cfg{};
							if (smash4_online::decode_room_rotation_config_wire(buf.data(), static_cast<size_t>(n), cfg))
								++rotCfgCount;
						}
						else if (mtype == smash4_online::kMmMsgRoomMatchOutcome)
						{
							smash4_online::RoomMatchOutcomeWire out{};
							if (smash4_online::decode_room_match_outcome_wire(buf.data(), static_cast<size_t>(n), out))
								++outcomeCount;
						}
					}
				}
				if (sleepMs > 0)
					std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
			}
		};

		auto sendRoomReply = [&](uint8_t localSlot, uint8_t curP, uint8_t maxP) {
			CHECK(haveClientAddr);
			smash4_online::MmPacket rep{};
			rep.type = smash4_online::MmMsgType::kRoomReply;
			rep.status = smash4_online::MatchmakingError::kOk;
			rep.client_id = clientId;
			rep.room_code = roomCode;
			rep.local_slot = localSlot;
			rep.current_players = curP;
			rep.max_players = maxP;
			std::vector<uint8_t> wire;
			CHECK(smash4_online::encode_mm_packet(rep, wire));
			::sendto(mockMm, reinterpret_cast<const char*>(wire.data()),
				static_cast<int>(wire.size()), 0, reinterpret_cast<const sockaddr*>(&clientAddr), sizeof(clientAddr));
		};

		auto sendRoster = [&](uint32_t seq, uint8_t hostSlot, bool withExt, smash4_online::RoomRotationMode pol) {
			CHECK(haveClientAddr);
			RoomRosterPacket rp{};
			rp.roomCode = roomCode;
			rp.hostSlot = hostSlot;
			rp.rosterSeq = seq;
			rp.members.resize(6u);
			for (uint8_t s = 0u; s < 6u; ++s)
			{
				rp.members[s].slot = s;
				rp.members[s].flags = kMmRosterFlagOccupied |
					(s == hostSlot ? kMmRosterFlagIsHost : 0u) |
					(s >= 2u ? kMmRosterFlagSittingOut : 0u);
				rp.members[s].displayName = "P" + std::to_string(s + 1u);
			}
			rp.hasRotationExt = withExt;
			if (withExt)
			{
				rp.rotationExt.rotation_policy = pol;
				rp.rotationExt.active_seat_cap = 2u;
				rp.rotationExt.max_win_streak = 2u;
				rp.rotationExt.queue_len = 4u;
				rp.rotationExt.queue_order[0] = 2u;
				rp.rotationExt.queue_order[1] = 3u;
				rp.rotationExt.queue_order[2] = 4u;
				rp.rotationExt.queue_order[3] = 5u;
			}
			std::vector<uint8_t> wire;
			CHECK(EncodeRoomRoster(rp, wire));
			::sendto(mockMm, reinterpret_cast<const char*>(wire.data()),
				static_cast<int>(wire.size()), 0, reinterpret_cast<const sockaddr*>(&clientAddr), sizeof(clientAddr));
		};

		TestEnv::Set("FORGLORY_DISABLE_CHAT", "1");
		std::array<uint8_t, 32> testManifest{};
		testManifest.fill(0x42u);
		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::SetActiveManifestSha256(testManifest);
		ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", mmPort, "", {});

		// 1. Finding #4: Legacy 0.3.30/0.3.31 server ignores 0x29 and sends post-probe RoomRoster
		//    without RoomRosterRotationExt -> client cleanly downgrades rotationPolicy back to Manual (0)!
		CHECK(ForGloryOnline::CoreBackend::RoomCreate(false, false));
		pumpMockMm(20, 5);
		CHECK(haveClientAddr && !roomCode.empty());
		sendRoomReply(0u, 6u, 8u);
		pumpMockMm(10, 5);
		CHECK(ForGloryOnline::CoreBackend::RoomSetRotation(1u, 2u, 2u));
		pumpMockMm(10, 5);
		CHECK(rotCfgCount >= 1);
		CHECK(ForGloryOnline::CoreBackend::GetRoomSnapshot().rotationPolicy == 1u);
		// Legacy server emits post-probe RoomRoster(seq=2, hasRotationExt=false)
		sendRoster(2u, 0u, false, smash4_online::RoomRotationMode::kManual);
		pumpMockMm(10, 5);
		CHECK(ForGloryOnline::CoreBackend::GetRoomSnapshot().rotationPolicy == 0u);

		// 2. Finding #3: Phase B server rotates Host onto bench slot 5 (hostSlot=5, localSlot=5).
		//    Across ReturnToRoomLobby() + RoomReply(slot=5) BEFORE the next RoomRoster arrives,
		//    g_room.isHost MUST stay true and g_room.hostSlot MUST stay 5!
		sendRoster(3u, 5u, true, smash4_online::RoomRotationMode::kWinnerStays);
		sendRoomReply(5u, 6u, 8u);
		pumpMockMm(10, 5);
		{
			const auto snap = ForGloryOnline::CoreBackend::GetRoomSnapshot();
			CHECK(snap.isHost && snap.hostSlot == 5 && snap.localSlot == 5 && snap.rotationPolicy == 1u);
		}
		ForGloryOnline::CoreBackend::RoomNotifyReturnedToLobby();
		pumpMockMm(10, 5);
		sendRoomReply(5u, 6u, 8u);
		pumpMockMm(10, 5);
		{
			const auto snap = ForGloryOnline::CoreBackend::GetRoomSnapshot();
			CHECK(snap.isHost && snap.hostSlot == 5 && snap.localSlot == 5);
		}

		// 3. Finding #1b: RoomReportMatchOutcome retries on primary g_mmSock across 500ms windows
		//    (never single-shot cleared on first poll).
		{
			std::lock_guard lk(g_mtx);
			g_room.rotationPolicy = 1u;
			g_hasStoredAssignment = true;
			g_storedAssignment.session_seed = 0x1122334455667788ull;
		}
		outcomeCount = 0;
		ForGloryOnline::CoreBackend::RoomReportMatchOutcome(0u, 0x01u, 0u, 0xFFu, { 0u, 1u, 0xFFu, 0xFFu });
		pumpMockMm(5, 10);
		const int afterInitial = outcomeCount;
		CHECK(afterInitial >= 1);
		std::this_thread::sleep_for(std::chrono::milliseconds(560));
		pumpMockMm(5, 10);
		CHECK(outcomeCount > afterInitial);

		ForGloryOnline::CoreBackend::RoomLeave();
		ForGloryOnline::CoreBackend::Shutdown();
		wiiunet::udp::close_sock(mockMm);
		std::filesystem::remove_all(tmpDir, ec);
	}

	void TestRoomRosterLocalSlotCompactionAndOptimisticSitOutReconcile()
	{
		using namespace ForGloryOnline::CoreBackend::Detail;
		wiiunet::udp::ensure_wsa();

		const auto tmpDir = std::filesystem::temp_directory_path() / "4glory_room_547_loopback_test";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);

		wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		CHECK(mockMm != wiiunet::udp::kBadSock);
		wiiunet::udp::set_nonblocking(mockMm);
		sockaddr_in bindAddr{};
		bindAddr.sin_family = AF_INET;
		bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		bindAddr.sin_port = 0;
		CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == 0);
		sockaddr_in bound{};
		wiiunet::udp::SockLen blen = sizeof(bound);
		CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&bound), &blen) == 0);
		const uint16_t mmPort = ntohs(bound.sin_port);
		CHECK(mmPort != 0u);

		sockaddr_in clientAddr{};
		bool haveClientAddr = false;
		uint64_t clientId = 0ull;
		std::string roomCode;

		auto pumpMockMm = [&](int polls, int sleepMs) {
			std::array<uint8_t, 2048> buf{};
			for (int i = 0; i < polls; ++i)
			{
				(void)ForGloryOnline::CoreBackend::GetRoomSnapshot();
				for (;;)
				{
					sockaddr_in from{};
					wiiunet::udp::SockLen flen = sizeof(from);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()),
						static_cast<int>(buf.size()), 0, reinterpret_cast<sockaddr*>(&from), &flen);
					if (n <= 0)
						break;
					smash4_online::MmPacket pkt{};
					if (smash4_online::decode_mm_packet(buf.data(), static_cast<size_t>(n), pkt))
					{
						if (pkt.type == smash4_online::MmMsgType::kRoomCreate ||
						    pkt.type == smash4_online::MmMsgType::kRoomJoin)
						{
							clientAddr = from;
							haveClientAddr = true;
							clientId = pkt.client_id;
							if (!pkt.room_code.empty())
								roomCode = pkt.room_code;
						}
					}
				}
				if (sleepMs > 0)
					std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
			}
		};

		auto sendRoomReply = [&](uint8_t localSlot, uint8_t curP, uint8_t maxP) {
			CHECK(haveClientAddr);
			smash4_online::MmPacket rep{};
			rep.type = smash4_online::MmMsgType::kRoomReply;
			rep.status = smash4_online::MatchmakingError::kOk;
			rep.client_id = clientId;
			rep.room_code = roomCode;
			rep.local_slot = localSlot;
			rep.current_players = curP;
			rep.max_players = maxP;
			std::vector<uint8_t> wire;
			CHECK(smash4_online::encode_mm_packet(rep, wire));
			::sendto(mockMm, reinterpret_cast<const char*>(wire.data()),
				static_cast<int>(wire.size()), 0, reinterpret_cast<const sockaddr*>(&clientAddr), sizeof(clientAddr));
		};

		auto send3pRoster = [&](uint32_t seq, uint8_t hostSlot,
		                        const std::array<std::string, 3>& codes,
		                        const std::array<bool, 3>& sittingOut) {
			CHECK(haveClientAddr);
			RoomRosterPacket rp{};
			rp.roomCode = roomCode;
			rp.hostSlot = hostSlot;
			rp.rosterSeq = seq;
			rp.members.resize(3u);
			for (uint8_t s = 0u; s < 3u; ++s)
			{
				rp.members[s].slot = s;
				rp.members[s].flags = kMmRosterFlagOccupied |
					(s == hostSlot ? kMmRosterFlagIsHost : 0u) |
					(sittingOut[s] ? kMmRosterFlagSittingOut : 0u);
				rp.members[s].displayName = "P" + std::to_string(s + 1u);
				rp.members[s].connectCode = codes[s];
			}
			std::vector<uint8_t> wire;
			CHECK(EncodeRoomRoster(rp, wire));
			::sendto(mockMm, reinterpret_cast<const char*>(wire.data()),
				static_cast<int>(wire.size()), 0, reinterpret_cast<const sockaddr*>(&clientAddr), sizeof(clientAddr));
		};

		TestEnv::Set("FORGLORY_DISABLE_CHAT", "1");
		std::array<uint8_t, 32> testManifest{};
		testManifest.fill(0x54u);
		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::SetActiveManifestSha256(testManifest);
		ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", mmPort, "", {});
		{
			std::lock_guard lk(g_mtx);
			g_userIdentity.connect_code = "NOVA#202";
			g_userIdentity.display_name = "novA";
		}

		// 1. Join 3P room at initial slot 2 (P3).
		CHECK(ForGloryOnline::CoreBackend::RoomJoin("KFDAG6"));
		pumpMockMm(20, 5);
		CHECK(haveClientAddr && roomCode == "KFDAG6");
		sendRoomReply(2u, 3u, 3u);
		pumpMockMm(10, 5);
		CHECK(ForGloryOnline::CoreBackend::GetRoomSnapshot().localSlot == 2);

		// 2. Peer leaves and slots compact so NOVA#202 is now slot 1 (P2), while UDP RoomReply(slot=1)
		//    is dropped. RoomRoster(seq=10) carries mixed-case "nova#202" at slot 1.
		//    Authoritative RoomRoster localSlot MUST win and MUST NOT be stomped back to 2 by PollMm!
		send3pRoster(10u, 0u, { "HOST#101", "nova#202", "CHAR#303" }, { false, false, false });
		pumpMockMm(10, 5);
		{
			const auto snap = ForGloryOnline::CoreBackend::GetRoomSnapshot();
			CHECK(snap.localSlot == 1);
			CHECK(!snap.isHost);
		}

		// 3. Even if an out-of-order stale RoomReply(localSlot=2) arrives later, localSlot MUST stay 1!
		sendRoomReply(2u, 3u, 3u);
		pumpMockMm(10, 5);
		CHECK(ForGloryOnline::CoreBackend::GetRoomSnapshot().localSlot == 1);

		// 4. Host leaves and NOVA#202 is promoted to slot 0 (hostSlot=0) via RoomRoster(seq=11)
		//    without any RoomReply: localSlot MUST move to 0 and isHost MUST flip to true!
		send3pRoster(11u, 0u, { "NOVA#202", "CHAR#303", "NEWP#404" }, { false, false, false });
		pumpMockMm(10, 5);
		{
			const auto snap = ForGloryOnline::CoreBackend::GetRoomSnapshot();
			CHECK(snap.localSlot == 0);
			CHECK(snap.isHost);
		}

		// 5. Host optimistically calls RoomSetSitOut(2, true), server rejects/ignores and replies with
		//    equal-seq RoomRoster(seq=11, slot2.sittingOut=false). Client MUST reconcile immediately
		//    instead of dropping seq == lastSeq and leaving slot 2 stuck visually sitting out!
		CHECK(ForGloryOnline::CoreBackend::RoomSetSitOut(2, true));
		CHECK(ForGloryOnline::CoreBackend::GetRoomSnapshot().slots[2].sittingOut);
		send3pRoster(11u, 0u, { "NOVA#202", "CHAR#303", "NEWP#404" }, { false, false, false });
		pumpMockMm(10, 5);
		CHECK(!ForGloryOnline::CoreBackend::GetRoomSnapshot().slots[2].sittingOut);

		ForGloryOnline::CoreBackend::RoomLeave();
		ForGloryOnline::CoreBackend::Shutdown();
		wiiunet::udp::close_sock(mockMm);
		std::filesystem::remove_all(tmpDir, ec);
	}

	void TestRoomCssCursorGuardAndPerSlotCharPickIsolation()
	{
		// 1. ResolveAuthoritativeRoomLocalSlot + ShouldAcceptRoomRosterPacket edge cases.
		using namespace ForGloryOnline::Hygiene;
		CHECK(ResolveAuthoritativeRoomLocalSlot(true, 1, 2, 8) == 1);
		CHECK(ResolveAuthoritativeRoomLocalSlot(true, -1, 2, 8) == 2); // guest without connectCode
		CHECK(ResolveAuthoritativeRoomLocalSlot(false, 1, 2, 8) == 2); // before roster snapshot
		CHECK(ResolveAuthoritativeRoomLocalSlot(true, 8, 2, 8) == 2);  // OOB roster slot ignored
		CHECK(ResolveAuthoritativeRoomLocalSlot(true, -1, -1, 8) == -1);

		CHECK(!ShouldAcceptRoomRosterPacket(true, true, 0u, 10u, true));
		CHECK(ShouldAcceptRoomRosterPacket(true, true, 11u, 10u, false));
		CHECK(!ShouldAcceptRoomRosterPacket(true, true, 10u, 10u, false));
		CHECK(ShouldAcceptRoomRosterPacket(true, true, 10u, 10u, true));  // equal-seq reconciliation
		CHECK(!ShouldAcceptRoomRosterPacket(true, true, 9u, 10u, true));  // older seq still rejected
		CHECK(ShouldAcceptRoomRosterPacket(true, false, 1u, 10u, false)); // new room code accepted

		// 2. ShouldGuardRoomCssCursorActivation covers pre-frame-1 onEnter / CursorManager::Init.
		CHECK(Smash4Online::ShouldGuardRoomCssCursorActivation(true, true, false, 0x10123456u));
		CHECK(Smash4Online::ShouldGuardRoomCssCursorActivation(true, true, true, 0u));
		CHECK(!Smash4Online::ShouldGuardRoomCssCursorActivation(true, true, false, 0u));
		CHECK(!Smash4Online::ShouldGuardRoomCssCursorActivation(false, true, true, 0x10123456u));
		CHECK(!Smash4Online::ShouldGuardRoomCssCursorActivation(true, false, true, 0x10123456u));

		// 3. Per-participant CharPick resolution in a 3P room (P1 local vs P2 in CharPick; P3 NOT in match).
		BrawlOnlineCore::MatchHandover ho2p{};
		ho2p.localSlot = 0;
		{
			BrawlOnlineCore::MatchedPlayer p0{};
			p0.slot = 0;
			p0.isLocal = true;
			p0.displayName = "dath";
			p0.connectCode = "DATH#636";
			BrawlOnlineCore::MatchedPlayer p1{};
			p1.slot = 1;
			p1.isLocal = false;
			p1.displayName = "novA";
			p1.connectCode = "NOVA#202";
			ho2p.players = { p0, p1 };
		}
		std::array<bool, 8> peerLocked{};
		std::array<uint8_t, 8> peerFid{};
		peerFid.fill(0xFFu);
		std::array<uint8_t, 8> peerCid{};
		peerLocked[1] = true;
		peerFid[1] = 17u;
		peerCid[1] = 3u;

		BrawlOnlineCore::RoomSlotInfo slotP2{};
		slotP2.occupied = true;
		slotP2.name = "novA";
		slotP2.code = "nova#202";
		BrawlOnlineCore::RoomSlotInfo slotP3{};
		slotP3.occupied = true;
		slotP3.name = "BZCharon";
		slotP3.code = "CHAR#303";

		const auto resP2 = Smash4Online::ResolveRoomCharPickPanelState(slotP2, ho2p, peerLocked, peerFid, peerCid, 2);
		CHECK(resP2.inCharPickMatch && resP2.locked && resP2.fighterId == 17u && resP2.costumeId == 3u && resP2.matchSlot == 1);

		// P3 is NOT in the 2P CharPick match -> MUST NOT clone P2's fighter (17)!
		const auto resP3 = Smash4Online::ResolveRoomCharPickPanelState(slotP3, ho2p, peerLocked, peerFid, peerCid, 2);
		CHECK(!resP3.inCharPickMatch);

		// 4. 3P CharPick match where P2 locked fid=17 while P3 is still picking (unlocked):
		//    P3 MUST stay unlocked/0xFF and NEVER mirror P2's fid=17!
		BrawlOnlineCore::MatchHandover ho3p = ho2p;
		{
			BrawlOnlineCore::MatchedPlayer p2{};
			p2.slot = 2;
			p2.isLocal = false;
			p2.displayName = "BZCharon";
			p2.connectCode = "CHAR#303";
			ho3p.players.push_back(p2);
		}
		const auto res3pP2 = Smash4Online::ResolveRoomCharPickPanelState(slotP2, ho3p, peerLocked, peerFid, peerCid, 2);
		const auto res3pP3 = Smash4Online::ResolveRoomCharPickPanelState(slotP3, ho3p, peerLocked, peerFid, peerCid, 2);
		CHECK(res3pP2.inCharPickMatch && res3pP2.locked && res3pP2.fighterId == 17u && res3pP2.costumeId == 3u);
		CHECK(res3pP3.inCharPickMatch && !res3pP3.locked && res3pP3.fighterId == 0xFFu && res3pP3.matchSlot == 2);
	}

	void TestRoomTeamsCapacityRestoreAndRapidToggle()
	{
		using namespace ForGloryOnline::CoreBackend::Detail;
		wiiunet::udp::ensure_wsa();

		const auto tmpDir = std::filesystem::temp_directory_path() / "4glory_room_673_teams_cap_test";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);

		wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		CHECK(mockMm != wiiunet::udp::kBadSock);
		wiiunet::udp::set_nonblocking(mockMm);
		sockaddr_in bindAddr{};
		bindAddr.sin_family = AF_INET;
		bindAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		bindAddr.sin_port = 0;
		CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == 0);
		sockaddr_in bound{};
		wiiunet::udp::SockLen blen = sizeof(bound);
		CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&bound), &blen) == 0);
		const uint16_t mmPort = ntohs(bound.sin_port);
		CHECK(mmPort != 0u);

		struct CapturedMemberState
		{
			uint8_t teamId = 0xFFu;
			uint8_t requestedCap = 0u;
		};
		std::vector<CapturedMemberState> capturedStates;

		auto drainMockMm = [&](int polls, int sleepMs) {
			std::array<uint8_t, 2048> buf{};
			for (int i = 0; i < polls; ++i)
			{
				for (;;)
				{
					sockaddr_in from{};
					wiiunet::udp::SockLen flen = sizeof(from);
					const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf.data()),
						static_cast<int>(buf.size()), 0, reinterpret_cast<sockaddr*>(&from), &flen);
					if (n <= 0)
						break;
					RoomMemberStatePacket rms{};
					if (DecodeRoomMemberState(buf.data(), static_cast<size_t>(n), rms))
					{
						CapturedMemberState st{};
						st.teamId = rms.teamId;
						st.requestedCap = smash4_online::resolve_room_member_requested_cap(
							rms.flags, rms.hasExt ? &rms.ext : nullptr);
						capturedStates.push_back(st);
					}
				}
				if (sleepMs > 0)
					std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
			}
		};

		TestEnv::Set("FORGLORY_DISABLE_CHAT", "1");
		std::array<uint8_t, 32> testManifest{};
		testManifest.fill(0x67u);
		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::SetActiveManifestSha256(testManifest);
		ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", mmPort, "", {});
		{
			std::lock_guard lk(g_mtx);
			g_userIdentity.connect_code = "HOST#673";
			g_userIdentity.display_name = "Host673";
			g_room = BrawlOnlineCore::RoomSnapshot{};
			g_room.inRoom = true;
			g_room.isHost = true;
			g_room.code = "T673CL";
			g_room.localSlot = 0;
			g_room.hostSlot = 0;
			g_room.maxPlayers = 2u;
			g_room.teams = false;
			g_room.teamsMode = BrawlOnlineCore::RoomTeamsMode::Ffa;
			g_room.slots.resize(4u);
			g_room.slots[0].open = true;
			g_room.slots[0].occupied = true;
			g_room.slots[0].host = true;
			g_room.slots[1].open = true;
			g_room.slots[1].occupied = true;
			g_room.slots[2].open = false;
			g_room.slots[3].open = false;
			g_hostDesiredRoomMaxPlayers = 0u;
			g_hostDesiredRoomMaxRetries = 0u;
		}

		// 1. Rapid double-click: 2P FFA -> Teams ON -> Teams OFF BEFORE any RoomReply acks.
		//    Teams ON expands to 4P; immediate Teams OFF MUST restore 2P and overwrite in-flight desired=4 with 2.
		capturedStates.clear();
		CHECK(ForGloryOnline::CoreBackend::RoomSetTeamsMode(BrawlOnlineCore::RoomTeamsMode::Teams));
		{
			std::lock_guard lk(g_mtx);
			CHECK(g_room.teams);
			CHECK(g_room.maxPlayers == 4u);
			CHECK(g_hostDesiredRoomMaxPlayers == 4u);
			CHECK(g_room.slots[2].open && g_room.slots[3].open);
		}
		CHECK(ForGloryOnline::CoreBackend::RoomSetTeamsMode(BrawlOnlineCore::RoomTeamsMode::Ffa));
		{
			std::lock_guard lk(g_mtx);
			CHECK(!g_room.teams);
			CHECK(g_room.maxPlayers == 2u);
			CHECK(g_hostDesiredRoomMaxPlayers == 2u);
			CHECK(g_room.slots[0].open && g_room.slots[1].open);
			CHECK(!g_room.slots[2].open && !g_room.slots[3].open);
		}
		drainMockMm(10, 2);
		CHECK(capturedStates.size() >= 2u);
		const auto& lastRapid = capturedStates.back();
		CHECK(lastRapid.teamId == smash4_online::kMatchNoTeam);
		CHECK(lastRapid.requestedCap == 2u);

		// 2. 2P FFA -> Teams ON (4P) -> 3rd player occupies slot 2 -> Teams OFF -> clamps restore to 3P.
		CHECK(ForGloryOnline::CoreBackend::RoomSetTeamsMode(BrawlOnlineCore::RoomTeamsMode::Teams));
		{
			std::lock_guard lk(g_mtx);
			CHECK(g_room.maxPlayers == 4u);
			g_room.slots[2].occupied = true;
			g_room.slots[2].open = true;
		}
		CHECK(ForGloryOnline::CoreBackend::RoomSetTeamsMode(BrawlOnlineCore::RoomTeamsMode::Ffa));
		{
			std::lock_guard lk(g_mtx);
			CHECK(!g_room.teams);
			CHECK(g_room.maxPlayers == 3u);
			CHECK(g_hostDesiredRoomMaxPlayers == 3u);
			CHECK(g_room.slots[2].open && !g_room.slots[3].open);
		}

		// 3. 2P FFA -> Teams ON (4P) -> host manually edits slot via RoomSetSlot (opens slot 5 -> 6P)
		//    -> clears saved pre-Teams cap -> Teams OFF MUST keep 6P (not revert to 2P).
		{
			std::lock_guard lk(g_mtx);
			g_room.slots[2].occupied = false;
			g_room.slots[2].open = false;
			g_room.maxPlayers = 2u;
			g_hostDesiredRoomMaxPlayers = 0u;
		}
		CHECK(ForGloryOnline::CoreBackend::RoomSetTeamsMode(BrawlOnlineCore::RoomTeamsMode::Teams));
		CHECK(ForGloryOnline::CoreBackend::GetRoomSnapshot().maxPlayers == 4u);
		CHECK(ForGloryOnline::CoreBackend::RoomSetSlot(5, true));
		CHECK(ForGloryOnline::CoreBackend::GetRoomSnapshot().maxPlayers == 6u);
		CHECK(ForGloryOnline::CoreBackend::RoomSetTeamsMode(BrawlOnlineCore::RoomTeamsMode::Ffa));
		{
			std::lock_guard lk(g_mtx);
			CHECK(!g_room.teams);
			CHECK(g_room.maxPlayers == 6u);
		}

		// 4. 5P FFA -> Teams ON expands to 6P (resizing slots to 6) -> Teams OFF restores 5P.
		{
			std::lock_guard lk(g_mtx);
			g_room.slots.resize(5u);
			for (size_t i = 0u; i < 5u; ++i)
			{
				g_room.slots[i].open = true;
				g_room.slots[i].occupied = (i < 2u);
			}
			g_room.maxPlayers = 5u;
			g_hostDesiredRoomMaxPlayers = 0u;
		}
		CHECK(ForGloryOnline::CoreBackend::RoomSetTeamsMode(BrawlOnlineCore::RoomTeamsMode::Teams));
		{
			std::lock_guard lk(g_mtx);
			CHECK(g_room.teams);
			CHECK(g_room.maxPlayers == 6u);
			CHECK(g_room.slots.size() >= 6u && g_room.slots[5].open);
		}
		CHECK(ForGloryOnline::CoreBackend::RoomSetTeamsMode(BrawlOnlineCore::RoomTeamsMode::Ffa));
		{
			std::lock_guard lk(g_mtx);
			CHECK(!g_room.teams);
			CHECK(g_room.maxPlayers == 5u);
			CHECK(g_hostDesiredRoomMaxPlayers == 5u);
			CHECK(g_room.slots[4].open && !g_room.slots[5].open);
		}

		ForGloryOnline::CoreBackend::RoomLeave();
		ForGloryOnline::CoreBackend::Shutdown();
		wiiunet::udp::close_sock(mockMm);
		std::filesystem::remove_all(tmpDir, ec);
	}
} // namespace

int main()
{
	TestBenchEntriesAndStatusLines();
	TestBenchStripGeometrySafeZonesAndLiveHide();
	TestOutcomeResolutionAndWireCodecs();
	TestBenchedHostPanelClickNoAlias();
	TestCoreBackendLoopbackBenchedHostRetryAndLegacyDowngrade();
	TestRoomRosterLocalSlotCompactionAndOptimisticSitOutReconcile();
	TestRoomCssCursorGuardAndPerSlotCharPickIsolation();
	TestRoomTeamsCapacityRestoreAndRapidToggle();
	std::printf("CemuRoomRotationAndBenchTest: ALL PASSED\n");
	return 0;
}
