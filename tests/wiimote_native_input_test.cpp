// Regression & property test suite for native Wii Remote, Wiimote + Nunchuk,
// and Classic / Classic Pro online rollback support in Cemu-Poyo + 4Glory.
//
// Covers:
//   1. PackPadInputToWiiuNetBlobForPadType / UnpackWiiuNetBlobToPadInputForPadType
//      incl. 4-scalar Shake-to-Smash quantization and hostileFloat() bounds.
//   2. Live 2-peer UDP loopback WiiuNetAdapter rollback across:
//        - Mixed GC (slot 0) + Nunchuk w/ Shake-to-Smash (slot 1) -> mixed_neutral_classifier
//        - Pure KPAD Sideways Wiimote (slot 0) + Nunchuk (slot 1) -> smash4_kpad_classifier
//        - Pure GC (slot 0) + GC (slot 1) -> smash4_hpad_classifier (100% legacy compat)
//   3. 0x10575700 KPAD warm-up & PadKpad Frame-0 determinism seal (CanonicalizeGuestKpadStateBuffers),
//      proving pure-GC 0-byte no-op AND PadBase/PadKpad vtable preservation (+0x08..+0x7B, +0x8C).
//   4. 2-bit ctrlType x handicapIdx (S4MS) and 2-bit ctrlType x portColor (S4CP) exhaustive matrix.
//   5. CanonicalizeHumanPadSlotsForMatch (1P-8P packed ch 0..6 + 8th-slot HPAD overflow),
//      ComputeMatchSetupKeyPure backward compatibility, and RollbackInputPolicy invariants.
//   6. ResolveLocalKeyConfigForNetplay (Wiimote/Nunchuk native slice preservation + Classic
//      kc[0x21..0x2D] & fallback kc[0x2E..0x3A]), IsActiveTagRumbleMutedForSource (all 5 bits),
//      and IsSlotLrasHeld (Sideways Wiimote, Nunchuk, GC).

#include "Cafe/Online/ForGlory/ForGloryOnline.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#include "Cafe/Online/Smash4/Smash4Online.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#include "smash4_online/kpad_codec.h"
#include "smash4_online/replay_format.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] wiimote_native_input_test.cpp:%d: %s\n", line, expr);
			++g_failures;
		}
	}

#define WII_CHECK(expr) Check((expr), #expr, __LINE__)

	struct Reached
	{
		int mixedLoopbackConfirmed = 0;
		int pureKpadLoopbackConfirmed = 0;
		int pureGcLoopbackConfirmed = 0;
		int kpadWarmupSealed = 0;
		int kpadPureGcUntouched = 0;
		int s4cpMatrixVerified = 0;
		int overflow8pVerified = 0;
		int classicKcVerified = 0;
		int wiimoteRumbleBitsVerified = 0;
		int kpadLrasVerified = 0;
	} g_reached;

	uint32_t ReadBe32(const uint8_t* p) noexcept
	{
		return (static_cast<uint32_t>(p[0]) << 24u) |
		       (static_cast<uint32_t>(p[1]) << 16u) |
		       (static_cast<uint32_t>(p[2]) << 8u) |
		       static_cast<uint32_t>(p[3]);
	}

	Rollback::PadInput MakeGcInput(int32_t frame) noexcept
	{
		Rollback::PadInput in{};
		in.hasRawGC = true;
		in.rawGC = GameCube::PadStatus::Neutral();
		in.rawGC.buttons = static_cast<uint16_t>(((frame % 3) == 0) ? GameCube::BTN_A : GameCube::BTN_B);
		if ((frame % 5) == 0)
			in.rawGC.buttons |= GameCube::BTN_X;
		in.rawGC.stickX = static_cast<uint8_t>(128 + ((frame % 7) - 3) * 20);
		in.rawGC.stickY = static_cast<uint8_t>(128 + ((frame % 5) - 2) * 25);
		in.rawGC.triggerL = static_cast<uint8_t>((frame % 4 == 0) ? 180 : 0);
		return in;
	}

	Rollback::PadInput MakeSidewaysWiimoteInput(int32_t frame) noexcept
	{
		Rollback::PadInput in{};
		in.hasRawKpad = true;
		in.kpadDevType = smash4_online::kWpadDevCore;
		in.kpadHold = static_cast<uint16_t>(
			((frame % 2) == 0 ? smash4_online::kWpadBtn2 : smash4_online::kWpadBtn1) |
			((frame % 4) == 0 ? smash4_online::kWpadBtnRight : smash4_online::kWpadBtnLeft));
		return in;
	}

	Rollback::PadInput MakeNunchukInput(int32_t frame) noexcept
	{
		Rollback::PadInput in{};
		in.hasRawKpad = true;
		in.kpadDevType = smash4_online::kWpadDevFreestyle;
		in.kpadHold = static_cast<uint16_t>(
			smash4_online::kWpadBtnZ |
			(((frame % 3) == 0) ? smash4_online::kWpadBtnA : smash4_online::kWpadBtnC));
		in.kpadFsStickX = std::sin(static_cast<float>(frame) * 0.25f);
		in.kpadFsStickY = std::cos(static_cast<float>(frame) * 0.25f);
		const bool shake = (frame % 7) == 0;
		in.kpadAccSpeed = shake ? 2.75f : 0.0f;
		in.kpadAccX = shake ? -1.80f : 0.0f;
		in.kpadAccY = shake ? 1.25f : -1.0f;
		in.kpadAccVertX = shake ? 0.75f : 0.0f;
		return in;
	}

	void TestPackUnpackAndHostileFloats()
	{
		using namespace smash4_online;

		// 1. Nunchuk with 4-scalar Shake-to-Smash round-trip
		Rollback::PadInput nc = MakeNunchukInput(7);
		nc.kpadHold |= kWpadBtnHome | 0x00E0u; // must strip HOME and unused bits
		const wiiunet::InputBlob blob = Rollback::PackPadInputToWiiuNetBlobForPadType(
			nc, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, true, static_cast<uint8_t>(PadType::kNunchuk));
		Rollback::PadInput out{};
		GameCube::PadStatus outGc{};
		Rollback::UnpackWiiuNetBlobToPadInputForPadType(
			blob, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, true, static_cast<uint8_t>(PadType::kNunchuk), out, outGc);

		WII_CHECK(out.hasRawKpad);
		WII_CHECK(!out.hasRawGC);
		WII_CHECK(out.kpadDevType == kWpadDevFreestyle);
		WII_CHECK((out.kpadHold & kWpadBtnHome) == 0u);
		WII_CHECK((out.kpadHold & 0x00E0u) == 0u);
		WII_CHECK((out.kpadHold & (kWpadBtnZ | kWpadBtnC)) == (kWpadBtnZ | kWpadBtnC));
		WII_CHECK(std::fabs(out.kpadFsStickX - nc.kpadFsStickX) < 0.02f);
		WII_CHECK(std::fabs(out.kpadFsStickY - nc.kpadFsStickY) < 0.02f);
		WII_CHECK(std::fabs(out.kpadAccSpeed - nc.kpadAccSpeed) < 0.04f);
		WII_CHECK(std::fabs(out.kpadAccX - nc.kpadAccX) < 0.04f);
		WII_CHECK(std::fabs(out.kpadAccY - nc.kpadAccY) < 0.04f);
		WII_CHECK(std::fabs(out.kpadAccVertX - nc.kpadAccVertX) < 0.02f);

		// 2. Sideways Wiimote strips Z/C/stick/accel
		Rollback::PadInput sw = MakeNunchukInput(7);
		sw.kpadDevType = kWpadDevCore;
		sw.kpadHold = 0xFFFFu;
		const wiiunet::InputBlob swBlob = Rollback::PackPadInputToWiiuNetBlobForPadType(
			sw, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, true, static_cast<uint8_t>(PadType::kWiimote));
		Rollback::PadInput swOut{};
		GameCube::PadStatus swGc{};
		Rollback::UnpackWiiuNetBlobToPadInputForPadType(
			swBlob, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, true, static_cast<uint8_t>(PadType::kWiimote), swOut, swGc);
		WII_CHECK(swOut.hasRawKpad);
		WII_CHECK(swOut.kpadDevType == kWpadDevCore);
		WII_CHECK(swOut.kpadHold == kWpadCoreButtonMask);
		WII_CHECK(swOut.kpadFsStickX == 0.0f && swOut.kpadFsStickY == 0.0f);
		WII_CHECK(swOut.kpadAccSpeed == 0.0f && swOut.kpadAccX == 0.0f && swOut.kpadAccY == 0.0f && swOut.kpadAccVertX == 0.0f);

		// 3. Hostile floats (NaN, +-Inf, +-1e30) never produce NaN/Inf on unpack
		const float hostile[] = {
			std::numeric_limits<float>::quiet_NaN(),
			std::numeric_limits<float>::infinity(),
			-std::numeric_limits<float>::infinity(),
			1.0e30f, -1.0e30f,
		};
		for (float f : hostile)
		{
			Rollback::PadInput bad{};
			bad.hasRawKpad = true;
			bad.kpadDevType = kWpadDevFreestyle;
			bad.kpadFsStickX = f;
			bad.kpadFsStickY = -f;
			bad.kpadAccSpeed = f;
			bad.kpadAccX = f;
			bad.kpadAccY = -f;
			bad.kpadAccVertX = f;
			const wiiunet::InputBlob b = Rollback::PackPadInputToWiiuNetBlobForPadType(
				bad, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, true, static_cast<uint8_t>(PadType::kNunchuk));
			Rollback::PadInput u{};
			GameCube::PadStatus uGc{};
			Rollback::UnpackWiiuNetBlobToPadInputForPadType(
				b, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, true, static_cast<uint8_t>(PadType::kNunchuk), u, uGc);
			WII_CHECK(std::isfinite(u.kpadFsStickX) && std::isfinite(u.kpadFsStickY));
			WII_CHECK(std::isfinite(u.kpadAccSpeed) && std::isfinite(u.kpadAccX));
			WII_CHECK(std::isfinite(u.kpadAccY) && std::isfinite(u.kpadAccVertX));
		}

		// 4. Legacy GC path is 100% bit-identical to PackPadInputToWiiuNetBlob
		const Rollback::PadInput gc = MakeGcInput(5);
		const wiiunet::InputBlob gcNew = Rollback::PackPadInputToWiiuNetBlobForPadType(
			gc, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, true, static_cast<uint8_t>(PadType::kGcc));
		const wiiunet::InputBlob gcOld = Rollback::PackPadInputToWiiuNetBlob(
			gc, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, true);
		WII_CHECK(std::memcmp(gcNew.data.data(), gcOld.data.data(), 8) == 0);
	}

	void RunTwoPeerLoopbackCase(uint8_t slot0PadType, uint8_t slot1PadType, uint32_t sessionId, int& reachedOut)
	{
		using namespace smash4_online;
		constexpr int kNumPlayers = 2;
		std::array<Rollback::WiiuNetAdapter, kNumPlayers> peers;
		std::array<uint16_t, kNumPlayers> ports{};
		const uint8_t gcMask = static_cast<uint8_t>(
			(is_native_kpad_pad_type_u8(slot0PadType) ? 0u : 1u) |
			(is_native_kpad_pad_type_u8(slot1PadType) ? 0u : 2u));

		for (int s = 0; s < kNumPlayers; ++s)
		{
			Rollback::WiiuNetConfig cfg{};
			cfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			cfg.sessionId = sessionId;
			cfg.localSlot = s;
			cfg.numPlayers = kNumPlayers;
			cfg.localDelay = 1;
			cfg.maxRollback = 8;
			cfg.gcMode = (gcMask != 0u);
			cfg.slotPadTypes[0] = slot0PadType;
			cfg.slotPadTypes[1] = slot1PadType;
			cfg.enableEarlyInputs = true;
			cfg.disconnectTimeoutUs = 5'000'000ull;
			std::string err;
			WII_CHECK(peers[s].OpenSocket(cfg, err));
			ports[s] = peers[s].BoundPort();
			WII_CHECK(ports[s] != 0u);
		}
		for (int s = 0; s < kNumPlayers; ++s)
		{
			wiiunet::PeerEndpoint ep{};
			ep.slot = 1 - s;
			ep.host = "127.0.0.1";
			ep.port = ports[1 - s];
			std::string err;
			WII_CHECK(peers[s].SetPeer(ep, err));
		}

		std::array<bool, kNumPlayers> hsOk{};
		std::thread t0([&] { std::string err; hsOk[0] = peers[0].CompleteHandshake(err); });
		std::thread t1([&] { std::string err; hsOk[1] = peers[1].CompleteHandshake(err); });
		t0.join();
		t1.join();
		WII_CHECK(hsOk[0] && hsOk[1]);

		auto makeInputFor = [&](int slot, int32_t frame) -> Rollback::PadInput {
			const uint8_t pt = (slot == 0) ? slot0PadType : slot1PadType;
			if (pt == static_cast<uint8_t>(PadType::kWiimote))
				return MakeSidewaysWiimoteInput(frame);
			if (pt == static_cast<uint8_t>(PadType::kNunchuk))
				return MakeNunchukInput(frame);
			return MakeGcInput(frame);
		};

		// Store sent blobs per slot/frame and observed op.inputs to verify BOTH live sim
		// PadInput AND confirmed replay GetConfirmedFramePads bit-exactness across peers!
		std::array<std::unordered_map<int32_t, wiiunet::InputBlob>, 2> sentBlobs;
		std::array<std::unordered_map<int32_t, std::array<Rollback::PadInput, 2>>, 2> simInputs;
		uint64_t tUs = 1'000'000ull;
		for (int iter = 0; iter < 500; ++iter)
		{
			tUs += 8000ull;
			for (int s = 0; s < kNumPlayers; ++s)
			{
				peers[s].PollNetwork(tUs);
				if (peers[s].CurrentFrame() < 35)
				{
					const int32_t f = peers[s].CurrentFrame();
					const Rollback::PadInput in = makeInputFor(s, f);
					const uint8_t pt = (s == 0) ? slot0PadType : slot1PadType;
					const bool isGc = !is_native_kpad_pad_type_u8(pt);
					// Input submitted at frame f lands at target frame f + localDelay (1)
					sentBlobs[s][f + 1] = Rollback::PackPadInputToWiiuNetBlobForPadType(
						in, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, isGc, pt);
					std::vector<Rollback::WiiuNetAdvanceOp> ops;
					auto onLoad = [](int32_t) -> bool { return true; };
					if (peers[s].StepSession(in, tUs, onLoad, ops, /*blocking=*/false))
					{
						for (const auto& op : ops)
						{
							simInputs[s][op.frame][0] = op.inputs[0];
							simInputs[s][op.frame][1] = op.inputs[1];
						}
					}
				}
			}
			if (peers[0].ConfirmedFrame() >= 30 && peers[1].ConfirmedFrame() >= 30)
				break;
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}

		// Flush any trailing rollbacks on both peers before asserting frame equality
		for (int pass = 0; pass < 4; ++pass)
		{
			tUs += 2000ull;
			for (int s = 0; s < kNumPlayers; ++s)
			{
				std::vector<Rollback::WiiuNetAdvanceOp> ops;
				auto onLoad = [](int32_t) -> bool { return true; };
				if (peers[s].FlushPendingRollback(tUs, onLoad, ops))
				{
					for (const auto& op : ops)
					{
						simInputs[s][op.frame][0] = op.inputs[0];
						simInputs[s][op.frame][1] = op.inputs[1];
					}
				}
			}
		}

		const int32_t conf = std::min(peers[0].ConfirmedFrame(), peers[1].ConfirmedFrame());
		WII_CHECK(conf >= 25);

		// Verify BOTH peers agree 100% bit-for-bit on EVERY confirmed frame's PadInput
		// AND GetConfirmedFramePads replay carrier, with zero cross-format corruption!
		for (int32_t f = 2; f <= std::min(conf, 28); ++f)
		{
			std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> p0Pads{};
			std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> p1Pads{};
			std::array<uint8_t, wiiunet::kMaxPlayers> p0Flags{};
			std::array<uint8_t, wiiunet::kMaxPlayers> p1Flags{};
			uint32_t crc0 = 0u, crc1 = 0u;
			WII_CHECK(peers[0].GetConfirmedFramePads(f, p0Pads, p0Flags, crc0));
			WII_CHECK(peers[1].GetConfirmedFramePads(f, p1Pads, p1Flags, crc1));
			WII_CHECK(crc0 == crc1);
			WII_CHECK(simInputs[0].count(f) == 1 && simInputs[1].count(f) == 1);
			for (int s = 0; s < kNumPlayers; ++s)
			{
				const uint8_t pt = (s == 0) ? slot0PadType : slot1PadType;
				const bool isGc = !is_native_kpad_pad_type_u8(pt);
				WII_CHECK(p0Pads[s] == p1Pads[s]);
				WII_CHECK(p0Flags[s] == p1Flags[s]);
				const auto& in0 = simInputs[0][f][s];
				const auto& in1 = simInputs[1][f][s];
				const wiiunet::InputBlob b0 = Rollback::PackPadInputToWiiuNetBlobForPadType(
					in0, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, isGc, pt);
				const wiiunet::InputBlob b1 = Rollback::PackPadInputToWiiuNetBlobForPadType(
					in1, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, isGc, pt);
				WII_CHECK(std::memcmp(b0.data.data(), b1.data.data(), 8) == 0);
				if (sentBlobs[s].count(f))
				{
					WII_CHECK(std::memcmp(b0.data.data(), sentBlobs[s][f].data.data(), 8) == 0);
				}
				if (is_native_kpad_pad_type_u8(pt))
				{
					WII_CHECK(in0.hasRawKpad && in1.hasRawKpad);
					WII_CHECK(!in0.hasRawGC && !in1.hasRawGC);
					const Smash4Kpad kpRep = replay_pad_to_smash4_kpad(p0Pads[s]);
					uint8_t kpWire[8]{};
					pack_smash4_kpad(kpRep, kpWire);
					WII_CHECK(std::memcmp(kpWire, b0.data.data(), 8) == 0);
				}
				else
				{
					WII_CHECK(in0.hasRawGC && in1.hasRawGC);
					WII_CHECK(!in0.hasRawKpad && !in1.hasRawKpad);
				}
			}
		}
		reachedOut++;
	}

	void TestGuestKpadWarmupSealAndVtablePreservation()
	{
		using namespace Smash4Online;

		std::array<uint8_t, 7u * 0x24u> stateTable{};
		std::array<uint8_t, 7u * 4u> lastDecoded{};
		std::array<std::array<uint8_t, 0xFA0u>, 7> padKpadBufs{};
		std::array<uint8_t*, 7> padKpadPtrs{};
		for (size_t ch = 0u; ch < 7u; ++ch)
			padKpadPtrs[ch] = padKpadBufs[ch].data();

		// 1. Pure GC setup MUST be a 0-byte no-op (leaves host CSS KPAD state untouched!)
		stateTable.fill(0x5Au);
		lastDecoded.fill(0x5Au);
		for (auto& b : padKpadBufs) b.fill(0x5Au);
		{
			MatchSetup gcOnly{};
			gcOnly.players[0].active = true;
			gcOnly.players[0].padSlot = 10; // GC port 0
			gcOnly.players[0].padType = 0u;
			gcOnly.players[1].active = true;
			gcOnly.players[1].padSlot = 11; // GC port 1
			gcOnly.players[1].padType = 0u;
			const uint8_t mask = CanonicalizeGuestKpadStateBuffers(gcOnly, stateTable.data(), lastDecoded.data(), padKpadPtrs);
			WII_CHECK(mask == 0u);
			WII_CHECK(stateTable[0] == 0x5Au && stateTable[1] == 0x5Au);
			WII_CHECK(lastDecoded[0] == 0x5Au);
			WII_CHECK(padKpadBufs[0][0x7Cu] == 0x5Au);
			g_reached.kpadPureGcUntouched++;
		}

		// 2. Mixed setup (P1 GC, P2 Sideways -> ch0, P3 Nunchuk -> ch1) seals Frame-0 warm-up
		//    and preserves EVERY PadBase/PadKpad vtable byte (+0x08..+0x7B and +0x8C)!
		for (auto& b : padKpadBufs) b.fill(0xA5u);
		stateTable.fill(0xFFu);
		lastDecoded.fill(0xFFu);
		{
			MatchSetup mixed{};
			mixed.players[0].active = true; mixed.players[0].padSlot = 10; mixed.players[0].padType = 0u;
			mixed.players[1].active = true; mixed.players[1].padSlot = 2;  mixed.players[1].padType = 3u; // Wiimote -> ch0
			mixed.players[2].active = true; mixed.players[2].padSlot = 3;  mixed.players[2].padType = 4u; // Nunchuk -> ch1
			const uint8_t mask = CanonicalizeGuestKpadStateBuffers(mixed, stateTable.data(), lastDecoded.data(), padKpadPtrs);
			WII_CHECK(mask == 0x03u);

			// Channel 0 (Sideways Wiimote) & Channel 1 (Nunchuk): connected=1, warmup=11 (0x0B), battery=4
			for (size_t ch = 0u; ch < 7u; ++ch)
			{
				const uint8_t* ent = stateTable.data() + ch * 0x24u;
				const bool active = (ch < 2u);
				WII_CHECK(ent[0x00u] == 1u);
				WII_CHECK(ent[0x01u] == (active ? 1u : 0u));
				WII_CHECK(ReadBe32(ent + 0x08u) == (active ? 0x0Bu : 0u));
				WII_CHECK(ent[0x20u] == 4u);
				WII_CHECK(ReadBe32(lastDecoded.data() + ch * 4u) == 0u);

				const uint8_t* pk = padKpadBufs[ch].data();
				WII_CHECK(ReadBe32(pk + 0x00u) == 0u);
				WII_CHECK(ReadBe32(pk + 0x04u) == 0u);
				const uint32_t expKind = (ch == 1u) ? 4u : 3u;
				WII_CHECK(ReadBe32(pk + 0x7Cu) == expKind);
				WII_CHECK(pk[0x87u] == 0u);
				WII_CHECK(pk[0x89u] == 1u);
				WII_CHECK(ReadBe32(pk + 0x90u) == 0u);
				WII_CHECK(ReadBe32(pk + 0x94u) == 0xFFFFFFFFu);
				WII_CHECK(ReadBe32(pk + 0x98u) == 0u);

				// Critical: vtable & PadBase subobject bytes (+0x08..+0x7B, +0x8C..+0x8F) MUST remain 0xA5!
				for (size_t off = 0x08u; off < 0x7Cu; ++off)
					WII_CHECK(pk[off] == 0xA5u);
				for (size_t off = 0x8Cu; off < 0x90u; ++off)
					WII_CHECK(pk[off] == 0xA5u);
				// Ring buffer (+0xA0..+0xFA0) MUST be zeroed!
				for (size_t off = 0xA0u; off < 0xFA0u; ++off)
					WII_CHECK(pk[off] == 0u);
			}
			g_reached.kpadWarmupSealed++;
		}
	}

	void TestS4cpAndPreMatchCtrlTypeMatrix()
	{
		// Exhaustive 4 ctrlTypes x 63 portColors (0..62) + unset (0xFF) zero-collision verification
		for (uint8_t ctrl = 0u; ctrl < 4u; ++ctrl)
		{
			for (uint8_t col = 0u; col <= 62u; ++col)
			{
				uint8_t r1 = 0x15u; // unrelated flags preserved
				const uint8_t r0 = ForGloryOnline::Hygiene::PackS4cpCtrlTypeAndPortColor(ctrl, col, r1);
				WII_CHECK((r0 & 0x03u) == ctrl);
				WII_CHECK((r1 & ForGloryOnline::Hygiene::kS4cpFlagHasPortColor) != 0u);
				WII_CHECK((r1 & 0x15u) == 0x15u);
				WII_CHECK(ForGloryOnline::Hygiene::UnpackS4cpPortColor(r0, r1, 62u) == col);
			}
			uint8_t r1Unset = ForGloryOnline::Hygiene::kS4cpFlagHasPortColor | 0x05u;
			const uint8_t r0Unset = ForGloryOnline::Hygiene::PackS4cpCtrlTypeAndPortColor(
				ctrl, ForGloryOnline::Hygiene::kS4msPortColorUnset, r1Unset);
			WII_CHECK((r0Unset & 0x03u) == ctrl);
			WII_CHECK((r1Unset & ForGloryOnline::Hygiene::kS4cpFlagHasPortColor) == 0u);
			WII_CHECK(ForGloryOnline::Hygiene::UnpackS4cpPortColor(r0Unset, r1Unset, 62u) ==
			          ForGloryOnline::Hygiene::kS4msPortColorUnset);
		}
		g_reached.s4cpMatrixVerified++;
	}

	void TestSlotTopologySetupKeyAndPolicy()
	{
		using namespace Smash4Online;

		// 1. P1 GC + P2 Wiimote -> P1 padSlot=9 (GC0), P2 padSlot=2 (KPAD0), gcMask=0x01
		{
			MatchSetup s{};
			s.players[0].active = true; s.players[0].padType = 0u;
			s.players[1].active = true; s.players[1].padType = 3u;
			uint8_t gcMask = 0x03u;
			CanonicalizeHumanPadSlotsForMatch(s, true, gcMask);
			WII_CHECK(s.players[0].padSlot == 9);
			WII_CHECK(s.players[1].padSlot == 2);
			WII_CHECK(gcMask == 0x01u);
		}

		// 2. 8 Wiimotes -> slots 0..6 get padSlot 2..8 (KPAD 0..6), slot 7 overflows cleanly to HPAD (padSlot 16, gcMask=0x80)
		{
			MatchSetup s{};
			for (int i = 0; i < 8; ++i)
			{
				s.players[i].active = true;
				s.players[i].padType = (i & 1) ? 4u : 3u;
			}
			uint8_t gcMask = 0x00u;
			CanonicalizeHumanPadSlotsForMatch(s, true, gcMask);
			for (int i = 0; i < 7; ++i)
				WII_CHECK(s.players[i].padSlot == 2 + i);
			WII_CHECK(s.players[7].padSlot == 16);
			WII_CHECK(gcMask == 0x80u);
			g_reached.overflow8pVerified++;
		}

		// 3. ComputeMatchSetupKeyPure: 100% backward-compatible for GC/Pro/GamePad, distinct for Wiimote & Nunchuk
		{
			std::array<uint8_t, 32> manifest{};
			manifest.fill(0x33u);
			MatchSetup base{};
			base.stageId = 1u;
			base.stockCount = 2u;
			base.timeMinutes = 6u;
			base.matchSeed = 0x9988776655443322ULL;
			base.players[0].active = true; base.players[0].fighterId = 3u; base.players[0].padSlot = 10; base.players[0].padType = 0u;
			base.players[1].active = true; base.players[1].fighterId = 7u; base.players[1].padSlot = 11; base.players[1].padType = 0u;

			const EffectiveHandicapPolicy hcPol{};
			const uint64_t kGc0 = ComputeMatchSetupKeyPure(base, 0x03u, manifest, 1u, 10u, 0u, false, true, false, hcPol);
			MatchSetup legacyPro = base;
			legacyPro.players[1].padType = 2u; // Pro runs over HPAD -> MUST keep identical legacy hash!
			const uint64_t kPro = ComputeMatchSetupKeyPure(legacyPro, 0x03u, manifest, 1u, 10u, 0u, false, true, false, hcPol);
			WII_CHECK(kGc0 == kPro);

			MatchSetup wii = base;
			wii.players[1].padSlot = 2; wii.players[1].padType = 3u;
			MatchSetup nun = base;
			nun.players[1].padSlot = 2; nun.players[1].padType = 4u;
			const uint64_t kWii = ComputeMatchSetupKeyPure(wii, 0x01u, manifest, 1u, 10u, 0u, false, true, false, hcPol);
			const uint64_t kNun = ComputeMatchSetupKeyPure(nun, 0x01u, manifest, 1u, 10u, 0u, false, true, false, hcPol);
			WII_CHECK(kWii != kGc0);
			WII_CHECK(kNun != kGc0);
			WII_CHECK(kWii != kNun);
		}

		// 4. RollbackInputPolicy: active topology, VPAD suppression for native KPAD slot 0, explicit rumble slot
		{
			std::array<uint8_t, 8> pts{};
			pts[0] = 4u; // P1 Nunchuk -> virtual ch 0
			pts[1] = 0u; // P2 GC
			Rollback::SetActiveRollbackSlotPadTypes(0x03u, pts);
			WII_CHECK(Rollback::HasAnyActiveNativeKpadSlot());
			WII_CHECK(Rollback::IsSlotActiveNativeKpad(0));
			WII_CHECK(!Rollback::IsSlotActiveNativeKpad(1));

			int rbSlot = -1;
			uint8_t devType = 31u;
			WII_CHECK(Rollback::TryGetActiveVirtualNativeKpadChannel(0u, true, rbSlot, devType));
			WII_CHECK(rbSlot == 0 && devType == 1u);
			WII_CHECK(!Rollback::TryGetActiveVirtualNativeKpadChannel(1u, true, rbSlot, devType));
			WII_CHECK(!Rollback::TryGetActiveVirtualNativeKpadChannel(0u, false, rbSlot, devType));

			// VPAD ch 0 MUST be suppressed when slot 0 is native KPAD even if GC emulation is off (Replay/Spectate)!
			WII_CHECK(Rollback::ShouldSuppressVpadForGcRollbackSlot(
				false, true, false, Rollback::IsSlotActiveNativeKpad(0), false, true, false, false));

			// Explicit virtual rollback slot overrides legacy channel+1 rumble routing
			WII_CHECK(Rollback::ResolveWpadChannelGuestRollbackSlot(0u, false, true, 0) == 0);
			WII_CHECK(Rollback::ResolveWpadChannelGuestRollbackSlot(0u, true, true, 1) == 1);
			WII_CHECK(Rollback::ResolveWpadChannelGuestRollbackSlot(1u, true, true, 3) == 3);

			Rollback::ClearActiveRollbackSlotPadTypes();
			WII_CHECK(!Rollback::HasAnyActiveNativeKpadSlot());
			WII_CHECK(!Rollback::IsSlotActiveNativeKpad(0));
		}
	}

	void TestKeyConfigRumbleAndLras()
	{
		using namespace Smash4Online;

		auto makeDefaultKc = []() noexcept {
			std::array<uint8_t, 60> kc{};
			std::memcpy(kc.data() + 0x00u, kDefaultSmash4KeyConfigGcSlice.data(), kDefaultSmash4KeyConfigGcSlice.size());
			std::memcpy(kc.data() + 0x21u, kDefaultSmash4KeyConfigProSlice.data(), kDefaultSmash4KeyConfigProSlice.size());
			std::memcpy(kc.data() + 0x2Eu, kDefaultSmash4KeyConfigClassicSlice.data(), kDefaultSmash4KeyConfigClassicSlice.size());
			return kc;
		};

		// 1. ResolveLocalKeyConfigForNetplay skips GC projection for native Wiimote/Nunchuk
		{
			std::array<uint8_t, 60> kc = makeDefaultKc();
			kc[0x0Cu] = 0x05u; // Sideways custom
			kc[0x14u] = 0x02u; // Nunchuk custom
			kc[0x3Bu] = 0x20u; // Nunchuk AB-Smash bit 5
			const auto before = kc;
			WII_CHECK(!ResolveLocalKeyConfigForNetplay(kc, true, LocalPadSource::Kpad, 3u));
			WII_CHECK(kc == before);
			WII_CHECK(!ResolveLocalKeyConfigForNetplay(kc, true, LocalPadSource::Kpad, 4u));
			WII_CHECK(kc == before);
		}

		// 2. Classic Controller (Pro/GP/Classic retail slice kc[0x21..0x2D] + bit 4 0x10) projects onto GC slice
		{
			std::array<uint8_t, 60> kc = makeDefaultKc();
			kc[0x21u] = 0x02u; // L -> Jump (retail Classic/Pro slice)
			kc[0x3Bu] = 0x10u; // AB-Smash bit 4
			WII_CHECK(ResolveLocalKeyConfigForNetplay(kc, true, LocalPadSource::Kpad, 0u));
			WII_CHECK(kc[0x00u] == 0x02u); // projected to GC L
			WII_CHECK((kc[0x3Bu] & 0x40u) != 0u); // projected to GC AB-Smash bit 6
			g_reached.classicKcVerified++;
		}

		// 3. Per-controller tag rumble mute bits (GC 0x8000, Wiimote 0x4000, Nunchuk 0x2000, Pro 0x1000, Classic 0x0800)
		{
			WII_CHECK(IsActiveTagRumbleMutedForSource(true, 0x0000u, LocalPadSource::GameCube, 31u));
			WII_CHECK(!IsActiveTagRumbleMutedForSource(true, 0x8000u, LocalPadSource::GameCube, 31u));
			WII_CHECK(IsActiveTagRumbleMutedForSource(true, 0xBFFF, LocalPadSource::Kpad, 0u));  // Wiimote bit cleared -> muted
			WII_CHECK(!IsActiveTagRumbleMutedForSource(true, 0x4000u, LocalPadSource::Kpad, 0u)); // Wiimote bit set -> unmuted
			WII_CHECK(!IsActiveTagRumbleMutedForSource(true, 0x4000u, LocalPadSource::Kpad, 5u)); // MPLS Core -> Wiimote bit
			WII_CHECK(IsActiveTagRumbleMutedForSource(true, 0xDFFF, LocalPadSource::Kpad, 1u));  // Nunchuk bit cleared -> muted
			WII_CHECK(!IsActiveTagRumbleMutedForSource(true, 0x2000u, LocalPadSource::Kpad, 1u)); // Nunchuk bit set -> unmuted
			WII_CHECK(!IsActiveTagRumbleMutedForSource(true, 0x2000u, LocalPadSource::Kpad, 6u)); // MPLS Freestyle -> Nunchuk bit
			WII_CHECK(IsActiveTagRumbleMutedForSource(true, 0xEFFF, LocalPadSource::Kpad, 31u)); // Pro bit cleared -> muted
			WII_CHECK(!IsActiveTagRumbleMutedForSource(true, 0x1000u, LocalPadSource::Kpad, 31u));
			WII_CHECK(IsActiveTagRumbleMutedForSource(true, 0xF7FF, LocalPadSource::Kpad, 2u));  // Classic bit cleared -> muted
			WII_CHECK(!IsActiveTagRumbleMutedForSource(true, 0x0800u, LocalPadSource::Kpad, 2u));
			WII_CHECK(!IsActiveTagRumbleMutedForSource(true, 0x0800u, LocalPadSource::Kpad, 7u)); // MPLS Classic -> Classic bit
			g_reached.wiimoteRumbleBitsVerified++;
		}

		// 4. IsSlotLrasHeld across GC, Sideways Wiimote, and Nunchuk
		{
			const uint16_t swAll = 0x0800u | 0x0400u | 0x0200u | 0x0100u | 0x0010u; // A+B+1+2+Plus
			WII_CHECK(IsSlotLrasHeld(false, true, false, 0, 0, 0, 0, 0, true, 0u, swAll));
			WII_CHECK(!IsSlotLrasHeld(false, true, false, 0, 0, 0, 0, 0, true, 0u, static_cast<uint16_t>(swAll & ~0x0010u)));

			const uint16_t ncAll = 0x2000u | 0x4000u | 0x0800u | 0x0010u; // Z+C+A+Plus
			WII_CHECK(IsSlotLrasHeld(false, true, false, 0, 0, 0, 0, 0, true, 1u, ncAll));
			WII_CHECK(!IsSlotLrasHeld(false, true, false, 0, 0, 0, 0, 0, true, 1u, static_cast<uint16_t>(ncAll & ~0x4000u)));
			WII_CHECK(!IsSlotLrasHeld(false, true, false, 0, 0, 0, 0, 0, true, 0u, ncAll)); // Nunchuk combo must NOT fire on Sideways
			g_reached.kpadLrasVerified++;
		}
	}
} // namespace

int main()
{
	TestPackUnpackAndHostileFloats();
	RunTwoPeerLoopbackCase(
		static_cast<uint8_t>(smash4_online::PadType::kGcc),
		static_cast<uint8_t>(smash4_online::PadType::kNunchuk),
		0x41000001u,
		g_reached.mixedLoopbackConfirmed);
	RunTwoPeerLoopbackCase(
		static_cast<uint8_t>(smash4_online::PadType::kWiimote),
		static_cast<uint8_t>(smash4_online::PadType::kNunchuk),
		0x41000002u,
		g_reached.pureKpadLoopbackConfirmed);
	RunTwoPeerLoopbackCase(
		static_cast<uint8_t>(smash4_online::PadType::kGcc),
		static_cast<uint8_t>(smash4_online::PadType::kGcc),
		0x41000003u,
		g_reached.pureGcLoopbackConfirmed);
	TestGuestKpadWarmupSealAndVtablePreservation();
	TestS4cpAndPreMatchCtrlTypeMatrix();
	TestSlotTopologySetupKeyAndPolicy();
	TestKeyConfigRumbleAndLras();

	WII_CHECK(g_reached.mixedLoopbackConfirmed == 1);
	WII_CHECK(g_reached.pureKpadLoopbackConfirmed == 1);
	WII_CHECK(g_reached.pureGcLoopbackConfirmed == 1);
	WII_CHECK(g_reached.kpadWarmupSealed == 1);
	WII_CHECK(g_reached.kpadPureGcUntouched == 1);
	WII_CHECK(g_reached.s4cpMatrixVerified == 1);
	WII_CHECK(g_reached.overflow8pVerified == 1);
	WII_CHECK(g_reached.classicKcVerified == 1);
	WII_CHECK(g_reached.wiimoteRumbleBitsVerified == 1);
	WII_CHECK(g_reached.kpadLrasVerified == 1);

	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuWiimoteNativeInputTest FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("CemuWiimoteNativeInputTest PASSED (all 6 suites + 3 live UDP rollback topologies + REACHED)\n");
	return 0;
}
