// Unit & integration tests for Phase B 8-Player Room Rotation (WinnerStays, LoserStays,
// RoundRobin, Manual) and Smash 4 8P Room CSS Bench Strip geometry, status lines, and codecs.

#include "Cafe/Online/BrawlOnlineCoreAdapter.h"
#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/Smash4/Smash4Online.h"
#include "smash4_online/room_rotation.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <string>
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
		// Standard 1080p Vanilla CSS: grounded bottom bar inside 16:9 safe frame, below portrait bottom (0.8574).
		const auto lay1080 = Smash4Online::ComputeRoomBenchStripLayout(
			true, true, true, false, false,
			1u, 6u,
			Smash4Online::CssChromePlacementMode::NativeBtn08,
			0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f);
		CHECK(lay1080.visible);
		CHECK(!lay1080.liftedAboveBottomTicker);
		CHECK(lay1080.barX0 >= 0.0f && lay1080.barX1 <= 1920.0f);
		CHECK(lay1080.barY0 > 1080.0f * 0.86f && lay1080.barY1 <= 1080.0f);
		CHECK(lay1080.maxVisibleChips + lay1080.overflowCount == 6u);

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
			0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f).visible);
		CHECK(!Smash4Online::ComputeRoomBenchStripLayout(
			true, true, true, false, true, 1u, 4u,
			Smash4Online::CssChromePlacementMode::NativeBtn08,
			0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f).visible);
		CHECK(!Smash4Online::ComputeRoomBenchStripLayout(
			false, true, true, false, false, 1u, 4u,
			Smash4Online::CssChromePlacementMode::NativeBtn08,
			0.0f, 0.0f, 1920.0f, 1080.0f, 1.5f).visible);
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
} // namespace

int main()
{
	TestBenchEntriesAndStatusLines();
	TestBenchStripGeometrySafeZonesAndLiveHide();
	TestOutcomeResolutionAndWireCodecs();
	std::printf("CemuRoomRotationAndBenchTest: ALL PASSED\n");
	return 0;
}
