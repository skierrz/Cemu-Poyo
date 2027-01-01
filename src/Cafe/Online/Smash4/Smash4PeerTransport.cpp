#include "Cafe/Online/Smash4/Smash4Internal.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/OS/libs/nsyshid/GameCubeAdapter.h"
#include "Cafe/Rollback/RollbackHarness.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/CoreBackendNatTraversal.h"
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"
#include "smash4_online/game_setup_session.h"
#include "smash4_online/guest_layout.h"
#include "smash4_online/mii_sync.h"
#include "smash4_online/nametag_filter.h"
#include "wiiunet/relay_client.h"
#endif
#include <memory>
#include <thread>

namespace Smash4Online::Detail
{
	std::optional<std::string> ConfigureGameplayNetForActiveEngine(
		const BrawlOnlineCore::MatchHandover& ho,
		uint8_t gcMask,
		const std::array<uint8_t, 8>* slotPadTypes)
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			std::string err;
			if (!ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho, gcMask, &err, slotPadTypes))
				return err.empty() ? std::string("4Glory WiiuNet handover configure failed") : err;
			Rollback::SetTransportAdapter(ForGloryOnline::CoreBackend::GetTransportAdapter());
			return std::nullopt;
		}
#else
		(void)slotPadTypes;
#endif
		std::vector<Rollback::GameplayNetPeer> peers;
		peers.reserve(ho.players.size());
		for (const auto& p : ho.players)
		{
			Rollback::GameplayNetPeer gp{};
			gp.slot = p.slot;
			gp.isLocal = p.isLocal;
			gp.host = p.endpointIp;
			gp.port = p.endpointPort;
			gp.host6 = p.endpointIp6;
			gp.port6 = p.endpointPort6;
			gp.name = p.displayName;
			gp.code = p.connectCode;
			peers.push_back(std::move(gp));
		}
		return Rollback::ConfigureGameplayNetHandover(ho.localSlot, ho.localPort, peers, -1, gcMask != 0u, gcMask);
	}
	struct alignas(4) StageStrikePacket
	{
		char magic[4];            // "S4SS"
		uint8_t version;          // 2
		uint8_t actorSlot;        // local actor slot (0..3)
		uint8_t actionCount;      // total actions recorded (0..16)
		uint8_t flags;            // reserved flags
		uint32_t matchIdHash;     // FNV-1a 32-bit of matchId
		uint32_t gameNum;         // 1-based game number
		uint8_t actionStages[16]; // ordered flat sequence of uiStageIds
		uint8_t actionActors[16]; // corresponding actorSlot for each action
		uint8_t hoverStageId;     // currently hovered uiStageId (0xFF=unknown)
		uint8_t isOmega;          // 1 if local cursor in Omega mode
		int16_t cursorX;          // optional normalized cursor X
		int16_t cursorY;          // optional normalized cursor Y
		uint8_t fighterIds[4];    // active fighter IDs for SSS pick cards
		uint8_t costumeIds[4];    // active costume IDs
		uint8_t dsrStageId;       // DSR locked stage (0xFF=none)
		uint8_t pad;
	};
	static_assert(sizeof(StageStrikePacket) == 64);

	struct PreMatchPacket
	{
		alignas(4) char magic[4];           // "S4MS"
		uint8_t version;         // 1
		uint8_t slot;            // 0..7
		uint8_t fighterId;
		uint8_t costumeId;
		uint8_t hasKeyConfig;
		uint8_t stageVote;       // S4MS: cosmetic portColor when reserved[1]&0x80 (else stageId); S4CP: ackSlotMask when reserved[1]&0x04
		uint8_t reserved[2];     // reserved[0]: bits 0..1=controllerType (0=VPAD/Pro, 1=GC), bits 2..7=handicapIdx (S4MS) or portColor+1 (S4CP); reserved[1]: bit0=charPickLocked, bit1=isCharPickSync, bit2=hasMiiCompanion/s4cpPeerLockAck, bit3=hasRoomRules, bit4=hasHandicapSync, bit5=needRoomCharPick, bit6=roomCharPickCapable, bit7=hasPortColor
		uint8_t keyConfig[60];
		char nametag[16];

		static constexpr uint8_t PackCtrlTypeAndHandicap(uint8_t ctrlType, uint8_t handicapIdx) noexcept
		{
			return static_cast<uint8_t>((ctrlType & 0x03u) | ((handicapIdx & 0x3Fu) << 2u));
		}
		static constexpr uint8_t PackCtrlAndHandicap(bool isGc, uint8_t handicapIdx) noexcept
		{
			return PackCtrlTypeAndHandicap(isGc ? 1u : 0u, handicapIdx);
		}
		static constexpr uint8_t UnpackCtrlType(uint8_t r0) noexcept
		{
			return static_cast<uint8_t>(r0 & 0x03u);
		}
		static constexpr uint8_t UnpackHandicapIdx(uint8_t r0) noexcept
		{
			return static_cast<uint8_t>((r0 >> 2u) & 0x3Fu);
		}
	};
	static_assert(sizeof(PreMatchPacket) == 88);

	// Companion custom Mii sync packet ("S4MP" v1, 132B) carrying canonical 116-byte "S4M2" wire bytes + specials[4].
	struct alignas(4) PreMatchMiiPacket
	{
		char magic[4];           // "S4MP"
		uint8_t version;         // 1
		uint8_t slot;            // 0..7
		uint8_t specials[4];     // 0..2
		uint8_t reserved[2];     // 0
		uint8_t s4m2[116];       // canonical smash4_online S4M2 wire bytes
		uint32_t crc32Be;        // big-endian IEEE CRC-32 over bytes [0..127]
	};
	static_assert(sizeof(PreMatchMiiPacket) == 132);

	// Companion item-switch bitmask sync packet ("S4IM" v1, 24B) sent by Room Host alongside S4RM
	// whenever itemFrequency > 0 so Guest's appState +0xE8/+0xEC/+0xF0 matches Host bit-for-bit (#174).
	struct alignas(4) PreMatchItemMaskPacket
	{
		char magic[4];           // "S4IM"
		uint8_t version;         // 1
		uint8_t hostSlot;        // 0
		uint8_t reserved[2];     // 0
		uint8_t wordsBe[12];     // 3 x BE32 item switch mask words (+0xE8, +0xEC, +0xF0)
		uint32_t crc32Be;        // big-endian IEEE CRC-32 over bytes [0..19]
	};
	static_assert(sizeof(PreMatchItemMaskPacket) == 24);

	// Companion Room Rules & Stage-Strike sync packet ("S4RM" v1, 64B) broadcast by Room Host (slot 0)
	// alongside S4MS so Guests receive authoritative stocks/time/pause/stageChoice/starters/counterpicks/strikes
	// BEFORE S4SK setup-key verification and StartAfterPreMatch().
	struct alignas(4) PreMatchRoomRulesPacket
	{
		char magic[4];           // "S4RM"
		uint8_t version;         // 1
		uint8_t hostSlot;        // 0
		uint8_t stocks;          // 1..99
		uint8_t timeMinutes;     // 0..99
		uint8_t damageRatio;     // 5..20 (x10)
		uint8_t style;           // 0=Time, 1=Stock, 2=Coin
		uint8_t itemFrequency;   // 0..3 (Off, Low, Medium, High)
		uint8_t flags;           // bit0=teamAttack, bit1=pauseNormal, bit2=scoreDisplay, bit3=damageGauge, bit4=dsr, bit5=alternateStages
		uint8_t stageChoice;     // 0=LoserPicks, 1=LoserPicksList, 2=StageStrike, 3=RandomLegal, 4=AnyonePicks
		uint8_t bestOf;          // 0=FreePlay, 3=Bo3, 5=Bo5, 7=Bo7
		uint8_t bans;            // bits 0..2=bans (0..5), bit 3=hasHandicapPolicy, bits 4..7=handicapMaxPct/10 (0=Off, 1..8=10..80%)
		uint8_t starterCount;    // 0..16
		uint8_t cpCount;         // 0..16
		uint8_t strikeCount;     // 0..8
		uint8_t reserved[2];     // LE u16 roomMatchSeq (0=legacy, >=1 mixes into Room matchSeed)
		uint8_t starters[16];    // uiStageIds
		uint8_t counterpicks[16];// uiStageIds
		uint8_t strikes[8];      // strike counts per step
		uint32_t crc32Be;        // big-endian IEEE CRC-32 over bytes [0..59]
	};
	static_assert(sizeof(PreMatchRoomRulesPacket) == 64);

	struct S4rmWireBuffer
	{
		std::array<uint8_t, 256u> bytes{};
		size_t len = 0u;
		const uint8_t* data() const noexcept { return bytes.data(); }
		size_t size() const noexcept { return len; }
		bool empty() const noexcept { return len == 0u; }
	};

	struct alignas(8) SetupKeyPacket
	{
		char magic[4];    // "S4SK"
		uint8_t version;  // 1
		uint8_t slot;     // 0..7
		uint8_t reserved[2];
		uint64_t setupKey;
	};
	static_assert(sizeof(SetupKeyPacket) == 16);

	struct alignas(4) PingProbePacket
	{
		char magic[4];          // "S4PG"
		uint8_t version;        // 1
		uint8_t kind;           // 0=ping, 1=pong, 2=summary/answer
		uint8_t slot;           // 0..3
		uint8_t answer;         // 0=none, 1=play, 2=cancel
		uint32_t matchIdHash;
		uint32_t seq;
		uint32_t reportedRttMs;
	};
	static_assert(sizeof(PingProbePacket) == 20);


	void AppendPlayerEndpoints(const BrawlOnlineCore::MatchedPlayer& p, bool sockIsV6,
	                           std::vector<Online::UdpEndpoint>& out) noexcept
	{
		Online::PeerUdpSocket::AppendEndpoints(p.endpointIp, p.endpointPort, p.endpointIp6, p.endpointPort6, sockIsV6, out);
		if (!p.lanIp.empty() && p.lanPort != 0 &&
		    (p.lanIp != p.endpointIp || p.lanPort != p.endpointPort))
		{
			Online::UdpEndpoint lanEp{};
			if (Online::PeerUdpSocket::ResolveEndpoint(p.lanIp, p.lanPort, sockIsV6, lanEp))
				out.push_back(lanEp);
		}
	}

#if defined(ENABLE_4GLORY_PLUGIN)
	bool TryOpenPreMatchRelayBridge(const BrawlOnlineCore::MatchHandover& ho,
	                                uint16_t localTransportPort,
	                                bool sockIsV6,
	                                std::shared_ptr<wiiunet::RelayClient>& relayOut,
	                                std::vector<std::pair<int, Online::UdpEndpoint>>& remotesOut) noexcept
	{
		relayOut.reset();
		if (ho.relayHost.empty() || ho.relayPort == 0u || localTransportPort == 0u)
			return false;

		std::string err;
		auto relay = ForGloryOnline::CoreBackend::Detail::AcquireOrReusePreMatchRelay(
			ho, localTransportPort, &err);
		if (!relay)
		{
			cemuLog_log(LogType::Force, "[Smash4PreMatchRelay] Persistent RelayClient open/reuse failed ({}:{}): {}",
				ho.relayHost, ho.relayPort, err);
			return false;
		}
		const auto bridges = relay->bridge_endpoints();
		std::vector<std::pair<int, Online::UdpEndpoint>> resolved;
		for (const auto& bep : bridges)
		{
			Online::UdpEndpoint uep{};
			if (Online::PeerUdpSocket::ResolveEndpoint(bep.host, bep.port, sockIsV6, uep))
				resolved.emplace_back(bep.slot, uep);
		}
		if (resolved.empty())
		{
			ForGloryOnline::CoreBackend::Detail::DetachPreMatchRelayPhase(relay);
			return false;
		}
		remotesOut = std::move(resolved);
		relayOut = std::move(relay);
		cemuLog_log(LogType::Force, "[Smash4PreMatchRelay] Attached persistent SM4R bridge (match={}, slot={}, bridgePort={}, extPort={}, extPort6={}, relay={}:{}, peers={})",
			ho.relayRoomId ? ho.relayRoomId : 1u, ho.localSlot, localTransportPort,
			relayOut->external_bound_port(), relayOut->external_bound_port6(),
			ho.relayHost, ho.relayPort, remotesOut.size());
		return true;
	}

	// Opens the pre-match PeerUdpSocket without squatting on ho.localPort when TryOpenPreMatchRelayBridge
	// is active, reusing ONE persistent RelayClient across S4PG/S4CP/S4SS/S4MS -> BattleScene with zero unbind gap.
	bool OpenPreMatchSocketWithRelayBridge(const BrawlOnlineCore::MatchHandover& ho,
	                                       Online::PeerUdpSocket& sockOut,
	                                       std::shared_ptr<wiiunet::RelayClient>& relayOut,
	                                       std::vector<std::pair<int, Online::UdpEndpoint>>& remotesOut) noexcept
	{
		sockOut.Close();
		relayOut.reset();
		remotesOut.clear();

		const bool tryRelayBridge = (!ho.relayHost.empty() && ho.relayPort != 0u);
		if (tryRelayBridge && sockOut.OpenDualStack(0u))
		{
			if (TryOpenPreMatchRelayBridge(ho, sockOut.BoundPort(), sockOut.IsV6(), relayOut, remotesOut) &&
			    !remotesOut.empty())
			{
				return true;
			}
			sockOut.Close();
		}

		if (!sockOut.OpenDualStack(ho.localPort) && (ho.localPort == 0u || !sockOut.OpenDualStack(0u)))
			return false;

		for (const auto& p : ho.players)
		{
			if (p.isLocal || p.isBot)
				continue;
			std::vector<Online::UdpEndpoint> eps;
			AppendPlayerEndpoints(p, sockOut.IsV6(), eps);
			for (auto& ep : eps)
				remotesOut.emplace_back(p.slot, ep);
		}
		return true;
	}
#endif

	std::mutex g_s4pgMtx;
	Online::PeerUdpSocket g_s4pgSock;
#if defined(ENABLE_4GLORY_PLUGIN)
	std::shared_ptr<wiiunet::RelayClient> g_s4pgRelay;
#endif
	std::vector<Online::UdpEndpoint> g_s4pgRemotes;
	uint32_t g_s4pgMatchHash = 0;
	int g_s4pgLocalSlot = 0;
	ForGloryOnline::Hygiene::MutualAckTeardownState g_s4pgTeardown{};
	uint8_t g_s4pgTeardownDecision = 0u; // 0=none, 1=accept, 2=cancel

	std::mutex g_s4cpMtx;
	Online::PeerUdpSocket g_s4cpSock;
#if defined(ENABLE_4GLORY_PLUGIN)
	std::shared_ptr<wiiunet::RelayClient> g_s4cpRelay;
#endif
	std::vector<std::pair<int, Online::UdpEndpoint>> g_s4cpRemotes;
	std::chrono::steady_clock::time_point g_s4cpNextSend{};
	std::chrono::steady_clock::time_point g_s4kaNextSend{};
	uint32_t g_s4kaSeq = 0u;
	uint32_t g_s4cpMatchHash = 0u;
	ForGloryOnline::Hygiene::MutualAckTeardownState g_s4cpTeardown{};
	struct S4cpPeerMiiSyncState
	{
		uint64_t waitStartMs = 0u;
	};
	S4cpPeerMiiSyncState g_s4cpPeerMiiSync{};
	struct S4cpPeerHandicapSyncState
	{
		uint64_t waitStartMs = 0u;
	};
	S4cpPeerHandicapSyncState g_s4cpPeerHandicapSync{};
	struct S4cpPeerCustomSpecSyncState
	{
		uint64_t waitStartMs = 0u;
	};
	S4cpPeerCustomSpecSyncState g_s4cpPeerCustomSpecSync{};

	struct CachedConfirmedS4skEcho
	{
		bool valid = false;
		uint32_t matchIdHash = 0u;
		SetupKeyPacket skPkt{};
		bool hasBase = false;
		PreMatchPacket basePkt{};
		bool hasMii = false;
		PreMatchMiiPacket miiPkt{};
		bool hasRoomRules = false;
		S4rmWireBuffer roomRulesPkt{};
		bool hasItemMask = false;
		PreMatchItemMaskPacket itemMaskPkt{};
		bool hasCustomSpecials = false;
		PreMatchCustomSpecialsPacket customSpecialsPkt{};
		bool hasCasualRules = false;
		std::array<uint8_t, smash4_online::kS4rcWireBytes> casualRulesPkt{};
		bool hasEquip = false;
		std::array<uint8_t, smash4_online::kS4eqWireBytes> equipPkt{};
	};
	std::mutex g_s4skEchoMtx;
	CachedConfirmedS4skEcho g_cachedConfirmedS4skEcho{};

	void ClearCachedConfirmedS4skEcho() noexcept
	{
		std::lock_guard lk(g_s4skEchoMtx);
		g_cachedConfirmedS4skEcho = {};
	}

	bool TryEchoCachedPreMatchPacket(Online::PeerUdpSocket& sock,
	                                 const uint8_t* rawRx,
	                                 int rxLen,
	                                 const Online::UdpEndpoint& from,
	                                 uint32_t expectedMatchHash) noexcept
	{
		if (!rawRx || rxLen <= 0 || expectedMatchHash == 0u)
			return false;
		const bool isS4sk = (rxLen == static_cast<int>(sizeof(SetupKeyPacket)) &&
		                     std::memcmp(rawRx, "S4SK", 4) == 0 && rawRx[4] == 1u && rawRx[5] < 8u);
		const bool isBaseS4ms = (rxLen == static_cast<int>(sizeof(PreMatchPacket)) &&
		                         std::memcmp(rawRx, "S4MS", 4) == 0 && rawRx[4] == 1u &&
		                         rawRx[5] < 8u && (rawRx[11] & 2u) == 0u);
		if (!isS4sk && !isBaseS4ms)
			return false;

		CachedConfirmedS4skEcho snap{};
		{
			std::lock_guard lk(g_s4skEchoMtx);
			if (!g_cachedConfirmedS4skEcho.valid ||
			    g_cachedConfirmedS4skEcho.matchIdHash != expectedMatchHash)
			{
				return isS4sk;
			}
			snap = g_cachedConfirmedS4skEcho;
		}
		if (isS4sk)
		{
			SetupKeyPacket rxSk{};
			std::memcpy(&rxSk, rawRx, sizeof(rxSk));
			if (rxSk.slot != snap.skPkt.slot && rxSk.setupKey == snap.skPkt.setupKey)
				sock.SendTo(&snap.skPkt, sizeof(snap.skPkt), from);
			return true;
		}
		if (snap.hasBase && rawRx[5] != snap.basePkt.slot)
		{
			sock.SendTo(&snap.basePkt, sizeof(snap.basePkt), from);
			if (snap.hasMii)
				sock.SendTo(&snap.miiPkt, sizeof(snap.miiPkt), from);
			if (snap.hasRoomRules && !snap.roomRulesPkt.empty())
				sock.SendTo(snap.roomRulesPkt.data(), snap.roomRulesPkt.size(), from);
			if (snap.hasItemMask)
				sock.SendTo(&snap.itemMaskPkt, sizeof(snap.itemMaskPkt), from);
			if (snap.hasCustomSpecials)
				sock.SendTo(&snap.customSpecialsPkt, sizeof(snap.customSpecialsPkt), from);
			if (snap.hasCasualRules)
				sock.SendTo(snap.casualRulesPkt.data(), snap.casualRulesPkt.size(), from);
			if (snap.hasEquip)
				sock.SendTo(snap.equipPkt.data(), snap.equipPkt.size(), from);
			sock.SendTo(&snap.skPkt, sizeof(snap.skPkt), from);
		}
		return true;
	}

	uint64_t SteadyNowMs() noexcept
	{
		return static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count());
	}

	void CloseS4pgSocket() noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		std::shared_ptr<wiiunet::RelayClient> relayToDetach;
#endif
		{
			std::lock_guard lk(g_s4pgMtx);
			g_s4pgSock.Close();
#if defined(ENABLE_4GLORY_PLUGIN)
			relayToDetach = std::move(g_s4pgRelay);
#endif
			g_s4pgRemotes.clear();
			g_s4pgMatchHash = 0;
			g_s4pgTeardown.Reset(0u, 0u);
			g_s4pgTeardownDecision = 0u;
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		if (relayToDetach)
			ForGloryOnline::CoreBackend::Detail::DetachPreMatchRelayPhase(relayToDetach);
#endif
	}

	void CloseS4cpSocket() noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		std::shared_ptr<wiiunet::RelayClient> relayToDetach;
#endif
		{
			std::lock_guard lk(g_s4cpMtx);
			g_s4cpSock.Close();
#if defined(ENABLE_4GLORY_PLUGIN)
			relayToDetach = std::move(g_s4cpRelay);
#endif
			g_s4cpRemotes.clear();
			g_s4cpMatchHash = 0u;
			g_s4kaSeq = 0u;
			g_s4cpTeardown.Reset(0u, 0u);
			g_s4cpPeerMiiSync.waitStartMs = 0u;
			g_s4cpPeerHandicapSync.waitStartMs = 0u;
			g_s4cpPeerCustomSpecSync.waitStartMs = 0u;
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		if (relayToDetach)
			ForGloryOnline::CoreBackend::Detail::DetachPreMatchRelayPhase(relayToDetach);
#endif
	}

	void SendS4pgAnswer(uint8_t answer, uint32_t rttMs) noexcept
	{
		std::lock_guard lk(g_s4pgMtx);
		if (!g_s4pgSock.IsOpen() || g_s4pgRemotes.empty())
			return;
		PingProbePacket pkt{};
		std::memcpy(pkt.magic, "S4PG", 4);
		pkt.version = 1;
		pkt.kind = 2;
		pkt.slot = static_cast<uint8_t>(std::clamp(g_s4pgLocalSlot, 0, 3));
		pkt.answer = answer;
		pkt.matchIdHash = g_s4pgMatchHash;
		pkt.seq = static_cast<uint32_t>(g_s4pgTeardown.LocalAckMask());
		pkt.reportedRttMs = rttMs;
		g_s4pgSock.Broadcast(&pkt, sizeof(pkt), g_s4pgRemotes);
	}

	std::mutex g_s4ssMtx;
	Online::PeerUdpSocket g_s4ssSock;
#if defined(ENABLE_4GLORY_PLUGIN)
	std::shared_ptr<wiiunet::RelayClient> g_s4ssRelay;
#endif
	std::vector<Online::UdpEndpoint> g_s4ssRemotes;
	uint32_t g_s4ssMatchHash = 0;
	int g_s4ssLocalSlot = 0;
	std::chrono::steady_clock::time_point g_s4ssNextSend{};
	S4ssPeerLivenessTracker g_s4ssLiveness{};
	bool g_s4ssLoggedGameNumMismatch = false;

	void CloseS4ssSocket() noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		std::shared_ptr<wiiunet::RelayClient> relayToDetach;
#endif
		{
			std::lock_guard lk(g_s4ssMtx);
			g_s4ssSock.Close();
#if defined(ENABLE_4GLORY_PLUGIN)
			relayToDetach = std::move(g_s4ssRelay);
#endif
			g_s4ssRemotes.clear();
			g_s4ssMatchHash = 0;
			g_s4ssLiveness.Clear();
			g_s4ssLoggedGameNumMismatch = false;
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		if (relayToDetach)
			ForGloryOnline::CoreBackend::Detail::DetachPreMatchRelayPhase(relayToDetach);
#endif
		std::lock_guard lk(g_mtx);
		g_s4ssRemoteHover = {};
	}

	void StartS4ssSocket(const BrawlOnlineCore::MatchHandover& ho, uint32_t matchHash) noexcept
	{
		CloseS4ssSocket();
		Online::PeerUdpSocket sock;
		std::vector<Online::UdpEndpoint> remotes;
#if defined(ENABLE_4GLORY_PLUGIN)
		std::shared_ptr<wiiunet::RelayClient> s4ssRelay;
		std::vector<std::pair<int, Online::UdpEndpoint>> pairedRemotes;
		if (!OpenPreMatchSocketWithRelayBridge(ho, sock, s4ssRelay, pairedRemotes))
		{
			cemuLog_log(LogType::Force, "[Smash4S4SS] Failed to bind UDP port {} for Stage Striking sync", ho.localPort);
			return;
		}
		for (const auto& [rslot, ep] : pairedRemotes)
			remotes.push_back(ep);
#else
		const uint16_t bindPort = ho.localPort;
		if (!sock.OpenDualStack(bindPort) && (bindPort == 0u || !sock.OpenDualStack(0u)))
		{
			cemuLog_log(LogType::Force, "[Smash4S4SS] Failed to bind UDP port {} for Stage Striking sync", bindPort);
			return;
		}
		for (const auto& p : ho.players)
		{
			if (p.isLocal || p.isBot)
				continue;
			AppendPlayerEndpoints(p, sock.IsV6(), remotes);
		}
#endif
		if (remotes.empty())
		{
#if defined(ENABLE_4GLORY_PLUGIN)
			if (s4ssRelay)
				ForGloryOnline::CoreBackend::Detail::DetachPreMatchRelayPhase(s4ssRelay);
#endif
			return;
		}
		uint8_t expectedPeerMask = 0u;
		for (const auto& p : ho.players)
		{
			if (!p.isLocal && !p.isBot && p.slot >= 0 && p.slot < 4)
				expectedPeerMask |= static_cast<uint8_t>(1u << p.slot);
		}
		g_shutdownDisconnectSent.store(false, std::memory_order_release);
		std::lock_guard lk(g_s4ssMtx);
		g_s4ssSock = std::move(sock);
#if defined(ENABLE_4GLORY_PLUGIN)
		g_s4ssRelay = std::move(s4ssRelay);
#endif
		g_s4ssRemotes = std::move(remotes);
		g_s4ssMatchHash = matchHash;
		g_s4ssLocalSlot = std::clamp(ho.localSlot, 0, 3);
		const auto nowS4ss = std::chrono::steady_clock::now();
		g_s4ssNextSend = nowS4ss;
		g_s4ssLiveness.Reset(static_cast<uint8_t>(g_s4ssLocalSlot), expectedPeerMask, SteadyNowMs());
		g_s4ssLoggedGameNumMismatch = false;
		cemuLog_log(LogType::Force, "[Smash4S4SS] Opened non-blocking UDP socket on port {} (slot={}, remotes={}, expectedMask=0x{:x})",
			g_s4ssSock.BoundPort(), g_s4ssLocalSlot, g_s4ssRemotes.size(), static_cast<unsigned>(expectedPeerMask));
	}

	void SendS4ssPacket() noexcept
	{
		const auto ss = BrawlOnlineCore::StageSetupCurrent();
		if (!ss.active)
			return;
		const auto actions = BrawlOnlineCore::StageSetupGetActions();
		StageStrikePacket pkt{};
		std::memcpy(pkt.magic, "S4SS", 4);
		pkt.version = 2;
		pkt.gameNum = ss.game;
		pkt.hoverStageId = g_s4ssLocalHoverStage.load(std::memory_order_relaxed);
		pkt.isOmega = g_s4ssLocalIsOmega.load(std::memory_order_relaxed);
		pkt.dsrStageId = !ss.dsrLocked.empty() ? ss.dsrLocked[0] : 0xFFu;

		const bool cursorValid = g_s4ssLocalCursorValid.load(std::memory_order_relaxed);
		const int16_t localCx = g_s4ssLocalCursorX.load(std::memory_order_relaxed);
		const int16_t localCy = g_s4ssLocalCursorY.load(std::memory_order_relaxed);
		const uint8_t localPage = g_s4ssLocalCursorPage.load(std::memory_order_relaxed);
		if (cursorValid && localCx >= 0 && localCx <= 10000 && localCy >= 0 && localCy <= 10000 && !(localCx == 0 && localCy == 0))
		{
			pkt.flags |= kS4ssFlagCursorValid;
			pkt.cursorX = localCx;
			pkt.cursorY = localCy;
		}
		else
		{
			pkt.cursorX = -1;
			pkt.cursorY = -1;
		}

		AnyonePicksCoordinator coordCopy{};
		TurnBasedSssDecidedAckState turnAckCopy{};
		SssPageSyncCrdt pageSyncCopy{};
		uint8_t activeStageFormCopy = 0u;
		{
			std::lock_guard lk(g_mtx);
			coordCopy = g_sssAnyonePicksCoord;
			turnAckCopy = g_sssTurnDecidedAck;
			pageSyncCopy = g_sssPageSyncCrdt;
			activeStageFormCopy = g_activeSetup.stageForm;
			for (int s = 0; s < 4; ++s)
			{
				pkt.fighterIds[s] = g_activeSetup.players[s].active ? g_activeSetup.players[s].fighterId : 0xFFu;
				pkt.costumeIds[s] = g_activeSetup.players[s].costumeId;
			}
		}

		uint8_t pickedByForPad = 0u;
		uint8_t pageOwnerForPad = 0u;
		uint8_t wirePage = localPage;
		if (ss.anyonePicks || coordCopy.active)
		{
			pkt.flags |= kS4ssFlagAnyonePicks;
			if (pageSyncCopy.active && pageSyncCopy.page <= 2u)
			{
				pkt.flags |= kS4ssFlagPageTurns;
				pkt.dsrStageId = pageSyncCopy.turns;
				pageOwnerForPad = pageSyncCopy.ownerSlot;
				wirePage = pageSyncCopy.page;
			}
			else if (localPage <= 2u)
			{
				pkt.flags |= kS4ssFlagPageTurns;
				pkt.dsrStageId = 0u;
				pageOwnerForPad = coordCopy.localSlot;
			}
			if (coordCopy.isHost)
			{
				if (coordCopy.decided)
				{
					pkt.flags |= kS4ssFlagDecided;
					if (coordCopy.decidedForm != 0u)
						pkt.flags |= kS4ssFlagPickOmega;
					pkt.actionCount = 1u;
					pkt.actionStages[0] = coordCopy.decidedStage;
					pkt.actionActors[0] = coordCopy.pickedBySlot;
					pickedByForPad = coordCopy.pickedBySlot;
				}
				else
				{
					pkt.actionCount = 0u;
				}
			}
			else
			{
				if (coordCopy.decided)
				{
					pkt.flags |= kS4ssFlagDecidedAck;
					if (coordCopy.decidedForm != 0u)
						pkt.flags |= kS4ssFlagPickOmega;
					pkt.actionCount = 1u;
					pkt.actionStages[0] = coordCopy.decidedStage;
					pkt.actionActors[0] = coordCopy.pickedBySlot;
					pickedByForPad = coordCopy.pickedBySlot;
				}
				else if (coordCopy.localProposed)
				{
					pkt.flags |= kS4ssFlagHasPick;
					if (coordCopy.localProposedForm != 0u)
						pkt.flags |= kS4ssFlagPickOmega;
					pkt.actionCount = 0u;
					pkt.actionStages[0] = coordCopy.localProposedStage;
					pkt.actionActors[0] = coordCopy.localSlot;
				}
				else
				{
					pkt.actionCount = 0u;
				}
			}
		}
		else
		{
			pkt.actionCount = static_cast<uint8_t>(std::min<size_t>(actions.size(), 16));
			for (uint8_t i = 0; i < pkt.actionCount; ++i)
			{
				pkt.actionActors[i] = actions[i].actorSlot;
				pkt.actionStages[i] = actions[i].stageId;
			}
			const uint16_t effectiveDecided = (turnAckCopy.active && turnAckCopy.decidedStage != 0xFFFFu)
				? turnAckCopy.decidedStage
				: ss.decidedStage;
			if (effectiveDecided != 0xFFFFu)
			{
				pkt.flags |= kS4ssFlagDecided;
				const uint8_t rawDecForm = turnAckCopy.active ? turnAckCopy.decidedForm : activeStageFormCopy;
				const uint8_t decForm = ResolveDecidedStageForm(
					ss.freePickAllStages,
					ss.alternateStages,
					ss.omegaStages,
					static_cast<uint8_t>(effectiveDecided & 0xFFu),
					rawDecForm);
				if (decForm != 0u)
					pkt.flags |= kS4ssFlagPickOmega;
				if (!turnAckCopy.active || !turnAckCopy.localDecided)
					pkt.flags |= kS4ssFlagDecidedAck;
			}
		}
		pkt.pad = PackS4ssCursorPad(wirePage, pickedByForPad, wirePage <= 2u, pageOwnerForPad);

		std::lock_guard lk(g_s4ssMtx);
		if (!g_s4ssSock.IsOpen() || g_s4ssRemotes.empty())
			return;
		pkt.actorSlot = static_cast<uint8_t>(g_s4ssLocalSlot);
		if (!ss.anyonePicks && !coordCopy.active && (pkt.flags & kS4ssFlagDecided) != 0u)
		{
			const uint16_t effectiveDecided = (turnAckCopy.active && turnAckCopy.decidedStage != 0xFFFFu)
				? turnAckCopy.decidedStage
				: ss.decidedStage;
			const uint8_t decStage8 = static_cast<uint8_t>(effectiveDecided & 0xFFu);
			const uint8_t decActor = turnAckCopy.active
				? turnAckCopy.actorSlot
				: static_cast<uint8_t>(std::clamp(g_s4ssLocalSlot, 0, 3));
			if (pkt.actionCount == 0u)
			{
				pkt.actionCount = 1u;
				pkt.actionStages[0] = decStage8;
				pkt.actionActors[0] = decActor;
			}
			else if (pkt.actionStages[pkt.actionCount - 1u] != decStage8 && pkt.actionCount < 16u)
			{
				pkt.actionStages[pkt.actionCount] = decStage8;
				pkt.actionActors[pkt.actionCount] = decActor;
				++pkt.actionCount;
			}
		}
		pkt.matchIdHash = g_s4ssMatchHash;
		g_s4ssSock.Broadcast(&pkt, sizeof(pkt), g_s4ssRemotes);
		g_s4ssNextSend = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
	}

	void SendS4ssPeerLeaveBurst() noexcept
	{
		const auto ss = BrawlOnlineCore::StageSetupCurrent();
		StageStrikePacket pkt{};
		std::memcpy(pkt.magic, "S4SS", 4);
		pkt.version = 2;
		pkt.gameNum = ss.active ? ss.game : 1u;
		pkt.flags = kS4ssFlagPeerLeave;
		pkt.hoverStageId = 0xFFu;
		pkt.cursorX = -1;
		pkt.cursorY = -1;
		pkt.dsrStageId = 0xFFu;
		pkt.pad = PackS4ssCursorPad(0xFFu, 0u, false, 0u);

		std::lock_guard lk(g_s4ssMtx);
		if (!g_s4ssSock.IsOpen() || g_s4ssRemotes.empty())
			return;
		pkt.actorSlot = static_cast<uint8_t>(g_s4ssLocalSlot);
		pkt.matchIdHash = g_s4ssMatchHash;
		const auto dcPkt = MakePairedCssDisconnectPacket(
			static_cast<uint8_t>(g_s4ssLocalSlot), g_s4ssMatchHash, 1u, 0u);
		for (int burst = 0; burst < kShutdownDisconnectBurstCount; ++burst)
		{
			auto dcCopy = dcPkt;
			dcCopy.seq = static_cast<uint32_t>(burst);
			g_s4ssSock.Broadcast(&pkt, sizeof(pkt), g_s4ssRemotes);
			g_s4ssSock.Broadcast(&dcCopy, sizeof(dcCopy), g_s4ssRemotes);
			if (burst + 1 < kShutdownDisconnectBurstCount)
				std::this_thread::sleep_for(std::chrono::milliseconds(kShutdownDisconnectBurstSpacingMs));
		}
	}

	bool PumpS4ssSocket() noexcept
	{
		bool anyApplied = false;
		bool shouldSend = false;
		bool isOpen = false;
		uint32_t matchHash = 0;
		{
			std::lock_guard lk(g_s4ssMtx);
			isOpen = g_s4ssSock.IsOpen();
			matchHash = g_s4ssMatchHash;
			if (isOpen && std::chrono::steady_clock::now() >= g_s4ssNextSend)
				shouldSend = true;
		}
		if (!isOpen)
			return false;
		if (shouldSend)
			SendS4ssPacket();

		const auto cur = BrawlOnlineCore::StageSetupCurrent();
		if (!cur.active)
			return false;

		const auto nowTp = std::chrono::steady_clock::now();
		const uint64_t nowMs = static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(
				nowTp.time_since_epoch()).count());
		const bool anyonePicksMode = cur.anyonePicks || g_sssAnyonePicksActive.load(std::memory_order_acquire);

		std::array<AnyonePicksCoordinator::PickProposal, 4> hostBatchProposals{};
		bool anyHostProposalInBatch = false;
		bool guestSendAckBurst = false;
		bool turnSendAckBurst = false;

		for (int iter = 0; iter < 64; ++iter)
		{
			uint8_t rawRx[sizeof(PreMatchPacket)]{};
			Online::UdpEndpoint fromEp{};
			int n = -1;
			int localSlotSnap = 0;
			{
				std::lock_guard lk(g_s4ssMtx);
				n = g_s4ssSock.RecvFrom(rawRx, sizeof(rawRx), &fromEp);
				localSlotSnap = g_s4ssLocalSlot;
				if (n > 0 && TryEchoCachedPreMatchPacket(g_s4ssSock, rawRx, n, fromEp, g_s4ssMatchHash))
					continue;
			}
			if (n <= 0)
				break;
			// #300: Recovery path when deciding peer already moved into Game 2+ PostStrikeCharPick
			// (S4CP) on the shared UDP/relay socket while waiting peer missed the final S4SS packet(s).
			if (!anyonePicksMode && cur.decidedStage == 0xFFFFu &&
			    n == static_cast<int>(sizeof(PreMatchPacket)) &&
			    std::memcmp(rawRx, "S4MS", 4) == 0 && rawRx[4] == 1 && rawRx[5] < 4u &&
			    static_cast<int>(rawRx[5]) != localSlotSnap)
			{
				PreMatchPacket cpRx{};
				std::memcpy(&cpRx, rawRx, sizeof(cpRx));
				uint8_t s4cpStage = 0xFFu;
				uint8_t s4cpForm = 0u;
				if (ForGloryOnline::Hygiene::UnpackS4cpDecidedStage(
					    cpRx.stageVote, cpRx.reserved[1], s4cpStage, s4cpForm) &&
				    CanAdoptS4cpDecidedStageOnSss(
					    anyonePicksMode, cur.game, cur.myTurn, cur.freePickAllStages,
					    s4cpStage, cur.page, cur.omegaStages, cur.struck, cur.dsrLocked))
				{
					if (BrawlOnlineCore::StageSetupForceDecided(cpRx.slot, s4cpStage))
					{
						{
							std::lock_guard lk(g_mtx);
							g_activeSetup.stageForm = s4cpForm;
						}
						anyApplied = true;
						turnSendAckBurst = true;
						cemuLog_log(LogType::Force,
							"[Smash4S4SS] Recovered decided stage={} [{}] form={} from peer P{} S4CP packet",
							static_cast<unsigned>(s4cpStage), Smash4StageShortName(s4cpStage),
							static_cast<unsigned>(s4cpForm), static_cast<int>(cpRx.slot) + 1);
					}
				}
				continue;
			}
			if (n == static_cast<int>(sizeof(PairedCssDisconnectPacket)) &&
			    std::memcmp(rawRx, "S4DC", 4) == 0)
			{
				PairedCssDisconnectPacket dc{};
				std::memcpy(&dc, rawRx, sizeof(dc));
				if (IsValidRemoteDisconnectPacket(dc, static_cast<uint8_t>(localSlotSnap), matchHash))
				{
					g_sssPeerLeftRemote.store(true, std::memory_order_release);
					cemuLog_log(LogType::Force, "[Smash4S4SS] Received S4DC from P{} -> exiting SSS to CSS",
						static_cast<int>(dc.slot) + 1);
					return true;
				}
				continue;
			}
			if (n == static_cast<int>(sizeof(PairedCssKeepalivePacket)) &&
			    std::memcmp(rawRx, "S4KA", 4) == 0)
			{
				PairedCssKeepalivePacket ka{};
				std::memcpy(&ka, rawRx, sizeof(ka));
				if (IsValidRemoteKeepalivePacket(ka, static_cast<uint8_t>(localSlotSnap), matchHash))
				{
					std::lock_guard lk(g_s4ssMtx);
					g_s4ssLiveness.OnPeerPacket(ka.slot, nowMs);
				}
				continue;
			}
			if (n != static_cast<int>(sizeof(StageStrikePacket)))
				continue;
			StageStrikePacket rx{};
			std::memcpy(&rx, rawRx, sizeof(rx));
			if (std::memcmp(rx.magic, "S4SS", 4) != 0 || rx.version != 2 ||
			    rx.matchIdHash != matchHash || rx.actionCount > 16)
				continue;
			if (rx.gameNum != cur.game)
			{
				bool shouldLog = false;
				{
					std::lock_guard lk(g_s4ssMtx);
					if (!g_s4ssLoggedGameNumMismatch)
					{
						g_s4ssLoggedGameNumMismatch = true;
						shouldLog = true;
					}
				}
				if (shouldLog)
				{
					cemuLog_log(LogType::Force,
						"[Smash4S4SS] Ignoring S4SS gameNum mismatch (rx.gameNum={}, local.game={}, actorSlot=P{})",
						static_cast<unsigned>(rx.gameNum), static_cast<unsigned>(cur.game),
						static_cast<int>(rx.actorSlot) + 1);
				}
				continue;
			}
			if (rx.actorSlot < 4u && static_cast<int>(rx.actorSlot) != localSlotSnap)
			{
				std::lock_guard lk(g_s4ssMtx);
				g_s4ssLiveness.OnPeerPacket(rx.actorSlot, nowMs);
			}

			uint8_t remotePage = 0xFFu;
			uint8_t padPickedBy = 0u;
			bool hasRemotePage = false;
			UnpackS4ssCursorPad(rx.pad, remotePage, padPickedBy, hasRemotePage);

			// Peer initiated Hold-Z disconnect or window close while we are on StageSelectScene.
			if ((rx.flags & kS4ssFlagPeerLeave) != 0u)
			{
				int localSlot = -1;
				{
					std::lock_guard lk(g_s4ssMtx);
					localSlot = g_s4ssLocalSlot;
				}
				if (rx.actorSlot < 4u && static_cast<int>(rx.actorSlot) != localSlot)
				{
					g_sssPeerLeftRemote.store(true, std::memory_order_release);
					cemuLog_log(LogType::Force, "[Smash4S4SS] Received kS4ssFlagPeerLeave from P{} -> exiting SSS to CSS",
						static_cast<int>(rx.actorSlot) + 1);
					return true;
				}
			}

			const bool hasCursor = ((rx.flags & kS4ssFlagCursorValid) != 0u) &&
			                       (rx.cursorX >= 0 && rx.cursorX <= 10000) &&
			                       (rx.cursorY >= 0 && rx.cursorY <= 10000) &&
			                       !(rx.cursorX == 0 && rx.cursorY == 0);
			if (rx.actorSlot < 4)
			{
				std::lock_guard lk(g_mtx);
				auto& dst = g_s4ssRemoteHover[rx.actorSlot];
				dst.valid = (rx.hoverStageId != 0xFFu) || hasCursor;
				dst.stageId = rx.hoverStageId;
				dst.isOmega = rx.isOmega;
				if (rx.hoverStageId != 0xFFu)
					dst.lastHoverMs = nowMs;
				if (hasCursor)
				{
					dst.hasCursor = true;
					dst.cursorX = rx.cursorX;
					dst.cursorY = rx.cursorY;
					dst.cursorPage = hasRemotePage ? remotePage : 0xFFu;
					dst.lastCursorMs = nowMs;
				}
			}

			if (anyonePicksMode)
			{
				if ((rx.flags & kS4ssFlagPageTurns) != 0u && hasRemotePage && rx.actorSlot < 4u)
				{
					const uint8_t remoteOwner = UnpackS4ssPageOwnerSlot(rx.pad);
					bool adopted = false;
					{
						std::lock_guard lk(g_mtx);
						adopted = g_sssPageSyncCrdt.ApplyRemotePage(rx.actorSlot, remotePage, rx.dsrStageId, remoteOwner);
					}
					if (adopted)
					{
						cemuLog_log(LogType::Force, "[Smash4S4SS] CRDT page sync adopted page={} turns={} owner=P{} (from P{})",
							static_cast<unsigned>(remotePage), static_cast<unsigned>(rx.dsrStageId),
							static_cast<int>(remoteOwner) + 1, static_cast<int>(rx.actorSlot) + 1);
					}
				}
				if ((rx.flags & kS4ssFlagHasPick) != 0u && rx.actorSlot < 4u)
				{
					const uint8_t propStage = rx.actionStages[0];
					const uint8_t propForm = ((rx.flags & kS4ssFlagPickOmega) != 0u) ? 1u : 0u;
					const bool stageAllowed = (propStage != 0u && propStage != 0xFFu) &&
					                          (cur.freePickAllStages || IsStageInList(cur.selectable, propStage));
					const bool formAllowed = (propForm == 0u) ||
					                         IsStageOmegaAllowed(cur.freePickAllStages, cur.alternateStages, cur.omegaStages, propStage);
					if (stageAllowed && formAllowed && !hostBatchProposals[rx.actorSlot].valid)
					{
						hostBatchProposals[rx.actorSlot] = { true, propStage, propForm };
						anyHostProposalInBatch = true;
					}
				}
				if ((rx.flags & kS4ssFlagDecidedAck) != 0u && rx.actorSlot < 4u)
				{
					std::lock_guard lk(g_mtx);
					if (g_sssAnyonePicksCoord.ApplyRemoteAck(rx.actorSlot))
					{
						cemuLog_log(LogType::Force, "[Smash4S4SS] Host received kFlagDecidedAck from P{} (ackedMask=0x{:x}/0x{:x})",
							static_cast<int>(rx.actorSlot) + 1,
							static_cast<unsigned>(g_sssAnyonePicksCoord.ackedRemoteMask),
							static_cast<unsigned>(g_sssAnyonePicksCoord.remoteSlotMask));
					}
				}
				if ((rx.flags & kS4ssFlagDecided) != 0u && rx.actorSlot == 0u)
				{
					const uint8_t decStage = (rx.actionCount >= 1u) ? rx.actionStages[0] : 0xFFu;
					const uint8_t decForm = ((rx.flags & kS4ssFlagPickOmega) != 0u) ? 1u : 0u;
					const uint8_t pickedBy = (rx.actionCount >= 1u) ? rx.actionActors[0] : padPickedBy;
					bool latched = false;
					{
						std::lock_guard lk(g_mtx);
						latched = g_sssAnyonePicksCoord.ApplyHostDecision(rx.actorSlot, decStage, decForm, pickedBy);
						if (latched)
							g_activeSetup.stageForm = decForm;
					}
					if (latched)
					{
						(void)BrawlOnlineCore::StageSetupForceDecided(pickedBy, decStage);
						guestSendAckBurst = true;
						anyApplied = true;
						cemuLog_log(LogType::Force, "[Smash4S4SS] Guest latched Host decision stage={} [{}] form={} pickedBy=P{}",
							static_cast<unsigned>(decStage), Smash4StageShortName(decStage),
							static_cast<unsigned>(decForm), static_cast<int>(pickedBy) + 1);
					}
				}
				else
				{
					uint8_t fbStage = 0xFFu;
					uint8_t fbForm = 0u;
					uint8_t fbPickedBy = 0u;
					if (TryAdoptHostTurnBasedPickInAnyonePicks(
							anyonePicksMode, cur.freePickAllStages,
							rx.actorSlot, rx.flags, rx.actionCount,
							rx.actionStages[0], rx.actionActors[0], rx.isOmega,
							fbStage, fbForm, fbPickedBy))
					{
						bool latched = false;
						{
							std::lock_guard lk(g_mtx);
							latched = g_sssAnyonePicksCoord.ApplyHostDecision(rx.actorSlot, fbStage, fbForm, fbPickedBy);
							if (latched)
								g_activeSetup.stageForm = fbForm;
						}
						if (latched)
						{
							(void)BrawlOnlineCore::StageSetupForceDecided(fbPickedBy, fbStage);
							guestSendAckBurst = true;
							anyApplied = true;
							cemuLog_log(LogType::Force, "[Smash4S4SS] Guest adopted Host turn-based pick stage={} [{}] form={} pickedBy=P{}",
								static_cast<unsigned>(fbStage), Smash4StageShortName(fbStage),
								static_cast<unsigned>(fbForm), static_cast<int>(fbPickedBy) + 1);
						}
					}
				}
				continue;
			}

			if ((rx.flags & kS4ssFlagDecidedAck) != 0u && rx.actorSlot < 4u &&
			    static_cast<int>(rx.actorSlot) != localSlotSnap)
			{
				std::lock_guard lk(g_mtx);
				if (g_sssTurnDecidedAck.OnPeerAck(rx.actorSlot))
				{
					cemuLog_log(LogType::Force,
						"[Smash4S4SS] Turn-based decided-stage ACK received from P{} (ackedMask=0x{:x}/0x{:x})",
						static_cast<int>(rx.actorSlot) + 1,
						static_cast<unsigned>(g_sssTurnDecidedAck.ackedPeerMask),
						static_cast<unsigned>(g_sssTurnDecidedAck.expectedPeerMask));
				}
			}

			const auto localActions = BrawlOnlineCore::StageSetupGetActions();
			const bool hadDecidedBefore = (cur.decidedStage != 0xFFFFu);
			if (rx.actionCount > localActions.size())
			{
				for (uint8_t i = static_cast<uint8_t>(localActions.size()); i < rx.actionCount; ++i)
				{
					const bool actionIsOmega = ResolveRemoteS4ssActionIsOmega(
						rx.actionStages[i], cur.omegaStages, cur.alternateStages, rx.isOmega != 0u);
					if (BrawlOnlineCore::StageSetupSyncRemoteAction(rx.actionActors[i], rx.actionStages[i]))
					{
						anyApplied = true;
						const auto afterSync = BrawlOnlineCore::StageSetupCurrent();
						if (afterSync.active && afterSync.decidedStage != 0xFFFFu)
						{
							const uint8_t rawDecForm = ((rx.flags & kS4ssFlagDecided) != 0u)
								? (((rx.flags & kS4ssFlagPickOmega) != 0u) ? 1u : 0u)
								: (ResolveRemoteS4ssActionIsOmega(
								       static_cast<uint8_t>(afterSync.decidedStage & 0xFFu),
								       afterSync.omegaStages,
								       afterSync.freePickAllStages || afterSync.alternateStages,
								       rx.isOmega != 0u) ? 1u : 0u);
							const uint8_t resolvedDecForm = ResolveDecidedStageForm(
								afterSync.freePickAllStages,
								afterSync.alternateStages,
								afterSync.omegaStages,
								static_cast<uint8_t>(afterSync.decidedStage & 0xFFu),
								rawDecForm);
							{
								std::lock_guard lk(g_mtx);
								g_activeSetup.stageForm = resolvedDecForm;
							}
							if (!hadDecidedBefore)
								turnSendAckBurst = true;
						}
#if defined(ENABLE_4GLORY_PLUGIN)
						if (IsForGloryMode() && ForGloryOnline::Extensions::IsRankedSssActive())
						{
							if (ForGloryOnline::Extensions::IsRankedSss2v2TeamsActive())
							{
								(void)ForGloryOnline::Extensions::ApplyRemoteRankedSss2v2Action(
									rx.actionActors[i], rx.actionStages[i], actionIsOmega);
							}
							else
							{
								(void)ForGloryOnline::Extensions::ApplyRemoteRankedSss1v1Action(
									rx.actionActors[i], rx.actionStages[i], actionIsOmega);
							}
						}
#endif
						cemuLog_log(LogType::Force, "[Smash4S4SS] Applied remote action idx={} actor=P{} stage={} omega={}",
							i, static_cast<int>(rx.actionActors[i]) + 1, static_cast<int>(rx.actionStages[i]),
							actionIsOmega ? 1 : 0);
					}
					else
					{
						break;
					}
				}
			}

			// #300: Fallback adoption if peer broadcast kS4ssFlagDecided with concrete decided stage
			// (e.g. drawer Omega pick or reordered strike history) and incremental replay did not latch it.
			const auto afterAllActions = BrawlOnlineCore::StageSetupCurrent();
			if (afterAllActions.active && afterAllActions.decidedStage == 0xFFFFu &&
			    (rx.flags & kS4ssFlagDecided) != 0u && rx.actionCount >= 1u &&
			    rx.actorSlot < 4u && static_cast<int>(rx.actorSlot) != localSlotSnap)
			{
				const uint8_t decStage = rx.actionStages[rx.actionCount - 1u];
				const uint8_t decActor = rx.actionActors[rx.actionCount - 1u];
				const uint8_t rawDecForm = ((rx.flags & kS4ssFlagPickOmega) != 0u) ? 1u : 0u;
				const uint8_t decForm = ResolveDecidedStageForm(
					afterAllActions.freePickAllStages,
					afterAllActions.alternateStages,
					afterAllActions.omegaStages,
					decStage,
					rawDecForm);
				const bool stageLegal = (decStage != 0u && decStage != 0xFFu) &&
				                        (afterAllActions.freePickAllStages ||
				                         IsStageInList(afterAllActions.page, decStage) ||
				                         IsStageInList(afterAllActions.omegaStages, decStage));
				if (stageLegal && BrawlOnlineCore::StageSetupForceDecided(decActor, decStage))
				{
					{
						std::lock_guard lk(g_mtx);
						g_activeSetup.stageForm = decForm;
					}
					anyApplied = true;
					turnSendAckBurst = true;
					cemuLog_log(LogType::Force,
						"[Smash4S4SS] Adopted peer kS4ssFlagDecided stage={} [{}] form={} actor=P{}",
						static_cast<unsigned>(decStage), Smash4StageShortName(decStage),
						static_cast<unsigned>(decForm), static_cast<int>(decActor) + 1);
				}
			}
		}

		if (anyonePicksMode && anyHostProposalInBatch)
		{
			bool hostLatched = false;
			uint8_t decStage = 0xFFu;
			uint8_t decForm = 0u;
			uint8_t pickedBy = 0u;
			{
				std::lock_guard lk(g_mtx);
				if (g_sssAnyonePicksCoord.ApplySimultaneousProposals(hostBatchProposals))
				{
					hostLatched = true;
					decStage = g_sssAnyonePicksCoord.decidedStage;
					decForm = g_sssAnyonePicksCoord.decidedForm;
					pickedBy = g_sssAnyonePicksCoord.pickedBySlot;
					g_activeSetup.stageForm = decForm;
				}
			}
			if (hostLatched)
			{
				(void)BrawlOnlineCore::StageSetupForceDecided(pickedBy, decStage);
				SendS4ssPacket();
				SendS4ssPacket();
				anyApplied = true;
				cemuLog_log(LogType::Force, "[Smash4S4SS] Host accepted first-pick-wins stage={} [{}] form={} pickedBy=P{}",
					static_cast<unsigned>(decStage), Smash4StageShortName(decStage),
					static_cast<unsigned>(decForm), static_cast<int>(pickedBy) + 1);
			}
		}
		if (guestSendAckBurst || turnSendAckBurst)
		{
			for (int k = 0; k < 3; ++k)
				SendS4ssPacket();
		}
		if (anyonePicksMode && cur.decidedStage == 0xFFFFu)
		{
			S4ssPeerLivenessVerdict verdict{};
			uint8_t expectedMaskSnap = 0u;
			{
				std::lock_guard lk(g_s4ssMtx);
				const uint64_t gapMs = (g_s4ssLiveness.lastTickMs > 0ull && nowMs >= g_s4ssLiveness.lastTickMs)
					? (nowMs - g_s4ssLiveness.lastTickMs)
					: 0ull;
				g_s4ssLiveness.lastTickMs = nowMs;
				const auto& disp = Smash4Online::GlobalHostDisplayTransitionState();
				if (ShouldPauseSssTimeoutForHostDisplayStall(
				        nowMs,
				        disp.lastTransitionEndMs.load(std::memory_order_acquire),
				        disp.lastStallMs.load(std::memory_order_acquire),
				        gapMs))
				{
					g_s4ssLiveness.ShiftDeadlinesForStall(gapMs);
				}
				expectedMaskSnap = g_s4ssLiveness.expectedPeerMask;
				verdict = g_s4ssLiveness.Evaluate(true, nowMs);
			}
			if (verdict.timedOut)
			{
				g_sssPeerLeftRemote.store(true, std::memory_order_release);
				cemuLog_log(LogType::Force,
					"[Smash4S4SS] Direct/Room SSS dead-peer timeout (seenMask=0x{:x}, expectedMask=0x{:x}, deadMask=0x{:x}, deadSlot=P{}, silentMs={}) -> exiting SSS to CSS",
					static_cast<unsigned>(verdict.seenPeerMask),
					static_cast<unsigned>(expectedMaskSnap),
					static_cast<unsigned>(verdict.deadPeerMask),
					static_cast<int>(verdict.deadSlot) + 1,
					static_cast<unsigned long long>(verdict.worstSilentMs));
				return true;
			}
		}
		return anyApplied;
	}



	void SendS4cpPacket() noexcept
	{
		PreMatchPacket pkt{};
		std::memcpy(pkt.magic, "S4MS", 4);
		pkt.version = 1;
		bool hasMiiPkt = false;
		PreMatchMiiPacket miiPkt{};
		bool hasHandicapPkt = false;
		uint8_t localHandicapIdxSnap = 0u;
		bool hasCustomSpecPkt = false;
		std::array<uint8_t, 4> localCustomSpecSnap{ 0u, 0u, 0u, 0u };
		bool myLockedSnap = false;
		const auto rmSnap = GetEffectiveRoomSnapshot();
		const EffectiveHandicapPolicy liveHcPol = GetActiveOnlineHandicapPolicy();
		bool isRematchSnap = false;
		bool skipStrikeSnap = false;
		int winnerSlotSnap = -1;
		uint8_t decidedStageSnap = 0xFFu;
		uint8_t decidedStageFormSnap = 0u;
		{
			std::lock_guard lk(g_mtx);
			const bool isRematch = (g_pairedRematchState == PairedRematchState::ActiveOnCss);
			isRematchSnap = isRematch;
			if (!g_charPickActive && !isRematch)
				return;
			skipStrikeSnap = g_charPickSkipStageStrike;
			winnerSlotSnap = g_charPickWinnerSlot;
			decidedStageSnap = g_activeSetup.stageId;
			decidedStageFormSnap = g_activeSetup.stageForm;
			const int mySlot = std::clamp(g_charPickHandover.localSlot, 0, 7);
			pkt.slot = static_cast<uint8_t>(mySlot);
			const auto& ps = g_activeSetup.players[mySlot];
			if (isRematch)
			{
				if (g_charPickMyLocked)
				{
					pkt.fighterId = ps.fighterId;
					pkt.costumeId = ps.costumeId;
				}
				else
				{
					pkt.fighterId = g_localCoinPlaced ? g_localLiveFighterId : 0xFFu;
					pkt.costumeId = g_localCoinPlaced ? g_localLiveCostumeId : 0u;
				}
			}
			else
			{
				pkt.fighterId = g_charPickMyLocked ? ps.fighterId : (g_localCoinPlaced ? g_localLiveFighterId : 0xFFu);
				pkt.costumeId = g_charPickMyLocked ? ps.costumeId : (g_localCoinPlaced ? g_localLiveCostumeId : 0u);
			}
			pkt.costumeId = CanonicalizeLocalWireCostumeId(
				pkt.fighterId, pkt.costumeId, GetLocalRandomWireByte());
			pkt.hasKeyConfig = ps.hasKeyConfig ? 1u : 0u;
			const auto activeSrc = static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire));
			const uint8_t localPadType = DetectActiveLocalNativeKpadPadType();
			bool localIsGc = !IsNativeKpadPadTypeU8(localPadType) && ResolveLocalIsGcForNetplay(IsForGloryMode(), activeSrc);
			if (!IsForGloryMode() && localIsGc)
			{
				uint32 detectedPhysGcPort = 0u;
				const bool hasPhysGc = nsyshid::GameCubeAdapterDevice::TryDetectFirstConnectedPhysicalPort(detectedPhysGcPort);
				const bool hasVirtGc = RollbackHarness::IsVirtualControllerActive() &&
				                       RollbackHarness::GetVirtualControllerHub().HasVirtualGcDevice();
#if defined(ENABLE_4GLORY_PLUGIN)
				localIsGc = ForGloryOnline::CoreBackend::Detail::ResolveNonForGloryLocalIsGc(
					false, static_cast<uint8_t>(activeSrc), hasPhysGc, hasVirtGc);
#else
				localIsGc = (activeSrc == LocalPadSource::GameCube) && (hasPhysGc || hasVirtGc);
#endif
			}
			const uint8_t localCtrlType = (localPadType == 3u) ? 2u : ((localPadType == 4u) ? 3u : (localIsGc ? 1u : 0u));
			g_activeSetup.players[mySlot].padType = localPadType;
			pkt.reserved[1] = static_cast<uint8_t>(
				(g_charPickMyLocked ? 1u : 0u) |
				2u |
				(isRematch ? ForGloryOnline::Hygiene::kS4cpFlagRematchSession : 0u));
			const int localCssSlot = ResolveLocalRoomCssSlot(g_inRoomSessionMode, rmSnap, mySlot);
			const uint8_t localPortCol = g_charPickMyLocked
				? ps.portColor
				: SnapshotLiveLocalPortColor(localCssSlot, g_onCssLive);
			pkt.reserved[0] = ForGloryOnline::Hygiene::PackS4cpCtrlTypeAndPortColor(
				localCtrlType, localPortCol, pkt.reserved[1]);
			const EffectiveHandicapPolicy effHcPol = liveHcPol;
			myLockedSnap = g_charPickMyLocked;
			if (effHcPol.handicapMode == 2u && effHcPol.maxHandicapPct > 0u)
			{
				const uint32_t hcCssSlot = static_cast<uint32_t>(std::clamp(localCssSlot, 0, 7));
				const uint32_t hcAddr = kVaCssSelectionBlock + hcCssSlot * kCssSlotStride + 0x18u + 0x00u;
				const uint8_t liveHcByte = (g_onCssLive && memory_isAddressRangeAccessible(hcAddr, 1u))
					? ReadU8(hcAddr)
					: g_rememberedRoomHandicapIdx;
				localHandicapIdxSnap = g_charPickMyLocked
					? ClampHandicapIdxForPolicy(ps.handicapIdx, effHcPol)
					: ResolveS4cpLockedHandicapIdx(effHcPol, g_onCssLive, liveHcByte, g_rememberedRoomHandicapIdx);
				hasHandicapPkt = true;
			}
			if (ResolveEffectiveRoomCustomFighters(g_inRoomSessionMode, g_roomRules.customFighters) &&
			    !IsMiiUiFighter(pkt.fighterId))
			{
				if (g_charPickMyLocked)
				{
					localCustomSpecSnap = ResolveS4cpLockedNonMiiCustomSpecials(
						true, pkt.fighterId, true, ps.customSpecials);
				}
				else
				{
					const uint32_t csCssSlot = static_cast<uint32_t>(std::clamp(localCssSlot, 0, 7));
					const uint32_t spVa = kVaCssSelectionBlock + csCssSlot * kCssSlotStride + 0x18u + 0x0Cu;
					std::array<uint8_t, 4> rawSp{};
					const bool hasLiveSp = g_onCssLive && memory_isAddressRangeAccessible(spVa, 4u);
					if (hasLiveSp)
					{
						for (size_t i = 0u; i < 4u; ++i)
							rawSp[i] = ReadU8(spVa + static_cast<uint32_t>(i));
					}
					localCustomSpecSnap = ResolveS4cpLockedNonMiiCustomSpecials(
						true, pkt.fighterId, hasLiveSp, rawSp);
				}
				hasCustomSpecPkt = true;
			}
			std::string outTag = ps.nametag;
#if defined(ENABLE_4GLORY_PLUGIN)
			outTag = smash4_online::filter_synced_custom_nametag(outTag);
			if (g_charPickMyLocked && IsMiiUiFighter(ps.fighterId))
			{
				smash4_online::CustomMiiSyncRecord rec{};
				const uint8_t cls = static_cast<uint8_t>(ps.fighterId - 1u);
				if (ps.hasMii)
				{
					rec.mii_class = cls;
					rec.voice = ps.miiVoice;
					rec.hat_id = ps.miiHatId;
					rec.outfit_id = ps.miiOutfitId;
					rec.fav_color = ps.miiFavColor;
					rec.flags = ps.miiCustomSize ? smash4_online::kMiiSyncFlagCustomSize : 0u;
					rec.ffl_store_data = ps.miiStoreData;
					if (!smash4_online::scrub_custom_mii_sync_record_name(rec) ||
					    !smash4_online::sanitize_custom_mii_sync_record(rec, g_activeSetup.allowCustomMiiSize))
						(void)smash4_online::build_default_custom_mii_sync_record(cls, rec);
				}
				else
				{
					(void)smash4_online::build_default_custom_mii_sync_record(cls, rec);
				}
				std::vector<uint8_t> s4m2Wire;
				if (smash4_online::encode_custom_mii_sync_wire(rec, s4m2Wire, g_activeSetup.allowCustomMiiSize) &&
				    s4m2Wire.size() == sizeof(miiPkt.s4m2))
				{
					std::memcpy(miiPkt.magic, "S4MP", 4);
					miiPkt.version = 1u;
					miiPkt.slot = pkt.slot;
					for (size_t i = 0u; i < 4u; ++i)
						miiPkt.specials[i] = (ps.customSpecials[i] <= 2u) ? ps.customSpecials[i] : 0u;
					std::memcpy(miiPkt.s4m2, s4m2Wire.data(), sizeof(miiPkt.s4m2));
					const uint32_t crc = Crc32Bytes(reinterpret_cast<const uint8_t*>(&miiPkt), 128u);
					auto* crcDst = reinterpret_cast<uint8_t*>(&miiPkt.crc32Be);
					crcDst[0] = static_cast<uint8_t>((crc >> 24u) & 0xFFu);
					crcDst[1] = static_cast<uint8_t>((crc >> 16u) & 0xFFu);
					crcDst[2] = static_cast<uint8_t>((crc >> 8u) & 0xFFu);
					crcDst[3] = static_cast<uint8_t>(crc & 0xFFu);
					hasMiiPkt = true;
				}
			}
#endif
			ForGloryOnline::Hygiene::PackS4cpNameTagAndKeyConfig(
				ps.hasKeyConfig, ps.keyConfig, outTag,
				pkt.hasKeyConfig, pkt.keyConfig, pkt.nametag);
		}
		std::lock_guard slk(g_s4cpMtx);
		if (!g_s4cpSock.IsOpen() || g_s4cpRemotes.empty())
			return;
		const uint8_t ackMask = g_s4cpTeardown.LocalAckMask();
		if (g_s4cpTeardown.receivedPeerMask != 0u)
		{
			pkt.reserved[1] |= ForGloryOnline::Hygiene::kS4cpFlagPeerLockAck;
			pkt.stageVote = ackMask;
		}
		else if (ShouldPackS4cpDecidedStage(isRematchSnap, skipStrikeSnap, winnerSlotSnap, decidedStageSnap))
		{
			ForGloryOnline::Hygiene::PackS4cpDecidedStage(
				decidedStageSnap, decidedStageFormSnap, pkt.stageVote, pkt.reserved[1]);
		}
		PreMatchHandicapPacket hcPkt{};
		if (hasHandicapPkt)
			hcPkt = PackS4hcPacket(pkt.slot, localHandicapIdxSnap, myLockedSnap, g_s4cpMatchHash);
		PreMatchCustomSpecialsPacket csPkt{};
		if (hasCustomSpecPkt)
			csPkt = PackS4csPacket(pkt.slot, /*roomCustomFightersOn=*/true, myLockedSnap, localCustomSpecSnap, g_s4cpMatchHash);
		for (const auto& [rslot, ua] : g_s4cpRemotes)
		{
			g_s4cpSock.SendTo(&pkt, sizeof(pkt), ua);
			if (hasMiiPkt)
				g_s4cpSock.SendTo(&miiPkt, sizeof(miiPkt), ua);
			if (hasHandicapPkt)
				g_s4cpSock.SendTo(&hcPkt, sizeof(hcPkt), ua);
			if (hasCustomSpecPkt)
				g_s4cpSock.SendTo(&csPkt, sizeof(csPkt), ua);
		}
		g_s4cpNextSend = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
	}

	void DisconnectPairedRematch(bool sendPacket, const std::string& notice) noexcept
	{
		{
			const std::string fields =
				std::string("{\"reason\":\"paired_disconnect\",\"local_initiated\":") +
				(sendPacket ? "true" : "false") +
				",\"notice\":" + ForGloryOnline::Hygiene::JsonEscapeString(notice) + "}";
			ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
				"quit_reason",
				Rollback::GetBootSwapCount(),
				GetCurrentSceneName(),
				ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
				StateToString(g_state.load(std::memory_order_acquire)),
				fields);
		}
		if (sendPacket)
		{
			PreMatchPacket disc{};
			std::memcpy(disc.magic, "S4MS", 4);
			disc.version = 1;
			uint8_t mySlotByte = 0u;
			uint32_t matchHashCopy = 0u;
			{
				std::lock_guard lk(g_mtx);
				mySlotByte = static_cast<uint8_t>(std::clamp(g_charPickHandover.localSlot, 0, 7));
				if (!g_charPickHandover.matchId.empty())
					matchHashCopy = static_cast<uint32_t>(Fnv1a64(g_charPickHandover.matchId) & 0xFFFFFFFFu);
			}
			disc.slot = mySlotByte;
			disc.fighterId = 0xFFu;
			disc.reserved[1] = static_cast<uint8_t>(
				2u | ForGloryOnline::Hygiene::kS4cpFlagRematchSession | ForGloryOnline::Hygiene::kS4cpFlagPeerDisconnect);
			std::lock_guard slk(g_s4cpMtx);
			if (g_s4cpSock.IsOpen() && !g_s4cpRemotes.empty())
			{
				const uint32_t useHash = (g_s4cpMatchHash != 0u) ? g_s4cpMatchHash : matchHashCopy;
				for (int k = 0; k < kShutdownDisconnectBurstCount; ++k)
				{
					const auto dcPkt = MakePairedCssDisconnectPacket(mySlotByte, useHash, 1u, static_cast<uint32_t>(k));
					for (const auto& [rslot, ua] : g_s4cpRemotes)
					{
						g_s4cpSock.SendTo(&disc, sizeof(disc), ua);
						g_s4cpSock.SendTo(&dcPkt, sizeof(dcPkt), ua);
					}
					if (k + 1 < kShutdownDisconnectBurstCount)
						std::this_thread::sleep_for(std::chrono::milliseconds(kShutdownDisconnectBurstSpacingMs));
				}
			}
		}
		if (sendPacket)
			SendS4ssPeerLeaveBurst();
		CloseS4ssSocket();
		CloseS4cpSocket();
#if defined(ENABLE_4GLORY_PLUGIN)
		ForGloryOnline::CoreBackend::Detail::ClosePersistentPreMatchRelay(/*sendDisconnectBurst=*/sendPacket);
#endif
		g_cssDisconnectHoldFrames.store(0, std::memory_order_release);
		for (auto& s : g_srcInput)
			s.holdZ.Reset(/*keepWaitRelease=*/sendPacket);
		g_forceClear1v1P2Panel.store(true, std::memory_order_release);
		{
			std::lock_guard lk(g_mtx);
			for (auto& z : g_pairedUnlockedHoldZ)
				z.Reset(/*keepWaitRelease=*/sendPacket);
			g_pairedRematchState = PairedRematchState::Idle;
			g_pairedRematchCount = 0u;
			g_pairedLastStageId = 0xFFu;
			g_pairedAllPeersUnownedDlcStageMask = 0u;
			g_setWins = {};
			g_pairedOpponentName.clear();
			g_pairedPeerEverHeardOnCss = false;
			g_pairedLastPeerRxAt = {};
			g_pairedCssPeerActive = false;
			g_pairedCssOpponentName.clear();
			g_pairedCssLocalReady = false;
			g_pairedCssRemoteReady = false;
			g_holdZTracker.Reset();
			g_directPeerConnected = false;
			g_directOpponentName.clear();
			g_activeConnectCode.clear();
			g_directRandomStagePoolKey.clear();
			g_sssAnyonePicksCoord.Clear();
			g_sssTurnDecidedAck.Reset();
			g_sssPageSyncCrdt.Clear();
			g_charPickActive = false;
			g_rankedCharPickRatedCommitted = false;
			g_rankedCharPickPreCommitMask.store(false, std::memory_order_release);
			g_charPickMyLocked = false;
			g_charPickPeerLocked = false;
			g_charPickPeerSlots = {};
			g_charPickExpectedPeerMask = 0u;
			g_charPickLockedPeerMask = 0u;
			g_charPickPeerFighter = 0xFFu;
			g_charPickPeerCostume = 0u;
			g_charPickPeerPortColor = 0xFFu;
			g_charPickPeerHasHandicap = false;
			g_charPickPeerHandicapIdx = 0u;
			g_charPickPeerHasKeyConfig = false;
			g_charPickPeerKeyConfig.fill(0);
			g_charPickPeerNametag.clear();
			g_charPickPeerName.clear();
			g_onlineCssLock = false;
			g_hasActiveHandover = false;
			g_activeHandover = {};
			g_cssLast1v1HideP2 = -1;
			g_lastCommittedPanel[1] = {};
			g_cssMsbtRefreshPending = true;
			if (!notice.empty())
				SetTransientCssErrorLocked(notice, 4);
		}
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			BrawlOnlineCore::StageSetupEnd();
			BrawlOnlineCore::NotifyMatchSessionEnded();
		}
		if (GetMatchLifecyclePhase() == MatchLifecyclePhase::CharPick ||
		    GetMatchLifecyclePhase() == MatchLifecyclePhase::CssInteractive)
		{
			TransitionPhase(MatchLifecyclePhase::CssInteractive);
		}
		BumpFilterSnapEpoch();
		UpdateOnlineCssMsbtOverrides();
		cemuLog_log(LogType::Force, "[Smash4Rematch] Disconnected paired opponent (sendPacket={}, notice='{}')",
			sendPacket ? 1 : 0, notice);
	}

	// Synchronous, idempotent Alt+F4 / WM_CLOSE / Shutdown disconnect burst: notifies any paired
	// peer across Paired CSS (S4CP/S4DC), Ranked CharPick, Stage Select (S4SS/S4DC), active match
	// transport (WiiuNet/GekkoNet kDisconnect), and persistent pre-match relay BEFORE sockets or
	// CafeSystem threads are torn down.
	void SendShutdownDisconnectBurst() noexcept
	{
		if (g_shutdownDisconnectSent.exchange(true, std::memory_order_acq_rel))
			return;

		bool wasSearching = (g_state.load(std::memory_order_acquire) == State::Searching);
		bool hasActiveOnline = false;
		bool wasPingCheckActive = false;
		uint32_t pingCheckRttMs = 0u;
		uint8_t mySlotByte = 0u;
		uint32_t matchHash = 0u;
		{
			std::lock_guard lk(g_mtx);
			wasPingCheckActive = g_pingCheckActive;
			pingCheckRttMs = g_pingCheckMeasuredMs;
			hasActiveOnline = g_hasActiveHandover || g_hasPendingNetHandover ||
				g_charPickActive || g_directPeerConnected || g_pairedCssPeerActive ||
				g_pingCheckActive || (g_pairedRematchState != PairedRematchState::Idle);
			if (!g_charPickHandover.matchId.empty())
			{
				mySlotByte = static_cast<uint8_t>(std::clamp(g_charPickHandover.localSlot, 0, 7));
				matchHash = static_cast<uint32_t>(Fnv1a64(g_charPickHandover.matchId) & 0xFFFFFFFFu);
			}
			else if (!g_activeHandover.matchId.empty())
			{
				mySlotByte = static_cast<uint8_t>(std::clamp(g_activeHandover.localSlot, 0, 7));
				matchHash = static_cast<uint32_t>(Fnv1a64(g_activeHandover.matchId) & 0xFFFFFFFFu);
			}
		}
		if (wasPingCheckActive)
		{
			for (int k = 0; k < kShutdownDisconnectBurstCount; ++k)
				SendS4pgAnswer(2u, pingCheckRttMs);
		}

		// 1. Send 3x spaced (5ms) S4CP peer-disconnect + S4DC burst if S4CP socket is open.
		{
			PreMatchPacket disc{};
			std::memcpy(disc.magic, "S4MS", 4);
			disc.version = 1u;
			disc.slot = mySlotByte;
			disc.fighterId = 0xFFu;
			disc.reserved[1] = static_cast<uint8_t>(
				2u | ForGloryOnline::Hygiene::kS4cpFlagRematchSession | ForGloryOnline::Hygiene::kS4cpFlagPeerDisconnect);
			std::lock_guard slk(g_s4cpMtx);
			if (g_s4cpSock.IsOpen() && !g_s4cpRemotes.empty())
			{
				const uint32_t useHash = (g_s4cpMatchHash != 0u) ? g_s4cpMatchHash : matchHash;
				for (int k = 0; k < kShutdownDisconnectBurstCount; ++k)
				{
					const auto dcPkt = MakePairedCssDisconnectPacket(mySlotByte, useHash, 2u, static_cast<uint32_t>(k));
					for (const auto& [rslot, ua] : g_s4cpRemotes)
					{
						g_s4cpSock.SendTo(&disc, sizeof(disc), ua);
						g_s4cpSock.SendTo(&dcPkt, sizeof(dcPkt), ua);
					}
					if (k + 1 < kShutdownDisconnectBurstCount)
						std::this_thread::sleep_for(std::chrono::milliseconds(kShutdownDisconnectBurstSpacingMs));
				}
			}
		}

		// 2. Send 3x spaced S4SS peer-leave + S4DC burst if Stage Select socket is open.
		SendS4ssPeerLeaveBurst();

		// 3. Signal strictly atomic stop on active gameplay rollback transport & close pre-match relay.
		// NEVER call Rollback::DisengageGameplayMatchRollback() (TCL::Rollback_WaitGpuIdle /
		// g_cow.Shutdown), SendDisconnectBurst() on a live WiiuNetAdapter, or
		// DisconnectWiiuNetHandover() while CafeSystem guest threads and Latte/Vulkan are
		// still running: doing so from the Win32 GUI thread races OSSched[core=0] GX2 command
		// submission (VK_ERROR_DEVICE_LOST) and unsynchronized m_transport/m_cfg fields.
		// CafeSystem::Shutdown() joins OSSchedulerEnd() + Latte_Stop() first, then
		// Rollback::OnTitleStopped() sends the gameplay kDisconnect burst + disarms CoW and
		// Smash4Online::Shutdown() / Rollback::ShutdownAll() tear down sockets cleanly.
		Rollback::RequestNetStop();
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			ForGloryOnline::CoreBackend::Detail::ClosePersistentPreMatchRelay(/*sendDisconnectBurst=*/true);
		}
#endif
		// 4. Notify mm / CoreBackend cleanly before sockets and backend threads shut down.
		// NEVER call NotifyMatchSessionEnded() here: it clears Detail::g_rankedMatchId (which
		// would suppress CoreBackend::Shutdown()'s G8.22 unfinished-Ranked window_close
		// report-leave POST during Stage Striking / Ranked CharPick / inter-game WM_CLOSE)
		// and reopens a fresh g_sm4mUdp socket right before CoreBackend::Shutdown() tears down.
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			if (wasPingCheckActive)
				BrawlOnlineCore::RankedOnPingDeclined();
			if (wasSearching)
				BrawlOnlineCore::CancelSearch();
			if (hasActiveOnline || g_inOnlineStageStrike.load(std::memory_order_acquire))
			{
				BrawlOnlineCore::StageSetupEnd();
			}
		}

		// 5. Clear local paired/direct state so no stale reconnect fires during teardown.
		CloseS4ssSocket();
		CloseS4cpSocket();
		CloseS4pgSocket();
		{
			std::lock_guard lk(g_mtx);
			g_pingCheckActive = false;
			g_pingCheckMyAnswer = 0u;
			g_pingCheckPeerAnswer = 0u;
			g_pairedRematchState = PairedRematchState::Idle;
			g_pairedPeerEverHeardOnCss = false;
			g_pairedLastPeerRxAt = {};
			g_pairedCssPeerActive = false;
			g_pairedCssOpponentName.clear();
			g_pairedCssLocalReady = false;
			g_pairedCssRemoteReady = false;
			g_directPeerConnected = false;
			g_directOpponentName.clear();
			g_activeConnectCode.clear();
			g_directRandomStagePoolKey.clear();
			g_charPickActive = false;
			g_rankedCharPickRatedCommitted = false;
			g_rankedCharPickPreCommitMask.store(false, std::memory_order_release);
		}
		cemuLog_log(LogType::Force, "[Smash4Online] Shutdown disconnect burst sent (activeOnline={}, wasSearching={})",
			hasActiveOnline ? 1 : 0, wasSearching ? 1 : 0);
	}

	void StartPairedRematchCss(const BrawlOnlineCore::MatchHandover& ho, const MatchSetup& prevSetup) noexcept
	{
		CloseS4cpSocket();
		Online::PeerUdpSocket sock;
#if defined(ENABLE_4GLORY_PLUGIN)
		std::shared_ptr<wiiunet::RelayClient> s4cpRelay;
#endif
		std::vector<std::pair<int, Online::UdpEndpoint>> remotes;
#if defined(ENABLE_4GLORY_PLUGIN)
		if (OpenPreMatchSocketWithRelayBridge(ho, sock, s4cpRelay, remotes))
		{
			if (remotes.empty())
			{
				if (s4cpRelay)
					ForGloryOnline::CoreBackend::Detail::DetachPreMatchRelayPhase(s4cpRelay);
				s4cpRelay.reset();
				sock.Close();
			}
		}
#else
		if (sock.OpenDualStack(ho.localPort) || (ho.localPort != 0 && sock.OpenDualStack(0u)))
		{
			for (const auto& p : ho.players)
			{
				if (p.isLocal || p.isBot)
					continue;
				std::vector<Online::UdpEndpoint> eps;
				AppendPlayerEndpoints(p, sock.IsV6(), eps);
				for (auto& ep : eps)
					remotes.emplace_back(p.slot, ep);
			}
			if (remotes.empty())
				sock.Close();
		}
#endif
		if (!sock.IsOpen() || remotes.empty())
		{
			DisconnectPairedRematch(false, "Opponent connection closed");
			return;
		}
		std::string peerName = "Opponent";
		for (const auto& p : ho.players)
		{
			if (!p.isLocal && !p.displayName.empty())
			{
				peerName = p.displayName;
				break;
			}
		}
		uint8_t expectedPeerMask = 0u;
		for (const auto& [rslot, ua] : remotes)
		{
			if (rslot >= 0 && rslot < 8 && rslot != ho.localSlot)
				expectedPeerMask |= static_cast<uint8_t>(1u << rslot);
		}
		g_shutdownDisconnectSent.store(false, std::memory_order_release);
		const auto nowStart = std::chrono::steady_clock::now();
		const uint32_t rematchHash = !ho.matchId.empty()
			? static_cast<uint32_t>(Fnv1a64(ho.matchId) & 0xFFFFFFFFu)
			: 0u;
		{
			std::lock_guard slk(g_s4cpMtx);
			g_s4cpSock = std::move(sock);
#if defined(ENABLE_4GLORY_PLUGIN)
			g_s4cpRelay = std::move(s4cpRelay);
#endif
			g_s4cpRemotes = std::move(remotes);
			g_s4cpNextSend = nowStart;
			g_s4kaNextSend = nowStart;
			g_s4kaSeq = 0u;
			g_s4cpMatchHash = rematchHash;
			g_s4cpTeardown.Reset(static_cast<uint8_t>(std::clamp(ho.localSlot, 0, 7)), expectedPeerMask);
		}
		{
			std::lock_guard lk(g_mtx);
			g_activeSetup = prevSetup;
			RestoreRandomPicksForRematch(g_activeSetup, g_randomPickMask, g_randomCostumePrefMask, &g_randomSlotWireBytes);
			g_pairedRematchState = PairedRematchState::ActiveOnCss;
			g_pairedOpponentName = peerName;
			g_pairedLastPeerRxAt = nowStart;
			g_pairedPeerEverHeardOnCss = false;
			g_holdZTracker.Reset();
			for (auto& z : g_pairedUnlockedHoldZ)
				z.Reset(false);
			if (ho.mode == BrawlOnlineCore::SearchMode::Direct)
			{
				g_directPeerConnected = true;
				g_directOpponentName = peerName;
			}
			g_charPickActive = true;
			g_rankedCharPickRatedCommitted = true;
			g_rankedCharPickArmCssFrame = g_cssUpdateFrame;
			g_rankedCharPickArmBootSwap = Rollback::GetBootSwapCount();
			g_rankedCharPickPreCommitMask.store(false, std::memory_order_release);
			g_charPickMyLocked = false;
			g_charPickPeerLocked = false;
			g_charPickPeerSlots = {};
			g_charPickExpectedPeerMask = expectedPeerMask;
			g_charPickLockedPeerMask = 0u;
			g_charPickWinnerSlot = -1;
			g_charPickPeerFighter = 0xFFu;
			g_charPickPeerCostume = 0u;
			g_charPickPeerPortColor = 0xFFu;
			g_charPickPeerHasHandicap = false;
			g_charPickPeerHandicapIdx = 0u;
			g_charPickPeerHasKeyConfig = false;
			g_charPickPeerKeyConfig.fill(0);
			g_charPickPeerNametag.clear();
			ClearPlayerMiiState(g_charPickPeerMii);
			g_charPickPeerName = peerName;
			g_charPickHandover = ho;
			g_charPickSkipStageStrike = (ho.mode == BrawlOnlineCore::SearchMode::Unranked);
			g_onlineCssLock = false;
			g_onlineCssTransientError.clear();
			g_cssLast1v1HideP2 = -1;
			g_lastCommittedPanel[1] = {};
			g_cssMsbtRefreshPending = true;
		}
		TransitionPhase(MatchLifecyclePhase::CssInteractive);
		SendS4cpPacket();
		UpdateOnlineCssMsbtOverrides();
		cemuLog_log(LogType::Force, "[Smash4Rematch] Stayed connected to '{}' on CSS (mode={}, localSlot={}, gamesPlayed={}) - pick character & press START or Hold Z to disconnect",
			peerName, static_cast<int>(ho.mode), ho.localSlot, g_pairedRematchCount + 1u);
	}

	void StartRankedCharPick(const BrawlOnlineCore::MatchHandover& ho, const MatchSetup& setup,
	                         int winnerSlot, bool skipStageStrike, bool preLockLocal) noexcept
	{
		CloseS4cpSocket();
		Online::PeerUdpSocket sock;
#if defined(ENABLE_4GLORY_PLUGIN)
		std::shared_ptr<wiiunet::RelayClient> s4cpRelay;
#endif
		std::vector<std::pair<int, Online::UdpEndpoint>> remotes;
#if defined(ENABLE_4GLORY_PLUGIN)
		if (OpenPreMatchSocketWithRelayBridge(ho, sock, s4cpRelay, remotes))
		{
			if (remotes.empty())
			{
				if (s4cpRelay)
					ForGloryOnline::CoreBackend::Detail::DetachPreMatchRelayPhase(s4cpRelay);
				s4cpRelay.reset();
				sock.Close();
			}
		}
#else
		if (sock.OpenDualStack(ho.localPort) || (ho.localPort != 0 && sock.OpenDualStack(0u)))
		{
			for (const auto& p : ho.players)
			{
				if (p.isLocal || p.isBot)
					continue;
				std::vector<Online::UdpEndpoint> eps;
				AppendPlayerEndpoints(p, sock.IsV6(), eps);
				for (auto& ep : eps)
					remotes.emplace_back(p.slot, ep);
			}
			if (remotes.empty())
				sock.Close();
		}
#endif
		std::string peerName = "Opponent";
		for (const auto& p : ho.players)
		{
			if (!p.isLocal && !p.displayName.empty())
			{
				peerName = p.displayName;
				break;
			}
		}
		uint8_t expectedPeerMask = 0u;
		for (const auto& [rslot, ua] : remotes)
		{
			if (rslot >= 0 && rslot < 8 && rslot != ho.localSlot)
				expectedPeerMask |= static_cast<uint8_t>(1u << rslot);
		}
		g_shutdownDisconnectSent.store(false, std::memory_order_release);
		const uint32_t cpMatchHash = !ho.matchId.empty()
			? static_cast<uint32_t>(Fnv1a64(ho.matchId) & 0xFFFFFFFFu)
			: 0u;
		{
			std::lock_guard slk(g_s4cpMtx);
			g_s4cpSock = std::move(sock);
#if defined(ENABLE_4GLORY_PLUGIN)
			g_s4cpRelay = std::move(s4cpRelay);
#endif
			g_s4cpRemotes = std::move(remotes);
			g_s4cpNextSend = std::chrono::steady_clock::now();
			g_s4cpMatchHash = cpMatchHash;
			g_s4cpTeardown.Reset(static_cast<uint8_t>(std::clamp(ho.localSlot, 0, 7)), expectedPeerMask);
		}
		if (winnerSlot < 0)
			g_forceClear1v1P2Panel.store(true, std::memory_order_release);
		bool restorePrePlacedMii = false;
		uint8_t restorePrePlacedFid = 0xFFu;
		uint32_t restorePrePlacedMiiSlot = kMiiSlotInvalid;
		bool restorePrePlacedAllowCustomSize = false;
		const uint64_t armBootSwapNow = Rollback::GetBootSwapCount();
		const bool deferRankedRatedCommit =
			(ho.mode == BrawlOnlineCore::SearchMode::Ranked && winnerSlot < 0);
		{
			std::lock_guard lk(g_mtx);
			g_activeSetup = setup;
			g_postStrikeCharPick.active = false;
			g_charPickActive = true;
			g_rankedCharPickRatedCommitted = !deferRankedRatedCommit;
			g_rankedCharPickArmCssFrame = g_cssUpdateFrame;
			g_rankedCharPickArmBootSwap = armBootSwapNow;
			g_rankedCharPickPreCommitMask.store(deferRankedRatedCommit, std::memory_order_release);
			g_charPickMyLocked = preLockLocal;
			g_charPickPeerLocked = false;
			g_charPickPeerSlots = {};
			g_charPickExpectedPeerMask = expectedPeerMask;
			g_charPickLockedPeerMask = 0u;
			g_charPickWinnerSlot = winnerSlot;
			g_charPickPeerFighter = 0xFFu;
			g_charPickPeerCostume = 0u;
			g_charPickPeerPortColor = 0xFFu;
			g_charPickPeerHasHandicap = false;
			g_charPickPeerHandicapIdx = 0u;
			g_charPickPeerHasKeyConfig = false;
			g_charPickPeerKeyConfig.fill(0);
			g_charPickPeerNametag.clear();
			ClearPlayerMiiState(g_charPickPeerMii);
			g_charPickPeerName = peerName;
			g_rankedOpponentName = peerName;
			const auto cpNow = std::chrono::steady_clock::now();
			g_charPickDeadline = cpNow + std::chrono::seconds(kCharPickSeconds);
			g_cssLastCharPickSecRendered = -1;
			g_charPickHandover = ho;
			g_charPickSkipStageStrike = skipStageStrike;
			g_roomLocalReady = false;
			g_onlineCssLock = preLockLocal;
			g_onlineCssTransientError.clear();
			g_cssLast1v1HideP2 = -1;
			if (winnerSlot < 0)
			{
				g_lastCommittedPanel[1] = {};
				// BrawlOnline Game 1 Blind Pick parity: when returning from Waiting Room to Ranked CSS,
				// pre-place P1's coin on their searched fighter while keeping CSS unlocked so they can switch or press START.
				if (!g_inRoomSessionMode && !preLockLocal && !g_localCoinPlaced && g_rememberedFighterId != 0xFFu)
				{
					g_localCoinPlaced = true;
					g_localLiveFighterId = g_rememberedFighterId;
					g_localLiveCostumeId = g_rememberedCostumeId;
					g_pendingLocalCommit = true;
					g_pendingLocalCommitSlot = 0;
					g_pendingLocalCommitFid = g_rememberedFighterId;
					g_pendingLocalCommitCid = g_rememberedCostumeId;
					g_pendingLocalCommitTeam = 0u;
					if (g_rememberedFighterId >= 1u && g_rememberedFighterId <= 3u)
					{
						restorePrePlacedMii = true;
						restorePrePlacedFid = g_rememberedFighterId;
						restorePrePlacedMiiSlot = g_rememberedMiiSlot;
						restorePrePlacedAllowCustomSize = g_activeSetup.allowCustomMiiSize;
					}
				}
			}
			else
			{
				// Game 2+ CharPick: keep remembered coin cleanly placed on its roster tile;
				// READY TO FIGHT! banner is strictly gated by ComputeOnlineCssMayLock() so waiting
				// players never see a premature banner while their coin stays aligned to its tile.
				// Also repair a reverted default/invalid Mii save slot without clobbering an explicit
				// user pick or a newly selected custom Mii slot (Yonaga G2+ Mii CharPick edge case).
				g_cssReadyBannerShown = false;
				g_cssCoinPosSync.InvalidateSlot(0);
				if (!g_inRoomSessionMode && !preLockLocal && g_localCoinPlaced &&
				    g_rememberedFighterId >= 1u && g_rememberedFighterId <= 3u &&
				    !g_cssVisitMiiRestore.HasUserSelected())
				{
					const uint32_t sb0Va = kVaCssSelectionBlock;
					const uint32_t liveMiiSlot = memory_isAddressRangeAccessible(sb0Va + 0x18u + 0x40u, 4u)
						? ReadBE32(sb0Va + 0x18u + 0x40u)
						: ForGloryOnline::Hygiene::kInvalidMiiSaveSlot;
					const uint32_t defClassSlot = static_cast<uint32_t>(g_rememberedFighterId - 1u);
					if (liveMiiSlot < ForGloryOnline::Hygiene::kMaxValidMiiSaveSlots && liveMiiSlot != defClassSlot)
					{
						g_rememberedMiiSlot = liveMiiSlot;
						g_cssVisitMiiRestore.MarkRestored();
					}
					else if (g_rememberedMiiSlot < ForGloryOnline::Hygiene::kMaxValidMiiSaveSlots &&
					         g_rememberedMiiSlot != defClassSlot)
					{
						restorePrePlacedMii = true;
						restorePrePlacedFid = g_rememberedFighterId;
						restorePrePlacedMiiSlot = g_rememberedMiiSlot;
						restorePrePlacedAllowCustomSize = g_activeSetup.allowCustomMiiSize;
					}
				}
			}
			if (preLockLocal)
				g_cssReadyBannerShown = false;
			g_cssMsbtRefreshPending = true;
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		if (restorePrePlacedMii)
		{
			const smash4_online::CssMiiSpecialsOverride miiSpecSnap = SnapshotCssMiiSpecialsOverride();
			const uint32_t restoredSlot = ForGloryOnline::Extensions::RestoreCustomMiiToGuestCssSlot(
				0u, restorePrePlacedFid, restorePrePlacedMiiSlot, restorePrePlacedAllowCustomSize,
				/*injectGuestMiiManager=*/true,
				miiSpecSnap.active ? &miiSpecSnap : nullptr);
			if (restoredSlot < ForGloryOnline::Hygiene::kMaxValidMiiSaveSlots)
			{
				std::lock_guard lk(g_mtx);
				g_rememberedMiiSlot = restoredSlot;
			}
		}
#endif
		// Ranked rated-leave boundary:
		// - On Game 2+ post-strike CharPick (winnerSlot >= 0), Game 1 already passed stage select
		//   so RankedOnStageSelect() is idempotent and opponent name stays unmasked.
		// - On Game 1 Blind Pick (winnerSlot < 0), DO NOT call RankedOnStageSelect() here before
		//   CSS renders: opponent's name stays masked until CSS ticks >= 5 live frames and completes
		//   a live swap boundary in OnFrameBoundary(), then commits RankedOnStageSelect() + unmasks.
		if (!deferRankedRatedCommit && ho.mode == BrawlOnlineCore::SearchMode::Ranked &&
		    BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			BrawlOnlineCore::RankedOnStageSelect();
		}
		TransitionPhase(MatchLifecyclePhase::CharPick);
		SendS4cpPacket();
		UpdateOnlineCssMsbtOverrides();
		cemuLog_log(LogType::Force, "[Smash4S4CP] Entered State::RankedCharPick (localSlot={}, localPort={}, winnerSlot={}, preLock={}, deferRatedCommit={}, peer='{}')",
			ho.localSlot, ho.localPort, winnerSlot, preLockLocal ? 1 : 0, deferRankedRatedCommit ? 1 : 0, peerName);
	}

	void StartAfterPreMatch(const BrawlOnlineCore::MatchHandover& ho, const MatchSetup& setup,
	                        bool enableCharPick, bool skipStageStrike, bool preLockLocal) noexcept
	{
		{
			std::lock_guard lk(g_mtx);
			g_onlineCssTransientError.clear();
		}
		if (ho.mode == BrawlOnlineCore::SearchMode::Direct)
		{
			std::lock_guard lk(g_mtx);
			g_directPeerConnected = true;
			for (const auto& p : ho.players)
			{
				if (!p.isLocal && !p.displayName.empty())
				{
					g_directOpponentName = p.displayName;
					break;
				}
			}
		}
		else if (ho.mode == BrawlOnlineCore::SearchMode::Ranked)
		{
			std::lock_guard lk(g_mtx);
			for (const auto& p : ho.players)
			{
				if (!p.isLocal && !p.displayName.empty())
				{
					g_rankedOpponentName = p.displayName;
					break;
				}
			}
		}

		bool inRoomNow = false;
		uint8_t roomStageChoice = 0u;
		{
			std::lock_guard lk(g_mtx);
			inRoomNow = g_inRoomSessionMode;
			roomStageChoice = g_roomRules.stageChoice;
		}
		const bool directAnyonePicks = IsDirectAnyonePicksMode(ho.mode, inRoomNow);
		const bool useStageStrike = ShouldEnterStageSelectForMode(ho.mode, inRoomNow, roomStageChoice, skipStageStrike);
		if ((ho.mode == BrawlOnlineCore::SearchMode::Ranked || inRoomNow) && enableCharPick)
		{
			const bool effectiveSkipStrike = skipStageStrike || !useStageStrike;
			StartRankedCharPick(ho, setup, -1, effectiveSkipStrike, preLockLocal);
			return;
		}
		if (useStageStrike && g_seqSceneThis >= 0x10000000u && g_hasBuildMatchFromCss && g_hasStateStackReplaceTop)
		{
			{
				std::lock_guard lk(g_mtx);
				g_hasPendingNetHandover = true;
				g_pendingNetHandover = ho;
			}
			const uint32_t matchHash = static_cast<uint32_t>(Fnv1a64(ho.matchId) & 0xFFFFFFFFu);
			StartS4ssSocket(ho, matchHash);
			cemuLog_log(LogType::Force, "[Smash4Online] Match handover ready (matchId={}, localSlot={}, localPort={}, directAnyonePicks={}) - entering native StageSelectScene",
				ho.matchId, ho.localSlot, ho.localPort, directAnyonePicks ? 1 : 0);
			EnterStageSelectForStrike(setup, ho.localSlot, ho.starters, ho.stages, true, directAnyonePicks);
		}
		else
		{
			PublishRollbackSlotPadTypesFromSetup(setup);
			const auto slotPadTypes = ExtractSlotPadTypesFromSetup(setup);
			const uint8_t gcMask = g_gcSlotMask.load(std::memory_order_acquire);
			if (auto err = ConfigureGameplayNetForActiveEngine(ho, gcMask, &slotPadTypes))
			{
				cemuLog_log(LogType::Force, "[Smash4Online] Match handover netplay configure failed: {}", *err);
				{
					std::lock_guard lk(g_mtx);
					g_directPeerConnected = false;
					g_directOpponentName.clear();
					g_activeConnectCode.clear();
					g_directRandomStagePoolKey.clear();
					g_hasActiveHandover = false;
					g_activeHandover = {};
					g_cssMsbtRefreshPending = true;
				}
				g_forceClear1v1P2Panel.store(true, std::memory_order_release);
				BrawlOnlineCore::NotifyMatchSessionEnded();
				TransitionPhase(MatchLifecyclePhase::CssInteractive);
				UpdateOnlineCssMsbtOverrides();
			}
			else
			{
				cemuLog_log(LogType::Force, "[Smash4Online] Matchmaking/Room handover ready (matchId={}, localSlot={}, localPort={}, players={}) - launching match",
					ho.matchId, ho.localSlot, ho.localPort, ho.players.size());
				if (setup.startNetSession && !Rollback::IsNetConnected())
					(void)Rollback::StartPreMatchAsync(30000);
				RequestMatchLaunch(setup);
			}
		}
	}

	void PumpS4pgSocket() noexcept
	{
		bool active = false;
		uint8_t myAns = 0;
		uint8_t peerAns = 0;
		uint32_t measuredMs = 0;
		std::chrono::steady_clock::time_point openedAt{};
		{
			std::lock_guard lk(g_mtx);
			active = g_pingCheckActive;
			myAns = g_pingCheckMyAnswer;
			peerAns = g_pingCheckPeerAnswer;
			measuredMs = g_pingCheckMeasuredMs;
			openedAt = g_pingCheckOpenedAt;
		}
		if (!active)
			return;

		static std::chrono::steady_clock::time_point s_lastPgSend{};
		const auto now = std::chrono::steady_clock::now();
		if (myAns != 0 && now >= s_lastPgSend)
		{
			SendS4pgAnswer(myAns, measuredMs);
			s_lastPgSend = now + std::chrono::milliseconds(50);
		}

		{
			std::lock_guard slk(g_s4pgMtx);
			if (g_s4pgSock.IsOpen())
			{
				for (int iter = 0; iter < 16; ++iter)
				{
					PingProbePacket rx{};
					Online::UdpEndpoint from{};
					const int n = g_s4pgSock.RecvFrom(&rx, sizeof(rx), &from);
					if (n != static_cast<int>(sizeof(rx)))
						break;
					if (std::memcmp(rx.magic, "S4PG", 4) != 0 || rx.version != 1 || rx.matchIdHash != g_s4pgMatchHash)
						continue;
					if (rx.kind == 0)
					{
						PingProbePacket pong = rx;
						pong.kind = 1;
						pong.slot = static_cast<uint8_t>(std::clamp(g_s4pgLocalSlot, 0, 3));
						g_s4pgSock.SendTo(&pong, sizeof(pong), from);
					}
					else if (rx.kind == 2 && rx.slot != static_cast<uint8_t>(g_s4pgLocalSlot) && (rx.answer == 1 || rx.answer == 2))
					{
						peerAns = rx.answer;
						g_s4pgTeardown.OnPeerTerminal(rx.slot, static_cast<uint8_t>(rx.seq & 0xFFu));
						std::lock_guard lk(g_mtx);
						g_pingCheckPeerAnswer = rx.answer;
					}
				}
			}
		}

		if ((myAns == 0 && std::chrono::duration_cast<std::chrono::seconds>(now - openedAt).count() >= 15) ||
		    (peerAns == 0 && std::chrono::duration_cast<std::chrono::seconds>(now - openedAt).count() >= 20))
		{
			myAns = 2;
			std::lock_guard lk(g_mtx);
			g_pingCheckMyAnswer = 2;
		}

		const uint64_t nowMs = SteadyNowMs();
		uint8_t decisionNow = 0u;
		if (myAns == 2 || peerAns == 2)
			decisionNow = 2u;
		else if (myAns == 1 && peerAns == 1)
			decisionNow = 1u;

		if (decisionNow != 0u)
		{
			bool shouldResend = false;
			bool drainComplete = false;
			bool ackedByPeer = false;
			{
				std::lock_guard slk(g_s4pgMtx);
				if (!g_s4pgTeardown.armed)
				{
					g_s4pgTeardownDecision = decisionNow;
					g_s4pgTeardown.Arm(nowMs);
				}
				shouldResend = g_s4pgTeardown.ShouldSend(nowMs);
				drainComplete = g_s4pgTeardown.ShouldComplete(nowMs);
				ackedByPeer = g_s4pgTeardown.AllPeersAckedUs();
			}
			const uint8_t txAns = (decisionNow == 2u) ? (myAns ? myAns : 2u) : 1u;
			if (shouldResend)
				SendS4pgAnswer(txAns, measuredMs);
			if (!drainComplete)
				return;

			if (decisionNow == 2u)
			{
				for (int k = 0; k < 3; ++k)
					SendS4pgAnswer(txAns, measuredMs);
				CloseS4pgSocket();
#if defined(ENABLE_4GLORY_PLUGIN)
				ForGloryOnline::CoreBackend::Detail::ClosePersistentPreMatchRelay(/*sendDisconnectBurst=*/true);
#endif
				{
					std::lock_guard lk(g_mtx);
					g_pingCheckActive = false;
					g_pingCheckMyAnswer = 0;
					g_pingCheckPeerAnswer = 0;
					g_codePrompt = CodePromptKind::None;
					g_codePromptError.clear();
					if (g_pendingNativePopup.purpose == NativePopupPurpose::RankedPingCheck)
						g_pendingNativePopup.valid = false;
					g_onlineCssLock = false;
					g_hasActiveHandover = false;
					g_activeHandover = {};
					SetTransientCssErrorLocked("Match cancelled (high ping)", 4);
				}
				if (g_nativePopupOpen.load(std::memory_order_acquire))
					g_pendingCloseNativePopup.store(true, std::memory_order_release);
				if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				{
					BrawlOnlineCore::RankedOnPingDeclined();
					BrawlOnlineCore::NotifyMatchSessionEnded();
				}
				TransitionPhase(MatchLifecyclePhase::CssInteractive);
				const bool requeued = StartMatchmaking(BrawlOnlineCore::SearchMode::Ranked, {});
				{
					std::lock_guard lk(g_mtx);
					if (requeued)
					{
						SetTransientCssErrorLocked("Match cancelled (high ping) - searching again", 4);
					}
					else
					{
						g_onlineCssLock = false;
						SetTransientCssErrorLocked("Match cancelled (high ping)", 4);
					}
				}
				if (!requeued)
					TransitionPhase(MatchLifecyclePhase::CssInteractive);
				cemuLog_log(LogType::Force, "[Smash4S4PG] High-ping match cancelled (myAns={}, peerAns={}, rtt={}ms, acked={}, requeued={})",
					myAns, peerAns, measuredMs, ackedByPeer ? 1 : 0, requeued ? 1 : 0);
				return;
			}

			for (int k = 0; k < 3; ++k)
				SendS4pgAnswer(1u, measuredMs);
			CloseS4pgSocket();
			BrawlOnlineCore::MatchHandover ho{};
			MatchSetup setup{};
			bool enableCp = false;
			bool skipStrike = false;
			{
				std::lock_guard lk(g_mtx);
				g_pingCheckActive = false;
				g_pingCheckMyAnswer = 0;
				g_pingCheckPeerAnswer = 0;
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				if (g_pendingNativePopup.purpose == NativePopupPurpose::RankedPingCheck)
					g_pendingNativePopup.valid = false;
				ho = g_pingCheckHandover;
				setup = g_pingCheckSetup;
				enableCp = g_pingCheckEnableCharPick;
				skipStrike = g_pingCheckSkipStageStrike;
			}
			if (g_nativePopupOpen.load(std::memory_order_acquire))
				g_pendingCloseNativePopup.store(true, std::memory_order_release);
			cemuLog_log(LogType::Force, "[Smash4S4PG] High-ping match accepted by both peers (rtt={}ms, acked={}) - proceeding",
				measuredMs, ackedByPeer ? 1 : 0);
			StartAfterPreMatch(ho, setup, enableCp, skipStrike);
		}
	}

	void PumpS4cpSocket() noexcept
	{
		bool active = false;
		bool isRematch = false;
		bool shouldSend = false;
		bool shouldSendKa = false;
		bool peerEverHeard = false;
		bool wasRankedCharPick = false;
		int localSlotCopy = 0;
		std::chrono::steady_clock::time_point deadline{};
		std::chrono::steady_clock::time_point lastPeerRx{};
		std::string peerNameCopy;
		{
			std::lock_guard lk(g_mtx);
			isRematch = (g_pairedRematchState == PairedRematchState::ActiveOnCss);
			active = g_charPickActive || isRematch;
			wasRankedCharPick = (g_charPickHandover.mode == BrawlOnlineCore::SearchMode::Ranked);
			localSlotCopy = std::clamp(g_charPickHandover.localSlot, 0, 7);
			deadline = g_charPickDeadline;
			lastPeerRx = g_pairedLastPeerRxAt;
			peerEverHeard = g_pairedPeerEverHeardOnCss;
			peerNameCopy = !g_pairedOpponentName.empty() ? g_pairedOpponentName : g_charPickPeerName;
		}
		if (!active)
			return;

		const auto now = std::chrono::steady_clock::now();
		{
			std::lock_guard slk(g_s4cpMtx);
			if (now >= g_s4cpNextSend)
				shouldSend = true;
			if (isRematch && now >= g_s4kaNextSend)
				shouldSendKa = true;
		}
		if (shouldSend)
			SendS4cpPacket();
		if (shouldSendKa)
		{
			std::lock_guard slk(g_s4cpMtx);
			if (g_s4cpSock.IsOpen() && !g_s4cpRemotes.empty())
			{
				const auto kaPkt = MakePairedCssKeepalivePacket(
					static_cast<uint8_t>(localSlotCopy), g_s4cpMatchHash, g_s4kaSeq++, true);
				for (const auto& [rslot, ua] : g_s4cpRemotes)
					g_s4cpSock.SendTo(&kaPkt, sizeof(kaPkt), ua);
			}
			g_s4kaNextSend = now + std::chrono::milliseconds(kPairedCssKeepaliveIntervalMs);
		}

		bool peerChanged = false;
		bool peerDisconnectedRematch = false;
		const EffectiveHandicapPolicy liveHcPolPump = GetActiveOnlineHandicapPolicy();
		{
			std::lock_guard slk(g_s4cpMtx);
			if (g_s4cpSock.IsOpen())
			{
				for (int iter = 0; iter < 32; ++iter)
				{
					uint8_t rxRaw[160]{};
					Online::UdpEndpoint fromEp{};
					const int n = g_s4cpSock.RecvFrom(rxRaw, sizeof(rxRaw), &fromEp);
					if (n <= 0)
						break;
					if (TryEchoCachedPreMatchPacket(g_s4cpSock, rxRaw, n, fromEp, g_s4cpMatchHash))
						continue;
					if (n == static_cast<int>(sizeof(PairedCssDisconnectPacket)) &&
					    std::memcmp(rxRaw, "S4DC", 4) == 0)
					{
						PairedCssDisconnectPacket dc{};
						std::memcpy(&dc, rxRaw, sizeof(dc));
						if (IsValidRemoteDisconnectPacket(dc, static_cast<uint8_t>(localSlotCopy), g_s4cpMatchHash))
						{
							peerDisconnectedRematch = true;
							break;
						}
						continue;
					}
					if (n == static_cast<int>(sizeof(PairedCssKeepalivePacket)) &&
					    std::memcmp(rxRaw, "S4KA", 4) == 0)
					{
						PairedCssKeepalivePacket ka{};
						std::memcpy(&ka, rxRaw, sizeof(ka));
						if (IsValidRemoteKeepalivePacket(ka, static_cast<uint8_t>(localSlotCopy), g_s4cpMatchHash))
						{
							std::lock_guard lk(g_mtx);
							if (g_pairedRematchState == PairedRematchState::ActiveOnCss)
							{
								g_pairedLastPeerRxAt = now;
								g_pairedPeerEverHeardOnCss = true;
								lastPeerRx = now;
								peerEverHeard = true;
							}
						}
						continue;
					}
#if defined(ENABLE_4GLORY_PLUGIN)
					if (n == static_cast<int>(sizeof(PreMatchMiiPacket)) &&
					    std::memcmp(rxRaw, "S4MP", 4) == 0 && rxRaw[4] == 1 && rxRaw[5] < 8)
					{
						PreMatchMiiPacket mrx{};
						std::memcpy(&mrx, rxRaw, sizeof(mrx));
						const uint32_t rxCrc =
							(static_cast<uint32_t>(rxRaw[128]) << 24u) |
							(static_cast<uint32_t>(rxRaw[129]) << 16u) |
							(static_cast<uint32_t>(rxRaw[130]) << 8u) |
							static_cast<uint32_t>(rxRaw[131]);
						if (rxCrc == Crc32Bytes(rxRaw, 128u))
						{
							std::lock_guard lk(g_mtx);
							if (mrx.slot != static_cast<uint8_t>(g_charPickHandover.localSlot))
							{
								smash4_online::CustomMiiSyncRecord rec{};
								if (smash4_online::decode_custom_mii_sync_wire(
								        mrx.s4m2, sizeof(mrx.s4m2), rec, g_activeSetup.allowCustomMiiSize))
								{
									auto populateMii = [&](PlayerSetup& dstMii) {
										dstMii.hasMii = true;
										dstMii.miiClass = rec.mii_class;
										dstMii.miiVoice = rec.voice;
										dstMii.miiHatId = rec.hat_id;
										dstMii.miiOutfitId = rec.outfit_id;
										dstMii.miiFavColor = rec.fav_color;
										dstMii.miiCustomSize = rec.has_custom_size();
										dstMii.miiStoreData = rec.ffl_store_data;
										for (size_t i = 0u; i < 4u; ++i)
											dstMii.customSpecials[i] = (mrx.specials[i] <= 2u) ? mrx.specials[i] : 0u;
									};
									populateMii(g_charPickPeerSlots[mrx.slot].mii);
									if (g_charPickHandover.players.size() <= 2u)
										populateMii(g_charPickPeerMii);
								}
							}
						}
						continue;
					}
#endif
					if (n == static_cast<int>(sizeof(PreMatchCustomSpecialsPacket)) &&
					    std::memcmp(rxRaw, "S4CS", 4) == 0)
					{
						uint8_t csSlot = 0u;
						bool csRoomOn = false;
						bool csLocked = false;
						std::array<uint8_t, 4> csSp{};
						if (UnpackS4csPacket(rxRaw, static_cast<size_t>(n),
						                     static_cast<uint8_t>(localSlotCopy), g_s4cpMatchHash,
						                     csSlot, csRoomOn, csLocked, csSp))
						{
							std::lock_guard lk(g_mtx);
							if (g_inRoomSessionMode && g_roomRules.customFighters)
							{
								auto& pSlot = g_charPickPeerSlots[csSlot];
								pSlot.hasCustomSpecials = true;
								pSlot.customSpecials = csSp;
								if (csLocked)
									pSlot.customSpecialsLocked = true;
								else if (g_pairedRematchState == PairedRematchState::ActiveOnCss)
									pSlot.customSpecialsLocked = false;
							}
						}
						continue;
					}
					if (n == static_cast<int>(sizeof(PreMatchHandicapPacket)) &&
					    std::memcmp(rxRaw, "S4HC", 4) == 0)
					{
						uint8_t hcSlot = 0u;
						uint8_t hcRawIdx = 0u;
						bool hcLocked = false;
						if (UnpackS4hcPacket(rxRaw, static_cast<size_t>(n),
						                     static_cast<uint8_t>(localSlotCopy), g_s4cpMatchHash,
						                     hcSlot, hcRawIdx, hcLocked))
						{
							std::lock_guard lk(g_mtx);
							const uint8_t clampedHc = ClampHandicapIdxForPolicy(hcRawIdx, liveHcPolPump);
							auto& pSlot = g_charPickPeerSlots[hcSlot];
							const bool hcChanged = !pSlot.hasHandicap || pSlot.handicapIdx != clampedHc ||
							                       (!pSlot.handicapLocked && hcLocked);
							pSlot.hasHandicap = true;
							pSlot.handicapIdx = clampedHc;
							if (hcLocked)
								pSlot.handicapLocked = true;
							else if (g_pairedRematchState == PairedRematchState::ActiveOnCss)
								pSlot.handicapLocked = false;
							if (g_charPickHandover.players.size() <= 2u)
							{
								g_charPickPeerHasHandicap = true;
								g_charPickPeerHandicapIdx = clampedHc;
							}
							if (hcChanged && hcLocked)
							{
								cemuLog_log(LogType::Force,
									"[Smash4S4CP] Peer slot={} handicapIdx={} ({}%)",
									static_cast<unsigned>(hcSlot),
									static_cast<unsigned>(clampedHc),
									static_cast<unsigned>(RetailHandicapDamageForIdx(clampedHc)));
							}
						}
						continue;
					}
					if (n != static_cast<int>(sizeof(PreMatchPacket)))
						continue;
					PreMatchPacket rx{};
					std::memcpy(&rx, rxRaw, sizeof(rx));
					if (std::memcmp(rx.magic, "S4MS", 4) != 0 || rx.version != 1 || rx.slot >= 8 || (rx.reserved[1] & 2u) == 0u)
						continue;
					std::lock_guard lk(g_mtx);
					if (rx.slot == static_cast<uint8_t>(g_charPickHandover.localSlot))
						continue;
					if (g_pairedRematchState == PairedRematchState::ActiveOnCss)
					{
						g_pairedLastPeerRxAt = now;
						g_pairedPeerEverHeardOnCss = true;
						lastPeerRx = now;
						peerEverHeard = true;
					}
					if ((rx.reserved[1] & ForGloryOnline::Hygiene::kS4cpFlagPeerDisconnect) != 0u)
					{
						peerDisconnectedRematch = true;
						break;
					}
					const bool locked = (rx.reserved[1] & 1u) != 0u;
					if (locked)
					{
						const uint8_t peerAckMask =
							((rx.reserved[1] & ForGloryOnline::Hygiene::kS4cpFlagPeerLockAck) != 0u)
								? rx.stageVote
								: 0u;
						g_s4cpTeardown.OnPeerTerminal(rx.slot, peerAckMask);
						const uint8_t peerPortCol = ForGloryOnline::Hygiene::UnpackS4cpPortColor(rx.reserved[0], rx.reserved[1]);
						const uint8_t peerCtrl = PreMatchPacket::UnpackCtrlType(rx.reserved[0]);
						const uint8_t peerPadType = (peerCtrl == 2u) ? 3u : ((peerCtrl == 3u) ? 4u : 0u);
						bool peerHasKc = false;
						std::array<uint8_t, 60> peerKc{};
						std::string peerCustomTag;
						ForGloryOnline::Hygiene::UnpackS4cpNameTagAndKeyConfig(
							rx.hasKeyConfig, rx.keyConfig, rx.nametag,
							peerHasKc, peerKc, peerCustomTag);
#if defined(ENABLE_4GLORY_PLUGIN)
						peerCustomTag = smash4_online::filter_synced_custom_nametag(peerCustomTag);
#endif
						auto& pSlot = g_charPickPeerSlots[rx.slot];
						const bool slotChanged =
							!pSlot.locked || pSlot.fighterId != rx.fighterId ||
							pSlot.costumeId != rx.costumeId ||
							pSlot.portColor != peerPortCol ||
							pSlot.padType != peerPadType ||
							pSlot.hasKeyConfig != peerHasKc ||
							pSlot.keyConfig != peerKc ||
							pSlot.nametag != peerCustomTag;
						const bool wasAllPeersLocked = g_charPickPeerLocked;
						pSlot.locked = true;
						pSlot.fighterId = rx.fighterId;
						pSlot.costumeId = rx.costumeId;
						pSlot.portColor = peerPortCol;
						pSlot.padType = peerPadType;
						pSlot.hasKeyConfig = peerHasKc;
						pSlot.keyConfig = peerKc;
						pSlot.nametag = peerCustomTag;
						g_charPickLockedPeerMask |= static_cast<uint8_t>(1u << rx.slot);
						const bool allPeersLockedNow = (g_charPickExpectedPeerMask != 0u)
							? AreAllExpectedS4cpPeersLocked(g_charPickExpectedPeerMask, g_charPickLockedPeerMask)
							: true;
						g_charPickPeerLocked = allPeersLockedNow;
						if (g_charPickHandover.players.size() <= 2u || g_charPickPeerFighter == 0xFFu)
						{
							g_charPickPeerFighter = rx.fighterId;
							g_charPickPeerCostume = rx.costumeId;
							g_charPickPeerPortColor = peerPortCol;
							g_charPickPeerHasKeyConfig = peerHasKc;
							g_charPickPeerKeyConfig = peerKc;
							g_charPickPeerNametag = peerCustomTag;
						}
						if (slotChanged || wasAllPeersLocked != allPeersLockedNow)
						{
							if (!wasAllPeersLocked && allPeersLockedNow && g_charPickWinnerSlot >= 0 &&
							    g_charPickHandover.localSlot != g_charPickWinnerSlot)
							{
								// Winner just locked in Ranked Bo3 Game 2+: give loser a full 45s counterpick window.
								g_charPickDeadline = now + std::chrono::seconds(kCharPickSeconds);
								g_cssLastCharPickSecRendered = -1;
								deadline = g_charPickDeadline;
							}
							if (g_charPickPeerName.empty() && !peerCustomTag.empty())
								g_charPickPeerName = peerCustomTag;
							peerChanged = true;
							cemuLog_log(LogType::Force, "[Smash4S4CP] Peer slot={} LOCKED fighter={} costume={} portCol={} kc={} tag='{}' (lockedMask=0x{:x}/0x{:x})",
								rx.slot, rx.fighterId, rx.costumeId,
								(peerPortCol != 0xFFu) ? static_cast<int>(peerPortCol) : -1,
								peerHasKc ? 1 : 0, peerCustomTag,
								static_cast<unsigned>(g_charPickLockedPeerMask),
								static_cast<unsigned>(g_charPickExpectedPeerMask));
							{
								const std::string fields =
									std::string("{\"phase\":\"peer_locked\",\"slot\":") + std::to_string(static_cast<unsigned>(rx.slot)) +
									",\"fighter\":" + std::to_string(static_cast<unsigned>(rx.fighterId)) +
									",\"costume\":" + std::to_string(static_cast<unsigned>(rx.costumeId)) +
									",\"has_kc\":" + (peerHasKc ? "true" : "false") + "}";
								ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
									"s4cp_sync",
									Rollback::GetBootSwapCount(),
									g_currentScene,
									ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
									StateToString(g_state.load(std::memory_order_acquire)),
									fields);
							}
						}
					}
					else if (g_pairedRematchState == PairedRematchState::ActiveOnCss)
					{
						// Live CSS fighter/costume preview & unlock sync in paired Unranked/Direct rematch!
						auto& pSlot = g_charPickPeerSlots[rx.slot];
						const bool wasLocked = g_charPickPeerLocked || pSlot.locked;
						if (wasLocked || g_charPickPeerFighter != rx.fighterId || g_charPickPeerCostume != rx.costumeId)
						{
							pSlot.locked = false;
							pSlot.handicapLocked = false;
							pSlot.customSpecialsLocked = false;
							pSlot.fighterId = rx.fighterId;
							pSlot.costumeId = rx.costumeId;
							g_charPickLockedPeerMask &= static_cast<uint8_t>(~(1u << rx.slot));
							g_charPickPeerLocked = false;
							g_charPickPeerFighter = rx.fighterId;
							g_charPickPeerCostume = rx.costumeId;
							if (wasLocked)
								g_s4cpTeardown.armed = false;
							peerChanged = true;
						}
					}
				}
			}
		}
		if (peerDisconnectedRematch)
		{
			const std::string opp = ResolveMaskedRankedPeerName(
				wasRankedCharPick, IsRankedOpponentNameMasked(), peerNameCopy, "Opponent");
			if (!isRematch && wasRankedCharPick && BrawlOnlineCore::IsAvailable() && g_coreInited)
				BrawlOnlineCore::RankedOnPeerGone(RankedCharPickPeerTimeoutEarlyFlag());
			DisconnectPairedRematch(false, opp + " disconnected");
			return;
		}
		if (isRematch && lastPeerRx.time_since_epoch().count() > 0)
		{
			const uint64_t silentMs = (now >= lastPeerRx)
				? static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now - lastPeerRx).count())
				: 0ull;
			if (EvaluatePairedCssPeerLiveness(true, peerEverHeard, silentMs))
			{
				const std::string opp = peerNameCopy.empty() ? "Opponent" : peerNameCopy;
				cemuLog_log(LogType::Force,
					"[Smash4Rematch] Paired CSS dead-peer timeout (heard={}, silentMs={}, opp='{}') -> disconnecting to unpaired CSS",
					peerEverHeard ? 1 : 0, static_cast<unsigned long long>(silentMs), opp);
				DisconnectPairedRematch(false, opp + " disconnected");
				return;
			}
		}
		if (peerChanged)
		{
			std::lock_guard lk(g_mtx);
			g_cssMsbtRefreshPending = true;
		}

		bool autoLock = false;
		bool needAutoLockSnap = false;
		int autoLockCssSlot = 0;
		const auto rmSnapS4cp = GetEffectiveRoomSnapshot();
		const int64_t elapsedPastDeadlineSec =
			std::chrono::duration_cast<std::chrono::seconds>(now - deadline).count();
		if (!isRematch)
		{
			std::lock_guard lk(g_mtx);
			const int mySlot = std::clamp(g_charPickHandover.localSlot, 0, 7);
			const auto td = EvaluateCharPickTimeout(
				false, g_charPickWinnerSlot, mySlot,
				g_charPickMyLocked, g_charPickPeerLocked, elapsedPastDeadlineSec);
			if (td.shouldAutoLockLocal)
			{
				autoLockCssSlot = ResolveLocalRoomCssSlot(g_inRoomSessionMode, rmSnapS4cp, mySlot);
				needAutoLockSnap = true;
			}
		}
		bool autoHasKc = false;
		std::array<uint8_t, 60> autoKc{};
		std::string autoTag;
		PlayerSetup autoMiiScratch{};
		if (needAutoLockSnap)
		{
			SnapshotLocalKeyConfigAndNameTagForMatch(autoLockCssSlot, /*projectForNetplay=*/true, autoHasKc, autoKc, autoTag);
#if defined(ENABLE_4GLORY_PLUGIN)
			autoTag = smash4_online::filter_synced_custom_nametag(autoTag);
#endif
			bool autoAllowCustomSize = false;
			uint32_t autoRemMiiSlot = kMiiSlotInvalid;
			{
				std::lock_guard lk(g_mtx);
				const int mySlotPreview = std::clamp(g_charPickHandover.localSlot, 0, 7);
				autoAllowCustomSize = g_activeSetup.allowCustomMiiSize;
				autoRemMiiSlot = g_rememberedMiiSlot;
				autoMiiScratch.fighterId = ResolveCharPickAutoLockFighter(
					g_localCoinPlaced,
					g_localLiveFighterId,
					g_activeSetup.players[mySlotPreview].fighterId,
					g_rememberedFighterId);
			}
			PopulateLocalPlayerMiiForSlot(static_cast<uint32_t>(std::max(autoLockCssSlot, 0)),
			                              autoAllowCustomSize, autoRemMiiSlot, autoMiiScratch);
		}
		bool bothLockedNow = false;
		bool peerTimedOut = false;
		{
			std::lock_guard lk(g_mtx);
			wasRankedCharPick = (g_charPickHandover.mode == BrawlOnlineCore::SearchMode::Ranked);
			const int mySlot = std::clamp(g_charPickHandover.localSlot, 0, 7);
			const auto peerDeadline =
				g_charPickDeadline + std::chrono::seconds(kCharPickGraceSeconds + kCharPickWaitTimeoutSeconds);
			const int64_t elapsedLockedSec =
				std::chrono::duration_cast<std::chrono::seconds>(now - g_charPickDeadline).count();
			const auto td = EvaluateCharPickTimeout(
				isRematch, g_charPickWinnerSlot, mySlot,
				g_charPickMyLocked, g_charPickPeerLocked, elapsedLockedSec);
			const bool peerTimedOutNow = td.shouldTimeoutPeer ||
				(!isRematch && g_charPickMyLocked && !g_charPickPeerLocked && now >= peerDeadline);
			if (td.shouldAutoLockLocal)
			{
				const int localCssSlot = ResolveLocalRoomCssSlot(g_inRoomSessionMode, rmSnapS4cp, mySlot);
				const uint8_t snappedPortCol = SnapshotLiveLocalPortColor(localCssSlot, g_onCssLive);
				const uint32_t hcCssSlot = static_cast<uint32_t>(std::clamp(localCssSlot, 0, 7));
				const uint32_t hcAddr = kVaCssSelectionBlock + hcCssSlot * kCssSlotStride + 0x18u + 0x00u;
				const uint8_t rawLiveHc = (g_onCssLive && memory_isAddressRangeAccessible(hcAddr, 1u))
					? ReadU8(hcAddr)
					: g_rememberedRoomHandicapIdx;
				const uint8_t snappedHcIdx = ResolveS4cpLockedHandicapIdx(
					liveHcPolPump, g_onCssLive, rawLiveHc, g_rememberedRoomHandicapIdx);
				g_charPickMyLocked = true;
				g_onlineCssLock = true;
				auto& dst = g_activeSetup.players[mySlot];
				dst.handicapIdx = snappedHcIdx;
				const uint8_t prevGameFid = dst.fighterId;
				const uint8_t prevGameCid = dst.costumeId;
				dst.fighterId = ResolveCharPickAutoLockFighter(
					g_localCoinPlaced, g_localLiveFighterId, prevGameFid, g_rememberedFighterId);
				if (g_localCoinPlaced && g_localLiveFighterId != 0xFFu)
					dst.costumeId = g_localLiveCostumeId;
				else if (prevGameFid != 0xFFu && dst.fighterId == prevGameFid)
					dst.costumeId = prevGameCid;
				else
					dst.costumeId = g_rememberedCostumeId;
				dst.costumeId = CanonicalizeLocalWireCostumeId(
					dst.fighterId, dst.costumeId, GetLocalRandomWireByte());
				if (g_charPickWinnerSlot >= 0 && mySlot == g_charPickWinnerSlot)
				{
					// Winner auto-locked at 45s+3s grace: grant loser a full 45s counterpick window (+3s grace +15s wait).
					g_charPickDeadline = now + std::chrono::seconds(kCharPickSeconds);
					g_cssLastCharPickSecRendered = -1;
				}
				dst.portColor = snappedPortCol;
				dst.hasKeyConfig = autoHasKc;
				dst.keyConfig = autoHasKc ? autoKc : std::array<uint8_t, 60>{};
				dst.nametag = autoTag;
				if (IsMiiUiFighter(dst.fighterId) && autoMiiScratch.hasMii && autoMiiScratch.fighterId == dst.fighterId)
				{
					dst.hasMii = true;
					dst.miiClass = autoMiiScratch.miiClass;
					dst.miiVoice = autoMiiScratch.miiVoice;
					dst.miiHatId = autoMiiScratch.miiHatId;
					dst.miiOutfitId = autoMiiScratch.miiOutfitId;
					dst.miiFavColor = autoMiiScratch.miiFavColor;
					dst.miiCustomSize = autoMiiScratch.miiCustomSize;
					dst.miiStoreData = autoMiiScratch.miiStoreData;
					dst.customSpecials = autoMiiScratch.customSpecials;
				}
				else
				{
					ClearPlayerMiiState(dst);
					const bool roomCustomOnAuto =
						ResolveEffectiveRoomCustomFighters(g_inRoomSessionMode, g_roomRules.customFighters);
					const uint32_t csCssSlot = static_cast<uint32_t>(std::clamp(localCssSlot, 0, 7));
					const uint32_t spVa = kVaCssSelectionBlock + csCssSlot * kCssSlotStride + 0x18u + 0x0Cu;
					std::array<uint8_t, 4> liveSp{};
					const bool hasLiveSp = roomCustomOnAuto && g_onCssLive && memory_isAddressRangeAccessible(spVa, 4u);
					if (hasLiveSp)
					{
						for (size_t i = 0u; i < 4u; ++i)
							liveSp[i] = ReadU8(spVa + static_cast<uint32_t>(i));
					}
					dst.customSpecials = ResolveS4cpLockedNonMiiCustomSpecials(
						roomCustomOnAuto, dst.fighterId, hasLiveSp, liveSp);
				}
				g_cssMsbtRefreshPending = true;
				autoLock = true;
			}
			else if (peerTimedOutNow)
			{
				peerTimedOut = true;
				g_charPickActive = false;
				g_rankedCharPickRatedCommitted = false;
				g_rankedCharPickPreCommitMask.store(false, std::memory_order_release);
				g_charPickMyLocked = false;
				g_charPickPeerLocked = false;
				g_charPickPeerSlots = {};
				g_charPickExpectedPeerMask = 0u;
				g_charPickLockedPeerMask = 0u;
				g_charPickWinnerSlot = -1;
				g_charPickPeerFighter = 0xFFu;
				g_charPickPeerPortColor = 0xFFu;
				g_charPickPeerHasHandicap = false;
				g_charPickPeerHandicapIdx = 0u;
				g_charPickPeerHasKeyConfig = false;
				g_charPickPeerKeyConfig.fill(0);
				g_charPickPeerNametag.clear();
				g_charPickPeerName.clear();
				ClearPlayerMiiState(g_charPickPeerMii);
				g_onlineCssLock = false;
				g_hasActiveHandover = false;
				g_activeHandover = {};
				g_cssLast1v1HideP2 = -1;
				g_lastCommittedPanel[1] = {};
				g_cssMsbtRefreshPending = true;
				SetTransientCssErrorLocked("Opponent timed out during character select", 5);
			}
			if (!peerTimedOut && g_charPickMyLocked && g_charPickPeerLocked)
			{
				bothLockedNow = true;
			}
		}
		if (autoLock)
		{
			SendS4cpPacket();
			UpdateOnlineCssMsbtOverrides();
		}
		if (peerTimedOut)
		{
			g_forceClear1v1P2Panel.store(true, std::memory_order_release);
			CloseS4cpSocket();
#if defined(ENABLE_4GLORY_PLUGIN)
			ForGloryOnline::CoreBackend::Detail::ClosePersistentPreMatchRelay(/*sendDisconnectBurst=*/true);
#endif
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				if (wasRankedCharPick)
					BrawlOnlineCore::RankedOnPeerGone(RankedCharPickPeerTimeoutEarlyFlag());
				BrawlOnlineCore::StageSetupEnd();
				BrawlOnlineCore::NotifyMatchSessionEnded();
			}
			TransitionPhase(MatchLifecyclePhase::CssInteractive);
			UpdateOnlineCssMsbtOverrides();
			cemuLog_log(LogType::Force, "[Smash4S4CP] Peer lock timed out (ranked={}) - aborting character pick to CSS",
				wasRankedCharPick ? 1 : 0);
			return;
		}
		if (bothLockedNow)
		{
			// When any locked peer picked a Mii Fighter (1..3), wait up to kS4cpPeerMiiGraceMs (450ms)
			// for the companion S4MP packet with matching mii_class before advancing to launch.
			const uint64_t nowMs = SteadyNowMs();
			{
				uint8_t missingMiiFid = 0xFFu;
				bool missingHasMii = false;
				uint8_t missingMiiClass = 0u;
				{
					std::lock_guard lk(g_mtx);
					for (const auto& p : g_charPickHandover.players)
					{
						if (p.isLocal || p.isBot || p.slot < 0 || p.slot >= 8)
							continue;
						const auto& ps = g_charPickPeerSlots[p.slot];
						const bool useSlot = (ps.fighterId != 0xFFu);
						const uint8_t fid = useSlot
							? ps.fighterId
							: ((g_charPickHandover.players.size() <= 2u) ? g_charPickPeerFighter : 0xFFu);
						const PlayerSetup* miiSrc = ResolveS4cpPeerMiiSource(
							g_charPickHandover.players.size(), useSlot, ps.mii, g_charPickPeerMii);
						if (fid >= 1u && fid <= 3u &&
						    !(miiSrc && miiSrc->hasMii && miiSrc->miiClass == static_cast<uint8_t>(fid - 1u)))
						{
							missingMiiFid = fid;
							missingHasMii = (miiSrc != nullptr && miiSrc->hasMii);
							missingMiiClass = (miiSrc != nullptr) ? miiSrc->miiClass : 0u;
							break;
						}
					}
				}
				bool waitPeerMii = false;
				{
					std::lock_guard slk(g_s4cpMtx);
					if (missingMiiFid >= 1u && missingMiiFid <= 3u)
					{
						if (g_s4cpPeerMiiSync.waitStartMs == 0u)
							g_s4cpPeerMiiSync.waitStartMs = nowMs;
						const uint64_t waitedMs = (nowMs >= g_s4cpPeerMiiSync.waitStartMs)
							? (nowMs - g_s4cpPeerMiiSync.waitStartMs)
							: 0u;
						waitPeerMii = ShouldWaitForS4cpPeerMii(
							true, missingMiiFid, missingHasMii, missingMiiClass, waitedMs);
					}
					else
					{
						g_s4cpPeerMiiSync.waitStartMs = 0u;
					}
				}
				if (waitPeerMii)
					return;
			}
			// When handicap is active (hcMode==2 && maxPct>0), wait up to kS4cpPeerHandicapGraceMs (300ms)
			// for every locked peer's companion S4HC packet before advancing to launch (#322).
			{
				bool missingPeerHc = false;
				bool hcActiveNow = false;
				{
					std::lock_guard lk(g_mtx);
					hcActiveNow = (liveHcPolPump.handicapMode == 2u && liveHcPolPump.maxHandicapPct > 0u);
					if (hcActiveNow)
					{
						for (const auto& p : g_charPickHandover.players)
						{
							if (p.isLocal || p.isBot || p.slot < 0 || p.slot >= 8)
								continue;
							if (!g_charPickPeerSlots[p.slot].handicapLocked)
							{
								missingPeerHc = true;
								break;
							}
						}
					}
				}
				bool waitPeerHc = false;
				{
					std::lock_guard slk(g_s4cpMtx);
					if (hcActiveNow && missingPeerHc)
					{
						if (g_s4cpPeerHandicapSync.waitStartMs == 0u)
							g_s4cpPeerHandicapSync.waitStartMs = nowMs;
						const uint64_t waitedMs = (nowMs >= g_s4cpPeerHandicapSync.waitStartMs)
							? (nowMs - g_s4cpPeerHandicapSync.waitStartMs)
							: 0u;
						waitPeerHc = ShouldWaitForS4cpPeerHandicap(
							true, true, false, waitedMs);
					}
					else
					{
						g_s4cpPeerHandicapSync.waitStartMs = 0u;
					}
				}
				if (waitPeerHc)
					return;
			}
			// When Room Custom Fighters is enabled, wait up to kS4cpPeerCustomSpecialsGraceMs (300ms)
			// for every locked non-Mii peer's companion locked S4CS packet before advancing to launch
			// so prior-fighter previews or {0,0,0,0} defaults can never cause a silent rematch desync.
			{
				uint8_t missingCsFid = 0xFFu;
				bool csActiveNow = false;
				{
					std::lock_guard lk(g_mtx);
					csActiveNow = ResolveEffectiveRoomCustomFighters(g_inRoomSessionMode, g_roomRules.customFighters);
					if (csActiveNow)
					{
						for (const auto& p : g_charPickHandover.players)
						{
							if (p.isLocal || p.isBot || p.slot < 0 || p.slot >= 8)
								continue;
							const auto& ps = g_charPickPeerSlots[p.slot];
							const uint8_t fid = (ps.fighterId != 0xFFu)
								? ps.fighterId
								: ((g_charPickHandover.players.size() <= 2u) ? g_charPickPeerFighter : 0xFFu);
							if (ShouldWaitForS4cpPeerCustomSpecials(
							        true, true, fid, ps.customSpecialsLocked, 0u))
							{
								missingCsFid = fid;
								break;
							}
						}
					}
				}
				bool waitPeerCs = false;
				{
					std::lock_guard slk(g_s4cpMtx);
					if (csActiveNow && missingCsFid != 0xFFu)
					{
						if (g_s4cpPeerCustomSpecSync.waitStartMs == 0u)
							g_s4cpPeerCustomSpecSync.waitStartMs = nowMs;
						const uint64_t waitedMs = (nowMs >= g_s4cpPeerCustomSpecSync.waitStartMs)
							? (nowMs - g_s4cpPeerCustomSpecSync.waitStartMs)
							: 0u;
						waitPeerCs = ShouldWaitForS4cpPeerCustomSpecials(
							true, true, missingCsFid, false, waitedMs);
					}
					else
					{
						g_s4cpPeerCustomSpecSync.waitStartMs = 0u;
					}
				}
				if (waitPeerCs)
					return;
			}
			// S4SK-style mutual-ACK bounded-linger drain so a dropped final lock packet never strands peer.
			bool shouldResend = false;
			bool drainComplete = false;
			bool ackedByPeer = false;
			{
				std::lock_guard slk(g_s4cpMtx);
				if (!g_s4cpTeardown.armed)
					g_s4cpTeardown.Arm(nowMs);
				shouldResend = g_s4cpTeardown.ShouldSend(nowMs);
				drainComplete = g_s4cpTeardown.ShouldComplete(nowMs);
				ackedByPeer = g_s4cpTeardown.AllPeersAckedUs();
			}
			if (shouldResend)
				SendS4cpPacket();
			if (!drainComplete)
				return;

			// Send final locked confirmation bursts while g_charPickMyLocked is still true
			// (never after clearing it, or paired rematch peers would see an unlock packet!).
			for (int k = 0; k < 3; ++k)
				SendS4cpPacket();

			std::vector<uint8_t> fallbackOfficialOmegaStages;
			std::vector<std::vector<uint8_t>> fallbackOfficialLinkedStages;
#if defined(ENABLE_4GLORY_PLUGIN)
			if (isRematch && IsForGloryMode())
			{
				const auto official = ForGloryOnline::CoreBackend::GetOfficialModeRuleset(
					ForGloryOnline::CoreBackend::ResolveActiveOfficialGameSlug(),
					smash4_online::OfficialPlayMode::kUnranked1v1);
				fallbackOfficialOmegaStages = official.ruleset.omega_stages;
				fallbackOfficialLinkedStages = official.ruleset.linked_stages;
			}
#endif
			BrawlOnlineCore::MatchHandover ho{};
			MatchSetup setup{};
			bool skipStrike = false;
			bool inRoomNow = false;
			{
				std::lock_guard lk(g_mtx);
				ho = g_charPickHandover;
				inRoomNow = g_inRoomSessionMode;
				g_activeSetup.customSpecialsEnabled =
					ResolveEffectiveRoomCustomFighters(inRoomNow, g_roomRules.customFighters);
				const int mySlot = std::clamp(ho.localSlot, 0, 7);
				const int localCssSlot = ResolveLocalRoomCssSlot(g_inRoomSessionMode, rmSnapS4cp, mySlot);
				const uint8_t localPortCol = g_charPickMyLocked
					? g_activeSetup.players[mySlot].portColor
					: SnapshotLiveLocalPortColor(localCssSlot, g_onCssLive);
				g_activeSetup.players[mySlot].portColor = localPortCol;
				const EffectiveHandicapPolicy effHcPolFinish = liveHcPolPump;
				const bool hcEnabledFinish = (effHcPolFinish.handicapMode == 2u && effHcPolFinish.maxHandicapPct > 0u);
				if (hcEnabledFinish)
				{
					const uint32_t hcCssSlot = static_cast<uint32_t>(std::clamp(localCssSlot, 0, 7));
					const uint32_t hcAddr = kVaCssSelectionBlock + hcCssSlot * kCssSlotStride + 0x18u + 0x00u;
					const uint8_t liveHc = (g_onCssLive && memory_isAddressRangeAccessible(hcAddr, 1u))
						? ReadU8(hcAddr)
						: g_rememberedRoomHandicapIdx;
					g_activeSetup.players[mySlot].handicapIdx = g_charPickMyLocked
						? ClampHandicapIdxForPolicy(g_activeSetup.players[mySlot].handicapIdx, effHcPolFinish)
						: ResolveS4cpLockedHandicapIdx(effHcPolFinish, g_onCssLive, liveHc, g_rememberedRoomHandicapIdx);
				}
				else
				{
					g_activeSetup.players[mySlot].handicapIdx = 0u;
				}
				for (const auto& p : ho.players)
				{
					if (p.isLocal || p.isBot || p.slot < 0 || p.slot >= 8)
						continue;
					const auto& pSlot = g_charPickPeerSlots[p.slot];
					const bool useSlot = (pSlot.fighterId != 0xFFu);
					const bool useLegacy2p = (!useSlot && ho.players.size() <= 2u && g_charPickPeerFighter != 0xFFu);
					if (!useSlot && !useLegacy2p)
						continue;
					auto& pdst = g_activeSetup.players[p.slot];
					pdst.fighterId = useSlot ? pSlot.fighterId : g_charPickPeerFighter;
					pdst.costumeId = useSlot ? pSlot.costumeId : g_charPickPeerCostume;
					pdst.portColor = useSlot ? pSlot.portColor : g_charPickPeerPortColor;
					if (useSlot)
						pdst.padType = pSlot.padType;
					if (hcEnabledFinish)
					{
						if (pSlot.hasHandicap)
							pdst.handicapIdx = ClampHandicapIdxForPolicy(pSlot.handicapIdx, effHcPolFinish);
						else if (ho.players.size() <= 2u && g_charPickPeerHasHandicap)
							pdst.handicapIdx = ClampHandicapIdxForPolicy(g_charPickPeerHandicapIdx, effHcPolFinish);
						else
							pdst.handicapIdx = ClampHandicapIdxForPolicy(pdst.handicapIdx, effHcPolFinish);
					}
					else
					{
						pdst.handicapIdx = 0u;
					}
					pdst.hasKeyConfig = useSlot ? pSlot.hasKeyConfig : g_charPickPeerHasKeyConfig;
					pdst.keyConfig = pdst.hasKeyConfig
						? (useSlot ? pSlot.keyConfig : g_charPickPeerKeyConfig)
						: std::array<uint8_t, 60>{};
					pdst.nametag = useSlot ? pSlot.nametag : g_charPickPeerNametag;
					const PlayerSetup* miiSrc = ResolveS4cpPeerMiiSource(
						ho.players.size(), useSlot, pSlot.mii, g_charPickPeerMii);
					if (IsMiiUiFighter(pdst.fighterId) && miiSrc && miiSrc->hasMii &&
					    miiSrc->miiClass == static_cast<uint8_t>(pdst.fighterId - 1u))
					{
						pdst.hasMii = true;
						pdst.miiClass = miiSrc->miiClass;
						pdst.miiVoice = miiSrc->miiVoice;
						pdst.miiHatId = miiSrc->miiHatId;
						pdst.miiOutfitId = miiSrc->miiOutfitId;
						pdst.miiFavColor = miiSrc->miiFavColor;
						pdst.miiCustomSize = miiSrc->miiCustomSize;
						pdst.miiStoreData = miiSrc->miiStoreData;
						pdst.customSpecials = miiSrc->customSpecials;
					}
					else
					{
						ClearPlayerMiiState(pdst);
						if (g_activeSetup.customSpecialsEnabled && useSlot && pSlot.hasCustomSpecials &&
						    !IsRandomOrUnselectedUiFighter(pdst.fighterId))
							pdst.customSpecials = pSlot.customSpecials;
					}
				}
				if (isRematch)
				{
					++g_pairedRematchCount;
					uint8_t nextStage = 1u;
					uint64_t nextSeed = 0u;
					const uint64_t baseSeed = Fnv1a64(ho.matchId);
					const auto& linkedPool = (!ho.linkedStages.empty() || ho.hasOfficialOmegaStages)
						? ho.linkedStages
						: fallbackOfficialLinkedStages;
					const auto& baseRematchStages = !ho.stages.empty() ? ho.stages : ho.starters;
					const std::vector<uint16_t> effectiveRematchStages =
						FilterStagePoolByUnownedDlcStages(baseRematchStages, g_pairedAllPeersUnownedDlcStageMask);
					ComputeRematchStageAndSeed(baseSeed, g_pairedRematchCount, effectiveRematchStages,
					                           g_pairedLastStageId, nextStage, nextSeed, linkedPool);
					g_activeSetup.stageId = nextStage;
					const auto& omegaPool = ho.hasOfficialOmegaStages
						? ho.omegaStages
						: fallbackOfficialOmegaStages;
					g_activeSetup.stageForm = ResolveRematchStageForm(nextStage, omegaPool);
					g_activeSetup.matchSeed = nextSeed;
					g_pairedLastStageId = nextStage;
				}
				if (IsRandomFighterId(g_activeSetup.players[mySlot].fighterId))
					g_activeSetup.players[mySlot].costumeId = GetLocalRandomWireByte();
				std::string randomTag;
				uint32_t randomGameCounter = 0u;
				smash4_online::build_random_fighter_resolve_context(
					ho.matchId, isRematch, g_pairedRematchCount, g_charPickWinnerSlot,
					g_activeGameNumber, inRoomNow, g_roomMatchSeq, randomTag, randomGameCounter,
					NormalizeRoomBestOf(g_roomRules.bestOf));
				MarkRandomPicksBeforeResolve(g_activeSetup, &g_randomPickMask, &g_randomCostumePrefMask, &g_randomSlotWireBytes);
				ResolveRandomFighters(g_activeSetup, randomTag, randomGameCounter);
				ResolveColorClashes(g_activeSetup, g_activeSetup.teamBattle);
				uint8_t rematchGcMask = g_gcSlotMask.load(std::memory_order_acquire);
				CanonicalizeHumanPadSlotsForMatch(g_activeSetup, IsForGloryMode(), rematchGcMask);
				PublishRollbackSlotPadTypesFromSetup(g_activeSetup);
				g_gcSlotMask.store(rematchGcMask, std::memory_order_release);
				setup = g_activeSetup;
				skipStrike = g_charPickSkipStageStrike;
				g_pairedRematchState = PairedRematchState::Idle;
				g_holdZTracker.Reset();
				for (auto& z : g_pairedUnlockedHoldZ)
					z.Reset(false);
				g_charPickActive = false;
				g_rankedCharPickRatedCommitted = false;
				g_rankedCharPickPreCommitMask.store(false, std::memory_order_release);
				g_charPickMyLocked = false;
				g_charPickPeerLocked = false;
				g_charPickPeerSlots = {};
				g_charPickExpectedPeerMask = 0u;
				g_charPickLockedPeerMask = 0u;
				g_charPickWinnerSlot = -1;
				g_charPickPeerHasHandicap = false;
				g_charPickPeerHandicapIdx = 0u;
				g_charPickPeerHasKeyConfig = false;
				g_charPickPeerKeyConfig.fill(0);
				g_charPickPeerNametag.clear();
				ClearPlayerMiiState(g_charPickPeerMii);
				g_onlineCssLock = false;
				g_forceClear1v1P2Panel.store(true, std::memory_order_release);
			}
			CloseS4cpSocket();
#if defined(ENABLE_4GLORY_PLUGIN)
			if (IsForGloryMode())
			{
				const int mySlotBlob = std::clamp(ho.localSlot, 0, 7);
				const auto& lpBlob = setup.players[mySlotBlob];
				if (IsMiiUiFighter(lpBlob.fighterId))
				{
					smash4_online::CustomMiiSyncRecord rec{};
					const uint8_t cls = static_cast<uint8_t>(lpBlob.fighterId - 1u);
					if (lpBlob.hasMii)
					{
						rec.mii_class = cls;
						rec.voice = lpBlob.miiVoice;
						rec.hat_id = lpBlob.miiHatId;
						rec.outfit_id = lpBlob.miiOutfitId;
						rec.fav_color = lpBlob.miiFavColor;
						rec.flags = lpBlob.miiCustomSize ? smash4_online::kMiiSyncFlagCustomSize : 0u;
						rec.ffl_store_data = lpBlob.miiStoreData;
						if (!smash4_online::scrub_custom_mii_sync_record_name(rec) ||
						    !smash4_online::sanitize_custom_mii_sync_record(rec, setup.allowCustomMiiSize))
							(void)smash4_online::build_default_custom_mii_sync_record(cls, rec);
					}
					else
					{
						(void)smash4_online::build_default_custom_mii_sync_record(cls, rec);
					}
					std::vector<uint8_t> appBlob;
					if (smash4_online::encode_handshake_app_blob(nullptr, &rec, appBlob, setup.allowCustomMiiSize))
						ForGloryOnline::CoreBackend::SetLocalHandshakeAppBlob(appBlob.data(), appBlob.size());
				}
				else
				{
					ForGloryOnline::CoreBackend::SetLocalHandshakeAppBlob(nullptr, 0u);
				}
			}
#endif
			cemuLog_log(LogType::Force, "[Smash4S4CP] Both players locked (acked={}) - advancing to Stage Select (skipStrike={})",
				ackedByPeer ? 1 : 0, skipStrike ? 1 : 0);
			{
				const std::string fields =
					std::string("{\"phase\":\"both_locked\",\"acked\":") + (ackedByPeer ? "true" : "false") +
					",\"skip_strike\":" + (skipStrike ? "true" : "false") +
					",\"local_slot\":" + std::to_string(ho.localSlot) + "}";
				ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
					"s4cp_sync",
					Rollback::GetBootSwapCount(),
					GetCurrentSceneName(),
					ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
					StateToString(g_state.load(std::memory_order_acquire)),
					fields);
			}
			if (!skipStrike && g_seqSceneThis >= 0x10000000u && g_hasBuildMatchFromCss && g_hasStateStackReplaceTop)
			{
				{
					std::lock_guard lk(g_mtx);
					g_hasPendingNetHandover = true;
					g_pendingNetHandover = ho;
				}
				const uint32_t matchHash = static_cast<uint32_t>(Fnv1a64(ho.matchId) & 0xFFFFFFFFu);
				StartS4ssSocket(ho, matchHash);
				const bool directAnyonePicks = IsDirectAnyonePicksMode(ho.mode, inRoomNow);
				EnterStageSelectForStrike(setup, ho.localSlot, ho.starters, ho.stages, true, directAnyonePicks);
			}
			else
			{
				PublishRollbackSlotPadTypesFromSetup(setup);
				const auto slotPadTypes = ExtractSlotPadTypesFromSetup(setup);
				const uint8_t gcMask = g_gcSlotMask.load(std::memory_order_acquire);
				if (auto err = ConfigureGameplayNetForActiveEngine(ho, gcMask, &slotPadTypes))
				{
					cemuLog_log(LogType::Force, "[Smash4S4CP] Post-char-pick netplay configure failed: {}", *err);
					BrawlOnlineCore::NotifyMatchSessionEnded();
					TransitionPhase(MatchLifecyclePhase::CssInteractive);
				}
				else
				{
					if (setup.startNetSession && !Rollback::IsNetConnected())
						(void)Rollback::StartPreMatchAsync(30000);
					RequestMatchLaunch(setup);
				}
			}
		}
	}

	// Fast pre-match UDP pick/KeyConfig/controller exchange + S4SK 16-byte setup-key barrier
	// + optional Ranked S4PG ping-check burst on the punched localPort before GekkoNet binds it.
	PreMatchOutcome ExchangePreMatchPicks(const BrawlOnlineCore::MatchHandover& ho, MatchSetup& setup, uint8_t& gcSlotMaskOut,
	                                      bool enforceTeamColors, bool enableCharPick, bool skipPingCheck, bool skipStageStrike,
	                                      bool localNeedsRoomCharPick, bool* needRoomCharPickOut) noexcept
	{
		if (needRoomCharPickOut)
			*needRoomCharPickOut = false;
		gcSlotMaskOut = 0u;
		const auto activeSrc = static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire));
		const uint8_t localPadType = DetectActiveLocalNativeKpadPadType();
		bool localIsGc = !IsNativeKpadPadTypeU8(localPadType) && ResolveLocalIsGcForNetplay(IsForGloryMode(), activeSrc);
		if (!IsForGloryMode() && localIsGc)
		{
			uint32 detectedPhysGcPort = 0u;
			const bool hasPhysGc = nsyshid::GameCubeAdapterDevice::TryDetectFirstConnectedPhysicalPort(detectedPhysGcPort);
			const bool hasVirtGc = RollbackHarness::IsVirtualControllerActive() &&
			                       RollbackHarness::GetVirtualControllerHub().HasVirtualGcDevice();
#if defined(ENABLE_4GLORY_PLUGIN)
			localIsGc = ForGloryOnline::CoreBackend::Detail::ResolveNonForGloryLocalIsGc(
				false, static_cast<uint8_t>(activeSrc), hasPhysGc, hasVirtGc);
#else
			localIsGc = (activeSrc == LocalPadSource::GameCube) && (hasPhysGc || hasVirtGc);
#endif
		}
		if (ho.localSlot >= 0 && ho.localSlot < 8)
		{
			setup.players[ho.localSlot].padType = localPadType;
			if (localIsGc)
				gcSlotMaskOut |= static_cast<uint8_t>(1u << ho.localSlot);
		}
		const uint8_t localCtrlType = (localPadType == 3u) ? 2u : ((localPadType == 4u) ? 3u : (localIsGc ? 1u : 0u));

		const bool hasRelayConfig = (!ho.relayHost.empty() && ho.relayPort != 0u);
		if ((ho.localPort == 0 && !hasRelayConfig) || ho.players.size() < 2)
		{
			if (enableCharPick)
				CanonicalizeSetupForPreMatchBlindPick(setup, true);
			else
			{
				bool inRoomLocal = false;
				uint16_t roomSeqLocal = 0u;
				uint8_t roomBestOfLocal = 1u;
				{
					std::lock_guard lk(g_mtx);
					inRoomLocal = g_inRoomSessionMode;
					roomSeqLocal = g_roomMatchSeq;
					roomBestOfLocal = NormalizeRoomBestOf(g_roomRules.bestOf);
				}
				std::string randomTag;
				uint32_t randomGameCounter = 0u;
				smash4_online::build_random_fighter_resolve_context(
					ho.matchId, false, 0u, -1, 1u, inRoomLocal, roomSeqLocal,
					randomTag, randomGameCounter, roomBestOfLocal);
				uint8_t rpMask = 0u;
				uint8_t rcPrefMask = 0u;
				std::array<uint8_t, 8> rpWireBytes{};
				MarkRandomPicksBeforeResolve(setup, &rpMask, &rcPrefMask, &rpWireBytes);
				{
					std::lock_guard lk(g_mtx);
					g_randomPickMask = rpMask;
					g_randomCostumePrefMask = rcPrefMask;
					g_randomSlotWireBytes = rpWireBytes;
				}
				ResolveRandomFighters(setup, randomTag, randomGameCounter);
			}
			CanonicalizeHumanPadSlotsForMatch(setup, IsForGloryMode(), gcSlotMaskOut);
			PublishRollbackSlotPadTypesFromSetup(setup);
			ResolveColorClashes(setup, enforceTeamColors);
			g_gcSlotMask.store(gcSlotMaskOut, std::memory_order_release);
			return PreMatchOutcome::Ok;
		}

		bool hasRemoteHuman = false;
		for (const auto& p : ho.players)
		{
			if (!p.isLocal && !p.isBot &&
			    (hasRelayConfig ||
			     (!p.endpointIp.empty() && p.endpointPort != 0) ||
			     (!p.lanIp.empty() && p.lanPort != 0) ||
			     (!p.endpointIp6.empty() && p.endpointPort6 != 0)))
			{
				hasRemoteHuman = true;
				break;
			}
		}
		if (!hasRemoteHuman)
		{
			if (enableCharPick)
				CanonicalizeSetupForPreMatchBlindPick(setup, true);
			else
			{
				bool inRoomLocal = false;
				uint16_t roomSeqLocal = 0u;
				uint8_t roomBestOfLocal = 1u;
				{
					std::lock_guard lk(g_mtx);
					inRoomLocal = g_inRoomSessionMode;
					roomSeqLocal = g_roomMatchSeq;
					roomBestOfLocal = NormalizeRoomBestOf(g_roomRules.bestOf);
				}
				std::string randomTag;
				uint32_t randomGameCounter = 0u;
				smash4_online::build_random_fighter_resolve_context(
					ho.matchId, false, 0u, -1, 1u, inRoomLocal, roomSeqLocal,
					randomTag, randomGameCounter, roomBestOfLocal);
				uint8_t rpMask = 0u;
				uint8_t rcPrefMask = 0u;
				std::array<uint8_t, 8> rpWireBytes{};
				MarkRandomPicksBeforeResolve(setup, &rpMask, &rcPrefMask, &rpWireBytes);
				{
					std::lock_guard lk(g_mtx);
					g_randomPickMask = rpMask;
					g_randomCostumePrefMask = rcPrefMask;
					g_randomSlotWireBytes = rpWireBytes;
				}
				ResolveRandomFighters(setup, randomTag, randomGameCounter);
			}
			CanonicalizeHumanPadSlotsForMatch(setup, IsForGloryMode(), gcSlotMaskOut);
			PublishRollbackSlotPadTypesFromSetup(setup);
			ResolveColorClashes(setup, enforceTeamColors);
			g_gcSlotMask.store(gcSlotMaskOut, std::memory_order_release);
			return PreMatchOutcome::Ok;
		}

		PreMatchPacket localPkt{};
		std::memcpy(localPkt.magic, "S4MS", 4);
		localPkt.version = 1;
		localPkt.slot = static_cast<uint8_t>(std::clamp(ho.localSlot, 0, 7));
		if (setup.players[localPkt.slot].displayName.empty() && BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto acc = BrawlOnlineCore::GetAccountInfo();
#if defined(ENABLE_4GLORY_PLUGIN)
			setup.players[localPkt.slot].displayName = ForGloryOnline::ResolveS4msDisplayName(
				setup.players[localPkt.slot].displayName, acc.displayName, acc.connectCode);
#else
			if (!acc.displayName.empty())
				setup.players[localPkt.slot].displayName = acc.displayName;
			else if (!acc.connectCode.empty())
				setup.players[localPkt.slot].displayName = acc.connectCode;
#endif
		}
		localPkt.fighterId = MaskPreMatchFighterForBlindPick(enableCharPick, setup.players[localPkt.slot].fighterId);
		localPkt.costumeId = enableCharPick
			? 0u
			: CanonicalizeLocalWireCostumeId(
				  localPkt.fighterId, setup.players[localPkt.slot].costumeId, GetLocalRandomWireByte());
		if (!enableCharPick && IsRandomFighterId(setup.players[localPkt.slot].fighterId))
			setup.players[localPkt.slot].costumeId = localPkt.costumeId;
		localPkt.hasKeyConfig = setup.players[localPkt.slot].hasKeyConfig ? 1u : 0u;
		bool onCssLive = false;
		bool inRoomMode = false;
		{
			std::lock_guard lk(g_mtx);
			onCssLive = g_onCssLive;
			inRoomMode = g_inRoomSessionMode;
		}
		const auto rmSnapS4ms = inRoomMode ? GetEffectiveRoomSnapshot() : BrawlOnlineCore::RoomSnapshot{};
		const int localCssSlot = ResolveLocalRoomCssSlot(inRoomMode, rmSnapS4ms, ho.localSlot);
		const uint8_t localPortCol = SnapshotLiveLocalPortColor(localCssSlot, onCssLive);
		setup.players[localPkt.slot].portColor = localPortCol;
		ForGloryOnline::Hygiene::PackS4msPortColor(
			localPortCol, setup.stageId, localPkt.stageVote, localPkt.reserved[1]);
		uint8_t localHandicapIdx = 0u;
		{
			const EffectiveHandicapPolicy hcPol = GetActiveOnlineHandicapPolicy();
			const uint8_t handicapMode = hcPol.handicapMode;
			const uint16_t maxHandicapPct = hcPol.maxHandicapPct;
			if (handicapMode == 2u && maxHandicapPct > 0u)
			{
				const uint32_t hcCssSlot = static_cast<uint32_t>(std::clamp(localCssSlot, 0, 7));
				const uint8_t rawIdx = ReadU8(kVaCssSelectionBlock + hcCssSlot * kCssSlotStride + 0x18u + 0x00u);
#if defined(ENABLE_4GLORY_PLUGIN)
				localHandicapIdx = smash4_online::guest_layout::clamp_handicap_idx(rawIdx, maxHandicapPct);
#else
				localHandicapIdx = ClampRetailHandicapIdx(rawIdx, maxHandicapPct);
#endif
			}
			setup.players[localPkt.slot].handicapIdx = localHandicapIdx;
		}
		localPkt.reserved[0] = PreMatchPacket::PackCtrlTypeAndHandicap(localCtrlType, localHandicapIdx);
		localPkt.reserved[1] |= 0x10u; // bit4=hasHandicapSync
		bool inRoomForCharPick = false;
		{
			std::lock_guard lk(g_mtx);
			inRoomForCharPick = g_inRoomSessionMode;
		}
		if (inRoomForCharPick && ho.players.size() >= 2u && ho.players.size() <= 4u)
		{
			localPkt.reserved[1] |= 0x40u; // bit6=roomCharPickCapable
			if (localNeedsRoomCharPick)
				localPkt.reserved[1] |= 0x20u; // bit5=needRoomCharPick
		}
		if (localPkt.hasKeyConfig)
			std::memcpy(localPkt.keyConfig, setup.players[localPkt.slot].keyConfig.data(), 60);
		{
			std::string outTag = setup.players[localPkt.slot].nametag;
#if defined(ENABLE_4GLORY_PLUGIN)
			outTag = smash4_online::filter_synced_custom_nametag(outTag);
#endif
			setup.players[localPkt.slot].nametag = outTag;
			std::strncpy(localPkt.nametag, outTag.c_str(), sizeof(localPkt.nametag) - 1);
		}

		bool hasLocalRoomRulesPkt = false;
		S4rmWireBuffer localRoomRulesPkt{};
		bool hasLocalItemMaskPkt = false;
		PreMatchItemMaskPacket localItemMaskPkt{};
		bool hasLocalCustomSpecPkt = false;
		PreMatchCustomSpecialsPacket localCustomSpecPkt{};
		bool hasLocalDlcCapsPkt = false;
		PreMatchDlcCapsPacket localDlcCapsPkt{};
		const uint32_t preMatchIdHash = static_cast<uint32_t>(Fnv1a64(ho.matchId) & 0xFFFFFFFFu);
		const uint8_t localUnownedDlcStages = GetLocalUnownedDlcStageMask();
		const uint8_t localOwnedDlcStages = static_cast<uint8_t>(~localUnownedDlcStages);
		if (!inRoomMode && localUnownedDlcStages != 0u)
		{
			localDlcCapsPkt = PackS4dlPacket(
				localPkt.slot, localOwnedDlcStages, GetLocalMissingDlcFighterMask(), preMatchIdHash);
			hasLocalDlcCapsPkt = true;
			localPkt.reserved[1] |= kS4msFlagExpectDlcCaps;
		}
		auto rebuildLocalCustomSpecPkt = [&](bool roomCustomFightersOn) {
			hasLocalCustomSpecPkt = false;
			if (!inRoomMode || !roomCustomFightersOn)
				return;
			std::array<uint8_t, 4> sp = setup.players[localPkt.slot].customSpecials;
			if (!IsMiiUiFighter(setup.players[localPkt.slot].fighterId))
			{
				const auto rmCss = GetEffectiveRoomSnapshot();
				const int localCssSlot = ResolveLocalRoomCssSlot(true, rmCss, localPkt.slot);
				const uint32_t spVa = kVaCssSelectionBlock + static_cast<uint32_t>(std::clamp(localCssSlot, 0, 7)) * kCssSlotStride + 0x18u + 0x0Cu;
				std::array<uint8_t, 4> rawSp{};
				const bool hasLiveSp = memory_isAddressRangeAccessible(spVa, 4u);
				if (hasLiveSp)
				{
					for (size_t i = 0u; i < 4u; ++i)
						rawSp[i] = ReadU8(spVa + static_cast<uint32_t>(i));
				}
				if (hasLiveSp || IsRandomOrUnselectedUiFighter(setup.players[localPkt.slot].fighterId))
				{
					sp = ResolveS4cpLockedNonMiiCustomSpecials(
						true, setup.players[localPkt.slot].fighterId, hasLiveSp, rawSp);
					setup.players[localPkt.slot].customSpecials = sp;
				}
			}
			localCustomSpecPkt = PackS4csPacket(localPkt.slot, true, false, sp, preMatchIdHash);
			hasLocalCustomSpecPkt = true;
			localPkt.reserved[1] |= kS4msFlagExpectCustomSpecials;
		};
		if (inRoomMode && setup.customSpecialsEnabled)
			rebuildLocalCustomSpecPkt(true);
		bool hasLocalCasualRulesPkt = false;
		std::array<uint8_t, smash4_online::kS4rcWireBytes> localCasualRulesPkt{};
		bool hasLocalEquipPkt = false;
		std::array<uint8_t, smash4_online::kS4eqWireBytes> localEquipPkt{};
		auto rebuildLocalEquipPkt = [&]() {
			hasLocalEquipPkt = false;
			if (!inRoomMode)
				return;
			if (!setup.customSpecialsEnabled && setup.casual.equipment_mode == 0u)
				return;
			const auto& lp = setup.players[localPkt.slot];
			smash4_online::S4eqLoadoutPacket epkt{};
			epkt.slot = localPkt.slot;
			for (size_t i = 0u; i < 4u; ++i)
				epkt.specials[i] = (lp.customSpecials[i] <= 2u) ? lp.customSpecials[i] : 0u;
			epkt.equipment = setup.casual.resolve_slot_equipment(true, lp.equipment);
			epkt.host_enforced_global =
				(setup.casual.equipment_mode == static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kHostGlobal));
			if (smash4_online::encode_s4eq_packet(epkt, localEquipPkt))
				hasLocalEquipPkt = true;
		};
		auto refreshLocalRoomRulesPkt = [&]() {
			bool inRoomNow = false;
			RoomRulesConfig rrCopy{};
			uint16_t hostRoomSeq = 0u;
			{
				std::lock_guard lk(g_mtx);
				inRoomNow = g_inRoomSessionMode;
				rrCopy = g_roomRules;
				hostRoomSeq = g_roomMatchSeq;
			}
			if (!inRoomNow || localPkt.slot != 0u)
				return;
			PreMatchRoomRulesPacket pkt{};
			std::memcpy(pkt.magic, "S4RM", 4);
			pkt.version = 1u;
			pkt.hostSlot = 0u;
			pkt.stocks = rrCopy.stocks;
			pkt.timeMinutes = rrCopy.timeMinutes;
			pkt.damageRatio = rrCopy.damageRatio;
			pkt.style = rrCopy.style;
			pkt.itemFrequency = ClampRetailItemFrequency(rrCopy.itemFrequency);
			uint8_t rflags = 0u;
			if (rrCopy.teamAttack) rflags |= 0x01u;
			if (rrCopy.pauseNormal) rflags |= 0x02u;
			if (rrCopy.scoreDisplay) rflags |= 0x04u;
			if (rrCopy.damageGauge) rflags |= 0x08u;
			if (rrCopy.dsr) rflags |= 0x10u;
			if (rrCopy.alternateStages) rflags |= 0x20u;
			rflags |= PackS4rmCustomMiiSizeFlags(rrCopy.hasCustomMiiSizeOverride, rrCopy.customMiiSize);
			pkt.flags = rflags;
			const EffectiveHandicapPolicy hostHc = GetActiveOnlineHandicapPolicy();
			pkt.stageChoice = rrCopy.stageChoice;
			pkt.bestOf = rrCopy.bestOf;
			pkt.bans = PackS4rmBansAndHandicap(
				rrCopy.bans,
				/*hasHandicapPolicy=*/true,
				hostHc.handicapMode == 2u && hostHc.maxHandicapPct > 0u,
				hostHc.maxHandicapPct);
			std::vector<uint16_t> s4rmStarters;
			std::vector<uint16_t> s4rmCps;
			PrepareHostS4rmStageListsForRandomLegal(
				rrCopy.stageChoice, localUnownedDlcStages,
				rrCopy.starters, rrCopy.counterpicks,
				ho.stages, ho.starters,
				s4rmStarters, s4rmCps);
			pkt.starterCount = static_cast<uint8_t>(std::min<size_t>(s4rmStarters.size(), kS4rmMaxStages));
			for (uint8_t i = 0u; i < pkt.starterCount; ++i)
				pkt.starters[i] = static_cast<uint8_t>(s4rmStarters[i] & 0xFFu);
			pkt.cpCount = static_cast<uint8_t>(std::min<size_t>(s4rmCps.size(), kS4rmMaxStages));
			for (uint8_t i = 0u; i < pkt.cpCount; ++i)
				pkt.counterpicks[i] = static_cast<uint8_t>(s4rmCps[i] & 0xFFu);
			pkt.strikeCount = static_cast<uint8_t>(std::min<size_t>(rrCopy.strikes.size(), 8u));
			for (uint8_t i = 0u; i < pkt.strikeCount; ++i)
				pkt.strikes[i] = rrCopy.strikes[i];
			pkt.reserved[0] = static_cast<uint8_t>(hostRoomSeq & 0xFFu);
			pkt.reserved[1] = static_cast<uint8_t>((hostRoomSeq >> 8u) & 0xFFu);
			const uint32_t rcrc = Crc32Bytes(reinterpret_cast<const uint8_t*>(&pkt), 60u);
			auto* rcrcDst = reinterpret_cast<uint8_t*>(&pkt.crc32Be);
			rcrcDst[0] = static_cast<uint8_t>((rcrc >> 24u) & 0xFFu);
			rcrcDst[1] = static_cast<uint8_t>((rcrc >> 16u) & 0xFFu);
			rcrcDst[2] = static_cast<uint8_t>((rcrc >> 8u) & 0xFFu);
			rcrcDst[3] = static_cast<uint8_t>(rcrc & 0xFFu);
			S4rmWireBuffer builtBuf{};
			std::memcpy(builtBuf.bytes.data(), &pkt, sizeof(pkt));
			builtBuf.len = sizeof(pkt);
#if defined(ENABLE_4GLORY_PLUGIN)
			{
				smash4_online::S4rmStageExtras extras{};
				extras.has_explicit_omega_stages = true;
				extras.has_explicit_linked_stages = true;
				bool haveExtras = rrCopy.hasExplicitStageExtras ||
				                  !rrCopy.omegaStages.empty() ||
				                  !rrCopy.linkedStages.empty();
				std::vector<uint16_t> effOmega16 = rrCopy.omegaStages;
				std::vector<std::vector<uint8_t>> effLinked = rrCopy.linkedStages;
				if (!haveExtras && BrawlOnlineCore::IsAvailable() && g_coreInited)
				{
					const auto rmSnap = BrawlOnlineCore::GetRoomSnapshot();
					if (rmSnap.inRoom &&
					    (rmSnap.ruleset.hasExplicitStageExtras ||
					     !rmSnap.ruleset.omegaStages.empty() ||
					     !rmSnap.ruleset.linkedStages.empty() ||
					     !rmSnap.ruleset.code.empty() ||
					     !rmSnap.ruleset.starters.empty() ||
					     !rmSnap.ruleset.counterpicks.empty()))
					{
						effOmega16 = rmSnap.ruleset.omegaStages;
						effLinked = rmSnap.ruleset.linkedStages;
						haveExtras = true;
					}
					else if (IsForGloryMode())
					{
						const auto officialMode = setup.teamBattle
							? smash4_online::OfficialPlayMode::kDoubles2v2
							: smash4_online::OfficialPlayMode::kRanked1v1;
						const auto official = ForGloryOnline::CoreBackend::GetOfficialModeRuleset(
							ForGloryOnline::CoreBackend::ResolveActiveOfficialGameSlug(), officialMode);
						effOmega16.assign(official.ruleset.omega_stages.begin(), official.ruleset.omega_stages.end());
						effLinked = official.ruleset.linked_stages;
						haveExtras = true;
					}
				}
				if (haveExtras)
				{
					extras.omega_stages.reserve(effOmega16.size());
					for (uint16_t s : effOmega16)
					{
						const uint8_t s8 = static_cast<uint8_t>(s & 0xFFu);
						if (s8 != 0u && s8 != 0xFFu)
							extras.omega_stages.push_back(s8);
					}
					extras.linked_stages = std::move(effLinked);
					std::vector<uint8_t> fullWire;
					if (smash4_online::encode_s4rm_wire_with_extras(
					        reinterpret_cast<const uint8_t*>(&pkt), extras, fullWire) &&
					    fullWire.size() >= sizeof(pkt) &&
					    fullWire.size() <= builtBuf.bytes.size())
					{
						std::memcpy(builtBuf.bytes.data(), fullWire.data(), fullWire.size());
						builtBuf.len = fullWire.size();
					}
				}
			}
#endif
			localRoomRulesPkt = builtBuf;
			hasLocalRoomRulesPkt = true;
			localPkt.reserved[1] |= 0x08u;
			hasLocalItemMaskPkt = false;
			if (rrCopy.itemFrequency > 0u)
			{
				PreMatchItemMaskPacket ipkt{};
				std::memcpy(ipkt.magic, "S4IM", 4);
				ipkt.version = 1u;
				ipkt.hostSlot = 0u;
				for (size_t i = 0u; i < 3u; ++i)
				{
					const uint32_t w = rrCopy.itemSwitchMask[i];
					ipkt.wordsBe[i * 4u + 0u] = static_cast<uint8_t>((w >> 24u) & 0xFFu);
					ipkt.wordsBe[i * 4u + 1u] = static_cast<uint8_t>((w >> 16u) & 0xFFu);
					ipkt.wordsBe[i * 4u + 2u] = static_cast<uint8_t>((w >> 8u) & 0xFFu);
					ipkt.wordsBe[i * 4u + 3u] = static_cast<uint8_t>(w & 0xFFu);
				}
				const uint32_t icrc = Crc32Bytes(reinterpret_cast<const uint8_t*>(&ipkt), 20u);
				auto* icrcDst = reinterpret_cast<uint8_t*>(&ipkt.crc32Be);
				icrcDst[0] = static_cast<uint8_t>((icrc >> 24u) & 0xFFu);
				icrcDst[1] = static_cast<uint8_t>((icrc >> 16u) & 0xFFu);
				icrcDst[2] = static_cast<uint8_t>((icrc >> 8u) & 0xFFu);
				icrcDst[3] = static_cast<uint8_t>(icrc & 0xFFu);
				localItemMaskPkt = ipkt;
				hasLocalItemMaskPkt = true;
			}
			hasLocalCasualRulesPkt = false;
			{
				smash4_online::RoomCasualRules cRules = rrCopy.casual;
				cRules.enforce_competitive_firewall(true);
				if (smash4_online::encode_s4rc_trailer(cRules, localCasualRulesPkt))
					hasLocalCasualRulesPkt = true;
			}
		};
		refreshLocalRoomRulesPkt();
		rebuildLocalEquipPkt();

		bool hasLocalMiiPkt = false;
		PreMatchMiiPacket localMiiPkt{};
		auto rebuildLocalMiiPkt = [&]() {
			hasLocalMiiPkt = false;
			localMiiPkt = PreMatchMiiPacket{};
#if defined(ENABLE_4GLORY_PLUGIN)
			if (localPkt.fighterId >= 1u && localPkt.fighterId <= 3u)
			{
				const auto& lp = setup.players[localPkt.slot];
				smash4_online::CustomMiiSyncRecord rec{};
				const uint8_t cls = static_cast<uint8_t>(localPkt.fighterId - 1u);
				if (lp.hasMii)
				{
					rec.mii_class = cls;
					rec.voice = lp.miiVoice;
					rec.hat_id = lp.miiHatId;
					rec.outfit_id = lp.miiOutfitId;
					rec.fav_color = lp.miiFavColor;
					rec.flags = lp.miiCustomSize ? smash4_online::kMiiSyncFlagCustomSize : 0u;
					rec.ffl_store_data = lp.miiStoreData;
					if (!smash4_online::scrub_custom_mii_sync_record_name(rec) ||
					    !smash4_online::sanitize_custom_mii_sync_record(rec, setup.allowCustomMiiSize))
						(void)smash4_online::build_default_custom_mii_sync_record(cls, rec);
				}
				else
				{
					(void)smash4_online::build_default_custom_mii_sync_record(cls, rec);
				}
				std::vector<uint8_t> s4m2Wire;
				if (smash4_online::encode_custom_mii_sync_wire(rec, s4m2Wire, setup.allowCustomMiiSize) &&
				    s4m2Wire.size() == sizeof(localMiiPkt.s4m2))
				{
					std::memcpy(localMiiPkt.magic, "S4MP", 4);
					localMiiPkt.version = 1u;
					localMiiPkt.slot = localPkt.slot;
					for (size_t i = 0u; i < 4u; ++i)
						localMiiPkt.specials[i] = (lp.customSpecials[i] <= 2u) ? lp.customSpecials[i] : 0u;
					std::memcpy(localMiiPkt.s4m2, s4m2Wire.data(), sizeof(localMiiPkt.s4m2));
					const uint32_t crc = Crc32Bytes(reinterpret_cast<const uint8_t*>(&localMiiPkt), 128u);
					auto* crcDst = reinterpret_cast<uint8_t*>(&localMiiPkt.crc32Be);
					crcDst[0] = static_cast<uint8_t>((crc >> 24u) & 0xFFu);
					crcDst[1] = static_cast<uint8_t>((crc >> 16u) & 0xFFu);
					crcDst[2] = static_cast<uint8_t>((crc >> 8u) & 0xFFu);
					crcDst[3] = static_cast<uint8_t>(crc & 0xFFu);
					hasLocalMiiPkt = true;
					localPkt.reserved[1] |= 0x04u;
				}
				// Publish canonical S4M2 into WiiuNet handshake localAppBlob for Cemu-Poyo <-> 4glory-jit crossplay!
				if (IsForGloryMode())
				{
					std::vector<uint8_t> appBlob;
					if (smash4_online::encode_handshake_app_blob(nullptr, &rec, appBlob, setup.allowCustomMiiSize))
						ForGloryOnline::CoreBackend::SetLocalHandshakeAppBlob(appBlob.data(), appBlob.size());
				}
			}
			else if (IsForGloryMode())
			{
				ForGloryOnline::CoreBackend::SetLocalHandshakeAppBlob(nullptr, 0u);
			}
#endif
		};
		rebuildLocalMiiPkt();

		Online::PeerUdpSocket sock;
		std::vector<std::pair<int, Online::UdpEndpoint>> remotes;
#if defined(ENABLE_4GLORY_PLUGIN)
		std::shared_ptr<wiiunet::RelayClient> preRelay;
		if (!OpenPreMatchSocketWithRelayBridge(ho, sock, preRelay, remotes))
		{
			cemuLog_log(LogType::Force, "[Smash4S4MS] Failed to open local UDP socket (port={}) - aborting match launch", ho.localPort);
			return PreMatchOutcome::Mismatch;
		}
#else
		if (!sock.OpenDualStack(ho.localPort) && (ho.localPort == 0u || !sock.OpenDualStack(0u)))
		{
			cemuLog_log(LogType::Force, "[Smash4S4MS] Failed to open local UDP socket (port={}) - aborting match launch", ho.localPort);
			return PreMatchOutcome::Mismatch;
		}
		for (const auto& p : ho.players)
		{
			if (p.isLocal || p.isBot)
				continue;
			std::vector<Online::UdpEndpoint> eps;
			AppendPlayerEndpoints(p, sock.IsV6(), eps);
			for (auto& ep : eps)
				remotes.emplace_back(p.slot, ep);
		}
#endif
		const uint16_t boundPort = sock.BoundPort();

		ClearCachedConfirmedS4skEcho();
		std::array<bool, 8> received{};
		std::array<bool, 8> expectMii{};
		std::array<bool, 8> expectMiiAdvertised{};
		std::array<bool, 8> receivedMii{};
		std::array<bool, 8> expectCustomSpec{};
		std::array<bool, 8> receivedCustomSpec{};
		std::array<std::array<uint8_t, 4>, 8> peerCustomSpecVals{};
		bool hostAdvertisedCustomSpec = false;
		auto customSpecGraceDeadline = std::chrono::steady_clock::time_point::max();
		receivedCustomSpec[localPkt.slot] = true;
		std::array<PreMatchMiiPacket, 8> rawMiiPkts{};
		std::array<bool, 8> hasRawMiiPkt{};
		auto applyDecodedMiiPacket = [&](const PreMatchMiiPacket& mrx, bool logDecode) {
#if defined(ENABLE_4GLORY_PLUGIN)
			if (mrx.slot >= 8u)
				return;
			smash4_online::CustomMiiSyncRecord rec{};
			if (smash4_online::decode_custom_mii_sync_wire(
			        mrx.s4m2, sizeof(mrx.s4m2), rec, setup.allowCustomMiiSize))
			{
				receivedMii[mrx.slot] = true;
				auto& dst = setup.players[mrx.slot];
				dst.hasMii = true;
				dst.miiClass = rec.mii_class;
				dst.miiVoice = rec.voice;
				dst.miiHatId = rec.hat_id;
				dst.miiOutfitId = rec.outfit_id;
				dst.miiFavColor = rec.fav_color;
				dst.miiCustomSize = rec.has_custom_size();
				dst.miiStoreData = rec.ffl_store_data;
				for (size_t i = 0u; i < 4u; ++i)
					dst.customSpecials[i] = (mrx.specials[i] <= 2u) ? mrx.specials[i] : 0u;
				if (logDecode)
				{
					cemuLog_log(LogType::Force, "[Smash4S4MP] Received peer Mii slot={} class={} hat={} outfit={} fav={} size={}x{} customSizeAllowed={}",
						mrx.slot, rec.mii_class, rec.hat_id, rec.outfit_id, rec.fav_color,
						rec.height(), rec.weight(), setup.allowCustomMiiSize ? 1 : 0);
				}
			}
#else
			(void)mrx;
			(void)logDecode;
#endif
		};
		std::array<bool, 8> peerNeedRoomCharPick{};
		std::array<bool, 8> peerRoomCharPickCapable{};
		std::array<bool, 8> expectDlcCaps{};
		std::array<bool, 8> receivedDlcCaps{};
		std::array<uint8_t, 8> peerOwnedDlcStageMasks{};
		peerOwnedDlcStageMasks.fill(kAllDlcStagesOwnedMask);
		peerOwnedDlcStageMasks[localPkt.slot] = localOwnedDlcStages;
		receivedDlcCaps[localPkt.slot] = true;
		auto dlcCapsGraceDeadline = std::chrono::steady_clock::time_point::max();
		bool expectRoomRules = (inRoomMode && localPkt.slot != 0u);
		bool receivedRoomRules = (localPkt.slot == 0u);
		bool receivedItemMask = (localPkt.slot == 0u);
		bool receivedCasualRules = (!inRoomMode || localPkt.slot == 0u);
		auto casualRulesGraceDeadline = std::chrono::steady_clock::time_point::max();
		std::array<bool, 8> receivedEquip{};
		receivedEquip[localPkt.slot] = true;
		auto equipGraceDeadline = std::chrono::steady_clock::time_point::max();
		uint8_t receivedRoomItemFreq = 0u;
		auto itemMaskGraceDeadline = std::chrono::steady_clock::time_point::max();
		received[localPkt.slot] = true;
		receivedMii[localPkt.slot] = true;
		peerNeedRoomCharPick[localPkt.slot] = localNeedsRoomCharPick;
		peerRoomCharPickCapable[localPkt.slot] = (inRoomForCharPick && ho.players.size() >= 2u && ho.players.size() <= 4u);
		bool allPicksComplete = false;
		bool allBasePicksSeen = false;
		auto miiGraceDeadline = std::chrono::steady_clock::time_point::max();
		cemuLog_log(LogType::Force, "[Smash4S4MS] Starting pick exchange on UDP {} (localSlot={}, fighter={}, costume={}, kc={}, ctrl={}, mii={}, rmRules={}, display='{}', tag='{}', remotes={})",
			boundPort, localPkt.slot, localPkt.fighterId, localPkt.costumeId, localPkt.hasKeyConfig,
			localPkt.reserved[0], hasLocalMiiPkt ? 1 : 0, hasLocalRoomRulesPkt ? 1 : 0,
			setup.players[localPkt.slot].displayName, localPkt.nametag, remotes.size());
		// Cold-boot modded peers (e.g. 4xM BaseSnapshot) can take >6s before reaching S4MS;
		// allow 12s initial wait across all player counts, while exiting immediately on peer S4DC
		// abort packets, local shutdown, or 3s silence from a peer that already entered S4MS (#549).
		constexpr int s4msTimeoutMs = 12000;
		const auto s4msStart = std::chrono::steady_clock::now();
		const auto deadline = s4msStart + std::chrono::milliseconds(s4msTimeoutMs);
		auto nextSend = s4msStart;
		bool peerAborted = false;
		uint8_t abortPeerSlot = 0xFFu;
		uint8_t abortPeerReason = 0u;
		bool localShutdownAbort = false;
		bool heardPeerSilentAbort = false;
		std::array<bool, 8> peerEverHeard{};
		std::array<std::chrono::steady_clock::time_point, 8> peerLastRxAt{};
		auto notePeerHeard = [&](uint8_t slot, std::chrono::steady_clock::time_point rxNow) {
			if (slot < 8u && slot != localPkt.slot)
			{
				peerEverHeard[slot] = true;
				peerLastRxAt[slot] = rxNow;
			}
		};
		auto anyHeardPeerSilent = [&](std::chrono::steady_clock::time_point checkNow) -> bool {
			for (const auto& [rslot, ra] : remotes)
			{
				if (rslot >= 0 && rslot < 8 && rslot != static_cast<int>(localPkt.slot) && peerEverHeard[rslot])
				{
					const auto silentMs = std::chrono::duration_cast<std::chrono::milliseconds>(
						checkNow - peerLastRxAt[rslot]).count();
					if (silentMs >= static_cast<int64_t>(kS4msHeardPeerSilenceTimeoutMs))
						return true;
				}
			}
			return false;
		};

		while (std::chrono::steady_clock::now() < deadline)
		{
			const auto now = std::chrono::steady_clock::now();
			const uint64_t elapsedMs = static_cast<uint64_t>(std::max<int64_t>(
				0, std::chrono::duration_cast<std::chrono::milliseconds>(now - s4msStart).count()));
			const bool shutdownNow =
				g_shutdownDisconnectSent.load(std::memory_order_acquire) || !CafeSystem::IsTitleRunning();
			if (now >= nextSend && !shutdownNow)
			{
				refreshLocalRoomRulesPkt();
				for (const auto& [rslot, ra] : remotes)
				{
					sock.SendTo(&localPkt, sizeof(localPkt), ra);
					if (hasLocalMiiPkt)
						sock.SendTo(&localMiiPkt, sizeof(localMiiPkt), ra);
					if (hasLocalRoomRulesPkt && !localRoomRulesPkt.empty())
						sock.SendTo(localRoomRulesPkt.data(), localRoomRulesPkt.size(), ra);
					if (hasLocalItemMaskPkt)
						sock.SendTo(&localItemMaskPkt, sizeof(localItemMaskPkt), ra);
					if (hasLocalCustomSpecPkt)
						sock.SendTo(&localCustomSpecPkt, sizeof(localCustomSpecPkt), ra);
					if (hasLocalCasualRulesPkt)
						sock.SendTo(localCasualRulesPkt.data(), localCasualRulesPkt.size(), ra);
					if (hasLocalEquipPkt)
						sock.SendTo(localEquipPkt.data(), localEquipPkt.size(), ra);
					if (hasLocalDlcCapsPkt)
						sock.SendTo(&localDlcCapsPkt, sizeof(localDlcCapsPkt), ra);
				}
				nextSend = now + std::chrono::milliseconds(50);
			}

			bool allGotBase = true;
			bool allGotMii = true;
			bool advertisedMiiMissing = false;
			bool anyExpectCustomSpec = false;
			bool allGotCustomSpec = true;
			bool anyExpectDlcCaps = false;
			bool allGotDlcCaps = true;
			for (const auto& [rslot, ra] : remotes)
			{
				if (rslot >= 0 && rslot < 8)
				{
					if (!received[rslot])
					{
						allGotBase = false;
						allGotMii = false;
						allGotCustomSpec = false;
						allGotDlcCaps = false;
						break;
					}
					if (expectMii[rslot] && !receivedMii[rslot])
					{
						allGotMii = false;
						if (expectMiiAdvertised[rslot])
							advertisedMiiMissing = true;
					}
					const bool needCs = inRoomMode && (setup.customSpecialsEnabled || expectCustomSpec[rslot]);
					if (needCs)
					{
						anyExpectCustomSpec = true;
						if (!receivedCustomSpec[rslot])
							allGotCustomSpec = false;
					}
					if (!inRoomMode && expectDlcCaps[rslot])
					{
						anyExpectDlcCaps = true;
						if (!receivedDlcCaps[rslot])
							allGotDlcCaps = false;
					}
				}
			}
			if (allGotBase && !allBasePicksSeen)
			{
				allBasePicksSeen = true;
				miiGraceDeadline = now + std::chrono::milliseconds(450);
				if (anyExpectCustomSpec)
					customSpecGraceDeadline = now + std::chrono::milliseconds(1500);
				if (anyExpectDlcCaps)
					dlcCapsGraceDeadline = now + std::chrono::milliseconds(1500);
			}
			else if (allGotBase && anyExpectCustomSpec && !allGotCustomSpec &&
			         customSpecGraceDeadline == std::chrono::steady_clock::time_point::max())
			{
				customSpecGraceDeadline = now + std::chrono::milliseconds(1500);
			}
			if (allGotBase && anyExpectDlcCaps && !allGotDlcCaps &&
			    dlcCapsGraceDeadline == std::chrono::steady_clock::time_point::max())
			{
				dlcCapsGraceDeadline = now + std::chrono::milliseconds(1500);
			}
			const auto barrier = EvaluateS4msPreMatchBarrierDecision(
				localPkt.slot == 0u, allGotBase, allGotMii, now >= miiGraceDeadline,
				expectRoomRules, receivedRoomRules, receivedRoomItemFreq,
				receivedItemMask, now >= itemMaskGraceDeadline, advertisedMiiMissing,
				anyExpectCustomSpec, allGotCustomSpec, now >= customSpecGraceDeadline,
				anyExpectDlcCaps, allGotDlcCaps, now >= dlcCapsGraceDeadline);
			bool casualAndEquipReady = true;
			if (inRoomMode && localPkt.slot != 0u && receivedRoomRules && !receivedCasualRules)
			{
				if (casualRulesGraceDeadline == std::chrono::steady_clock::time_point::max())
				{
					casualRulesGraceDeadline = now + std::chrono::milliseconds(
						setup.casual.has_non_default() ? 1500 : 300);
				}
				if (now < casualRulesGraceDeadline)
					casualAndEquipReady = false;
			}
			if (inRoomMode && allGotBase &&
			    setup.casual.equipment_mode == static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kPlayerCustom))
			{
				bool allGotEq = true;
				for (const auto& [rslot, ra] : remotes)
				{
					if (rslot >= 0 && rslot < 8 && !receivedEquip[rslot])
					{
						allGotEq = false;
						break;
					}
				}
				if (!allGotEq)
				{
					if (equipGraceDeadline == std::chrono::steady_clock::time_point::max())
						equipGraceDeadline = now + std::chrono::milliseconds(1500);
					if (now < equipGraceDeadline)
						casualAndEquipReady = false;
				}
			}
			const auto waitExit = EvaluateS4msWaitLoopExit(
				shutdownNow,
				peerAborted,
				barrier.shouldComplete && casualAndEquipReady,
				anyHeardPeerSilent(now),
				elapsedMs,
				static_cast<uint64_t>(s4msTimeoutMs));
			if (waitExit == S4msWaitExitReason::LocalShutdown)
			{
				localShutdownAbort = true;
				cemuLog_log(LogType::Force, "[Smash4S4MS] Exiting pick exchange early due to local shutdown");
				break;
			}
			if (waitExit == S4msWaitExitReason::HeardPeerSilentTimeout)
			{
				heardPeerSilentAbort = true;
				cemuLog_log(LogType::Force,
					"[Smash4S4MS] Remote peer went silent for >= {}ms after entering pre-match - exiting wait loop early",
					static_cast<unsigned long long>(kS4msHeardPeerSilenceTimeoutMs));
				break;
			}
			if (waitExit == S4msWaitExitReason::Complete)
			{
				if (barrier.applyItemMaskFallback)
				{
					std::lock_guard lk(g_mtx);
					const uint8_t timedOutFreq = receivedRoomItemFreq;
					ResolveS4imTimeoutFallback(inRoomMode, g_roomRules.itemFrequency, g_roomRules.itemSwitchMask);
					receivedRoomItemFreq = g_roomRules.itemFrequency;
					cemuLog_log(LogType::Force,
						"[Smash4S4IM] Timed out waiting for Host S4IM after 2500ms (itemFreq={}, inRoom={}) - failing closed to items OFF",
						static_cast<unsigned>(timedOutFreq),
						inRoomMode ? 1 : 0);
				}
				allPicksComplete = true;
				refreshLocalRoomRulesPkt();
				rebuildLocalEquipPkt();
				// Send 3 final courtesy packets so the peer never times out waiting on ours.
				for (int k = 0; k < 3; ++k)
					for (const auto& [rslot, ra] : remotes)
					{
						sock.SendTo(&localPkt, sizeof(localPkt), ra);
						if (hasLocalMiiPkt)
							sock.SendTo(&localMiiPkt, sizeof(localMiiPkt), ra);
						if (hasLocalRoomRulesPkt && !localRoomRulesPkt.empty())
							sock.SendTo(localRoomRulesPkt.data(), localRoomRulesPkt.size(), ra);
						if (hasLocalItemMaskPkt)
							sock.SendTo(&localItemMaskPkt, sizeof(localItemMaskPkt), ra);
						if (hasLocalCustomSpecPkt)
							sock.SendTo(&localCustomSpecPkt, sizeof(localCustomSpecPkt), ra);
						if (hasLocalCasualRulesPkt)
							sock.SendTo(localCasualRulesPkt.data(), localCasualRulesPkt.size(), ra);
						if (hasLocalEquipPkt)
							sock.SendTo(localEquipPkt.data(), localEquipPkt.size(), ra);
						if (hasLocalDlcCapsPkt)
							sock.SendTo(&localDlcCapsPkt, sizeof(localDlcCapsPkt), ra);
					}
				cemuLog_log(LogType::Force, "[Smash4S4MS] Pick exchange COMPLETE (P1 f={}/c={} t={}, P2 f={}/c={} t={}, P3 f={}/c={} t={}, P4 f={}/c={} t={}, teams={}, gcMask=0x{:x})",
					setup.players[0].fighterId, setup.players[0].costumeId, setup.players[0].teamId,
					setup.players[1].fighterId, setup.players[1].costumeId, setup.players[1].teamId,
					setup.players[2].fighterId, setup.players[2].costumeId, setup.players[2].teamId,
					setup.players[3].fighterId, setup.players[3].costumeId, setup.players[3].teamId,
					setup.teamBattle ? 1 : 0, gcSlotMaskOut);
				break;
			}

			uint8_t rxRaw[512]{};
			Online::UdpEndpoint fromEp{};
			const int n = sock.RecvFrom(rxRaw, sizeof(rxRaw), &fromEp);
			if (TryParseS4msAbortPacket(rxRaw, n, localPkt.slot, preMatchIdHash, abortPeerSlot, abortPeerReason))
			{
				peerAborted = true;
				cemuLog_log(LogType::Force,
					"[Smash4S4MS] Peer slot={} sent S4DC abort (reason={}) - exiting pick exchange immediately",
					static_cast<unsigned>(abortPeerSlot), static_cast<unsigned>(abortPeerReason));
				break;
			}
			if (n == static_cast<int>(sizeof(PreMatchPacket)) &&
			    std::memcmp(rxRaw, "S4MS", 4) == 0 && rxRaw[4] == 1 && rxRaw[5] < 8 && (rxRaw[11] & 2u) == 0u)
			{
				PreMatchPacket rx{};
				std::memcpy(&rx, rxRaw, sizeof(rx));
				notePeerHeard(rx.slot, now);
				if (!received[rx.slot])
				{
					received[rx.slot] = true;
					auto& dst = setup.players[rx.slot];
					dst.active = true;
					if (rx.fighterId != 0xFF)
						dst.fighterId = rx.fighterId;
					dst.costumeId = rx.costumeId;
					const uint8_t rxCtrl = PreMatchPacket::UnpackCtrlType(rx.reserved[0]);
					if (rxCtrl == 2u)
					{
						dst.padType = 3u; // PadType::kWiimote
						if (rx.slot < 8)
							gcSlotMaskOut &= static_cast<uint8_t>(~(1u << rx.slot));
					}
					else if (rxCtrl == 3u)
					{
						dst.padType = 4u; // PadType::kNunchuk
						if (rx.slot < 8)
							gcSlotMaskOut &= static_cast<uint8_t>(~(1u << rx.slot));
					}
					else
					{
						dst.padType = 0u;
						if (rxCtrl == 1u && rx.slot < 8)
							gcSlotMaskOut |= static_cast<uint8_t>(1u << rx.slot);
					}
					dst.handicapIdx = PreMatchPacket::UnpackHandicapIdx(rx.reserved[0]);
					dst.portColor = ForGloryOnline::Hygiene::UnpackS4msPortColor(rx.stageVote, rx.reserved[1]);
					if ((rx.reserved[1] & 0x04u) != 0u)
					{
						expectMii[rx.slot] = true;
						expectMiiAdvertised[rx.slot] = true;
					}
					else if (dst.fighterId >= 1u && dst.fighterId <= 3u)
					{
						expectMii[rx.slot] = true;
					}
					if (ShouldExpectHostRoomRulesFromS4ms(inRoomMode, localPkt.slot, rx.slot, rx.reserved[1]))
						expectRoomRules = true;
					if (inRoomMode && (rx.reserved[1] & kS4msFlagExpectCustomSpecials) != 0u)
					{
						expectCustomSpec[rx.slot] = true;
						if (rx.slot == 0u)
							hostAdvertisedCustomSpec = true;
					}
					if (inRoomMode && receivedCustomSpec[rx.slot])
					{
						(void)ApplyDeferredPeerCustomSpecialsForSlot(
							dst.fighterId, true, peerCustomSpecVals[rx.slot], dst.customSpecials);
					}
					if (inRoomMode && rx.slot == 0u &&
					    ShouldClearGuestCustomFightersAfterHostPreMatch(
					        localPkt.slot != 0u, received[0u], receivedRoomRules,
					        hostAdvertisedCustomSpec, receivedCustomSpec[0u]))
					{
						{
							std::lock_guard lk(g_mtx);
							g_roomRules.customFighters = false;
						}
						setup.customSpecialsEnabled = false;
						hasLocalCustomSpecPkt = false;
						if (BrawlOnlineCore::IsAvailable() && g_coreInited)
						{
							const auto curRm = GetEffectiveRoomSnapshot();
							BrawlOnlineCore::RoomRulesSnapshot wr = curRm.rules;
							wr.valid = true;
							wr.customFighters = false;
							BrawlOnlineCore::RoomSetRules(wr);
							RefreshSyncedRoomRulesSignatureSilently();
						}
					}
					peerNeedRoomCharPick[rx.slot] = inRoomMode && ((rx.reserved[1] & 0x20u) != 0u);
					peerRoomCharPickCapable[rx.slot] = inRoomMode && ((rx.reserved[1] & 0x40u) != 0u);
					if (!inRoomMode && (rx.reserved[1] & kS4msFlagExpectDlcCaps) != 0u)
						expectDlcCaps[rx.slot] = true;
					if (rx.hasKeyConfig)
					{
						dst.hasKeyConfig = true;
						std::memcpy(dst.keyConfig.data(), rx.keyConfig, 60);
					}
					rx.nametag[sizeof(rx.nametag) - 1] = '\0';
					if (rx.nametag[0] != '\0')
					{
#if defined(ENABLE_4GLORY_PLUGIN)
						dst.nametag = smash4_online::filter_synced_custom_nametag(rx.nametag);
#else
						dst.nametag = rx.nametag;
#endif
					}
					else
					{
						dst.nametag.clear();
					}
					cemuLog_log(LogType::Force, "[Smash4S4MS] Received peer slot={} fighter={} costume={} kc={} ctrl={} miiExpected={} display='{}' tag='{}'",
						rx.slot, dst.fighterId, dst.costumeId, rx.hasKeyConfig, rx.reserved[0], expectMii[rx.slot] ? 1 : 0,
						dst.displayName, dst.nametag);
				}
			}
#if defined(ENABLE_4GLORY_PLUGIN)
			else if (n == static_cast<int>(sizeof(PreMatchMiiPacket)) &&
			         std::memcmp(rxRaw, "S4MP", 4) == 0 && rxRaw[4] == 1 && rxRaw[5] < 8)
			{
				PreMatchMiiPacket mrx{};
				std::memcpy(&mrx, rxRaw, sizeof(mrx));
				notePeerHeard(mrx.slot, now);
				const uint32_t rxCrc =
					(static_cast<uint32_t>(rxRaw[128]) << 24u) |
					(static_cast<uint32_t>(rxRaw[129]) << 16u) |
					(static_cast<uint32_t>(rxRaw[130]) << 8u) |
					static_cast<uint32_t>(rxRaw[131]);
				if (rxCrc == Crc32Bytes(rxRaw, 128u))
				{
					rawMiiPkts[mrx.slot] = mrx;
					hasRawMiiPkt[mrx.slot] = true;
					applyDecodedMiiPacket(mrx, /*logDecode=*/true);
				}
			}
#endif
			else if (n >= static_cast<int>(sizeof(PreMatchRoomRulesPacket)) &&
			         n <= 256 &&
			         std::memcmp(rxRaw, "S4RM", 4) == 0 && rxRaw[4] == 1 &&
			         ShouldAcceptInboundRoomPreMatchPacket(inRoomMode, localPkt.slot, rxRaw[5]))
			{
				PreMatchRoomRulesPacket rrx{};
				bool s4rmValid = false;
				bool hasExplicitOmega = false;
				bool hasExplicitLinked = false;
				std::vector<uint8_t> rxOmegaStages;
				std::vector<std::vector<uint8_t>> rxLinkedStages;
#if defined(ENABLE_4GLORY_PLUGIN)
				std::array<uint8_t, smash4_online::kS4rmBaseWireBytes> base64{};
				smash4_online::S4rmStageExtras stageExtras{};
				if (smash4_online::decode_s4rm_wire_with_extras(
				        rxRaw, static_cast<size_t>(n), base64, stageExtras))
				{
					std::memcpy(&rrx, base64.data(), sizeof(rrx));
					s4rmValid = true;
					hasExplicitOmega = stageExtras.has_explicit_omega_stages;
					hasExplicitLinked = stageExtras.has_explicit_linked_stages;
					rxOmegaStages = std::move(stageExtras.omega_stages);
					rxLinkedStages = std::move(stageExtras.linked_stages);
				}
#else
				if (n == static_cast<int>(sizeof(PreMatchRoomRulesPacket)))
				{
					std::memcpy(&rrx, rxRaw, sizeof(rrx));
					const uint32_t rxCrc =
						(static_cast<uint32_t>(rxRaw[60]) << 24u) |
						(static_cast<uint32_t>(rxRaw[61]) << 16u) |
						(static_cast<uint32_t>(rxRaw[62]) << 8u) |
						static_cast<uint32_t>(rxRaw[63]);
					s4rmValid = (rxCrc == Crc32Bytes(rxRaw, 60u));
				}
#endif
				if (s4rmValid)
				{
					notePeerHeard(rxRaw[5], now);
					receivedRoomRules = true;
					RoomRulesConfig syncedGuestRules{};
					{
						std::lock_guard lk(g_mtx);
						g_roomRules.stocks = std::clamp<uint8_t>(rrx.stocks, 1u, 99u);
						g_roomRules.timeMinutes = std::min<uint8_t>(rrx.timeMinutes, 99u);
						g_roomRules.damageRatio = std::clamp<uint8_t>(rrx.damageRatio, 5u, 20u);
						g_roomRules.style = std::min<uint8_t>(rrx.style, 2u);
						g_roomRules.itemFrequency = ClampRetailItemFrequency(rrx.itemFrequency);
						receivedRoomItemFreq = g_roomRules.itemFrequency;
						if (g_roomRules.itemFrequency == 0u)
						{
							g_roomRules.itemSwitchMask = { 0u, 0u, 0u };
						}
						else if (!receivedItemMask &&
						         itemMaskGraceDeadline == std::chrono::steady_clock::time_point::max())
						{
							// #174: Wait up to 2500ms for Host's S4IM 96-bit item switch mask before
							// falling back so dropped S4IM datagrams recover cleanly over 50ms retransmits.
							itemMaskGraceDeadline = now + std::chrono::milliseconds(2500);
						}
						g_roomRules.teamAttack = (rrx.flags & 0x01u) != 0u;
						g_roomRules.pauseNormal = (rrx.flags & 0x02u) != 0u;
						g_roomRules.scoreDisplay = (rrx.flags & 0x04u) != 0u;
						g_roomRules.damageGauge = (rrx.flags & 0x08u) != 0u;
						g_roomRules.dsr = (rrx.flags & 0x10u) != 0u;
						g_roomRules.alternateStages = (rrx.flags & 0x20u) != 0u;
						UnpackS4rmCustomMiiSizeFlags(rrx.flags, g_roomRules.hasCustomMiiSizeOverride, g_roomRules.customMiiSize);
						g_roomRules.stageChoice = std::min<uint8_t>(rrx.stageChoice, 4u);
						g_roomRules.bestOf = NormalizeRoomBestOf(rrx.bestOf);
						uint8_t unpackedBans = 0u;
						bool hasHcPolicy = false;
						bool hcEnabled = false;
						uint16_t hcMaxPct = 0u;
						UnpackS4rmBansAndHandicap(rrx.bans, unpackedBans, hasHcPolicy, hcEnabled, hcMaxPct);
						g_roomRules.bans = unpackedBans;
						if (hasHcPolicy)
						{
							g_roomRules.hasHandicapPolicyOverride = true;
							g_roomRules.handicap = hcEnabled;
							g_roomRules.handicapMaxPercent = hcEnabled ? hcMaxPct : 0u;
						}
						const uint8_t sc = std::min<uint8_t>(rrx.starterCount, static_cast<uint8_t>(kS4rmMaxStages));
						const uint8_t cc = std::min<uint8_t>(rrx.cpCount, static_cast<uint8_t>(kS4rmMaxStages));
						if (sc > 0u)
						{
							g_roomRules.starters.assign(rrx.starters, rrx.starters + sc);
						}
						else if (cc > 0u)
						{
							g_roomRules.starters.clear();
						}
						g_roomRules.counterpicks.assign(rrx.counterpicks, rrx.counterpicks + cc);
						const uint8_t stc = std::min<uint8_t>(rrx.strikeCount, 8u);
						g_roomRules.strikes.assign(rrx.strikes, rrx.strikes + stc);
						if (hasExplicitOmega || hasExplicitLinked)
						{
							g_roomRules.hasExplicitStageExtras = true;
							if (hasExplicitOmega)
								g_roomRules.omegaStages.assign(rxOmegaStages.begin(), rxOmegaStages.end());
							if (hasExplicitLinked)
								g_roomRules.linkedStages = rxLinkedStages;
						}
						if (ShouldClearGuestCustomFightersAfterHostPreMatch(
						        localPkt.slot != 0u, received[0u], true,
						        hostAdvertisedCustomSpec, receivedCustomSpec[0u]))
						{
							g_roomRules.customFighters = false;
							setup.customSpecialsEnabled = false;
							hasLocalCustomSpecPkt = false;
						}
						syncedGuestRules = g_roomRules;
					}
					// Mirror ALL authoritative S4RM rules + stageChoice/pool/omega/linked/bestOf back into local
					// CoreBackend snapshot AND refresh g_lastSyncedRulesSig silently so returning to
					// Room CSS after Game 1+ never reverts rules or fires a false "Host changed the rules" toast.
					if (BrawlOnlineCore::IsAvailable() && g_coreInited)
					{
						BrawlOnlineCore::RoomRulesSnapshot wr{};
						wr.valid = true;
						wr.style = syncedGuestRules.style;
						wr.stocks = syncedGuestRules.stocks;
						wr.timeMinutes = syncedGuestRules.timeMinutes;
						wr.damageRatio = syncedGuestRules.damageRatio;
						wr.teamAttack = syncedGuestRules.teamAttack;
						wr.pauseNormal = syncedGuestRules.pauseNormal;
						wr.itemFrequency = syncedGuestRules.itemFrequency;
						wr.hazards = syncedGuestRules.hazards;
						wr.scoreDisplay = syncedGuestRules.scoreDisplay;
						wr.damageGauge = syncedGuestRules.damageGauge;
						wr.stockControl = syncedGuestRules.stockControl;
						wr.customFighters = syncedGuestRules.customFighters;
						wr.handicap = syncedGuestRules.handicap;
						wr.handicapMaxPercent = syncedGuestRules.handicapMaxPercent;
						wr.hasExplicitHandicap = syncedGuestRules.hasHandicapPolicyOverride ||
						                         syncedGuestRules.hasRulesetHandicapPolicy;
						wr.hasCustomMiiSizeOverride = syncedGuestRules.hasCustomMiiSizeOverride;
						wr.customMiiSize = syncedGuestRules.customMiiSize;
						wr.itemSwitchMask = syncedGuestRules.itemSwitchMask;
						BrawlOnlineCore::RoomSetRules(wr);
						BrawlOnlineCore::RoomSetStages(syncedGuestRules.starters, syncedGuestRules.counterpicks,
							StageChoiceToWire(syncedGuestRules.stageChoice));
						if (hasExplicitOmega || hasExplicitLinked)
						{
							BrawlOnlineCore::RoomSetStageExtras(
								syncedGuestRules.omegaStages, syncedGuestRules.linkedStages, true);
						}
						BrawlOnlineCore::RoomSetFormat(StageChoiceToWire(syncedGuestRules.stageChoice),
							syncedGuestRules.strikes, syncedGuestRules.bans, syncedGuestRules.dsr,
							syncedGuestRules.alternateStages);
						BrawlOnlineCore::RoomSetBestOf(syncedGuestRules.bestOf == 1u ? 0u : syncedGuestRules.bestOf);
						RefreshSyncedRoomRulesSignatureSilently();
					}
					const uint16_t hostRoomSeq =
						static_cast<uint16_t>(rrx.reserved[0]) |
						(static_cast<uint16_t>(rrx.reserved[1]) << 8u);
					if (hostRoomSeq != 0u)
					{
						{
							std::lock_guard lk(g_mtx);
							g_roomMatchSeq = hostRoomSeq;
						}
						setup.matchSeed = MixMatchSeedWithGameCounter(Fnv1a64(ho.matchId), hostRoomSeq);
					}
					const bool prevAllowCustomMiiSize = setup.allowCustomMiiSize;
					setup.stockCount = std::clamp<uint8_t>(rrx.stocks, 1u, 99u);
					setup.timeMinutes = std::min<uint8_t>(rrx.timeMinutes, 99u);
					setup.teamAttack = (rrx.flags & 0x01u) != 0u;
					setup.pauseEnabled = (rrx.flags & 0x02u) != 0u;
					setup.allowCustomMiiSize = GetActiveOnlineCustomMiiSize();
					setup.saltyRunback = false;
					if (setup.allowCustomMiiSize != prevAllowCustomMiiSize)
					{
						// Re-decode any already-received peer S4MP packets and re-encode local S4MP
						// under the authoritative Host S4RM allowCustomMiiSize rule so Mii height/weight
						// never diverges when S4MP arrives before S4RM (#284/#291/#298).
						for (size_t s = 0u; s < 8u; ++s)
						{
							if (hasRawMiiPkt[s])
								applyDecodedMiiPacket(rawMiiPkts[s], /*logDecode=*/true);
						}
						rebuildLocalMiiPkt();
						nextSend = std::chrono::steady_clock::now();
					}
					const uint8_t sc = std::min<uint8_t>(rrx.starterCount, static_cast<uint8_t>(kS4rmMaxStages));
					const uint8_t cc = std::min<uint8_t>(rrx.cpCount, static_cast<uint8_t>(kS4rmMaxStages));
					std::vector<uint16_t> roomStarters(rrx.starters, rrx.starters + sc);
					std::vector<uint16_t> roomCps(rrx.counterpicks, rrx.counterpicks + cc);
					std::vector<uint16_t> roomPool = BuildS4rmCappedRoomStagePool(roomStarters, roomCps);
					if (roomPool.empty())
						roomPool = !ho.stages.empty() ? ho.stages : ho.starters;
					if (!roomPool.empty() && (sc > 0u || cc > 0u || hostRoomSeq != 0u))
					{
						const auto rmSnapForStage = GetEffectiveRoomSnapshot();
						const auto& roomLinked = hasExplicitLinked
							? rxLinkedStages
							: ResolveRoomEffectiveLinkedStages(
								syncedGuestRules.hasExplicitStageExtras, syncedGuestRules.linkedStages,
								rmSnapForStage.ruleset.hasExplicitStageExtras, rmSnapForStage.ruleset.linkedStages,
								ho.linkedStages);
						const uint64_t roomBaseSeed = Fnv1a64(ho.matchId);
						setup.stageId = (hostRoomSeq != 0u)
							? SelectRoomRandomBagStage(roomPool, roomLinked, roomBaseSeed, hostRoomSeq)
							: SelectDeterministicWeightedStage(roomPool, roomLinked, setup.matchSeed, 0u, 0xFFu);
						if (hasExplicitOmega)
						{
							setup.stageForm = ResolveRematchStageForm(setup.stageId, rxOmegaStages);
						}
						else
						{
							const bool hasSnapExtras =
								syncedGuestRules.hasExplicitStageExtras || rmSnapForStage.ruleset.hasExplicitStageExtras;
							const auto& effOmegas = syncedGuestRules.hasExplicitStageExtras
								? syncedGuestRules.omegaStages
								: rmSnapForStage.ruleset.omegaStages;
							setup.stageForm = ResolveInitialMatchStageForm(
								true, setup.stageId, hasSnapExtras, effOmegas,
								ho.hasOfficialOmegaStages, ho.omegaStages);
						}
					}
					else if (hasExplicitOmega)
					{
						setup.stageForm = ResolveRematchStageForm(setup.stageId, rxOmegaStages);
					}
					const EffectiveHandicapPolicy appliedHc = GetActiveOnlineHandicapPolicy();
					cemuLog_log(LogType::Force, "[Smash4S4RM] Applied Host room rules (stocks={}, mins={}, pause={}, hc={}:{}, stageChoice={}, bestOf={}, starters={}, cp={}, omega={}, linked={}, seq={})",
						setup.stockCount, setup.timeMinutes, setup.pauseEnabled ? 1 : 0,
						static_cast<unsigned>(appliedHc.handicapMode), static_cast<unsigned>(appliedHc.maxHandicapPct),
						static_cast<unsigned>(rrx.stageChoice), static_cast<unsigned>(rrx.bestOf),
						static_cast<unsigned>(rrx.starterCount), static_cast<unsigned>(rrx.cpCount),
						static_cast<unsigned>(rxOmegaStages.size()), static_cast<unsigned>(rxLinkedStages.size()),
						static_cast<unsigned>(hostRoomSeq));
				}
			}
			else if (n == static_cast<int>(sizeof(PreMatchItemMaskPacket)) &&
			         std::memcmp(rxRaw, "S4IM", 4) == 0 && rxRaw[4] == 1 &&
			         ShouldAcceptInboundRoomPreMatchPacket(inRoomMode, localPkt.slot, rxRaw[5]))
			{
				const uint32_t rxCrc =
					(static_cast<uint32_t>(rxRaw[20]) << 24u) |
					(static_cast<uint32_t>(rxRaw[21]) << 16u) |
					(static_cast<uint32_t>(rxRaw[22]) << 8u) |
					static_cast<uint32_t>(rxRaw[23]);
				if (rxCrc == Crc32Bytes(rxRaw, 20u))
				{
					notePeerHeard(rxRaw[5], now);
					std::array<uint32_t, 3> mask{};
					for (size_t i = 0u; i < 3u; ++i)
					{
						mask[i] =
							(static_cast<uint32_t>(rxRaw[8u + i * 4u + 0u]) << 24u) |
							(static_cast<uint32_t>(rxRaw[8u + i * 4u + 1u]) << 16u) |
							(static_cast<uint32_t>(rxRaw[8u + i * 4u + 2u]) << 8u) |
							static_cast<uint32_t>(rxRaw[8u + i * 4u + 3u]);
					}
					receivedItemMask = true;
					RoomRulesConfig syncedImRules{};
					{
						std::lock_guard lk(g_mtx);
						g_roomRules.itemSwitchMask = mask;
						syncedImRules = g_roomRules;
					}
					if (BrawlOnlineCore::IsAvailable() && g_coreInited)
					{
						const auto curRm = GetEffectiveRoomSnapshot();
						BrawlOnlineCore::RoomRulesSnapshot wr = curRm.rules;
						wr.valid = true;
						wr.itemSwitchMask = syncedImRules.itemSwitchMask;
						BrawlOnlineCore::RoomSetRules(wr);
						RefreshSyncedRoomRulesSignatureSilently();
					}
					cemuLog_log(LogType::Force, "[Smash4S4IM] Synced Host itemSwitchMask={:08x}:{:08x}:{:08x}",
						mask[0], mask[1], mask[2]);
				}
			}
			else if (n == static_cast<int>(sizeof(PreMatchCustomSpecialsPacket)) &&
			         std::memcmp(rxRaw, "S4CS", 4) == 0 && inRoomMode)
			{
				uint8_t csSlot = 0u;
				bool csRoomOn = false;
				bool csLocked = false;
				std::array<uint8_t, 4> csSp{};
				if (UnpackS4csPacket(rxRaw, static_cast<size_t>(n),
				                     localPkt.slot, preMatchIdHash,
				                     csSlot, csRoomOn, csLocked, csSp))
				{
					notePeerHeard(csSlot, now);
					receivedCustomSpec[csSlot] = true;
					peerCustomSpecVals[csSlot] = csSp;
					if (csSlot == 0u && localPkt.slot != 0u && csRoomOn)
					{
						hostAdvertisedCustomSpec = true;
						const bool newlyEnabled = !setup.customSpecialsEnabled;
						setup.customSpecialsEnabled = true;
						{
							std::lock_guard lk(g_mtx);
							g_roomRules.customFighters = true;
						}
						if (BrawlOnlineCore::IsAvailable() && g_coreInited)
						{
							const auto curRm = GetEffectiveRoomSnapshot();
							BrawlOnlineCore::RoomRulesSnapshot wr = curRm.rules;
							wr.valid = true;
							wr.customFighters = true;
							BrawlOnlineCore::RoomSetRules(wr);
							RefreshSyncedRoomRulesSignatureSilently();
						}
						if (newlyEnabled || !hasLocalCustomSpecPkt)
						{
							rebuildLocalCustomSpecPkt(true);
							nextSend = std::chrono::steady_clock::now();
						}
					}
					(void)ApplyDeferredPeerCustomSpecialsForSlot(
						setup.players[csSlot].fighterId, true, csSp, setup.players[csSlot].customSpecials);
				}
			}
			else if (n == static_cast<int>(smash4_online::kS4rcWireBytes) &&
			         std::memcmp(rxRaw, "S4RC", 4) == 0 && inRoomMode && localPkt.slot != 0u)
			{
				smash4_online::RoomCasualRules rxCasual{};
				if (smash4_online::decode_s4rc_trailer(rxRaw, static_cast<size_t>(n), rxCasual))
				{
					rxCasual.enforce_competitive_firewall(true);
					receivedCasualRules = true;
					setup.casual = rxCasual;
					setup.autoSkipResults = !rxCasual.show_results;
					if (rxCasual.sudden_death_mode != 0u)
						setup.competitiveTimeoutTiebreak = false;
					if (rxCasual.equipment_mode == static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kHostGlobal))
					{
						for (auto& ps : setup.players)
						{
							if (ps.active)
								ps.equipment = rxCasual.resolve_slot_equipment(true, ps.equipment);
						}
					}
					else if (rxCasual.equipment_mode == static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kOff))
					{
						for (auto& ps : setup.players)
							ps.equipment = {};
					}
					else
					{
						for (auto& ps : setup.players)
							ps.equipment.canonicalize(rxCasual.equip_stat_cap);
					}
					{
						std::lock_guard lk(g_mtx);
						g_roomRules.casual = rxCasual;
					}
					if (BrawlOnlineCore::IsAvailable() && g_coreInited)
					{
						const auto curRm = GetEffectiveRoomSnapshot();
						BrawlOnlineCore::RoomRulesSnapshot wr = curRm.rules;
						wr.valid = true;
						wr.showResults = rxCasual.show_results;
						wr.sdPenalty2 = rxCasual.sd_penalty_2;
						wr.suddenDeathMode = rxCasual.sudden_death_mode;
						wr.equipmentMode = rxCasual.equipment_mode;
						wr.equipStatCap = rxCasual.equip_stat_cap;
						wr.globalEquipAttack = rxCasual.global_equipment.attack;
						wr.globalEquipDefense = rxCasual.global_equipment.defense;
						wr.globalEquipSpeed = rxCasual.global_equipment.speed;
						wr.globalEquipBonuses = rxCasual.global_equipment.bonus_ids;
						wr.specialSmashEnabled = rxCasual.special_smash.enabled;
						wr.specialVital = rxCasual.special_smash.vital;
						wr.specialSize = rxCasual.special_smash.size;
						wr.specialHead = rxCasual.special_smash.head;
						wr.specialBody = rxCasual.special_smash.body;
						wr.specialStatus = rxCasual.special_smash.status;
						wr.specialWeight = rxCasual.special_smash.weight;
						wr.specialSpeed = rxCasual.special_smash.speed;
						wr.specialCamera = rxCasual.special_smash.camera;
						wr.specialStaminaHp = rxCasual.special_smash.stamina_hp;
						BrawlOnlineCore::RoomSetRules(wr);
						RefreshSyncedRoomRulesSignatureSilently();
					}
					rebuildLocalEquipPkt();
					nextSend = std::chrono::steady_clock::now();
					cemuLog_log(LogType::Force,
						"[Smash4S4RC] Synced Host casual rules (showRes={}, sd2={}, sdMode={}, eqMode={}, spOn={})",
						rxCasual.show_results ? 1 : 0, rxCasual.sd_penalty_2 ? 1 : 0,
						static_cast<unsigned>(rxCasual.sudden_death_mode),
						static_cast<unsigned>(rxCasual.equipment_mode),
						rxCasual.special_smash.is_active() ? 1 : 0);
				}
			}
			else if (n == static_cast<int>(smash4_online::kS4eqWireBytes) &&
			         std::memcmp(rxRaw, "S4EQ", 4) == 0 && inRoomMode)
			{
				smash4_online::S4eqLoadoutPacket eq{};
				if (smash4_online::decode_s4eq_packet(rxRaw, static_cast<size_t>(n), eq) &&
				    eq.slot < 8u && eq.slot != localPkt.slot)
				{
					receivedEquip[eq.slot] = true;
					auto& dst = setup.players[eq.slot];
					dst.equipment = setup.casual.resolve_slot_equipment(true, eq.equipment);
					if (setup.customSpecialsEnabled)
					{
						for (size_t i = 0u; i < 4u; ++i)
							dst.customSpecials[i] = (eq.specials[i] <= 2u) ? eq.specials[i] : 0u;
						dst.hasCustomSpecials = true;
					}
				}
			}
			else if (n == static_cast<int>(sizeof(PreMatchDlcCapsPacket)) &&
			         std::memcmp(rxRaw, "S4DL", 4) == 0 && !inRoomMode)
			{
				uint8_t dlSlot = 0u;
				uint8_t dlOwnedStages = kAllDlcStagesOwnedMask;
				uint8_t dlMissingFighters = 0u;
				if (UnpackS4dlPacket(rxRaw, static_cast<size_t>(n),
				                     localPkt.slot, preMatchIdHash,
				                     dlSlot, dlOwnedStages, dlMissingFighters))
				{
					notePeerHeard(dlSlot, now);
					peerOwnedDlcStageMasks[dlSlot] = dlOwnedStages;
					receivedDlcCaps[dlSlot] = true;
				}
			}
			else if (n == static_cast<int>(sizeof(SetupKeyPacket)) &&
			         std::memcmp(rxRaw, "S4SK", 4) == 0 && rxRaw[4] == 1u && rxRaw[5] < 8u)
			{
				notePeerHeard(rxRaw[5], now);
				// Peer already advanced to S4SK while we still await S4RM/S4IM/S4MP/S4CS/S4DL/S4MS:
				// immediately pull by sending our S4MS back so peer echoes all companion packets!
				sock.SendTo(&localPkt, sizeof(localPkt), fromEp);
				if (hasLocalMiiPkt)
					sock.SendTo(&localMiiPkt, sizeof(localMiiPkt), fromEp);
				if (hasLocalRoomRulesPkt && !localRoomRulesPkt.empty())
					sock.SendTo(localRoomRulesPkt.data(), localRoomRulesPkt.size(), fromEp);
				if (hasLocalItemMaskPkt)
					sock.SendTo(&localItemMaskPkt, sizeof(localItemMaskPkt), fromEp);
				if (hasLocalCustomSpecPkt)
					sock.SendTo(&localCustomSpecPkt, sizeof(localCustomSpecPkt), fromEp);
				if (hasLocalCasualRulesPkt)
					sock.SendTo(localCasualRulesPkt.data(), localCasualRulesPkt.size(), fromEp);
				if (hasLocalEquipPkt)
					sock.SendTo(localEquipPkt.data(), localEquipPkt.size(), fromEp);
				if (hasLocalDlcCapsPkt)
					sock.SendTo(&localDlcCapsPkt, sizeof(localDlcCapsPkt), fromEp);
			}
			else
			{
				sock.WaitReadable(20);
			}
		}

		// Apply peer-union DLC stage ownership filter for Unranked / 2v2 random stage rolling BEFORE S4SK:
		// - Full-DLC <-> Full-DLC or Non-DLC <-> Full-DLC (incl. 0.3.29): union == 0xFF -> bit-identical!
		// - Non-DLC <-> Non-DLC (or Partial <-> Non-DLC): excludes DLC stages owned by NEITHER player!
		{
			uint8_t activeSlotMask = 0u;
			for (size_t s = 0u; s < setup.players.size(); ++s)
			{
				if (setup.players[s].active)
					activeSlotMask |= static_cast<uint8_t>(1u << s);
			}
			const uint8_t matchUnionOwnedDlc = inRoomMode
				? kAllDlcStagesOwnedMask
				: ComputeMatchUnionOwnedDlcStageMask(activeSlotMask, peerOwnedDlcStageMasks);
			const uint8_t matchUnownedDlc = static_cast<uint8_t>(~matchUnionOwnedDlc);
			{
				std::lock_guard lk(g_mtx);
				g_pairedAllPeersUnownedDlcStageMask = matchUnownedDlc;
			}
			if (!inRoomMode && matchUnownedDlc != 0u &&
			    (ho.mode == BrawlOnlineCore::SearchMode::Unranked || ho.mode == BrawlOnlineCore::SearchMode::Twos))
			{
				const auto& rawPool = !ho.stages.empty() ? ho.stages : ho.starters;
				const auto filteredPool = FilterStagePoolByUnownedDlcStages(rawPool, matchUnownedDlc);
				std::vector<std::vector<uint8_t>> fallbackLinkedStages;
#if defined(ENABLE_4GLORY_PLUGIN)
				if (ho.linkedStages.empty() && !ho.hasOfficialOmegaStages && IsForGloryMode())
				{
					const auto officialMode = (ho.mode == BrawlOnlineCore::SearchMode::Twos)
						? smash4_online::OfficialPlayMode::kDoubles2v2
						: smash4_online::OfficialPlayMode::kUnranked1v1;
					const auto official = ForGloryOnline::CoreBackend::GetOfficialModeRuleset(
						ForGloryOnline::CoreBackend::ResolveActiveOfficialGameSlug(), officialMode);
					fallbackLinkedStages = official.ruleset.linked_stages;
				}
#endif
				const auto& effLinked = (!ho.linkedStages.empty() || ho.hasOfficialOmegaStages)
					? ho.linkedStages
					: fallbackLinkedStages;
				setup.stageId = SelectUnrankedRandomBagStage(filteredPool, effLinked, Fnv1a64(ho.matchId), 0u);
				setup.stageForm = ResolveInitialMatchStageForm(
					false, setup.stageId, false, {}, ho.hasOfficialOmegaStages, ho.omegaStages);
			}
		}

		// Canonicalize Random picks, padSlots (GC -> 9+s, VPAD -> 0, KPAD -> s+1), and color clashes before computing S4SK!
		if (needRoomCharPickOut && allPicksComplete && inRoomForCharPick)
		{
			bool anyPeerNeedsPick = false;
			bool allPeersCapable = true;
			for (const auto& [rslot, ra] : remotes)
			{
				if (rslot >= 0 && rslot < 8)
				{
					if (peerNeedRoomCharPick[rslot])
						anyPeerNeedsPick = true;
					if (!peerRoomCharPickCapable[rslot])
						allPeersCapable = false;
				}
			}
			*needRoomCharPickOut = ResolveRoomCharPickNegotiation(
				inRoomForCharPick, ho.players.size(),
				localNeedsRoomCharPick, anyPeerNeedsPick, allPeersCapable);
		}
		const bool deferRoomCharPick = (needRoomCharPickOut && *needRoomCharPickOut);
		const S4msPreMatchSetupAction s4msAction = DecideS4msPreMatchSetupAction(enableCharPick, deferRoomCharPick);
		if (s4msAction == S4msPreMatchSetupAction::CanonicalizeBlindPick)
		{
			CanonicalizeSetupForPreMatchBlindPick(setup, true);
		}
		else if (s4msAction == S4msPreMatchSetupAction::ResolveRandomNow)
		{
			bool inRoomNow = false;
			uint16_t effRoomSeq = 0u;
			uint8_t effRoomBestOf = 1u;
			{
				std::lock_guard lk(g_mtx);
				inRoomNow = g_inRoomSessionMode;
				effRoomSeq = g_roomMatchSeq;
				effRoomBestOf = NormalizeRoomBestOf(g_roomRules.bestOf);
			}
			std::string randomTag;
			uint32_t randomGameCounter = 0u;
			smash4_online::build_random_fighter_resolve_context(
				ho.matchId, false, 0u, -1, 1u, inRoomNow, effRoomSeq,
				randomTag, randomGameCounter, effRoomBestOf);
			uint8_t rpMask = 0u;
			uint8_t rcPrefMask = 0u;
			std::array<uint8_t, 8> rpWireBytes{};
			MarkRandomPicksBeforeResolve(setup, &rpMask, &rcPrefMask, &rpWireBytes);
			{
				std::lock_guard lk(g_mtx);
				g_randomPickMask = rpMask;
				g_randomCostumePrefMask = rcPrefMask;
				g_randomSlotWireBytes = rpWireBytes;
			}
			ResolveRandomFighters(setup, randomTag, randomGameCounter);
		}
		// S4msPreMatchSetupAction::DeferRoomCharPick: preserve pre-locked Random fighterId (0/200)
		// and 1-bit costume policy byte intact through S4SK so S4CP completion resolves all slots
		// together with symmetric anti-ditto and intact g_randomPickMask / g_randomCostumePrefMask.
		CanonicalizeHumanPadSlotsForMatch(setup, IsForGloryMode(), gcSlotMaskOut);
		PublishRollbackSlotPadTypesFromSetup(setup);
		ResolveColorClashes(setup, enforceTeamColors);
		ClampMatchSetupHandicapIndices(setup, GetActiveOnlineHandicapPolicy());
		g_gcSlotMask.store(gcSlotMaskOut, std::memory_order_release);

		// S4SK 16-byte setup-key pre-Frame-0 confirmation barrier (closes the socket BEFORE GekkoNet binds localPort).
		const uint64_t localKey = ComputeMatchSetupKey(setup, gcSlotMaskOut);
		SetupKeyPacket localSk{};
		std::memcpy(localSk.magic, "S4SK", 4);
		localSk.version = 1;
		localSk.slot = localPkt.slot;
		localSk.setupKey = localKey;

		std::array<bool, 8> skGot{};
		std::array<bool, 8> skPeerAckedUs{};
		skGot[localPkt.slot] = true;
		skPeerAckedUs[localPkt.slot] = true;
		uint8_t localAckMask = static_cast<uint8_t>(1u << localPkt.slot);
		localSk.reserved[0] = localAckMask;
		bool allSkComplete = false;
		bool allSkSeen = false;
		auto skAckDrainDeadline = std::chrono::steady_clock::time_point::max();
		bool skKeyMismatch = false;
		bool mismatch = !allPicksComplete || peerAborted || localShutdownAbort || heardPeerSilentAbort;
		const int skTimeoutMs = (ho.players.size() >= 3u) ? 6000 : 3500;
		const auto skDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(skTimeoutMs);
		auto nextSkSend = std::chrono::steady_clock::now();

		while (std::chrono::steady_clock::now() < skDeadline && !mismatch)
		{
			const auto now = std::chrono::steady_clock::now();
			if (g_shutdownDisconnectSent.load(std::memory_order_acquire) || !CafeSystem::IsTitleRunning())
			{
				localShutdownAbort = true;
				mismatch = true;
				break;
			}
			localSk.reserved[0] = localAckMask;
			if (now >= nextSkSend)
			{
				for (const auto& [rslot, ra] : remotes)
				{
					sock.SendTo(&localSk, sizeof(localSk), ra);
					// While a remote peer has not yet reached S4SK (!skGot[rslot]), also keep
					// pushing S4MS + S4MP + Host S4RM/S4IM/S4CS so any dropped rules/Mii packet
					// recovers in 1 RTT without waiting for a pull (#309).
					if (rslot >= 0 && rslot < 8 && !skGot[rslot])
					{
						sock.SendTo(&localPkt, sizeof(localPkt), ra);
						if (hasLocalMiiPkt)
							sock.SendTo(&localMiiPkt, sizeof(localMiiPkt), ra);
						if (hasLocalRoomRulesPkt && !localRoomRulesPkt.empty())
							sock.SendTo(localRoomRulesPkt.data(), localRoomRulesPkt.size(), ra);
						if (hasLocalItemMaskPkt)
							sock.SendTo(&localItemMaskPkt, sizeof(localItemMaskPkt), ra);
						if (hasLocalCustomSpecPkt)
							sock.SendTo(&localCustomSpecPkt, sizeof(localCustomSpecPkt), ra);
						if (hasLocalCasualRulesPkt)
							sock.SendTo(localCasualRulesPkt.data(), localCasualRulesPkt.size(), ra);
						if (hasLocalEquipPkt)
							sock.SendTo(localEquipPkt.data(), localEquipPkt.size(), ra);
						if (hasLocalDlcCapsPkt)
							sock.SendTo(&localDlcCapsPkt, sizeof(localDlcCapsPkt), ra);
					}
				}
				nextSkSend = now + std::chrono::milliseconds(50);
			}

			bool allSk = true;
			bool allAckedUs = true;
			for (const auto& [rslot, ra] : remotes)
			{
				if (rslot >= 0 && rslot < 8)
				{
					if (!skGot[rslot])
					{
						allSk = false;
						allAckedUs = false;
						break;
					}
					if (!skPeerAckedUs[rslot])
						allAckedUs = false;
				}
			}
			if (allSk && !allSkSeen)
			{
				allSkSeen = true;
				skAckDrainDeadline = now + std::chrono::milliseconds(600);
				for (const auto& [rslot, ra] : remotes)
					sock.SendTo(&localSk, sizeof(localSk), ra);
			}
			if (allSk && (allAckedUs || now >= skAckDrainDeadline))
			{
				allSkComplete = true;
				for (int k = 0; k < 3; ++k)
					for (const auto& [rslot, ra] : remotes)
						sock.SendTo(&localSk, sizeof(localSk), ra);
				{
					std::lock_guard echoLk(g_s4skEchoMtx);
					g_cachedConfirmedS4skEcho = {};
					g_cachedConfirmedS4skEcho.valid = true;
					g_cachedConfirmedS4skEcho.matchIdHash = preMatchIdHash;
					g_cachedConfirmedS4skEcho.skPkt = localSk;
					g_cachedConfirmedS4skEcho.hasBase = true;
					g_cachedConfirmedS4skEcho.basePkt = localPkt;
					g_cachedConfirmedS4skEcho.hasMii = hasLocalMiiPkt;
					if (hasLocalMiiPkt)
						g_cachedConfirmedS4skEcho.miiPkt = localMiiPkt;
					g_cachedConfirmedS4skEcho.hasRoomRules = hasLocalRoomRulesPkt;
					if (hasLocalRoomRulesPkt)
						g_cachedConfirmedS4skEcho.roomRulesPkt = localRoomRulesPkt;
					g_cachedConfirmedS4skEcho.hasItemMask = hasLocalItemMaskPkt;
					if (hasLocalItemMaskPkt)
						g_cachedConfirmedS4skEcho.itemMaskPkt = localItemMaskPkt;
					g_cachedConfirmedS4skEcho.hasCustomSpecials = hasLocalCustomSpecPkt;
					if (hasLocalCustomSpecPkt)
						g_cachedConfirmedS4skEcho.customSpecialsPkt = localCustomSpecPkt;
					g_cachedConfirmedS4skEcho.hasCasualRules = hasLocalCasualRulesPkt;
					if (hasLocalCasualRulesPkt)
						g_cachedConfirmedS4skEcho.casualRulesPkt = localCasualRulesPkt;
					g_cachedConfirmedS4skEcho.hasEquip = hasLocalEquipPkt;
					if (hasLocalEquipPkt)
						g_cachedConfirmedS4skEcho.equipPkt = localEquipPkt;
				}
				cemuLog_log(LogType::Force, "[Smash4S4SK] Setup key matched: 0x{:016x} (acked={})",
					static_cast<unsigned long long>(localKey), allAckedUs ? 1 : 0);
				{
					const EffectiveHandicapPolicy hcPol = GetActiveOnlineHandicapPolicy();
					char hexKey[32]{};
					std::snprintf(hexKey, sizeof(hexKey), "0x%016llx", static_cast<unsigned long long>(localKey));
					const std::string fields =
						std::string("{\"matched\":true,\"s4sk\":") + ForGloryOnline::Hygiene::JsonEscapeString(hexKey) +
						",\"acked\":" + (allAckedUs ? "true" : "false") +
						",\"mode\":" + std::to_string(static_cast<int>(ho.mode)) +
						",\"stocks\":" + std::to_string(static_cast<unsigned>(setup.stockCount)) +
						",\"time_minutes\":" + std::to_string(static_cast<unsigned>(setup.timeMinutes)) +
						",\"handicap_mode\":" + std::to_string(static_cast<unsigned>(hcPol.handicapMode)) +
						",\"handicap_max_pct\":" + std::to_string(static_cast<unsigned>(hcPol.maxHandicapPct)) +
						",\"local_slot\":" + std::to_string(ho.localSlot) + "}";
					ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
						"s4sk_match",
						Rollback::GetBootSwapCount(),
						GetCurrentSceneName(),
						ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
						StateToString(g_state.load(std::memory_order_acquire)),
						fields);
				}
				break;
			}

			uint8_t rxBuf[512]{};
			const int n = sock.RecvFrom(rxBuf, sizeof(rxBuf));
			if (TryParseS4msAbortPacket(rxBuf, n, localPkt.slot, preMatchIdHash, abortPeerSlot, abortPeerReason))
			{
				peerAborted = true;
				mismatch = true;
				cemuLog_log(LogType::Force,
					"[Smash4S4SK] Peer slot={} sent S4DC abort (reason={}) - exiting barrier immediately",
					static_cast<unsigned>(abortPeerSlot), static_cast<unsigned>(abortPeerReason));
				break;
			}
			if (n == static_cast<int>(sizeof(SetupKeyPacket)) && std::memcmp(rxBuf, "S4SK", 4) == 0)
			{
				SetupKeyPacket rxSk{};
				std::memcpy(&rxSk, rxBuf, sizeof(rxSk));
				if (rxSk.version == 1 && rxSk.slot < 8)
				{
					if (rxSk.setupKey != localKey)
					{
						uint8_t diagStyle = 1u;
						uint8_t diagDmg = 10u;
						uint8_t diagItems = 0u;
						bool diagScore = false;
						bool diagGauge = true;
						bool diagPause = setup.pauseEnabled;
						const bool diagInRoom = GetRoomRuleOverridesForMatch(
							diagStyle, diagDmg, diagItems, diagScore, diagGauge, diagPause);
						const EffectiveHandicapPolicy diagHc = GetActiveOnlineHandicapPolicy();
						int diagMode = 0;
						{
							std::lock_guard lk(g_mtx);
							diagMode = static_cast<int>(g_activeSearchMode);
						}
						std::string diagManifest8 = "00000000";
						bool diagModOverlay = false;
						std::string diagModSrc = "none";
#if defined(ENABLE_4GLORY_PLUGIN)
						if (IsForGloryMode())
						{
							const auto mf = ForGloryOnline::CoreBackend::GetActiveManifestSha256();
							char mfBuf[16]{};
							std::snprintf(mfBuf, sizeof(mfBuf), "%02x%02x%02x%02x", mf[0], mf[1], mf[2], mf[3]);
							diagManifest8 = mfBuf;
							diagModOverlay = ForGloryOnline::Extensions::IsModRulesetOverlayActiveForOnlineDefault();
							diagModSrc = ForGloryOnline::Extensions::GetModRulesetResolvedSourceForLog();
						}
#endif
						std::string diagSlots;
						for (int si = 0; si < 8; ++si)
						{
							const auto& sp = setup.players[si];
							if (!sp.active)
								continue;
							if (!diagSlots.empty())
								diagSlots.push_back(',');
							char sb[64]{};
							std::snprintf(sb, sizeof(sb), "p%d=%u:%u:pad%u:t%u:m%d",
								si, static_cast<unsigned>(sp.fighterId), static_cast<unsigned>(sp.costumeId),
								static_cast<unsigned>(sp.padSlot), static_cast<unsigned>(sp.teamId),
								sp.hasMii ? 1 : 0);
							diagSlots += sb;
						}
						cemuLog_log(LogType::Force,
							"[Smash4S4SK] SETUP KEY MISMATCH! local=0x{:016x} peer[slot={}]=0x{:016x} "
							"(stage={}:f{}, style={}, stocks={}, mins={}, dmg={}, items={}, score={}, gauge={}, pause={}, "
							"hc={}:{}, miiSize={}, teams={}, teamAtk={}, gcMask=0x{:x}, seed=0x{:016x}, "
							"mode={}, inRoom={}, modOverlay={}, modSrc={}, manifest8={}, slots=[{}])",
							static_cast<unsigned long long>(localKey), rxSk.slot, static_cast<unsigned long long>(rxSk.setupKey),
							static_cast<unsigned>(setup.stageId), static_cast<unsigned>(setup.stageForm),
							static_cast<unsigned>(diagStyle), static_cast<unsigned>(setup.stockCount),
							static_cast<unsigned>(setup.timeMinutes), static_cast<unsigned>(diagDmg),
							static_cast<unsigned>(diagItems), diagScore ? 1 : 0, diagGauge ? 1 : 0,
							diagPause ? 1 : 0, static_cast<unsigned>(diagHc.handicapMode),
							static_cast<unsigned>(diagHc.maxHandicapPct), setup.allowCustomMiiSize ? 1 : 0,
							setup.teamBattle ? 1 : 0, setup.teamAttack ? 1 : 0,
							static_cast<unsigned>(gcSlotMaskOut), static_cast<unsigned long long>(setup.matchSeed),
							diagMode, diagInRoom ? 1 : 0, diagModOverlay ? 1 : 0, diagModSrc, diagManifest8, diagSlots);
						{
							char hexLocal[32]{};
							char hexPeer[32]{};
							std::snprintf(hexLocal, sizeof(hexLocal), "0x%016llx", static_cast<unsigned long long>(localKey));
							std::snprintf(hexPeer, sizeof(hexPeer), "0x%016llx", static_cast<unsigned long long>(rxSk.setupKey));
							const std::string fields =
								std::string("{\"matched\":false,\"s4sk\":") + ForGloryOnline::Hygiene::JsonEscapeString(hexLocal) +
								",\"peer_s4sk\":" + ForGloryOnline::Hygiene::JsonEscapeString(hexPeer) +
								",\"peer_slot\":" + std::to_string(static_cast<unsigned>(rxSk.slot)) + "}";
							ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
								"s4sk_match",
								Rollback::GetBootSwapCount(),
								GetCurrentSceneName(),
								ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
								StateToString(g_state.load(std::memory_order_acquire)),
								fields);
						}
						skKeyMismatch = true;
						mismatch = true;
						break;
					}
					skGot[rxSk.slot] = true;
					localAckMask |= static_cast<uint8_t>(1u << rxSk.slot);
					if ((rxSk.reserved[0] & static_cast<uint8_t>(1u << localPkt.slot)) != 0u)
						skPeerAckedUs[rxSk.slot] = true;
				}
			}
			else if (n == static_cast<int>(sizeof(PreMatchPacket)) && std::memcmp(rxBuf, "S4MS", 4) == 0 && (rxBuf[11] & 2u) == 0u)
			{
				// Peer is still awaiting our S4MS/S4MP/S4RM/S4IM/S4CS pre-match packets (e.g. dropped Host S4RM
				// or late relay ACK): echo ALL authoritative pre-match packets immediately (#309)!
				for (const auto& [rslot, ra] : remotes)
				{
					sock.SendTo(&localPkt, sizeof(localPkt), ra);
					if (hasLocalMiiPkt)
						sock.SendTo(&localMiiPkt, sizeof(localMiiPkt), ra);
					if (hasLocalRoomRulesPkt && !localRoomRulesPkt.empty())
						sock.SendTo(localRoomRulesPkt.data(), localRoomRulesPkt.size(), ra);
					if (hasLocalItemMaskPkt)
						sock.SendTo(&localItemMaskPkt, sizeof(localItemMaskPkt), ra);
					if (hasLocalCustomSpecPkt)
						sock.SendTo(&localCustomSpecPkt, sizeof(localCustomSpecPkt), ra);
					if (hasLocalCasualRulesPkt)
						sock.SendTo(localCasualRulesPkt.data(), localCasualRulesPkt.size(), ra);
					if (hasLocalEquipPkt)
						sock.SendTo(localEquipPkt.data(), localEquipPkt.size(), ra);
					if (hasLocalDlcCapsPkt)
						sock.SendTo(&localDlcCapsPkt, sizeof(localDlcCapsPkt), ra);
				}
			}
			else
			{
				sock.WaitReadable(20);
			}
		}

		if (!remotes.empty() && (!allPicksComplete || !allSkComplete || mismatch))
		{
			ClearCachedConfirmedS4skEcho();
			if (!peerAborted)
			{
				const uint8_t abortReason = localShutdownAbort ? kS4dcReasonAppShutdown : kS4dcReasonPreMatchAbort;
				for (int k = 0; k < kShutdownDisconnectBurstCount; ++k)
				{
					const auto abortPkt = MakePairedCssDisconnectPacket(
						localPkt.slot, preMatchIdHash, abortReason, static_cast<uint32_t>(k));
					for (const auto& [rslot, ra] : remotes)
						sock.SendTo(&abortPkt, sizeof(abortPkt), ra);
					if (k + 1 < kShutdownDisconnectBurstCount)
						sock.WaitReadable(kShutdownDisconnectBurstSpacingMs);
				}
			}
			cemuLog_log(LogType::Force,
				"[Smash4S4MS] Pre-match sync FAILED (allPicks={}, allSk={}, skMismatch={}, peerAborted={}, heardSilent={}, localShutdown={}, expectRm={}, gotRm={}) - aborting match launch",
				allPicksComplete ? 1 : 0, allSkComplete ? 1 : 0, skKeyMismatch ? 1 : 0,
				peerAborted ? 1 : 0, heardPeerSilentAbort ? 1 : 0, localShutdownAbort ? 1 : 0,
				expectRoomRules ? 1 : 0, receivedRoomRules ? 1 : 0);
			mismatch = true;
		}

		if (!mismatch && ho.mode == BrawlOnlineCore::SearchMode::Ranked && !skipPingCheck && !remotes.empty())
		{
			const uint32_t matchHash = static_cast<uint32_t>(Fnv1a64(ho.matchId) & 0xFFFFFFFFu);
			std::array<std::chrono::steady_clock::time_point, 8> sentAt{};
			std::array<bool, 8> gotPong{};
			std::vector<uint32_t> rtts;
			rtts.reserve(8);
			uint32_t nextSeq = 0;
			auto nextPing = std::chrono::steady_clock::now();
			const auto burstDeadline = nextPing + std::chrono::milliseconds(600);
			while (std::chrono::steady_clock::now() < burstDeadline)
			{
				const auto now = std::chrono::steady_clock::now();
				if (g_shutdownDisconnectSent.load(std::memory_order_acquire) || !CafeSystem::IsTitleRunning())
				{
					mismatch = true;
					break;
				}
				if (nextSeq < 8 && now >= nextPing)
				{
					PingProbePacket pg{};
					std::memcpy(pg.magic, "S4PG", 4);
					pg.version = 1;
					pg.kind = 0;
					pg.slot = localPkt.slot;
					pg.matchIdHash = matchHash;
					pg.seq = nextSeq;
					sentAt[nextSeq] = now;
					for (const auto& [rslot, ra] : remotes)
						sock.SendTo(&pg, sizeof(pg), ra);
					++nextSeq;
					nextPing = now + std::chrono::milliseconds(35);
				}
				if (rtts.size() >= 8)
					break;
				uint8_t rxRaw[256]{};
				Online::UdpEndpoint from{};
				const int n = sock.RecvFrom(rxRaw, sizeof(rxRaw), &from);
				if (TryParseS4msAbortPacket(rxRaw, n, localPkt.slot, matchHash, abortPeerSlot, abortPeerReason))
				{
					peerAborted = true;
					mismatch = true;
					break;
				}
				if (n == static_cast<int>(sizeof(SetupKeyPacket)) && std::memcmp(rxRaw, "S4SK", 4) == 0)
				{
					// Peer is still finishing the S4SK barrier after packet drop: echo our confirmed S4SK immediately!
					sock.SendTo(&localSk, sizeof(localSk), from);
				}
				else if (n == static_cast<int>(sizeof(PingProbePacket)) && std::memcmp(rxRaw, "S4PG", 4) == 0)
				{
					PingProbePacket rx{};
					std::memcpy(&rx, rxRaw, sizeof(rx));
					if (rx.version == 1 && rx.matchIdHash == matchHash)
					{
						if (rx.kind == 0)
						{
							PingProbePacket pong = rx;
							pong.kind = 1;
							pong.slot = localPkt.slot;
							sock.SendTo(&pong, sizeof(pong), from);
						}
						else if (rx.kind == 1 && rx.seq < 8 && !gotPong[rx.seq])
						{
							gotPong[rx.seq] = true;
							const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
								std::chrono::steady_clock::now() - sentAt[rx.seq]).count();
							const uint32_t rttMs = std::max<uint32_t>(1u, static_cast<uint32_t>((us + 999) / 1000));
							rtts.push_back(rttMs);
						}
					}
				}
				else
				{
					sock.WaitReadable(10);
				}
			}
			uint32_t myRtt = 0;
			if (!rtts.empty())
			{
				std::sort(rtts.begin(), rtts.end());
				myRtt = rtts[rtts.size() / 2];
			}
			const uint32_t localThreshMs = g_pingCheckThresholdMs.load(std::memory_order_acquire);
			uint32_t peerRtt = 0;
			bool peerHasThresh = false;
			uint32_t peerThreshMs = 0u;
			ForGloryOnline::Hygiene::MutualAckTeardownState sumDrain{};
			uint8_t sumExpectedPeers = 0u;
			for (const auto& [rslot, ra] : remotes)
			{
				if (rslot >= 0 && rslot < 8 && rslot != static_cast<int>(localPkt.slot))
					sumExpectedPeers |= static_cast<uint8_t>(1u << rslot);
			}
			sumDrain.Reset(localPkt.slot, sumExpectedPeers);
			PingProbePacket sum{};
			std::memcpy(sum.magic, "S4PG", 4);
			sum.version = 1;
			sum.kind = 2;
			sum.slot = localPkt.slot;
			sum.answer = 0;
			sum.matchIdHash = matchHash;
			sum.reportedRttMs = myRtt;
			auto nextSum = std::chrono::steady_clock::now();
			const auto sumDeadline = nextSum + std::chrono::milliseconds(400);
			while (std::chrono::steady_clock::now() < sumDeadline)
			{
				const auto now = std::chrono::steady_clock::now();
				const uint64_t nowMs = SteadyNowMs();
				sum.seq = PackS4pgSummarySeq(sumDrain.LocalAckMask(), localThreshMs);
				if (now >= nextSum)
				{
					for (const auto& [rslot, ra] : remotes)
						sock.SendTo(&sum, sizeof(sum), ra);
					nextSum = now + std::chrono::milliseconds(40);
				}
				if (sumDrain.ShouldComplete(nowMs))
				{
					for (int k = 0; k < 2; ++k)
						for (const auto& [rslot, ra] : remotes)
							sock.SendTo(&sum, sizeof(sum), ra);
					break;
				}
				PingProbePacket rx{};
				Online::UdpEndpoint from{};
				const int n = sock.RecvFrom(&rx, sizeof(rx), &from);
				if (n == static_cast<int>(sizeof(rx)) && std::memcmp(rx.magic, "S4PG", 4) == 0 &&
				    rx.version == 1 && rx.matchIdHash == matchHash)
				{
					if (rx.kind == 0)
					{
						PingProbePacket pong = rx;
						pong.kind = 1;
						pong.slot = localPkt.slot;
						sock.SendTo(&pong, sizeof(pong), from);
					}
					else if (rx.kind == 2 && rx.slot != localPkt.slot)
					{
						peerRtt = rx.reportedRttMs;
						uint8_t rxAckMask = 0u;
						bool rxHasThresh = false;
						uint32_t rxThresh = 0u;
						UnpackS4pgSummarySeq(rx.seq, rxAckMask, rxHasThresh, rxThresh);
						if (rxHasThresh)
						{
							peerHasThresh = true;
							peerThreshMs = rxThresh;
						}
						sumDrain.OnPeerTerminal(rx.slot, rxAckMask);
						if (sumDrain.AllPeersReceived() && !sumDrain.armed)
						{
							sumDrain.Arm(nowMs, 200ull);
							sum.seq = PackS4pgSummarySeq(sumDrain.LocalAckMask(), localThreshMs);
							for (const auto& [rslot, ra] : remotes)
								sock.SendTo(&sum, sizeof(sum), ra);
						}
					}
				}
				else
				{
					sock.WaitReadable(10);
				}
			}
			const uint32_t agreedRtt = std::max(myRtt, peerRtt);
			const RankedPingNegotiationResult pingNeg = EvaluateRankedPingCheckNegotiation(
				agreedRtt, localThreshMs, peerHasThresh, peerThreshMs);
#if defined(ENABLE_4GLORY_PLUGIN)
			if (IsForGloryMode() && agreedRtt > 0u)
			{
				for (const auto& p : ho.players)
				{
					if (p.isLocal)
						continue;
					const std::string key = !p.connectCode.empty()
						? p.connectCode
						: (!p.displayName.empty() ? p.displayName : ("slot:" + std::to_string(p.slot)));
					ForGloryOnline::CoreBackend::NoteMeasuredPeerRttMs(key, static_cast<float>(agreedRtt));
				}
			}
#endif
			cemuLog_log(LogType::Force, "[Smash4S4PG] Ranked ping check: my={}ms peer={}ms agreed={}ms myThresh={}ms peerThresh={}ms effThresh={}ms prompt={} autoAccept={} (samples={})",
				myRtt, peerRtt, agreedRtt, localThreshMs, peerHasThresh ? peerThreshMs : 0u,
				pingNeg.effectiveThresholdMs, pingNeg.promptLocalUser ? 1 : 0,
				pingNeg.autoAcceptForPeer ? 1 : 0, rtts.size());
			if (pingNeg.enterPingCheck)
			{
				CloseS4pgSocket();
				{
					std::lock_guard slk(g_s4pgMtx);
					g_s4pgSock = std::move(sock);
#if defined(ENABLE_4GLORY_PLUGIN)
					g_s4pgRelay = std::move(preRelay);
#endif
					g_s4pgRemotes.clear();
					uint8_t pgExpectedPeers = 0u;
					for (const auto& [rslot, ra] : remotes)
					{
						g_s4pgRemotes.push_back(ra);
						if (rslot >= 0 && rslot < 8 && rslot != static_cast<int>(localPkt.slot))
							pgExpectedPeers |= static_cast<uint8_t>(1u << rslot);
					}
					g_s4pgMatchHash = matchHash;
					g_s4pgLocalSlot = localPkt.slot;
					g_s4pgTeardown.Reset(localPkt.slot, pgExpectedPeers);
					g_s4pgTeardownDecision = 0u;
				}
				{
					std::lock_guard lk(g_mtx);
					g_pingCheckActive = true;
					g_pingCheckMeasuredMs = agreedRtt;
					g_pingCheckMyAnswer = pingNeg.autoAcceptForPeer ? 1u : 0u;
					g_pingCheckPeerAnswer = 0;
					g_pingCheckOpenedAt = std::chrono::steady_clock::now();
					g_pingCheckHandover = ho;
					g_pingCheckSetup = setup;
					g_pingCheckEnableCharPick = enableCharPick;
					g_pingCheckSkipStageStrike = skipStageStrike;
				}
				if (pingNeg.autoAcceptForPeer)
				{
					SendS4pgAnswer(1u, agreedRtt);
					OpenCodePrompt(CodePromptKind::RankedPingPopup);
				}
				else if (g_hasNativePopup)
					QueueNativePopup(1u, "High Ping (" + std::to_string(agreedRtt) + " ms)\nPlay anyway?", 0u, NativePopupPurpose::RankedPingCheck);
				else
					OpenCodePrompt(CodePromptKind::RankedPingPopup);
				return PreMatchOutcome::PendingPingCheck;
			}
		}

		sock.Close();
#if defined(ENABLE_4GLORY_PLUGIN)
		if (preRelay)
		{
			// Harvest verified 2-leg peer RTT from the S4MS/S4SK pre-match RelayClient before closing
			// (never 1-leg relay RTT and never 0ms) so Auto Input Delay has a warm seed before Frame 0.
			if (!mismatch && IsForGloryMode())
			{
				for (const auto& p : ho.players)
				{
					if (p.isLocal)
						continue;
					const auto route = preRelay->peer_route(p.slot);
					uint16_t rttMs = 0xFFFFu;
					if (route == wiiunet::RelayRouteKind::kDirectP2P ||
					    route == wiiunet::RelayRouteKind::kDirectIPv6)
						rttMs = preRelay->peer_direct_rtt_ms(p.slot);
					else if (route == wiiunet::RelayRouteKind::kRegionalRelay)
						rttMs = preRelay->peer_relayed_rtt_ms(p.slot);
					if (rttMs != 0xFFFFu && rttMs > 0u)
					{
						const std::string key = !p.connectCode.empty()
							? p.connectCode
							: (!p.displayName.empty() ? p.displayName : ("slot:" + std::to_string(p.slot)));
						ForGloryOnline::CoreBackend::NoteMeasuredPeerRttMs(key, static_cast<float>(rttMs));
					}
				}
			}
			if (mismatch)
			{
				ForGloryOnline::CoreBackend::Detail::ClosePersistentPreMatchRelay(/*sendDisconnectBurst=*/true);
			}
			else
			{
				// Keep the persistent RelayClient alive across BattleScene load with zero unbind gap;
				// WiiuNetAdapter::OpenSocket() adopts this exact bound v4+v6 socket straight into Frame 0!
				ForGloryOnline::CoreBackend::Detail::DetachPreMatchRelayPhase(preRelay);
			}
		}
#endif
		return mismatch ? PreMatchOutcome::Mismatch : PreMatchOutcome::Ok;
	}

} // namespace Smash4Online::Detail
