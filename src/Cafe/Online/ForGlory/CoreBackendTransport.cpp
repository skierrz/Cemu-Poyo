#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/CoreBackendNatTraversal.h"
#include "Cafe/Online/ForGlory/SubframeSelfTestInjector.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace ForGloryOnline::CoreBackend
{
	namespace Detail
	{
		namespace
		{
			NatTraversal::RouteLogTracker g_routeLogTracker;
			// Leaf mutex strictly protecting the persistent pre-match RelayClient handover pointer.
			// NEVER hold g_preMatchRelayMtx while calling RelayClient::open/start/close or g_mtx/m_mtx (G8.9).
			std::mutex g_preMatchRelayMtx;
			std::shared_ptr<wiiunet::RelayClient> g_persistentPreMatchRelay;
			uint32_t g_persistentRelayMatchId = 0u;
			int g_persistentRelayLocalSlot = 0;
			uint64_t g_persistentRelayOpenedAtMs = 0u;

			uint32_t WallEpochNowSeconds() noexcept
			{
				const auto secs = std::chrono::duration_cast<std::chrono::seconds>(
					std::chrono::system_clock::now().time_since_epoch()).count();
				return (secs > 0) ? static_cast<uint32_t>(secs) : 0u;
			}

			bool IsRelayTokenDefinitivelyExpired(uint32_t relayExpiryS, uint32_t nowEpochS) noexcept
			{
				return relayExpiryS != 0u && nowEpochS > relayExpiryS + 30u;
			}

			wiiunet::RelayPolicy ResolveEffectivePreMatchRelayPolicy(
				bool relayOnly,
				bool directOnly,
				bool anyDirect,
				bool hasRelayEndpoint,
				uint32_t relayExpiryS,
				uint32_t nowEpochS) noexcept
			{
				if (relayOnly || !anyDirect)
					return wiiunet::RelayPolicy::kRelayOnly;
				if (directOnly || !hasRelayEndpoint || IsRelayTokenDefinitivelyExpired(relayExpiryS, nowEpochS))
					return wiiunet::RelayPolicy::kDirectOnly;
				return wiiunet::RelayPolicy::kAuto;
			}

			bool IsPersistentPreMatchRelayHealthyToReuse(
				const std::shared_ptr<wiiunet::RelayClient>& relay,
				uint64_t openedAtMs,
				uint64_t nowMs,
				wiiunet::RelayPolicy expectedPolicy,
				uint32_t nowEpochS) noexcept
			{
				if (!relay || !relay->is_open())
					return false;
				const bool routable = relay->all_peers_routable();
				const uint64_t ageMs = (nowMs >= openedAtMs) ? (nowMs - openedAtMs) : 0u;
				// If initial aggressive hole-punch + registration window (>4.5s) already elapsed
				// with zero routable peers, reopen fresh instead of inheriting a quiet stale socket.
				if (!routable && ageMs > 4500ull)
					return false;
				if (expectedPolicy != wiiunet::RelayPolicy::kDirectOnly &&
				    !routable &&
				    relay->relay_token_needs_refresh(nowEpochS, 0u))
				{
					return false;
				}
				return true;
			}

			void SendDisconnectBurstOnRelay(const std::shared_ptr<wiiunet::RelayClient>& relay,
			                                uint32_t matchId,
			                                int localSlot) noexcept
			{
				if (!relay || !relay->is_open())
					return;
				std::array<uint8_t, wiiunet::kMaxDatagramBytes> buf{};
				wiiunet::WirePacket disc{};
				disc.type = wiiunet::PacketType::kDisconnect;
				disc.session_id = (matchId != 0u) ? matchId : 1u;
				disc.sender_slot = static_cast<uint8_t>(std::clamp(localSlot, 0, wiiunet::kMaxPlayers - 1));
				disc.seq = 0u;
				disc.ack_frame = -1;
				size_t len = 0u;
				if (wiiunet::encode_wire_packet(disc, buf, len, static_cast<uint8_t>(sizeof(wiiunet::smash4::Smash4Pad))) && len > 0u)
				{
					(void)relay->send_raw_payload_to_all_peers(buf.data(), len, 3u);
				}
			}

			uint32_t ParseIpv4BeString(const std::string& host) noexcept
			{
				if (host.empty())
					return 0u;
				in_addr addr{};
				if (::inet_pton(AF_INET, host.c_str(), &addr) != 1)
					return 0u;
				return addr.s_addr;
			}

			int ReadEnvLocalGcPortOverride() noexcept
			{
				const char* envGcPort = std::getenv("CEMU_NET_GC_PORT");
				if (!envGcPort || !envGcPort[0])
					return -1;
				char* end = nullptr;
				const long val = std::strtol(envGcPort, &end, 10);
				if (end == envGcPort || val < 0)
					return -1;
				return static_cast<int>(std::clamp<long>(val, 0, static_cast<long>(kMaxLocalGcPortIndex)));
			}

			int PickPrimaryRemoteSlot(const Rollback::WiiuNetConfig& cfg) noexcept
			{
				const int numP = std::clamp(cfg.numPlayers, 2, wiiunet::kMaxPlayers);
				for (int s = 0; s < numP; ++s)
				{
					if (s != cfg.localSlot)
						return s;
				}
				return (cfg.localSlot == 0) ? 1 : 0;
			}

			// Honest 3P/4P+ worst-peer route selector: any active relayed peer outranks direct
			// peers (so a relayed leg is never hidden behind a direct leg), breaking ties by
			// highest verified 2-leg peer RTT. Identical to PickPrimaryRemoteSlot in 2P.
			int PickWorstRoutePeerSlot(const Rollback::WiiuNetAdapter& adapter,
			                           const Rollback::WiiuNetConfig& cfg) noexcept
			{
				const int numP = std::clamp(cfg.numPlayers, 2, wiiunet::kMaxPlayers);
				if (numP <= 2)
					return PickPrimaryRemoteSlot(cfg);
				const auto sess = adapter.SessionStats();
				const bool relayActive = adapter.RelayActive();
				int bestSlot = PickPrimaryRemoteSlot(cfg);
				int bestRank = -1;
				float bestRtt = -1.0f;
				for (int s = 0; s < numP; ++s)
				{
					if (s == cfg.localSlot)
						continue;
					if (sess.peers[static_cast<size_t>(s)].disconnected)
						continue;
					int rank = 0;
					if (relayActive)
					{
						const auto r = adapter.PeerRoute(s);
						if (r == wiiunet::RelayRouteKind::kRegionalRelay)
							rank = 3;
						else if (r == wiiunet::RelayRouteKind::kDirectP2P || r == wiiunet::RelayRouteKind::kDirectIPv6)
							rank = 2;
						else if (sess.peers[static_cast<size_t>(s)].connected)
							rank = 1;
					}
					else if (sess.peers[static_cast<size_t>(s)].connected)
					{
						rank = 2;
					}
					float rtt = 0.0f;
					float jit = 0.0f;
					(void)adapter.SampleVerifiedPeerRttAndJitterForSlot(s, rtt, jit);
					if (rank > bestRank || (rank == bestRank && rtt > bestRtt))
					{
						bestRank = rank;
						bestRtt = rtt;
						bestSlot = s;
					}
				}
				return bestSlot;
			}

			const char* ShortRouteKindName(bool relayActive, wiiunet::RelayRouteKind route) noexcept
			{
				if (!relayActive)
					return "direct-udp";
				switch (route)
				{
				case wiiunet::RelayRouteKind::kDirectP2P:     return "direct-v4";
				case wiiunet::RelayRouteKind::kDirectIPv6:    return "direct-v6";
				case wiiunet::RelayRouteKind::kRegionalRelay: return "relay";
				default:                                      return "unconn";
				}
			}

			int32_t ResolveRouteRttMs(const Rollback::WiiuNetAdapter& adapter,
			                          int peerSlot,
			                          wiiunet::RelayRouteKind route,
			                          float fallbackRttMs) noexcept
			{
				const uint16_t directRtt = adapter.RelayActive() ? adapter.PeerDirectRttMs(peerSlot) : 0xFFFFu;
				const uint16_t relayedRtt = adapter.RelayActive() ? adapter.PeerRelayedRttMs(peerSlot) : 0xFFFFu;
				return NatTraversal::ResolveRouteRttMs(route, directRtt, relayedRtt, fallbackRttMs);
			}

			int32_t ResolveRouteRelayLegMs(const Rollback::WiiuNetAdapter& adapter,
			                               wiiunet::RelayRouteKind route) noexcept
			{
				if (!adapter.RelayActive())
					return -1;
				return NatTraversal::ResolveRouteRelayLegMs(route, adapter.ActiveRelayRttMs());
			}

			void MaybeEmitRouteDiagnostic(const Rollback::WiiuNetAdapter& adapter,
			                              const Rollback::WiiuNetConfig& cfg,
			                              float liveRttMs,
			                              std::atomic<bool>* everSwitchedOut = nullptr)
			{
				if (!adapter.IsHandshakeComplete())
					return;
				const int peerSlot = PickWorstRoutePeerSlot(adapter, cfg);
				const wiiunet::RelayRouteKind route = adapter.PeerRoute(peerSlot);
				bool switched = false;
				wiiunet::RelayRouteKind prevRoute = wiiunet::RelayRouteKind::kUnconnected;
				if (!g_routeLogTracker.ShouldLogTransition(route, switched, &prevRoute))
					return;
				if (switched && everSwitchedOut && NatTraversal::IsRouteUpgradeToDirect(prevRoute, route))
					everSwitchedOut->store(true, std::memory_order_release);

				const bool relayActive = adapter.RelayActive();
				const wiiunet::NatMappingStatus relayNat =
					relayActive ? adapter.RelayNatMappingStatus() : wiiunet::NatMappingStatus{};
				float slotRtt = 0.0f;
				float slotJit = 0.0f;
				const float effFallbackRtt = adapter.SampleVerifiedPeerRttAndJitterForSlot(peerSlot, slotRtt, slotJit)
					? slotRtt
					: liveRttMs;
				const int32_t rttMs = ResolveRouteRttMs(adapter, peerSlot, route, effFallbackRtt);
				const int32_t relayLegRttMs = ResolveRouteRelayLegMs(adapter, route);
				bool peerHasIpv6 = false;
				bool peerHasIpv4Cand = false;
				for (const auto& t : cfg.relayPeerTargets)
				{
					if (t.slot != peerSlot)
						continue;
					peerHasIpv6 = (!t.ipv6_host.empty() && t.ipv6_port != 0u);
					peerHasIpv4Cand = (!t.external_host.empty() && t.external_port != 0u) ||
						(!t.lan_host.empty() && t.lan_port != 0u);
					break;
				}
				const auto snap = NatTraversal::GlobalNatTraversal().BuildRouteDiagnostic(
					route,
					rttMs,
					relayActive ? &relayNat : nullptr,
					cfg.carrierChangedPortDslite,
					switched,
					peerHasIpv6,
					peerHasIpv4Cand,
					relayLegRttMs);
				std::string line = NatTraversal::FormatRouteDiagnosticLog(snap);
				if (cfg.numPlayers >= 3)
				{
					const int numP = std::clamp(cfg.numPlayers, 2, wiiunet::kMaxPlayers);
					line += " peers=";
					bool first = true;
					for (int s = 0; s < numP; ++s)
					{
						if (s == cfg.localSlot)
							continue;
						if (!first)
							line.push_back(',');
						first = false;
						const auto sr = adapter.PeerRoute(s);
						float prtt = 0.0f;
						float pjit = 0.0f;
						(void)adapter.SampleVerifiedPeerRttAndJitterForSlot(s, prtt, pjit);
						const int32_t prttMs = ResolveRouteRttMs(adapter, s, sr, prtt);
						char pbuf[48]{};
						if (prttMs >= 0)
							std::snprintf(pbuf, sizeof(pbuf), "P%d:%s/%dms", s, ShortRouteKindName(relayActive, sr), prttMs);
						else
							std::snprintf(pbuf, sizeof(pbuf), "P%d:%s/na", s, ShortRouteKindName(relayActive, sr));
						line += pbuf;
					}
				}
				EmitLog(line);
			}

			wiiunet::RelayPeerTarget& FindOrAddTarget(std::vector<wiiunet::RelayPeerTarget>& targets, int slot)
			{
				for (auto& t : targets)
				{
					if (t.slot == slot)
						return t;
				}
				wiiunet::RelayPeerTarget added{};
				added.slot = slot;
				targets.push_back(std::move(added));
				return targets.back();
			}
		} // namespace

		// Declared AFTER the anonymous-namespace leaf mutexes (g_preMatchRelayMtx, g_routeLogTracker)
		// so reverse static-destruction order at process exit tears down g_transport BEFORE
		// g_preMatchRelayMtx is destroyed (prevents macOS libc++ EINVAL SIGABRT on exit).
		WiiuNetCoreTransport g_transport;

		WiiuNetCoreTransport::~WiiuNetCoreTransport()
		{
			CancelPreMatchAsync();
		}

		void WiiuNetCoreTransport::JoinAsyncConnectThread() noexcept
		{
			std::thread toJoin;
			{
				std::lock_guard alk(m_asyncMtx);
				if (m_asyncConnectThread.joinable())
					toJoin = std::move(m_asyncConnectThread);
			}
			if (toJoin.joinable())
				toJoin.join();
		}

		bool WiiuNetCoreTransport::StartPreMatchAsync(uint64_t timeoutMs)
		{
			if (g_trainingModpackLaunch || ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
				return false;
			if (m_adapter.IsConnected())
			{
				m_asyncConnectState.store(Rollback::PreMatchConnectState::Succeeded, std::memory_order_release);
				return true;
			}
			if (!m_configured.load(std::memory_order_acquire))
				return false;
			if (m_asyncConnectState.load(std::memory_order_acquire) == Rollback::PreMatchConnectState::Connecting)
				return true;
			JoinAsyncConnectThread();
			// Arm a fresh connect attempt generation synchronously BEFORE spawning
			// m_asyncConnectThread so an immediate CancelPreMatchAsync() is preserved.
			const uint64_t attemptGen = m_adapter.BeginConnectAttempt();
			m_asyncConnectStartMs.store(MonotonicNowMs(), std::memory_order_release);
			m_asyncConnectState.store(Rollback::PreMatchConnectState::Connecting, std::memory_order_release);
			std::lock_guard alk(m_asyncMtx);
			m_asyncConnectThread = std::thread([this, timeoutMs, attemptGen]() {
				const bool ok = ConnectPreMatch(timeoutMs);
				const auto finalState = ok
					? Rollback::PreMatchConnectState::Succeeded
					: (m_adapter.IsAttemptCanceled(attemptGen)
						? Rollback::PreMatchConnectState::Canceled
						: Rollback::PreMatchConnectState::Failed);
				m_asyncConnectState.store(finalState, std::memory_order_release);
			});
			return true;
		}

		Rollback::PreMatchConnectState WiiuNetCoreTransport::PollPreMatchAsync(uint64_t* elapsedMsOut) const
		{
			const auto st = m_asyncConnectState.load(std::memory_order_acquire);
			if (elapsedMsOut)
			{
				const uint64_t t0 = m_asyncConnectStartMs.load(std::memory_order_acquire);
				const uint64_t now = MonotonicNowMs();
				*elapsedMsOut = (t0 != 0ull && now >= t0) ? (now - t0) : 0ull;
			}
			if (st == Rollback::PreMatchConnectState::Idle && m_adapter.IsConnected())
				return Rollback::PreMatchConnectState::Succeeded;
			return st;
		}

		void WiiuNetCoreTransport::StopAsyncConnectForReconfigure() noexcept
		{
			if (m_asyncConnectState.load(std::memory_order_acquire) == Rollback::PreMatchConnectState::Connecting)
			{
				m_adapter.RequestStop();
			}
			JoinAsyncConnectThread();
			// Preserve g_persistentPreMatchRelay intact across S4MS/S4CP/S4SS -> ConfigureFromHandover
			// -> StartPreMatchAsync so we NEVER send a spurious kDisconnect burst or unbind ho.localPort
			// between Stage Select and BattleScene (#278/#280). TakePersistentPreMatchRelay() cleanly
			// adopts a matching relay or closes any genuinely mismatched relay without a disconnect burst.
			m_asyncConnectState.store(Rollback::PreMatchConnectState::Idle, std::memory_order_release);
			m_asyncConnectStartMs.store(0ull, std::memory_order_release);
		}

		void WiiuNetCoreTransport::CancelPreMatchAsync(bool sendDisconnectBurst) noexcept
		{
			const auto curState = m_asyncConnectState.load(std::memory_order_acquire);
			if (curState == Rollback::PreMatchConnectState::Connecting ||
			    curState == Rollback::PreMatchConnectState::Succeeded ||
			    m_adapter.IsConnected() ||
			    m_adapter.RelayActive())
			{
				if (sendDisconnectBurst)
					(void)m_adapter.SendDisconnectBurst(3u);
				m_adapter.RequestStop();
			}
			JoinAsyncConnectThread();
			ClosePersistentPreMatchRelay(/*sendDisconnectBurst=*/sendDisconnectBurst);
			// Transition explicitly to Canceled (NOT Idle!) so Smash4Session's pre-match wait loop
			// can never treat a canceled async connect as preMatchReady=true and engage rollback (#280).
			m_asyncConnectState.store(Rollback::PreMatchConnectState::Canceled, std::memory_order_release);
			m_asyncConnectStartMs.store(0ull, std::memory_order_release);
		}

		void WiiuNetCoreTransport::ConfigureDelayPolicy(const DelayPolicyConfig& pol) noexcept
		{
			int prevDelay = 0;
			int nextDelay = 0;
			bool logChange = false;
			DelayMode mode = DelayMode::Auto;
			{
				std::lock_guard lk(m_mtx);
				m_delayPolicy = pol;
				m_userDelayOverridden = false;
				const float liveRtt = m_adapter.IsConnected() ? SampleLivePeerRttMsLocked() : 0.0f;
				const float liveJit = m_adapter.IsConnected() ? SampleLivePeerJitterMsLocked() : 0.0f;
				const float useRtt = (liveRtt > 0.0f && std::isfinite(liveRtt)) ? liveRtt : m_lastMeasuredPeerRttMs;
				const float useJit = (liveJit > 0.0f && std::isfinite(liveJit)) ? liveJit : m_lastMeasuredPeerJitterMs;
				const auto est = ResolvePeerQualityLocked(useRtt, useJit);
				prevDelay = m_adapter.IsConnected() ? m_adapter.EffectiveLocalDelay() : m_cfg.localDelay;
				nextDelay = ComputeEffectiveLocalDelay(
					m_delayPolicy.mode, m_delayPolicy.profile, m_delayPolicy.fixedFrames,
					est.effectiveRttMs, est.effectiveJitterMs, m_lastMmDefaultDelay, m_cfg.numPlayers);
				m_cfg.localDelay = nextDelay;
				mode = m_delayPolicy.mode;
				if (m_adapter.ApplyLiveDelay(nextDelay) && m_adapter.IsConnected() && nextDelay != prevDelay)
					logChange = true;
			}
			if (logChange)
			{
				EmitLog("Live input delay " + std::to_string(prevDelay) + " -> " +
				        std::to_string(nextDelay) + "f (" +
				        (mode == DelayMode::Fixed ? "fixed" : "auto") + ")");
			}
		}

		DelayPolicyConfig WiiuNetCoreTransport::ActiveDelayPolicy() const noexcept
		{
			std::lock_guard lk(m_mtx);
			return m_delayPolicy;
		}

		Rollback::WiiuNetConfig WiiuNetCoreTransport::LastConfiguredConfigForTest() const noexcept
		{
			std::lock_guard lk(m_mtx);
			return m_cfg;
		}

		bool WiiuNetCoreTransport::ConfigureFromPlan(const smash4_online::MatchHandoverPlan& plan,
		                                             uint32_t relayExpiryS,
		                                             uint64_t connectToken,
		                                             uint8_t gcSlotMask,
		                                             GameplayPortReservation* portRes,
		                                             std::string* errOut,
		                                             const std::array<uint8_t, 8>* slotPadTypes)
		{
			if (g_trainingModpackLaunch || ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
			{
				if (errOut) *errOut = "Online transport disabled in Training Mode";
				return false;
			}
			StopAsyncConnectForReconfigure();
			std::lock_guard lk(m_mtx);
			m_portReservation = portRes;
			m_cfg = Rollback::WiiuNetConfig{};
			m_cfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			m_cfg.sessionId = (plan.match_id != 0u) ? plan.match_id : 1u;
			m_cfg.localSlot = static_cast<int>(plan.local_slot);
			m_cfg.numPlayers = std::clamp<int>(plan.num_players, 2, wiiunet::kMaxPlayers);
			m_lastMmDefaultDelay = std::clamp<int>(plan.input_delay, kMinInputDelayFrames, kMaxInputDelayFrames);
			m_autoDelayAppliedForMatch = false;
			m_matchPeakJitterMs = 0.0f;
			m_matchSteadyJitterMs = 0.0f;
			m_healthyMatchSamples = 0u;
			m_matchQualityRecordedForMatch = false;
			m_summaryLoggedForMatch = false;
			m_lastLiveRttForSummaryMs = 0.0f;
			m_lastLiveRouteForSummary.clear();
			m_cfg.maxRollback = std::clamp<int>(plan.max_rollback, 1, 12);
			m_cfg.gcMode = (gcSlotMask != 0u);
			m_activeSlotMask = static_cast<uint8_t>((1u << m_cfg.numPlayers) - 1u);
			if (slotPadTypes != nullptr)
			{
				m_cfg.slotPadTypes = *slotPadTypes;
				Rollback::SetActiveRollbackSlotPadTypes(m_activeSlotMask, m_cfg.slotPadTypes);
			}
			else
			{
				m_cfg.slotPadTypes = Rollback::GetActiveRollbackSlotPadTypes();
			}
			m_cfg.disconnectTimeoutUs = Rollback::PeerSilenceTimeoutUs(m_lastMmDefaultDelay);
			m_cfg.localSessionSeed = plan.session_seed;
			m_cfg.explicitSessionSeed = (plan.session_seed != 0u);
			m_cfg.contentManifestHash = plan.manifest_sha256;
			m_cfg.localAppBlob = m_pendingLocalAppBlob;
			m_cfg.relayExpiryS = relayExpiryS;
			m_cfg.connectToken = connectToken;
			m_cfg.relayOnly = plan.relay_only;
			m_cfg.directOnly = g_directOnly && !plan.relay_only;
			m_cfg.listenPort = (g_sharedMmGameplayPort != 0u) ? g_sharedMmGameplayPort : 0u;
			m_cfg.matchIdStr = std::to_string(m_cfg.sessionId);
			m_cfg.localPeerKey.clear();
			m_remotePeerKeys.fill({});
			m_connectAttemptStartMs = 0ull;
			m_directConnectSucceededMask = 0u;
			m_connectOutcomeRecorded = false;
			m_gcSlotMask = gcSlotMask;
			const int envGcPort = ReadEnvLocalGcPortOverride();
			m_envGcPortOverride.store(envGcPort, std::memory_order_release);
			if (envGcPort >= 0)
			{
				m_gcLocalPort.store(static_cast<uint32_t>(envGcPort), std::memory_order_release);
			}
			else if (const LocalGcPortResolverFn fn = m_localGcPortResolver.load(std::memory_order_acquire))
			{
				m_gcLocalPort.store(fn() & kMaxLocalGcPortIndex, std::memory_order_release);
			}
			m_remoteName.clear();
			m_remoteCode.clear();
			m_matchBaselineRelayRxPackets = 0u;
			m_everSwitchedToDirect.store(false, std::memory_order_release);
			g_routeLogTracker.Reset();

			for (const auto& peer : plan.peers)
			{
				if (peer.is_local)
				{
					m_cfg.localPeerKey = !peer.connect_code.empty()
						? peer.connect_code
						: (!peer.display_name.empty() ? peer.display_name : ("slot:" + std::to_string(peer.slot)));
					continue;
				}
				if (peer.slot < wiiunet::kMaxPlayers)
				{
					m_remotePeerKeys[peer.slot] = !peer.connect_code.empty()
						? peer.connect_code
						: (!peer.display_name.empty() ? peer.display_name : ("slot:" + std::to_string(peer.slot)));
				}
				if (m_remoteName.empty())
				{
					m_remoteName = peer.display_name;
					m_remoteCode = peer.connect_code;
				}
				if (!peer.relay_host.empty() && peer.relay_port != 0u && m_cfg.relayHost.empty())
				{
					m_cfg.relayHost = peer.relay_host;
					m_cfg.relayPort = peer.relay_port;
					m_cfg.relayToken = peer.relay_token;
					m_cfg.relayRoomId = m_cfg.sessionId;
				}
				if (!plan.relay_only && !peer.direct_host.empty() && peer.direct_port != 0u)
				{
					auto& tgt = FindOrAddTarget(m_cfg.relayPeerTargets, static_cast<int>(peer.slot));
					if (peer.is_ipv6)
					{
						tgt.ipv6_host = peer.direct_host;
						tgt.ipv6_port = peer.direct_port;
					}
					else
					{
						wiiunet::PeerEndpoint ep{};
						ep.slot = static_cast<int>(peer.slot);
						ep.host = peer.direct_host;
						ep.port = peer.direct_port;
						m_cfg.peers.push_back(std::move(ep));
						tgt.external_host = peer.direct_host;
						tgt.external_port = peer.direct_port;
					}
				}
			}

			// Seed RTT & jitter from live link or per-peer cross-game history (never 0ms or 1-leg relay).
			const float liveRtt = SampleLivePeerRttMsLocked();
			const float liveJit = SampleLivePeerJitterMsLocked();
			const auto seeded = ResolvePeerQualityLocked(liveRtt, liveJit);
			m_lastMeasuredPeerRttMs = seeded.effectiveRttMs;
			m_lastMeasuredPeerJitterMs = seeded.effectiveJitterMs;

			if (m_userDelayOverridden)
			{
				m_cfg.localDelay = std::clamp<int>(m_userOverrideDelayFrames, kMinInputDelayFrames, kMaxInputDelayFrames);
			}
			else
			{
				m_cfg.localDelay = ComputeEffectiveLocalDelay(
					m_delayPolicy.mode, m_delayPolicy.profile, m_delayPolicy.fixedFrames,
					seeded.effectiveRttMs, seeded.effectiveJitterMs, m_lastMmDefaultDelay, m_cfg.numPlayers);
			}

			const smash4_online::MatchAssignment* matchingAssignment =
				(g_hasStoredAssignment && g_storedAssignment.match_id == plan.match_id)
					? &g_storedAssignment
					: nullptr;
			if (matchingAssignment && !matchingAssignment->region.empty())
				m_cfg.relayRegion = matchingAssignment->region;
			std::vector<wiiunet::RelayRegionEndpoint> planBackups;
			planBackups.reserve(plan.backup_relays.size());
			for (const auto& bk : plan.backup_relays)
			{
				if (!bk.host.empty() && bk.port != 0u)
					planBackups.push_back(wiiunet::RelayRegionEndpoint{m_cfg.relayRegion, bk.host, bk.port, true});
			}
			const uint16_t reservedPort =
				(m_cfg.listenPort != 0u) ? m_cfg.listenPort : (portRes ? portRes->Port() : 0u);
			NatTraversal::GlobalNatTraversal().ApplyToWiiuNetConfig(
				m_cfg, matchingAssignment, reservedPort, /*releaseProbe6Socket=*/false);
			m_cfg.backupRelays = BuildBackupRelaysList(
				SnapshotKnownRelays(), m_cfg.relayHost, m_cfg.relayPort, 2u, m_cfg.relayRegion, planBackups);
			m_cfg.preOpenedRouterUs = m_cfg.relayOnly ? 0u : SnapshotLastRouterOpenerUs();

			if (m_cfg.peers.empty() && m_cfg.relayPeerTargets.empty() && m_cfg.relayHost.empty())
			{
				if (errOut)
					*errOut = "handover has no direct or relay peer endpoint";
				return false;
			}
			m_configured.store(true, std::memory_order_release);
			return true;
		}

		wiiunet::RelayConfig BuildPreMatchRelayConfig(const BrawlOnlineCore::MatchHandover& ho,
		                                              uint16_t externalPort6,
		                                              std::string_view bindHost6) noexcept
		{
			wiiunet::RelayConfig rcfg{};
			rcfg.relay_host = ho.relayHost;
			rcfg.relay_port = ho.relayPort;
			rcfg.relay_region = ho.region;
			rcfg.match_id = ho.relayRoomId ? ho.relayRoomId : 1u;
			rcfg.relay_token = ho.relayToken;
			rcfg.relay_expiry_s = ho.relayExpiryS;
			rcfg.connect_token = (ho.connectToken != 0u) ? ho.connectToken : ho.relayToken;
			rcfg.local_slot = std::clamp(ho.localSlot, 0, wiiunet::kMaxPlayers - 1);
			rcfg.num_players = std::clamp<int>(static_cast<int>(ho.players.size()), 2, wiiunet::kMaxPlayers);
			rcfg.external_port = ho.localPort;
			rcfg.direct_prefer_ms = 3500u;
			rcfg.punch_timeout_ms = 4000u;
			rcfg.enable_upnp_natpmp = false;
			rcfg.enable_qos = !ho.relayOnly;
			rcfg.enable_midmatch_upgrade = true;
			rcfg.enable_low_ttl_opener = !ho.relayOnly;
			rcfg.enable_low_port_punch = !ho.relayOnly;
			rcfg.enable_port_stride_prediction = !ho.relayOnly;
			rcfg.pre_opened_router_us = ho.relayOnly ? 0u : SnapshotLastRouterOpenerUs();
			std::vector<wiiunet::RelayRegionEndpoint> hoBackups;
			hoBackups.reserve(ho.backupRelays.size());
			for (const auto& bk : ho.backupRelays)
			{
				if (!bk.host.empty() && bk.port != 0u)
					hoBackups.push_back(wiiunet::RelayRegionEndpoint{ho.region, bk.host, bk.port, true});
			}
			rcfg.backup_relays = BuildBackupRelaysList(
				SnapshotKnownRelays(), ho.relayHost, ho.relayPort, 2u, ho.region, hoBackups);

			Rollback::WiiuNetConfig bindProbeCfg{};
			bindProbeCfg.relayHost = ho.relayHost;
			bindProbeCfg.relayPort = ho.relayPort;

			const bool isDirectOrRoom =
				(ho.mode == BrawlOnlineCore::SearchMode::Direct ||
				 ho.mode == BrawlOnlineCore::SearchMode::Teams);
			NatTraversal::ChosenNetplayNetwork chosenVpn{};
			if (!ho.relayOnly && isDirectOrRoom)
			{
				const std::string cidr = SnapshotNetplayNetworkCidr();
				if (!cidr.empty())
					chosenVpn = NatTraversal::ParseNetplayNetworkCidr(cidr, SnapshotInternetLocalIpv4Be());
			}

			NatTraversal::ConnectOrderEndpoint selfEp{};
			selfEp.localPort = ho.localPort;
			selfEp.slot = rcfg.local_slot;
			std::vector<NatTraversal::ConnectOrderEndpoint> remoteEps;

			bool anyDirect = false;
			bool anyIpv6Peer = false;
			for (const auto& p : ho.players)
			{
				if (p.isLocal)
				{
					if (!ho.relayOnly)
					{
						if (rcfg.mm_observed_port == 0u && p.endpointPort != 0u)
							rcfg.mm_observed_port = p.endpointPort;
						if (rcfg.mm_observed_ipv4_be == 0u && !p.endpointIp.empty())
							rcfg.mm_observed_ipv4_be = ParseIpv4BeString(p.endpointIp);
						if (selfEp.peerKey.empty())
							selfEp.peerKey = !p.connectCode.empty() ? p.connectCode : ("slot:" + std::to_string(p.slot));
						if (selfEp.observedPort == 0u && p.endpointPort != 0u)
							selfEp.observedPort = p.endpointPort;
						if (selfEp.localPort == 0u && p.lanPort != 0u)
							selfEp.localPort = p.lanPort;
					}
					continue;
				}
				if (p.isBot)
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
					if (chosenVpn.Valid() && !tgt.lan_host.empty())
					{
						const uint32_t peerLanBe = ParseIpv4BeString(tgt.lan_host);
						if (chosenVpn.Contains(peerLanBe))
							tgt.allow_vpn_lan = true;
					}
					if (!tgt.ipv6_host.empty() && tgt.ipv6_port != 0u)
						anyIpv6Peer = true;
					if ((!tgt.external_host.empty() && tgt.external_port != 0u) ||
					    (!tgt.lan_host.empty() && tgt.lan_port != 0u) ||
					    (!tgt.ipv6_host.empty() && tgt.ipv6_port != 0u))
					{
						anyDirect = true;
					}
					bindProbeCfg.relayPeerTargets.push_back(tgt);

					NatTraversal::ConnectOrderEndpoint rep{};
					rep.peerKey = !p.connectCode.empty()
						? p.connectCode
						: (!p.displayName.empty() ? p.displayName : ("slot:" + std::to_string(p.slot)));
					rep.observedPort = p.endpointPort;
					rep.localPort = p.lanPort;
					rep.slot = p.slot;
					remoteEps.push_back(std::move(rep));
				}
				rcfg.peers.push_back(std::move(tgt));
			}

			rcfg.bind_host = Rollback::ResolveEffectiveBindHost(bindProbeCfg);

			if (!ho.relayOnly)
			{
				if (externalPort6 != 0u)
				{
					rcfg.external_port6 = externalPort6;
					rcfg.bind_host6 = std::string(bindHost6);
				}
				else if (!ho.localIp6.empty())
				{
					wiiunet::Ipv6Endpoint parsedV6{};
					if (wiiunet::parse_ipv6_endpoint(ho.localIp6, parsedV6) &&
					    parsedV6.valid && parsedV6.port != 0u)
					{
						rcfg.external_port6 = parsedV6.port;
						rcfg.bind_host6 = wiiunet::is_ipv6_loopback(parsedV6.addr) ? "::1" : "::";
					}
				}
				if (rcfg.bind_host6.empty() && rcfg.bind_host == "127.0.0.1" &&
				    (anyIpv6Peer || rcfg.external_port6 != 0u))
				{
					rcfg.bind_host6 = "::1";
				}

				PopulatePeerConnectTokens(
					rcfg.match_id,
					rcfg.connect_token,
					rcfg.local_slot,
					rcfg.num_players,
					rcfg.mm_observed_ipv4_be,
					rcfg.mm_observed_port,
					rcfg.peers,
					rcfg.peer_connect_tokens);

				const auto dslite = NatTraversal::GlobalNatTraversal().EvaluateDsLite(
					ho.localPort, rcfg.mm_observed_ipv4_be, rcfg.mm_observed_port);
				rcfg.carrier_changed_port_dslite = dslite.carrierChangedPortDslite;
				rcfg.peer_first_wait_ms = NatTraversal::kConnectOrderPeerFirstWaitMs;

				if (selfEp.peerKey.empty())
					selfEp.peerKey = "slot:" + std::to_string(rcfg.local_slot);
				const std::string matchIdStr = !ho.matchId.empty()
					? ho.matchId
					: std::to_string(rcfg.match_id);
				(void)NatTraversal::GlobalNatTraversal().ApplyConnectOrderToRelayTargets(
					rcfg.peers, matchIdStr, selfEp, remoteEps);
				NatTraversal::GlobalNatTraversal().ApplyPortBlockPolicyToRelayTargets(
					rcfg.peers, remoteEps, rcfg.mm_observed_ipv4_be,
					rcfg.carrier_changed_port_dslite, ho.relayOnly);
				rcfg.chosen_adapter = NatTraversal::GlobalNatTraversal().ActiveChosenAdapter();
			}

			const uint32_t nowEpochS = WallEpochNowSeconds();
			const bool hasRelayEndpoint =
				(!rcfg.relay_host.empty() && rcfg.relay_port != 0u) || !rcfg.backup_relays.empty();
			rcfg.policy = ResolveEffectivePreMatchRelayPolicy(
				ho.relayOnly, ho.directOnly, anyDirect, hasRelayEndpoint, ho.relayExpiryS, nowEpochS);
			if (rcfg.policy == wiiunet::RelayPolicy::kDirectOnly && hasRelayEndpoint &&
			    IsRelayTokenDefinitivelyExpired(ho.relayExpiryS, nowEpochS))
			{
				EmitLog("[4GloryNet] Pre-match relay token expired (expiry=" +
					std::to_string(ho.relayExpiryS) + ", now=" + std::to_string(nowEpochS) +
					") on StayPaired session; prioritizing direct P2P");
				rcfg.relay_host.clear();
				rcfg.relay_port = 0u;
				rcfg.backup_relays.clear();
			}
			return rcfg;
		}

		std::shared_ptr<wiiunet::RelayClient> AcquireOrReusePreMatchRelay(
			const BrawlOnlineCore::MatchHandover& ho,
			uint16_t localTransportPort,
			std::string* outErr)
		{
			if (outErr)
				outErr->clear();
			const uint32_t matchId = ho.relayRoomId ? ho.relayRoomId : 1u;
			const int localSlot = std::clamp(ho.localSlot, 0, wiiunet::kMaxPlayers - 1);
			const int numPlayers = std::clamp<int>(static_cast<int>(ho.players.size()), 2, wiiunet::kMaxPlayers);

			bool anyDirect = false;
			if (!ho.relayOnly)
			{
				for (const auto& p : ho.players)
				{
					if (p.isLocal || p.isBot)
						continue;
					if ((!p.endpointIp.empty() && p.endpointPort != 0u) ||
					    (!p.lanIp.empty() && p.lanPort != 0u) ||
					    (!p.endpointIp6.empty() && p.endpointPort6 != 0u))
					{
						anyDirect = true;
						break;
					}
				}
			}
			const uint32_t nowEpochS = WallEpochNowSeconds();
			const uint64_t nowMs = MonotonicNowMs();
			std::vector<wiiunet::RelayRegionEndpoint> hoBackups;
			hoBackups.reserve(ho.backupRelays.size());
			for (const auto& bk : ho.backupRelays)
			{
				if (!bk.host.empty() && bk.port != 0u)
					hoBackups.push_back(wiiunet::RelayRegionEndpoint{ho.region, bk.host, bk.port, true});
			}
			const auto backups = BuildBackupRelaysList(
				SnapshotKnownRelays(), ho.relayHost, ho.relayPort, 2u, ho.region, hoBackups);
			const bool hasRelayEndpoint =
				(!ho.relayHost.empty() && ho.relayPort != 0u) || !backups.empty();
			const wiiunet::RelayPolicy expectedPolicy = ResolveEffectivePreMatchRelayPolicy(
				ho.relayOnly, ho.directOnly, anyDirect, hasRelayEndpoint, ho.relayExpiryS, nowEpochS);

			std::shared_ptr<wiiunet::RelayClient> existing;
			std::shared_ptr<wiiunet::RelayClient> staleToClose;
			uint64_t existingOpenedAtMs = 0u;
			{
				std::lock_guard lk(g_preMatchRelayMtx);
				if (g_persistentPreMatchRelay)
				{
					if (g_persistentPreMatchRelay->matches_session(matchId, localSlot, numPlayers, expectedPolicy))
					{
						existing = g_persistentPreMatchRelay;
						existingOpenedAtMs = g_persistentRelayOpenedAtMs;
					}
					else
					{
						staleToClose = std::move(g_persistentPreMatchRelay);
						g_persistentRelayMatchId = 0u;
						g_persistentRelayLocalSlot = 0;
						g_persistentRelayOpenedAtMs = 0u;
					}
				}
			}
			if (existing)
			{
				std::string restartErr;
				const bool healthy =
					IsPersistentPreMatchRelayHealthyToReuse(existing, existingOpenedAtMs, nowMs, expectedPolicy, nowEpochS) &&
					existing->start(restartErr);
				if (healthy)
				{
					if (localTransportPort != 0u)
						existing->set_local_transport_port(localTransportPort);
					return existing;
				}
				EmitLog("[4GloryNet] Discarding stale/unroutable persistent pre-match RelayClient (match=" +
					std::to_string(matchId) + ", routable=" + std::to_string(existing->all_peers_routable() ? 1 : 0) +
					", open=" + std::to_string(existing->is_open() ? 1 : 0) + ") -> reopening fresh");
				{
					std::lock_guard lk(g_preMatchRelayMtx);
					if (g_persistentPreMatchRelay == existing)
					{
						g_persistentPreMatchRelay.reset();
						g_persistentRelayMatchId = 0u;
						g_persistentRelayLocalSlot = 0;
						g_persistentRelayOpenedAtMs = 0u;
					}
				}
				staleToClose = std::move(existing);
			}
			if (staleToClose)
				staleToClose->close();

			NatTraversal::Ipv6HandoverBinding v6Bind{};
			if (!ho.relayOnly)
				v6Bind = NatTraversal::GlobalNatTraversal().ReleaseIpv6PortForBind();

			wiiunet::RelayConfig rcfg = BuildPreMatchRelayConfig(ho, v6Bind.externalPort6, v6Bind.bindHost6);
			if (rcfg.peers.empty())
			{
				if (outErr)
					*outErr = "no remote peers for pre-match relay";
				return nullptr;
			}

			auto relay = std::make_shared<wiiunet::RelayClient>();
			std::string err;
			bool opened = relay->open(rcfg, err);
			if (!opened && rcfg.external_port6 != 0u)
			{
				// Preserve IPv4 NAT pinhole (ho.localPort) if only IPv6 port bind failed.
				rcfg.external_port6 = 0u;
				err.clear();
				opened = relay->open(rcfg, err);
			}
			if (!opened && rcfg.external_port != 0u)
			{
				const uint16_t failedPort = rcfg.external_port;
				const std::string failedReason = err;
				rcfg.external_port = 0u;
				rcfg.external_port6 = 0u;
				err.clear();
				opened = relay->open(rcfg, err);
				if (opened)
				{
					EmitLog("[4GloryNet] Manual/pinned UDP port " + std::to_string(failedPort) +
						" is busy/unavailable (" + failedReason +
						"); falling back to automatic ephemeral port " +
						std::to_string(relay->external_bound_port()));
				}
			}
			if (!opened || !relay->start(err))
			{
				relay->close();
				if (outErr)
					*outErr = err;
				return nullptr;
			}
			if (localTransportPort != 0u)
				relay->set_local_transport_port(localTransportPort);

			std::shared_ptr<wiiunet::RelayClient> replaced;
			{
				std::lock_guard lk(g_preMatchRelayMtx);
				replaced = std::move(g_persistentPreMatchRelay);
				g_persistentPreMatchRelay = relay;
				g_persistentRelayMatchId = rcfg.match_id;
				g_persistentRelayLocalSlot = rcfg.local_slot;
				g_persistentRelayOpenedAtMs = MonotonicNowMs();
			}
			if (replaced)
				replaced->close();
			return relay;
		}

		void DetachPreMatchRelayPhase(const std::shared_ptr<wiiunet::RelayClient>& relay) noexcept
		{
			if (!relay)
				return;
			relay->detach_local_transport(/*clear_early_inbound=*/true);
		}

		bool HasPersistentPreMatchRelayForSession(uint32_t matchId,
		                                          int localSlot,
		                                          int numPlayers,
		                                          wiiunet::RelayPolicy policy) noexcept
		{
			std::shared_ptr<wiiunet::RelayClient> cur;
			uint64_t openedAtMs = 0u;
			{
				std::lock_guard lk(g_preMatchRelayMtx);
				cur = g_persistentPreMatchRelay;
				openedAtMs = g_persistentRelayOpenedAtMs;
			}
			return cur &&
			       cur->matches_session(matchId, localSlot, numPlayers, policy) &&
			       IsPersistentPreMatchRelayHealthyToReuse(cur, openedAtMs, MonotonicNowMs(), policy, WallEpochNowSeconds());
		}

		std::shared_ptr<wiiunet::RelayClient> TakePersistentPreMatchRelay(
			uint32_t matchId,
			int localSlot,
			int numPlayers,
			wiiunet::RelayPolicy policy) noexcept
		{
			std::shared_ptr<wiiunet::RelayClient> adopted;
			std::shared_ptr<wiiunet::RelayClient> stale;
			uint64_t openedAtMs = 0u;
			{
				std::lock_guard lk(g_preMatchRelayMtx);
				if (!g_persistentPreMatchRelay)
					return nullptr;
				openedAtMs = g_persistentRelayOpenedAtMs;
				if (g_persistentPreMatchRelay->matches_session(matchId, localSlot, numPlayers, policy))
				{
					adopted = std::move(g_persistentPreMatchRelay);
				}
				else
				{
					stale = std::move(g_persistentPreMatchRelay);
				}
				g_persistentRelayMatchId = 0u;
				g_persistentRelayLocalSlot = 0;
				g_persistentRelayOpenedAtMs = 0u;
			}
			if (stale)
				stale->close();
			if (adopted)
			{
				std::string restartErr;
				if (!IsPersistentPreMatchRelayHealthyToReuse(adopted, openedAtMs, MonotonicNowMs(), policy, WallEpochNowSeconds()) ||
				    !adopted->start(restartErr))
				{
					adopted->close();
					adopted.reset();
				}
			}
			return adopted;
		}

		void ClosePersistentPreMatchRelay(bool sendDisconnectBurst,
		                                  uint32_t matchId,
		                                  int localSlot) noexcept
		{
			std::shared_ptr<wiiunet::RelayClient> toClose;
			uint32_t savedMatchId = matchId;
			int savedLocalSlot = localSlot;
			{
				std::lock_guard lk(g_preMatchRelayMtx);
				toClose = std::move(g_persistentPreMatchRelay);
				if (savedMatchId == 0u)
					savedMatchId = g_persistentRelayMatchId;
				if (savedLocalSlot == 0)
					savedLocalSlot = g_persistentRelayLocalSlot;
				g_persistentRelayMatchId = 0u;
				g_persistentRelayLocalSlot = 0;
				g_persistentRelayOpenedAtMs = 0u;
			}
			if (!toClose)
				return;
			if (sendDisconnectBurst)
				SendDisconnectBurstOnRelay(toClose, savedMatchId, savedLocalSlot);
			toClose->close();
		}

		bool WiiuNetCoreTransport::ConfigureFromHandover(const BrawlOnlineCore::MatchHandover& ho,
		                                                 const std::array<uint8_t, 32>& manifestSha256,
		                                                 uint8_t gcSlotMask,
		                                                 GameplayPortReservation* portRes,
		                                                 std::string* errOut,
		                                                 const std::array<uint8_t, 8>* slotPadTypes)
		{
			if (g_trainingModpackLaunch || ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
			{
				if (errOut) *errOut = "Online transport disabled in Training Mode";
				return false;
			}
			smash4_online::MatchHandoverPlan plan{};
			plan.match_id = (ho.relayRoomId != 0u)
				? ho.relayRoomId
				: static_cast<uint32_t>(std::strtoul(ho.matchId.c_str(), nullptr, 10));
			if (plan.match_id == 0u)
				plan.match_id = 1u;
			plan.local_slot = static_cast<uint8_t>(std::clamp(ho.localSlot, 0, wiiunet::kMaxPlayers - 1));
			plan.num_players = static_cast<uint8_t>(std::clamp<size_t>(ho.players.size(), 2u, wiiunet::kMaxPlayers));
			plan.input_delay = 1u;
			plan.max_rollback = 8u;
			plan.relay_only = ho.relayOnly;
			plan.manifest_sha256 = manifestSha256;
			for (const auto& p : ho.players)
			{
				smash4_online::HandoverPeerSpec hp{};
				hp.slot = static_cast<uint8_t>(std::clamp(p.slot, 0, wiiunet::kMaxPlayers - 1));
				hp.is_local = p.isLocal;
				hp.display_name = p.displayName;
				hp.connect_code = p.connectCode;
				if (!p.endpointIp.empty() && p.endpointPort != 0u)
				{
					hp.direct_host = p.endpointIp;
					hp.direct_port = p.endpointPort;
				}
				else if (!p.lanIp.empty() && p.lanPort != 0u)
				{
					hp.direct_host = p.lanIp;
					hp.direct_port = p.lanPort;
				}
				else if (!p.endpointIp6.empty() && p.endpointPort6 != 0u)
				{
					hp.direct_host = p.endpointIp6;
					hp.direct_port = p.endpointPort6;
					hp.is_ipv6 = true;
				}
				if (!p.isLocal && !ho.relayHost.empty() && ho.relayPort != 0u)
				{
					hp.relay_host = ho.relayHost;
					hp.relay_port = ho.relayPort;
					hp.relay_token = ho.relayToken;
				}
				plan.peers.push_back(std::move(hp));
			}
			for (const auto& bk : ho.backupRelays)
			{
				if (!bk.host.empty() && bk.port != 0u)
					plan.backup_relays.push_back(smash4_online::HandoverBackupRelay{bk.host, bk.port});
			}
			const bool ok = ConfigureFromPlan(
				plan, ho.relayExpiryS, ho.connectToken, gcSlotMask, portRes, errOut, slotPadTypes);
			if (ok)
			{
				std::lock_guard lk(m_mtx);
				if (!ho.matchId.empty())
					m_cfg.matchIdStr = ho.matchId;
				if (!ho.region.empty())
					m_cfg.relayRegion = ho.region;
				if (ho.localPort != 0u)
					m_cfg.listenPort = ho.localPort;
				m_cfg.relayRoomId = (ho.relayRoomId != 0u) ? ho.relayRoomId : m_cfg.sessionId;
				m_cfg.directOnly = (ho.directOnly || g_directOnly) && !m_cfg.relayOnly;
				if (!ho.relayOnly)
				{
					const bool isDirectOrRoom =
						(ho.mode == BrawlOnlineCore::SearchMode::Direct ||
						 ho.mode == BrawlOnlineCore::SearchMode::Teams);
					NatTraversal::ChosenNetplayNetwork chosenVpn{};
					if (isDirectOrRoom)
					{
						const std::string cidr = SnapshotNetplayNetworkCidr();
						if (!cidr.empty())
							chosenVpn = NatTraversal::ParseNetplayNetworkCidr(cidr, SnapshotInternetLocalIpv4Be());
					}
					NatTraversal::ConnectOrderEndpoint selfEp{};
					selfEp.peerKey = m_cfg.localPeerKey;
					selfEp.localPort = m_cfg.listenPort;
					selfEp.observedPort = m_cfg.mmObservedPort;
					selfEp.slot = m_cfg.localSlot;
					std::vector<NatTraversal::ConnectOrderEndpoint> remoteEps;
					for (const auto& p : ho.players)
					{
						if (p.isLocal)
						{
							if (selfEp.peerKey.empty())
								selfEp.peerKey = !p.connectCode.empty() ? p.connectCode : ("slot:" + std::to_string(p.slot));
							if (m_cfg.mmObservedPort == 0u && p.endpointPort != 0u)
								m_cfg.mmObservedPort = p.endpointPort;
							if (m_cfg.mmObservedIpv4Be == 0u && !p.endpointIp.empty())
								m_cfg.mmObservedIpv4Be = ParseIpv4BeString(p.endpointIp);
							if (selfEp.observedPort == 0u && p.endpointPort != 0u)
								selfEp.observedPort = p.endpointPort;
							if (selfEp.localPort == 0u && p.lanPort != 0u)
								selfEp.localPort = p.lanPort;
							continue;
						}
						auto& tgt = FindOrAddTarget(m_cfg.relayPeerTargets, p.slot);
						if (!p.endpointIp.empty() && p.endpointPort != 0u)
						{
							tgt.external_host = p.endpointIp;
							tgt.external_port = p.endpointPort;
						}
						if (!p.lanIp.empty() && p.lanPort != 0u)
						{
							tgt.lan_host = p.lanIp;
							tgt.lan_port = p.lanPort;
							if (chosenVpn.Valid() && chosenVpn.Contains(ParseIpv4BeString(p.lanIp)))
								tgt.allow_vpn_lan = true;
						}
						if (!p.endpointIp6.empty() && p.endpointPort6 != 0u)
						{
							tgt.ipv6_host = p.endpointIp6;
							tgt.ipv6_port = p.endpointPort6;
						}
						NatTraversal::ConnectOrderEndpoint rep{};
						rep.peerKey = !p.connectCode.empty()
							? p.connectCode
							: (!p.displayName.empty() ? p.displayName : ("slot:" + std::to_string(p.slot)));
						rep.observedPort = p.endpointPort;
						rep.localPort = p.lanPort;
						rep.slot = p.slot;
						if (p.slot >= 0 && p.slot < wiiunet::kMaxPlayers)
							m_remotePeerKeys[static_cast<size_t>(p.slot)] = rep.peerKey;
						remoteEps.push_back(std::move(rep));
					}
					if (selfEp.peerKey.empty())
						selfEp.peerKey = "slot:" + std::to_string(m_cfg.localSlot);
					const uint16_t effPort = (m_cfg.listenPort != 0u)
						? m_cfg.listenPort
						: (portRes ? portRes->Port() : 0u);
					const smash4_online::MatchAssignment* matchingAssignment =
						(g_hasStoredAssignment && g_storedAssignment.match_id == plan.match_id)
							? &g_storedAssignment
							: nullptr;
					NatTraversal::GlobalNatTraversal().ApplyToWiiuNetConfig(
						m_cfg, matchingAssignment, effPort, /*releaseProbe6Socket=*/false);
					const uint64_t effBaseTok = (m_cfg.connectToken != 0u) ? m_cfg.connectToken : m_cfg.relayToken;
					PopulatePeerConnectTokens(
						m_cfg.relayRoomId ? m_cfg.relayRoomId : m_cfg.sessionId,
						effBaseTok,
						m_cfg.localSlot,
						m_cfg.numPlayers,
						m_cfg.mmObservedIpv4Be,
						m_cfg.mmObservedPort,
						m_cfg.relayPeerTargets,
						m_cfg.peerConnectTokens);
					(void)NatTraversal::GlobalNatTraversal().ApplyConnectOrderToWiiuNetConfig(
						m_cfg, m_cfg.matchIdStr, selfEp, remoteEps);
					std::vector<wiiunet::RelayRegionEndpoint> hoBackups;
					hoBackups.reserve(ho.backupRelays.size());
					for (const auto& bk : ho.backupRelays)
					{
						if (!bk.host.empty() && bk.port != 0u)
							hoBackups.push_back(wiiunet::RelayRegionEndpoint{m_cfg.relayRegion, bk.host, bk.port, true});
					}
					m_cfg.backupRelays = BuildBackupRelaysList(
						SnapshotKnownRelays(), m_cfg.relayHost, m_cfg.relayPort, 2u, m_cfg.relayRegion, hoBackups);
					m_cfg.preOpenedRouterUs = SnapshotLastRouterOpenerUs();
				}
			}
			return ok;
		}

		void WiiuNetCoreTransport::RecordDirectConnectOutcomesLocked(bool allowFailureOnElapsed) noexcept
		{
			if (m_cfg.relayOnly || m_connectOutcomeRecorded)
				return;
			const uint64_t nowMs = MonotonicNowMs();
			const bool elapsedEnough =
				(m_connectAttemptStartMs != 0ull) &&
				(nowMs >= m_connectAttemptStartMs) &&
				((nowMs - m_connectAttemptStartMs) >= NatTraversal::kConnectFailedAfterMs);
			if (!allowFailureOnElapsed && !elapsedEnough)
				return;
			for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
			{
				if (s == m_cfg.localSlot)
					continue;
				const std::string& peerKey = m_remotePeerKeys[static_cast<size_t>(s)];
				if (peerKey.empty())
					continue;
				const auto route = m_adapter.PeerRoute(s);
				const bool directOk =
					((m_directConnectSucceededMask & static_cast<uint8_t>(1u << s)) != 0u) ||
					(route == wiiunet::RelayRouteKind::kDirectP2P) ||
					(route == wiiunet::RelayRouteKind::kDirectIPv6);
				if (directOk || elapsedEnough || allowFailureOnElapsed)
					NatTraversal::GlobalNatTraversal().NoteDirectConnectOutcome(peerKey, directOk);
			}
			m_connectOutcomeRecorded = true;
		}

		bool WiiuNetCoreTransport::ConnectPreMatch(uint64_t timeoutMs)
		{
			if (g_trainingModpackLaunch || ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
				return false;
			if (m_adapter.IsConnected())
				return true;
			const bool fromAsync =
				(m_asyncConnectState.load(std::memory_order_acquire) == Rollback::PreMatchConnectState::Connecting);
			const uint64_t attemptGen = fromAsync ? m_adapter.ActiveAttemptGen() : m_adapter.BeginConnectAttempt();
			if (m_adapter.IsAttemptCanceled(attemptGen))
				return false;
			Rollback::WiiuNetConfig cfgCopy{};
			{
				std::lock_guard lk(m_mtx);
				if (!m_configured.load(std::memory_order_acquire))
					return false;
				if (m_cfg.listenPort == 0u && m_portReservation)
				{
					const uint16_t releasedPort = m_portReservation->ReleaseForBind();
					if (releasedPort != 0u)
						m_cfg.listenPort = releasedPort;
				}
				else if (m_portReservation && m_cfg.listenPort == m_portReservation->Port())
				{
					(void)m_portReservation->ReleaseForBind();
				}
				auto resolveConfigRelayPolicy = [](const Rollback::WiiuNetConfig& cfg, uint64_t nowS) noexcept {
					const bool hasRelayEp =
						(!cfg.relayHost.empty() && cfg.relayPort != 0u) || !cfg.backupRelays.empty();
					bool hasAnyDirect = false;
					if (!cfg.relayOnly)
					{
						for (const auto& t : cfg.relayPeerTargets)
						{
							if (t.slot == cfg.localSlot)
								continue;
							if ((!t.external_host.empty() && t.external_port != 0u) ||
							    (!t.lan_host.empty() && t.lan_port != 0u) ||
							    (!t.ipv6_host.empty() && t.ipv6_port != 0u))
							{
								hasAnyDirect = true;
								break;
							}
						}
						if (!hasAnyDirect)
						{
							for (const auto& ep : cfg.peers)
							{
								if (ep.slot != cfg.localSlot && !ep.host.empty() && ep.port != 0u)
								{
									hasAnyDirect = true;
									break;
								}
							}
						}
					}
					return ResolveEffectivePreMatchRelayPolicy(
						cfg.relayOnly, cfg.directOnly, hasAnyDirect, hasRelayEp, cfg.relayExpiryS, nowS);
				};
				if (!m_cfg.relayOnly)
				{
					const uint32_t expectedMatchId = m_cfg.relayRoomId ? m_cfg.relayRoomId : m_cfg.sessionId;
					const wiiunet::RelayPolicy expectedPol =
						resolveConfigRelayPolicy(m_cfg, WallEpochNowSeconds());
					if (!HasPersistentPreMatchRelayForSession(
					        expectedMatchId, m_cfg.localSlot, m_cfg.numPlayers, expectedPol))
					{
						const auto v6Bind = NatTraversal::GlobalNatTraversal().ReleaseIpv6PortForBind();
						if (v6Bind.externalPort6 != 0u)
						{
							m_cfg.externalPort6 = v6Bind.externalPort6;
							if (m_cfg.bindHost6.empty())
								m_cfg.bindHost6 = v6Bind.bindHost6;
						}
					}
					if (m_cfg.mmObservedPort != 0u && m_cfg.listenPort != 0u)
					{
						m_cfg.carrierChangedPortDslite =
							NatTraversal::GlobalNatTraversal()
								.EvaluateDsLite(m_cfg.listenPort, m_cfg.mmObservedIpv4Be, m_cfg.mmObservedPort)
								.carrierChangedPortDslite;
					}
				}
				m_matchBaselineRelayRxPackets = 0u;
				m_everSwitchedToDirect.store(false, std::memory_order_release);
				g_routeLogTracker.Reset();
				m_connectAttemptStartMs = MonotonicNowMs();
				m_directConnectSucceededMask = 0u;
				m_connectOutcomeRecorded = false;
				cfgCopy = m_cfg;
				cfgCopy.handshakeTimeoutMs = static_cast<uint32_t>(std::clamp<uint64_t>(timeoutMs, 200u, 30000u));
			}
			{
				const uint32_t expectedMatchId = cfgCopy.relayRoomId ? cfgCopy.relayRoomId : cfgCopy.sessionId;
				const bool hasRelayEp =
					(!cfgCopy.relayHost.empty() && cfgCopy.relayPort != 0u) || !cfgCopy.backupRelays.empty();
				bool hasAnyDirect = false;
				if (!cfgCopy.relayOnly)
				{
					for (const auto& t : cfgCopy.relayPeerTargets)
					{
						if (t.slot == cfgCopy.localSlot)
							continue;
						if ((!t.external_host.empty() && t.external_port != 0u) ||
						    (!t.lan_host.empty() && t.lan_port != 0u) ||
						    (!t.ipv6_host.empty() && t.ipv6_port != 0u))
						{
							hasAnyDirect = true;
							break;
						}
					}
					if (!hasAnyDirect)
					{
						for (const auto& ep : cfgCopy.peers)
						{
							if (ep.slot != cfgCopy.localSlot && !ep.host.empty() && ep.port != 0u)
							{
								hasAnyDirect = true;
								break;
							}
						}
					}
				}
				const wiiunet::RelayPolicy expectedPol = ResolveEffectivePreMatchRelayPolicy(
					cfgCopy.relayOnly, cfgCopy.directOnly, hasAnyDirect, hasRelayEp, cfgCopy.relayExpiryS, WallEpochNowSeconds());
				cfgCopy.adoptedRelay = TakePersistentPreMatchRelay(
					expectedMatchId, cfgCopy.localSlot, cfgCopy.numPlayers, expectedPol);
				if (!cfgCopy.adoptedRelay && !cfgCopy.relayOnly)
				{
					// Refresh stale TTL=2 router opener state right before binding gameplay UDP (#278/#280):
					// after 10-30s of S4MS/S4CP/S4SS, MatchFound's preOpenedRouterUs is stale and short-TTL
					// NAT pinholes may have expired. Clearing stale preOpenedRouterUs ensures RelayClient
					// fires fresh TTL=2 openers immediately; for pure direct-only sessions without a relay
					// endpoint, emit a fresh TTL=2 opener burst on listenPort before m_adapter.Start binds it.
					const uint64_t nowUs = wiiunet::udp::steady_now_us();
					if (ShouldRefreshPreOpenedRouterUs(cfgCopy.preOpenedRouterUs, nowUs))
					{
						cfgCopy.preOpenedRouterUs = 0u;
						if (!hasRelayEp && cfgCopy.listenPort != 0u && !NatTraversal::IsNatTraversalEnvDisabled())
						{
							wiiunet::udp::ensure_wsa();
							wiiunet::udp::UdpSock punchSock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
							if (punchSock != wiiunet::udp::kBadSock)
							{
								const bool useLoopbackBind = ParseEnvBool4Glory("LOOPBACK_BIND", false);
								sockaddr_in bindAddr{};
								bindAddr.sin_family = AF_INET;
								bindAddr.sin_addr.s_addr = htonl(useLoopbackBind ? INADDR_LOOPBACK : INADDR_ANY);
								bindAddr.sin_port = htons(cfgCopy.listenPort);
								if (::bind(punchSock, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) == 0)
								{
									size_t refreshed = 0u;
									auto tryOpen = [&](const std::string& host, uint16_t port) {
										if (host.empty() || port == 0u)
											return;
										const uint32_t ipBe = ParseIpv4BeString(host);
										if (ipBe == 0u ||
										    !wiiunet::is_valid_unicast_ipv4_addr(ipBe) ||
										    wiiunet::is_loopback_ipv4_addr(ipBe) ||
										    wiiunet::is_rfc1918_lan_ipv4_addr(ipBe))
											return;
										if (cfgCopy.mmObservedIpv4Be != 0u && ipBe == cfgCopy.mmObservedIpv4Be)
											return;
										sockaddr_in dst{};
										dst.sin_family = AF_INET;
										dst.sin_addr.s_addr = ipBe;
										dst.sin_port = htons(port);
										if (wiiunet::udp::send_ttl_router_opener(punchSock, dst, wiiunet::kRouterOpenerTtl))
											++refreshed;
									};
									for (const auto& t : cfgCopy.relayPeerTargets)
									{
										if (t.slot != cfgCopy.localSlot)
											tryOpen(t.external_host, t.external_port);
									}
									if (refreshed == 0u)
									{
										for (const auto& ep : cfgCopy.peers)
										{
											if (ep.slot != cfgCopy.localSlot)
												tryOpen(ep.host, ep.port);
										}
									}
									if (refreshed > 0u)
									{
										cfgCopy.preOpenedRouterUs = wiiunet::udp::steady_now_us();
										EmitLog("[4GloryNet] Refreshed local router pinhole (TTL=2) on port " +
											std::to_string(cfgCopy.listenPort) + " toward " +
											std::to_string(refreshed) + " direct WAN peer(s)");
									}
								}
								wiiunet::udp::close_sock(punchSock);
							}
						}
					}
				}
			}
			if (cfgCopy.peerFirstHoldback && !cfgCopy.relayOnly)
			{
				EmitLog("[4GloryNet] ConnectOrder: holding outbound direct IPv4 punches up to " +
					std::to_string(cfgCopy.peerFirstWaitMs) + "ms so peer initiates first");
			}
			std::string err;
			// Do NOT publish session readiness until pre-match RTT/jitter probing, auto-delay
			// selection, and initial setup signals complete so emulation/overlay threads never
			// race m_asyncConnectThread on mutex-less m_session / m_transport.
			if (!m_adapter.Start(cfgCopy, err, /*publishReady=*/false, attemptGen))
			{
				{
					std::lock_guard lk(m_mtx);
					RecordDirectConnectOutcomesLocked(/*allowFailureOnElapsed=*/true);
				}
				EmitLog("WiiuNet pre-match connect failed: " + err);
				return false;
			}
			// Measure real 2-leg peer RTT AND jitter right after handshake (BEFORE Frame 0 starts!)
			// so Auto Input Delay locks to the true P95 effective RTT (rtt + 2 * jitter).
			const uint16_t relayLegRttMs = m_adapter.RelayActive() ? m_adapter.ActiveRelayRttMs() : 0xFFFFu;
			const uint32_t preMatchRttWaitMs = NatTraversal::ComputePreMatchRttWaitMs(relayLegRttMs);
			float preMatchJitter = 0.0f;
			const float preMatchRtt = m_adapter.MeasurePreMatchRttAndJitterMs(preMatchRttWaitMs, preMatchJitter);
			if (m_adapter.IsAttemptCanceled(attemptGen))
			{
				m_adapter.Shutdown(/*sendDisconnectBurst=*/true);
				EmitLog("WiiuNet pre-match connect canceled during RTT probe");
				return false;
			}
			int appliedDelay = cfgCopy.localDelay;
			float appliedRtt = 0.0f;
			float appliedJitter = 0.0f;
			float appliedRetainedJitter = 0.0f;
			bool logAutoDelay = false;
			AutoDelayProfile appliedProfile = AutoDelayProfile::Normal;
			{
				std::lock_guard lk(m_mtx);
				// Short pre-match probes NEVER overwrite or decay cross-game peer RTT/jitter history!
				const auto est = ObservePeerProbeLocked(preMatchRtt, preMatchJitter);
				if (preMatchRtt > 0.0f && std::isfinite(preMatchRtt))
				{
					m_lastMeasuredPeerRttMs = preMatchRtt;
					m_lastLiveRttForSummaryMs = preMatchRtt;
				}
				if (preMatchJitter > 0.0f && std::isfinite(preMatchJitter))
				{
					m_lastMeasuredPeerJitterMs = preMatchJitter;
					m_matchPeakJitterMs = std::max(m_matchPeakJitterMs, preMatchJitter);
				}
				const float effectiveRtt = est.effectiveRttMs;
				const float effectiveJitter = est.effectiveJitterMs;
				if (effectiveRtt > 0.0f)
				{
					const int beforeDelay = m_cfg.localDelay;
					ApplyAutoDelayIfReadyLocked(effectiveRtt, effectiveJitter);
					if (!m_userDelayOverridden && m_delayPolicy.mode == DelayMode::Auto)
					{
						appliedDelay = m_cfg.localDelay;
						appliedRtt = effectiveRtt;
						appliedJitter = effectiveJitter;
						appliedRetainedJitter = est.retainedJitterMs;
						appliedProfile = m_delayPolicy.profile;
						logAutoDelay = (m_cfg.localDelay != beforeDelay || m_autoDelayAppliedForMatch);
					}
				}
				if (!m_cfg.relayOnly)
				{
					for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
					{
						if (s == m_cfg.localSlot)
							continue;
						const auto route = m_adapter.PeerRoute(s);
						if (route == wiiunet::RelayRouteKind::kDirectP2P ||
						    route == wiiunet::RelayRouteKind::kDirectIPv6)
						{
							m_directConnectSucceededMask |= static_cast<uint8_t>(1u << s);
							if (!m_remotePeerKeys[static_cast<size_t>(s)].empty())
								NatTraversal::GlobalNatTraversal().NoteDirectConnectOutcome(
									m_remotePeerKeys[static_cast<size_t>(s)], true);
						}
					}
				}
				const int peerSlot = PickWorstRoutePeerSlot(m_adapter, m_cfg);
				const auto route = m_adapter.PeerRoute(peerSlot);
				if (m_adapter.RelayActive())
				{
					switch (route)
					{
					case wiiunet::RelayRouteKind::kDirectP2P:     m_lastLiveRouteForSummary = "direct-v4"; break;
					case wiiunet::RelayRouteKind::kDirectIPv6:    m_lastLiveRouteForSummary = "direct-v6"; break;
					case wiiunet::RelayRouteKind::kRegionalRelay: m_lastLiveRouteForSummary = "relay"; break;
					default:                                      break;
					}
				}
				else
				{
					m_lastLiveRouteForSummary = "direct-udp";
				}
				m_summaryLoggedForMatch.store(false, std::memory_order_release);
			}
			if (logAutoDelay)
			{
				char buf[256]{};
				const float effRtt = ComputeEffectiveRttMs(appliedRtt, appliedJitter);
				std::snprintf(buf, sizeof(buf),
					"[4GloryNet] Auto input delay resolved pre-Frame-0: delay=%df (rtt=%.1fms, jitter=%.1fms, histJit=%.1fms, eff=%.1fms, profile=%s)",
					appliedDelay, static_cast<double>(appliedRtt), static_cast<double>(appliedJitter),
					static_cast<double>(appliedRetainedJitter), static_cast<double>(effRtt),
					AutoDelayProfileName(appliedProfile));
				EmitLog(buf);
			}
			m_savedFrame0 = false;
			ResetChecksumRing();
			MaybeEmitRouteDiagnostic(m_adapter, cfgCopy, PeerRttMs(), &m_everSwitchedToDirect);
			if (IsLocalChatDisabled())
			{
				const uint8_t flag[1] = { 1u };
				(void)m_adapter.SendGameSetupAction(
					kSetupActionChatDisabled, 0xFFu, std::span<const uint8_t>(flag, 1u),
					0u, Rollback::WiiuNetAdapter::NowUs());
			}
			if (m_adapter.IsAttemptCanceled(attemptGen))
			{
				m_adapter.Shutdown(/*sendDisconnectBurst=*/true);
				return false;
			}
			m_adapter.PublishSessionReady();
			return true;
		}

		void WiiuNetCoreTransport::DisconnectHandover(bool sendDisconnectBurst) noexcept
		{
			CancelPreMatchAsync();
			std::lock_guard lk(m_mtx);
			RecordDirectConnectOutcomesLocked(/*allowFailureOnElapsed=*/false);
			// Fold completed match RTT & peak/final jitter into cross-game peer history before shutdown.
			const float liveRtt = SampleLivePeerRttMsLocked();
			const float finalRtt = (liveRtt > 0.0f && std::isfinite(liveRtt)) ? liveRtt : m_lastMeasuredPeerRttMs;
			const float liveJitter = SampleLivePeerJitterMsLocked();
			const float finalJitter = (liveJitter > 0.0f && std::isfinite(liveJitter)) ? liveJitter : m_lastMeasuredPeerJitterMs;
			RecordPeerMatchQualityLocked(finalRtt, finalJitter, m_matchPeakJitterMs);
			m_lastMeasuredPeerRttMs = 0.0f;
			m_lastMeasuredPeerJitterMs = 0.0f;
			m_matchPeakJitterMs = 0.0f;
			m_matchSteadyJitterMs = 0.0f;
			m_healthyMatchSamples = 0u;
			m_matchQualityRecordedForMatch = false;
			m_autoDelayAppliedForMatch = false;
			m_configured.store(false, std::memory_order_release);
			m_savedFrame0 = false;
			ResetChecksumRing();
			g_routeLogTracker.Reset();
			m_adapter.Shutdown(sendDisconnectBurst);
		}

		void WiiuNetCoreTransport::NoteMeasuredPeerRttMs(const std::string& peerKey, float rttMs) noexcept
		{
			if (peerKey.empty() || !(rttMs > 0.0f) || !std::isfinite(rttMs))
				return;
			std::lock_guard lk(m_mtx);
			if (m_peerQualityCacheByKey.size() >= 64u && m_peerQualityCacheByKey.find(peerKey) == m_peerQualityCacheByKey.end())
				m_peerQualityCacheByKey.erase(m_peerQualityCacheByKey.begin());
			m_peerQualityCacheByKey[peerKey].SeedRtt(rttMs);
		}

		void WiiuNetCoreTransport::SetLocalAppBlob(const uint8_t* data, size_t len) noexcept
		{
			std::lock_guard lk(m_mtx);
			m_pendingLocalAppBlob.clear();
			if (data && len > 0u)
				(void)m_pendingLocalAppBlob.assign(data, len);
			m_cfg.localAppBlob = m_pendingLocalAppBlob;
		}

		bool WiiuNetCoreTransport::GetPeerAppBlob(int slot, std::vector<uint8_t>& out) const noexcept
		{
			out.clear();
			const auto& blob = m_adapter.PeerAppBlob(slot);
			if (blob.empty())
				return false;
			out.assign(blob.data.data(), blob.data.data() + blob.size());
			return true;
		}

		void WiiuNetCoreTransport::SetGuestMemReader(GuestMemReadFn reader) noexcept
		{
			m_guestMemReader.store(reader, std::memory_order_release);
		}

		void WiiuNetCoreTransport::SetLocalGcPortResolver(LocalGcPortResolverFn resolver) noexcept
		{
			m_localGcPortResolver.store(resolver, std::memory_order_release);
			const int envGcPort = ReadEnvLocalGcPortOverride();
			m_envGcPortOverride.store(envGcPort, std::memory_order_release);
			if (envGcPort >= 0)
				m_gcLocalPort.store(static_cast<uint32_t>(envGcPort), std::memory_order_release);
			else if (resolver)
				m_gcLocalPort.store(resolver() & kMaxLocalGcPortIndex, std::memory_order_release);
		}

		void WiiuNetCoreTransport::SetLocalGcPort(uint32_t port) noexcept
		{
			m_gcLocalPort.store(port & kMaxLocalGcPortIndex, std::memory_order_release);
		}

		void SetLocalGcPortResolver(LocalGcPortResolverFn resolver) noexcept
		{
			g_transport.SetLocalGcPortResolver(resolver);
		}

		void SetLocalGcPort(uint32_t port) noexcept
		{
			g_transport.SetLocalGcPort(port);
		}

		void WiiuNetCoreTransport::ResetChecksumRing() noexcept
		{
			for (auto& e : m_pendingChecksums)
				e = PendingCrossplayChecksum{};
			for (auto& e : m_submittedDigests)
				e = PendingCrossplayChecksum{};
			m_desyncLogged.store(false, std::memory_order_release);
			m_lastSubmittedChecksumFrame = -1;
			m_burstEndFrame = -1;
		}

		void WiiuNetCoreTransport::MaybeLogDesync() const noexcept
		{
			const auto& di = m_adapter.Desync();
			if (!di.detected)
				return;
			if (m_desyncLogged.exchange(true, std::memory_order_acq_rel))
				return;
			char buf[512]{};
			const auto& rec = m_submittedDigests[static_cast<size_t>(di.frame) & 255u];
			if (rec.hasDigest && rec.frame == di.frame)
			{
				const auto& d = rec.digest;
				if ((d.active_fighter_mask & 0xF0u) != 0u)
				{
					std::snprintf(
						buf, sizeof(buf),
						"[WiiuNet] DESYNC DETECTED frame=%d peer=%d localHash=0x%016llx remoteHash=0x%016llx "
						"localCrc=0x%08x remoteCrc=0x%08x rng=0x%08x glob=0x%08x slots=%u mask=0x%02x "
						"f0=0x%08x f1=0x%08x f2=0x%08x f3=0x%08x f4=0x%08x f5=0x%08x f6=0x%08x f7=0x%08x",
						di.frame, di.peer_slot,
						static_cast<unsigned long long>(di.local_hash),
						static_cast<unsigned long long>(di.remote_hash),
						di.local_gameplay_crc, di.remote_gameplay_crc,
						d.rng_crc, d.global_crc,
						static_cast<unsigned>(d.slot_count),
						static_cast<unsigned>(d.active_fighter_mask),
						d.fighters_crc[0], d.fighters_crc[1], d.fighters_crc[2], d.fighters_crc[3],
						d.fighters_crc[4], d.fighters_crc[5], d.fighters_crc[6], d.fighters_crc[7]);
				}
				else
				{
					std::snprintf(
						buf, sizeof(buf),
						"[WiiuNet] DESYNC DETECTED frame=%d peer=%d localHash=0x%016llx remoteHash=0x%016llx "
						"localCrc=0x%08x remoteCrc=0x%08x rng=0x%08x glob=0x%08x slots=%u mask=0x%02x "
						"f0=0x%08x f1=0x%08x f2=0x%08x f3=0x%08x",
						di.frame, di.peer_slot,
						static_cast<unsigned long long>(di.local_hash),
						static_cast<unsigned long long>(di.remote_hash),
						di.local_gameplay_crc, di.remote_gameplay_crc,
						d.rng_crc, d.global_crc,
						static_cast<unsigned>(d.slot_count),
						static_cast<unsigned>(d.active_fighter_mask),
						d.fighters_crc[0], d.fighters_crc[1], d.fighters_crc[2], d.fighters_crc[3]);
				}
			}
			else
			{
				std::snprintf(
					buf, sizeof(buf),
					"[WiiuNet] DESYNC DETECTED frame=%d peer=%d localHash=0x%016llx remoteHash=0x%016llx "
					"localCrc=0x%08x remoteCrc=0x%08x",
					di.frame, di.peer_slot,
					static_cast<unsigned long long>(di.local_hash),
					static_cast<unsigned long long>(di.remote_hash),
					di.local_gameplay_crc, di.remote_gameplay_crc);
			}
			EmitLog(buf);
		}

		void WiiuNetCoreTransport::InvalidateChecksumsFrom(int32_t fromFrame) noexcept
		{
			if (fromFrame < 0)
				return;
			for (auto& e : m_pendingChecksums)
			{
				if (e.valid && e.frame >= fromFrame)
					e.valid = false;
			}
		}

		void WiiuNetCoreTransport::FlushConfirmedChecksums(int32_t maxSafeFrame, uint64_t nowUs) noexcept
		{
			if (!m_adapter.IsConnected() || maxSafeFrame < 0)
				return;
			// Defense-in-depth: single acquire load of the packed (confirmed, pendingRollbackTarget)
			// pair so Core 0 can never observe a torn pair where a newer confirmed frame is read
			// alongside a stale pendingRollbackTarget == -1 from before the same PollNetwork() tick.
			const Rollback::CachedSessionFrames snap = m_adapter.SessionFrameSnapshot();
			const int32_t confirmed = Rollback::ComputeSafeChecksumFlushCeiling(maxSafeFrame, snap);
			if (confirmed < 0 || confirmed <= m_lastSubmittedChecksumFrame)
				return;
			int32_t start = m_lastSubmittedChecksumFrame + 1;
			if (start < 0)
				start = 0;
			const int32_t ringSize = static_cast<int32_t>(m_pendingChecksums.size());
			if (confirmed - start >= ringSize)
				start = confirmed - ringSize + 1;
			for (int32_t f = start; f <= confirmed; ++f)
			{
				auto& slot = m_pendingChecksums[static_cast<size_t>(f) & 255u];
				if (slot.valid && slot.frame == f)
				{
					m_submittedDigests[static_cast<size_t>(f) & 255u] = slot;
					m_adapter.SubmitFrameChecksum(f, slot.stateHash, slot.gameplayCrc, nowUs);
					slot.valid = false;
					m_lastSubmittedChecksumFrame = f;
				}
				else if (f < confirmed - 32)
				{
					m_lastSubmittedChecksumFrame = f;
				}
				else
				{
					break;
				}
			}
		}

		bool WiiuNetCoreTransport::ResetForNextMatch(uint32_t nextMatchIndex,
		                                             uint64_t nextMatchSeed,
		                                             bool isSaltyRunback,
		                                             const std::array<uint8_t, 8>* nextSlotPadTypes,
		                                             std::optional<uint8_t> nextGcSlotMask)
		{
			m_savedFrame0 = false;
			m_summaryLoggedForMatch.store(false, std::memory_order_release);
			m_everSwitchedToDirect.store(false, std::memory_order_release);
			ResetChecksumRing();
			std::array<uint8_t, 8> refreshedPadTypes{};
			uint8_t refreshedGcMask = 0u;
			{
				std::lock_guard lk(m_mtx);
				m_matchBaselineRelayRxPackets = m_adapter.RelayStats().relay_rx_packets;
				RecordDirectConnectOutcomesLocked(/*allowFailureOnElapsed=*/false);
				const float liveRtt = SampleLivePeerRttMsLocked();
				const float liveJitter = SampleLivePeerJitterMsLocked();
				const float finalRtt = (liveRtt > 0.0f && std::isfinite(liveRtt)) ? liveRtt : m_lastMeasuredPeerRttMs;
				const float finalJitter = (liveJitter > 0.0f && std::isfinite(liveJitter)) ? liveJitter : m_lastMeasuredPeerJitterMs;
				if (liveRtt > 0.0f && std::isfinite(liveRtt))
				{
					m_lastMeasuredPeerRttMs = liveRtt;
					m_lastLiveRttForSummaryMs = liveRtt;
				}
				if (liveJitter > 0.0f && std::isfinite(liveJitter))
					m_lastMeasuredPeerJitterMs = liveJitter;
				RecordPeerMatchQualityLocked(finalRtt, finalJitter, m_matchPeakJitterMs);
				m_matchPeakJitterMs = 0.0f;
				m_matchSteadyJitterMs = 0.0f;
				m_healthyMatchSamples = 0u;
				m_matchQualityRecordedForMatch = false;
				const auto est = ResolvePeerQualityLocked(m_lastMeasuredPeerRttMs, m_lastMeasuredPeerJitterMs);
				if (!m_userDelayOverridden)
				{
					m_cfg.localDelay = ComputeEffectiveLocalDelay(
						m_delayPolicy.mode, m_delayPolicy.profile, m_delayPolicy.fixedFrames,
						est.effectiveRttMs, est.effectiveJitterMs, m_lastMmDefaultDelay, m_cfg.numPlayers);
				}
				if (nextSlotPadTypes != nullptr)
				{
					m_cfg.slotPadTypes = *nextSlotPadTypes;
					Rollback::SetActiveRollbackSlotPadTypes(m_activeSlotMask, m_cfg.slotPadTypes);
				}
				else if (Rollback::GetActiveRollbackKpadHumanMask() != 0u)
				{
					m_cfg.slotPadTypes = Rollback::GetActiveRollbackSlotPadTypes();
				}
				if (nextGcSlotMask.has_value())
				{
					m_gcSlotMask = *nextGcSlotMask;
				}
				else if (nextSlotPadTypes != nullptr || Rollback::GetActiveRollbackKpadHumanMask() != 0u)
				{
					uint8_t derivedGcMask = 0u;
					for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
					{
						if (!Rollback::IsNativeKpadPadType(m_cfg.slotPadTypes[static_cast<size_t>(s)]))
							derivedGcMask |= static_cast<uint8_t>(1u << s);
					}
					m_gcSlotMask = derivedGcMask;
				}
				m_cfg.gcMode = (m_gcSlotMask != 0u);
				refreshedPadTypes = m_cfg.slotPadTypes;
				refreshedGcMask = m_gcSlotMask;
				(void)m_adapter.UpdateLocalDelayBeforeStart(m_cfg.localDelay);
				m_autoDelayAppliedForMatch = (est.effectiveRttMs > 0.0f);
			}
			return m_adapter.ResetForNextMatchPreserveTransport(
				nextMatchIndex, nextMatchSeed, isSaltyRunback, &refreshedPadTypes, refreshedGcMask);
		}

		std::array<uint8_t, 8> WiiuNetCoreTransport::ConfiguredSlotPadTypes() const noexcept
		{
			std::lock_guard lk(m_mtx);
			return m_cfg.slotPadTypes;
		}

		uint8_t WiiuNetCoreTransport::ConfiguredGcSlotMask() const noexcept
		{
			std::lock_guard lk(m_mtx);
			return m_gcSlotMask;
		}

		bool WiiuNetCoreTransport::SendSetupAction(uint8_t actionKind, uint8_t targetSlot,
		                                           std::span<const uint8_t> payload, uint32_t matchIndex)
		{
			if (!m_adapter.IsConnected())
				return false;
			return m_adapter.SendGameSetupAction(
				actionKind, targetSlot, payload, matchIndex, Rollback::WiiuNetAdapter::NowUs());
		}

		size_t WiiuNetCoreTransport::DrainSetupActionsRaw(
			std::vector<smash4_online::ReceivedSetupAction>& out,
			std::vector<PeerChatDisabledSignal>& chatSignalsOut)
		{
			if (!m_adapter.IsConnected())
				return 0u;
			std::vector<Rollback::ReceivedSetupAction> raw;
			(void)m_adapter.DrainReceivedSetupActions(raw);
			std::string remoteNameFallback;
			{
				std::lock_guard lk(m_mtx);
				remoteNameFallback = m_remoteName;
			}
			out.reserve(out.size() + raw.size());
			size_t forwarded = 0u;
			for (const auto& a : raw)
			{
				if (a.actionKind == kSetupActionChatDisabled)
				{
					PeerChatDisabledSignal sig{};
					sig.slot = static_cast<int>(a.fromSlot);
					sig.peerName = remoteNameFallback;
					sig.disabled = (a.payloadLen > 0u && a.payload[0] != 0u);
					chatSignalsOut.push_back(std::move(sig));
					continue;
				}
				smash4_online::ReceivedSetupAction dst{};
				dst.from_slot = a.fromSlot;
				dst.action_kind = a.actionKind;
				dst.target_slot = a.targetSlot;
				dst.match_index = a.matchIndex;
				dst.payload.assign(a.payload.data(), a.payload.data() + a.payloadLen);
				out.push_back(std::move(dst));
				++forwarded;
			}
			return forwarded;
		}

		size_t WiiuNetCoreTransport::DrainSetupActions(std::vector<smash4_online::ReceivedSetupAction>& out)
		{
			std::vector<PeerChatDisabledSignal> chatSignals;
			const size_t forwarded = DrainSetupActionsRaw(out, chatSignals);
			for (const auto& sig : chatSignals)
				OnPeerChatDisabledSignal(sig.slot, sig.peerName, sig.disabled);
			return forwarded;
		}

		size_t WiiuNetCoreTransport::DrainSetupActionsLocked(std::vector<smash4_online::ReceivedSetupAction>& out)
		{
			// Precondition: caller already holds Detail::g_mtx.
			std::vector<PeerChatDisabledSignal> chatSignals;
			const size_t forwarded = DrainSetupActionsRaw(out, chatSignals);
			for (const auto& sig : chatSignals)
				Detail::OnPeerChatDisabledSignalLocked(sig.slot, sig.peerName, sig.disabled);
			return forwarded;
		}

		uint16_t WiiuNetCoreTransport::BoundPort() const noexcept
		{
			return m_adapter.BoundPort();
		}

		// ---- Rollback::ITransportAdapter ----
		bool WiiuNetCoreTransport::IsConfigured() const { return m_configured.load(std::memory_order_acquire); }
		bool WiiuNetCoreTransport::IsConnected() const { return m_adapter.IsConnected(); }
		bool WiiuNetCoreTransport::HasPeerDisconnected() const { return m_adapter.IsDisconnected(); }
		int WiiuNetCoreTransport::LocalPlayer() const { return m_cfg.localSlot; }
		int WiiuNetCoreTransport::NumPlayers() const { return m_cfg.numPlayers; }
		uint8_t WiiuNetCoreTransport::ActiveSlotMask() const { return m_activeSlotMask; }
		bool WiiuNetCoreTransport::IsGCMode() const { return m_cfg.gcMode; }
		uint8_t WiiuNetCoreTransport::GcSlotMask() const { return m_gcSlotMask; }
		uint32_t WiiuNetCoreTransport::GcLocalPort() const
		{
			const int envPort = m_envGcPortOverride.load(std::memory_order_acquire);
			if (envPort >= 0)
				return static_cast<uint32_t>(std::min<int>(envPort, static_cast<int>(kMaxLocalGcPortIndex)));
			if (const LocalGcPortResolverFn fn = m_localGcPortResolver.load(std::memory_order_acquire))
			{
				const uint32_t resolved = fn() & kMaxLocalGcPortIndex;
				m_gcLocalPort.store(resolved, std::memory_order_release);
				return resolved;
			}
			return m_gcLocalPort.load(std::memory_order_acquire) & kMaxLocalGcPortIndex;
		}

		void WiiuNetCoreTransport::SetGcLocalPort(uint32_t port) noexcept
		{
			m_gcLocalPort.store(port & kMaxLocalGcPortIndex, std::memory_order_release);
		}

		int WiiuNetCoreTransport::InputDelay() const
		{
			if (m_adapter.IsConnected())
				return m_adapter.EffectiveLocalDelay();
			std::lock_guard lk(m_mtx);
			return m_cfg.localDelay;
		}

		void WiiuNetCoreTransport::SetInputDelay(int delay)
		{
			int prevDelay = 0;
			int clamped = 0;
			bool logChange = false;
			{
				std::lock_guard lk(m_mtx);
				clamped = std::clamp(delay, kMinInputDelayFrames, kMaxInputDelayFrames);
				prevDelay = m_adapter.IsConnected() ? m_adapter.EffectiveLocalDelay() : m_cfg.localDelay;
				m_userDelayOverridden = true;
				m_userOverrideDelayFrames = clamped;
				m_cfg.localDelay = clamped;
				if (m_adapter.ApplyLiveDelay(clamped) && m_adapter.IsConnected() && clamped != prevDelay)
					logChange = true;
			}
			if (logChange)
			{
				EmitLog("Live input delay " + std::to_string(prevDelay) + " -> " +
				        std::to_string(clamped) + "f (set)");
			}
		}

		int32_t WiiuNetCoreTransport::CurrentFrame() const
		{
			return m_adapter.IsSessionReady() ? m_adapter.CurrentFrame() : 0;
		}
		int32_t WiiuNetCoreTransport::ConfirmedFrame() const
		{
			return m_adapter.IsSessionReady() ? m_adapter.ConfirmedFrame() : -1;
		}
		uint64_t WiiuNetCoreTransport::SessionRtc() const { return 1767225600ULL; }

		bool WiiuNetCoreTransport::StartSession(uint64_t /*localRamHash*/, uint64_t /*localThrHash*/, uint64_t timeoutMs)
		{
			if (g_trainingModpackLaunch || ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
				return false;
			// If an async pre-match connect is already in flight, wait for it to finish cleanly
			// so we reuse the live connected adapter with zero double-bind.
			JoinAsyncConnectThread();
			{
				const int envGcPort = ReadEnvLocalGcPortOverride();
				m_envGcPortOverride.store(envGcPort, std::memory_order_release);
				if (envGcPort >= 0)
					m_gcLocalPort.store(static_cast<uint32_t>(envGcPort), std::memory_order_release);
				else if (const LocalGcPortResolverFn fn = m_localGcPortResolver.load(std::memory_order_acquire))
					m_gcLocalPort.store(fn() & kMaxLocalGcPortIndex, std::memory_order_release);
			}
			m_asyncConnectState.store(Rollback::PreMatchConnectState::Idle, std::memory_order_release);
			m_savedFrame0 = false;
			m_summaryLoggedForMatch.store(false, std::memory_order_release);
			ResetChecksumRing();
			if (m_adapter.IsConnected())
			{
				const auto st = m_adapter.AdapterStats();
				if (m_adapter.CurrentFrame() > 0 || st.framesSimulated > 0u || m_adapter.IsDisconnected())
				{
					const uint32_t nextIdx = m_adapter.MatchIndex() + 1u;
					uint64_t nextSeed = 0u;
					{
						std::lock_guard lk(m_mtx);
						nextSeed = m_cfg.localSessionSeed + 0x9E3779B97F4A7C15ULL;
					}
					if (!ResetForNextMatch(nextIdx, nextSeed, /*isSaltyRunback=*/true))
						return false;
				}
				{
					std::lock_guard lk(m_mtx);
					const float liveRtt = SampleLivePeerRttMsLocked();
					const float liveJitter = SampleLivePeerJitterMsLocked();
					if (liveRtt > 0.0f && std::isfinite(liveRtt))
					{
						m_lastMeasuredPeerRttMs = liveRtt;
						m_lastLiveRttForSummaryMs = liveRtt;
					}
					if (liveJitter > 0.0f && std::isfinite(liveJitter))
					{
						m_lastMeasuredPeerJitterMs = liveJitter;
						m_matchPeakJitterMs = std::max(m_matchPeakJitterMs, liveJitter);
					}
					const auto est = ObservePeerProbeLocked(liveRtt, liveJitter);
					if (est.effectiveRttMs > 0.0f && !m_autoDelayAppliedForMatch)
						ApplyAutoDelayIfReadyLocked(est.effectiveRttMs, est.effectiveJitterMs);
				}
				m_adapter.PreparePreservedTransportForFrame0();
				return true;
			}
			if (!ConnectPreMatch(timeoutMs))
				return false;
			m_adapter.ArmFrame0ReadyBarrier();
			return true;
		}

		void WiiuNetCoreTransport::StopSession(bool preserveTransport, bool sendDisconnectBurst)
		{
			if (!preserveTransport)
				CancelPreMatchAsync(sendDisconnectBurst);
			std::lock_guard lk(m_mtx);
			m_savedFrame0 = false;
			ResetChecksumRing();
			if (!preserveTransport)
			{
				RecordDirectConnectOutcomesLocked(/*allowFailureOnElapsed=*/false);
				const float liveRtt = SampleLivePeerRttMsLocked();
				const float finalRtt = (liveRtt > 0.0f && std::isfinite(liveRtt)) ? liveRtt : m_lastMeasuredPeerRttMs;
				const float liveJitter = SampleLivePeerJitterMsLocked();
				const float finalJitter = (liveJitter > 0.0f && std::isfinite(liveJitter)) ? liveJitter : m_lastMeasuredPeerJitterMs;
				RecordPeerMatchQualityLocked(finalRtt, finalJitter, m_matchPeakJitterMs);
				m_matchPeakJitterMs = 0.0f;
				m_matchSteadyJitterMs = 0.0f;
				m_healthyMatchSamples = 0u;
				m_configured.store(false, std::memory_order_release);
				m_adapter.Shutdown(sendDisconnectBurst);
			}
			else
			{
				// Pause LoopWatch while sitting on CSS/SSS between preserved-transport rematches
				// so RelayClient's background watchdog never logs phantom menu stall reports (#420),
				// and widen RelayClient's direct-to-relay failover grace across Game 1 -> Game 2 load pauses.
				m_adapter.DisarmLoopWatch();
				m_adapter.SetMenuLoadGrace(true);
			}
		}

		bool WiiuNetCoreTransport::LastMatchSucceededOnDirect() const noexcept
		{
			std::lock_guard lk(m_mtx);
			return m_lastLiveRouteForSummary == "direct-v4" ||
			       m_lastLiveRouteForSummary == "direct-v6";
		}

		void WiiuNetCoreTransport::PollNetwork()
		{
			if (!m_adapter.IsConnected())
				return;
			const uint64_t nowUs = Rollback::WiiuNetAdapter::NowUs();
			m_adapter.PollNetwork(nowUs);
			std::string stallLog;
			if (m_adapter.ConsumeLoopWatchStallLog(nowUs, stallLog))
				EmitLog(stallLog);
			MaybeLogDesync();
			bool needRouteLog = false;
			Rollback::WiiuNetConfig cfgCopy{};
			float logRtt = 0.0f;
			{
				std::lock_guard lk(m_mtx);
				RecordDirectConnectOutcomesLocked(/*allowFailureOnElapsed=*/false);
				const float liveRtt = SampleLivePeerRttMsLocked();
				const float liveJitter = SampleLivePeerJitterMsLocked();
				const bool linkHealthyNow = !m_adapter.IsDisconnected() && !m_adapter.Desync().detected;
				if (linkHealthyNow && liveJitter > 0.0f && std::isfinite(liveJitter))
				{
					m_lastMeasuredPeerJitterMs = liveJitter;
					// Track steady-state EWMA jitter on healthy gameplay frames only so disconnect
					// timeouts or desync stalls never poison cross-game auto-delay history.
					if (m_adapter.CurrentFrame() > 0)
					{
						m_matchSteadyJitterMs = PeerLinkQualityState::UpdateSteadyJitterEwma(
							m_matchSteadyJitterMs, liveJitter, m_healthyMatchSamples);
					}
					if (liveJitter > m_matchPeakJitterMs)
						m_matchPeakJitterMs = liveJitter;
				}
				if (liveRtt > 0.0f && std::isfinite(liveRtt))
				{
					m_lastMeasuredPeerRttMs = liveRtt;
					m_lastLiveRttForSummaryMs = liveRtt;
					if (!m_autoDelayAppliedForMatch && !m_userDelayOverridden &&
					    m_delayPolicy.mode == DelayMode::Auto && m_adapter.CurrentFrame() <= 0)
					{
						const auto est = ObservePeerProbeLocked(liveRtt, liveJitter);
						const int nextDelay = ComputeEffectiveLocalDelay(
							DelayMode::Auto, m_delayPolicy.profile, m_delayPolicy.fixedFrames,
							est.effectiveRttMs, est.effectiveJitterMs, m_lastMmDefaultDelay, m_cfg.numPlayers);
						m_autoDelayAppliedForMatch = true;
						if (nextDelay != m_cfg.localDelay && m_adapter.UpdateLocalDelayBeforeStart(nextDelay))
							m_cfg.localDelay = nextDelay;
					}
				}
				const int peerSlot = PickWorstRoutePeerSlot(m_adapter, m_cfg);
				const auto curRoute = m_adapter.PeerRoute(peerSlot);
				if (m_adapter.RelayActive())
				{
					const uint64_t totalRelayRx = m_adapter.RelayStats().relay_rx_packets;
					const uint64_t matchRelayRx = (totalRelayRx >= m_matchBaselineRelayRxPackets)
						? (totalRelayRx - m_matchBaselineRelayRxPackets)
						: totalRelayRx;
					switch (curRoute)
					{
					case wiiunet::RelayRouteKind::kDirectP2P:     m_lastLiveRouteForSummary = "direct-v4"; break;
					case wiiunet::RelayRouteKind::kDirectIPv6:    m_lastLiveRouteForSummary = "direct-v6"; break;
					case wiiunet::RelayRouteKind::kRegionalRelay:
						if (!NatTraversal::ShouldPreserveDirectRouteOnDeadPeerFailover(
								m_lastLiveRouteForSummary, curRoute, matchRelayRx))
						{
							m_lastLiveRouteForSummary = "relay";
						}
						break;
					default:                                      break;
					}
				}
				if (!m_cfg.relayOnly)
				{
					for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
					{
						if (s == m_cfg.localSlot)
							continue;
						const uint8_t bit = static_cast<uint8_t>(1u << s);
						if ((m_directConnectSucceededMask & bit) == 0u)
						{
							const auto r = m_adapter.PeerRoute(s);
							if (r == wiiunet::RelayRouteKind::kDirectP2P ||
							    r == wiiunet::RelayRouteKind::kDirectIPv6)
							{
								m_directConnectSucceededMask |= bit;
								if (!m_remotePeerKeys[static_cast<size_t>(s)].empty())
									NatTraversal::GlobalNatTraversal().NoteDirectConnectOutcome(
										m_remotePeerKeys[static_cast<size_t>(s)], true);
							}
						}
					}
				}
				if (curRoute != wiiunet::RelayRouteKind::kUnconnected &&
				    curRoute != g_routeLogTracker.LastLoggedRoute())
				{
					needRouteLog = true;
					cfgCopy = m_cfg;
					logRtt = (liveRtt > 0.0f && std::isfinite(liveRtt)) ? liveRtt : m_lastMeasuredPeerRttMs;
				}
			}
			if (needRouteLog)
				MaybeEmitRouteDiagnostic(m_adapter, cfgCopy, logRtt, &m_everSwitchedToDirect);
		}

		bool WiiuNetCoreTransport::StepSession(
			const Rollback::PadInput& localInput,
			const std::function<void(int32_t frame, uint32_t* checksumOut)>& onSave,
			const std::function<bool(int32_t frame)>& onLoad,
			std::vector<Rollback::GekkoAdvanceOp>& outOps)
		{
			if (m_adapter.IsDisconnected())
			{
				outOps.clear();
				return false;
			}
			if (!m_savedFrame0 && onSave)
			{
				m_savedFrame0 = true;
				onSave(0, nullptr);
			}
			outOps.clear();
			m_scratchOps.clear();
			const uint64_t nowUs = Rollback::WiiuNetAdapter::NowUs();
			if (!m_adapter.StepSession(localInput, nowUs, onLoad, m_scratchOps, true))
				return false;
			// Edge-triggered mid-match route transition check (single atomic compare on steady state)
			// so Relay -> Direct (switched=1) upgrades are logged even though PaceAndSampleSubframe
			// bypasses RollbackNet::PollNetwork().
			if (m_adapter.IsConnected())
			{
				const int peerSlot = PickWorstRoutePeerSlot(m_adapter, m_cfg);
				const auto curRoute = m_adapter.PeerRoute(peerSlot);
				if (curRoute != wiiunet::RelayRouteKind::kUnconnected &&
				    curRoute != g_routeLogTracker.LastLoggedRoute())
				{
					Rollback::WiiuNetConfig cfgCopy{};
					float logRtt = 0.0f;
					{
						std::lock_guard lk(m_mtx);
						const float liveRtt = SampleLivePeerRttMsLocked();
						if (liveRtt > 0.0f && std::isfinite(liveRtt))
							m_lastMeasuredPeerRttMs = liveRtt;
						cfgCopy = m_cfg;
						logRtt = m_lastMeasuredPeerRttMs;
					}
					MaybeEmitRouteDiagnostic(m_adapter, cfgCopy, logRtt, &m_everSwitchedToDirect);
				}
			}
			if (!m_scratchOps.empty())
			{
				const int32_t firstFrame = m_scratchOps.front().frame;
				m_burstEndFrame = m_scratchOps.back().frame;
				if (m_scratchOps.front().rollingBack)
					InvalidateChecksumsFrom(firstFrame);
				// Every frame strictly prior to firstFrame survived plan_step without rollback.
				if (m_cfg.mode == Rollback::WiiuNetWireMode::Smash4CrossplayHpad && firstFrame > 0)
					FlushConfirmedChecksums(firstFrame - 1, nowUs);
			}
			outOps.reserve(m_scratchOps.size());
			for (const auto& wop : m_scratchOps)
			{
				Rollback::GekkoAdvanceOp op{};
				op.frame = wop.frame;
				op.rollingBack = wop.rollingBack;
				op.saveAfter = wop.saveAfter;
				op.saveFrame = wop.saveFrame;
				op.checksumOut = &m_scratchChecksum;
				op.numPlayers = wop.numPlayers;
				op.activeSlotMask = wop.activeSlotMask;
				for (int s = 0; s < Rollback::kMaxNetPlayers; ++s)
				{
					op.inputs[s] = wop.inputs[s];
					op.gcInputs[s] = wop.gcInputs[s];
				}
				outOps.push_back(op);
			}
			return !outOps.empty();
		}

		bool WiiuNetCoreTransport::TryFlushPrepaidRollback(
			const std::function<bool(int32_t frame)>& onLoad,
			std::vector<Rollback::GekkoAdvanceOp>& outOps)
		{
			outOps.clear();
			if (m_adapter.IsDisconnected())
				return false;
			m_scratchOps.clear();
			const uint64_t nowUs = Rollback::WiiuNetAdapter::NowUs();
			if (!m_adapter.TryFlushPrepaidRollback(nowUs, onLoad, m_scratchOps))
				return false;
			if (!m_scratchOps.empty())
			{
				const int32_t firstFrame = m_scratchOps.front().frame;
				m_burstEndFrame = m_scratchOps.back().frame;
				if (m_scratchOps.front().rollingBack)
					InvalidateChecksumsFrom(firstFrame);
				if (m_cfg.mode == Rollback::WiiuNetWireMode::Smash4CrossplayHpad && firstFrame > 0)
					FlushConfirmedChecksums(firstFrame - 1, nowUs);
			}
			outOps.reserve(m_scratchOps.size());
			for (const auto& wop : m_scratchOps)
			{
				Rollback::GekkoAdvanceOp op{};
				op.frame = wop.frame;
				op.rollingBack = wop.rollingBack;
				op.saveAfter = wop.saveAfter;
				op.saveFrame = wop.saveFrame;
				op.checksumOut = &m_scratchChecksum;
				op.numPlayers = wop.numPlayers;
				op.activeSlotMask = wop.activeSlotMask;
				for (int s = 0; s < Rollback::kMaxNetPlayers; ++s)
				{
					op.inputs[s] = wop.inputs[s];
					op.gcInputs[s] = wop.gcInputs[s];
				}
				outOps.push_back(op);
			}
			return !outOps.empty();
		}

		void WiiuNetCoreTransport::PaceAndSampleSubframe(uint64_t nextInputFrame,
		                                                 const std::function<Rollback::PadInput(double phase)>& sampleLocal)
		{
			m_adapter.PaceAndSampleSubframe(static_cast<int32_t>(nextInputFrame), sampleLocal);
		}

		bool WiiuNetCoreTransport::OnHardwareGcReport(uint32_t adapterIndex, uint32_t port,
		                                              const GameCube::PadStatus& status,
		                                              GameCube::Clock::time_point timestamp) noexcept
		{
			if (!m_adapter.IsEarlyHookArmed())
				return false;
			if (!IsGCMode())
				return false;
			const int localSlot = m_cfg.localSlot;
			if (localSlot < 0 || localSlot >= wiiunet::kMaxPlayers)
				return false;
			if ((m_gcSlotMask & static_cast<uint8_t>(1u << localSlot)) == 0u)
				return false;
			const uint32_t chan = adapterIndex * static_cast<uint32_t>(GameCube::kNumPorts) + port;
			// Lock-free cached port check on the 1000 Hz USB reader thread (never invoking
			// InputManager or device_connected() mutexes per USB packet).
			const int envPort = m_envGcPortOverride.load(std::memory_order_acquire);
			const uint32_t cachedLocalPort = (envPort >= 0)
				? static_cast<uint32_t>(std::min<int>(envPort, static_cast<int>(kMaxLocalGcPortIndex)))
				: (m_gcLocalPort.load(std::memory_order_acquire) & kMaxLocalGcPortIndex);
			if (chan != cachedLocalPort)
				return false;
			Rollback::PadInput sampled{};
			sampled.hasRawGC = true;
			sampled.rawGC = status;
			const int64_t tsUs = std::chrono::duration_cast<std::chrono::microseconds>(
				timestamp.time_since_epoch()).count();
			const uint64_t nowUs = (tsUs > 0) ? static_cast<uint64_t>(tsUs) : Rollback::WiiuNetAdapter::NowUs();
			return m_adapter.SubmitAsyncEarlyInput(sampled, nowUs);
		}

		bool WiiuNetCoreTransport::OnMappedSubframeReport(const Rollback::PadInput& sampled,
		                                                  GameCube::Clock::time_point timestamp) noexcept
		{
			if (!m_adapter.IsEarlyHookArmed())
				return false;
			const int64_t tsUs = std::chrono::duration_cast<std::chrono::microseconds>(
				timestamp.time_since_epoch()).count();
			const uint64_t nowUs = (tsUs > 0) ? static_cast<uint64_t>(tsUs) : Rollback::WiiuNetAdapter::NowUs();
			return m_adapter.SubmitAsyncEarlyInput(sampled, nowUs);
		}

		bool WiiuNetCoreTransport::IsPrepaidRollbackPending() const noexcept
		{
			return m_adapter.IsPrepaidRollbackPending();
		}

		bool WiiuNetCoreTransport::HasPendingPrepaidLiveWait() const noexcept
		{
			return m_adapter.HasPendingPrepaidLiveWait();
		}

		int64_t WiiuNetCoreTransport::LastPaceThrottleSlackNs() const noexcept
		{
			return m_adapter.LastPaceThrottleSlackNs();
		}

		void WiiuNetCoreTransport::NoteNonPrepaidRollbackLiveStart() noexcept
		{
			m_adapter.NoteNonPrepaidRollbackLiveStart();
		}

		bool WiiuNetCoreTransport::ShouldCaptureDeferredLocalInputNow(uint64_t* outTargetFrame) const noexcept
		{
			return m_adapter.ShouldCaptureDeferredLocalInputNow(Rollback::WiiuNetAdapter::NowUs(), outTargetFrame);
		}

		bool WiiuNetCoreTransport::CaptureDeferredLocalInput(const Rollback::PadInput& input) noexcept
		{
			return m_adapter.CaptureDeferredLocalInput(input, Rollback::WiiuNetAdapter::NowUs());
		}

		bool WiiuNetCoreTransport::TakeDeferredLocalInput(uint64_t expectedFrame, Rollback::PadInput& outInput, uint64_t* outCapturedDueUs) noexcept
		{
			return m_adapter.TakeDeferredLocalInput(expectedFrame, outInput, outCapturedDueUs);
		}

		void WiiuNetCoreTransport::OnFrameChecksum(int32_t frame, uint64_t ramHash, uint32_t gameplayCrc)
		{
			if (!m_adapter.IsConnected())
				return;
			const uint64_t nowUs = Rollback::WiiuNetAdapter::NowUs();
			if (m_cfg.mode != Rollback::WiiuNetWireMode::Smash4CrossplayHpad)
			{
				m_adapter.SubmitFrameChecksum(frame, ramHash, gameplayCrc, nowUs);
				return;
			}
			// saveFrame = op.frame + 1: record post-cf CrossplayDigestV2 under cf = frame - 1.
			if (frame <= 0)
				return;
			const int32_t cf = frame - 1;
			uint64_t stateHash = static_cast<uint64_t>(gameplayCrc);
			uint32_t effectiveCrc = gameplayCrc;
			wiiunet::smash4::CrossplayDigestV2 xv2{};
			bool hasXv2 = false;
			if (const GuestMemReadFn reader = m_guestMemReader.load(std::memory_order_acquire))
			{
				xv2 = wiiunet::smash4::compute_crossplay_digest_v2(
					[reader](uint32_t va, size_t len, uint8_t* dst) noexcept -> bool { return reader(va, len, dst); }, 0ull);
				stateHash = xv2.combined_xxh64;
				effectiveCrc = xv2.gameplay_crc();
				hasXv2 = true;
			}
			auto& slot = m_pendingChecksums[static_cast<size_t>(cf) & 255u];
			slot.frame = cf;
			slot.stateHash = stateHash;
			slot.gameplayCrc = effectiveCrc;
			slot.digest = xv2;
			slot.hasDigest = hasXv2;
			slot.valid = true;
			if (cf >= m_burstEndFrame)
				FlushConfirmedChecksums(cf, nowUs);
			MaybeLogDesync();
		}

		Rollback::NetHudMetrics WiiuNetCoreTransport::BuildNetHudMetrics() const
		{
			if (!m_adapter.IsSessionReady())
			{
				std::lock_guard lk(m_mtx);
				Rollback::NetHudMetrics m{};
				m.connected = false;
				m.peerDisconnected = m_adapter.IsDisconnected();
				m.postMatchFastDetach = m_adapter.IsPostMatchFastDetachTimedOut();
				m.localSlot = m_cfg.localSlot;
				m.remoteName = m_remoteName;
				m.remoteCode = m_remoteCode;
				m.inputDelay = m_cfg.localDelay;
				m.route = m_lastLiveRouteForSummary;
				m.relayLegMs = -1;
				return m;
			}
			{
				std::string stallLog;
				auto* mutableAdapter = const_cast<Rollback::WiiuNetAdapter*>(&m_adapter);
				if (mutableAdapter->ConsumeLoopWatchStallLog(Rollback::WiiuNetAdapter::NowUs(), stallLog))
					EmitLog(stallLog);
			}
			MaybeLogDesync();
			std::lock_guard lk(m_mtx);
			Rollback::NetHudMetrics m{};
			const auto st = m_adapter.AdapterStats();
			m.connected = m_adapter.IsConnected();
			m.peerDisconnected = m_adapter.IsDisconnected();
			m.postMatchFastDetach = m_adapter.IsPostMatchFastDetachTimedOut();
			m.localSlot = m_cfg.localSlot;
			m.remoteName = m_remoteName;
			m.remoteCode = m_remoteCode;
			const float rtt = PeerRttMsLocked();
			const auto sess = m_adapter.SessionStats();
			bool hasRemoteTraffic = (st.packetsReceived > 0u || st.framesSimulated > 0u ||
			                         (m.connected && m_adapter.Handshake().ok));
			if (!hasRemoteTraffic)
			{
				for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
				{
					if (s == m_cfg.localSlot)
						continue;
					const auto& ps = sess.peers[static_cast<size_t>(s)];
					if (ps.connected && (ps.packets_rx > 0u || ps.last_confirmed_frame >= 0))
					{
						hasRemoteTraffic = true;
						break;
					}
				}
			}
			m.avgPingMs = ResolveLiveDisplayPingMs(rtt, m.connected, hasRemoteTraffic);
			const float jit = SampleLivePeerJitterMsLocked();
			m.jitterMs = (jit > 0.0f && std::isfinite(jit)) ? jit : m_lastMeasuredPeerJitterMs;
			const int peerSlot = PickWorstRoutePeerSlot(m_adapter, m_cfg);
			const auto liveRouteKind = m_adapter.RelayActive()
				? m_adapter.PeerRoute(peerSlot)
				: wiiunet::RelayRouteKind::kUnconnected;
			if (m_adapter.RelayActive())
			{
				const uint64_t totalRelayRx = m_adapter.RelayStats().relay_rx_packets;
				const uint64_t matchRelayRx = (totalRelayRx >= m_matchBaselineRelayRxPackets)
					? (totalRelayRx - m_matchBaselineRelayRxPackets)
					: totalRelayRx;
				const bool preserveDirect = NatTraversal::ShouldPreserveDirectRouteOnDeadPeerFailover(
					m_lastLiveRouteForSummary, liveRouteKind, matchRelayRx);
				switch (liveRouteKind)
				{
				case wiiunet::RelayRouteKind::kDirectP2P:     m.route = "direct-v4"; break;
				case wiiunet::RelayRouteKind::kDirectIPv6:    m.route = "direct-v6"; break;
				case wiiunet::RelayRouteKind::kRegionalRelay: m.route = preserveDirect ? m_lastLiveRouteForSummary : "relay"; break;
				default:                                      m.route = m_lastLiveRouteForSummary; break;
				}
				m.relayLegMs = preserveDirect ? -1 : ResolveRouteRelayLegMs(m_adapter, liveRouteKind);
			}
			else
			{
				m.route = m_lastLiveRouteForSummary.empty() ? "direct-udp" : m_lastLiveRouteForSummary;
				m.relayLegMs = -1;
			}
			m.switchedToDirect = m_everSwitchedToDirect.load(std::memory_order_acquire);
			m.framesPlayed = st.framesSimulated;
			m.maxRollbackDepth = st.maxRollbackDepth;
			m.rollbacksTriggered = st.rollbacksTriggered;
			m.rollbackFramesTotal = st.rollbackFramesTotal;
			m.stallWaits = st.stallWaits;
			m.inputDelay = m.connected ? m_adapter.EffectiveLocalDelay() : m_cfg.localDelay;
			m.desyncs = st.desyncsDetected;
			m.simFrame = static_cast<uint64_t>(std::max<int32_t>(0, m_adapter.CurrentFrame()));
			m.stallMs = m_adapter.CurrentStallMs();
			return m;
		}

		Rollback::NetStats WiiuNetCoreTransport::Stats() const
		{
			if (!m_adapter.IsSessionReady())
				return Rollback::NetStats{};
			const auto st = m_adapter.AdapterStats();
			Rollback::NetStats ns{};
			ns.framesSimulated = st.framesSimulated;
			ns.rollbacksTriggered = st.rollbacksTriggered;
			ns.rollbackFramesTotal = st.rollbackFramesTotal;
			ns.maxRollbackDepth = st.maxRollbackDepth;
			ns.stallWaits = st.stallWaits;
			ns.packetsSent = st.packetsSent;
			ns.packetsReceived = st.packetsReceived;
			ns.suggestionsSent = st.suggestionsSent;
			ns.suggestionsReceived = st.suggestionsReceived;
			ns.desyncsDetected = st.desyncsDetected;
			return ns;
		}

		void WiiuNetCoreTransport::LogSummary() const
		{
			if (!m_adapter.IsSessionReady())
				return;
			std::lock_guard lk(m_mtx);
			const auto st = m_adapter.AdapterStats();
			if (st.framesSimulated == 0u)
				return;
			if (m_summaryLoggedForMatch.exchange(true, std::memory_order_acq_rel))
				return;
			const auto sess = m_adapter.SessionStats();
			const int peerSlot = PickWorstRoutePeerSlot(m_adapter, m_cfg);
			const auto route = m_adapter.PeerRoute(peerSlot);
			const char* routeName = m_lastLiveRouteForSummary.empty() ? "direct-udp" : m_lastLiveRouteForSummary.c_str();
			if (m_adapter.RelayActive())
			{
				switch (route)
				{
				case wiiunet::RelayRouteKind::kDirectP2P:     routeName = "direct-v4"; break;
				case wiiunet::RelayRouteKind::kDirectIPv6:    routeName = "direct-v6"; break;
				case wiiunet::RelayRouteKind::kRegionalRelay: routeName = "relay"; break;
				default:                                      break;
				}
			}
			float worstRtt = PeerRttMsLocked();
			float worstJitter = 0.0f;
			for (int i = 0; i < m_cfg.numPlayers && i < wiiunet::kMaxPlayers; ++i)
			{
				if (i == m_cfg.localSlot)
					continue;
				const float prtt = sess.peers[static_cast<size_t>(i)].rtt_ms;
				if (prtt > worstRtt && std::isfinite(prtt))
					worstRtt = prtt;
				if (sess.peers[static_cast<size_t>(i)].jitter_ms > worstJitter &&
				    std::isfinite(sess.peers[static_cast<size_t>(i)].jitter_ms))
				{
					worstJitter = sess.peers[static_cast<size_t>(i)].jitter_ms;
				}
			}
			if (!(worstRtt > 0.0f) || !std::isfinite(worstRtt))
			{
				if (m_lastLiveRttForSummaryMs > 0.0f && std::isfinite(m_lastLiveRttForSummaryMs))
					worstRtt = m_lastLiveRttForSummaryMs;
				else if (m_lastMeasuredPeerRttMs > 0.0f && std::isfinite(m_lastMeasuredPeerRttMs))
					worstRtt = m_lastMeasuredPeerRttMs;
				else
					worstRtt = LookupCachedPeerRttLocked();
			}
			if (!(worstJitter > 0.0f) && m_lastMeasuredPeerJitterMs > 0.0f && std::isfinite(m_lastMeasuredPeerJitterMs))
				worstJitter = m_lastMeasuredPeerJitterMs;
			const double avgDepth = st.rollbacksTriggered
				? (static_cast<double>(st.rollbackFramesTotal) / static_cast<double>(st.rollbacksTriggered))
				: 0.0;
			const wiiunet::RelayStats rstat = m_adapter.RelayActive() ? m_adapter.RelayStats() : wiiunet::RelayStats{};
			const int failoverAttempted = (rstat.direct_failovers_to_relay > 0u || rstat.relay_failovers > 0u) ? 1 : 0;
			char buf[576]{};
			std::snprintf(buf, sizeof(buf),
				"[RollbackNet] P%d SUMMARY (4Glory/WiiuNet %dP route=%s): frames=%llu confirmed=%d delay=%df (%s) rtt=%.1fms jitter=%.1fms rollbacks=%llu (avgDepth=%.2f maxDepth=%llu) stalls=%llu desyncs=%llu peerFollowFrames=%llu tx=%llu rx=%llu stallPolls=%llu failover_attempted=%d relay_rx_packets=%llu",
				m_cfg.localSlot, m_cfg.numPlayers, routeName,
				static_cast<unsigned long long>(st.framesSimulated),
				m_adapter.ConfirmedFrame(),
				m_cfg.localDelay,
				DelayModeName(m_delayPolicy.mode),
				static_cast<double>(worstRtt),
				static_cast<double>(worstJitter),
				static_cast<unsigned long long>(st.rollbacksTriggered),
				avgDepth,
				static_cast<unsigned long long>(st.maxRollbackDepth),
				static_cast<unsigned long long>(st.stallWaits),
				static_cast<unsigned long long>(st.desyncsDetected),
				static_cast<unsigned long long>(sess.followed_frames),
				static_cast<unsigned long long>(st.packetsSent),
				static_cast<unsigned long long>(st.packetsReceived),
				static_cast<unsigned long long>(st.stallPolls),
				failoverAttempted,
				static_cast<unsigned long long>(rstat.relay_rx_packets));
			EmitLog(buf);
			auto perfSnap = m_adapter.PerfSnapshot();
			const auto livePresent = Rollback::SnapshotLivePresentTelemetry();
			perfSnap.liveSimFrames = livePresent.liveSimFrames;
			perfSnap.liveSwapsPublished = livePresent.liveSwapsPublished;
			perfSnap.liveSwapsPresented = livePresent.liveSwapsPresented;
			perfSnap.liveSwapsAborted = livePresent.liveSwapsAborted;
			perfSnap.presentHoldNegElapsed = livePresent.presentHoldNegElapsed;
			perfSnap.presentIntervalSamples = livePresent.presentIntervalSamples;
			perfSnap.presentIntervalP50Ms = livePresent.presentIntervalP50Ms;
			perfSnap.presentIntervalP95Ms = livePresent.presentIntervalP95Ms;
			perfSnap.presentIntervalP99Ms = livePresent.presentIntervalP99Ms;
			perfSnap.presentIntervalMaxMs = livePresent.presentIntervalMaxMs;
			EmitLog(Rollback::FormatRollbackPerfLine(m_cfg.localSlot, perfSnap));

			Rollback::InputSuggestSummarySnapshot isSnap{};
			isSnap.ruleMode = Rollback::EarlySuggestRuleModeName(m_adapter.ActiveEarlyRuleMode());
			isSnap.earlyInputsSent = st.suggestionsSent;
			isSnap.asyncEarlyInputsSent = m_adapter.AsyncEarlyInputsSent();
			isSnap.earlyPiggybackTx = sess.early_piggyback_packets_tx;
			isSnap.earlyPiggybackRx = sess.early_piggyback_packets_rx;
			isSnap.earlyPiggybackConfirmed = sess.early_piggyback_frames_confirmed;
			for (int i = 0; i < m_cfg.numPlayers && i < wiiunet::kMaxPlayers; ++i)
			{
				if (i == m_cfg.localSlot)
					continue;
				isSnap.earlyInputHits += sess.peers[static_cast<size_t>(i)].early_predictions_used;
				isSnap.earlyWorseCount += sess.peers[static_cast<size_t>(i)].early_worse_count;
			}
			EmitLog(Rollback::FormatInputSuggestSummaryLine(m_cfg.localSlot, isSnap));

			auto& sfRt = Rollback::GetSubframeSelfTestRuntime();
			if (sfRt.armed.load(std::memory_order_acquire))
			{
				const auto sfSnap = sfRt.core.FinalizeAndSnapshot();
				EmitLog(Rollback::FormatSubframeAuditLine(m_cfg.localSlot, sfSnap));
			}
		}

		void WiiuNetCoreTransport::RequestStop() noexcept
		{
			m_adapter.RequestStop();
		}

		size_t WiiuNetCoreTransport::SendDisconnectBurstOnly(uint32_t burstCount) noexcept
		{
			// Only send directly over the live gameplay socket once handshake/setup completed
			// (avoiding concurrent mutation while m_asyncConnectThread is still in OpenSocket()).
			if (m_asyncConnectState.load(std::memory_order_acquire) == Rollback::PreMatchConnectState::Connecting)
				return 0u;
			if (!m_adapter.IsConnected())
				return 0u;
			return m_adapter.SendDisconnectBurst(burstCount);
		}

		void WiiuNetCoreTransport::SetPostMatchStallTimeoutUs(uint64_t timeoutUs) noexcept
		{
			m_adapter.SetPostMatchStallTimeoutUs(timeoutUs);
		}

		size_t WiiuNetCoreTransport::FlushMatchEndInputTail(uint32_t tailFrames) noexcept
		{
			return m_adapter.FlushMatchEndInputTail(tailFrames);
		}

		bool WiiuNetCoreTransport::CaptureSlowPeerTelemetry(Rollback::WiiuNetSlowPeerTelemetry& out) const noexcept
		{
			std::lock_guard lk(m_mtx);
			out = m_adapter.SlowPeerTelemetry();
			return out.connected;
		}

		bool WiiuNetCoreTransport::CaptureDesyncSnapshot(int32_t targetFrame, TransportDesyncSnapshot& out) const noexcept
		{
			out = TransportDesyncSnapshot{};
			if (!m_adapter.IsSessionReady())
				return false;
			std::lock_guard lk(m_mtx);
			out.valid = true;
			out.localSlot = std::clamp(m_cfg.localSlot, 0, wiiunet::kMaxPlayers - 1);
			out.numPlayers = std::clamp(m_cfg.numPlayers, 2, wiiunet::kMaxPlayers);
			out.confirmedFrame = m_adapter.ConfirmedFrame();

			const auto& di = m_adapter.Desync();
			if (di.detected)
			{
				out.hasDesyncInfo = true;
				out.desyncFrame = di.frame;
				out.peerSlot = di.peer_slot;
				out.localStateHash = di.local_hash;
				out.remoteStateHash = di.remote_hash;
				out.localGameplayCrc = di.local_gameplay_crc;
				out.remoteGameplayCrc = di.remote_gameplay_crc;
			}

			int32_t anchorFrame = targetFrame;
			if (anchorFrame < 0 && di.detected && di.frame >= 0)
				anchorFrame = di.frame;
			if (anchorFrame < 0)
				anchorFrame = out.confirmedFrame;

			auto fillFromRec = [&](const PendingCrossplayChecksum& rec) noexcept {
				if (!rec.hasDigest)
					return false;
				out.hasLocalDigest = true;
				out.localDigestFrame = rec.frame;
				out.localCombinedXxh64 = rec.digest.combined_xxh64;
				out.localDigestGameplayCrc = rec.gameplayCrc;
				out.localRngCrc = rec.digest.rng_crc;
				out.localGlobalCrc = rec.digest.global_crc;
				for (size_t i = 0u; i < 8u; ++i)
				{
					out.localFighterCrcs[i] = rec.digest.fighters_crc[i];
					out.localFighterSubCrc16[i] = rec.digest.fighter_sub_crc16[i];
				}
				out.hasLocalFighterSubFields = true;
				out.localSlotCount = rec.digest.slot_count;
				out.localActiveFighterMask = rec.digest.active_fighter_mask;
				return true;
			};

			if (anchorFrame >= 0)
			{
				const auto& sub = m_submittedDigests[static_cast<size_t>(anchorFrame) & 255u];
				if (sub.frame == anchorFrame && fillFromRec(sub))
				{
					// Matched exact submitted digest.
				}
				else
				{
					const auto& pend = m_pendingChecksums[static_cast<size_t>(anchorFrame) & 255u];
					if (pend.valid && pend.frame == anchorFrame)
						(void)fillFromRec(pend);
				}
			}

			int32_t inputEndFrame = anchorFrame;
			if (out.confirmedFrame >= 0 && (inputEndFrame < 0 || inputEndFrame > out.confirmedFrame))
				inputEndFrame = out.confirmedFrame;
			if (inputEndFrame >= 0)
			{
				const int32_t inputStartFrame = std::max<int32_t>(0, inputEndFrame - 59);
				out.recentInputs.reserve(static_cast<size_t>(inputEndFrame - inputStartFrame + 1));
				for (int32_t f = inputStartFrame; f <= inputEndFrame; ++f)
				{
					std::array<uint16_t, 8> buttons{};
					if (!m_adapter.GetConfirmedFrameButtons(f, buttons))
						continue;
					TransportDesyncSnapshot::RecentInputFrame rf{};
					rf.frame = f;
					rf.numSlots = static_cast<uint8_t>(out.numPlayers);
					rf.buttons = buttons;
					std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> pads{};
					std::array<uint8_t, wiiunet::kMaxPlayers> flags{};
					uint32_t inCrc = 0u;
					if (m_adapter.GetConfirmedFramePads(f, pads, flags, inCrc))
					{
						rf.hasInputCrc = true;
						rf.inputCrc = inCrc;
					}
					out.recentInputs.push_back(rf);
				}
			}
			return true;
		}

		void WiiuNetCoreTransport::Shutdown()
		{
			DisconnectHandover();
		}

		float WiiuNetCoreTransport::PeerRttMsLocked() const noexcept
		{
			const float live = SampleLivePeerRttMsLocked();
			return (live > 0.0f) ? live : (m_adapter.IsHandshakeComplete() ? m_lastMeasuredPeerRttMs : 0.0f);
		}

		float WiiuNetCoreTransport::PeerRttMs() const noexcept
		{
			std::lock_guard lk(m_mtx);
			return PeerRttMsLocked();
		}

		float WiiuNetCoreTransport::SampleLivePeerRttMsLocked() const noexcept
		{
			return m_adapter.SampleVerifiedPeerRttMs();
		}

		float WiiuNetCoreTransport::SampleLivePeerJitterMsLocked() const noexcept
		{
			return m_adapter.SampleVerifiedPeerJitterMs();
		}

		float WiiuNetCoreTransport::LookupCachedPeerRttLocked() const noexcept
		{
			float worst = 0.0f;
			for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
			{
				if (s == m_cfg.localSlot || m_remotePeerKeys[static_cast<size_t>(s)].empty())
					continue;
				const auto it = m_peerQualityCacheByKey.find(m_remotePeerKeys[static_cast<size_t>(s)]);
				if (it != m_peerQualityCacheByKey.end() && it->second.ewmaRttMs > 0.0f && std::isfinite(it->second.ewmaRttMs))
					worst = std::max(worst, it->second.ewmaRttMs);
			}
			return worst;
		}

		float WiiuNetCoreTransport::LookupCachedPeerJitterLocked() const noexcept
		{
			float worst = 0.0f;
			for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
			{
				if (s == m_cfg.localSlot || m_remotePeerKeys[static_cast<size_t>(s)].empty())
					continue;
				const auto it = m_peerQualityCacheByKey.find(m_remotePeerKeys[static_cast<size_t>(s)]);
				if (it != m_peerQualityCacheByKey.end() && it->second.retainedJitterMs > 0.0f && std::isfinite(it->second.retainedJitterMs))
					worst = std::max(worst, it->second.retainedJitterMs);
			}
			return worst;
		}

		PeerLinkQualityEstimate WiiuNetCoreTransport::ObservePeerProbeLocked(float probeRttMs, float probeJitterMs) noexcept
		{
			PeerLinkQualityEstimate worst{};
			float worstScore = -1.0f;
			bool matchedAny = false;
			bool sampledAnyPerSlot = false;
			for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
			{
				if (s == m_cfg.localSlot)
					continue;
				const std::string& key = m_remotePeerKeys[static_cast<size_t>(s)];
				if (key.empty())
					continue;
				// In 3P/4P+, update each remote peer's quality cache strictly with its own measured
				// RTT/jitter; never write another peer's worse scalar into an unmeasured peer's cache.
				PeerLinkQualityEstimate est{};
				if (m_cfg.numPlayers >= 3)
				{
					float perRtt = 0.0f;
					float perJit = 0.0f;
					if (m_adapter.SampleVerifiedPeerRttAndJitterForSlot(s, perRtt, perJit))
					{
						if (m_peerQualityCacheByKey.size() >= 64u && m_peerQualityCacheByKey.find(key) == m_peerQualityCacheByKey.end())
							m_peerQualityCacheByKey.erase(m_peerQualityCacheByKey.begin());
						est = m_peerQualityCacheByKey[key].ObserveProbe(perRtt, perJit);
						sampledAnyPerSlot = true;
					}
					else
					{
						const auto it = m_peerQualityCacheByKey.find(key);
						if (it == m_peerQualityCacheByKey.end())
							continue;
						est = it->second.ResolveEffective(0.0f, 0.0f);
					}
				}
				else
				{
					if (m_peerQualityCacheByKey.size() >= 64u && m_peerQualityCacheByKey.find(key) == m_peerQualityCacheByKey.end())
						m_peerQualityCacheByKey.erase(m_peerQualityCacheByKey.begin());
					est = m_peerQualityCacheByKey[key].ObserveProbe(probeRttMs, probeJitterMs);
					sampledAnyPerSlot = true;
				}
				const float score = ComputeEffectiveRttMs(est.effectiveRttMs, est.effectiveJitterMs);
				if (!matchedAny || score > worstScore)
				{
					worstScore = score;
					worst = est;
					matchedAny = true;
				}
			}
			if (!matchedAny)
			{
				PeerLinkQualityState tmp{};
				return tmp.ObserveProbe(probeRttMs, probeJitterMs);
			}
			if (m_cfg.numPlayers >= 3 && !sampledAnyPerSlot && probeRttMs > 0.0f && std::isfinite(probeRttMs))
			{
				PeerLinkQualityState tmp{};
				const auto scalarEst = tmp.ObserveProbe(probeRttMs, probeJitterMs);
				const float scalarScore = ComputeEffectiveRttMs(scalarEst.effectiveRttMs, scalarEst.effectiveJitterMs);
				if (scalarScore > worstScore)
					worst = scalarEst;
			}
			return worst;
		}

		PeerLinkQualityEstimate WiiuNetCoreTransport::ResolvePeerQualityLocked(float liveRttMs, float liveJitterMs) const noexcept
		{
			PeerLinkQualityEstimate worst{};
			float worstScore = -1.0f;
			bool matchedAny = false;
			bool sampledAnyPerSlot = false;
			for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
			{
				if (s == m_cfg.localSlot)
					continue;
				const std::string& key = m_remotePeerKeys[static_cast<size_t>(s)];
				if (key.empty())
					continue;
				float slotRtt = liveRttMs;
				float slotJit = liveJitterMs;
				if (m_cfg.numPlayers >= 3)
				{
					float perRtt = 0.0f;
					float perJit = 0.0f;
					if (m_adapter.SampleVerifiedPeerRttAndJitterForSlot(s, perRtt, perJit))
					{
						slotRtt = perRtt;
						slotJit = perJit;
						sampledAnyPerSlot = true;
					}
					else
					{
						slotRtt = 0.0f;
						slotJit = 0.0f;
					}
				}
				const auto it = m_peerQualityCacheByKey.find(key);
				const PeerLinkQualityEstimate est = (it != m_peerQualityCacheByKey.end())
					? it->second.ResolveEffective(slotRtt, slotJit)
					: PeerLinkQualityState{}.ResolveEffective(slotRtt, slotJit);
				const float score = ComputeEffectiveRttMs(est.effectiveRttMs, est.effectiveJitterMs);
				if (!matchedAny || score > worstScore)
				{
					worstScore = score;
					worst = est;
					matchedAny = true;
				}
			}
			if (!matchedAny)
				return PeerLinkQualityState{}.ResolveEffective(liveRttMs, liveJitterMs);
			if (m_cfg.numPlayers >= 3 && !sampledAnyPerSlot && liveRttMs > 0.0f && std::isfinite(liveRttMs))
			{
				const auto scalarEst = PeerLinkQualityState{}.ResolveEffective(liveRttMs, liveJitterMs);
				const float scalarScore = ComputeEffectiveRttMs(scalarEst.effectiveRttMs, scalarEst.effectiveJitterMs);
				if (scalarScore > worstScore)
					worst = scalarEst;
			}
			return worst;
		}

		void WiiuNetCoreTransport::RecordPeerMatchQualityLocked(float rttMs, float endJitterMs, float /*peakJitterMs*/) noexcept
		{
			if (m_matchQualityRecordedForMatch)
				return;
			m_matchQualityRecordedForMatch = true;
			const float safeRtt = PeerLinkQualityState::SanitizeRtt(rttMs);
			const float safeEndJit = PeerLinkQualityState::SanitizeJitter(endJitterMs);
			const float safeSteadyJit = PeerLinkQualityState::SanitizeJitter(m_matchSteadyJitterMs);
			if (m_cfg.numPlayers <= 2 && !(safeRtt > 0.0f) && !(safeEndJit > 0.0f) && !(safeSteadyJit > 0.0f))
				return;
			const int32_t framesSimulated = std::max<int32_t>(
				m_adapter.CurrentFrame(),
				static_cast<int32_t>(m_adapter.AdapterStats().framesSimulated));
			const bool peerDisconnected = m_adapter.IsDisconnected() && !m_adapter.IsPostMatchFastDetachTimedOut();
			const uint32_t desyncCount = m_adapter.Desync().detected ? 1u : 0u;
			for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
			{
				if (s == m_cfg.localSlot)
					continue;
				const std::string& key = m_remotePeerKeys[static_cast<size_t>(s)];
				if (key.empty())
					continue;
				float peerRtt = safeRtt;
				float peerEndJit = safeEndJit;
				float peerSteadyJit = safeSteadyJit;
				if (m_cfg.numPlayers >= 3)
				{
					float perRtt = 0.0f;
					float perJit = 0.0f;
					if (!m_adapter.SampleVerifiedPeerRttAndJitterForSlot(s, perRtt, perJit))
						continue; // Never write another peer's RTT/jitter into an unmeasured peer's cache.
					peerRtt = PeerLinkQualityState::SanitizeRtt(perRtt);
					peerEndJit = PeerLinkQualityState::SanitizeJitter(perJit);
					peerSteadyJit = peerEndJit;
					if (!(peerRtt > 0.0f) && !(peerEndJit > 0.0f))
						continue;
				}
				if (m_peerQualityCacheByKey.size() >= 64u && m_peerQualityCacheByKey.find(key) == m_peerQualityCacheByKey.end())
					m_peerQualityCacheByKey.erase(m_peerQualityCacheByKey.begin());
				(void)m_peerQualityCacheByKey[key].ObserveCompletedMatch(
					peerRtt, peerEndJit, peerSteadyJit, framesSimulated, peerDisconnected, desyncCount);
			}
		}

		void WiiuNetCoreTransport::ApplyAutoDelayIfReadyLocked(float rttMs, float jitterMs) noexcept
		{
			if (m_userDelayOverridden || m_delayPolicy.mode != DelayMode::Auto)
				return;
			if (!(rttMs > 0.0f) || !std::isfinite(rttMs))
				return;
			const int nextDelay = ComputeEffectiveLocalDelay(
				DelayMode::Auto, m_delayPolicy.profile, m_delayPolicy.fixedFrames,
				rttMs, jitterMs, m_lastMmDefaultDelay, m_cfg.numPlayers);
			if (m_adapter.UpdateLocalDelayBeforeStart(nextDelay))
			{
				m_cfg.localDelay = nextDelay;
				m_autoDelayAppliedForMatch = true;
			}
		}
	} // namespace Detail

	void ConfigureDelayPolicy(const DelayPolicyConfig& policy) noexcept
	{
		Detail::g_transport.ConfigureDelayPolicy(policy);
		OfflineDelayChangedFn cb = nullptr;
		OfflineDelayPolicyConfig offCopy{};
		DelayPolicyConfig onCopy{};
		std::optional<int> lastOnCopy{};
		{
			std::lock_guard lk(Detail::g_mtx);
			Detail::NotifyOfflineDelayPolicyChangedLocked(cb, offCopy, onCopy, lastOnCopy);
		}
		if (cb)
			cb(offCopy, onCopy, lastOnCopy);
	}

	DelayPolicyConfig GetDelayPolicy() noexcept
	{
		return Detail::g_transport.ActiveDelayPolicy();
	}

	void ConfigureOfflineDelayPolicy(const OfflineDelayPolicyConfig& policy) noexcept
	{
		OfflineDelayChangedFn cb = nullptr;
		OfflineDelayPolicyConfig offCopy = policy;
		offCopy.explicitFrames = std::clamp<int>(offCopy.explicitFrames, kMinInputDelayFrames, kMaxInputDelayFrames);
		DelayPolicyConfig onCopy{};
		std::optional<int> lastOnCopy{};
		{
			std::lock_guard lk(Detail::g_mtx);
			Detail::g_offlineDelayPolicy = offCopy;
			Detail::NotifyOfflineDelayPolicyChangedLocked(cb, offCopy, onCopy, lastOnCopy);
			if (Detail::g_initialized)
				Detail::WriteGameStatusLocked(true);
		}
		if (cb)
			cb(offCopy, onCopy, lastOnCopy);
	}

	OfflineDelayPolicyConfig GetOfflineDelayPolicy() noexcept
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_offlineDelayPolicy;
	}

	void SetOfflineInputDelayFrames(int frames) noexcept
	{
		const int clamped = std::clamp<int>(frames, kMinInputDelayFrames, kMaxInputDelayFrames);
		OfflineDelayPolicyConfig pol{};
		pol.enabled = (clamped > 0);
		pol.matchOnlineDelay = false;
		pol.explicitFrames = clamped;
		ConfigureOfflineDelayPolicy(pol);
	}

	void NotifyLastOnlineInputDelay(int frames) noexcept
	{
		const int clamped = std::clamp<int>(frames, kMinInputDelayFrames, kMaxInputDelayFrames);
		OfflineDelayChangedFn cb = nullptr;
		OfflineDelayPolicyConfig offCopy{};
		DelayPolicyConfig onCopy{};
		std::optional<int> lastOnCopy{};
		{
			std::lock_guard lk(Detail::g_mtx);
			Detail::g_lastOnlineDelayFrames = clamped;
			Detail::NotifyOfflineDelayPolicyChangedLocked(cb, offCopy, onCopy, lastOnCopy);
			if (Detail::g_initialized)
				Detail::WriteGameStatusLocked(true);
		}
		if (cb)
			cb(offCopy, onCopy, lastOnCopy);
	}

	int GetEffectiveOfflineDelayFrames() noexcept
	{
		std::lock_guard lk(Detail::g_mtx);
		return ComputeEffectiveOfflineDelayFrames(
			Detail::g_offlineDelayPolicy,
			Detail::g_transport.ActiveDelayPolicy(),
			Detail::g_lastOnlineDelayFrames,
			Detail::CurrentOfflineDelayRuntimeLocked());
	}

	void SetOfflineDelayChangedCallback(OfflineDelayChangedFn cb) noexcept
	{
		OfflineDelayChangedFn toCall = cb;
		OfflineDelayPolicyConfig offCopy{};
		DelayPolicyConfig onCopy{};
		std::optional<int> lastOnCopy{};
		{
			std::lock_guard lk(Detail::g_mtx);
			Detail::g_offlineDelayChangedCb = cb;
			offCopy = Detail::g_offlineDelayPolicy;
			onCopy = Detail::g_transport.ActiveDelayPolicy();
			lastOnCopy = Detail::g_lastOnlineDelayFrames;
		}
		if (toCall)
			toCall(offCopy, onCopy, lastOnCopy);
	}

	void SetMuteMusicChangedCallback(MuteMusicChangedFn cb) noexcept
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_muteMusicChangedCb = cb;
	}

	void SetChatAutoCloseChangedCallback(ChatAutoCloseChangedFn cb) noexcept
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_chatAutoCloseChangedCb = cb;
	}

	bool ParseChatAutoCloseIpcJson(std::string_view raw, std::string& outId, bool& outAutoClose) noexcept
	{
		outId.clear();
		outAutoClose = false;
		if (raw.empty() || raw.size() > 8192u)
			return false;
		if (!Hygiene::ValidateJsonNestingDepth(raw))
			return false;
		picojson::value root;
		const std::string parseErr = picojson::parse(root, raw.data(), raw.data() + raw.size(), nullptr);
		if (!parseErr.empty() || !root.is<picojson::object>())
			return false;
		const auto& obj = root.get<picojson::object>();
		const auto itVer = obj.find("version");
		const auto itId = obj.find("id");
		const auto itVal = obj.find("autoClose");
		if (itVer == obj.end() || !itVer->second.is<double>() || itVer->second.get<double>() != 1.0 ||
		    itId == obj.end() || !itId->second.is<std::string>() ||
		    itVal == obj.end() || !itVal->second.is<bool>())
		{
			return false;
		}
		const std::string& id = itId->second.get<std::string>();
		if (id.empty() || id.size() > 128u)
			return false;
		outId = id;
		outAutoClose = itVal->second.get<bool>();
		return true;
	}

	void SetClipSavedToastCallback(ClipSavedToastFn cb) noexcept
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_clipSavedToastCb = cb;
	}

	smash4_online::ClipHotkeyConfig GetClipHotkeyConfig() noexcept
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_clipHotkeyConfig;
	}

	void SetClipHotkeyConfigForTest(const smash4_online::ClipHotkeyConfig& cfg) noexcept
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_clipHotkeyConfig.enabled = cfg.enabled;
		Detail::g_clipHotkeyConfig.chord_mask = smash4_online::sanitize_clip_chord_mask(cfg.chord_mask);
	}

	void SetInputDisplayChangedCallback(InputDisplayChangedFn cb) noexcept
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_inputDisplayChangedCb = cb;
	}

	Rollback::ITransportAdapter* GetTransportAdapter() noexcept
	{
		return &Detail::g_transport;
	}

	bool ConfigureWiiuNetHandover(const BrawlOnlineCore::MatchHandover& handover,
	                              uint8_t gcSlotMask,
	                              std::string* errOut,
	                              const std::array<uint8_t, 8>* slotPadTypes)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (Detail::g_hasStoredHandoverPlan && Detail::g_hasStoredAssignment && !handover.matchId.empty())
		{
			const bool idMatches =
				(!Detail::g_storedAssignment.canonical_match_id.empty() && handover.matchId == Detail::g_storedAssignment.canonical_match_id) ||
				(handover.matchId == std::to_string(Detail::g_storedAssignment.match_id));
			if (idMatches)
			{
				return Detail::g_transport.ConfigureFromPlan(
					Detail::g_storedHandoverPlan,
					Detail::g_storedAssignment.relay_expiry_s,
					Detail::g_storedAssignment.connect_token,
					gcSlotMask,
					&Detail::g_portRes,
					errOut,
					slotPadTypes);
			}
		}
		return Detail::g_transport.ConfigureFromHandover(
			handover, Detail::g_activeManifestSha256, gcSlotMask, &Detail::g_portRes, errOut, slotPadTypes);
	}

	bool ConnectHandoverPreMatch(uint64_t timeoutMs)
	{
		return Detail::g_netHost.connect_handover_pre_match(timeoutMs);
	}

	void SetLocalHandshakeAppBlob(const uint8_t* data, size_t len) noexcept
	{
		Detail::g_transport.SetLocalAppBlob(data, len);
	}

	bool GetPeerHandshakeAppBlob(int slot, std::vector<uint8_t>& out) noexcept
	{
		return Detail::g_transport.GetPeerAppBlob(slot, out);
	}

	void SetGuestMemReader(GuestMemReadFn reader) noexcept
	{
		Detail::g_transport.SetGuestMemReader(reader);
	}

	bool SendSetupAction(uint8_t actionKind, uint8_t targetSlot,
	                     const uint8_t* payload, size_t payloadLen, uint32_t matchIndex)
	{
		const std::span<const uint8_t> sp = (payload && payloadLen > 0u)
			? std::span<const uint8_t>(payload, payloadLen)
			: std::span<const uint8_t>{};
		return Detail::g_netHost.send_setup_action(actionKind, targetSlot, sp, matchIndex);
	}

	size_t DrainSetupActions(std::vector<smash4_online::ReceivedSetupAction>& out)
	{
		return Detail::g_netHost.drain_setup_actions(out);
	}

	bool ResetWiiuNetForNextMatch(uint32_t nextMatchIndex,
	                              uint64_t nextMatchSeed,
	                              bool isSaltyRunback,
	                              const std::array<uint8_t, 8>* nextSlotPadTypes,
	                              std::optional<uint8_t> nextGcSlotMask)
	{
		return Detail::g_transport.ResetForNextMatch(
			nextMatchIndex, nextMatchSeed, isSaltyRunback, nextSlotPadTypes, nextGcSlotMask);
	}

	void DisconnectWiiuNetHandover() noexcept
	{
		Detail::g_netHost.disconnect_handover();
	}

	void NoteMeasuredPeerRttMs(const std::string& peerKey, float rttMs) noexcept
	{
		Detail::g_transport.NoteMeasuredPeerRttMs(peerKey, rttMs);
	}

	void ShutdownPreservedTransportSilently() noexcept
	{
		Detail::g_transport.DisconnectHandover(/*sendDisconnectBurst=*/false);
	}

	bool CaptureTransportDesyncSnapshot(int32_t targetFrame, TransportDesyncSnapshot& out) noexcept
	{
		return Detail::g_transport.CaptureDesyncSnapshot(targetFrame, out);
	}

	bool CaptureSlowPeerTelemetry(Rollback::WiiuNetSlowPeerTelemetry& out) noexcept
	{
		return Detail::g_transport.CaptureSlowPeerTelemetry(out);
	}
} // namespace ForGloryOnline::CoreBackend
