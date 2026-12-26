#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/CoreBackendNatTraversal.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace ForGloryOnline::CoreBackend
{
	namespace Detail
	{
		WiiuNetCoreTransport g_transport;

		namespace
		{
			NatTraversal::RouteLogTracker g_routeLogTracker;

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
				const int peerSlot = PickPrimaryRemoteSlot(cfg);
				const wiiunet::RelayRouteKind route = adapter.PeerRoute(peerSlot);
				bool switched = false;
				if (!g_routeLogTracker.ShouldLogTransition(route, switched))
					return;
				if (switched && everSwitchedOut)
					everSwitchedOut->store(true, std::memory_order_release);

				const bool relayActive = adapter.RelayActive();
				const wiiunet::NatMappingStatus relayNat =
					relayActive ? adapter.RelayNatMappingStatus() : wiiunet::NatMappingStatus{};
				const int32_t rttMs = ResolveRouteRttMs(adapter, peerSlot, route, liveRttMs);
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
				EmitLog(NatTraversal::FormatRouteDiagnosticLog(snap));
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
			(void)m_adapter.BeginConnectAttempt();
			m_asyncConnectStartMs.store(MonotonicNowMs(), std::memory_order_release);
			m_asyncConnectState.store(Rollback::PreMatchConnectState::Connecting, std::memory_order_release);
			std::lock_guard alk(m_asyncMtx);
			m_asyncConnectThread = std::thread([this, timeoutMs]() {
				const bool ok = ConnectPreMatch(timeoutMs);
				m_asyncConnectState.store(
					ok ? Rollback::PreMatchConnectState::Succeeded : Rollback::PreMatchConnectState::Failed,
					std::memory_order_release);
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

		void WiiuNetCoreTransport::CancelPreMatchAsync() noexcept
		{
			if (m_asyncConnectState.load(std::memory_order_acquire) == Rollback::PreMatchConnectState::Connecting)
				m_adapter.RequestStop();
			JoinAsyncConnectThread();
			m_asyncConnectState.store(Rollback::PreMatchConnectState::Idle, std::memory_order_release);
			m_asyncConnectStartMs.store(0ull, std::memory_order_release);
		}

		void WiiuNetCoreTransport::ConfigureDelayPolicy(const DelayPolicyConfig& pol) noexcept
		{
			std::lock_guard lk(m_mtx);
			m_delayPolicy = pol;
			m_userDelayOverridden = false;
			const auto est = ResolvePeerQualityLocked(m_lastMeasuredPeerRttMs, m_lastMeasuredPeerJitterMs);
			m_cfg.localDelay = ComputeEffectiveLocalDelay(
				m_delayPolicy.mode, m_delayPolicy.profile, m_delayPolicy.fixedFrames,
				est.effectiveRttMs, est.effectiveJitterMs, m_lastMmDefaultDelay);
			(void)m_adapter.UpdateLocalDelayBeforeStart(m_cfg.localDelay);
		}

		DelayPolicyConfig WiiuNetCoreTransport::ActiveDelayPolicy() const noexcept
		{
			std::lock_guard lk(m_mtx);
			return m_delayPolicy;
		}

		bool WiiuNetCoreTransport::ConfigureFromPlan(const smash4_online::MatchHandoverPlan& plan,
		                                             uint32_t relayExpiryS,
		                                             uint64_t connectToken,
		                                             uint8_t gcSlotMask,
		                                             GameplayPortReservation* portRes,
		                                             std::string* errOut)
		{
			CancelPreMatchAsync();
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
			m_summaryLoggedForMatch = false;
			m_lastLiveRttForSummaryMs = 0.0f;
			m_lastLiveRouteForSummary.clear();
			m_cfg.maxRollback = std::clamp<int>(plan.max_rollback, 1, 12);
			m_cfg.gcMode = (gcSlotMask != 0u);
			m_cfg.disconnectTimeoutUs = 7'000'000ull;
			m_cfg.localSessionSeed = plan.session_seed;
			m_cfg.explicitSessionSeed = (plan.session_seed != 0u);
			m_cfg.contentManifestHash = plan.manifest_sha256;
			m_cfg.localAppBlob = m_pendingLocalAppBlob;
			m_cfg.relayExpiryS = relayExpiryS;
			m_cfg.connectToken = connectToken;
			m_cfg.relayOnly = plan.relay_only;
			m_cfg.listenPort = (g_sharedMmGameplayPort != 0u) ? g_sharedMmGameplayPort : 0u;
			m_cfg.matchIdStr = std::to_string(m_cfg.sessionId);
			m_cfg.localPeerKey.clear();
			m_remotePeerKeys.fill({});
			m_connectAttemptStartMs = 0ull;
			m_directConnectSucceededMask = 0u;
			m_connectOutcomeRecorded = false;
			m_activeSlotMask = static_cast<uint8_t>((1u << m_cfg.numPlayers) - 1u);
			m_gcSlotMask = gcSlotMask;
			m_remoteName.clear();
			m_remoteCode.clear();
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
					seeded.effectiveRttMs, seeded.effectiveJitterMs, m_lastMmDefaultDelay);
			}

			const smash4_online::MatchAssignment* matchingAssignment =
				(g_hasStoredAssignment && g_storedAssignment.match_id == plan.match_id)
					? &g_storedAssignment
					: nullptr;
			const uint16_t reservedPort =
				(m_cfg.listenPort != 0u) ? m_cfg.listenPort : (portRes ? portRes->Port() : 0u);
			NatTraversal::GlobalNatTraversal().ApplyToWiiuNetConfig(
				m_cfg, matchingAssignment, reservedPort, /*releaseProbe6Socket=*/false);

			if (m_cfg.peers.empty() && m_cfg.relayPeerTargets.empty() && m_cfg.relayHost.empty())
			{
				if (errOut)
					*errOut = "handover has no direct or relay peer endpoint";
				return false;
			}
			m_configured.store(true, std::memory_order_release);
			return true;
		}

		bool WiiuNetCoreTransport::ConfigureFromHandover(const BrawlOnlineCore::MatchHandover& ho,
		                                                 const std::array<uint8_t, 32>& manifestSha256,
		                                                 uint8_t gcSlotMask,
		                                                 GameplayPortReservation* portRes,
		                                                 std::string* errOut)
		{
			smash4_online::MatchHandoverPlan plan{};
			plan.match_id = static_cast<uint32_t>(std::strtoul(ho.matchId.c_str(), nullptr, 10));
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
			const bool ok = ConfigureFromPlan(plan, ho.relayExpiryS, ho.connectToken, gcSlotMask, portRes, errOut);
			if (ok)
			{
				std::lock_guard lk(m_mtx);
				if (!ho.matchId.empty())
					m_cfg.matchIdStr = ho.matchId;
				if (ho.localPort != 0u)
					m_cfg.listenPort = ho.localPort;
				if (!ho.relayOnly)
				{
					NatTraversal::ConnectOrderEndpoint selfEp{};
					selfEp.peerKey = m_cfg.localPeerKey;
					selfEp.localPort = m_cfg.listenPort;
					selfEp.observedPort = m_cfg.mmObservedPort;
					std::vector<NatTraversal::ConnectOrderEndpoint> remoteEps;
					for (const auto& p : ho.players)
					{
						if (p.isLocal)
						{
							if (selfEp.peerKey.empty())
								selfEp.peerKey = !p.connectCode.empty() ? p.connectCode : ("slot:" + std::to_string(p.slot));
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
						if (p.slot >= 0 && p.slot < wiiunet::kMaxPlayers)
							m_remotePeerKeys[static_cast<size_t>(p.slot)] = rep.peerKey;
						remoteEps.push_back(std::move(rep));
					}
					if (selfEp.peerKey.empty())
						selfEp.peerKey = "slot:" + std::to_string(m_cfg.localSlot);
					const uint16_t effPort = (m_cfg.listenPort != 0u)
						? m_cfg.listenPort
						: (portRes ? portRes->Port() : 0u);
					NatTraversal::GlobalNatTraversal().ApplyToWiiuNetConfig(
						m_cfg, nullptr, effPort, /*releaseProbe6Socket=*/false);
					(void)NatTraversal::GlobalNatTraversal().ApplyConnectOrderToWiiuNetConfig(
						m_cfg, m_cfg.matchIdStr, selfEp, remoteEps);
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
				if (!m_cfg.relayOnly)
				{
					const auto v6Bind = NatTraversal::GlobalNatTraversal().ReleaseIpv6PortForBind();
					if (v6Bind.externalPort6 != 0u)
					{
						m_cfg.externalPort6 = v6Bind.externalPort6;
						if (m_cfg.bindHost6.empty())
							m_cfg.bindHost6 = v6Bind.bindHost6;
					}
					if (m_cfg.mmObservedPort != 0u && m_cfg.listenPort != 0u)
					{
						m_cfg.carrierChangedPortDslite =
							NatTraversal::GlobalNatTraversal()
								.EvaluateDsLite(m_cfg.listenPort, m_cfg.mmObservedIpv4Be, m_cfg.mmObservedPort)
								.carrierChangedPortDslite;
					}
				}
				m_everSwitchedToDirect.store(false, std::memory_order_release);
				g_routeLogTracker.Reset();
				m_connectAttemptStartMs = MonotonicNowMs();
				m_directConnectSucceededMask = 0u;
				m_connectOutcomeRecorded = false;
				cfgCopy = m_cfg;
				cfgCopy.handshakeTimeoutMs = static_cast<uint32_t>(std::clamp<uint64_t>(timeoutMs, 200u, 30000u));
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
				m_adapter.Shutdown(/*sendDisconnectBurst=*/false);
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
				const int peerSlot = PickPrimaryRemoteSlot(m_cfg);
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
				const float effRtt = appliedRtt + 2.0f * appliedJitter;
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
				m_adapter.Shutdown(/*sendDisconnectBurst=*/false);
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
			const int32_t confirmed = std::min(m_adapter.ConfirmedFrame(), maxSafeFrame);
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

		bool WiiuNetCoreTransport::ResetForNextMatch(uint32_t nextMatchIndex, uint64_t nextMatchSeed, bool isSaltyRunback)
		{
			m_savedFrame0 = false;
			m_summaryLoggedForMatch.store(false, std::memory_order_release);
			m_everSwitchedToDirect.store(false, std::memory_order_release);
			ResetChecksumRing();
			{
				std::lock_guard lk(m_mtx);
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
				const auto est = ResolvePeerQualityLocked(m_lastMeasuredPeerRttMs, m_lastMeasuredPeerJitterMs);
				if (!m_userDelayOverridden)
				{
					m_cfg.localDelay = ComputeEffectiveLocalDelay(
						m_delayPolicy.mode, m_delayPolicy.profile, m_delayPolicy.fixedFrames,
						est.effectiveRttMs, est.effectiveJitterMs, m_lastMmDefaultDelay);
				}
				(void)m_adapter.UpdateLocalDelayBeforeStart(m_cfg.localDelay);
				m_autoDelayAppliedForMatch = (est.effectiveRttMs > 0.0f);
			}
			return m_adapter.ResetForNextMatchPreserveTransport(nextMatchIndex, nextMatchSeed, isSaltyRunback);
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
		uint32_t WiiuNetCoreTransport::GcLocalPort() const { return m_gcLocalPort; }

		int WiiuNetCoreTransport::InputDelay() const
		{
			std::lock_guard lk(m_mtx);
			return m_cfg.localDelay;
		}

		void WiiuNetCoreTransport::SetInputDelay(int delay)
		{
			std::lock_guard lk(m_mtx);
			const int clamped = std::clamp(delay, kMinInputDelayFrames, kMaxInputDelayFrames);
			m_userDelayOverridden = true;
			m_userOverrideDelayFrames = clamped;
			m_cfg.localDelay = clamped;
			(void)m_adapter.UpdateLocalDelayBeforeStart(clamped);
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
			// If an async pre-match connect is already in flight, wait for it to finish cleanly
			// so we reuse the live connected adapter with zero double-bind.
			JoinAsyncConnectThread();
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

		void WiiuNetCoreTransport::StopSession(bool preserveTransport)
		{
			CancelPreMatchAsync();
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
				m_configured.store(false, std::memory_order_release);
				m_adapter.Shutdown();
			}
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
				const float liveRtt = SampleLivePeerRttMsLocked();
				const float liveJitter = SampleLivePeerJitterMsLocked();
				if (liveJitter > 0.0f && std::isfinite(liveJitter))
				{
					m_lastMeasuredPeerJitterMs = liveJitter;
					// Track in-match peak jitter without overwriting cross-game peer history!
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
							est.effectiveRttMs, est.effectiveJitterMs, m_lastMmDefaultDelay);
						m_autoDelayAppliedForMatch = true;
						if (nextDelay != m_cfg.localDelay && m_adapter.UpdateLocalDelayBeforeStart(nextDelay))
							m_cfg.localDelay = nextDelay;
					}
				}
				const int peerSlot = PickPrimaryRemoteSlot(m_cfg);
				const auto curRoute = m_adapter.PeerRoute(peerSlot);
				if (m_adapter.RelayActive())
				{
					switch (curRoute)
					{
					case wiiunet::RelayRouteKind::kDirectP2P:     m_lastLiveRouteForSummary = "direct-v4"; break;
					case wiiunet::RelayRouteKind::kDirectIPv6:    m_lastLiveRouteForSummary = "direct-v6"; break;
					case wiiunet::RelayRouteKind::kRegionalRelay: m_lastLiveRouteForSummary = "relay"; break;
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
				const int peerSlot = PickPrimaryRemoteSlot(m_cfg);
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

		void WiiuNetCoreTransport::PaceAndSampleSubframe(uint64_t nextInputFrame,
		                                                 const std::function<Rollback::PadInput(double phase)>& sampleLocal)
		{
			m_adapter.PaceAndSampleSubframe(static_cast<int32_t>(nextInputFrame), sampleLocal);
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
			const int peerSlot = PickPrimaryRemoteSlot(m_cfg);
			const auto liveRouteKind = m_adapter.RelayActive()
				? m_adapter.PeerRoute(peerSlot)
				: wiiunet::RelayRouteKind::kUnconnected;
			if (m_adapter.RelayActive())
			{
				switch (liveRouteKind)
				{
				case wiiunet::RelayRouteKind::kDirectP2P:     m.route = "direct-v4"; break;
				case wiiunet::RelayRouteKind::kDirectIPv6:    m.route = "direct-v6"; break;
				case wiiunet::RelayRouteKind::kRegionalRelay: m.route = "relay"; break;
				default:                                      m.route = m_lastLiveRouteForSummary; break;
				}
				m.relayLegMs = ResolveRouteRelayLegMs(m_adapter, liveRouteKind);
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
			m.inputDelay = m_cfg.localDelay;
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
			const int peerSlot = PickPrimaryRemoteSlot(m_cfg);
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
			char buf[512]{};
			std::snprintf(buf, sizeof(buf),
				"[RollbackNet] P%d SUMMARY (4Glory/WiiuNet %dP route=%s): frames=%llu confirmed=%d delay=%df (%s) rtt=%.1fms jitter=%.1fms rollbacks=%llu (avgDepth=%.2f maxDepth=%llu) stalls=%llu desyncs=%llu peerFollowFrames=%llu tx=%llu rx=%llu stallPolls=%llu",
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
				static_cast<unsigned long long>(st.stallPolls));
			EmitLog(buf);
		}

		void WiiuNetCoreTransport::RequestStop() noexcept
		{
			m_adapter.RequestStop();
		}

		void WiiuNetCoreTransport::SetPostMatchStallTimeoutUs(uint64_t timeoutUs) noexcept
		{
			m_adapter.SetPostMatchStallTimeoutUs(timeoutUs);
		}

		size_t WiiuNetCoreTransport::FlushMatchEndInputTail(uint32_t tailFrames) noexcept
		{
			return m_adapter.FlushMatchEndInputTail(tailFrames);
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
			bool matchedAny = false;
			for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
			{
				if (s == m_cfg.localSlot)
					continue;
				const std::string& key = m_remotePeerKeys[static_cast<size_t>(s)];
				if (key.empty())
					continue;
				if (m_peerQualityCacheByKey.size() >= 64u && m_peerQualityCacheByKey.find(key) == m_peerQualityCacheByKey.end())
					m_peerQualityCacheByKey.erase(m_peerQualityCacheByKey.begin());
				const auto est = m_peerQualityCacheByKey[key].ObserveProbe(probeRttMs, probeJitterMs);
				worst.effectiveRttMs = std::max(worst.effectiveRttMs, est.effectiveRttMs);
				worst.effectiveJitterMs = std::max(worst.effectiveJitterMs, est.effectiveJitterMs);
				worst.retainedJitterMs = std::max(worst.retainedJitterMs, est.retainedJitterMs);
				matchedAny = true;
			}
			if (!matchedAny)
			{
				PeerLinkQualityState tmp{};
				return tmp.ObserveProbe(probeRttMs, probeJitterMs);
			}
			return worst;
		}

		PeerLinkQualityEstimate WiiuNetCoreTransport::ResolvePeerQualityLocked(float liveRttMs, float liveJitterMs) const noexcept
		{
			PeerLinkQualityEstimate worst{};
			bool matchedAny = false;
			for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
			{
				if (s == m_cfg.localSlot)
					continue;
				const std::string& key = m_remotePeerKeys[static_cast<size_t>(s)];
				if (key.empty())
					continue;
				const auto it = m_peerQualityCacheByKey.find(key);
				const PeerLinkQualityEstimate est = (it != m_peerQualityCacheByKey.end())
					? it->second.ResolveEffective(liveRttMs, liveJitterMs)
					: PeerLinkQualityState{}.ResolveEffective(liveRttMs, liveJitterMs);
				worst.effectiveRttMs = std::max(worst.effectiveRttMs, est.effectiveRttMs);
				worst.effectiveJitterMs = std::max(worst.effectiveJitterMs, est.effectiveJitterMs);
				worst.retainedJitterMs = std::max(worst.retainedJitterMs, est.retainedJitterMs);
				matchedAny = true;
			}
			if (!matchedAny)
				return PeerLinkQualityState{}.ResolveEffective(liveRttMs, liveJitterMs);
			return worst;
		}

		void WiiuNetCoreTransport::RecordPeerMatchQualityLocked(float rttMs, float endJitterMs, float peakJitterMs) noexcept
		{
			const float safeRtt = PeerLinkQualityState::SanitizeRtt(rttMs);
			const float safeEndJit = PeerLinkQualityState::SanitizeJitter(endJitterMs);
			const float safePeakJit = PeerLinkQualityState::SanitizeJitter(peakJitterMs);
			if (!(safeRtt > 0.0f) && !(safeEndJit > 0.0f) && !(safePeakJit > 0.0f))
				return;
			for (int s = 0; s < m_cfg.numPlayers && s < wiiunet::kMaxPlayers; ++s)
			{
				if (s == m_cfg.localSlot)
					continue;
				const std::string& key = m_remotePeerKeys[static_cast<size_t>(s)];
				if (key.empty())
					continue;
				if (m_peerQualityCacheByKey.size() >= 64u && m_peerQualityCacheByKey.find(key) == m_peerQualityCacheByKey.end())
					m_peerQualityCacheByKey.erase(m_peerQualityCacheByKey.begin());
				m_peerQualityCacheByKey[key].ObserveMatch(safeRtt, safeEndJit, safePeakJit);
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
				rttMs, jitterMs, m_lastMmDefaultDelay);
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

	Rollback::ITransportAdapter* GetTransportAdapter() noexcept
	{
		return &Detail::g_transport;
	}

	bool ConfigureWiiuNetHandover(const BrawlOnlineCore::MatchHandover& handover,
	                              uint8_t gcSlotMask,
	                              std::string* errOut)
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
					errOut);
			}
		}
		return Detail::g_transport.ConfigureFromHandover(
			handover, Detail::g_activeManifestSha256, gcSlotMask, &Detail::g_portRes, errOut);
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

	bool ResetWiiuNetForNextMatch(uint32_t nextMatchIndex, uint64_t nextMatchSeed, bool isSaltyRunback)
	{
		return Detail::g_transport.ResetForNextMatch(nextMatchIndex, nextMatchSeed, isSaltyRunback);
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
} // namespace ForGloryOnline::CoreBackend
