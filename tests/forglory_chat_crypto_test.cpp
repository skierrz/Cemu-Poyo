// SPDX-License-Identifier: GPL-2.0-or-later
// Compiled C++ verification suite for 4Glory invisible E2EE Chat (Monocypher 4),
// ChatClient protocol state machine, and Direct CSS / Mockup 03 HUD helpers.

#include "Cafe/Online/ForGlory/ForGloryChatClient.h"
#include "Cafe/Online/ForGlory/ForGloryChatCrypto.h"
#include "Cafe/Online/Smash4/Smash4Online.h"

#include <picojson.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <aclapi.h>
#endif

namespace
{
	namespace CC = ForGloryOnline::ChatCrypto;

#define CRYPTO_CHECK(cond)                                                                         \
	do                                                                                             \
	{                                                                                              \
		if (!(cond))                                                                               \
		{                                                                                          \
			std::fprintf(stderr, "CRYPTO_CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			std::exit(1);                                                                          \
		}                                                                                          \
	} while (0)

	template <size_t N>
	std::array<uint8_t, N> SeqBytes(uint8_t start)
	{
		std::array<uint8_t, N> out{};
		for (size_t i = 0; i < N; ++i)
			out[i] = static_cast<uint8_t>(start + i);
		return out;
	}

	// 1. Exact byte-for-byte known-answer test vector matching server/crates/common/src/chat.rs
	//    and app/src/social/crypto.ts with sm4shnet-chat-{kx,key,msg,box}-v1 domain separation.
	void TestRustKnownAnswerVector()
	{
		const CC::Key32 senderSeed = SeqBytes<32>(0x00);
		const CC::Key32 recipSeed = SeqBytes<32>(0x20);
		const CC::Key32 senderKxSec = SeqBytes<32>(0x40);
		const CC::Key32 recipKxSec = SeqBytes<32>(0x60);
		const CC::Nonce24 nonce = SeqBytes<24>(0x80);

		const std::string group = "room-KFQB-12";
		const std::string from = "11111111-1111-4111-8111-111111111111";
		const std::string to = "22222222-2222-4222-8222-222222222222";
		constexpr uint64_t seq = 1u;
		const auto textBytes = CC::FromHex("68656c6c6f20efbd97efbd8fefbd92efbd8cefbd8420e381ade38193", 64u);
		CRYPTO_CHECK(textBytes.has_value() && textBytes->size() == 28u);
		const std::string text(reinterpret_cast<const char*>(textBytes->data()), textBytes->size());

		const CC::Identity senderId(senderSeed);
		const CC::Identity recipId(recipSeed);
		const CC::GroupKey senderKx = CC::GroupKeyFromSecret(senderKxSec);
		const CC::GroupKey recipKx = CC::GroupKeyFromSecret(recipKxSec);

		CRYPTO_CHECK(CC::ToHex(senderId.PublicKey()) ==
			"03a107bff3ce10be1d70dd18e74bc09967e4d6309ba50d5f1ddc8664125531b8");
		CRYPTO_CHECK(CC::ToHex(recipId.PublicKey()) ==
			"29acbae141bccaf0b22e1a94d34d0bc7361e526d0bfe12c89794bc9322966dd7");
		CRYPTO_CHECK(CC::ToHex(senderKx.publicKey) ==
			"79a631eede1bf9c98f12032cdeadd0e7a079398fc786b88cc846ec89af85a51a");
		CRYPTO_CHECK(CC::ToHex(recipKx.publicKey) ==
			"675dd574ed7789310b3d2e7681f3790b466c773b1521fecf36577958371ea52f");

		const auto kxMsg = CC::KxSigMessage(group, senderKx.publicKey);
		const CC::Sig64 kxSig = senderId.Sign(kxMsg);
		CRYPTO_CHECK(CC::ToHex(kxSig) ==
			"3dce4040e4f194518ff9af78290bd8057675c9b8a95606dcf693677f1364488fda472d7e27b1309194edc2779a2d94e877be1c94a337f47251ab2b235217810a");
		CRYPTO_CHECK(CC::Verify(senderId.PublicKey(), kxSig, kxMsg));

		const auto pairSender = CC::PairKey(senderKx, recipKx.publicKey, group);
		const auto pairRecip = CC::PairKey(recipKx, senderKx.publicKey, group);
		CRYPTO_CHECK(pairSender.has_value() && pairRecip.has_value());
		CRYPTO_CHECK(*pairSender == *pairRecip);
		CRYPTO_CHECK(CC::ToHex(*pairSender) ==
			"4d491492e65a5f7536c3646310a26d1d661ff871a8eaa07dfafda80741c13a25");

		const auto msgSigInput = CC::MessageSigMessage(group, from, seq, text);
		const CC::Sig64 msgSig = senderId.Sign(msgSigInput);
		CRYPTO_CHECK(CC::ToHex(msgSig) ==
			"be9b00dae1db1472b1a86c1d9e16680c6cc65ef379b9099c56c25aa72b42b5abc2c839a321c4ae7f17805a6d5627d2ad1f2bb9b3f17ca624433dacf965072209");
		CRYPTO_CHECK(CC::Verify(senderId.PublicKey(), msgSig, msgSigInput));

		const auto plaintext = CC::EncodePlaintext(seq, msgSig, text);
		CRYPTO_CHECK(CC::ToHex(plaintext) ==
			"010100000000000000be9b00dae1db1472b1a86c1d9e16680c6cc65ef379b9099c56c25aa72b42b5abc2c839a321c4ae7f17805a6d5627d2ad1f2bb9b3f17ca624433dacf96507220968656c6c6f20efbd97efbd8fefbd92efbd8cefbd8420e381ade38193");

		const auto aad = CC::AssociatedData(group, from, to);
		CRYPTO_CHECK(CC::ToHex(aad) ==
			"736d3473686e65742d636861742d626f782d763100726f6f6d2d4b4651422d31320031313131313131312d313131312d343131312d383131312d3131313131313131313131310032323232323232322d323232322d343232322d383232322d323232323232323232323232");

		const auto box = CC::Seal(*pairSender, nonce, aad, plaintext);
		CRYPTO_CHECK(CC::ToHex(box) ==
			"808182838485868788898a8b8c8d8e8f9091929394959697093c843dc5bf13bb610f7fd6d2a12c67e2e340e3efea40e8b1019db27b54cbe0bb04fa555450a91af89b6d54cbe364259dd843c83ad8189947cd098216851db208c613a1e02712593ffc26bd8c3ca9c1a930960b003201cf0ae44730d6c8bc0fae9e01ac6d436dd7a4e49fda324da561fb62a7e720");

		const auto opened = CC::Open(*pairRecip, aad, box);
		CRYPTO_CHECK(opened.has_value() && *opened == plaintext);
		const auto decoded = CC::DecodePlaintext(*opened);
		CRYPTO_CHECK(decoded.has_value());
		CRYPTO_CHECK(decoded->seq == seq);
		CRYPTO_CHECK(decoded->signature == msgSig);
		CRYPTO_CHECK(decoded->text == text);

		std::printf("[PASS] TestRustKnownAnswerVector\n");
	}

	// 2. Tamper rejection, weak-key rejection, and bounds checking.
	void TestTamperAndWeakKeyRejection()
	{
		const CC::Identity senderId(CC::RandomKey32());
		const CC::GroupKey a = CC::NewGroupKey();
		const CC::GroupKey b = CC::NewGroupKey();
		const std::string group = "mode.direct-test-1";
		const std::string from = "11111111-1111-4111-8111-111111111111";
		const std::string to = "22222222-2222-4222-8222-222222222222";

		// Low-order all-zero X25519 peer public key must be rejected.
		const CC::Key32 zeroKey{};
		CRYPTO_CHECK(!CC::PairKey(a, zeroKey, group).has_value());

		const auto keyA = CC::PairKey(a, b.publicKey, group);
		const auto keyB = CC::PairKey(b, a.publicKey, group);
		CRYPTO_CHECK(keyA.has_value() && keyB.has_value() && *keyA == *keyB);

		const auto sig = senderId.Sign(CC::MessageSigMessage(group, from, 7u, "good games"));
		const auto pt = CC::EncodePlaintext(7u, sig, "good games");
		const auto aad = CC::AssociatedData(group, from, to);
		const auto box = CC::Seal(*keyA, CC::RandomNonce(), aad, pt);
		CRYPTO_CHECK(CC::Open(*keyB, aad, box).has_value());

		// Flip 1 bit in nonce, MAC, and ciphertext: all must fail authentication.
		for (size_t idx : { size_t(0), size_t(24), size_t(40), box.size() - 1u })
		{
			auto tampered = box;
			tampered[idx] ^= 0x01u;
			CRYPTO_CHECK(!CC::Open(*keyB, aad, tampered).has_value());
		}

		// Wrong AAD (wrong group / sender / recipient) must fail authentication.
		CRYPTO_CHECK(!CC::Open(*keyB, CC::AssociatedData("room-OTHER-1", from, to), box).has_value());
		CRYPTO_CHECK(!CC::Open(*keyB, CC::AssociatedData(group, to, from), box).has_value());

		// Wrong plaintext version / empty text / oversized text must fail DecodePlaintext.
		auto badVer = pt;
		badVer[0] = 2u;
		CRYPTO_CHECK(!CC::DecodePlaintext(badVer).has_value());
		CRYPTO_CHECK(!CC::DecodePlaintext(CC::EncodePlaintext(1u, sig, "")).has_value());
		CRYPTO_CHECK(!CC::DecodePlaintext(CC::EncodePlaintext(1u, sig, std::string(CC::kMaxTextBytes + 1u, 'a'))).has_value());

		// Tampered Ed25519 signature must fail verification.
		auto badSig = sig;
		badSig[0] ^= 0x80u;
		CRYPTO_CHECK(!CC::Verify(senderId.PublicKey(), badSig, CC::MessageSigMessage(group, from, 7u, "good games")));
		CRYPTO_CHECK(!CC::Verify(senderId.PublicKey(), sig, CC::MessageSigMessage(group, from, 8u, "good games")));
		CRYPTO_CHECK(!CC::Verify(senderId.PublicKey(), sig, CC::MessageSigMessage(group, from, 7u, "bad games")));

		std::printf("[PASS] TestTamperAndWeakKeyRejection\n");
	}

	// 3. Full two-peer invisible E2EE ChatClient workflow:
	//    chat-identity.key persistence, hello chatKey, chat-group + signed chat-key fanout,
	//    XChaCha20-Poly1305 pairwise send/recv, replay drop, Ed25519 chat-report verification,
	//    chat-hidden.json atomic persistence, and reconnect chat-rejoin.
	void TestTwoPeerChatClientProtocolAndReport()
	{
		const auto rootTmp = std::filesystem::temp_directory_path() / "forglory_chat_crypto_test";
		const auto dirA = rootTmp / "alice";
		const auto dirB = rootTmp / "bob";
		std::error_code ec;
		std::filesystem::remove_all(rootTmp, ec);
		std::filesystem::create_directories(dirA, ec);
		std::filesystem::create_directories(dirB, ec);

		const std::string uidA = "11111111-1111-4111-8111-111111111111";
		const std::string uidB = "22222222-2222-4222-8222-222222222222";
		const std::string group = "room-GLRY-42";

		ForGloryOnline::ChatClient alice;
		ForGloryOnline::ChatClient bob;
		alice.ResetForTesting(dirA, uidA);
		bob.ResetForTesting(dirB, uidB);

		const std::string keyA1 = alice.IdentityPublicKeyHex();
		const std::string keyB1 = bob.IdentityPublicKeyHex();
		CRYPTO_CHECK(keyA1.size() == 64u && keyB1.size() == 64u && keyA1 != keyB1);
		CRYPTO_CHECK(std::filesystem::exists(dirA / "chat-identity.key"));

		// Persistent identity key must reload identically across client restarts.
		{
			ForGloryOnline::ChatClient aliceReloaded;
			aliceReloaded.ResetForTesting(dirA, uidA);
			CRYPTO_CHECK(aliceReloaded.IdentityPublicKeyHex() == keyA1);
		}

		// Hello JSON includes chatKey + user.uid + user.playKey.
		alice.Configure(dirA, uidA, "pk_alice_test", "https://4glory.gg", "0.3.11", /*startTransport=*/false);
		bob.Configure(dirB, uidB, "pk_bob_test", "https://4glory.gg", "0.3.11", /*startTransport=*/false);
		const std::string helloA = alice.BuildHelloJson();
		picojson::value hv;
		CRYPTO_CHECK(picojson::parse(hv, helloA).empty() && hv.is<picojson::object>());
		const auto& ho = hv.get<picojson::object>();
		CRYPTO_CHECK(ho.at("type").get<std::string>() == "hello");
		CRYPTO_CHECK(ho.at("chatKey").get<std::string>() == keyA1);

		// Stream hello ack stores connToken.
		CRYPTO_CHECK(alice.OnServerMessage(
			R"({"type":"chat-hello-ok","connId":1,"connToken":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","uid":"11111111-1111-4111-8111-111111111111","chatEnabled":true})"));
		CRYPTO_CHECK(alice.GetConnTokenForTest().size() == 64u);
		CRYPTO_CHECK(bob.OnServerMessage(
			R"({"type":"chat-hello-ok","connId":2,"connToken":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb","uid":"22222222-2222-4222-8222-222222222222","chatEnabled":true})"));

		auto makeGroupJson = [&](const std::string& you,
		                         const std::string& kxA, const std::string& sigA,
		                         const std::string& kxB, const std::string& sigB) {
			picojson::object mA, mB;
			mA["uid"] = picojson::value(uidA);
			mA["displayName"] = picojson::value("Alice");
			mA["connectCode"] = picojson::value("ALIC#1");
			mA["idKey"] = picojson::value(keyA1);
			mA["kx"] = kxA.empty() ? picojson::value() : picojson::value(kxA);
			mA["kxSig"] = sigA.empty() ? picojson::value() : picojson::value(sigA);

			mB["uid"] = picojson::value(uidB);
			mB["displayName"] = picojson::value("Bob");
			mB["connectCode"] = picojson::value("BOB#2");
			mB["idKey"] = picojson::value(keyB1);
			mB["kx"] = kxB.empty() ? picojson::value() : picojson::value(kxB);
			mB["kxSig"] = sigB.empty() ? picojson::value() : picojson::value(sigB);

			picojson::array members{ picojson::value(mA), picojson::value(mB) };
			picojson::object g;
			g["type"] = picojson::value("chat-group");
			g["group"] = picojson::value(group);
			g["kind"] = picojson::value("room");
			g["you"] = picojson::value(you);
			g["members"] = picojson::value(members);
			return picojson::value(g).serialize();
		};

		// Step 1: Server sends initial chat-group with null kx; both clients publish signed chat-key.
		CRYPTO_CHECK(alice.OnServerMessage(makeGroupJson(uidA, "", "", "", "")));
		CRYPTO_CHECK(bob.OnServerMessage(makeGroupJson(uidB, "", "", "", "")));
		const auto outA1 = alice.TakeOutbox();
		const auto outB1 = bob.TakeOutbox();
		CRYPTO_CHECK(outA1.size() == 1u && outB1.size() == 1u);

		picojson::value kvA, kvB;
		CRYPTO_CHECK(picojson::parse(kvA, outA1[0]).empty() && picojson::parse(kvB, outB1[0]).empty());
		const std::string kxA = kvA.get<picojson::object>().at("kx").get<std::string>();
		const std::string sigA = kvA.get<picojson::object>().at("sig").get<std::string>();
		const std::string kxB = kvB.get<picojson::object>().at("kx").get<std::string>();
		const std::string sigB = kvB.get<picojson::object>().at("sig").get<std::string>();
		CRYPTO_CHECK(kxA.size() == 64u && sigA.size() == 128u && kxB.size() == 64u && sigB.size() == 128u);

		// Step 2: Server fans out both signed group keys.
		CRYPTO_CHECK(alice.OnServerMessage(makeGroupJson(uidA, kxA, sigA, kxB, sigB)));
		CRYPTO_CHECK(bob.OnServerMessage(makeGroupJson(uidB, kxA, sigA, kxB, sigB)));
		CRYPTO_CHECK(alice.TakeOutbox().empty());
		CRYPTO_CHECK(bob.TakeOutbox().empty());

		// Step 3: Alice sends an encrypted message -> server relays Bob's box -> Bob decrypts & verifies.
		CRYPTO_CHECK(alice.Send("ggs well played!") == ForGloryOnline::ChatClient::SendResult::Sent);
		const auto sendBatch = alice.TakeOutbox();
		CRYPTO_CHECK(sendBatch.size() == 1u);
		picojson::value sv;
		CRYPTO_CHECK(picojson::parse(sv, sendBatch[0]).empty());
		const auto& so = sv.get<picojson::object>();
		CRYPTO_CHECK(so.at("type").get<std::string>() == "chat-send");
		const std::string boxForBob = so.at("boxes").get<picojson::object>().at(uidB).get<std::string>();
		CRYPTO_CHECK(boxForBob.size() >= 2u * CC::kMinBoxBytes && boxForBob.size() <= 2u * CC::kMaxBoxBytes);

		picojson::object relay;
		relay["type"] = picojson::value("chat-msg");
		relay["group"] = picojson::value(group);
		relay["from"] = picojson::value(uidA);
		relay["box"] = picojson::value(boxForBob);
		const std::string relayJson = picojson::value(relay).serialize();

		CRYPTO_CHECK(bob.OnServerMessage(relayJson));
		bool changed = false;
		const auto bobView = bob.GetView(0u, changed);
		CRYPTO_CHECK(changed && bobView.active && bobView.isRoom && bobView.code == "GLRY");
		CRYPTO_CHECK(bobView.recentLines.size() == 1u);
		CRYPTO_CHECK(bobView.recentLines[0].uid == uidA);
		CRYPTO_CHECK(bobView.recentLines[0].sender == "Alice");
		CRYPTO_CHECK(bobView.recentLines[0].text == "ggs well played!");

		// Replay of identical seq must be dropped.
		CRYPTO_CHECK(bob.OnServerMessage(relayJson));
		CRYPTO_CHECK(bob.GetCounters().dropReplay == 1u);
		CRYPTO_CHECK(bob.GetView(0u, changed).recentLines.size() == 1u);

		// Step 4: Bob right-clicks Report on Alice -> produces verifiable Ed25519 chat-report!
		CRYPTO_CHECK(bob.Report(uidA, "test report"));
		const auto reportBatch = bob.TakeOutbox();
		CRYPTO_CHECK(reportBatch.size() == 1u);
		picojson::value rv;
		CRYPTO_CHECK(picojson::parse(rv, reportBatch[0]).empty());
		const auto& ro = rv.get<picojson::object>();
		CRYPTO_CHECK(ro.at("type").get<std::string>() == "chat-report");
		CRYPTO_CHECK(ro.at("group").get<std::string>() == group);
		CRYPTO_CHECK(ro.at("from").get<std::string>() == uidA);
		const auto& rMsgs = ro.at("messages").get<picojson::array>();
		CRYPTO_CHECK(rMsgs.size() == 1u);
		const auto& rm0 = rMsgs[0].get<picojson::object>();
		const uint64_t rSeq = static_cast<uint64_t>(rm0.at("seq").get<double>());
		const std::string rText = rm0.at("text").get<std::string>();
		const auto rSig = CC::FromHexFixed<64>(rm0.at("sig").get<std::string>());
		const auto idKeyA = CC::FromHexFixed<32>(keyA1);
		CRYPTO_CHECK(rSeq == 1u && rText == "ggs well played!" && rSig.has_value() && idKeyA.has_value());
		CRYPTO_CHECK(CC::Verify(*idKeyA, *rSig, CC::MessageSigMessage(group, uidA, rSeq, rText)));

		// Step 5: Ignore list atomic persistence in chat-hidden.json.
		CRYPTO_CHECK(!bob.IsHidden(uidA));
		bob.SetHidden(uidA, true);
		CRYPTO_CHECK(bob.IsHidden(uidA));
		CRYPTO_CHECK(std::filesystem::exists(dirB / "chat-hidden.json"));
		{
			ForGloryOnline::ChatClient bobReloaded;
			bobReloaded.ResetForTesting(dirB, uidB);
			CRYPTO_CHECK(bobReloaded.IsHidden(uidA));
		}
		bob.SetHidden(uidA, false);
		CRYPTO_CHECK(!bob.IsHidden(uidA));

		// Step 6: Match group reconnect -> chat-rejoin emitted automatically on hello-ok.
		picojson::object mg;
		mg["type"] = picojson::value("chat-group");
		mg["group"] = picojson::value("mode.direct-2026-12-25-abc");
		mg["kind"] = picojson::value("match");
		mg["you"] = picojson::value(uidA);
		picojson::object mmA, mmB;
		mmA["uid"] = picojson::value(uidA);
		mmA["displayName"] = picojson::value("Alice");
		mmA["connectCode"] = picojson::value("ALIC#1");
		mmA["idKey"] = picojson::value(keyA1);
		mmB["uid"] = picojson::value(uidB);
		mmB["displayName"] = picojson::value("Bob");
		mmB["connectCode"] = picojson::value("BOB#2");
		mmB["idKey"] = picojson::value(keyB1);
		mg["members"] = picojson::value(picojson::array{ picojson::value(mmA), picojson::value(mmB) });
		CRYPTO_CHECK(alice.OnServerMessage(picojson::value(mg).serialize()));
		(void)alice.TakeOutbox();
		alice.OnConnectionLost();
		CRYPTO_CHECK(alice.OnServerMessage(
			R"({"type":"chat-hello-ok","connId":3,"connToken":"cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc","uid":"11111111-1111-4111-8111-111111111111","chatEnabled":true})"));
		const auto rejoinBatch = alice.TakeOutbox();
		CRYPTO_CHECK(rejoinBatch.size() == 1u);
		picojson::value rjv;
		CRYPTO_CHECK(picojson::parse(rjv, rejoinBatch[0]).empty());
		CRYPTO_CHECK(rjv.get<picojson::object>().at("type").get<std::string>() == "chat-rejoin");
		CRYPTO_CHECK(rjv.get<picojson::object>().at("group").get<std::string>() == "mode.direct-2026-12-25-abc");

		alice.Shutdown();
		bob.Shutdown();
		std::filesystem::remove_all(rootTmp, ec);
		std::printf("[PASS] TestTwoPeerChatClientProtocolAndReport\n");
	}

	// 4. Direct CSS chrome & Mockup 03 Z cue helpers (including hostile float safety).
	void TestDirectCssChromeAndMockup03Helpers()
	{
		// Explicit "vs <PEER_CODE>" under "Code: <SELF_CODE>" on Direct CSS.
		CRYPTO_CHECK(Smash4Online::FormatDirectCssHeaderLine2(false, "", "LOC#2") == "vs LOC#2");
		CRYPTO_CHECK(Smash4Online::FormatDirectCssHeaderLine2(true, "Rival", "RIVL#9") == "vs Rival");
		CRYPTO_CHECK(Smash4Online::FormatDirectCssHeaderLine2(true, "", "RIVL#9") == "vs RIVL#9");
		CRYPTO_CHECK(Smash4Online::FormatDirectCssHeaderLine2(false, "", "") == "Direct Ready");

		// High-contrast Direct status pill strings.
		CRYPTO_CHECK(Smash4Online::FormatDirectCssStatusPill(false, "", "LOC#2") == "DIRECT: LOC#2 - START");
		CRYPTO_CHECK(Smash4Online::FormatDirectCssStatusPill(true, "Rival", "RIVL#9") == "PLAYING: Rival - START");
		CRYPTO_CHECK(Smash4Online::FormatDirectCssStatusPill(false, "", "").empty());

		// Lean Tap Z: Color / Hold Z: Disconnect cues (zero stray space before colon; GC vs Pro/GamePad).
		CRYPTO_CHECK(std::strcmp(Smash4Online::CssTapZColorHintText(true), "Tap Z: Color") == 0);
		CRYPTO_CHECK(std::strcmp(Smash4Online::CssTapZColorHintText(false), "Tap ZR: Color") == 0);
		CRYPTO_CHECK(std::strcmp(Smash4Online::CssHoldZHintText(true), "Hold Z: Disconnect") == 0);
		CRYPTO_CHECK(std::strcmp(Smash4Online::CssHoldZHintText(false), "Hold ZR: Disconnect") == 0);
		CRYPTO_CHECK(std::strcmp(Smash4Online::CssDirectZCombinedHintText(true),
			"Tap Z: Color  |  Hold Z: Disconnect") == 0);
		CRYPTO_CHECK(std::strcmp(Smash4Online::CssDirectZCombinedHintText(false),
			"Tap ZR: Color  |  Hold ZR: Disconnect") == 0);

		// Mockup 03 hold-bar fill: suppressed during short-tap (< 12/48), smoothly 0..1 across 12..48, hostile-float safe.
		CRYPTO_CHECK(Smash4Online::ComputeCssHoldZBarFill(0.0f) == 0.0f);
		CRYPTO_CHECK(Smash4Online::ComputeCssHoldZBarFill(11.0f / 48.0f) == 0.0f);
		CRYPTO_CHECK(Smash4Online::ComputeCssHoldZBarFill(12.0f / 48.0f) == 0.0f);
		const float midFill = Smash4Online::ComputeCssHoldZBarFill(30.0f / 48.0f);
		CRYPTO_CHECK(std::fabs(midFill - 0.5f) < 0.001f);
		CRYPTO_CHECK(Smash4Online::ComputeCssHoldZBarFill(1.0f) == 1.0f);
		CRYPTO_CHECK(Smash4Online::ComputeCssHoldZBarFill(std::numeric_limits<float>::quiet_NaN()) == 0.0f);
		CRYPTO_CHECK(Smash4Online::ComputeCssHoldZBarFill(-std::numeric_limits<float>::infinity()) == 0.0f);
		CRYPTO_CHECK(Smash4Online::ComputeCssHoldZBarFill(std::numeric_limits<float>::infinity()) == 1.0f);

		std::printf("[PASS] TestDirectCssChromeAndMockup03Helpers\n");
	}

	// 5. Security hardening regressions:
	//    - Strict 64-hex connToken rejects CRLF header injection, non-hex, and wrong lengths.
	//    - chat-report strictly fits <= 8192 serialized bytes even under worst-case JSON-escaped messages & reason.
	//    - chat-identity.key uses a protected owner-only DACL on Windows and survives exclusive creation checks.
	void TestSecurityHardeningRegressions()
	{
		const auto rootTmp = std::filesystem::temp_directory_path() / "forglory_chat_sec_test";
		const auto dirA = rootTmp / "alice";
		const auto dirB = rootTmp / "bob";
		std::error_code ec;
		std::filesystem::remove_all(rootTmp, ec);
		std::filesystem::create_directories(dirA, ec);
		std::filesystem::create_directories(dirB, ec);

		const std::string uidA = "11111111-1111-4111-8111-111111111111";
		const std::string uidB = "22222222-2222-4222-8222-222222222222";
		const std::string group = "room-HARD-99";

		ForGloryOnline::ChatClient alice;
		ForGloryOnline::ChatClient bob;
		alice.ResetForTesting(dirA, uidA);
		bob.ResetForTesting(dirB, uidB);

		const std::string keyA = alice.IdentityPublicKeyHex();
		const std::string keyB = bob.IdentityPublicKeyHex();
		CRYPTO_CHECK(keyA.size() == 64u && keyB.size() == 64u);

#ifdef _WIN32
		// Verify chat-identity.key has SE_DACL_PROTECTED (owner+SYSTEM DACL, no inherited Users ACE).
		{
			PSECURITY_DESCRIPTOR sd = nullptr;
			const std::wstring wKey = (dirA / "chat-identity.key").wstring();
			const DWORD secRc = ::GetNamedSecurityInfoW(
				wKey.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
				nullptr, nullptr, nullptr, nullptr, &sd);
			CRYPTO_CHECK(secRc == ERROR_SUCCESS && sd != nullptr);
			SECURITY_DESCRIPTOR_CONTROL ctrl = 0;
			DWORD rev = 0;
			CRYPTO_CHECK(::GetSecurityDescriptorControl(sd, &ctrl, &rev) != 0);
			CRYPTO_CHECK((ctrl & SE_DACL_PROTECTED) != 0);
			::LocalFree(sd);
		}
#endif

		// CRLF header injection, short, long, and non-hex connToken must ALL be rejected.
		const std::vector<std::string> badTokens = {
			"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r\nX-Evil: 1",
			"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\nX-Evil: 1",
			"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",   // 63 chars
			"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", // 65 chars
			"zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz",  // non-hex
			""
		};
		for (const auto& tok : badTokens)
		{
			picojson::object h;
			h["type"] = picojson::value("chat-hello-ok");
			h["connId"] = picojson::value(1.0);
			h["connToken"] = picojson::value(tok);
			h["uid"] = picojson::value(uidA);
			h["chatEnabled"] = picojson::value(true);
			CRYPTO_CHECK(alice.OnServerMessage(picojson::value(h).serialize()));
			CRYPTO_CHECK(alice.GetConnTokenForTest().empty());
		}
		CRYPTO_CHECK(alice.GetCounters().dropJson == badTokens.size());

		// Valid 64-hex connToken succeeds and is wiped on Shutdown().
		CRYPTO_CHECK(alice.OnServerMessage(
			R"({"type":"chat-hello-ok","connId":2,"connToken":"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef","uid":"11111111-1111-4111-8111-111111111111","chatEnabled":true})"));
		CRYPTO_CHECK(alice.GetConnTokenForTest().size() == 64u);

		// Worst-case JSON-escaped chat-report (20 max-length 300-byte messages full of quotes +
		// 200-char quote-filled reason > 9.5 KiB unclipped) must strictly trim oldest messages
		// so final serialized JSON is <= 8192 bytes while preserving newest verified messages!
		const CC::Identity fakeAliceId(CC::RandomKey32());
		const CC::GroupKey fakeAliceKx = CC::NewGroupKey();
		const std::string fakeAliceIdHex = CC::ToHex(fakeAliceId.PublicKey());
		const std::string fakeAliceKxHex = CC::ToHex(fakeAliceKx.publicKey);
		const std::string fakeAliceKxSigHex = CC::ToHex(
			fakeAliceId.Sign(CC::KxSigMessage(group, fakeAliceKx.publicKey)));

		auto buildBobGroup = [&](const std::string& kxB, const std::string& sigB) {
			picojson::object mA, mB;
			mA["uid"] = picojson::value(uidA);
			mA["displayName"] = picojson::value("Alice");
			mA["connectCode"] = picojson::value("ALIC#1");
			mA["idKey"] = picojson::value(fakeAliceIdHex);
			mA["kx"] = picojson::value(fakeAliceKxHex);
			mA["kxSig"] = picojson::value(fakeAliceKxSigHex);
			mB["uid"] = picojson::value(uidB);
			mB["displayName"] = picojson::value("Bob");
			mB["connectCode"] = picojson::value("BOB#2");
			mB["idKey"] = picojson::value(keyB);
			mB["kx"] = kxB.empty() ? picojson::value() : picojson::value(kxB);
			mB["kxSig"] = sigB.empty() ? picojson::value() : picojson::value(sigB);
			picojson::object g;
			g["type"] = picojson::value("chat-group");
			g["group"] = picojson::value(group);
			g["kind"] = picojson::value("room");
			g["you"] = picojson::value(uidB);
			g["members"] = picojson::value(picojson::array{ picojson::value(mA), picojson::value(mB) });
			return picojson::value(g).serialize();
		};

		CRYPTO_CHECK(bob.OnServerMessage(buildBobGroup("", "")));
		const auto kB = bob.TakeOutbox();
		CRYPTO_CHECK(kB.size() == 1u);
		picojson::value kvB;
		CRYPTO_CHECK(picojson::parse(kvB, kB[0]).empty());
		const std::string kxBHex = kvB.get<picojson::object>().at("kx").get<std::string>();
		const std::string sigBHex = kvB.get<picojson::object>().at("sig").get<std::string>();
		CRYPTO_CHECK(bob.OnServerMessage(buildBobGroup(kxBHex, sigBHex)));
		(void)bob.TakeOutbox();

		const auto kxBBytes = CC::FromHexFixed<32>(kxBHex);
		CRYPTO_CHECK(kxBBytes.has_value());
		const auto pairAB = CC::PairKey(fakeAliceKx, *kxBBytes, group);
		CRYPTO_CHECK(pairAB.has_value());

		// Send 8 max-length 300-byte control+ASCII raw payloads (each '\x01' escapes to "\u0001" = 6x
		// in JSON, so 8 messages total >15 KiB > 8192B!). Report() MUST drop oldest messages until
		// final serialized JSON strictly fits <= 8192B while preserving newest verified message (seq=8).
		const std::string denseQuotes = std::string(CC::kMaxTextBytes - 1u, '\x01') + "a";
		const auto aadAB = CC::AssociatedData(group, uidA, uidB);
		for (uint64_t seq = 1u; seq <= 8u; ++seq)
		{
			const auto msgSig = fakeAliceId.Sign(CC::MessageSigMessage(group, uidA, seq, denseQuotes));
			const auto pt = CC::EncodePlaintext(seq, msgSig, denseQuotes);
			const auto box = CC::Seal(*pairAB, CC::RandomNonce(), aadAB, pt);
			picojson::object relay;
			relay["type"] = picojson::value("chat-msg");
			relay["group"] = picojson::value(group);
			relay["from"] = picojson::value(uidA);
			relay["box"] = picojson::value(CC::ToHex(box));
			CRYPTO_CHECK(bob.OnServerMessage(picojson::value(relay).serialize()));
		}
		CRYPTO_CHECK(bob.GetCounters().accepted == 8u);

		// Craft an adversarial 200-char quote-filled reason (expands to 400+ bytes in JSON).
		const std::string worstReason(200u, '"');
		CRYPTO_CHECK(bob.Report(uidA, worstReason));
		const auto repOut = bob.TakeOutbox();
		CRYPTO_CHECK(repOut.size() == 1u);
		CRYPTO_CHECK(repOut[0].size() <= 8192u);
		picojson::value repVal;
		CRYPTO_CHECK(picojson::parse(repVal, repOut[0]).empty() && repVal.is<picojson::object>());
		const auto& repArr = repVal.get<picojson::object>().at("messages").get<picojson::array>();
		CRYPTO_CHECK(!repArr.empty() && repArr.size() < 8u);
		CRYPTO_CHECK(static_cast<uint64_t>(repArr.back().get<picojson::object>().at("seq").get<double>()) == 8u);
		for (const auto& entry : repArr)
		{
			const auto& mo = entry.get<picojson::object>();
			const uint64_t rSeq = static_cast<uint64_t>(mo.at("seq").get<double>());
			const std::string rText = mo.at("text").get<std::string>();
			const auto rSig = CC::FromHexFixed<64>(mo.at("sig").get<std::string>());
			CRYPTO_CHECK(rSig.has_value());
			CRYPTO_CHECK(CC::Verify(fakeAliceId.PublicKey(), *rSig, CC::MessageSigMessage(group, uidA, rSeq, rText)));
		}

		alice.Shutdown();
		CRYPTO_CHECK(alice.GetConnTokenForTest().empty());
		CRYPTO_CHECK(!alice.HasActiveGroup());
		bob.Shutdown();
		std::filesystem::remove_all(rootTmp, ec);
		std::printf("[PASS] TestSecurityHardeningRegressions\n");
	}

	void TestV0315ChatDeliveryResilienceAndDiagnostics()
	{
		namespace fs = std::filesystem;
		std::error_code ec;
		const fs::path rootTmp = fs::temp_directory_path() / "forglory_chat_v0315_resilience_test";
		fs::remove_all(rootTmp, ec);
		const fs::path dirA = rootTmp / "alice";
		fs::create_directories(dirA, ec);

		// 1. Uppercase hex UUID from user.json / launcher MUST normalize to lowercase ASCII so
		//    BuildHelloJson(), IsValidUuid(), and chat-group `you` matching never silently reject it.
		const std::string uidUpper = "11111111-1111-4111-8111-1111111111AA";
		const std::string uidLower = "11111111-1111-4111-8111-1111111111aa";
		const std::string uidPeer = "22222222-2222-4222-8222-2222222222bb";
		ForGloryOnline::ChatClient alice;
		alice.Configure(dirA, uidUpper, "pk_test_play_key_0123456789", "http://127.0.0.1:43180",
			"0.3.15-cemu-poyo", /*startTransport=*/false);
		const std::string hello = alice.BuildHelloJson();
		picojson::value hv;
		CRYPTO_CHECK(picojson::parse(hv, hello).empty() && hv.is<picojson::object>());
		const auto& userObj = hv.get<picojson::object>().at("user").get<picojson::object>();
		CRYPTO_CHECK(userObj.at("uid").get<std::string>() == uidLower);

		const std::string keyA = alice.IdentityPublicKeyHex();
		CRYPTO_CHECK(keyA.size() == 64u);
		const CC::Identity peerId(CC::RandomKey32());
		const std::string keyB = CC::ToHex(peerId.PublicKey());

		picojson::object okPkt;
		okPkt["type"] = picojson::value("chat-hello-ok");
		okPkt["connToken"] = picojson::value("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
		CRYPTO_CHECK(alice.OnServerMessage(picojson::value(okPkt).serialize()));
		CRYPTO_CHECK(alice.GetConnTokenForTest().size() == 64u);

		picojson::object mA, mB;
		mA["uid"] = picojson::value(uidLower);
		mA["displayName"] = picojson::value("Alice");
		mA["connectCode"] = picojson::value("ALI#287");
		mA["idKey"] = picojson::value(keyA);
		mA["kx"] = picojson::value();
		mA["kxSig"] = picojson::value();
		mB["uid"] = picojson::value(uidPeer);
		mB["displayName"] = picojson::value("Nep");
		mB["connectCode"] = picojson::value("NEP#24");
		mB["idKey"] = picojson::value(keyB);
		mB["kx"] = picojson::value();
		mB["kxSig"] = picojson::value();
		picojson::object grp;
		grp["type"] = picojson::value("chat-group");
		grp["group"] = picojson::value("room:9W28J5");
		grp["kind"] = picojson::value("room");
		grp["you"] = picojson::value(uidLower);
		grp["members"] = picojson::value(picojson::array{ picojson::value(mA), picojson::value(mB) });
		CRYPTO_CHECK(alice.OnServerMessage(picojson::value(grp).serialize()));
		CRYPTO_CHECK(alice.HasActiveGroup());
		CRYPTO_CHECK(alice.GetCounters().badGroups == 0u);
		const auto firstOut = alice.TakeOutbox();
		CRYPTO_CHECK(firstOut.size() == 1u);

		// 2. Periodic unacked chat-key retry: if the initial chat-key POST dropped, TakeOutbox()
		//    MUST re-emit chat-key after kKeyResendInterval while server has not echoed our kx,
		//    and stop re-emitting once server echoes our kx in chat-group.
		CRYPTO_CHECK(alice.TakeOutbox().empty());
		alice.ExpireKeyResendTimerForTest();
		const auto retryKeyOut = alice.TakeOutbox();
		CRYPTO_CHECK(retryKeyOut.size() == 1u);
		picojson::value keyVal;
		CRYPTO_CHECK(picojson::parse(keyVal, retryKeyOut[0]).empty() && keyVal.is<picojson::object>());
		CRYPTO_CHECK(keyVal.get<picojson::object>().at("type").get<std::string>() == "chat-key");
		const std::string aliceKxHex = keyVal.get<picojson::object>().at("kx").get<std::string>();
		const std::string aliceSigHex = keyVal.get<picojson::object>().at("sig").get<std::string>();

		// Echo alice's kx + peer's kx in chat-group so both can exchange messages.
		const CC::GroupKey peerKx = CC::NewGroupKey();
		const std::string peerKxHex = CC::ToHex(peerKx.publicKey);
		const std::string peerKxSigHex = CC::ToHex(peerId.Sign(CC::KxSigMessage("room:9W28J5", peerKx.publicKey)));
		mA["kx"] = picojson::value(aliceKxHex);
		mA["kxSig"] = picojson::value(aliceSigHex);
		mB["kx"] = picojson::value(peerKxHex);
		mB["kxSig"] = picojson::value(peerKxSigHex);
		grp["members"] = picojson::value(picojson::array{ picojson::value(mA), picojson::value(mB) });
		CRYPTO_CHECK(alice.OnServerMessage(picojson::value(grp).serialize()));
		alice.ExpireKeyResendTimerForTest();
		CRYPTO_CHECK(alice.TakeOutbox().empty());

		// 3. Transient HTTP POST failure MUST requeue outbound chat-send instead of silently dropping it!
		std::vector<std::string> diagLogs;
		alice.SetLogCallback([&](const std::string& line) { diagLogs.push_back(line); });
		CRYPTO_CHECK(alice.Send("Rematch ready?") == ForGloryOnline::ChatClient::SendResult::Sent);
		int sendAttempts = 0;
		std::vector<std::string> delivered;
		// First flush fails transiently -> 0 sent, message stays in outbox!
		const size_t sentAttempt1 = alice.FlushOutboxWithSenderForTest([&](const std::string&) {
			++sendAttempts;
			return false;
		});
		CRYPTO_CHECK(sentAttempt1 == 0u && sendAttempts == 1);
		// Second flush succeeds -> message delivered intact!
		const size_t sentAttempt2 = alice.FlushOutboxWithSenderForTest([&](const std::string& body) {
			++sendAttempts;
			delivered.push_back(body);
			return true;
		});
		CRYPTO_CHECK(sentAttempt2 == 1u && delivered.size() == 1u);
		CRYPTO_CHECK(delivered[0].find("\"chat-send\"") != std::string::npos);

		// 4. Persistent failure (5 consecutive POST failures) drops cleanly with diagnostic log (zero plaintext).
		CRYPTO_CHECK(alice.Send("secret-plaintext-never-logged") == ForGloryOnline::ChatClient::SendResult::Sent);
		for (int attempt = 0; attempt < 5; ++attempt)
		{
			CRYPTO_CHECK(alice.FlushOutboxWithSenderForTest([](const std::string&) { return false; }) == 0u);
		}
		CRYPTO_CHECK(alice.TakeOutbox().empty());
		bool sawDropLog = false;
		for (const auto& l : diagLogs)
		{
			CRYPTO_CHECK(l.find("secret-plaintext-never-logged") == std::string::npos);
			if (l.find("failed POST retries") != std::string::npos)
				sawDropLog = true;
		}
		CRYPTO_CHECK(sawDropLog);

		// 5. Dropped incoming message (unknown sender / missing pair) logs zero-PII diagnostic reason.
		picojson::object badMsg;
		badMsg["type"] = picojson::value("chat-msg");
		badMsg["group"] = picojson::value("room:9W28J5");
		badMsg["from"] = picojson::value("33333333-3333-4333-8333-3333333333cc");
		badMsg["box"] = picojson::value("deadbeef");
		CRYPTO_CHECK(alice.OnServerMessage(picojson::value(badMsg).serialize()));
		CRYPTO_CHECK(alice.GetCounters().dropMember == 1u);
		bool sawDropMemberLog = false;
		for (const auto& l : diagLogs)
		{
			if (l.find("msg_no_pair_or_member") != std::string::npos)
				sawDropMemberLog = true;
		}
		CRYPTO_CHECK(sawDropMemberLog);

		alice.Shutdown();
		fs::remove_all(rootTmp, ec);
		std::printf("[PASS] TestV0315ChatDeliveryResilienceAndDiagnostics\n");
	}

#ifdef _WIN32
	bool SendAllTcp(SOCKET s, const char* data, size_t len)
	{
		size_t sent = 0u;
		while (sent < len)
		{
			const int n = ::send(s, data + sent, static_cast<int>(len - sent), 0);
			if (n <= 0)
				return false;
			sent += static_cast<size_t>(n);
		}
		return true;
	}

	std::string EncodeHttpChunk(std::string_view payload)
	{
		char hexLen[32]{};
		std::snprintf(hexLen, sizeof(hexLen), "%zx\r\n", payload.size());
		std::string out(hexLen);
		out.append(payload.data(), payload.size());
		out.append("\r\n");
		return out;
	}

	bool ReadLoopbackHttpRequest(SOCKET s,
	                             std::string& methodOut,
	                             std::string& pathOut,
	                             std::string& headersLowerOut,
	                             std::string& bodyOut)
	{
		const DWORD rcvTimeoutMs = 5000u;
		::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcvTimeoutMs), sizeof(rcvTimeoutMs));
		std::string raw;
		char buf[1024]{};
		size_t headerEnd = std::string::npos;
		while (headerEnd == std::string::npos && raw.size() < 65536u)
		{
			const int n = ::recv(s, buf, static_cast<int>(sizeof(buf)), 0);
			if (n <= 0)
				return false;
			raw.append(buf, static_cast<size_t>(n));
			headerEnd = raw.find("\r\n\r\n");
		}
		if (headerEnd == std::string::npos)
			return false;

		const std::string headerBlock = raw.substr(0, headerEnd);
		const size_t firstLineEnd = headerBlock.find("\r\n");
		const std::string reqLine = (firstLineEnd == std::string::npos)
			? headerBlock
			: headerBlock.substr(0, firstLineEnd);
		const size_t sp1 = reqLine.find(' ');
		const size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : reqLine.find(' ', sp1 + 1u);
		if (sp1 == std::string::npos || sp2 == std::string::npos)
			return false;
		methodOut = reqLine.substr(0, sp1);
		pathOut = reqLine.substr(sp1 + 1u, sp2 - sp1 - 1u);

		headersLowerOut.clear();
		headersLowerOut.reserve(headerBlock.size());
		for (unsigned char c : headerBlock)
			headersLowerOut.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c));

		size_t contentLen = 0u;
		const std::string clKey = "\r\ncontent-length:";
		const size_t clPos = headersLowerOut.find(clKey);
		if (clPos != std::string::npos)
		{
			size_t valStart = clPos + clKey.size();
			while (valStart < headersLowerOut.size() && headersLowerOut[valStart] == ' ')
				++valStart;
			const size_t valEnd = headersLowerOut.find("\r\n", valStart);
			const std::string lenStr = headersLowerOut.substr(valStart, valEnd - valStart);
			contentLen = static_cast<size_t>(std::strtoull(lenStr.c_str(), nullptr, 10));
		}

		bodyOut = raw.substr(headerEnd + 4u);
		while (bodyOut.size() < contentLen && bodyOut.size() < 65536u)
		{
			const int n = ::recv(s, buf, static_cast<int>(sizeof(buf)), 0);
			if (n <= 0)
				return false;
			bodyOut.append(buf, static_cast<size_t>(n));
		}
		if (bodyOut.size() > contentLen)
			bodyOut.resize(contentLen);
		return true;
	}

	// 7. Real Windows WinHTTP loopback chunked NDJSON streaming regression test:
	//    - Delivers a single < 120 B chunked NDJSON `chat-hello-ok\n` line in < 2000 ms
	//      WITHOUT closing the HTTP connection (proves WinHttpQueryDataAvailable fix;
	//      RED on synchronous WinHttpReadData(2048) without WinHttpQueryDataAvailable).
	//    - Reassembles a `chat-group` NDJSON line split across chunks mid-UTF-8 sequence
	//      and dispatches real WinHTTP `POST /v1/chat/send` (`chat-key`) with X-Chat-Conn-Token.
	//    - Cleanly aborts an idle open stream on Shutdown() in < 2000 ms.
	void TestWinHttpChunkedStreamLoopback()
	{
		namespace fs = std::filesystem;
		using Clock = std::chrono::steady_clock;

		WSADATA wsa{};
		CRYPTO_CHECK(::WSAStartup(MAKEWORD(2, 2), &wsa) == 0);

		SOCKET listenSock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		CRYPTO_CHECK(listenSock != INVALID_SOCKET);

		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
		addr.sin_port = 0;
		CRYPTO_CHECK(::bind(listenSock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
		CRYPTO_CHECK(::listen(listenSock, 8) == 0);

		int addrLen = sizeof(addr);
		CRYPTO_CHECK(::getsockname(listenSock, reinterpret_cast<sockaddr*>(&addr), &addrLen) == 0);
		const uint16_t port = ::ntohs(addr.sin_port);
		CRYPTO_CHECK(port != 0u);

		std::error_code ec;
		const fs::path rootTmp = fs::temp_directory_path() / "forglory_chat_winhttp_loopback_test";
		fs::remove_all(rootTmp, ec);
		const fs::path dirA = rootTmp / "alice";
		fs::create_directories(dirA, ec);

		const std::string uidA = "11111111-1111-4111-8111-111111111111";
		const std::string uidB = "22222222-2222-4222-8222-222222222222";
		const std::string kExpectedToken = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
		const std::string kExpectedUtf8Name = "Neko\xE3\x81\xAD\xE3\x81\x93"; // "Neko" + 2 3-byte UTF-8 chars

		ForGloryOnline::ChatClient alice;
		alice.ResetForTesting(dirA, uidA);
		const std::string keyA = alice.IdentityPublicKeyHex();
		CRYPTO_CHECK(keyA.size() == 64u);
		const CC::Identity peerId(CC::RandomKey32());
		const std::string keyB = CC::ToHex(peerId.PublicKey());

		// Single small < 120 B NDJSON hello-ok line sent over chunked transfer without closing.
		const std::string helloOkLine =
			std::string(R"({"type":"chat-hello-ok","connToken":")") + kExpectedToken + "\"}\n";
		CRYPTO_CHECK(helloOkLine.size() < 120u);

		// Build a chat-group NDJSON line containing multi-byte UTF-8 that we will split across chunks.
		picojson::object mA, mB;
		mA["uid"] = picojson::value(uidA);
		mA["displayName"] = picojson::value("Alice");
		mA["connectCode"] = picojson::value("ALIC#1");
		mA["idKey"] = picojson::value(keyA);
		mA["kx"] = picojson::value();
		mA["kxSig"] = picojson::value();
		mB["uid"] = picojson::value(uidB);
		mB["displayName"] = picojson::value(kExpectedUtf8Name);
		mB["connectCode"] = picojson::value("NEKO#2");
		mB["idKey"] = picojson::value(keyB);
		mB["kx"] = picojson::value();
		mB["kxSig"] = picojson::value();
		picojson::object grp;
		grp["type"] = picojson::value("chat-group");
		grp["group"] = picojson::value("room-LOOP-1");
		grp["kind"] = picojson::value("room");
		grp["you"] = picojson::value(uidA);
		grp["members"] = picojson::value(picojson::array{ picojson::value(mA), picojson::value(mB) });
		const std::string groupLine = picojson::value(grp).serialize() + "\n";

		std::atomic<bool> serverStop{ false };
		std::atomic<bool> stage2Ready{ false };
		std::atomic<bool> streamHelloValid{ false };
		std::atomic<bool> streamStillOpenAtStage2{ false };
		std::mutex sendMtx;
		std::vector<std::string> sendBodies;
		bool sendTokenMatched = false;

		std::thread serverThread([&]() {
			std::vector<std::thread> workers;
			while (!serverStop.load(std::memory_order_acquire))
			{
				fd_set readSet{};
				FD_ZERO(&readSet);
				FD_SET(listenSock, &readSet);
				timeval tv{};
				tv.tv_sec = 0;
				tv.tv_usec = 50000; // 50 ms
				const int ready = ::select(0, &readSet, nullptr, nullptr, &tv);
				if (ready <= 0)
					continue;
				SOCKET clientSock = ::accept(listenSock, nullptr, nullptr);
				if (clientSock == INVALID_SOCKET)
					continue;
				workers.emplace_back([&, clientSock]() {
					std::string method, path, headersLower, body;
					if (!ReadLoopbackHttpRequest(clientSock, method, path, headersLower, body))
					{
						::closesocket(clientSock);
						return;
					}
					if (method == "POST" && path == "/v1/chat/stream")
					{
						if (body.find("\"type\":\"hello\"") != std::string::npos &&
						    body.find(keyA) != std::string::npos)
						{
							streamHelloValid.store(true, std::memory_order_release);
						}
						const std::string respHdr =
							"HTTP/1.1 200 OK\r\n"
							"Content-Type: application/x-ndjson\r\n"
							"Cache-Control: no-store\r\n"
							"Transfer-Encoding: chunked\r\n"
							"\r\n";
						const std::string firstChunk = EncodeHttpChunk(helloOkLine);
						if (!SendAllTcp(clientSock, respHdr.data(), respHdr.size()) ||
						    !SendAllTcp(clientSock, firstChunk.data(), firstChunk.size()))
						{
							::closesocket(clientSock);
							return;
						}

						// Keep the TCP connection open without sending more bytes until main thread
						// confirms chat-hello-ok arrived (or times out).
						while (!stage2Ready.load(std::memory_order_acquire) &&
						       !serverStop.load(std::memory_order_acquire))
						{
							std::this_thread::sleep_for(std::chrono::milliseconds(10));
						}

						if (stage2Ready.load(std::memory_order_acquire) &&
						    !serverStop.load(std::memory_order_acquire))
						{
							// Split groupLine right in the middle of the 3-byte UTF-8 sequence \xE3\x81\xAD.
							const size_t utf8Pos = groupLine.find("\xE3\x81\xAD");
							const size_t split1 = (utf8Pos != std::string::npos) ? (utf8Pos + 1u) : (groupLine.size() / 3u);
							const size_t split2 = std::min(groupLine.size(), split1 + 5u);
							const std::string c1 = EncodeHttpChunk(std::string_view(groupLine).substr(0u, split1));
							const std::string c2 = EncodeHttpChunk(std::string_view(groupLine).substr(split1, split2 - split1));
							const std::string c3 = EncodeHttpChunk(std::string_view(groupLine).substr(split2));
							const std::string cPing = EncodeHttpChunk("{\"type\":\"ping\"}\n");
							bool ok = SendAllTcp(clientSock, c1.data(), c1.size());
							std::this_thread::sleep_for(std::chrono::milliseconds(15));
							ok = ok && SendAllTcp(clientSock, c2.data(), c2.size());
							std::this_thread::sleep_for(std::chrono::milliseconds(15));
							ok = ok && SendAllTcp(clientSock, c3.data(), c3.size());
							ok = ok && SendAllTcp(clientSock, cPing.data(), cPing.size());
							if (ok)
								streamStillOpenAtStage2.store(true, std::memory_order_release);
						}

						// Hold stream open with no EOF until test Shutdown() finishes.
						while (!serverStop.load(std::memory_order_acquire))
							std::this_thread::sleep_for(std::chrono::milliseconds(15));
						::closesocket(clientSock);
						return;
					}
					if (method == "POST" && path == "/v1/chat/send")
					{
						{
							std::lock_guard lk(sendMtx);
							if (headersLower.find("x-chat-conn-token: " + kExpectedToken) != std::string::npos)
								sendTokenMatched = true;
							sendBodies.push_back(body);
						}
						const std::string ok204 =
							"HTTP/1.1 204 No Content\r\n"
							"Content-Length: 0\r\n"
							"Connection: close\r\n"
							"\r\n";
						(void)SendAllTcp(clientSock, ok204.data(), ok204.size());
						::closesocket(clientSock);
						return;
					}
					const std::string notFound =
						"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
					(void)SendAllTcp(clientSock, notFound.data(), notFound.size());
					::closesocket(clientSock);
				});
			}
			for (auto& t : workers)
			{
				if (t.joinable())
					t.join();
			}
		});

		const std::string baseUrl = "http://127.0.0.1:" + std::to_string(port);
		alice.Configure(dirA, uidA, "pk_loopback_stream_test", baseUrl, "0.3.15-cemu-poyo", /*startTransport=*/true);

		// Stage 1: Single < 120 B chunked chat-hello-ok\n MUST arrive in < 2000 ms without EOF!
		const auto stage1Start = Clock::now();
		bool gotHelloOk = false;
		while (Clock::now() - stage1Start < std::chrono::milliseconds(2000))
		{
			if (alice.GetConnTokenForTest() == kExpectedToken)
			{
				gotHelloOk = true;
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		const auto stage1ElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - stage1Start).count();

		if (!gotHelloOk)
		{
			std::fprintf(stderr,
				"WinHTTP loopback RED: <120B chunked chat-hello-ok was NOT delivered within 2000ms "
				"(elapsed=%lldms, tokenLen=%zu, helloReqValid=%d)\n",
				static_cast<long long>(stage1ElapsedMs),
				alice.GetConnTokenForTest().size(),
				streamHelloValid.load() ? 1 : 0);
			alice.Shutdown();
			serverStop.store(true, std::memory_order_release);
			if (serverThread.joinable())
				serverThread.join();
			::closesocket(listenSock);
			::WSACleanup();
			fs::remove_all(rootTmp, ec);
			CRYPTO_CHECK(gotHelloOk);
		}
		CRYPTO_CHECK(streamHelloValid.load(std::memory_order_acquire));

		// Stage 2: Send split-chunk UTF-8 chat-group + ping while stream stays open,
		// and assert member UTF-8 displayName reassembles intact + real WinHTTP POST /v1/chat/send delivers chat-key.
		stage2Ready.store(true, std::memory_order_release);
		const auto stage2Start = Clock::now();
		bool gotGroupAndKeySend = false;
		while (Clock::now() - stage2Start < std::chrono::milliseconds(2000))
		{
			bool hasKeySend = false;
			{
				std::lock_guard lk(sendMtx);
				for (const auto& b : sendBodies)
				{
					if (b.find("\"type\":\"chat-key\"") != std::string::npos)
					{
						hasKeySend = true;
						break;
					}
				}
			}
			if (alice.HasActiveGroup() && hasKeySend)
			{
				gotGroupAndKeySend = true;
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		CRYPTO_CHECK(gotGroupAndKeySend);
		CRYPTO_CHECK(streamStillOpenAtStage2.load(std::memory_order_acquire));
		{
			std::lock_guard lk(sendMtx);
			CRYPTO_CHECK(sendTokenMatched);
		}
		bool viewChanged = false;
		const auto view = alice.GetView(0u, viewChanged);
		CRYPTO_CHECK(view.active && view.isRoom && view.code == "LOOP");
		bool foundUtf8Peer = false;
		for (const auto& m : view.members)
		{
			if (m.uid == uidB)
			{
				CRYPTO_CHECK(m.name == kExpectedUtf8Name);
				foundUtf8Peer = true;
			}
		}
		CRYPTO_CHECK(foundUtf8Peer);

		// Stage 3: Shutdown() MUST wake the blocked stream read promptly (< 2000 ms) while socket is still open.
		const auto shutdownStart = Clock::now();
		alice.Shutdown();
		const auto shutdownMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - shutdownStart).count();
		CRYPTO_CHECK(shutdownMs < 2000);

		serverStop.store(true, std::memory_order_release);
		if (serverThread.joinable())
			serverThread.join();
		::closesocket(listenSock);
		::WSACleanup();
		fs::remove_all(rootTmp, ec);
		std::printf("[PASS] TestWinHttpChunkedStreamLoopback (helloOk=%lldms, shutdown=%lldms)\n",
			static_cast<long long>(stage1ElapsedMs),
			static_cast<long long>(shutdownMs));
	}
#endif

	// 8. Post-set Ranked chat grace window (#361): match-ID keying, E2EE GG exchange during grace,
	//    immediate leave on search/disconnect, zero cross-opponent leak, and deterministic expiry.
	void TestPostSetRankedChatGraceAndZeroCrossOpponentLeak()
	{
		const auto rootTmp = std::filesystem::temp_directory_path() / "forglory_postset_ranked_chat_test";
		const auto dirA = rootTmp / "alice";
		const auto dirB = rootTmp / "bob";
		const auto dirC = rootTmp / "charlie";
		std::error_code ec;
		std::filesystem::remove_all(rootTmp, ec);
		std::filesystem::create_directories(dirA, ec);
		std::filesystem::create_directories(dirB, ec);
		std::filesystem::create_directories(dirC, ec);

		const std::string uidA = "11111111-1111-4111-8111-111111111111";
		const std::string uidB = "22222222-2222-4222-8222-222222222222";
		const std::string uidC = "33333333-3333-4333-8333-333333333333";
		const std::string match1 = "m-361-1111222233334444";
		const std::string match2 = "m-362-5555666677778888";

		ForGloryOnline::ChatClient alice, bob, charlie;
		alice.ResetForTesting(dirA, uidA);
		bob.ResetForTesting(dirB, uidB);
		charlie.ResetForTesting(dirC, uidC);

		const std::string keyA = alice.IdentityPublicKeyHex();
		const std::string keyB = bob.IdentityPublicKeyHex();
		const std::string keyC = charlie.IdentityPublicKeyHex();

		CRYPTO_CHECK(alice.OnServerMessage(
			R"({"type":"chat-hello-ok","connId":1,"connToken":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","uid":"11111111-1111-4111-8111-111111111111","chatEnabled":true})"));
		CRYPTO_CHECK(bob.OnServerMessage(
			R"({"type":"chat-hello-ok","connId":2,"connToken":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb","uid":"22222222-2222-4222-8222-222222222222","chatEnabled":true})"));
		CRYPTO_CHECK(charlie.OnServerMessage(
			R"({"type":"chat-hello-ok","connId":3,"connToken":"cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc","uid":"33333333-3333-4333-8333-333333333333","chatEnabled":true})"));

		auto makePairGroupJson = [&](const std::string& group, const std::string& kind,
		                             const std::string& you,
		                             const std::string& u1, const std::string& n1, const std::string& c1,
		                             const std::string& ik1, const std::string& kx1, const std::string& s1,
		                             const std::string& u2, const std::string& n2, const std::string& c2,
		                             const std::string& ik2, const std::string& kx2, const std::string& s2) {
			picojson::object m1, m2;
			m1["uid"] = picojson::value(u1);
			m1["displayName"] = picojson::value(n1);
			m1["connectCode"] = picojson::value(c1);
			m1["idKey"] = picojson::value(ik1);
			m1["kx"] = kx1.empty() ? picojson::value() : picojson::value(kx1);
			m1["kxSig"] = s1.empty() ? picojson::value() : picojson::value(s1);

			m2["uid"] = picojson::value(u2);
			m2["displayName"] = picojson::value(n2);
			m2["connectCode"] = picojson::value(c2);
			m2["idKey"] = picojson::value(ik2);
			m2["kx"] = kx2.empty() ? picojson::value() : picojson::value(kx2);
			m2["kxSig"] = s2.empty() ? picojson::value() : picojson::value(s2);

			picojson::object g;
			g["type"] = picojson::value("chat-group");
			g["group"] = picojson::value(group);
			g["kind"] = picojson::value(kind);
			g["you"] = picojson::value(you);
			g["members"] = picojson::value(picojson::array{ picojson::value(m1), picojson::value(m2) });
			return picojson::value(g).serialize();
		};

		// Room groups must reject BeginPostSetGrace.
		CRYPTO_CHECK(alice.OnServerMessage(makePairGroupJson(
			"room-ABCD-1", "room", uidA, uidA, "Alice", "ALIC#1", keyA, "", "",
			uidB, "Bob", "BOB#2", keyB, "", "")));
		CRYPTO_CHECK(!alice.BeginPostSetGrace("room-ABCD-1", std::chrono::seconds(60)));
		CRYPTO_CHECK(!alice.HasActiveMatchGroup());
		(void)alice.TakeOutbox();

		// Enter Ranked match1 and establish E2EE keys between Alice and Bob.
		CRYPTO_CHECK(alice.OnServerMessage(makePairGroupJson(
			match1, "match", uidA, uidA, "Alice", "ALIC#1", keyA, "", "",
			uidB, "Bob", "BOB#2", keyB, "", "")));
		CRYPTO_CHECK(bob.OnServerMessage(makePairGroupJson(
			match1, "match", uidB, uidA, "Alice", "ALIC#1", keyA, "", "",
			uidB, "Bob", "BOB#2", keyB, "", "")));
		const auto kOutA = alice.TakeOutbox();
		const auto kOutB = bob.TakeOutbox();
		CRYPTO_CHECK(kOutA.size() == 1u && kOutB.size() == 1u);
		picojson::value kvA, kvB;
		CRYPTO_CHECK(picojson::parse(kvA, kOutA[0]).empty() && picojson::parse(kvB, kOutB[0]).empty());
		const std::string kxA = kvA.get<picojson::object>().at("kx").get<std::string>();
		const std::string sigA = kvA.get<picojson::object>().at("sig").get<std::string>();
		const std::string kxB = kvB.get<picojson::object>().at("kx").get<std::string>();
		const std::string sigB = kvB.get<picojson::object>().at("sig").get<std::string>();
		CRYPTO_CHECK(alice.OnServerMessage(makePairGroupJson(
			match1, "match", uidA, uidA, "Alice", "ALIC#1", keyA, kxA, sigA,
			uidB, "Bob", "BOB#2", keyB, kxB, sigB)));
		CRYPTO_CHECK(bob.OnServerMessage(makePairGroupJson(
			match1, "match", uidB, uidA, "Alice", "ALIC#1", keyA, kxA, sigA,
			uidB, "Bob", "BOB#2", keyB, kxB, sigB)));
		CRYPTO_CHECK(alice.TakeOutbox().empty() && bob.TakeOutbox().empty());

		// Arm post-set grace strictly keyed to match1.
		CRYPTO_CHECK(!alice.BeginPostSetGrace("", std::chrono::seconds(60)));
		CRYPTO_CHECK(!alice.BeginPostSetGrace(match2, std::chrono::seconds(60)));
		CRYPTO_CHECK(!alice.BeginPostSetGrace(match1, std::chrono::seconds(0)));
		CRYPTO_CHECK(alice.BeginPostSetGrace(match1, std::chrono::seconds(60)));
		CRYPTO_CHECK(bob.BeginPostSetGrace(match1, std::chrono::seconds(60)));
		CRYPTO_CHECK(alice.HasActiveMatchGroup(match1));
		CRYPTO_CHECK(!alice.HasActiveMatchGroup(match2));
		CRYPTO_CHECK(alice.IsPostSetGraceActive(match1));
		CRYPTO_CHECK(!alice.IsPostSetGraceActive(match2));

		// Exchange E2EE GGs during post-set grace.
		CRYPTO_CHECK(alice.Send("GGs! Nice Fox!") == ForGloryOnline::ChatClient::SendResult::Sent);
		const auto ggOutA = alice.TakeOutbox();
		CRYPTO_CHECK(ggOutA.size() == 1u);
		picojson::value svA;
		CRYPTO_CHECK(picojson::parse(svA, ggOutA[0]).empty());
		const std::string boxAtoB = svA.get<picojson::object>().at("boxes").get<picojson::object>().at(uidB).get<std::string>();
		picojson::object relayAtoB;
		relayAtoB["type"] = picojson::value("chat-msg");
		relayAtoB["group"] = picojson::value(match1);
		relayAtoB["from"] = picojson::value(uidA);
		relayAtoB["box"] = picojson::value(boxAtoB);
		CRYPTO_CHECK(bob.OnServerMessage(picojson::value(relayAtoB).serialize()));

		bool changed = false;
		const auto bobView = bob.GetView(0u, changed);
		CRYPTO_CHECK(bobView.active && bobView.recentLines.size() == 1u &&
		             bobView.recentLines[0].text == "GGs! Nice Fox!");

		// Bob replies "ggs gl next" -> we hold the wire box to simulate a delayed packet arriving
		// after Alice starts a new Ranked search and matches with Charlie!
		CRYPTO_CHECK(bob.Send("ggs gl next") == ForGloryOnline::ChatClient::SendResult::Sent);
		const auto ggOutB = bob.TakeOutbox();
		CRYPTO_CHECK(ggOutB.size() == 1u);
		picojson::value svB;
		CRYPTO_CHECK(picojson::parse(svB, ggOutB[0]).empty());
		const std::string boxBtoA = svB.get<picojson::object>().at("boxes").get<picojson::object>().at(uidA).get<std::string>();
		picojson::object relayBtoA;
		relayBtoA["type"] = picojson::value("chat-msg");
		relayBtoA["group"] = picojson::value(match1);
		relayBtoA["from"] = picojson::value(uidB);
		relayBtoA["box"] = picojson::value(boxBtoA);
		const std::string delayedBobMsg = picojson::value(relayBtoA).serialize();

		// Alice starts a new Ranked search -> LeaveMatchGroup immediately queues chat-leave and wipes state.
		alice.LeaveMatchGroup();
		CRYPTO_CHECK(!alice.HasActiveGroup());
		CRYPTO_CHECK(!alice.IsPostSetGraceActive());
		const auto leaveOutA = alice.TakeOutbox();
		CRYPTO_CHECK(leaveOutA.size() == 1u);
		picojson::value lvA;
		CRYPTO_CHECK(picojson::parse(lvA, leaveOutA[0]).empty());
		CRYPTO_CHECK(lvA.get<picojson::object>().at("type").get<std::string>() == "chat-leave");
		CRYPTO_CHECK(lvA.get<picojson::object>().at("group").get<std::string>() == match1);

		// Alice matches with Charlie in match2; delayed match1 message from Bob MUST be dropped with zero leak!
		CRYPTO_CHECK(alice.OnServerMessage(makePairGroupJson(
			match2, "match", uidA, uidA, "Alice", "ALIC#1", keyA, "", "",
			uidC, "Charlie", "CHAR#3", keyC, "", "")));
		(void)alice.TakeOutbox();
		const uint64_t dropsBefore = alice.GetCounters().dropMember;
		CRYPTO_CHECK(alice.OnServerMessage(delayedBobMsg));
		CRYPTO_CHECK(alice.GetCounters().dropMember == dropsBefore + 1u);
		const auto aliceM2View = alice.GetView(0u, changed);
		CRYPTO_CHECK(aliceM2View.active && aliceM2View.recentLines.empty());

		// Bob's post-set grace timer expires -> queues chat-leave, wipes keys/lines, and refuses sends.
		bob.ExpirePostSetGraceTimerForTest();
		CRYPTO_CHECK(!bob.HasActiveGroup());
		CRYPTO_CHECK(!bob.IsPostSetGraceActive());
		CRYPTO_CHECK(bob.TickPostSetGrace());
		const auto expOutB = bob.TakeOutbox();
		CRYPTO_CHECK(expOutB.size() == 1u);
		picojson::value lvB;
		CRYPTO_CHECK(picojson::parse(lvB, expOutB[0]).empty());
		CRYPTO_CHECK(lvB.get<picojson::object>().at("type").get<std::string>() == "chat-leave");
		CRYPTO_CHECK(lvB.get<picojson::object>().at("group").get<std::string>() == match1);
		CRYPTO_CHECK(bob.Send("too late") == ForGloryOnline::ChatClient::SendResult::NoGroup);
		const auto bobAfterExp = bob.GetView(0u, changed);
		CRYPTO_CHECK(!bobAfterExp.active && bobAfterExp.recentLines.empty());

		// Connection loss after grace expiry must NOT queue a stale chat-rejoin.
		CRYPTO_CHECK(charlie.OnServerMessage(makePairGroupJson(
			match2, "match", uidC, uidA, "Alice", "ALIC#1", keyA, "", "",
			uidC, "Charlie", "CHAR#3", keyC, "", "")));
		(void)charlie.TakeOutbox();
		CRYPTO_CHECK(charlie.BeginPostSetGrace(match2, std::chrono::seconds(60)));
		charlie.ExpirePostSetGraceTimerForTest();
		charlie.OnConnectionLost();
		CRYPTO_CHECK(!charlie.HasActiveGroup());
		CRYPTO_CHECK(charlie.OnServerMessage(
			R"({"type":"chat-hello-ok","connId":4,"connToken":"dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd","uid":"33333333-3333-4333-8333-333333333333","chatEnabled":true})"));
		CRYPTO_CHECK(charlie.TakeOutbox().empty());

		std::filesystem::remove_all(rootTmp, ec);
		std::printf("[PASS] TestPostSetRankedChatGraceAndZeroCrossOpponentLeak\n");
	}

	void TestEightMemberRoomChatForRoomWatch()
	{
		namespace fs = std::filesystem;
		std::error_code ec;
		const fs::path rootTmp = fs::temp_directory_path(ec) / "4glory_chat_8p_roomwatch_test";
		fs::remove_all(rootTmp, ec);

		struct Peer
		{
			std::string uid;
			std::string name;
			std::string code;
			ForGloryOnline::ChatClient client;
			std::string idKeyHex;
			std::string kxHex;
			std::string kxSigHex;
		};
		std::array<Peer, 8> peers;
		for (int i = 0; i < 8; ++i)
		{
			char uidBuf[40]{};
			std::snprintf(uidBuf, sizeof(uidBuf), "00000000-0000-4000-8000-%012d", i + 1);
			peers[i].uid = uidBuf;
			peers[i].name = (i < 4) ? ("Fighter" + std::to_string(i + 1)) : ("Watcher" + std::to_string(i + 1));
			peers[i].code = "RW8#" + std::to_string(100 + i);
			const fs::path pdir = rootTmp / ("p" + std::to_string(i));
			fs::create_directories(pdir, ec);
			peers[i].client.Configure(pdir, peers[i].uid, "pk_test_000000000000000000000000", "https://4glory.gg", "0.3.31", false);
			peers[i].idKeyHex = peers[i].client.IdentityPublicKeyHex();
			CRYPTO_CHECK(peers[i].idKeyHex.size() == 64u);
			CRYPTO_CHECK(peers[i].client.OnServerMessage(
				R"({"type":"chat-hello-ok","connToken":"00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff","chatEnabled":true})"));
		}

		auto buildGroupJson = [&](int forIdx, bool withKx) {
			picojson::object o;
			o["type"] = picojson::value("chat-group");
			o["group"] = picojson::value("room-RW8P-1");
			o["kind"] = picojson::value("room");
			o["you"] = picojson::value(peers[forIdx].uid);
			picojson::array arr;
			for (int j = 0; j < 8; ++j)
			{
				picojson::object m;
				m["uid"] = picojson::value(peers[j].uid);
				m["displayName"] = picojson::value(peers[j].name);
				m["connectCode"] = picojson::value(peers[j].code);
				m["idKey"] = picojson::value(peers[j].idKeyHex);
				m["kx"] = withKx ? picojson::value(peers[j].kxHex) : picojson::value();
				m["kxSig"] = withKx ? picojson::value(peers[j].kxSigHex) : picojson::value();
				arr.emplace_back(std::move(m));
			}
			o["members"] = picojson::value(std::move(arr));
			return picojson::value(std::move(o)).serialize();
		};

		// 1. All 8 room members join shared room chat group and publish signed kx keys.
		for (int i = 0; i < 8; ++i)
		{
			CRYPTO_CHECK(peers[i].client.OnServerMessage(buildGroupJson(i, false)));
			const auto out = peers[i].client.TakeOutbox();
			CRYPTO_CHECK(out.size() == 1u);
			picojson::value kv;
			CRYPTO_CHECK(picojson::parse(kv, out[0]).empty() && kv.is<picojson::object>());
			const auto& ko = kv.get<picojson::object>();
			CRYPTO_CHECK(ko.at("type").get<std::string>() == "chat-key");
			peers[i].kxHex = ko.at("kx").get<std::string>();
			peers[i].kxSigHex = ko.at("sig").get<std::string>();
			CRYPTO_CHECK(peers[i].kxHex.size() == 64u && peers[i].kxSigHex.size() == 128u);
		}
		for (int i = 0; i < 8; ++i)
		{
			CRYPTO_CHECK(peers[i].client.OnServerMessage(buildGroupJson(i, true)));
			CRYPTO_CHECK(peers[i].client.TakeOutbox().empty());
		}

		// 2. Sit-out RoomWatch member #8 (slot 7) sends a message -> active fighter #1 (slot 0) decrypts it!
		CRYPTO_CHECK(peers[7].client.Send("nice spike from the bench!") == ForGloryOnline::ChatClient::SendResult::Sent);
		const auto sendBatch = peers[7].client.TakeOutbox();
		CRYPTO_CHECK(sendBatch.size() == 1u);
		picojson::value sentVal;
		CRYPTO_CHECK(picojson::parse(sentVal, sendBatch[0]).empty() && sentVal.is<picojson::object>());
		const auto& boxes = sentVal.get<picojson::object>().at("boxes").get<picojson::object>();
		CRYPTO_CHECK(boxes.size() == 7u);
		const std::string boxForP1 = boxes.at(peers[0].uid).get<std::string>();

		picojson::object relayMsg;
		relayMsg["type"] = picojson::value("chat-msg");
		relayMsg["group"] = picojson::value("room-RW8P-1");
		relayMsg["from"] = picojson::value(peers[7].uid);
		relayMsg["box"] = picojson::value(boxForP1);
		CRYPTO_CHECK(peers[0].client.OnServerMessage(picojson::value(std::move(relayMsg)).serialize()));

		bool changed = false;
		const auto p1View = peers[0].client.GetView(0u, changed);
		CRYPTO_CHECK(p1View.active && p1View.isRoom && p1View.members.size() == 8u);
		for (const auto& mv : p1View.members)
			CRYPTO_CHECK(mv.color >= 0 && mv.color < 4);
		bool foundWatcherLine = false;
		for (const auto& ln : p1View.recentLines)
		{
			if (ln.text == "nice spike from the bench!" && ln.uid == peers[7].uid)
				foundWatcherLine = true;
		}
		CRYPTO_CHECK(foundWatcherLine);

		for (auto& p : peers)
			p.client.Shutdown();
		fs::remove_all(rootTmp, ec);
		std::printf("[PASS] TestEightMemberRoomChatForRoomWatch (8/8 room members E2EE verified)\n");
	}

	void TestStaffBadgeWireValidationAndMessagePropagation()
	{
		namespace fs = std::filesystem;
		using ForGloryOnline::ChatClient;
		std::error_code ec;
		const fs::path rootTmp = fs::temp_directory_path() / "forglory_chat_staff_badge_test";
		fs::remove_all(rootTmp, ec);

		ChatClient ownerClient;
		ChatClient peerClient;
		const std::string ownerUid = "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa";
		const std::string peerUid = "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb";
		ownerClient.ResetForTesting(rootTmp / "owner", ownerUid);
		peerClient.ResetForTesting(rootTmp / "peer", peerUid);
		auto sendHelloOk = [](ChatClient& c, const std::string& uid) {
			picojson::object h;
			h["type"] = picojson::value("chat-hello-ok");
			h["connId"] = picojson::value(1.0);
			h["connToken"] = picojson::value(std::string(64u, 'a'));
			h["uid"] = picojson::value(uid);
			h["chatEnabled"] = picojson::value(true);
			CRYPTO_CHECK(c.OnServerMessage(picojson::value(std::move(h)).serialize()));
		};
		sendHelloOk(ownerClient, ownerUid);
		sendHelloOk(peerClient, peerUid);

		const std::string ownerIdKey = ownerClient.IdentityPublicKeyHex();
		const std::string peerIdKey = peerClient.IdentityPublicKeyHex();
		CRYPTO_CHECK(ownerIdKey.size() == 64u && peerIdKey.size() == 64u);

		// Build a chat-group where Owner has opted in (`staffBadge: "owner"`), while a spoofed/invalid
		// badge string on peer is sanitized to empty!
		auto buildGroup = [&](const std::string& you,
		                      const std::string& ownerKx, const std::string& ownerSig,
		                      const std::string& peerKx, const std::string& peerSig) {
			picojson::object m1;
			m1["uid"] = picojson::value(ownerUid);
			m1["displayName"] = picojson::value("Clark");
			m1["connectCode"] = picojson::value("CLRK#1");
			m1["idKey"] = picojson::value(ownerIdKey);
			m1["staffBadge"] = picojson::value("owner");
			if (!ownerKx.empty()) { m1["kx"] = picojson::value(ownerKx); m1["kxSig"] = picojson::value(ownerSig); }

			picojson::object m2;
			m2["uid"] = picojson::value(peerUid);
			m2["displayName"] = picojson::value("Rival");
			m2["connectCode"] = picojson::value("RIVL#2");
			m2["idKey"] = picojson::value(peerIdKey);
			m2["staffBadge"] = picojson::value("superadmin-spoof");
			if (!peerKx.empty()) { m2["kx"] = picojson::value(peerKx); m2["kxSig"] = picojson::value(peerSig); }

			picojson::array members;
			members.emplace_back(std::move(m1));
			members.emplace_back(std::move(m2));
			picojson::object g;
			g["type"] = picojson::value("chat-group");
			g["group"] = picojson::value("match-staff-badge-1");
			g["kind"] = picojson::value("match");
			g["you"] = picojson::value(you);
			g["members"] = picojson::value(std::move(members));
			return picojson::value(std::move(g)).serialize();
		};

		CRYPTO_CHECK(ownerClient.OnServerMessage(buildGroup(ownerUid, "", "", "", "")));
		CRYPTO_CHECK(peerClient.OnServerMessage(buildGroup(peerUid, "", "", "", "")));

		auto extractKx = [](ChatClient& c) -> std::pair<std::string, std::string> {
			for (const auto& raw : c.TakeOutbox())
			{
				picojson::value v;
				if (picojson::parse(v, raw).empty() && v.is<picojson::object>())
				{
					const auto& o = v.get<picojson::object>();
					if (o.count("type") && o.at("type").get<std::string>() == "chat-key")
						return { o.at("kx").get<std::string>(), o.at("sig").get<std::string>() };
				}
			}
			return {};
		};
		const auto [oKx, oSig] = extractKx(ownerClient);
		const auto [pKx, pSig] = extractKx(peerClient);
		CRYPTO_CHECK(oKx.size() == 64u && pKx.size() == 64u);

		CRYPTO_CHECK(ownerClient.OnServerMessage(buildGroup(ownerUid, oKx, oSig, pKx, pSig)));
		CRYPTO_CHECK(peerClient.OnServerMessage(buildGroup(peerUid, oKx, oSig, pKx, pSig)));

		CRYPTO_CHECK(ownerClient.Send("ggs!") == ChatClient::SendResult::Sent);
		std::string boxForPeer;
		for (const auto& raw : ownerClient.TakeOutbox())
		{
			picojson::value v;
			if (picojson::parse(v, raw).empty() && v.is<picojson::object>())
			{
				const auto& o = v.get<picojson::object>();
				if (o.count("type") && o.at("type").get<std::string>() == "chat-send")
					boxForPeer = o.at("boxes").get<picojson::object>().at(peerUid).get<std::string>();
			}
		}
		CRYPTO_CHECK(!boxForPeer.empty());

		picojson::object relay;
		relay["type"] = picojson::value("chat-msg");
		relay["group"] = picojson::value("match-staff-badge-1");
		relay["from"] = picojson::value(ownerUid);
		relay["box"] = picojson::value(boxForPeer);
		CRYPTO_CHECK(peerClient.OnServerMessage(picojson::value(std::move(relay)).serialize()));

		bool changed = false;
		const auto peerView = peerClient.GetView(0u, changed);
		CRYPTO_CHECK(peerView.members.size() == 2u);
		CRYPTO_CHECK(peerView.members[0].staffBadge == "owner");
		CRYPTO_CHECK(peerView.members[1].staffBadge.empty());
		CRYPTO_CHECK(!peerView.recentLines.empty());
		CRYPTO_CHECK(peerView.recentLines.back().staffBadge == "owner");

		const auto ownerView = ownerClient.GetView(0u, changed);
		CRYPTO_CHECK(!ownerView.recentLines.empty());
		CRYPTO_CHECK(ownerView.recentLines.back().staffBadge == "owner");

		ownerClient.Shutdown();
		peerClient.Shutdown();
		fs::remove_all(rootTmp, ec);
		std::printf("[PASS] TestStaffBadgeWireValidationAndMessagePropagation\n");
	}

	void TestBufferedPeerKeyHandshakeWaitAndPaddingPing()
	{
		namespace fs = std::filesystem;
		const fs::path rootTmp = fs::temp_directory_path() / "forglory_chat_buffered_handshake_test";
		std::error_code ec;
		fs::remove_all(rootTmp, ec);
		const fs::path dirA = rootTmp / "alice";
		const fs::path dirB = rootTmp / "bob";
		fs::create_directories(dirA, ec);
		fs::create_directories(dirB, ec);

		const std::string uidA = "11111111-1111-4111-8111-111111111111";
		const std::string uidB = "22222222-2222-4222-8222-222222222222";
		const std::string tokA = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
		const std::string tokB = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";

		ForGloryOnline::ChatClient alice, bob;
		alice.ResetForTesting(dirA, uidA);
		bob.ResetForTesting(dirB, uidB);
		const std::string keyA = alice.IdentityPublicKeyHex();
		const std::string keyB = bob.IdentityPublicKeyHex();

		auto makeHelloOk = [](const std::string& tok) {
			return std::string(R"({"type":"chat-hello-ok","connToken":")") + tok + "\"}";
		};
		auto makeMember = [](const std::string& uid, const std::string& name, const std::string& code,
		                     const std::string& idKey, const std::string& kx, const std::string& sig) {
			picojson::object m;
			m["uid"] = picojson::value(uid);
			m["displayName"] = picojson::value(name);
			m["connectCode"] = picojson::value(code);
			m["idKey"] = picojson::value(idKey);
			m["kx"] = kx.empty() ? picojson::value() : picojson::value(kx);
			m["kxSig"] = sig.empty() ? picojson::value() : picojson::value(sig);
			return picojson::value(m);
		};
		auto makeGroup = [](const std::string& group, const std::string& you, picojson::array members) {
			picojson::object g;
			g["type"] = picojson::value("chat-group");
			g["group"] = picojson::value(group);
			g["kind"] = picojson::value("room");
			g["you"] = picojson::value(you);
			g["members"] = picojson::value(std::move(members));
			return picojson::value(g).serialize();
		};
		auto extractKx = [](const std::vector<std::string>& outbox, std::string& kxOut, std::string& sigOut) {
			for (const auto& s : outbox)
			{
				picojson::value v;
				if (!picojson::parse(v, s).empty() || !v.is<picojson::object>())
					continue;
				const auto& o = v.get<picojson::object>();
				auto it = o.find("type");
				if (it != o.end() && it->second.is<std::string>() && it->second.get<std::string>() == "chat-key")
				{
					kxOut = o.at("kx").get<std::string>();
					sigOut = o.at("sig").get<std::string>();
					return true;
				}
			}
			return false;
		};
		auto countNotice = [](ForGloryOnline::ChatClient& c, std::string_view needle) {
			bool changed = false;
			const auto view = c.GetView(0u, changed);
			size_t n = 0u;
			for (const auto& l : view.recentLines)
			{
				if (l.kind == 2u && l.text == needle)
					++n;
			}
			return n;
		};

		CRYPTO_CHECK(alice.OnServerMessage(makeHelloOk(tokA)));
		CRYPTO_CHECK(bob.OnServerMessage(makeHelloOk(tokB)));

		// 1. Benign ~4 KiB padding ping line from server must be accepted & ignored cleanly (zero drops).
		{
			std::string padPing = std::string(R"({"type":"ping","pad":")") + std::string(4071u, ' ') + "\"}";
			CRYPTO_CHECK(padPing.size() == 4095u);
			const auto before = alice.GetCounters();
			CRYPTO_CHECK(alice.OnServerMessage(padPing));
			const auto after = alice.GetCounters();
			CRYPTO_CHECK(after.dropJson == before.dropJson && after.badGroups == before.badGroups);
		}

		// 2. Solo room member -> Send() MUST still return NoReaders.
		const std::string groupId = "room-QNQMDP-1";
		CRYPTO_CHECK(alice.OnServerMessage(makeGroup(groupId, uidA, { makeMember(uidA, "Alice", "ALIC#1", keyA, "", "") })));
		std::string aKx, aSig;
		CRYPTO_CHECK(extractKx(alice.TakeOutbox(), aKx, aSig));
		CRYPTO_CHECK(alice.OnServerMessage(makeGroup(groupId, uidA, { makeMember(uidA, "Alice", "ALIC#1", keyA, aKx, aSig) })));
		CRYPTO_CHECK(alice.Send("talking to myself") == ForGloryOnline::ChatClient::SendResult::NoReaders);

		// 3. Bob joins room with kx = null (chat-group #1) -> Alice sends immediately -> buffered (Sent, 0 NoReaders)!
		CRYPTO_CHECK(alice.OnServerMessage(makeGroup(groupId, uidA, {
			makeMember(uidA, "Alice", "ALIC#1", keyA, aKx, aSig),
			makeMember(uidB, "Bob", "BOB#2", keyB, "", ""),
		})));
		CRYPTO_CHECK(bob.OnServerMessage(makeGroup(groupId, uidB, {
			makeMember(uidA, "Alice", "ALIC#1", keyA, aKx, aSig),
			makeMember(uidB, "Bob", "BOB#2", keyB, "", ""),
		})));
		std::string bKx, bSig;
		CRYPTO_CHECK(extractKx(bob.TakeOutbox(), bKx, bSig));

		CRYPTO_CHECK(alice.Send("yo ggs ready?") == ForGloryOnline::ChatClient::SendResult::Sent);
		// Must stay buffered (not dropped, no chat-send yet, no "Nobody can read chat yet." notice).
		CRYPTO_CHECK(alice.TakeOutbox().empty());
		CRYPTO_CHECK(countNotice(alice, "Nobody can read chat yet.") == 0u);

		// 4. Bob's chat-group #2 arrives with valid kx -> Alice's buffered message seals & flushes immediately!
		CRYPTO_CHECK(alice.OnServerMessage(makeGroup(groupId, uidA, {
			makeMember(uidA, "Alice", "ALIC#1", keyA, aKx, aSig),
			makeMember(uidB, "Bob", "BOB#2", keyB, bKx, bSig),
		})));
		CRYPTO_CHECK(bob.OnServerMessage(makeGroup(groupId, uidB, {
			makeMember(uidA, "Alice", "ALIC#1", keyA, aKx, aSig),
			makeMember(uidB, "Bob", "BOB#2", keyB, bKx, bSig),
		})));
		const auto aliceOut = alice.TakeOutbox();
		CRYPTO_CHECK(aliceOut.size() == 1u);
		CRYPTO_CHECK(countNotice(alice, "Nobody can read chat yet.") == 0u);

		picojson::value sendVal;
		CRYPTO_CHECK(picojson::parse(sendVal, aliceOut[0]).empty() && sendVal.is<picojson::object>());
		CRYPTO_CHECK(sendVal.get<picojson::object>().at("type").get<std::string>() == "chat-send");
		const std::string boxHex = sendVal.get<picojson::object>()
			.at("boxes").get<picojson::object>()
			.at(uidB).get<std::string>();
		picojson::object relay;
		relay["type"] = picojson::value("chat-msg");
		relay["group"] = picojson::value(groupId);
		relay["from"] = picojson::value(uidA);
		relay["box"] = picojson::value(boxHex);
		CRYPTO_CHECK(bob.OnServerMessage(picojson::value(relay).serialize()));
		{
			bool changed = false;
			const auto bobView = bob.GetView(0u, changed);
			CRYPTO_CHECK(!bobView.recentLines.empty());
			CRYPTO_CHECK(bobView.recentLines.back().text == "yo ggs ready?");
		}

		// 5. Disconnected (AwaitRejoinLocked) -> Send() MUST return NoReaders (never buffer while offline).
		alice.OnConnectionLost();
		CRYPTO_CHECK(alice.Send("offline test") == ForGloryOnline::ChatClient::SendResult::NoReaders);

		// 6. Peer leaves before publishing kx -> buffered send drops & emits "Nobody can read chat yet." once.
		alice.ResetForTesting(dirA, uidA);
		CRYPTO_CHECK(alice.OnServerMessage(makeHelloOk(tokA)));
		CRYPTO_CHECK(alice.OnServerMessage(makeGroup("room-LEAVE-1", uidA, {
			makeMember(uidA, "Alice", "ALIC#1", keyA, "", ""),
			makeMember(uidB, "Bob", "BOB#2", keyB, "", ""),
		})));
		(void)alice.TakeOutbox();
		CRYPTO_CHECK(alice.Send("hello before leave") == ForGloryOnline::ChatClient::SendResult::Sent);
		CRYPTO_CHECK(alice.OnServerMessage(makeGroup("room-LEAVE-1", uidA, {
			makeMember(uidA, "Alice", "ALIC#1", keyA, "", ""),
		})));
		CRYPTO_CHECK(countNotice(alice, "Nobody can read chat yet.") == 1u);

		// 7. Peer stays unkeyed past 8s timeout -> buffered sends drop & emit "Nobody can read chat yet." once.
		alice.ResetForTesting(dirA, uidA);
		CRYPTO_CHECK(alice.OnServerMessage(makeHelloOk(tokA)));
		CRYPTO_CHECK(alice.OnServerMessage(makeGroup("room-TIMEOUT-1", uidA, {
			makeMember(uidA, "Alice", "ALIC#1", keyA, "", ""),
			makeMember(uidB, "Bob", "BOB#2", keyB, "", ""),
		})));
		(void)alice.TakeOutbox();
		CRYPTO_CHECK(alice.Send("first buffered") == ForGloryOnline::ChatClient::SendResult::Sent);
		CRYPTO_CHECK(alice.Send("second buffered") == ForGloryOnline::ChatClient::SendResult::Sent);
		CRYPTO_CHECK(countNotice(alice, "Nobody can read chat yet.") == 0u);
		alice.ExpirePendingKeyWaitTimerForTest();
		(void)alice.TakeOutbox();
		CRYPTO_CHECK(countNotice(alice, "Nobody can read chat yet.") == 1u);
		// Subsequent tick must not re-emit.
		(void)alice.TakeOutbox();
		CRYPTO_CHECK(countNotice(alice, "Nobody can read chat yet.") == 1u);

		alice.Shutdown();
		bob.Shutdown();
		fs::remove_all(rootTmp, ec);
		std::printf("[PASS] TestBufferedPeerKeyHandshakeWaitAndPaddingPing\n");
	}
	void TestTypingIndicatorThrottleExpiryAndBackwardCompat()
	{
		namespace fs = std::filesystem;
		using ForGloryOnline::ChatClient;
		const fs::path rootTmp = fs::temp_directory_path() / "forglory_chat_typing_test";
		std::error_code ec;
		fs::remove_all(rootTmp, ec);
		const fs::path aDir = rootTmp / "alice";
		const fs::path bDir = rootTmp / "bob";
		fs::create_directories(aDir, ec);
		fs::create_directories(bDir, ec);

		const std::string aliceUid = "11111111-1111-4111-8111-111111111111";
		const std::string bobUid = "22222222-2222-4222-8222-222222222222";
		const std::string groupId = "room-TYPE-1";

		ChatClient alice;
		ChatClient bob;
		alice.ResetForTesting(aDir, aliceUid);
		bob.ResetForTesting(bDir, bobUid);

		const std::string aId = alice.IdentityPublicKeyHex();
		const std::string bId = bob.IdentityPublicKeyHex();
		CRYPTO_CHECK(aId.size() == 64u && bId.size() == 64u);

		const auto t0 = std::chrono::steady_clock::now();

		// 1. Legacy server chat-hello-ok (NO typingSupported) suppresses outbound chat-typing.
		picojson::object oldHello;
		oldHello["type"] = picojson::value("chat-hello-ok");
		oldHello["connId"] = picojson::value(1.0);
		oldHello["connToken"] = picojson::value("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
		oldHello["uid"] = picojson::value(aliceUid);
		oldHello["chatEnabled"] = picojson::value(true);
		CRYPTO_CHECK(alice.OnServerMessageAtForTest(picojson::value(oldHello).serialize(), t0));

		auto buildGroup = [&](const std::string& you,
		                      const std::string& aKx, const std::string& aSig,
		                      const std::string& bKx, const std::string& bSig) {
			picojson::array members;
			auto addM = [&](const std::string& u, const std::string& n, const std::string& c,
			                const std::string& id, const std::string& kx, const std::string& sig) {
				picojson::object m;
				m["uid"] = picojson::value(u);
				m["displayName"] = picojson::value(n);
				m["connectCode"] = picojson::value(c);
				m["idKey"] = picojson::value(id);
				if (!kx.empty())
				{
					m["kx"] = picojson::value(kx);
					m["kxSig"] = picojson::value(sig);
				}
				members.emplace_back(std::move(m));
			};
			addM(aliceUid, "Alice", "ALIC#101", aId, aKx, aSig);
			addM(bobUid, "Bob", "BOB#202", bId, bKx, bSig);
			picojson::object g;
			g["type"] = picojson::value("chat-group");
			g["group"] = picojson::value(groupId);
			g["kind"] = picojson::value("room");
			g["you"] = picojson::value(you);
			g["members"] = picojson::value(std::move(members));
			return picojson::value(std::move(g)).serialize();
		};

		CRYPTO_CHECK(alice.OnServerMessageAtForTest(buildGroup(aliceUid, "", "", "", ""), t0));
		CRYPTO_CHECK(bob.OnServerMessageAtForTest(buildGroup(bobUid, "", "", "", ""), t0));
		std::string aKx, aSig, bKx, bSig;
		for (const auto& raw : alice.TakeOutbox())
		{
			picojson::value v;
			if (picojson::parse(v, raw).empty() && v.is<picojson::object>())
			{
				const auto& o = v.get<picojson::object>();
				if (o.count("type") && o.at("type").get<std::string>() == "chat-key")
				{
					aKx = o.at("kx").get<std::string>();
					aSig = o.at("sig").get<std::string>();
				}
			}
		}
		for (const auto& raw : bob.TakeOutbox())
		{
			picojson::value v;
			if (picojson::parse(v, raw).empty() && v.is<picojson::object>())
			{
				const auto& o = v.get<picojson::object>();
				if (o.count("type") && o.at("type").get<std::string>() == "chat-key")
				{
					bKx = o.at("kx").get<std::string>();
					bSig = o.at("sig").get<std::string>();
				}
			}
		}
		CRYPTO_CHECK(alice.OnServerMessageAtForTest(buildGroup(aliceUid, aKx, aSig, bKx, bSig), t0));
		CRYPTO_CHECK(bob.OnServerMessageAtForTest(buildGroup(bobUid, aKx, aSig, bKx, bSig), t0));
		(void)alice.TakeOutbox();
		(void)bob.TakeOutbox();

		// Old server (typingSupported absent) -> SetLocalTyping must emit zero packets.
		alice.SetLocalTypingAtForTest(true, t0);
		CRYPTO_CHECK(alice.TakeOutbox().empty());

		// 2. Modern server chat-hello-ok advertises typingSupported: true -> enables throttled typing.
		oldHello["typingSupported"] = picojson::value(true);
		CRYPTO_CHECK(alice.OnServerMessageAtForTest(picojson::value(oldHello).serialize(), t0));
		(void)alice.TakeOutbox();

		// First active call emits typing:true immediately.
		alice.SetLocalTypingAtForTest(true, t0);
		auto out1 = alice.TakeOutbox();
		CRYPTO_CHECK(out1.size() == 1u);
		{
			picojson::value v;
			CRYPTO_CHECK(picojson::parse(v, out1[0]).empty() && v.is<picojson::object>());
			const auto& o = v.get<picojson::object>();
			CRYPTO_CHECK(o.at("type").get<std::string>() == "chat-typing");
			CRYPTO_CHECK(o.at("group").get<std::string>() == groupId);
			CRYPTO_CHECK(o.at("typing").get<bool>() == true);
		}

		// Calls within 1.5s are throttled (zero spam).
		alice.SetLocalTypingAtForTest(true, t0 + std::chrono::milliseconds(500));
		alice.SetLocalTypingAtForTest(true, t0 + std::chrono::milliseconds(1499));
		CRYPTO_CHECK(alice.TakeOutbox().empty());

		// At >= 1.5s, heartbeat re-emits typing:true.
		alice.SetLocalTypingAtForTest(true, t0 + std::chrono::milliseconds(1500));
		auto out2 = alice.TakeOutbox();
		CRYPTO_CHECK(out2.size() == 1u);

		// Blur / empty emits edge-triggered typing:false ONCE; repeated false emits nothing.
		alice.SetLocalTypingAtForTest(false, t0 + std::chrono::milliseconds(1700));
		auto outStop = alice.TakeOutbox();
		CRYPTO_CHECK(outStop.size() == 1u);
		{
			picojson::value v;
			CRYPTO_CHECK(picojson::parse(v, outStop[0]).empty() && v.is<picojson::object>());
			CRYPTO_CHECK(v.get<picojson::object>().at("typing").get<bool>() == false);
		}
		alice.SetLocalTypingAtForTest(false, t0 + std::chrono::milliseconds(1800));
		CRYPTO_CHECK(alice.TakeOutbox().empty());

		// 3. Peer receives chat-typing -> shows typing, auto-expires at 3.0s, and clears on chat-msg.
		auto makeTypingEv = [&](const std::string& from, bool typing) {
			picojson::object ev;
			ev["type"] = picojson::value("chat-typing");
			ev["group"] = picojson::value(groupId);
			ev["from"] = picojson::value(from);
			ev["typing"] = picojson::value(typing);
			return picojson::value(std::move(ev)).serialize();
		};
		CRYPTO_CHECK(bob.OnServerMessageAtForTest(makeTypingEv(aliceUid, true), t0));
		bool changed = false;
		auto bv = bob.GetViewAtForTest(0u, changed, t0 + std::chrono::milliseconds(2999));
		CRYPTO_CHECK(changed);
		CRYPTO_CHECK(bv.members.size() == 2u);
		CRYPTO_CHECK(bv.members[0].uid == aliceUid && bv.members[0].typing == true);
		CRYPTO_CHECK(bv.members[1].uid == bobUid && bv.members[1].typing == false);

		// At t0 + 3000ms, peer typing auto-expires and bumps serial!
		const uint64_t prevSerial = bv.serial;
		bv = bob.GetViewAtForTest(prevSerial, changed, t0 + std::chrono::milliseconds(3000));
		CRYPTO_CHECK(changed);
		CRYPTO_CHECK(bv.serial > prevSerial);
		CRYPTO_CHECK(bv.members[0].typing == false);

		// Sending a real chat-msg clears peer typing immediately AND clears sender's pending typing.
		alice.SetLocalTypingAtForTest(true, t0 + std::chrono::milliseconds(3100));
		CRYPTO_CHECK(bob.OnServerMessageAtForTest(makeTypingEv(aliceUid, true), t0 + std::chrono::milliseconds(3100)));
		CRYPTO_CHECK(alice.Send("ready!") == ChatClient::SendResult::Sent);
		std::string boxForBob;
		for (const auto& raw : alice.TakeOutbox())
		{
			// Send() must prune any un-flushed typing packet so chat-send goes out cleanly.
			CRYPTO_CHECK(raw.find("\"chat-typing\"") == std::string::npos);
			picojson::value v;
			if (picojson::parse(v, raw).empty() && v.is<picojson::object>())
			{
				const auto& o = v.get<picojson::object>();
				if (o.count("type") && o.at("type").get<std::string>() == "chat-send")
					boxForBob = o.at("boxes").get<picojson::object>().at(bobUid).get<std::string>();
			}
		}
		CRYPTO_CHECK(!boxForBob.empty());
		picojson::object relay;
		relay["type"] = picojson::value("chat-msg");
		relay["group"] = picojson::value(groupId);
		relay["from"] = picojson::value(aliceUid);
		relay["box"] = picojson::value(boxForBob);
		CRYPTO_CHECK(bob.OnServerMessageAtForTest(picojson::value(std::move(relay)).serialize(), t0 + std::chrono::milliseconds(3200)));
		bv = bob.GetViewAtForTest(0u, changed, t0 + std::chrono::milliseconds(3200));
		CRYPTO_CHECK(bv.members[0].typing == false);

		// 4. Ephemeral typing POST failure must NOT stall real messages in outbox.
		alice.SetLocalTypingAtForTest(true, t0 + std::chrono::milliseconds(5000));
		CRYPTO_CHECK(alice.Send("still delivers") == ChatClient::SendResult::Sent);
		// Queue a typing packet before another send and simulate typing failure + send success.
		alice.SetLocalTypingAtForTest(true, t0 + std::chrono::milliseconds(7000));
		int calls = 0;
		const size_t flushed = alice.FlushOutboxWithSenderForTest([&](const std::string& body) {
			++calls;
			if (body.find("\"chat-typing\"") != std::string::npos)
				return false; // transient failure on ephemeral typing packet
			return true;
		});
		CRYPTO_CHECK(calls >= 2 && flushed >= 1u);
		CRYPTO_CHECK(alice.TakeOutbox().empty());

		// 5. Unknown future chat-* event is safely ignored without disrupting group or adding system errors.
		const size_t linesBefore = bob.GetViewAtForTest(0u, changed, t0 + std::chrono::milliseconds(7000)).recentLines.size();
		CRYPTO_CHECK(bob.OnServerMessageAtForTest("{\"type\":\"chat-future-feature\",\"group\":\"" + groupId + "\"}", t0 + std::chrono::milliseconds(7000)));
		CRYPTO_CHECK(bob.HasActiveGroup());
		CRYPTO_CHECK(bob.GetViewAtForTest(0u, changed, t0 + std::chrono::milliseconds(7000)).recentLines.size() == linesBefore);

		alice.Shutdown();
		bob.Shutdown();
		fs::remove_all(rootTmp, ec);
		std::printf("[PASS] TestTypingIndicatorThrottleExpiryAndBackwardCompat\n");
	}

} // namespace

int main()
{
	TestRustKnownAnswerVector();
	TestTamperAndWeakKeyRejection();
	TestTwoPeerChatClientProtocolAndReport();
	TestDirectCssChromeAndMockup03Helpers();
	TestSecurityHardeningRegressions();
	TestV0315ChatDeliveryResilienceAndDiagnostics();
	TestEightMemberRoomChatForRoomWatch();
	TestStaffBadgeWireValidationAndMessagePropagation();
	TestBufferedPeerKeyHandshakeWaitAndPaddingPing();
	TestTypingIndicatorThrottleExpiryAndBackwardCompat();
#ifdef _WIN32
	TestWinHttpChunkedStreamLoopback();
	TestPostSetRankedChatGraceAndZeroCrossOpponentLeak();
	std::printf("ALL ForGloryChatCrypto TESTS PASSED (12/12)\n");
#else
	TestPostSetRankedChatGraceAndZeroCrossOpponentLeak();
	std::printf("ALL ForGloryChatCrypto TESTS PASSED (11/11)\n");
#endif
	return 0;
}
