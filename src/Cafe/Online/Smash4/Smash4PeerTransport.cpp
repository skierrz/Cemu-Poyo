#include "Cafe/Online/Smash4/Smash4Internal.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"
#include "smash4_online/guest_layout.h"
#include "smash4_online/mii_sync.h"
#include "smash4_online/nametag_filter.h"
#include "wiiunet/relay_client.h"
#endif
#include <memory>

namespace Smash4Online::Detail
{
	std::optional<std::string> ConfigureGameplayNetForActiveEngine(const BrawlOnlineCore::MatchHandover& ho, uint8_t gcMask)
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			std::string err;
			if (!ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho, gcMask, &err))
				return err.empty() ? std::string("4Glory WiiuNet handover configure failed") : err;
			Rollback::SetTransportAdapter(ForGloryOnline::CoreBackend::GetTransportAdapter());
			return std::nullopt;
		}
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

		static constexpr uint8_t PackCtrlAndHandicap(bool isGc, uint8_t handicapIdx) noexcept
		{
			return static_cast<uint8_t>((isGc ? 1u : 0u) | ((handicapIdx & 0x3Fu) << 2u));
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
		uint8_t itemFrequency;   // 0..4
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
	                                std::unique_ptr<wiiunet::RelayClient>& relayOut,
	                                std::vector<std::pair<int, Online::UdpEndpoint>>& remotesOut) noexcept
	{
		relayOut.reset();
		if (ho.relayHost.empty() || ho.relayPort == 0u || localTransportPort == 0u)
			return false;

		wiiunet::RelayConfig rcfg{};
		rcfg.relay_host = ho.relayHost;
		rcfg.relay_port = ho.relayPort;
		rcfg.match_id = ho.relayRoomId ? ho.relayRoomId : 1u;
		rcfg.relay_token = ho.relayToken;
		rcfg.relay_expiry_s = ho.relayExpiryS;
		rcfg.connect_token = (ho.connectToken != 0u) ? ho.connectToken : ho.relayToken;
		rcfg.local_slot = std::clamp(ho.localSlot, 0, wiiunet::kMaxPlayers - 1);
		rcfg.num_players = std::clamp<int>(static_cast<int>(ho.players.size()), 2, wiiunet::kMaxPlayers);
		rcfg.direct_prefer_ms = 150u;
		rcfg.enable_upnp_natpmp = false;
		rcfg.enable_qos = false;
		rcfg.enable_midmatch_upgrade = false;

		bool anyDirect = false;
		for (const auto& p : ho.players)
		{
			if (p.isLocal || p.isBot)
				continue;
			wiiunet::RelayPeerTarget tgt{};
			tgt.slot = p.slot;
			if (!ho.relayOnly)
			{
				tgt.external_host = p.endpointIp;
				tgt.external_port = p.endpointPort;
				tgt.lan_host = p.lanIp;
				tgt.lan_port = p.lanPort;
				tgt.ipv6_host = p.endpointIp6;
				tgt.ipv6_port = p.endpointPort6;
				if ((!tgt.external_host.empty() && tgt.external_port != 0u) ||
				    (!tgt.lan_host.empty() && tgt.lan_port != 0u) ||
				    (!tgt.ipv6_host.empty() && tgt.ipv6_port != 0u))
				{
					anyDirect = true;
				}
			}
			rcfg.peers.push_back(std::move(tgt));
		}
		if (rcfg.peers.empty())
			return false;
		rcfg.policy = (ho.relayOnly || !anyDirect) ? wiiunet::RelayPolicy::kRelayOnly : wiiunet::RelayPolicy::kAuto;

		auto relay = std::make_unique<wiiunet::RelayClient>();
		std::string err;
		if (!relay->open(rcfg, err) || !relay->start(err))
		{
			relay->close();
			cemuLog_log(LogType::Force, "[Smash4PreMatchRelay] RelayClient open/start failed ({}:{}): {}",
				ho.relayHost, ho.relayPort, err);
			return false;
		}
		relay->set_local_transport_port(localTransportPort);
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
			relay->close();
			return false;
		}
		remotesOut = std::move(resolved);
		relayOut = std::move(relay);
		cemuLog_log(LogType::Force, "[Smash4PreMatchRelay] Opened SM4R bridge (match={}, slot={}, localPort={}, relay={}:{}, peers={})",
			rcfg.match_id, rcfg.local_slot, localTransportPort, ho.relayHost, ho.relayPort, remotesOut.size());
		return true;
	}
#endif

	std::mutex g_s4pgMtx;
	Online::PeerUdpSocket g_s4pgSock;
#if defined(ENABLE_4GLORY_PLUGIN)
	std::unique_ptr<wiiunet::RelayClient> g_s4pgRelay;
#endif
	std::vector<Online::UdpEndpoint> g_s4pgRemotes;
	uint32_t g_s4pgMatchHash = 0;
	int g_s4pgLocalSlot = 0;
	ForGloryOnline::Hygiene::MutualAckTeardownState g_s4pgTeardown{};
	uint8_t g_s4pgTeardownDecision = 0u; // 0=none, 1=accept, 2=cancel

	std::mutex g_s4cpMtx;
	Online::PeerUdpSocket g_s4cpSock;
#if defined(ENABLE_4GLORY_PLUGIN)
	std::unique_ptr<wiiunet::RelayClient> g_s4cpRelay;
#endif
	std::vector<std::pair<int, Online::UdpEndpoint>> g_s4cpRemotes;
	std::chrono::steady_clock::time_point g_s4cpNextSend{};
	ForGloryOnline::Hygiene::MutualAckTeardownState g_s4cpTeardown{};
	struct S4cpPeerMiiSyncState
	{
		uint64_t waitStartMs = 0u;
	};
	S4cpPeerMiiSyncState g_s4cpPeerMiiSync{};

	uint64_t SteadyNowMs() noexcept
	{
		return static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count());
	}

	void CloseS4pgSocket() noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		std::unique_ptr<wiiunet::RelayClient> relayToClose;
#endif
		{
			std::lock_guard lk(g_s4pgMtx);
			g_s4pgSock.Close();
#if defined(ENABLE_4GLORY_PLUGIN)
			relayToClose = std::move(g_s4pgRelay);
#endif
			g_s4pgRemotes.clear();
			g_s4pgMatchHash = 0;
			g_s4pgTeardown.Reset(0u, 0u);
			g_s4pgTeardownDecision = 0u;
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		if (relayToClose)
			relayToClose->close();
#endif
	}

	void CloseS4cpSocket() noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		std::unique_ptr<wiiunet::RelayClient> relayToClose;
#endif
		{
			std::lock_guard lk(g_s4cpMtx);
			g_s4cpSock.Close();
#if defined(ENABLE_4GLORY_PLUGIN)
			relayToClose = std::move(g_s4cpRelay);
#endif
			g_s4cpRemotes.clear();
			g_s4cpTeardown.Reset(0u, 0u);
			g_s4cpPeerMiiSync.waitStartMs = 0u;
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		if (relayToClose)
			relayToClose->close();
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
	std::unique_ptr<wiiunet::RelayClient> g_s4ssRelay;
#endif
	std::vector<Online::UdpEndpoint> g_s4ssRemotes;
	uint32_t g_s4ssMatchHash = 0;
	int g_s4ssLocalSlot = 0;
	std::chrono::steady_clock::time_point g_s4ssNextSend{};

	void CloseS4ssSocket() noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		std::unique_ptr<wiiunet::RelayClient> relayToClose;
#endif
		{
			std::lock_guard lk(g_s4ssMtx);
			g_s4ssSock.Close();
#if defined(ENABLE_4GLORY_PLUGIN)
			relayToClose = std::move(g_s4ssRelay);
#endif
			g_s4ssRemotes.clear();
			g_s4ssMatchHash = 0;
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		if (relayToClose)
			relayToClose->close();
#endif
		std::lock_guard lk(g_mtx);
		g_s4ssRemoteHover = {};
	}

	void StartS4ssSocket(const BrawlOnlineCore::MatchHandover& ho, uint32_t matchHash) noexcept
	{
		CloseS4ssSocket();
		Online::PeerUdpSocket sock;
		const uint16_t bindPort = ho.localPort;
		if (!sock.OpenDualStack(bindPort) && (bindPort == 0u || !sock.OpenDualStack(0u)))
		{
			cemuLog_log(LogType::Force, "[Smash4S4SS] Failed to bind UDP port {} for Stage Striking sync", bindPort);
			return;
		}
		std::vector<Online::UdpEndpoint> remotes;
#if defined(ENABLE_4GLORY_PLUGIN)
		std::unique_ptr<wiiunet::RelayClient> s4ssRelay;
		std::vector<std::pair<int, Online::UdpEndpoint>> bridgeRemotes;
		if (TryOpenPreMatchRelayBridge(ho, sock.BoundPort(), sock.IsV6(), s4ssRelay, bridgeRemotes))
		{
			for (const auto& [rslot, ep] : bridgeRemotes)
				remotes.push_back(ep);
		}
#endif
		if (remotes.empty())
		{
			for (const auto& p : ho.players)
			{
				if (p.isLocal || p.isBot)
					continue;
				AppendPlayerEndpoints(p, sock.IsV6(), remotes);
			}
		}
		if (remotes.empty())
		{
#if defined(ENABLE_4GLORY_PLUGIN)
			if (s4ssRelay)
				s4ssRelay->close();
#endif
			return;
		}
		std::lock_guard lk(g_s4ssMtx);
		g_s4ssSock = std::move(sock);
#if defined(ENABLE_4GLORY_PLUGIN)
		g_s4ssRelay = std::move(s4ssRelay);
#endif
		g_s4ssRemotes = std::move(remotes);
		g_s4ssMatchHash = matchHash;
		g_s4ssLocalSlot = std::clamp(ho.localSlot, 0, 3);
		g_s4ssNextSend = std::chrono::steady_clock::now();
		cemuLog_log(LogType::Force, "[Smash4S4SS] Opened non-blocking UDP socket on port {} (slot={}, remotes={})",
			g_s4ssSock.BoundPort(), g_s4ssLocalSlot, g_s4ssRemotes.size());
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
		SssPageSyncCrdt pageSyncCopy{};
		{
			std::lock_guard lk(g_mtx);
			coordCopy = g_sssAnyonePicksCoord;
			pageSyncCopy = g_sssPageSyncCrdt;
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
		}
		pkt.pad = PackS4ssCursorPad(wirePage, pickedByForPad, wirePage <= 2u, pageOwnerForPad);

		std::lock_guard lk(g_s4ssMtx);
		if (!g_s4ssSock.IsOpen() || g_s4ssRemotes.empty())
			return;
		pkt.actorSlot = static_cast<uint8_t>(g_s4ssLocalSlot);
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
		for (int burst = 0; burst < 3; ++burst)
			g_s4ssSock.Broadcast(&pkt, sizeof(pkt), g_s4ssRemotes);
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

		const uint64_t nowMs = static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count());
		const bool anyonePicksMode = cur.anyonePicks || g_sssAnyonePicksActive.load(std::memory_order_acquire);

		std::array<AnyonePicksCoordinator::PickProposal, 4> hostBatchProposals{};
		bool anyHostProposalInBatch = false;
		bool guestSendAckBurst = false;

		for (int iter = 0; iter < 16; ++iter)
		{
			StageStrikePacket rx{};
			int n = -1;
			{
				std::lock_guard lk(g_s4ssMtx);
				n = g_s4ssSock.RecvFrom(&rx, sizeof(rx));
			}
			if (n != static_cast<int>(sizeof(rx)))
				break;
			if (std::memcmp(rx.magic, "S4SS", 4) != 0 || rx.version != 2 ||
			    rx.matchIdHash != matchHash || rx.gameNum != cur.game || rx.actionCount > 16)
				continue;

			uint8_t remotePage = 0xFFu;
			uint8_t padPickedBy = 0u;
			bool hasRemotePage = false;
			UnpackS4ssCursorPad(rx.pad, remotePage, padPickedBy, hasRemotePage);

			// Peer initiated Hold-Z disconnect while we are on Direct/Anyone-Picks StageSelectScene.
			if ((rx.flags & kS4ssFlagPeerLeave) != 0u && anyonePicksMode)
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

			const auto localActions = BrawlOnlineCore::StageSetupGetActions();
			if (rx.actionCount <= localActions.size())
				continue;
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
						const bool decidedOmega = ResolveRemoteS4ssActionIsOmega(
							static_cast<uint8_t>(afterSync.decidedStage & 0xFFu),
							afterSync.omegaStages,
							afterSync.freePickAllStages || afterSync.alternateStages,
							rx.isOmega != 0u);
						std::lock_guard lk(g_mtx);
						g_activeSetup.stageForm = decidedOmega ? 1u : 0u;
					}
#if defined(ENABLE_4GLORY_PLUGIN)
					if (IsForGloryMode() &&
					    ForGloryOnline::Extensions::IsRankedSssActive() &&
					    !ForGloryOnline::Extensions::IsRankedSss2v2TeamsActive())
					{
						(void)ForGloryOnline::Extensions::ApplyRemoteRankedSss1v1Action(
							rx.actionActors[i], rx.actionStages[i], actionIsOmega);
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
		if (guestSendAckBurst)
		{
			for (int k = 0; k < 3; ++k)
				SendS4ssPacket();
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
		{
			std::lock_guard lk(g_mtx);
			const bool isRematch = (g_pairedRematchState == PairedRematchState::ActiveOnCss);
			if (!g_charPickActive && !isRematch)
				return;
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
			pkt.hasKeyConfig = ps.hasKeyConfig ? 1u : 0u;
			const bool localIsGc = ResolveLocalIsGcForNetplay(
				IsForGloryMode(),
				static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)));
			pkt.reserved[1] = static_cast<uint8_t>(
				(g_charPickMyLocked ? 1u : 0u) |
				2u |
				(isRematch ? ForGloryOnline::Hygiene::kS4cpFlagRematchSession : 0u));
			const int localCssSlot = (g_inRoomSessionMode && mySlot >= 0 && mySlot < 8) ? mySlot : 0;
			const uint8_t localPortCol = g_charPickMyLocked
				? ps.portColor
				: SnapshotLiveLocalPortColor(localCssSlot, g_onCssLive);
			pkt.reserved[0] = ForGloryOnline::Hygiene::PackS4cpCtrlAndPortColor(
				localIsGc, localPortCol, pkt.reserved[1]);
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
		for (const auto& [rslot, ua] : g_s4cpRemotes)
		{
			g_s4cpSock.SendTo(&pkt, sizeof(pkt), ua);
			if (hasMiiPkt)
				g_s4cpSock.SendTo(&miiPkt, sizeof(miiPkt), ua);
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
			{
				std::lock_guard lk(g_mtx);
				disc.slot = static_cast<uint8_t>(std::clamp(g_charPickHandover.localSlot, 0, 7));
			}
			disc.fighterId = 0xFFu;
			disc.reserved[1] = static_cast<uint8_t>(
				2u | ForGloryOnline::Hygiene::kS4cpFlagRematchSession | ForGloryOnline::Hygiene::kS4cpFlagPeerDisconnect);
			std::lock_guard slk(g_s4cpMtx);
			if (g_s4cpSock.IsOpen() && !g_s4cpRemotes.empty())
			{
				for (int k = 0; k < 3; ++k)
				{
					for (const auto& [rslot, ua] : g_s4cpRemotes)
						g_s4cpSock.SendTo(&disc, sizeof(disc), ua);
				}
			}
		}
		if (sendPacket)
			SendS4ssPeerLeaveBurst();
		CloseS4ssSocket();
		CloseS4cpSocket();
		g_cssDisconnectHoldFrames.store(0, std::memory_order_release);
		for (auto& s : g_srcInput)
			s.holdZ.Reset(/*keepWaitRelease=*/sendPacket);
		{
			std::lock_guard lk(g_mtx);
			g_pairedRematchState = PairedRematchState::Idle;
			g_pairedRematchCount = 0u;
			g_pairedLastStageId = 0xFFu;
			g_pairedOpponentName.clear();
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
			g_sssPageSyncCrdt.Clear();
			g_charPickActive = false;
			g_charPickMyLocked = false;
			g_charPickPeerLocked = false;
			g_charPickPeerFighter = 0xFFu;
			g_charPickPeerCostume = 0u;
			g_charPickPeerPortColor = 0xFFu;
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

	void StartPairedRematchCss(const BrawlOnlineCore::MatchHandover& ho, const MatchSetup& prevSetup) noexcept
	{
		CloseS4cpSocket();
		Online::PeerUdpSocket sock;
#if defined(ENABLE_4GLORY_PLUGIN)
		std::unique_ptr<wiiunet::RelayClient> s4cpRelay;
#endif
		std::vector<std::pair<int, Online::UdpEndpoint>> remotes;
		if (sock.OpenDualStack(ho.localPort) || (ho.localPort != 0 && sock.OpenDualStack(0u)))
		{
#if defined(ENABLE_4GLORY_PLUGIN)
			TryOpenPreMatchRelayBridge(ho, sock.BoundPort(), sock.IsV6(), s4cpRelay, remotes);
#endif
			if (remotes.empty())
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
			}
			if (remotes.empty())
			{
#if defined(ENABLE_4GLORY_PLUGIN)
				if (s4cpRelay)
					s4cpRelay->close();
				s4cpRelay.reset();
#endif
				sock.Close();
			}
		}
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
		{
			std::lock_guard slk(g_s4cpMtx);
			g_s4cpSock = std::move(sock);
#if defined(ENABLE_4GLORY_PLUGIN)
			g_s4cpRelay = std::move(s4cpRelay);
#endif
			g_s4cpRemotes = std::move(remotes);
			g_s4cpNextSend = std::chrono::steady_clock::now();
			g_s4cpTeardown.Reset(static_cast<uint8_t>(std::clamp(ho.localSlot, 0, 7)), expectedPeerMask);
		}
		{
			std::lock_guard lk(g_mtx);
			g_activeSetup = prevSetup;
			g_pairedRematchState = PairedRematchState::ActiveOnCss;
			g_pairedOpponentName = peerName;
			g_pairedLastPeerRxAt = std::chrono::steady_clock::now();
			g_holdZTracker.Reset();
			if (ho.mode == BrawlOnlineCore::SearchMode::Direct)
			{
				g_directPeerConnected = true;
				g_directOpponentName = peerName;
			}
			g_charPickActive = true;
			g_charPickMyLocked = false;
			g_charPickPeerLocked = false;
			g_charPickWinnerSlot = -1;
			g_charPickPeerFighter = 0xFFu;
			g_charPickPeerCostume = 0u;
			g_charPickPeerPortColor = 0xFFu;
			g_charPickPeerHasKeyConfig = false;
			g_charPickPeerKeyConfig.fill(0);
			g_charPickPeerNametag.clear();
			ClearPlayerMiiState(g_charPickPeerMii);
			g_charPickPeerName = peerName;
			g_charPickHandover = ho;
			g_charPickSkipStageStrike = true;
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
		std::unique_ptr<wiiunet::RelayClient> s4cpRelay;
#endif
		std::vector<std::pair<int, Online::UdpEndpoint>> remotes;
		if (sock.OpenDualStack(ho.localPort) || (ho.localPort != 0 && sock.OpenDualStack(0u)))
		{
#if defined(ENABLE_4GLORY_PLUGIN)
			TryOpenPreMatchRelayBridge(ho, sock.BoundPort(), sock.IsV6(), s4cpRelay, remotes);
#endif
			if (remotes.empty())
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
			}
			if (remotes.empty())
			{
#if defined(ENABLE_4GLORY_PLUGIN)
				if (s4cpRelay)
					s4cpRelay->close();
				s4cpRelay.reset();
#endif
				sock.Close();
			}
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
		{
			std::lock_guard slk(g_s4cpMtx);
			g_s4cpSock = std::move(sock);
#if defined(ENABLE_4GLORY_PLUGIN)
			g_s4cpRelay = std::move(s4cpRelay);
#endif
			g_s4cpRemotes = std::move(remotes);
			g_s4cpNextSend = std::chrono::steady_clock::now();
			g_s4cpTeardown.Reset(static_cast<uint8_t>(std::clamp(ho.localSlot, 0, 7)), expectedPeerMask);
		}
		{
			std::lock_guard lk(g_mtx);
			g_activeSetup = setup;
			g_charPickActive = true;
			g_charPickMyLocked = preLockLocal;
			g_charPickPeerLocked = false;
			g_charPickWinnerSlot = winnerSlot;
			g_charPickPeerFighter = 0xFFu;
			g_charPickPeerCostume = 0u;
			g_charPickPeerPortColor = 0xFFu;
			g_charPickPeerHasKeyConfig = false;
			g_charPickPeerKeyConfig.fill(0);
			g_charPickPeerNametag.clear();
			ClearPlayerMiiState(g_charPickPeerMii);
			g_charPickPeerName = peerName;
			g_rankedOpponentName = peerName;
			g_charPickDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
			g_charPickHandover = ho;
			g_charPickSkipStageStrike = skipStageStrike;
			g_onlineCssLock = preLockLocal;
			g_onlineCssTransientError.clear();
			g_cssMsbtRefreshPending = true;
		}
		TransitionPhase(MatchLifecyclePhase::CharPick);
		SendS4cpPacket();
		UpdateOnlineCssMsbtOverrides();
		cemuLog_log(LogType::Force, "[Smash4S4CP] Entered State::RankedCharPick (localSlot={}, localPort={}, winnerSlot={}, preLock={}, peer='{}')",
			ho.localSlot, ho.localPort, winnerSlot, preLockLocal ? 1 : 0, peerName);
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
			const uint8_t gcMask = g_gcSlotMask.load(std::memory_order_acquire);
			if (auto err = ConfigureGameplayNetForActiveEngine(ho, gcMask))
			{
				cemuLog_log(LogType::Force, "[Smash4Online] Match handover netplay configure failed: {}", *err);
				BrawlOnlineCore::NotifyMatchSessionEnded();
				TransitionPhase(MatchLifecyclePhase::CssInteractive);
			}
			else
			{
				cemuLog_log(LogType::Force, "[Smash4Online] Matchmaking/Room handover ready (matchId={}, localSlot={}, localPort={}, players={}) - launching match",
					ho.matchId, ho.localSlot, ho.localPort, ho.players.size());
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
		std::chrono::steady_clock::time_point deadline{};
		std::chrono::steady_clock::time_point lastPeerRx{};
		std::string peerNameCopy;
		{
			std::lock_guard lk(g_mtx);
			isRematch = (g_pairedRematchState == PairedRematchState::ActiveOnCss);
			active = g_charPickActive || isRematch;
			deadline = g_charPickDeadline;
			lastPeerRx = g_pairedLastPeerRxAt;
			peerNameCopy = !g_pairedOpponentName.empty() ? g_pairedOpponentName : g_charPickPeerName;
		}
		if (!active)
			return;

		const auto now = std::chrono::steady_clock::now();
		{
			std::lock_guard slk(g_s4cpMtx);
			if (now >= g_s4cpNextSend)
				shouldSend = true;
		}
		if (shouldSend)
			SendS4cpPacket();

		bool peerChanged = false;
		bool peerDisconnectedRematch = false;
		{
			std::lock_guard slk(g_s4cpMtx);
			if (g_s4cpSock.IsOpen())
			{
				for (int iter = 0; iter < 16; ++iter)
				{
					uint8_t rxRaw[160]{};
					const int n = g_s4cpSock.RecvFrom(rxRaw, sizeof(rxRaw));
					if (n <= 0)
						break;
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
									g_charPickPeerMii.hasMii = true;
									g_charPickPeerMii.miiClass = rec.mii_class;
									g_charPickPeerMii.miiVoice = rec.voice;
									g_charPickPeerMii.miiHatId = rec.hat_id;
									g_charPickPeerMii.miiOutfitId = rec.outfit_id;
									g_charPickPeerMii.miiFavColor = rec.fav_color;
									g_charPickPeerMii.miiCustomSize = rec.has_custom_size();
									g_charPickPeerMii.miiStoreData = rec.ffl_store_data;
									for (size_t i = 0u; i < 4u; ++i)
										g_charPickPeerMii.customSpecials[i] = (mrx.specials[i] <= 2u) ? mrx.specials[i] : 0u;
								}
							}
						}
						continue;
					}
#endif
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
						g_pairedLastPeerRxAt = now;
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
						bool peerHasKc = false;
						std::array<uint8_t, 60> peerKc{};
						std::string peerCustomTag;
						ForGloryOnline::Hygiene::UnpackS4cpNameTagAndKeyConfig(
							rx.hasKeyConfig, rx.keyConfig, rx.nametag,
							peerHasKc, peerKc, peerCustomTag);
#if defined(ENABLE_4GLORY_PLUGIN)
						peerCustomTag = smash4_online::filter_synced_custom_nametag(peerCustomTag);
#endif
						if (!g_charPickPeerLocked || g_charPickPeerFighter != rx.fighterId ||
						    g_charPickPeerCostume != rx.costumeId ||
						    g_charPickPeerPortColor != peerPortCol ||
						    g_charPickPeerHasKeyConfig != peerHasKc ||
						    g_charPickPeerKeyConfig != peerKc ||
						    g_charPickPeerNametag != peerCustomTag)
						{
							g_charPickPeerLocked = true;
							g_charPickPeerFighter = rx.fighterId;
							g_charPickPeerCostume = rx.costumeId;
							g_charPickPeerPortColor = peerPortCol;
							g_charPickPeerHasKeyConfig = peerHasKc;
							g_charPickPeerKeyConfig = peerKc;
							g_charPickPeerNametag = peerCustomTag;
							if (g_charPickPeerName.empty() && !peerCustomTag.empty())
								g_charPickPeerName = peerCustomTag;
							peerChanged = true;
							cemuLog_log(LogType::Force, "[Smash4S4CP] Peer slot={} LOCKED fighter={} costume={} portCol={} kc={} tag='{}'",
								rx.slot, rx.fighterId, rx.costumeId,
								(g_charPickPeerPortColor != 0xFFu) ? static_cast<int>(g_charPickPeerPortColor) : -1,
								peerHasKc ? 1 : 0, peerCustomTag);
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
						const bool wasLocked = g_charPickPeerLocked;
						if (wasLocked || g_charPickPeerFighter != rx.fighterId || g_charPickPeerCostume != rx.costumeId)
						{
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
			const std::string opp = peerNameCopy.empty() ? "Opponent" : peerNameCopy;
			DisconnectPairedRematch(false, opp + " disconnected");
			return;
		}
		if (isRematch && lastPeerRx.time_since_epoch().count() > 0 &&
		    (now - lastPeerRx) >= std::chrono::seconds(15))
		{
			const std::string opp = peerNameCopy.empty() ? "Opponent" : peerNameCopy;
			DisconnectPairedRematch(false, opp + " timed out");
			return;
		}
		if (peerChanged)
		{
			std::lock_guard lk(g_mtx);
			g_cssMsbtRefreshPending = true;
		}

		bool autoLock = false;
		bool needAutoLockSnap = false;
		int autoLockCssSlot = 0;
		if (!isRematch)
		{
			std::lock_guard lk(g_mtx);
			if (!g_charPickMyLocked && now >= deadline)
			{
				const int mySlot = std::clamp(g_charPickHandover.localSlot, 0, 7);
				autoLockCssSlot = (g_inRoomSessionMode && mySlot >= 0 && mySlot < 8) ? mySlot : 0;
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
				autoAllowCustomSize = g_activeSetup.allowCustomMiiSize;
				autoRemMiiSlot = g_rememberedMiiSlot;
				autoMiiScratch.fighterId = (g_localCoinPlaced && g_localLiveFighterId != 0xFFu)
					? g_localLiveFighterId
					: ((g_rememberedFighterId != 0xFFu) ? g_rememberedFighterId : 4u);
			}
			PopulateLocalPlayerMiiForSlot(static_cast<uint32_t>(std::max(autoLockCssSlot, 0)),
			                              autoAllowCustomSize, autoRemMiiSlot, autoMiiScratch);
		}
		bool bothLockedNow = false;
		bool peerTimedOut = false;
		bool wasRankedCharPick = false;
		const auto peerDeadline = deadline + std::chrono::seconds(8);
		{
			std::lock_guard lk(g_mtx);
			wasRankedCharPick = (g_charPickHandover.mode == BrawlOnlineCore::SearchMode::Ranked);
			if (!isRematch && !g_charPickMyLocked && now >= deadline)
			{
				const int mySlot = std::clamp(g_charPickHandover.localSlot, 0, 7);
				const int localCssSlot = (g_inRoomSessionMode && mySlot >= 0 && mySlot < 8) ? mySlot : 0;
				const uint8_t snappedPortCol = SnapshotLiveLocalPortColor(localCssSlot, g_onCssLive);
				g_charPickMyLocked = true;
				g_onlineCssLock = true;
				auto& dst = g_activeSetup.players[mySlot];
				dst.fighterId = (g_localCoinPlaced && g_localLiveFighterId != 0xFFu)
					? g_localLiveFighterId
					: ((g_rememberedFighterId != 0xFFu) ? g_rememberedFighterId : 4u);
				dst.costumeId = g_localCoinPlaced ? g_localLiveCostumeId : g_rememberedCostumeId;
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
				}
				autoLock = true;
			}
			if (!isRematch && g_charPickMyLocked && !g_charPickPeerLocked && now >= peerDeadline)
			{
				peerTimedOut = true;
				g_charPickActive = false;
				g_charPickMyLocked = false;
				g_charPickPeerLocked = false;
				g_charPickPeerHasKeyConfig = false;
				g_charPickPeerKeyConfig.fill(0);
				g_charPickPeerNametag.clear();
				ClearPlayerMiiState(g_charPickPeerMii);
				g_onlineCssLock = false;
				g_hasActiveHandover = false;
				g_activeHandover = {};
				SetTransientCssErrorLocked("Opponent timed out during character select", 5);
			}
			else if (g_charPickMyLocked && g_charPickPeerLocked)
			{
				bothLockedNow = true;
			}
		}
		if (autoLock)
			SendS4cpPacket();
		if (peerTimedOut)
		{
			CloseS4cpSocket();
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				if (wasRankedCharPick)
					BrawlOnlineCore::RankedOnPeerGone(true);
				BrawlOnlineCore::NotifyMatchSessionEnded();
			}
			TransitionPhase(MatchLifecyclePhase::CssInteractive);
			cemuLog_log(LogType::Force, "[Smash4S4CP] Peer lock timed out - aborting character pick to CSS");
			return;
		}
		if (bothLockedNow)
		{
			// When peer locked a Mii Fighter (1..3), wait up to kS4cpPeerMiiGraceMs (450ms)
			// for the companion S4MP packet with matching mii_class before advancing to launch.
			const uint64_t nowMs = SteadyNowMs();
			{
				uint8_t peerFid = 0xFFu;
				bool peerHasMii = false;
				uint8_t peerMiiClass = 0u;
				{
					std::lock_guard lk(g_mtx);
					peerFid = g_charPickPeerFighter;
					peerHasMii = g_charPickPeerMii.hasMii;
					peerMiiClass = g_charPickPeerMii.miiClass;
				}
				bool waitPeerMii = false;
				{
					std::lock_guard slk(g_s4cpMtx);
					if (peerFid >= 1u && peerFid <= 3u &&
					    !(peerHasMii && peerMiiClass == static_cast<uint8_t>(peerFid - 1u)))
					{
						if (g_s4cpPeerMiiSync.waitStartMs == 0u)
							g_s4cpPeerMiiSync.waitStartMs = nowMs;
						const uint64_t waitedMs = (nowMs >= g_s4cpPeerMiiSync.waitStartMs)
							? (nowMs - g_s4cpPeerMiiSync.waitStartMs)
							: 0u;
						waitPeerMii = ShouldWaitForS4cpPeerMii(
							true, peerFid, peerHasMii, peerMiiClass, waitedMs);
					}
					else
					{
						g_s4cpPeerMiiSync.waitStartMs = 0u;
					}
				}
				if (waitPeerMii)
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
#if defined(ENABLE_4GLORY_PLUGIN)
			if (isRematch && IsForGloryMode())
			{
				const auto official = ForGloryOnline::CoreBackend::GetOfficialModeRuleset(
					ForGloryOnline::CoreBackend::ResolveActiveOfficialGameSlug(),
					smash4_online::OfficialPlayMode::kUnranked1v1);
				fallbackOfficialOmegaStages = official.ruleset.omega_stages;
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
				const int mySlot = std::clamp(ho.localSlot, 0, 7);
				const int localCssSlot = (g_inRoomSessionMode && mySlot >= 0 && mySlot < 8) ? mySlot : 0;
				const uint8_t localPortCol = g_charPickMyLocked
					? g_activeSetup.players[mySlot].portColor
					: SnapshotLiveLocalPortColor(localCssSlot, g_onCssLive);
				g_activeSetup.players[mySlot].portColor = localPortCol;
				for (const auto& p : ho.players)
				{
					if (!p.isLocal && p.slot >= 0 && p.slot < 8 && g_charPickPeerFighter != 0xFFu)
					{
						auto& pdst = g_activeSetup.players[p.slot];
						pdst.fighterId = g_charPickPeerFighter;
						pdst.costumeId = g_charPickPeerCostume;
						pdst.portColor = g_charPickPeerPortColor;
						pdst.hasKeyConfig = g_charPickPeerHasKeyConfig;
						pdst.keyConfig = g_charPickPeerHasKeyConfig
							? g_charPickPeerKeyConfig
							: std::array<uint8_t, 60>{};
						pdst.nametag = g_charPickPeerNametag;
						if (IsMiiUiFighter(pdst.fighterId) && g_charPickPeerMii.hasMii &&
						    g_charPickPeerMii.miiClass == static_cast<uint8_t>(pdst.fighterId - 1u))
						{
							pdst.hasMii = true;
							pdst.miiClass = g_charPickPeerMii.miiClass;
							pdst.miiVoice = g_charPickPeerMii.miiVoice;
							pdst.miiHatId = g_charPickPeerMii.miiHatId;
							pdst.miiOutfitId = g_charPickPeerMii.miiOutfitId;
							pdst.miiFavColor = g_charPickPeerMii.miiFavColor;
							pdst.miiCustomSize = g_charPickPeerMii.miiCustomSize;
							pdst.miiStoreData = g_charPickPeerMii.miiStoreData;
							pdst.customSpecials = g_charPickPeerMii.customSpecials;
						}
						else
						{
							ClearPlayerMiiState(pdst);
						}
						break;
					}
				}
				if (isRematch)
				{
					++g_pairedRematchCount;
					uint8_t nextStage = 1u;
					uint64_t nextSeed = 0u;
					const uint64_t baseSeed = Fnv1a64(ho.matchId);
					ComputeRematchStageAndSeed(baseSeed, g_pairedRematchCount, ho.stages,
					                           g_pairedLastStageId, nextStage, nextSeed);
					g_activeSetup.stageId = nextStage;
					const auto& omegaPool = ho.hasOfficialOmegaStages
						? ho.omegaStages
						: fallbackOfficialOmegaStages;
					g_activeSetup.stageForm = ResolveRematchStageForm(nextStage, omegaPool);
					g_activeSetup.matchSeed = nextSeed;
					g_pairedLastStageId = nextStage;
				}
				ResolveRandomFighters(g_activeSetup, isRematch
					? (ho.matchId + "#r" + std::to_string(g_pairedRematchCount))
					: ho.matchId);
				ResolveColorClashes(g_activeSetup, g_activeSetup.teamBattle);
				uint8_t rematchGcMask = g_gcSlotMask.load(std::memory_order_acquire);
				CanonicalizeHumanPadSlotsForMatch(g_activeSetup, IsForGloryMode(), rematchGcMask);
				g_gcSlotMask.store(rematchGcMask, std::memory_order_release);
				setup = g_activeSetup;
				skipStrike = g_charPickSkipStageStrike;
				g_pairedRematchState = PairedRematchState::Idle;
				g_holdZTracker.Reset();
				g_charPickActive = false;
				g_charPickMyLocked = false;
				g_charPickPeerLocked = false;
				g_charPickPeerHasKeyConfig = false;
				g_charPickPeerKeyConfig.fill(0);
				g_charPickPeerNametag.clear();
				ClearPlayerMiiState(g_charPickPeerMii);
				g_onlineCssLock = false;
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
				const uint8_t gcMask = g_gcSlotMask.load(std::memory_order_acquire);
				if (auto err = ConfigureGameplayNetForActiveEngine(ho, gcMask))
				{
					cemuLog_log(LogType::Force, "[Smash4S4CP] Post-char-pick netplay configure failed: {}", *err);
					BrawlOnlineCore::NotifyMatchSessionEnded();
					TransitionPhase(MatchLifecyclePhase::CssInteractive);
				}
				else
				{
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
		const bool localIsGc = ResolveLocalIsGcForNetplay(
			IsForGloryMode(),
			static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)));
		if (ho.localSlot >= 0 && ho.localSlot < 8 && localIsGc)
			gcSlotMaskOut |= static_cast<uint8_t>(1u << ho.localSlot);

		const bool hasRelayConfig = (!ho.relayHost.empty() && ho.relayPort != 0u);
		if ((ho.localPort == 0 && !hasRelayConfig) || ho.players.size() < 2)
		{
			ResolveRandomFighters(setup, ho.matchId);
			CanonicalizeHumanPadSlotsForMatch(setup, IsForGloryMode(), gcSlotMaskOut);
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
			ResolveRandomFighters(setup, ho.matchId);
			CanonicalizeHumanPadSlotsForMatch(setup, IsForGloryMode(), gcSlotMaskOut);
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
		localPkt.fighterId = setup.players[localPkt.slot].fighterId;
		localPkt.costumeId = setup.players[localPkt.slot].costumeId;
		localPkt.hasKeyConfig = setup.players[localPkt.slot].hasKeyConfig ? 1u : 0u;
		bool onCssLive = false;
		bool inRoomMode = false;
		{
			std::lock_guard lk(g_mtx);
			onCssLive = g_onCssLive;
			inRoomMode = g_inRoomSessionMode;
		}
		const int localCssSlot = (inRoomMode && ho.localSlot >= 0 && ho.localSlot < 8) ? ho.localSlot : 0;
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
				const uint32_t localCssSlot = (g_inRoomSessionMode && ho.localSlot >= 0 && ho.localSlot < 8)
					? static_cast<uint32_t>(ho.localSlot)
					: 0u;
				const uint8_t rawIdx = ReadU8(kVaCssSelectionBlock + localCssSlot * kCssSlotStride + 0x18u + 0x00u);
#if defined(ENABLE_4GLORY_PLUGIN)
				localHandicapIdx = smash4_online::guest_layout::clamp_handicap_idx(rawIdx, maxHandicapPct);
#else
				const uint8_t maxIdx = static_cast<uint8_t>(std::min<uint16_t>(maxHandicapPct / 10u, 8u));
				localHandicapIdx = (rawIdx > maxIdx) ? maxIdx : rawIdx;
#endif
			}
			setup.players[localPkt.slot].handicapIdx = localHandicapIdx;
		}
		localPkt.reserved[0] = PreMatchPacket::PackCtrlAndHandicap(localIsGc, localHandicapIdx);
		localPkt.reserved[1] |= 0x10u; // bit4=hasHandicapSync
		bool inRoomForCharPick = false;
		{
			std::lock_guard lk(g_mtx);
			inRoomForCharPick = g_inRoomSessionMode;
		}
		if (inRoomForCharPick && ho.players.size() == 2u)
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
		PreMatchRoomRulesPacket localRoomRulesPkt{};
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
			pkt.itemFrequency = rrCopy.itemFrequency;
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
			pkt.starterCount = static_cast<uint8_t>(std::min<size_t>(rrCopy.starters.size(), 16u));
			for (uint8_t i = 0u; i < pkt.starterCount; ++i)
				pkt.starters[i] = static_cast<uint8_t>(rrCopy.starters[i] & 0xFFu);
			pkt.cpCount = static_cast<uint8_t>(std::min<size_t>(rrCopy.counterpicks.size(), 16u));
			for (uint8_t i = 0u; i < pkt.cpCount; ++i)
				pkt.counterpicks[i] = static_cast<uint8_t>(rrCopy.counterpicks[i] & 0xFFu);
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
			localRoomRulesPkt = pkt;
			hasLocalRoomRulesPkt = true;
			localPkt.reserved[1] |= 0x08u;
		};
		refreshLocalRoomRulesPkt();

		bool hasLocalMiiPkt = false;
		PreMatchMiiPacket localMiiPkt{};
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

		Online::PeerUdpSocket sock;
		if (!sock.OpenDualStack(ho.localPort) && (ho.localPort == 0u || !sock.OpenDualStack(0u)))
		{
			cemuLog_log(LogType::Force, "[Smash4S4MS] Failed to open local UDP socket (port={}) - aborting match launch", ho.localPort);
			return PreMatchOutcome::Mismatch;
		}
		const uint16_t boundPort = sock.BoundPort();
		std::vector<std::pair<int, Online::UdpEndpoint>> remotes;
#if defined(ENABLE_4GLORY_PLUGIN)
		std::unique_ptr<wiiunet::RelayClient> preRelay;
		TryOpenPreMatchRelayBridge(ho, boundPort, sock.IsV6(), preRelay, remotes);
#endif
		if (remotes.empty())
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
		}

		std::array<bool, 8> received{};
		std::array<bool, 8> expectMii{};
		std::array<bool, 8> receivedMii{};
		std::array<bool, 8> peerNeedRoomCharPick{};
		std::array<bool, 8> peerRoomCharPickCapable{};
		bool expectRoomRules = false;
		bool receivedRoomRules = (localPkt.slot == 0u);
		received[localPkt.slot] = true;
		receivedMii[localPkt.slot] = true;
		peerNeedRoomCharPick[localPkt.slot] = localNeedsRoomCharPick;
		peerRoomCharPickCapable[localPkt.slot] = (inRoomForCharPick && ho.players.size() == 2u);
		bool allPicksComplete = false;
		bool allBasePicksSeen = false;
		auto miiGraceDeadline = std::chrono::steady_clock::time_point::max();
		cemuLog_log(LogType::Force, "[Smash4S4MS] Starting pick exchange on UDP {} (localSlot={}, fighter={}, costume={}, kc={}, ctrl={}, mii={}, rmRules={}, display='{}', tag='{}', remotes={})",
			boundPort, localPkt.slot, localPkt.fighterId, localPkt.costumeId, localPkt.hasKeyConfig,
			localPkt.reserved[0], hasLocalMiiPkt ? 1 : 0, hasLocalRoomRulesPkt ? 1 : 0,
			setup.players[localPkt.slot].displayName, localPkt.nametag, remotes.size());
		// Cold-boot modded peers (e.g. 4xM BaseSnapshot) can take >6s before reaching S4MS;
		// allow 12s across all player counts so slow first boots never falsely time out.
		constexpr int s4msTimeoutMs = 12000;
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(s4msTimeoutMs);
		auto nextSend = std::chrono::steady_clock::now();

		while (std::chrono::steady_clock::now() < deadline)
		{
			const auto now = std::chrono::steady_clock::now();
			if (now >= nextSend)
			{
				refreshLocalRoomRulesPkt();
				for (const auto& [rslot, ra] : remotes)
				{
					sock.SendTo(&localPkt, sizeof(localPkt), ra);
					if (hasLocalMiiPkt)
						sock.SendTo(&localMiiPkt, sizeof(localMiiPkt), ra);
					if (hasLocalRoomRulesPkt)
						sock.SendTo(&localRoomRulesPkt, sizeof(localRoomRulesPkt), ra);
				}
				nextSend = now + std::chrono::milliseconds(50);
			}

			bool allGotBase = true;
			bool allGotMii = true;
			for (const auto& [rslot, ra] : remotes)
			{
				if (rslot >= 0 && rslot < 8)
				{
					if (!received[rslot])
					{
						allGotBase = false;
						allGotMii = false;
						break;
					}
					if (expectMii[rslot] && !receivedMii[rslot])
						allGotMii = false;
				}
			}
			const bool gotRoomRulesOk = (!expectRoomRules || receivedRoomRules);
			if (allGotBase && !allBasePicksSeen)
			{
				allBasePicksSeen = true;
				miiGraceDeadline = now + std::chrono::milliseconds(450);
			}
			if (allGotBase && ((allGotMii && gotRoomRulesOk) || now >= miiGraceDeadline))
			{
				allPicksComplete = true;
				refreshLocalRoomRulesPkt();
				// Send 3 final courtesy packets so the peer never times out waiting on ours.
				for (int k = 0; k < 3; ++k)
					for (const auto& [rslot, ra] : remotes)
					{
						sock.SendTo(&localPkt, sizeof(localPkt), ra);
						if (hasLocalMiiPkt)
							sock.SendTo(&localMiiPkt, sizeof(localMiiPkt), ra);
						if (hasLocalRoomRulesPkt)
							sock.SendTo(&localRoomRulesPkt, sizeof(localRoomRulesPkt), ra);
					}
				cemuLog_log(LogType::Force, "[Smash4S4MS] Pick exchange COMPLETE (P1 f={}/c={} t={}, P2 f={}/c={} t={}, P3 f={}/c={} t={}, P4 f={}/c={} t={}, teams={}, gcMask=0x{:x})",
					setup.players[0].fighterId, setup.players[0].costumeId, setup.players[0].teamId,
					setup.players[1].fighterId, setup.players[1].costumeId, setup.players[1].teamId,
					setup.players[2].fighterId, setup.players[2].costumeId, setup.players[2].teamId,
					setup.players[3].fighterId, setup.players[3].costumeId, setup.players[3].teamId,
					setup.teamBattle ? 1 : 0, gcSlotMaskOut);
				break;
			}

			uint8_t rxRaw[256]{};
			const int n = sock.RecvFrom(rxRaw, sizeof(rxRaw));
			if (n == static_cast<int>(sizeof(PreMatchPacket)) &&
			    std::memcmp(rxRaw, "S4MS", 4) == 0 && rxRaw[4] == 1 && rxRaw[5] < 8 && (rxRaw[11] & 2u) == 0u)
			{
				PreMatchPacket rx{};
				std::memcpy(&rx, rxRaw, sizeof(rx));
				if (!received[rx.slot])
				{
					received[rx.slot] = true;
					auto& dst = setup.players[rx.slot];
					dst.active = true;
					if (rx.fighterId != 0xFF)
						dst.fighterId = rx.fighterId;
					dst.costumeId = rx.costumeId;
					const uint8_t rxCtrl = PreMatchPacket::UnpackCtrlType(rx.reserved[0]);
					if (rxCtrl == 1u && rx.slot < 8)
						gcSlotMaskOut |= static_cast<uint8_t>(1u << rx.slot);
					dst.handicapIdx = PreMatchPacket::UnpackHandicapIdx(rx.reserved[0]);
					dst.portColor = ForGloryOnline::Hygiene::UnpackS4msPortColor(rx.stageVote, rx.reserved[1]);
					if ((rx.reserved[1] & 0x04u) != 0u || (dst.fighterId >= 1u && dst.fighterId <= 3u))
						expectMii[rx.slot] = true;
					if (rx.slot == 0u && localPkt.slot != 0u && (rx.reserved[1] & 0x08u) != 0u)
						expectRoomRules = true;
					peerNeedRoomCharPick[rx.slot] = (rx.reserved[1] & 0x20u) != 0u;
					peerRoomCharPickCapable[rx.slot] = (rx.reserved[1] & 0x40u) != 0u;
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
				const uint32_t rxCrc =
					(static_cast<uint32_t>(rxRaw[128]) << 24u) |
					(static_cast<uint32_t>(rxRaw[129]) << 16u) |
					(static_cast<uint32_t>(rxRaw[130]) << 8u) |
					static_cast<uint32_t>(rxRaw[131]);
				if (rxCrc == Crc32Bytes(rxRaw, 128u))
				{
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
						cemuLog_log(LogType::Force, "[Smash4S4MP] Received peer Mii slot={} class={} hat={} outfit={} fav={} size={}x{}",
							mrx.slot, rec.mii_class, rec.hat_id, rec.outfit_id, rec.fav_color, rec.height(), rec.weight());
					}
				}
			}
#endif
			else if (n == static_cast<int>(sizeof(PreMatchRoomRulesPacket)) &&
			         std::memcmp(rxRaw, "S4RM", 4) == 0 && rxRaw[4] == 1 && rxRaw[5] == 0u && localPkt.slot != 0u)
			{
				PreMatchRoomRulesPacket rrx{};
				std::memcpy(&rrx, rxRaw, sizeof(rrx));
				const uint32_t rxCrc =
					(static_cast<uint32_t>(rxRaw[60]) << 24u) |
					(static_cast<uint32_t>(rxRaw[61]) << 16u) |
					(static_cast<uint32_t>(rxRaw[62]) << 8u) |
					static_cast<uint32_t>(rxRaw[63]);
				if (rxCrc == Crc32Bytes(rxRaw, 60u))
				{
					receivedRoomRules = true;
					RoomRulesConfig syncedGuestRules{};
					{
						std::lock_guard lk(g_mtx);
						g_roomRules.stocks = std::clamp<uint8_t>(rrx.stocks, 1u, 99u);
						g_roomRules.timeMinutes = std::min<uint8_t>(rrx.timeMinutes, 99u);
						g_roomRules.damageRatio = std::clamp<uint8_t>(rrx.damageRatio, 5u, 20u);
						g_roomRules.style = std::min<uint8_t>(rrx.style, 2u);
						g_roomRules.itemFrequency = std::min<uint8_t>(rrx.itemFrequency, 4u);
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
						const uint8_t sc = std::min<uint8_t>(rrx.starterCount, 16u);
						if (sc > 0u)
						{
							g_roomRules.starters.assign(rrx.starters, rrx.starters + sc);
						}
						const uint8_t cc = std::min<uint8_t>(rrx.cpCount, 16u);
						g_roomRules.counterpicks.assign(rrx.counterpicks, rrx.counterpicks + cc);
						const uint8_t stc = std::min<uint8_t>(rrx.strikeCount, 8u);
						g_roomRules.strikes.assign(rrx.strikes, rrx.strikes + stc);
						syncedGuestRules = g_roomRules;
					}
					// Mirror authoritative S4RM stageChoice/pool/bestOf back into local CoreBackend snapshot so
					// subsequent guest RoomSnapshot polls never overwrite stageChoice or bestOf back to defaults.
					if (BrawlOnlineCore::IsAvailable() && g_coreInited)
					{
						BrawlOnlineCore::RoomSetStages(syncedGuestRules.starters, syncedGuestRules.counterpicks,
							StageChoiceToWire(syncedGuestRules.stageChoice));
						BrawlOnlineCore::RoomSetFormat(StageChoiceToWire(syncedGuestRules.stageChoice),
							syncedGuestRules.strikes, syncedGuestRules.bans, syncedGuestRules.dsr,
							syncedGuestRules.alternateStages);
						BrawlOnlineCore::RoomSetBestOf(syncedGuestRules.bestOf == 1u ? 0u : syncedGuestRules.bestOf);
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
					setup.stockCount = std::clamp<uint8_t>(rrx.stocks, 1u, 99u);
					setup.timeMinutes = std::min<uint8_t>(rrx.timeMinutes, 99u);
					setup.teamAttack = (rrx.flags & 0x01u) != 0u;
					setup.pauseEnabled = (rrx.flags & 0x02u) != 0u;
					setup.allowCustomMiiSize = GetActiveOnlineCustomMiiSize();
					setup.saltyRunback = false;
					if (rrx.starterCount > 0u)
					{
						const uint8_t sc = std::min<uint8_t>(rrx.starterCount, 16u);
						std::vector<uint16_t> roomStarters(rrx.starters, rrx.starters + sc);
						setup.stageId = SelectDeterministicStarterStage(roomStarters, setup.matchSeed);
					}
					else if (hostRoomSeq != 0u)
					{
						setup.stageId = SelectDeterministicStarterStage(ho.starters, setup.matchSeed);
					}
					const EffectiveHandicapPolicy appliedHc = GetActiveOnlineHandicapPolicy();
					cemuLog_log(LogType::Force, "[Smash4S4RM] Applied Host room rules (stocks={}, mins={}, pause={}, hc={}:{}, stageChoice={}, bestOf={}, starters={}, cp={}, seq={})",
						setup.stockCount, setup.timeMinutes, setup.pauseEnabled ? 1 : 0,
						static_cast<unsigned>(appliedHc.handicapMode), static_cast<unsigned>(appliedHc.maxHandicapPct),
						static_cast<unsigned>(rrx.stageChoice), static_cast<unsigned>(rrx.bestOf),
						static_cast<unsigned>(rrx.starterCount), static_cast<unsigned>(rrx.cpCount),
						static_cast<unsigned>(hostRoomSeq));
				}
			}
			else
			{
				sock.WaitReadable(20);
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
		ResolveRandomFighters(setup, ho.matchId);
		CanonicalizeHumanPadSlotsForMatch(setup, IsForGloryMode(), gcSlotMaskOut);
		ResolveColorClashes(setup, enforceTeamColors);
		ClampMatchSetupHandicapIndices(setup, GetActiveOnlineHandicapPolicy());
		g_gcSlotMask.store(gcSlotMaskOut, std::memory_order_release);

		// S4SK 16-byte setup-key pre-Frame-0 confirmation barrier (closes the socket BEFORE GekkoNet binds localPort).
		struct alignas(8) SetupKeyPacket
		{
			char magic[4];    // "S4SK"
			uint8_t version;  // 1
			uint8_t slot;     // 0..7
			uint8_t reserved[2];
			uint64_t setupKey;
		};
		static_assert(sizeof(SetupKeyPacket) == 16);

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
		bool mismatch = !allPicksComplete;
		const int skTimeoutMs = (ho.players.size() > 4u) ? 6000 : 3500;
		const auto skDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(skTimeoutMs);
		auto nextSkSend = std::chrono::steady_clock::now();

		while (std::chrono::steady_clock::now() < skDeadline && !mismatch)
		{
			const auto now = std::chrono::steady_clock::now();
			localSk.reserved[0] = localAckMask;
			if (now >= nextSkSend)
			{
				for (const auto& [rslot, ra] : remotes)
					sock.SendTo(&localSk, sizeof(localSk), ra);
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
				skAckDrainDeadline = now + std::chrono::milliseconds(200);
				for (const auto& [rslot, ra] : remotes)
					sock.SendTo(&localSk, sizeof(localSk), ra);
			}
			if (allSk && (allAckedUs || now >= skAckDrainDeadline))
			{
				allSkComplete = true;
				for (int k = 0; k < 3; ++k)
					for (const auto& [rslot, ra] : remotes)
						sock.SendTo(&localSk, sizeof(localSk), ra);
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

			uint8_t rxBuf[256]{};
			const int n = sock.RecvFrom(rxBuf, sizeof(rxBuf));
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
				// Peer is still awaiting our S4MS pick packet (e.g. packet loss or late relay ACK): echo immediately!
				for (const auto& [rslot, ra] : remotes)
				{
					sock.SendTo(&localPkt, sizeof(localPkt), ra);
					if (hasLocalMiiPkt)
						sock.SendTo(&localMiiPkt, sizeof(localMiiPkt), ra);
				}
			}
			else
			{
				sock.WaitReadable(20);
			}
		}

		if (!remotes.empty() && (!allPicksComplete || !allSkComplete || mismatch))
		{
			cemuLog_log(LogType::Force, "[Smash4S4MS] Pre-match sync FAILED (allPicks={}, allSk={}, mismatch={}) - aborting match launch",
				allPicksComplete ? 1 : 0, allSkComplete ? 1 : 0, mismatch ? 1 : 0);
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
			uint32_t peerRtt = 0;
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
				sum.seq = static_cast<uint32_t>(sumDrain.LocalAckMask());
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
						sumDrain.OnPeerTerminal(rx.slot, static_cast<uint8_t>(rx.seq & 0xFFu));
						if (sumDrain.AllPeersReceived() && !sumDrain.armed)
						{
							sumDrain.Arm(nowMs, 200ull);
							sum.seq = static_cast<uint32_t>(sumDrain.LocalAckMask());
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
			const uint32_t threshMs = g_pingCheckThresholdMs.load(std::memory_order_acquire);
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
			cemuLog_log(LogType::Force, "[Smash4S4PG] Ranked ping check: my={}ms peer={}ms agreed={}ms threshold={}ms (samples={})",
				myRtt, peerRtt, agreedRtt, threshMs, rtts.size());
			if (agreedRtt >= threshMs)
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
					g_pingCheckMyAnswer = 0;
					g_pingCheckPeerAnswer = 0;
					g_pingCheckOpenedAt = std::chrono::steady_clock::now();
					g_pingCheckHandover = ho;
					g_pingCheckSetup = setup;
					g_pingCheckEnableCharPick = enableCharPick;
					g_pingCheckSkipStageStrike = skipStageStrike;
				}
				if (g_hasNativePopup)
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
			preRelay->close();
		}
#endif
		return mismatch ? PreMatchOutcome::Mismatch : PreMatchOutcome::Ok;
	}

} // namespace Smash4Online::Detail
