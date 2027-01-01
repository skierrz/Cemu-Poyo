#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/CoreBackendRoomWatch.h"
#include "Cafe/Online/ForGlory/CoreBackendNatTraversal.h"
#include "Cafe/Online/ForGlory/CoreBackendSpectate.h"
#include "Cafe/Online/ForGlory/ForGloryChatClient.h"
#include "smash4_online/plugins/mod_ruleset_plugin.h"

#include <picojson.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

namespace ForGloryOnline::CoreBackend
{
	namespace Detail
	{
		std::atomic<bool> g_active{ false };
		std::mutex g_mtx;
		std::mutex g_cbMtx;
		bool g_initialized = false;
		bool g_offlineOnlyLaunch = false;
		bool g_trainingModpackLaunch = false;
		BrawlOnlineCore::HostCallbacks g_callbacks{};

		std::filesystem::path g_onlineDir;
		std::string g_mmHost = kDefaultMmHost;
		uint16_t g_mmPort = kDefaultMmPort;
		bool g_mmHostExplicit = false;
		bool g_mmPortExplicit = false;
		std::string g_accountsUrl = kDefaultAccountsUrl;
		bool g_accountsUrlExplicit = false;
		std::string g_region = kDefaultRegion;
		std::string g_relayHostOverride;
		uint16_t g_relayPortOverride = 0u;
		uint16_t g_maxPingMs = 120u;
		bool g_relayOnly = false;
		bool g_directOnly = false;
		std::array<uint8_t, 32> g_activeManifestSha256{};

		ParsedRelayPolicySetting ParseRelayPolicySetting(const char* rawPolicyEnv, bool relayOnlyEnv) noexcept
		{
			ParsedRelayPolicySetting out{};
			if (relayOnlyEnv)
			{
				out.relayOnly = true;
				return out;
			}
			if (!rawPolicyEnv || !rawPolicyEnv[0])
				return out;
			std::string norm;
			const char* p = rawPolicyEnv;
			while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
				++p;
			const char* end = p + std::strlen(p);
			while (end > p && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n'))
				--end;
			norm.reserve(static_cast<size_t>(end - p));
			for (const char* cur = p; cur < end; ++cur)
			{
				const char c = *cur;
				norm.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
			}
			if (norm == "relay-only" || norm == "relay_only" || norm == "relay")
			{
				out.relayOnly = true;
			}
			else if (norm == "direct" || norm == "direct-only" || norm == "direct_only")
			{
				out.directOnly = true;
			}
			return out;
		}
		bool g_activeManifestExplicitlySet = false;
		std::string g_currentScene = "Boot";

		bool TryResolveManifestSha256FromEnvCore(std::array<uint8_t, 32>& out) noexcept
		{
			if (const char* v = LookupEnv4Glory("MANIFEST_SHA256"); v && v[0] && ParseHexSha256(v, out))
				return true;
			if (const char* v = LookupEnv4Glory("MANIFEST"); v && v[0] && ParseHexSha256(v, out))
				return true;
			return false;
		}
		uint8_t g_roomScreen = 1u; // 1=Menus, 2=OnlineCss, 3=Room, 4=Searching/Busy, 5=Match

		CoreNetHost g_netHost;
		smash4_online::MatchmakingClient g_mmClient(g_netHost, nullptr);
		smash4_online::SearchGames g_searchGames{};
		bool g_pairedRequeueActive = false;
		std::string g_pairedOpponentTag;
		std::optional<smash4_online::PlayInSwitchRequest> g_activePlayInSwitch;
		uint64_t g_playInSwitchSeq = 0u;

		void ClearPlayInSwitchLocked() noexcept
		{
			g_activePlayInSwitch.reset();
		}

		smash4_online::UserIdentity g_userIdentity{};
		std::filesystem::file_time_type g_userJsonMtime{};
		bool g_userJsonLoaded = false;
		uint64_t g_lastUserCheckMs = 0u;
		uint64_t g_clientId = 1ull;

		BrawlOnlineCore::SearchMode g_searchMode = BrawlOnlineCore::SearchMode::Unranked;
		std::string g_searchConnectCode;
		uint8_t g_directMaxPlayers = 2u;
		bool g_directTeams = false;
		uint8_t g_directTeamId = 0xFFu;
		std::string g_lastSearchError;
		SearchAckWatchdog g_searchAckWatchdog{};
		uint64_t g_searchAckRebindMsOverride = 0u;
		uint64_t g_searchAckAbortMsOverride = 0u;
		uint32_t g_searchAckRebindCount = 0u;
		bool g_searchAckTimedOut = false;
		smash4_online::MatchQueueMode g_activeSearchQueueMode = smash4_online::MatchQueueMode::kForGlory1v1;
		uint8_t g_activeSearchMaxPlayers = 2u;
		bool g_activeSearchIsDirectRoomJoin = false;
		bool g_directAutoCreatePending = false;
		std::string g_activeDirectCode;
		bool g_handoverConsumed = false;
		bool g_hasStoredAssignment = false;
		smash4_online::MatchAssignment g_storedAssignment{};
		smash4_online::MatchHandoverPlan g_storedHandoverPlan{};
		bool g_hasStoredHandoverPlan = false;

		BrawlOnlineCore::RoomSnapshot g_room{};
		std::vector<RoomRulesetDefinition> g_roomRulesetCatalog;
		uint32_t g_lastReportedSetGame = 0u;
		MatchmakingTimingState g_mmTimingState{};
		std::vector<wiiunet::RelayRegionEndpoint> g_knownRelays;
		bool g_relaysFetchInFlight = false;
		std::string g_netplayNetworkCidr;
		uint16_t g_manualPort = 0u;
		namespace
		{
			// Leaf synchronization primitives (NEVER nest g_mtx or m_mtx inside g_natMetaMtx).
			std::mutex g_natMetaMtx;
			std::vector<wiiunet::RelayRegionEndpoint> g_knownRelaysLeaf;
			std::string g_netplayNetworkCidrLeaf;
			std::atomic<uint32_t> g_internetLocalIpv4BeAtomic{ 0u };

			void PublishKnownRelaysLeaf(const std::vector<wiiunet::RelayRegionEndpoint>& relays)
			{
				std::lock_guard lk(g_natMetaMtx);
				g_knownRelaysLeaf = relays;
			}

			void PublishNetplayNetworkLeaf(const std::string& cidr)
			{
				{
					std::lock_guard lk(g_natMetaMtx);
					g_netplayNetworkCidrLeaf = cidr;
				}
				NatTraversal::GlobalNatTraversal().SetChosenNetworkCidr(cidr);
			}

			std::vector<wiiunet::RelayRegionEndpoint> ParseRelaysEnvOverride()
			{
				std::vector<wiiunet::RelayRegionEndpoint> out;
				const char* raw = LookupEnv4Glory("BACKUP_RELAYS");
				if (!raw || !raw[0])
					return out;
				std::string_view sv(raw);
				while (!sv.empty())
				{
					const size_t comma = sv.find(',');
					const std::string_view part = (comma == std::string_view::npos) ? sv : sv.substr(0u, comma);
					sv = (comma == std::string_view::npos) ? std::string_view{} : sv.substr(comma + 1u);
					const std::string item = TrimAscii(part);
					if (item.empty())
						continue;
					std::string region;
					std::string hp = item;
					const size_t eq = item.find('=');
					if (eq != std::string::npos)
					{
						region = TrimAscii(item.substr(0u, eq));
						hp = TrimAscii(item.substr(eq + 1u));
					}
					std::string host;
					uint16_t port = 0u;
					if (ParseHostPort(hp, host, port, 0u) && !host.empty() && port != 0u)
					{
						bool standby = false;
						if (region.size() > 8u &&
						    ToLowerAscii(region.substr(region.size() - 8u)) == ":standby")
						{
							standby = true;
							region = TrimAscii(region.substr(0u, region.size() - 8u));
						}
						wiiunet::RelayRegionEndpoint ep{};
						ep.region_id = region;
						ep.host = std::move(host);
						ep.port = port;
						ep.standby = standby;
						out.push_back(std::move(ep));
					}
				}
				return out;
			}

			bool ParseRelaysJsonArray(const picojson::value& arrVal,
			                          std::vector<wiiunet::RelayRegionEndpoint>& out)
			{
				if (!arrVal.is<picojson::array>())
					return false;
				std::vector<wiiunet::RelayRegionEndpoint> parsed;
				for (const auto& item : arrVal.get<picojson::array>())
				{
					if (!item.is<picojson::object>())
						continue;
					const auto& o = item.get<picojson::object>();
					auto itHost = o.find("host");
					auto itPort = o.find("port");
					if (itHost == o.end() || !itHost->second.is<std::string>() ||
					    itPort == o.end() || !itPort->second.is<double>())
					{
						continue;
					}
					const std::string host = TrimAscii(itHost->second.get<std::string>());
					const double p = itPort->second.get<double>();
					if (host.empty() || p < 1.0 || p > 65535.0)
						continue;
					std::string region;
					if (auto itReg = o.find("region"); itReg != o.end() && itReg->second.is<std::string>())
						region = TrimAscii(itReg->second.get<std::string>());
					bool standby = false;
					if (auto itSt = o.find("standby"); itSt != o.end() && itSt->second.is<bool>())
						standby = itSt->second.get<bool>();
					wiiunet::RelayRegionEndpoint ep{};
					ep.region_id = region;
					ep.host = host;
					ep.port = static_cast<uint16_t>(p);
					ep.standby = standby;
					parsed.push_back(std::move(ep));
					// Dual-stack single-relay IPv6 backup: when /v1/relays provides an "ipv6" literal
					// (e.g. 2600:3c05::2000:efff:fe84:60a), emit a standby IPv6 backup endpoint so
					// RelayClient can fail over onto IPv6 when IPv4 relay traffic is impaired.
					if (auto itV6 = o.find("ipv6"); itV6 != o.end() && itV6->second.is<std::string>())
					{
						const std::string host6 = TrimAscii(itV6->second.get<std::string>());
						if (!host6.empty() && host6 != host)
						{
							wiiunet::RelayRegionEndpoint ep6{};
							ep6.region_id = region;
							ep6.host = host6;
							ep6.port = static_cast<uint16_t>(p);
							ep6.standby = true;
							parsed.push_back(std::move(ep6));
						}
					}
				}
				if (parsed.empty())
					return false;
				out = std::move(parsed);
				return true;
			}

			std::string ReadLauncherSettingsNetplayNetwork(const std::filesystem::path& onlineDir)
			{
				if (onlineDir.empty())
					return {};
				const std::filesystem::path settingsPath = onlineDir.parent_path() / "settings.json";
				std::error_code ec;
				if (!std::filesystem::is_regular_file(settingsPath, ec))
					return {};
				std::ifstream sf(settingsPath, std::ios::in | std::ios::binary);
				if (!sf.is_open())
					return {};
				std::ostringstream ss;
				ss << sf.rdbuf();
				const std::string text = ss.str();
				picojson::value root;
				if (!Hygiene::ValidateJsonNestingDepth(text) ||
				    !picojson::parse(root, text).empty() || !root.is<picojson::object>())
				{
					return {};
				}
				const auto& obj = root.get<picojson::object>();
				if (auto it = obj.find("netplayNetwork"); it != obj.end() && it->second.is<std::string>())
					return TrimAscii(it->second.get<std::string>());
				if (auto itS = obj.find("settings"); itS != obj.end() && itS->second.is<picojson::object>())
				{
					const auto& sub = itS->second.get<picojson::object>();
					if (auto it = sub.find("netplayNetwork"); it != sub.end() && it->second.is<std::string>())
						return TrimAscii(it->second.get<std::string>());
				}
				return {};
			}
		} // namespace

		bool ParseRelaysJsonString(
			std::string_view jsonText,
			std::vector<wiiunet::RelayRegionEndpoint>& out)
		{
			picojson::value root;
			const std::string copy(jsonText);
			if (!Hygiene::ValidateJsonNestingDepth(copy) || !picojson::parse(root, copy).empty())
				return false;
			return ParseRelaysJsonArray(root, out);
		}

		std::vector<wiiunet::RelayRegionEndpoint> BuildBackupRelaysList(
			const std::vector<wiiunet::RelayRegionEndpoint>& known,
			std::string_view primaryHost,
			uint16_t primaryPort,
			size_t maxBackups,
			std::string_view primaryRegion,
			const std::vector<wiiunet::RelayRegionEndpoint>& matchBackups)
		{
			std::vector<wiiunet::RelayRegionEndpoint> out;
			if (maxBackups == 0u || (known.empty() && matchBackups.empty()))
				return out;
			const std::string primaryLow = ToLowerAscii(TrimAscii(primaryHost));
			const std::string regionLow = ToLowerAscii(TrimAscii(primaryRegion));
			const bool hasPrimary = !primaryLow.empty() && primaryPort != 0u;
			const bool primaryIsLoopback = hasPrimary && NatTraversal::IsLoopbackHostString(primaryLow);
			auto tryPush = [&](const wiiunet::RelayRegionEndpoint& ep) {
				if (out.size() >= maxBackups)
					return;
				const std::string hostLow = ToLowerAscii(TrimAscii(ep.host));
				if (hostLow.empty() || ep.port == 0u)
					return;
				if (hasPrimary && hostLow == primaryLow && ep.port == primaryPort)
					return;
				const bool epIsLoopback = NatTraversal::IsLoopbackHostString(hostLow);
				if (hasPrimary && epIsLoopback != primaryIsLoopback)
					return;
				for (const auto& prev : out)
				{
					if (ToLowerAscii(prev.host) == hostLow && prev.port == ep.port)
						return;
				}
				out.push_back(ep);
			};

			// Tier 0: MatchFound-provided resolved warm-standby / backup endpoints (guaranteed live & auth-compatible).
			for (const auto& ep : matchBackups)
			{
				wiiunet::RelayRegionEndpoint tagged = ep;
				if (tagged.region_id.empty() && !regionLow.empty())
					tagged.region_id = regionLow;
				tagged.standby = true;
				tryPush(tagged);
			}

			// Tier 1..4: Ordered priority over known relays from GET /v1/relays / user.json / FORGLORY_BACKUP_RELAYS:
			//   1. Same-region warm standby (standby == true)
			//   2. Any standby (when primaryRegion is empty or other-region standby)
			//   3. Same-region non-standby alternate
			//   4. Other-region non-standby fallback
			// Prioritizing standby entries ahead of non-standby entries also ensures a primary DNS alias
			// (e.g. relay.4glory.gg when MatchFound sent an IPv4 literal) never evicts the warm standby.
			auto sameRegion = [&](const wiiunet::RelayRegionEndpoint& ep) {
				return !regionLow.empty() && ToLowerAscii(TrimAscii(ep.region_id)) == regionLow;
			};
			for (const auto& ep : known)
			{
				if (ep.standby && sameRegion(ep))
					tryPush(ep);
			}
			for (const auto& ep : known)
			{
				if (ep.standby && !sameRegion(ep))
					tryPush(ep);
			}
			for (const auto& ep : known)
			{
				if (!ep.standby && sameRegion(ep))
					tryPush(ep);
			}
			for (const auto& ep : known)
			{
				if (!ep.standby && !sameRegion(ep))
					tryPush(ep);
			}
			return out;
		}

		void PopulatePeerConnectTokens(uint32_t matchId,
		                               uint64_t matchConnectToken,
		                               int localSlot,
		                               int numPlayers,
		                               uint32_t selfExtIpv4Be,
		                               uint16_t selfExtPort,
		                               const std::vector<wiiunet::RelayPeerTarget>& peers,
		                               std::array<uint64_t, wiiunet::kMaxPlayers>& outTokens) noexcept
		{
			outTokens.fill(0u);
			if (matchId == 0u || matchConnectToken == 0u ||
			    localSlot < 0 || localSlot >= wiiunet::kMaxPlayers)
			{
				return;
			}
			const uint32_t selfIpEff = (selfExtIpv4Be != 0u && selfExtPort != 0u) ? selfExtIpv4Be : 0u;
			const uint16_t selfPortEff = (selfExtIpv4Be != 0u && selfExtPort != 0u) ? selfExtPort : 0u;
			const int clampedPlayers = std::clamp(numPlayers, 2, wiiunet::kMaxPlayers);
			for (const auto& tgt : peers)
			{
				if (tgt.slot < 0 || tgt.slot >= clampedPlayers || tgt.slot == localSlot)
					continue;
				const uint32_t peerExtBe = (!tgt.external_host.empty() && tgt.external_port != 0u)
					? wiiunet::udp::string_to_ipv4_be(tgt.external_host)
					: 0u;
				const uint16_t peerExtPort = (peerExtBe != 0u) ? tgt.external_port : 0u;
				const bool hasDirectCand =
					(peerExtBe != 0u && peerExtPort != 0u) ||
					(!tgt.lan_host.empty() && tgt.lan_port != 0u) ||
					(!tgt.ipv6_host.empty() && tgt.ipv6_port != 0u);
				if (!hasDirectCand)
					continue;
				outTokens[static_cast<size_t>(tgt.slot)] = wiiunet::derive_peer_connect_token(
					matchId,
					matchConnectToken,
					static_cast<uint8_t>(localSlot),
					selfIpEff,
					selfPortEff,
					static_cast<uint8_t>(tgt.slot),
					peerExtBe,
					peerExtPort);
			}
		}

		std::vector<wiiunet::RelayRegionEndpoint> SnapshotKnownRelays()
		{
			auto envRelays = ParseRelaysEnvOverride();
			std::lock_guard lk(g_natMetaMtx);
			if (!envRelays.empty())
				return envRelays;
			return g_knownRelaysLeaf;
		}

		std::string SnapshotNetplayNetworkCidr()
		{
			if (const char* envNet = LookupEnv4Glory("NETPLAY_NETWORK"); envNet && envNet[0])
				return TrimAscii(envNet);
			if (const char* envLan = LookupEnv4Glory("LAN_IP"); envLan && envLan[0])
				return TrimAscii(envLan);
			std::lock_guard lk(g_natMetaMtx);
			return g_netplayNetworkCidrLeaf;
		}

		uint32_t SnapshotInternetLocalIpv4Be() noexcept
		{
			return g_internetLocalIpv4BeAtomic.load(std::memory_order_acquire);
		}

		uint64_t SnapshotLastRouterOpenerUs() noexcept
		{
			return g_mmTimingState.SnapshotLastRouterOpenerUs();
		}

		bool g_roomMatchStartRequested = false;
		uint64_t g_roomMatchStartRequestedAtMs = 0u;
		RoomLobbySyncState g_roomLobbySync{};
		struct RoomRulesLobbySyncState
		{
			uint32_t localPublishedSeq = 0u;
			uint32_t ackedServerSeq = 0u;
			uint32_t lastAppliedServerSeq = 0u;
			uint64_t lastPublishedHash = 0ull;
			uint64_t lastTxMs = 0ull;
			uint8_t retries = 0u;
			bool dirty = false;
			bool subscribedOnServer = false;

			void OnLobbyReset() noexcept
			{
				lastTxMs = 0ull;
				retries = 0u;
				subscribedOnServer = false;
				ackedServerSeq = 0u;
			}

			void ResetAll() noexcept
			{
				localPublishedSeq = 0u;
				ackedServerSeq = 0u;
				lastAppliedServerSeq = 0u;
				lastPublishedHash = 0ull;
				lastTxMs = 0ull;
				retries = 0u;
				dirty = false;
				subscribedOnServer = false;
			}
		};
		RoomRulesLobbySyncState g_roomRulesSync{};
		RoomRejoinState g_roomRejoin{};
		bool g_chatConfigDirty = false;
		uint8_t g_lastRoomPlayerCount = 0u;
		uint16_t g_sharedMmGameplayPort = 0u;
		bool g_ipcAutoStartRoomHost = false;
		uint8_t g_ipcExpectedMinPlayers = 2u;
		uint64_t g_roomCreatedAtMs = 0u;
		uint64_t g_lastRoomStartTryMs = 0u;
		uint64_t g_lastPresenceTxMs = 0u;
		uint8_t g_lastPresenceState = 0xFFu;
		uint32_t g_lastRoomRosterSeq = 0u;
		std::string g_lastRoomRosterCode;
		bool g_hasRoomRosterSnapshot = false;
		int g_roomRosterMatchedLocalSlot = -1;
		bool g_roomOptimisticSlotMutationPending = false;
		bool g_roomReplyCountNewerThanRoster = false;
		uint64_t g_lastRoomRosterCatchupReqMs = 0u;
		uint8_t g_hostDesiredRoomMaxPlayers = 0u;
		uint8_t g_hostDesiredRoomMaxRetries = 0u;
		uint8_t g_hostPreTeamsRoomMaxPlayers = 0u;
		struct RoomRotationClientState
		{
			bool capProbeSent = false;
			bool serverConfirmedCapable = false;
			uint32_t capProbeRosterSeq = 0u;
			bool hasPendingConfig = false;
			uint8_t pendingPolicy = 0u;
			uint8_t pendingActiveSeatCap = 0u;
			uint8_t pendingMaxWinStreak = 0u;
			uint64_t lastMatchSessionSeed = 0ull;
			bool hasPendingOutcome = false;
			uint8_t outcomeRetryCount = 0u;
			uint64_t lastOutcomeRetryMs = 0u;
			uint32_t outcomeRosterSeqBaseline = 0u;
			smash4_online::RoomMatchOutcomeWire pendingOutcome{};

			void Reset() noexcept
			{
				capProbeSent = false;
				serverConfirmedCapable = false;
				capProbeRosterSeq = 0u;
				hasPendingConfig = false;
				pendingPolicy = 0u;
				pendingActiveSeatCap = 0u;
				pendingMaxWinStreak = 0u;
				lastMatchSessionSeed = 0ull;
				hasPendingOutcome = false;
				outcomeRetryCount = 0u;
				lastOutcomeRetryMs = 0u;
				outcomeRosterSeqBaseline = 0u;
				pendingOutcome = smash4_online::RoomMatchOutcomeWire{};
			}
		};
		RoomRotationClientState g_roomRotation{};
		uint64_t g_lastNotEnoughPlayersLogMs = 0u;
		bool g_lastSentRoomMemberStateValid = false;
		std::string g_lastSentRoomMemberCode;
		uint8_t g_lastSentRoomMemberFlags = 0u;
		uint8_t g_lastSentRoomMemberFighter = kMmFighterNone;
		uint8_t g_lastSentRoomMemberCostume = 0u;
		uint8_t g_lastSentRoomMemberTeam = smash4_online::kMatchNoTeam;

		std::string ToUpperAscii(std::string_view raw)
		{
			std::string s = TrimAscii(raw);
			for (char& c : s)
				c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
			return s;
		}

		static constexpr uint8_t kHostRoomCapMaxRetries = 3u;

		void SyncHostContiguousOpenSlotsLocked(uint8_t cap) noexcept
		{
			for (size_t i = 0u; i < g_room.slots.size(); ++i)
				g_room.slots[i].open = (i < static_cast<size_t>(cap)) || g_room.slots[i].occupied;
		}

		void ReconcileHostRoomCapacityLocked(uint8_t authoritativeMaxP,
		                                     uint8_t authoritativeCurP,
		                                     bool hasConfirmedMmMax,
		                                     bool countRetryAttempt,
		                                     bool& outHostCapPending) noexcept
		{
			outHostCapPending = false;
			if (!g_room.isHost)
			{
				g_hostPreTeamsRoomMaxPlayers = 0u;
				g_room.maxPlayers = authoritativeMaxP;
				return;
			}
			if (g_hostDesiredRoomMaxPlayers >= 2u &&
			    g_hostDesiredRoomMaxPlayers <= static_cast<uint8_t>(wiiunet::kMaxPlayers))
			{
				const bool serverConfirmed = hasConfirmedMmMax && (authoritativeMaxP == g_hostDesiredRoomMaxPlayers);
				const bool impossibleDueToMembers = hasConfirmedMmMax && (authoritativeCurP > g_hostDesiredRoomMaxPlayers);
				const bool invalidTeamsOdd = g_room.teams && ((g_hostDesiredRoomMaxPlayers % 2u) != 0u);
				if (serverConfirmed || impossibleDueToMembers || invalidTeamsOdd)
				{
					g_hostDesiredRoomMaxPlayers = 0u;
					g_hostDesiredRoomMaxRetries = 0u;
					g_room.maxPlayers = authoritativeMaxP;
					SyncHostContiguousOpenSlotsLocked(authoritativeMaxP);
				}
				else if (hasConfirmedMmMax && countRetryAttempt)
				{
					if (g_hostDesiredRoomMaxRetries >= kHostRoomCapMaxRetries)
					{
						g_hostDesiredRoomMaxPlayers = 0u;
						g_hostDesiredRoomMaxRetries = 0u;
						g_room.maxPlayers = authoritativeMaxP;
						SyncHostContiguousOpenSlotsLocked(authoritativeMaxP);
					}
					else
					{
						++g_hostDesiredRoomMaxRetries;
						g_room.maxPlayers = g_hostDesiredRoomMaxPlayers;
						outHostCapPending = true;
					}
				}
				else
				{
					g_room.maxPlayers = g_hostDesiredRoomMaxPlayers;
					outHostCapPending = true;
				}
			}
			if (g_hostDesiredRoomMaxPlayers == 0u)
			{
				if (hasConfirmedMmMax)
				{
					g_room.maxPlayers = authoritativeMaxP;
					SyncHostContiguousOpenSlotsLocked(authoritativeMaxP);
				}
				else
				{
					uint8_t openCnt = 0u;
					for (const auto& sl : g_room.slots)
					{
						if (sl.open)
							++openCnt;
					}
					g_room.maxPlayers = std::clamp<uint8_t>(openCnt, 2u, authoritativeMaxP);
				}
			}
		}

		void ResetRoomRosterStateLocked() noexcept
		{
			g_lastRoomRosterSeq = 0u;
			g_lastRoomRosterCode.clear();
			g_hasRoomRosterSnapshot = false;
			g_roomRosterMatchedLocalSlot = -1;
			g_roomOptimisticSlotMutationPending = false;
			g_roomReplyCountNewerThanRoster = false;
			g_lastRoomRosterCatchupReqMs = 0u;
			g_hostDesiredRoomMaxPlayers = 0u;
			g_hostDesiredRoomMaxRetries = 0u;
			g_hostPreTeamsRoomMaxPlayers = 0u;
			g_roomRotation.capProbeSent = false;
			g_lastNotEnoughPlayersLogMs = 0u;
			g_roomLobbySync.Reset();
			g_roomRulesSync.OnLobbyReset();
			g_lastSentRoomMemberStateValid = false;
			g_lastSentRoomMemberCode.clear();
			g_lastSentRoomMemberFlags = 0u;
			g_lastSentRoomMemberFighter = kMmFighterNone;
			g_lastSentRoomMemberCostume = 0u;
			g_lastSentRoomMemberTeam = smash4_online::kMatchNoTeam;
			g_roomMatchStartRequestedAtMs = 0u;
		}

		void ClearLocalRoomReadyLocked() noexcept
		{
			g_roomMatchStartRequested = false;
			g_roomMatchStartRequestedAtMs = 0u;
			g_roomLobbySync.localIntendedReady = false;
			g_roomLobbySync.serverConfirmedReady = false;
			g_roomLobbySync.readyReconcileTxMs = 0u;
			if (g_room.localSlot >= 0 && g_room.localSlot < static_cast<int>(g_room.slots.size()))
				g_room.slots[static_cast<size_t>(g_room.localSlot)].ready = false;
			g_lastSentRoomMemberStateValid = false;
		}

		void StagePendingRoomRotationConfigLocked(uint8_t rotationPolicy, uint8_t activeSeatCap, uint8_t maxWinStreak) noexcept
		{
			const uint8_t normPolicy = static_cast<uint8_t>(smash4_online::normalize_room_rotation_mode(rotationPolicy));
			const uint8_t normCap = (activeSeatCap == 0u) ? 0u : std::clamp<uint8_t>(activeSeatCap, 2u, 4u);
			const uint8_t normStreak = (normPolicy == static_cast<uint8_t>(smash4_online::RoomRotationMode::kWinnerStays))
				? std::min<uint8_t>(maxWinStreak, smash4_online::kMaxRoomRotationWinStreak)
				: 0u;
			g_roomRotation.hasPendingConfig = true;
			g_roomRotation.pendingPolicy = normPolicy;
			g_roomRotation.pendingActiveSeatCap = normCap;
			g_roomRotation.pendingMaxWinStreak = normStreak;
			g_room.rotationPolicy = normPolicy;
			g_room.activeSeatCap = smash4_online::resolve_effective_active_seat_cap(
				static_cast<smash4_online::RoomRotationMode>(normPolicy),
				normCap,
				g_room.maxPlayers,
				g_room.teams);
			g_room.maxWinStreak = normStreak;
		}

		void SendRoomRotationConfigLocked(bool applyConfig,
		                                  uint8_t rotationPolicy,
		                                  uint8_t activeSeatCap,
		                                  uint8_t maxWinStreak)
		{
			if (!g_initialized || g_clientId == 0ull || !g_room.inRoom || g_room.code.empty())
				return;
			if (g_searchMode == BrawlOnlineCore::SearchMode::Direct && !g_activeDirectCode.empty())
				return;
			if (g_handoverConsumed ||
			    g_mmClient.state() == smash4_online::MatchmakingState::kMatchFound ||
			    !g_mmSock.IsOpen())
			{
				return;
			}
			const std::string normCode = ToUpperAscii(g_room.code);
			if (normCode.empty() || normCode.size() > smash4_online::kMmRoomCodeMax)
				return;
			smash4_online::RoomRotationConfigWire pkt{};
			pkt.client_id = g_clientId;
			pkt.room_code = normCode;
			pkt.rotation_policy = smash4_online::normalize_room_rotation_mode(rotationPolicy);
			pkt.active_seat_cap = (activeSeatCap == 0u) ? 0u : std::clamp<uint8_t>(activeSeatCap, 2u, 4u);
			pkt.max_win_streak = (pkt.rotation_policy == smash4_online::RoomRotationMode::kWinnerStays)
				? std::min<uint8_t>(maxWinStreak, smash4_online::kMaxRoomRotationWinStreak)
				: 0u;
			pkt.flags = applyConfig
				? smash4_online::kRoomRotCfgFlagApplyConfig
				: smash4_online::kRoomRotCfgFlagCapProbe;
			pkt.has_account =
				g_userIdentity.present &&
				g_userIdentity.uuid_valid &&
				!g_userIdentity.play_key.empty() &&
				g_userIdentity.play_key.size() <= smash4_online::kPlayKeyWireMax;
			if (pkt.has_account)
			{
				pkt.uid = g_userIdentity.uuid;
				pkt.play_key = g_userIdentity.play_key;
			}
			std::vector<uint8_t> wire;
			if (!smash4_online::encode_room_rotation_config_wire(pkt, wire))
				return;
			if (g_mmSock.SendDatagram(wire.data(), wire.size()))
			{
				if (!g_roomRotation.capProbeSent)
					g_roomRotation.capProbeRosterSeq = g_lastRoomRosterSeq;
				g_roomRotation.capProbeSent = true;
				if (applyConfig)
				{
					g_roomRotation.capProbeRosterSeq = g_lastRoomRosterSeq;
					g_roomRotation.hasPendingConfig = false;
				}
			}
		}

		bool SendPendingRoomMatchOutcomeLocked(bool allowFireAndForget)
		{
			if (!g_initialized || !g_roomRotation.hasPendingOutcome)
				return false;
			std::vector<uint8_t> wire;
			if (!smash4_online::encode_room_match_outcome_wire(g_roomRotation.pendingOutcome, wire))
			{
				g_roomRotation.hasPendingOutcome = false;
				return false;
			}
			const bool canUsePrimary = !g_handoverConsumed && g_mmSock.IsOpen();
			if (canUsePrimary)
			{
				return g_mmSock.SendDatagram(wire.data(), wire.size());
			}
			else if (allowFireAndForget)
			{
				return g_mmSock.SendFireAndForgetToConfiguredPeer(wire.data(), wire.size());
			}
			return false;
		}

		bool SendIdempotentRoomIpv6RefreshLocked()
		{
			if (!g_initialized || g_relayOnly || g_handoverConsumed || !g_mmSock.IsOpen())
				return false;
			if (g_mmClient.state() != smash4_online::MatchmakingState::kInRoom)
				return false;
			const std::string rawCode = !g_mmClient.room_code().empty() ? g_mmClient.room_code() : g_room.code;
			std::string normCode;
			if (rawCode.empty() || !smash4_online::normalize_room_or_connect_code(rawCode, normCode))
				return false;
			const smash4_online::MatchmakingClientConfig cfg = g_mmClient.config();
			if (!cfg.local_ipv6.valid || cfg.local_ipv6.port == 0u)
				return false;
			const std::array<uint8_t, 32> manifest = g_netHost.active_manifest_sha256();
			bool manifestNonZero = false;
			for (uint8_t b : manifest)
			{
				if (b != 0u)
				{
					manifestNonZero = true;
					break;
				}
			}
			if (!manifestNonZero)
				return false;

			smash4_online::MmPacket pkt{};
			pkt.type = smash4_online::MmMsgType::kRoomJoin;
			pkt.client_id = cfg.client_id;
			uint16_t flags = static_cast<uint16_t>(
				smash4_online::kMmFlagHasNetcodeVersion | smash4_online::kMmFlagRoomRulesetRev);
			if (cfg.strict_region)
				flags |= smash4_online::kMmFlagStrictRegion;
			if (cfg.gameplay_only)
				flags |= smash4_online::kMmFlagGameplayOnly;
			const bool hasAccount =
				cfg.identity.present && cfg.identity.uuid_valid && !cfg.identity.play_key.empty();
			if (hasAccount)
				flags |= smash4_online::kMmFlagHasAccount;
			if (cfg.teams_enabled)
				flags |= smash4_online::kMmFlagTeams;
			pkt.flags = flags;
			pkt.team_id = cfg.preferred_team_id;
			pkt.room_code = normCode;
			pkt.region = cfg.region;
			pkt.player_tag = cfg.player_tag;
			pkt.manifest_sha256 = manifest;
			pkt.local_ipv4_be = cfg.local_ipv4_be;
			pkt.local_port = cfg.local_port;
			pkt.local_ipv6 = cfg.local_ipv6;
			pkt.netcode_version = cfg.netcode_version;
			pkt.client_release = cfg.client_release;
			if (hasAccount)
			{
				pkt.account_uid = cfg.identity.uuid;
				pkt.play_key = cfg.identity.play_key;
			}
			std::vector<uint8_t> dgram;
			if (!smash4_online::encode_mm_packet(pkt, dgram))
				return false;
			(void)StampRoomRosterFlagOnOutboundSm4m(dgram);
			if (!g_mmSock.SendDatagram(dgram.data(), dgram.size()))
				return false;
			EmitLog("SM4M RoomJoin IPv6 refresh sent (code=" + normCode + ")");
			return true;
		}

		bool SendIdempotentQueueIpv6RefreshLocked()
		{
			if (!g_initialized || g_relayOnly || g_handoverConsumed || !g_mmSock.IsOpen())
				return false;
			if (g_mmClient.state() != smash4_online::MatchmakingState::kQueuing)
				return false;
			const smash4_online::MatchmakingClientConfig cfg = g_mmClient.config();
			if (!cfg.local_ipv6.valid || cfg.local_ipv6.port == 0u)
				return false;
			const std::array<uint8_t, 32> manifest = g_netHost.active_manifest_sha256();
			bool manifestNonZero = false;
			for (uint8_t b : manifest)
			{
				if (b != 0u)
				{
					manifestNonZero = true;
					break;
				}
			}
			if (!manifestNonZero)
				return false;

			smash4_online::MmPacket pkt{};
			pkt.type = smash4_online::MmMsgType::kQueueJoin;
			pkt.client_id = cfg.client_id;
			pkt.queue_mode = g_activeSearchQueueMode;
			pkt.max_players = std::clamp<uint8_t>(g_activeSearchMaxPlayers, 2u, static_cast<uint8_t>(wiiunet::kMaxPlayers));
			pkt.max_ping_ms = cfg.max_ping_ms;
			pkt.measured_rtt_ms = cfg.measured_rtt_ms;
			uint16_t flags = static_cast<uint16_t>(
				smash4_online::kMmFlagHasNetcodeVersion | smash4_online::kMmFlagQueueRulesetRev);
			if (cfg.strict_region)
				flags |= smash4_online::kMmFlagStrictRegion;
			if (cfg.gameplay_only)
				flags |= smash4_online::kMmFlagGameplayOnly;
			const bool hasAccount =
				cfg.identity.present && cfg.identity.uuid_valid && !cfg.identity.play_key.empty();
			if (hasAccount)
				flags |= smash4_online::kMmFlagHasAccount;
			if (cfg.teams_enabled ||
			    g_activeSearchQueueMode == smash4_online::MatchQueueMode::kForGloryTeam ||
			    g_activeSearchQueueMode == smash4_online::MatchQueueMode::kForFunTeam)
			{
				flags |= smash4_online::kMmFlagTeams;
			}
			if (cfg.no_dlc ||
			    !ResolveEffectiveQueueGatePolicy(manifest, nullptr, GetLocalUnownedDlcStageMask()).has_full_ranked_dlc)
			{
				flags |= smash4_online::kMmFlagQueueNoDlc;
			}
			pkt.flags = flags;
			pkt.team_id = cfg.preferred_team_id;
			pkt.region = cfg.region;
			pkt.player_tag = cfg.player_tag;
			pkt.manifest_sha256 = manifest;
			pkt.local_ipv4_be = cfg.local_ipv4_be;
			pkt.local_port = cfg.local_port;
			pkt.local_ipv6 = cfg.local_ipv6;
			pkt.netcode_version = cfg.netcode_version;
			pkt.client_release = cfg.client_release;
			if (!cfg.paired_requeue &&
			    (g_activeSearchQueueMode == smash4_online::MatchQueueMode::kForGlory1v1 ||
			     g_activeSearchQueueMode == smash4_online::MatchQueueMode::kRanked1v1) &&
			    !cfg.alt_manifests.empty())
			{
				pkt.alt_manifests.reserve(std::min(cfg.alt_manifests.size(), smash4_online::kMaxAltManifests));
				for (const auto& alt : cfg.alt_manifests)
				{
					if (pkt.alt_manifests.size() >= smash4_online::kMaxAltManifests)
						break;
					bool altNonZero = false;
					for (uint8_t b : alt)
					{
						if (b != 0u)
						{
							altNonZero = true;
							break;
						}
					}
					if (!altNonZero || alt == manifest)
						continue;
					if (g_activeSearchQueueMode == smash4_online::MatchQueueMode::kRanked1v1 &&
					    smash4_online::is_canonical_no_dlc_manifest(alt))
					{
						continue;
					}
					if (std::find(pkt.alt_manifests.begin(), pkt.alt_manifests.end(), alt) != pkt.alt_manifests.end())
						continue;
					pkt.alt_manifests.push_back(alt);
				}
			}
			if (hasAccount)
			{
				pkt.account_uid = cfg.identity.uuid;
				pkt.play_key = cfg.identity.play_key;
			}
			std::vector<uint8_t> dgram;
			if (!smash4_online::encode_mm_packet(pkt, dgram))
				return false;
			if (!g_mmSock.SendDatagram(dgram.data(), dgram.size()))
				return false;
			EmitLog("SM4M QueueJoin IPv6 refresh sent");
			return true;
		}

		void RefreshKnownRelaysAsync()
		{
			std::string baseUrl;
			{
				std::lock_guard lk(g_mtx);
				if (!g_initialized || g_offlineOnlyLaunch || g_trainingModpackLaunch || g_relaysFetchInFlight || g_accountsUrl.empty())
					return;
				const bool mmIsLoopback = NatTraversal::IsLoopbackHostString(g_mmHost);
				const std::string accLow = ToLowerAscii(TrimAscii(g_accountsUrl));
				const bool accIsLoopback =
					accLow.rfind("http://127.0.0.1", 0) == 0 ||
					accLow.rfind("http://localhost", 0) == 0 ||
					accLow.rfind("http://[::1]", 0) == 0;
				if (mmIsLoopback && !accIsLoopback)
					return;
				const uint64_t nowMs = MonotonicNowMs();
				if (!g_knownRelays.empty() && g_mmTimingState.lastRelaysFetchMs != 0u &&
				    nowMs >= g_mmTimingState.lastRelaysFetchMs && (nowMs - g_mmTimingState.lastRelaysFetchMs) < 600'000ull)
				{
					return;
				}
				baseUrl = TrimAscii(g_accountsUrl);
				while (!baseUrl.empty() && baseUrl.back() == '/')
					baseUrl.pop_back();
				if (baseUrl.empty())
					return;
				g_relaysFetchInFlight = true;
			}
			EnqueueHttpRequestAsync(
				"GET",
				baseUrl + "/v1/relays",
				{},
				{},
				[](smash4_online::HttpPostResponse resp) {
					std::vector<wiiunet::RelayRegionEndpoint> parsed;
					if (resp.transport_ok && resp.http_status == 200 && !resp.body.empty() &&
					    Hygiene::ValidateJsonNestingDepth(resp.body))
					{
						picojson::value root;
						if (picojson::parse(root, resp.body).empty() && root.is<picojson::object>())
						{
							const auto& obj = root.get<picojson::object>();
							if (auto it = obj.find("relays"); it != obj.end())
								(void)ParseRelaysJsonArray(it->second, parsed);
						}
					}
					std::lock_guard lk(g_mtx);
					g_relaysFetchInFlight = false;
					if (!parsed.empty())
					{
						g_knownRelays = std::move(parsed);
						g_mmTimingState.lastRelaysFetchMs = MonotonicNowMs();
						PublishKnownRelaysLeaf(g_knownRelays);
					}
				},
				3000u);
		}

		void SendRoomMemberStateLocked(bool wantsRoster = true,
		                               bool force = false,
		                               smash4_online::RoomMemberAction hostAction = smash4_online::RoomMemberAction::kNone,
		                               uint8_t targetSlot = smash4_online::kMmTargetSlotNone)
		{
			if (!g_initialized || g_clientId == 0ull || !g_room.inRoom || g_room.code.empty())
				return;
			if (g_searchMode == BrawlOnlineCore::SearchMode::Direct && !g_activeDirectCode.empty())
				return;
			// Never send RoomMemberState (0x27) over a one-shot ephemeral socket while an active
			// match owns the handed-over UDP port (prevents poisoning room member addr/in_lobby).
			if (g_handoverConsumed ||
			    g_mmClient.state() == smash4_online::MatchmakingState::kMatchFound ||
			    !g_mmSock.IsOpen())
			{
				return;
			}
			if (g_room.localSlot < 0 || g_room.localSlot >= static_cast<int>(g_room.slots.size()))
				return;

			const std::string normCode = ToUpperAscii(g_room.code);
			if (normCode.empty() || normCode.size() > smash4_online::kMmRoomCodeMax)
				return;

			const auto& sl = g_room.slots[static_cast<size_t>(g_room.localSlot)];
			uint8_t baseFlags = 0u;
			if (sl.ready && !sl.sittingOut && !sl.watching)
				baseFlags |= kMmMemberStateReady;
			if (sl.sittingOut)
				baseFlags |= kMmMemberStateSittingOut;
			uint8_t extMaxPlayers = 0u;
			if (g_room.isHost)
			{
				baseFlags |= g_room.isPublic ? kMmMemberStateRoomPublic : kMmMemberStateRoomPrivate;
				if (g_hostDesiredRoomMaxPlayers >= 2u &&
				    g_hostDesiredRoomMaxPlayers <= static_cast<uint8_t>(wiiunet::kMaxPlayers))
				{
					extMaxPlayers = g_hostDesiredRoomMaxPlayers;
					// Populate legacy 2-bit cap bits for 2..4P rolling-deploy compatibility.
					baseFlags |= smash4_online::encode_room_member_cap_flags(extMaxPlayers);
				}
			}
			const uint8_t teamId = g_room.teams
				? std::min<uint8_t>(sl.team, 2u)
				: smash4_online::kMatchNoTeam;

			const bool hasAction = (hostAction != smash4_online::RoomMemberAction::kNone);
			if (!force && !hasAction && g_lastSentRoomMemberStateValid &&
			    g_lastSentRoomMemberCode == normCode &&
			    g_lastSentRoomMemberFlags == baseFlags &&
			    g_lastSentRoomMemberFighter == sl.fighterId &&
			    g_lastSentRoomMemberCostume == sl.costumeId &&
			    g_lastSentRoomMemberTeam == teamId &&
			    g_roomLobbySync.lastSentWatching == sl.watching &&
			    g_roomLobbySync.lastSentMaxPlayers == extMaxPlayers)
			{
				return;
			}

			const uint8_t txFlags = static_cast<uint8_t>(baseFlags | (wantsRoster ? kMmMemberStateWantsRoster : 0u));
			const bool hasAccount =
				g_userIdentity.present &&
				g_userIdentity.uuid_valid &&
				!g_userIdentity.play_key.empty() &&
				g_userIdentity.play_key.size() <= smash4_online::kPlayKeyWireMax;

			smash4_online::RoomMemberStateExt ext{};
			ext.watching = sl.watching;
			ext.action = hostAction;
			ext.target_slot = hasAction ? targetSlot : smash4_online::kMmTargetSlotNone;
			ext.max_players = extMaxPlayers;
			const smash4_online::RoomMemberStateExt* extPtr =
				(ext.watching || hasAction || ext.max_players > 4u)
					? &ext
					: nullptr;

			std::vector<uint8_t> pkt;
			if (!EncodeRoomMemberState(
					g_clientId,
					normCode,
					txFlags,
					sl.fighterId,
					sl.costumeId,
					teamId,
					hasAccount,
					g_userIdentity.uuid,
					g_userIdentity.play_key,
					pkt,
					extPtr))
			{
				return;
			}

			const bool sent = g_mmSock.IsOpen()
				? g_mmSock.SendDatagram(pkt.data(), pkt.size())
				: g_mmSock.SendFireAndForgetToConfiguredPeer(pkt.data(), pkt.size());
			if (sent && !hasAction)
			{
				g_lastSentRoomMemberStateValid = true;
				g_lastSentRoomMemberCode = normCode;
				g_lastSentRoomMemberFlags = baseFlags;
				g_lastSentRoomMemberFighter = sl.fighterId;
				g_lastSentRoomMemberCostume = sl.costumeId;
				g_lastSentRoomMemberTeam = teamId;
				g_roomLobbySync.lastSentWatching = sl.watching;
				g_roomLobbySync.lastSentMaxPlayers = extMaxPlayers;
			}
		}

		bool ApplyRoomRosterLocked(const RoomRosterPacket& roster)
		{
			if (!g_room.inRoom)
				return false;
			if (g_searchMode == BrawlOnlineCore::SearchMode::Direct && !g_activeDirectCode.empty())
				return false;
			const std::string normRosterCode = ToUpperAscii(roster.roomCode);
			if (normRosterCode.empty() || roster.rosterSeq == 0u)
				return false;
			if (!g_room.code.empty() && ToUpperAscii(g_room.code) != normRosterCode)
				return false;
			const bool sameRosterRoom = (g_lastRoomRosterCode == normRosterCode);
			if (!ForGloryOnline::Hygiene::ShouldAcceptRoomRosterPacket(
				    g_hasRoomRosterSnapshot,
				    sameRosterRoom,
				    roster.rosterSeq,
				    g_lastRoomRosterSeq,
				    g_roomOptimisticSlotMutationPending))
			{
				if (sameRosterRoom && roster.rosterSeq == g_lastRoomRosterSeq)
					g_roomReplyCountNewerThanRoster = false;
				return false;
			}

			uint8_t prevOccupiedSlots = 0u;
			for (const auto& sl : g_room.slots)
			{
				if (sl.occupied)
					++prevOccupiedSlots;
			}
			const uint8_t prevLastRoomPlayerCount = g_lastRoomPlayerCount;
			const uint8_t prevMaxPlayers = g_room.maxPlayers;
			const bool prevIsPublic = g_room.isPublic;
			const auto prevVisibility = g_room.visibility;

			g_lastRoomRosterSeq = roster.rosterSeq;
			g_lastRoomRosterCode = normRosterCode;
			g_hasRoomRosterSnapshot = true;
			g_roomOptimisticSlotMutationPending = false;
			g_roomReplyCountNewerThanRoster = false;
			g_lastRoomRosterCatchupReqMs = 0u;
			g_room.joining = g_roomRejoin.rejoining && (g_mmClient.room_current_players() == 0u);
			g_room.error = false;
			if (g_room.code.empty())
				g_room.code = normRosterCode;

			size_t minSlotCount = std::max<size_t>(4u, g_room.slots.size());
			minSlotCount = std::max<size_t>(minSlotCount, static_cast<size_t>(roster.hostSlot) + 1u);
			for (const auto& m : roster.members)
				minSlotCount = std::max<size_t>(minSlotCount, static_cast<size_t>(m.slot) + 1u);
			minSlotCount = std::min<size_t>(minSlotCount, static_cast<size_t>(wiiunet::kMaxPlayers));
			if (g_room.slots.size() < minSlotCount)
			{
				const size_t oldSz = g_room.slots.size();
				g_room.slots.resize(minSlotCount);
				for (size_t i = oldSz; i < minSlotCount; ++i)
					g_room.slots[i].team = static_cast<uint8_t>(i & 1u);
			}

			const std::string localTag = g_userIdentity.effective_player_tag();
			const std::string localCode = g_userIdentity.connect_code;
			const std::string normLocalCode = ToUpperAscii(localCode);
			g_roomRosterMatchedLocalSlot = -1;
			if (!normLocalCode.empty())
			{
				for (const auto& m : roster.members)
				{
					if ((m.flags & kMmRosterFlagOccupied) != 0u &&
					    ToUpperAscii(m.connectCode) == normLocalCode)
					{
						g_roomRosterMatchedLocalSlot = static_cast<int>(m.slot);
						g_room.localSlot = static_cast<int>(m.slot);
						(void)g_mmClient.sync_room_local_slot_from_roster(m.slot);
						break;
					}
				}
			}
			std::array<bool, wiiunet::kMaxPlayers> seenSlot{};
			uint8_t occupiedCount = 0u;
			bool hostSawVisFlag = false;
			bool hostVisPublic = false;
			bool anySawPublic = false;
			bool anySawPrivate = false;
			bool hostPresentInRoster = false;
			bool hostHasTeamId = false;
			bool anyPeerHasTeamId = false;
			for (const auto& m : roster.members)
			{
				const bool flagPub = (m.flags & kMmRosterFlagRoomPublic) != 0u;
				const bool flagPriv = (m.flags & kMmRosterFlagRoomPrivate) != 0u;
				if (flagPub) anySawPublic = true;
				if (flagPriv) anySawPrivate = true;
				if (m.slot == roster.hostSlot && (flagPub != flagPriv))
				{
					hostSawVisFlag = true;
					hostVisPublic = flagPub;
				}
				const bool memberHasTeam = (m.teamId != smash4_online::kMatchNoTeam);
				if (memberHasTeam)
					anyPeerHasTeamId = true;
				if (m.slot == roster.hostSlot)
				{
					hostPresentInRoster = true;
					hostHasTeamId = memberHasTeam;
				}
				if (m.slot >= g_room.slots.size())
					continue;
				seenSlot[m.slot] = true;
				auto& sl = g_room.slots[m.slot];
				sl.open = true;
				sl.occupied = (m.flags & kMmRosterFlagOccupied) != 0u;
				sl.host = ((m.flags & kMmRosterFlagIsHost) != 0u) || (m.slot == roster.hostSlot);
				sl.ready = (m.flags & kMmRosterFlagReady) != 0u;
				sl.sittingOut = (m.flags & kMmRosterFlagSittingOut) != 0u;
				sl.watching = (m.flags & kMmRosterFlagWatching) != 0u;
				sl.inGame = (m.flags & kMmRosterFlagInGame) != 0u;
				const bool isLocal = (static_cast<int>(m.slot) == g_room.localSlot);
				if (m.teamId != smash4_online::kMatchNoTeam)
					sl.team = std::min<uint8_t>(m.teamId, 2u);
				if (!isLocal || m.fighterId != kMmFighterNone)
				{
					sl.fighterId = m.fighterId;
					sl.costumeId = m.costumeId;
				}
				sl.name = m.displayName;
				sl.code = m.connectCode;
				if (isLocal)
				{
					if (sl.name.empty())
						sl.name = !localTag.empty() ? localTag : ("Player " + std::to_string(m.slot + 1u));
					if (sl.code.empty())
						sl.code = localCode;
				}
				else if (sl.occupied)
				{
					// Defensive anti-self-clone guard: once localSlot is known, a remote slot never
					// displays the local identity.
					if (g_room.localSlot >= 0 && !localTag.empty() && sl.name == localTag &&
					    (normLocalCode.empty() || ToUpperAscii(sl.code) == normLocalCode))
					{
						sl.name.clear();
						sl.code.clear();
						sl.ready = false;
						sl.fighterId = kMmFighterNone;
						sl.costumeId = 0u;
					}
					if (sl.name.empty())
						sl.name = "Player " + std::to_string(m.slot + 1u);
				}

				if (sl.occupied)
					++occupiedCount;
			}

			for (size_t i = 0u; i < g_room.slots.size(); ++i)
			{
				if (i < seenSlot.size() && seenSlot[i])
					continue;
				auto& sl = g_room.slots[i];
				sl.occupied = false;
				sl.host = false;
				sl.ready = false;
				sl.sittingOut = false;
				sl.watching = false;
				sl.inGame = false;
				sl.fighterId = kMmFighterNone;
				sl.costumeId = 0u;
				sl.wins = 0u;
				sl.name.clear();
				sl.code.clear();
			}

			g_room.hostSlot = static_cast<int>(roster.hostSlot);
			const bool wasRoomHost = g_room.isHost;
			if (g_room.localSlot >= 0)
				g_room.isHost = (g_room.localSlot == g_room.hostSlot);
			const bool newlyPromotedToHost = (!wasRoomHost && g_room.isHost && g_room.localSlot == 0);
			if (!g_room.isHost || (!wasRoomHost && g_room.isHost))
				g_hostPreTeamsRoomMaxPlayers = 0u;
			if (roster.hasRotationExt)
			{
				g_roomRotation.serverConfirmedCapable = true;
				g_room.rotationPolicy = static_cast<uint8_t>(roster.rotationExt.rotation_policy);
				g_room.activeSeatCap = roster.rotationExt.active_seat_cap;
				g_room.maxWinStreak = roster.rotationExt.max_win_streak;
				g_room.winStreakSlot = roster.rotationExt.win_streak_slot;
				g_room.winStreakCount = roster.rotationExt.win_streak_count;
				g_room.benchQueueSlots.clear();
				g_room.benchQueueSlots.reserve(roster.rotationExt.queue_len);
				for (uint8_t i = 0u; i < roster.rotationExt.queue_len && i < smash4_online::kMaxRoomRotationMembers; ++i)
				{
					const uint8_t qSlot = roster.rotationExt.queue_order[i];
					if (qSlot < smash4_online::kMaxRoomRotationMembers)
						g_room.benchQueueSlots.push_back(qSlot);
				}
			}
			else
			{
				// If a post-probe RoomRoster arrives from a legacy 0.3.30/0.3.31 mm server without
				// RoomRosterRotationExt, downgrade local rotation UI cleanly to Manual (0) so the
				// client never advertises WINNER STAYS while the server runs Manual.
				if (g_roomRotation.capProbeSent && !g_roomRotation.serverConfirmedCapable &&
				    roster.rosterSeq > g_roomRotation.capProbeRosterSeq)
				{
					g_room.rotationPolicy = 0u;
					g_room.maxWinStreak = 0u;
					g_roomRotation.hasPendingConfig = false;
				}
				g_room.activeSeatCap = smash4_online::resolve_effective_active_seat_cap(
					smash4_online::normalize_room_rotation_mode(g_room.rotationPolicy),
					0u,
					g_room.maxPlayers,
					g_room.teams);
				g_room.winStreakSlot = smash4_online::kRoomRotationInvalidSlot;
				g_room.winStreakCount = 0u;
				g_room.benchQueueSlots.clear();
				for (size_t i = 4u; i < g_room.slots.size(); ++i)
				{
					if (g_room.slots[i].occupied && g_room.slots[i].sittingOut)
						g_room.benchQueueSlots.push_back(static_cast<uint8_t>(i));
				}
			}
			const bool hasConfirmedMmMax = (g_mmClient.room_max_players() > 0u);
			const uint8_t mmMaxP = hasConfirmedMmMax
				? std::clamp<uint8_t>(g_mmClient.room_max_players(), 2u, static_cast<uint8_t>(wiiunet::kMaxPlayers))
				: static_cast<uint8_t>(wiiunet::kMaxPlayers);
			if (!g_room.isHost && hasConfirmedMmMax)
			{
				for (size_t i = 0u; i < g_room.slots.size(); ++i)
					g_room.slots[i].open = (i < static_cast<size_t>(mmMaxP)) || g_room.slots[i].occupied;
			}
			if (!g_room.isHost)
			{
				uint8_t teamsModeRaw = static_cast<uint8_t>(g_room.teamsMode);
				if (Hygiene::SyncGuestRoomTeamsFromRoster(
				        /*isHost=*/false, hostPresentInRoster, hostHasTeamId, anyPeerHasTeamId,
				        g_room.teams, teamsModeRaw, g_room.teamColors))
				{
					g_room.teamsMode = static_cast<BrawlOnlineCore::RoomTeamsMode>(teamsModeRaw);
				}
				if (hostSawVisFlag)
				{
					g_room.isPublic = hostVisPublic;
					g_room.visibility = hostVisPublic
						? BrawlOnlineCore::RoomVisibility::Public
						: BrawlOnlineCore::RoomVisibility::Private;
					g_room.friendsOnly = false;
					g_room.inviteOnly = false;
				}
				else if (anySawPublic != anySawPrivate)
				{
					g_room.isPublic = anySawPublic;
					g_room.visibility = anySawPublic
						? BrawlOnlineCore::RoomVisibility::Public
						: BrawlOnlineCore::RoomVisibility::Private;
					g_room.friendsOnly = false;
					g_room.inviteOnly = false;
				}
			}
			bool hostCapPendingIgnored = false;
			ReconcileHostRoomCapacityLocked(
				mmMaxP, occupiedCount, hasConfirmedMmMax, /*countRetryAttempt=*/false, hostCapPendingIgnored);
			const bool serverRosterLocalReady =
				(g_room.localSlot >= 0 && g_room.localSlot < static_cast<int>(g_room.slots.size()))
					? g_room.slots[static_cast<size_t>(g_room.localSlot)].ready
					: false;
			const bool hostSawNewGuestJoin =
				(g_room.isHost && !g_ipcAutoStartRoomHost &&
				 g_lastRoomPlayerCount > 0u && occupiedCount > g_lastRoomPlayerCount);
			if (hostSawNewGuestJoin)
			{
				g_roomMatchStartRequested = false;
				g_roomMatchStartRequestedAtMs = 0u;
				g_roomLobbySync.localIntendedReady = false;
				if (g_room.localSlot >= 0 && g_room.localSlot < static_cast<int>(g_room.slots.size()) &&
				    g_room.slots[static_cast<size_t>(g_room.localSlot)].ready)
				{
					g_room.slots[static_cast<size_t>(g_room.localSlot)].ready = false;
					SendRoomMemberStateLocked(/*wantsRoster=*/true, /*force=*/true);
				}
			}
			// Reconcile local intended READY bidirectionally against authoritative RoomRoster:
			// - If authoritative roster marks us sittingOut or watching, clear localIntendedReady.
			// - If localIntendedReady is true while server says ready=false (dropped 0x27 or
			//   post-Game-1 race), re-assert READY.
			// - If localIntendedReady is false while server still says ready=true (e.g. Attempt #1
			//   rejoin on same UDP port or dropped un-ready packet), snap local snapshot to false
			//   and immediately push ready=false so server and client never diverge.
			if (g_room.localSlot >= 0 && g_room.localSlot < static_cast<int>(g_room.slots.size()))
			{
				auto& localSl = g_room.slots[static_cast<size_t>(g_room.localSlot)];
				g_roomLobbySync.serverConfirmedReady = serverRosterLocalReady;
				if (localSl.sittingOut || localSl.watching)
				{
					localSl.ready = false;
					g_roomLobbySync.localIntendedReady = false;
					g_roomMatchStartRequested = false;
					g_roomMatchStartRequestedAtMs = 0u;
					g_roomLobbySync.readyReconcileTxMs = 0u;
				}
				else if (!hostSawNewGuestJoin && g_roomLobbySync.localIntendedReady &&
				         localSl.occupied && !localSl.inGame && !localSl.ready)
				{
					localSl.ready = true;
					if (g_room.isHost && occupiedCount >= 2u)
					{
						g_roomMatchStartRequested = true;
						if (g_roomMatchStartRequestedAtMs == 0u)
							g_roomMatchStartRequestedAtMs = MonotonicNowMs();
					}
					const uint64_t nowMs = MonotonicNowMs();
					if (g_roomLobbySync.readyReconcileTxMs == 0u ||
					    (nowMs - g_roomLobbySync.readyReconcileTxMs) >= 500u)
					{
						g_roomLobbySync.readyReconcileTxMs = nowMs;
						SendRoomMemberStateLocked(/*wantsRoster=*/true, /*force=*/true);
					}
				}
				else if (!g_roomLobbySync.localIntendedReady &&
				         localSl.occupied && !localSl.inGame && localSl.ready)
				{
					localSl.ready = false;
					g_roomMatchStartRequested = false;
					g_roomMatchStartRequestedAtMs = 0u;
					const uint64_t nowMs = MonotonicNowMs();
					if (g_roomLobbySync.readyReconcileTxMs == 0u ||
					    (nowMs - g_roomLobbySync.readyReconcileTxMs) >= 500u)
					{
						g_roomLobbySync.readyReconcileTxMs = nowMs;
						SendRoomMemberStateLocked(/*wantsRoster=*/true, /*force=*/true);
					}
				}
				else if (serverRosterLocalReady == g_roomLobbySync.localIntendedReady)
				{
					g_roomLobbySync.readyReconcileTxMs = 0u;
				}
			}
			g_lastRoomPlayerCount = occupiedCount;
			g_room.statusText = "Room " + g_room.code + " (" +
				std::to_string(occupiedCount) + "/" + std::to_string(g_room.maxPlayers) + ")";
			++g_chatSerial;
			if ((occupiedCount != prevOccupiedSlots || occupiedCount != prevLastRoomPlayerCount ||
			     g_room.maxPlayers != prevMaxPlayers || g_room.isPublic != prevIsPublic ||
			     g_room.visibility != prevVisibility) && g_initialized)
			{
				WriteGameStatusLocked(true);
			}
			if (newlyPromotedToHost)
			{
				g_roomRulesSync.dirty = true;
				g_roomRulesSync.lastPublishedHash = 0ull;
				g_roomRulesSync.ackedServerSeq = 0u;
				g_roomRulesSync.retries = 0u;
			}
			return true;
		}

		PresenceState ResolveCurrentPresenceStateLocked() noexcept
		{
			const auto mmSt = g_mmClient.state();
			const uint8_t st = ResolvePresenceStatePure(
				g_roomScreen,
				g_handoverConsumed,
				g_transport.IsConnected(),
				mmSt == smash4_online::MatchmakingState::kMatchFound,
				g_hasStoredHandoverPlan,
				g_room.inRoom,
				mmSt == smash4_online::MatchmakingState::kInRoom,
				mmSt == smash4_online::MatchmakingState::kQueuing);
			return static_cast<PresenceState>(st);
		}

		void TickPresenceHeartbeatLocked(bool force)
		{
			if (!g_initialized || g_offlineOnlyLaunch || g_trainingModpackLaunch || g_clientId == 0ull)
				return;
			if (!g_userIdentity.present || !g_userIdentity.uuid_valid || g_userIdentity.play_key.empty())
				return;

			const PresenceState curState = ResolveCurrentPresenceStateLocked();
			const uint64_t nowMs = MonotonicNowMs();
			const bool stateChanged = (static_cast<uint8_t>(curState) != g_lastPresenceState);
			const bool duePeriodic = (g_lastPresenceTxMs == 0u) ||
				(nowMs >= g_lastPresenceTxMs && (nowMs - g_lastPresenceTxMs) >= kPresenceHeartbeatIntervalMs);
			const bool dueStateChange = stateChanged &&
				(g_lastPresenceTxMs == 0u || (nowMs >= g_lastPresenceTxMs && (nowMs - g_lastPresenceTxMs) >= 1000ull));
			if (!force && !duePeriodic && !dueStateChange)
				return;

			const uint16_t packedClientVer = PackClientReleaseVersion(ResolveMatchTelemetryClientVersion());
			std::array<uint8_t, kMmPresenceHeartbeatWireBytes> wire{};
			if (!EncodePresenceHeartbeat(g_clientId, curState, smash4_online::kMmPresenceFlagRulesetRev, packedClientVer,
			                             g_activeManifestSha256, g_userIdentity.uuid, g_userIdentity.play_key, wire))
			{
				return;
			}
			if (g_mmSock.SendFireAndForgetToConfiguredPeer(wire.data(), wire.size()))
			{
				g_lastPresenceTxMs = nowMs;
				g_lastPresenceState = static_cast<uint8_t>(curState);
			}
		}

		void SendPresenceLeaveLocked()
		{
			if (!g_initialized || g_offlineOnlyLaunch || g_trainingModpackLaunch || g_clientId == 0ull)
				return;
			if (!g_userIdentity.present || !g_userIdentity.uuid_valid || g_userIdentity.play_key.empty())
				return;
			std::array<uint8_t, kMmPresenceLeaveWireBytes> wire{};
			if (!EncodePresenceLeave(g_clientId, g_userIdentity.uuid, g_userIdentity.play_key, wire))
				return;
			(void)g_mmSock.SendFireAndForgetToConfiguredPeer(wire.data(), wire.size());
			g_lastPresenceTxMs = 0u;
			g_lastPresenceState = 0xFFu;
		}

		namespace
		{
			RoomRulesetDefinition MakeBuiltinRuleset(
				const char* code,
				const char* name,
				const char* by,
				uint8_t bestOf,
				uint8_t stocks,
				uint8_t timeMinutes,
				bool teamAttack,
				bool pauseNormal,
				const char* stageChoice,
				std::vector<uint16_t> starters,
				std::vector<uint16_t> counterpicks,
				std::vector<uint8_t> strikes,
				uint8_t bans,
				bool dsr)
			{
				RoomRulesetDefinition def{};
				def.entry.code = code;
				def.entry.name = name;
				def.entry.version = 1u;
				def.entry.by = by;
				def.entry.bestOf = bestOf;

				def.rules.valid = true;
				def.rules.style = 1u; // Stock
				def.rules.stocks = stocks;
				def.rules.timeMinutes = timeMinutes;
				def.rules.damageRatio = 10u;
				def.rules.teamAttack = teamAttack;
				def.rules.pauseNormal = pauseNormal;
				def.rules.itemFrequency = 0u;
				def.rules.hazards = false;
				def.rules.scoreDisplay = false;
				def.rules.damageGauge = true;
				def.rules.stockControl = false;
				def.rules.customFighters = false;

				def.ruleset.code = code;
				def.ruleset.name = name;
				def.ruleset.version = 1u;
				def.ruleset.bestOf = bestOf;
				def.ruleset.stageChoice = stageChoice;
				def.ruleset.starters = std::move(starters);
				def.ruleset.counterpicks = std::move(counterpicks);
				def.ruleset.strikes = std::move(strikes);
				def.ruleset.bans = bans;
				def.ruleset.dsr = dsr;
				def.ruleset.alternateStages = false;
				return def;
			}

			bool ParseCustomRulesetEntry(const picojson::object& obj, std::vector<RoomRulesetDefinition>& catalog,
			                             const std::string& activeModKey, RoomRulesetDefinition* outParsed = nullptr,
			                             const std::string& fallbackCode = {})
			{
				const picojson::object* rulesObj = nullptr;
				if (auto it = obj.find("rules"); it != obj.end() && it->second.is<picojson::object>())
					rulesObj = &it->second.get<picojson::object>();
				const picojson::object* stagesObj = nullptr;
				if (auto it = obj.find("stages"); it != obj.end() && it->second.is<picojson::object>())
					stagesObj = &it->second.get<picojson::object>();
				const picojson::object* matchObj = nullptr;
				if (auto it = obj.find("match"); it != obj.end() && it->second.is<picojson::object>())
					matchObj = &it->second.get<picojson::object>();

				auto getStrFrom = [](const picojson::object* src, const char* k) -> std::string {
					if (!src) return {};
					auto it = src->find(k);
					return (it != src->end() && it->second.is<std::string>()) ? TrimAscii(it->second.get<std::string>()) : std::string{};
				};
				auto getU32From = [](const picojson::object* src, const char* k, uint32_t def, bool* found = nullptr) -> uint32_t {
					if (!src) return def;
					auto it = src->find(k);
					if (it != src->end() && it->second.is<double>())
					{
						const double v = it->second.get<double>();
						if (v >= 0.0 && v <= 4294967295.0)
						{
							if (found) *found = true;
							return static_cast<uint32_t>(v);
						}
					}
					return def;
				};
				auto getBoolFrom = [](const picojson::object* src, const char* k, bool def, bool* found = nullptr) -> bool {
					if (!src) return def;
					auto it = src->find(k);
					if (it != src->end() && it->second.is<bool>())
					{
						if (found) *found = true;
						return it->second.get<bool>();
					}
					return def;
				};
				auto getU16VecFrom = [](const picojson::object* src, const char* k, std::vector<uint16_t> def, bool* found = nullptr) -> std::vector<uint16_t> {
					if (!src) return def;
					auto it = src->find(k);
					if (it == src->end() || !it->second.is<picojson::array>())
						return def;
					std::vector<uint16_t> out;
					for (const auto& elem : it->second.get<picojson::array>())
					{
						if (elem.is<double>())
						{
							const double v = elem.get<double>();
							if (v >= 0.0 && v <= 65535.0)
								out.push_back(static_cast<uint16_t>(v));
						}
					}
					if (!out.empty())
					{
						if (found) *found = true;
						return out;
					}
					return def;
				};
				auto getU8VecFrom = [](const picojson::object* src, const char* k, std::vector<uint8_t> def, bool* found = nullptr) -> std::vector<uint8_t> {
					if (!src) return def;
					auto it = src->find(k);
					if (it == src->end() || !it->second.is<picojson::array>())
						return def;
					std::vector<uint8_t> out;
					for (const auto& elem : it->second.get<picojson::array>())
					{
						if (elem.is<double>())
						{
							const double v = elem.get<double>();
							if (v >= 0.0 && v <= 255.0)
								out.push_back(static_cast<uint8_t>(v));
						}
					}
					if (!out.empty())
					{
						if (found) *found = true;
						return out;
					}
					return def;
				};

				std::string entryModKey = ToLowerAscii(getStrFrom(&obj, "game"));
				if (entryModKey.empty())
					entryModKey = ToLowerAscii(getStrFrom(&obj, "modKey"));
				if (entryModKey == "vanilla" || entryModKey == "default")
					entryModKey = "smash4";
				if (!activeModKey.empty() && !entryModKey.empty() && entryModKey != activeModKey)
					return false;

				std::string code = ToUpperAscii(getStrFrom(&obj, "code"));
				if (code.empty())
					code = ToUpperAscii(getStrFrom(&obj, "id"));
				std::string name = getStrFrom(&obj, "name");
				if (code.empty())
				{
					const std::string fb = ToUpperAscii(TrimAscii(fallbackCode));
					if (!fb.empty() && (!name.empty() || rulesObj != nullptr || stagesObj != nullptr))
						code = fb;
				}
				if (code.empty())
					return false;

				if (name.empty())
					name = code;
				std::string by = getStrFrom(&obj, "by");
				if (by.empty())
					by = getStrFrom(&obj, "authorName");
				if (by.empty())
					by = "Community";

				const bool is4xm = (entryModKey == "4xm" || activeModKey == "4xm");
				const uint32_t version = std::max<uint32_t>(1u, getU32From(&obj, "version", 1u));
				bool fBo = false;
				uint32_t boRaw = getU32From(matchObj, "bestOf", 3u, &fBo);
				if (!fBo) boRaw = getU32From(&obj, "bestOf", 3u, &fBo);
				const uint8_t bestOf = static_cast<uint8_t>(std::min<uint32_t>(boRaw, 7u));

				bool fStocks = false;
				uint32_t stRaw = getU32From(rulesObj, "stocks", is4xm ? 4u : 2u, &fStocks);
				if (!fStocks) stRaw = getU32From(&obj, "stocks", is4xm ? 4u : 2u, &fStocks);
				const uint8_t stocks = static_cast<uint8_t>(std::clamp<uint32_t>(stRaw, 1u, 99u));

				bool fMins = false;
				uint32_t minRaw = getU32From(rulesObj, "timeMinutes", is4xm ? 8u : 6u, &fMins);
				if (!fMins) minRaw = getU32From(&obj, "timeMinutes", is4xm ? 8u : 6u, &fMins);
				const uint8_t timeMinutes = static_cast<uint8_t>(std::min<uint32_t>(minRaw, 99u));

				bool fTa = false;
				bool teamAttack = getBoolFrom(rulesObj, "teamAttack", true, &fTa);
				if (!fTa) teamAttack = getBoolFrom(&obj, "teamAttack", true, &fTa);

				bool fPause = false;
				bool pauseNormal = getBoolFrom(rulesObj, "pause", false, &fPause);
				if (!fPause)
				{
					const std::string pStr = ToLowerAscii(getStrFrom(rulesObj, "pause"));
					if (!pStr.empty())
					{
						fPause = true;
						pauseNormal = (pStr == "normal" || pStr == "on" || pStr == "hold" || pStr == "true");
					}
				}
				if (!fPause) pauseNormal = getBoolFrom(rulesObj, "pauseNormal", false, &fPause);
				if (!fPause) pauseNormal = getBoolFrom(&obj, "pauseNormal", false, &fPause);
				if (!fPause) pauseNormal = getBoolFrom(&obj, "pause", false, &fPause);
				if (!fPause)
				{
					const std::string pStr = ToLowerAscii(getStrFrom(&obj, "pause"));
					if (!pStr.empty())
						pauseNormal = (pStr == "normal" || pStr == "on" || pStr == "hold" || pStr == "true");
				}

				std::string stageChoice = getStrFrom(stagesObj, "choice");
				if (stageChoice.empty()) stageChoice = getStrFrom(stagesObj, "stageChoice");
				if (stageChoice.empty()) stageChoice = getStrFrom(&obj, "stageChoice");
				if (stageChoice.empty()) stageChoice = "stage-strike";

				const std::vector<uint16_t> defStarters = is4xm
					? std::vector<uint16_t>{ 1u, 19u, 22u, 30u, 29u }
					: std::vector<uint16_t>{ 1u, 2u, 30u, 29u, 20u };
				const std::vector<uint16_t> defCps = is4xm
					? std::vector<uint16_t>{ 3u, 41u, 10u, 21u, 54u }
					: std::vector<uint16_t>{ 48u, 43u, 31u, 49u };

				bool fSt = false;
				auto starters = getU16VecFrom(stagesObj, "starters", defStarters, &fSt);
				if (!fSt) starters = getU16VecFrom(&obj, "starters", defStarters, &fSt);

				bool fCp = false;
				auto counterpicks = getU16VecFrom(stagesObj, "counterpicks", defCps, &fCp);
				if (!fCp) counterpicks = getU16VecFrom(&obj, "counterpicks", defCps, &fCp);

				bool fOm = false;
				auto omegaStages = getU16VecFrom(stagesObj, "omegaStages", {}, &fOm);
				if (!fOm) omegaStages = getU16VecFrom(&obj, "omegaStages", {}, &fOm);

				auto getLinkedVecFrom = [](const picojson::object* src, const char* k, bool* found) -> std::vector<std::vector<uint8_t>> {
					std::vector<std::vector<uint8_t>> out;
					if (!src) return out;
					auto it = src->find(k);
					if (it == src->end() || !it->second.is<picojson::array>())
						return out;
					if (found) *found = true;
					for (const auto& grpVal : it->second.get<picojson::array>())
					{
						if (!grpVal.is<picojson::array>())
							continue;
						std::vector<uint8_t> grp;
						for (const auto& elem : grpVal.get<picojson::array>())
						{
							if (elem.is<double>())
							{
								const double d = elem.get<double>();
								if (d >= 1.0 && d <= 255.0)
								{
									const uint8_t sid = static_cast<uint8_t>(d);
									if (std::find(grp.begin(), grp.end(), sid) == grp.end())
										grp.push_back(sid);
								}
							}
						}
						if (grp.size() >= 2u)
							out.push_back(std::move(grp));
					}
					return out;
				};
				bool fLk = false;
				auto linkedStages = getLinkedVecFrom(stagesObj, "linkedStages", &fLk);
				if (!fLk) linkedStages = getLinkedVecFrom(&obj, "linkedStages", &fLk);

				bool fStr = false;
				auto strikes = getU8VecFrom(stagesObj, "strikes", { 1u, 2u, 1u }, &fStr);
				if (!fStr) strikes = getU8VecFrom(&obj, "strikes", { 1u, 2u, 1u }, &fStr);

				bool fBans = false;
				uint32_t bansRaw = getU32From(stagesObj, "bans", is4xm ? 3u : 1u, &fBans);
				if (!fBans) bansRaw = getU32From(&obj, "bans", is4xm ? 3u : 1u, &fBans);
				const uint8_t bans = static_cast<uint8_t>(std::min<uint32_t>(bansRaw, 3u));

				bool fDsr = false;
				bool dsr = getBoolFrom(stagesObj, "dsr", true, &fDsr);
				if (!fDsr) dsr = getBoolFrom(&obj, "dsr", true, &fDsr);

				bool fAltStages = false;
				bool alternateStages = getBoolFrom(stagesObj, "alternateStages", false, &fAltStages);
				if (!fAltStages) alternateStages = getBoolFrom(&obj, "alternateStages", false, &fAltStages);

				// Parse full Smash 4 match rules (style, damageRatio, itemFrequency, customFighters, etc.)
				// so Launcher Custom Rulesets preserve Custom Specials (#393) and all rule toggles!
				uint8_t style = 1u; // Stock
				{
					std::string styleStr = ToLowerAscii(getStrFrom(rulesObj, "style"));
					if (styleStr.empty()) styleStr = ToLowerAscii(getStrFrom(&obj, "style"));
					if (styleStr == "time")
						style = 0u;
					else if (styleStr == "stock")
						style = 1u;
					else if (styleStr == "coin")
						style = 2u;
					else
					{
						bool fStyleNum = false;
						uint32_t sNum = getU32From(rulesObj, "style", 1u, &fStyleNum);
						if (!fStyleNum) sNum = getU32From(&obj, "style", 1u, &fStyleNum);
						if (fStyleNum && sNum <= 2u)
							style = static_cast<uint8_t>(sNum);
					}
				}

				uint8_t damageRatio = 10u;
				{
					auto parseDamageRatio = [](const picojson::object* src, const char* k, uint8_t& out) -> bool {
						if (!src) return false;
						auto it = src->find(k);
						if (it == src->end() || !it->second.is<double>()) return false;
						const double v = it->second.get<double>();
						if (!std::isfinite(v) || v <= 0.0) return false;
						const long scaled = (v <= 3.0) ? std::lround(v * 10.0) : std::lround(v);
						out = static_cast<uint8_t>(std::clamp<long>(scaled, 5L, 20L));
						return true;
					};
					if (!parseDamageRatio(rulesObj, "damageRatio", damageRatio))
						(void)parseDamageRatio(&obj, "damageRatio", damageRatio);
				}

				bool fItemFreq = false;
				uint32_t itemFreqRaw = getU32From(rulesObj, "itemFrequency", 0u, &fItemFreq);
				if (!fItemFreq) itemFreqRaw = getU32From(&obj, "itemFrequency", 0u, &fItemFreq);
				const uint8_t itemFrequency = static_cast<uint8_t>(std::min<uint32_t>(itemFreqRaw, 3u));

				bool fHaz = false;
				bool hazards = getBoolFrom(rulesObj, "hazards", false, &fHaz);
				if (!fHaz) hazards = getBoolFrom(&obj, "hazards", false, &fHaz);

				bool fScore = false;
				bool scoreDisplay = getBoolFrom(rulesObj, "scoreDisplay", false, &fScore);
				if (!fScore) scoreDisplay = getBoolFrom(&obj, "scoreDisplay", false, &fScore);

				bool fGauge = false;
				bool damageGauge = getBoolFrom(rulesObj, "damageGauge", true, &fGauge);
				if (!fGauge) damageGauge = getBoolFrom(&obj, "damageGauge", true, &fGauge);

				bool fStockCtrl = false;
				bool stockControl = getBoolFrom(rulesObj, "stockControl", false, &fStockCtrl);
				if (!fStockCtrl) stockControl = getBoolFrom(&obj, "stockControl", false, &fStockCtrl);

				bool fCustom = false;
				bool customFighters = getBoolFrom(rulesObj, "customFighters", false, &fCustom);
				if (!fCustom) customFighters = getBoolFrom(rulesObj, "custom_fighters", false, &fCustom);
				if (!fCustom) customFighters = getBoolFrom(rulesObj, "customSpecials", false, &fCustom);
				if (!fCustom) customFighters = getBoolFrom(rulesObj, "custom_specials", false, &fCustom);
				if (!fCustom) customFighters = getBoolFrom(&obj, "customFighters", false, &fCustom);
				if (!fCustom) customFighters = getBoolFrom(&obj, "custom_fighters", false, &fCustom);
				if (!fCustom) customFighters = getBoolFrom(&obj, "customSpecials", false, &fCustom);
				if (!fCustom) customFighters = getBoolFrom(&obj, "custom_specials", false, &fCustom);

				bool fHc = false;
				bool handicap = getBoolFrom(rulesObj, "handicap", false, &fHc);
				if (!fHc) handicap = getBoolFrom(&obj, "handicap", false, &fHc);

				bool fHcMax = false;
				uint32_t hcMaxRaw = getU32From(rulesObj, "handicapMaxPercent", 0u, &fHcMax);
				if (!fHcMax) hcMaxRaw = getU32From(&obj, "handicapMaxPercent", 0u, &fHcMax);
				// Custom / Room rulesets support 0..300% (80% enables 4xM Turbo Mode; 125%/200%/300%
				// support 4xM Dev buffer handicaps); mode policy (0% Ranked/Unranked, 0..300% Direct/Rooms)
				// is enforced via ResolveEffectiveHandicapPolicy().
				if (hcMaxRaw > 300u)
					hcMaxRaw = 300u;

				RoomRulesetDefinition def = MakeBuiltinRuleset(
					code.c_str(), name.c_str(), by.c_str(),
					bestOf, stocks, timeMinutes, teamAttack, pauseNormal,
					stageChoice.c_str(), starters, counterpicks, strikes, bans, dsr);
				def.entry.version = version;
				def.ruleset.version = version;
				def.ruleset.alternateStages = alternateStages;
				def.rules.style = style;
				def.rules.damageRatio = damageRatio;
				def.rules.itemFrequency = itemFrequency;
				def.rules.hazards = hazards;
				def.rules.scoreDisplay = scoreDisplay;
				def.rules.damageGauge = damageGauge;
				def.rules.stockControl = stockControl;
				def.rules.customFighters = customFighters;
				def.modKey = entryModKey;
				def.omegaStages = std::move(omegaStages);
				def.ruleset.omegaStages = def.omegaStages;
				def.linkedStages = std::move(linkedStages);
				def.ruleset.linkedStages = def.linkedStages;
				def.ruleset.hasExplicitStageExtras = true;
				const bool hasExplicitHc = fHc || fHcMax;
				def.handicap = handicap;
				def.handicapMaxPercent = def.handicap ? static_cast<uint16_t>(hcMaxRaw) : 0u;
				def.hasExplicitHandicap = hasExplicitHc;
				def.rules.handicap = def.handicap;
				def.rules.handicapMaxPercent = def.handicapMaxPercent;
				def.rules.hasExplicitHandicap = hasExplicitHc;

				// Hydrate Smash 4 Casual Room Suite fields (Show Results, SD Penalty, Sudden Death,
				// Equipment Policy + Global Loadout, Special Smash) from staged/published ruleset JSON.
				{
					bool fShowRes = false;
					bool showRes = getBoolFrom(rulesObj, "showResults", false, &fShowRes);
					if (!fShowRes) showRes = getBoolFrom(rulesObj, "show_results", false, &fShowRes);
					def.rules.showResults = showRes;

					auto getIntFrom = [](const picojson::object* o, const char* k, int64_t fb, bool* found) -> int64_t {
						if (!o) return fb;
						auto it = o->find(k);
						if (it != o->end() && it->second.is<double>())
						{
							if (found) *found = true;
							return static_cast<int64_t>(std::llround(it->second.get<double>()));
						}
						return fb;
					};
					auto getStrFrom = [](const picojson::object* o, const char* k) -> std::string {
						if (!o) return {};
						auto it = o->find(k);
						if (it != o->end() && it->second.is<std::string>())
							return ToLowerAscii(it->second.get<std::string>());
						return {};
					};

					bool fSdPen = false;
					int64_t sdPen = getIntFrom(rulesObj, "sdPenalty", -1, &fSdPen);
					if (!fSdPen) sdPen = getIntFrom(rulesObj, "sd_penalty", -1, &fSdPen);
					def.rules.sdPenalty2 = (sdPen == -2);

					std::string sdMode = getStrFrom(rulesObj, "suddenDeath");
					if (sdMode.empty()) sdMode = getStrFrom(rulesObj, "sudden_death");
					if (sdMode == "classic") def.rules.suddenDeathMode = 1u;
					else if (sdMode == "off") def.rules.suddenDeathMode = 2u;
					else def.rules.suddenDeathMode = 0u;

					std::string eqMode = getStrFrom(rulesObj, "equipmentMode");
					if (eqMode.empty()) eqMode = getStrFrom(rulesObj, "equipment_mode");
					if (eqMode == "custom") def.rules.equipmentMode = 1u;
					else if (eqMode == "global") def.rules.equipmentMode = 2u;
					else def.rules.equipmentMode = 0u;

					bool fAllowEq = false;
					bool allowEqVal = getBoolFrom(rulesObj, "allowEquipStats", false, &fAllowEq);
					if (!fAllowEq) allowEqVal = getBoolFrom(rulesObj, "allow_equip_stats", false, &fAllowEq);

					bool fCap = false;
					int64_t cap = getIntFrom(rulesObj, "equipStatCap", 0, &fCap);
					if (!fCap) cap = getIntFrom(rulesObj, "equip_stat_cap", 0, &fCap);
					const uint8_t parsedCap = static_cast<uint8_t>(std::clamp<int64_t>(cap, 0, 200));

					smash4_online::RoomCasualRules parsedCasual{};
					parsedCasual.equipment_mode = def.rules.equipmentMode;
					parsedCasual.equip_stat_cap = parsedCap;

					const picojson::object* geqObj = nullptr;
					if (rulesObj)
					{
						if (auto it = rulesObj->find("globalEquipment"); it != rulesObj->end() && it->second.is<picojson::object>())
							geqObj = &it->second.get<picojson::object>();
						else if (auto it2 = rulesObj->find("global_equipment"); it2 != rulesObj->end() && it2->second.is<picojson::object>())
							geqObj = &it2->second.get<picojson::object>();
					}
					if (geqObj)
					{
						smash4_online::EquipmentLoadout eq{};
						eq.attack = static_cast<int16_t>(std::clamp<int64_t>(getIntFrom(geqObj, "attack", 0, nullptr), -200, 200));
						eq.defense = static_cast<int16_t>(std::clamp<int64_t>(getIntFrom(geqObj, "defense", 0, nullptr), -200, 200));
						eq.speed = static_cast<int16_t>(std::clamp<int64_t>(getIntFrom(geqObj, "speed", 0, nullptr), -200, 200));
						if (auto bit = geqObj->find("bonuses"); bit != geqObj->end() && bit->second.is<picojson::array>())
						{
							const auto& arr = bit->second.get<picojson::array>();
							for (size_t bi = 0u; bi < std::min<size_t>(arr.size(), 3u); ++bi)
							{
								if (arr[bi].is<double>())
								{
									const int64_t bid = static_cast<int64_t>(std::llround(arr[bi].get<double>()));
									if (bid >= 0 && bid <= smash4_online::kMaxEquipBonusId)
										eq.bonus_ids[bi] = static_cast<uint8_t>(bid);
								}
							}
						}
						eq.canonicalize(smash4_online::kMaxEquipStatCap);
						parsedCasual.global_equipment = eq;
					}
					if (parsedCasual.equipment_mode == static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kPlayerCustom))
					{
						if (fAllowEq)
						{
							parsedCasual.allow_equip_stats = allowEqVal;
							if (!allowEqVal)
								parsedCasual.equip_stat_cap = 0u;
							else if (!fCap)
								parsedCasual.equip_stat_cap = smash4_online::kDefaultEnabledEquipStatCap;
						}
						else if (fCap && parsedCap > 0u)
						{
							parsedCasual.allow_equip_stats = true;
						}
						else
						{
							parsedCasual.allow_equip_stats = false;
							parsedCasual.equip_stat_cap = 0u;
						}
					}
					else if (parsedCasual.equipment_mode == static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kHostGlobal))
					{
						parsedCasual.allow_equip_stats = fAllowEq
							? allowEqVal
							: !smash4_online::is_retail_default_global_stats(parsedCasual.global_equipment);
					}
					parsedCasual.canonicalize();
					def.rules.equipmentMode = parsedCasual.equipment_mode;
					def.rules.allowEquipStats = parsedCasual.allow_equip_stats;
					def.rules.equipStatCap = parsedCasual.equip_stat_cap;
					def.rules.globalEquipAttack = parsedCasual.global_equipment.attack;
					def.rules.globalEquipDefense = parsedCasual.global_equipment.defense;
					def.rules.globalEquipSpeed = parsedCasual.global_equipment.speed;
					def.rules.globalEquipBonuses = parsedCasual.global_equipment.bonus_ids;

					const picojson::object* spObj = nullptr;
					if (rulesObj)
					{
						if (auto it = rulesObj->find("specialSmash"); it != rulesObj->end() && it->second.is<picojson::object>())
							spObj = &it->second.get<picojson::object>();
						else if (auto it2 = rulesObj->find("special_smash"); it2 != rulesObj->end() && it2->second.is<picojson::object>())
							spObj = &it2->second.get<picojson::object>();
					}
					if (spObj)
					{
						smash4_online::SpecialSmashConfig sp{};
						bool fEn = false;
						sp.enabled = getBoolFrom(spObj, "enabled", false, &fEn);
						const std::string vit = getStrFrom(spObj, "vital");
						if (vit == "300") sp.vital = 1u;
						else if (vit == "stamina") sp.vital = 2u;
						const std::string sz = getStrFrom(spObj, "size");
						if (sz == "mega") sp.size = 1u;
						else if (sz == "mini") sp.size = 2u;
						const std::string hd = getStrFrom(spObj, "head");
						if (hd == "flower") sp.head = 1u;
						else if (hd == "bunny") sp.head = 2u;
						const std::string bd = getStrFrom(spObj, "body");
						if (bd == "metal") sp.body = 1u;
						else if (bd == "clear") sp.body = 2u;
						else if (bd == "tail") sp.body = 3u;
						else if (bd == "rocket" || bd == "rocketbelt") sp.body = 4u;
						else if (bd == "screw") sp.body = 5u;
						else if (bd == "backshield") sp.body = 6u;
						const std::string st = getStrFrom(spObj, "status");
						if (st == "curry") sp.status = 1u;
						else if (st == "reflect") sp.status = 2u;
						const std::string wt = getStrFrom(spObj, "weight");
						if (wt == "light") sp.weight = 1u;
						else if (wt == "heavy") sp.weight = 2u;
						const std::string spd = getStrFrom(spObj, "speed");
						if (spd == "slow") sp.speed = 1u;
						else if (spd == "fast") sp.speed = 2u;
						const std::string cam = getStrFrom(spObj, "camera");
						if (cam == "fixed") sp.camera = 1u;
						else if (cam == "angled") sp.camera = 2u;
						bool fHp = false;
						int64_t hp = getIntFrom(spObj, "staminaHp", smash4_online::kDefaultStaminaHp, &fHp);
						if (!fHp) hp = getIntFrom(spObj, "stamina_hp", smash4_online::kDefaultStaminaHp, &fHp);
						sp.stamina_hp = static_cast<uint16_t>(std::clamp<int64_t>(hp, 1, 999));
						if (!fEn && sp.has_any_modifier()) sp.enabled = true;
						sp.canonicalize();
						def.rules.specialSmashEnabled = sp.enabled;
						def.rules.specialVital = sp.vital;
						def.rules.specialSize = sp.size;
						def.rules.specialHead = sp.head;
						def.rules.specialBody = sp.body;
						def.rules.specialStatus = sp.status;
						def.rules.specialWeight = sp.weight;
						def.rules.specialSpeed = sp.speed;
						def.rules.specialCamera = sp.camera;
						def.rules.specialStaminaHp = sp.stamina_hp;
					}
				}

				if (outParsed)
					*outParsed = def;

				for (auto& existing : catalog)
				{
					if (ToUpperAscii(existing.entry.code) == code)
					{
						existing = std::move(def);
						return true;
					}
				}
				catalog.push_back(std::move(def));
				return true;
			}

			void EnsureRoomSetInitializedLocked()
			{
				if (g_room.set.active)
					return;
				g_room.set = BrawlOnlineCore::RoomSetSnapshot{};
				g_room.set.active = true;
				g_room.set.bestOf = (g_room.ruleset.bestOf >= 3u) ? g_room.ruleset.bestOf : 3u;
				g_room.set.game = 1u;
				g_room.set.score[0] = 0u;
				g_room.set.score[1] = 0u;
				g_room.set.sides[0] = 0;
				g_room.set.sides[1] = 1;
				g_room.set.sideSlots[0] = 0u;
				g_room.set.sideSlots[1] = 1u;
				g_room.set.winner = 0xFFu;
			}
		} // namespace

		// ---- CoreNetHost ----
		uint64_t CoreNetHost::monotonic_now_ms() const noexcept { return MonotonicNowMs(); }

		std::array<uint8_t, 32> CoreNetHost::active_manifest_sha256() const noexcept
		{
			return g_activeManifestSha256;
		}

		bool CoreNetHost::is_non_vanilla_mod_active() const noexcept
		{
			return smash4_online::derive_non_vanilla_mod_active(g_activeManifestSha256);
		}

		bool CoreNetHost::configure_handover(const smash4_online::MatchHandoverPlan& plan, std::string* err_out)
		{
			m_lastPlan = plan;
			m_hasLastPlan = true;
			const uint32_t relayExpiryS =
				(g_hasStoredAssignment && g_storedAssignment.match_id == plan.match_id)
					? g_storedAssignment.relay_expiry_s
					: 0u;
			const uint64_t connectToken =
				(g_hasStoredAssignment && g_storedAssignment.match_id == plan.match_id)
					? g_storedAssignment.connect_token
					: 0ull;
			const uint8_t numP = std::clamp<uint8_t>(plan.num_players, 2u, static_cast<uint8_t>(wiiunet::kMaxPlayers));
			const uint8_t gcMask = static_cast<uint8_t>((1u << numP) - 1u);
			return g_transport.ConfigureFromPlan(plan, relayExpiryS, connectToken, gcMask, &g_portRes, err_out);
		}

		bool CoreNetHost::connect_handover_pre_match(uint64_t timeout_ms)
		{
			return g_transport.ConnectPreMatch(timeout_ms);
		}

		void CoreNetHost::disconnect_handover()
		{
			m_hasLastPlan = false;
			g_transport.DisconnectHandover();
		}

		bool CoreNetHost::has_active_handover() const noexcept
		{
			return m_hasLastPlan || g_transport.IsConfigured();
		}

		bool CoreNetHost::is_transport_connected() const noexcept
		{
			return g_transport.IsConnected();
		}

		bool CoreNetHost::is_peer_disconnected() const noexcept
		{
			return g_transport.HasPeerDisconnected();
		}

		void CoreNetHost::poll_transport_only()
		{
			g_transport.PollNetwork();
		}

		bool CoreNetHost::send_setup_action(uint8_t action_kind, uint8_t target_slot,
		                                    std::span<const uint8_t> payload, uint32_t match_index)
		{
			return g_transport.SendSetupAction(action_kind, target_slot, payload, match_index);
		}

		size_t CoreNetHost::drain_setup_actions(std::vector<smash4_online::ReceivedSetupAction>& out)
		{
			return g_transport.DrainSetupActions(out);
		}

		void CoreNetHost::post_json_https_async(smash4_online::HttpPostRequest req,
		                                        std::function<void(smash4_online::HttpPostResponse)> cb)
		{
			std::vector<std::pair<std::string, std::string>> headers;
			headers.emplace_back("Content-Type", "application/json");
			headers.emplace_back("Accept", "application/json");
			if (!req.bearer_token.empty())
				headers.emplace_back("Authorization", "Bearer " + req.bearer_token);
			EnqueueHttpRequestAsync("POST", std::move(req.url), std::move(req.json_body), std::move(headers), std::move(cb));
		}

		// ---- User identity & SM4M pump ----
		void ParseUserJsonFileLocked(bool force)
		{
			if (g_onlineDir.empty())
				return;
			if (!force && g_userJsonLoaded && IsActiveMatchForNonBlockingIpcLocked())
				return;
			const uint64_t now = MonotonicNowMs();
			if (!force && g_userJsonLoaded && (now - g_lastUserCheckMs) < 1000u)
				return;
			g_lastUserCheckMs = now;

			const std::filesystem::path userPath = g_onlineDir / "user.json";
			std::error_code ec;
			if (!std::filesystem::is_regular_file(userPath, ec))
			{
				if (g_userJsonLoaded || !g_userIdentity.uid_str.empty() || g_userIdentity.present)
				{
					const bool hadUid = !g_userIdentity.uid_str.empty() || g_userIdentity.present;
					g_userIdentity = {};
					g_userJsonLoaded = false;
					if (hadUid)
					{
						ResetRankedEloStateLocked();
						if (g_initialized)
						{
							g_clientId = GenerateClientId(g_userIdentity.uid_str, g_userIdentity.effective_player_tag());
							ConfigureMmClientLocked();
							g_chatConfigDirty = true;
						}
					}
				}
				return;
			}
			const auto mtime = std::filesystem::last_write_time(userPath, ec);
			if (!force && g_userJsonLoaded && !ec && mtime == g_userJsonMtime)
				return;

			std::ifstream f(userPath, std::ios::in | std::ios::binary);
			if (!f.is_open())
				return;
			std::ostringstream ss;
			ss << f.rdbuf();
			const std::string text = ss.str();

			const std::string prevHost = g_mmHost;
			const uint16_t prevPort = g_mmPort;
			const std::string prevUid = g_userIdentity.uid_str;
			const std::string prevPlayKey = g_userIdentity.play_key;
			const std::string prevAccountsUrl = g_accountsUrl;
			const std::string prevTag = g_userIdentity.effective_player_tag();

			smash4_online::UserIdentity parsed{};
			const bool isTrainingIsolated =
				g_trainingModpackLaunch || ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess();
			if (smash4_online::parse_user_identity_json(text, parsed))
			{
				if (isTrainingIsolated)
				{
					// Fail-closed Training Mode isolation: keep ONLY local identity metadata
					// (uid_str/display_name/connect_code) for local tag-selection.json and
					// cloud-tags-seed.json lookup; strip all online auth tokens and endpoints.
					parsed.play_key.clear();
				}
				g_userIdentity = std::move(parsed);
				g_userJsonMtime = mtime;
				g_userJsonLoaded = true;
			}
			else if (!prevUid.empty())
			{
				g_userIdentity = {};
				g_userJsonMtime = mtime;
				g_userJsonLoaded = false;
			}

			if (isTrainingIsolated)
			{
				g_chatConfigDirty = false;
				return;
			}

			picojson::value root;
			if (Hygiene::ValidateJsonNestingDepth(text) &&
			    picojson::parse(root, text).empty() && root.is<picojson::object>())
			{
				const auto& obj = root.get<picojson::object>();
				auto getStr = [&](const char* k) -> std::string {
					auto it = obj.find(k);
					return (it != obj.end() && it->second.is<std::string>()) ? TrimAscii(it->second.get<std::string>()) : std::string{};
				};
				const std::string mmStr = getStr("mmServer");
				if (!mmStr.empty())
				{
					std::string h;
					uint16_t p = kDefaultMmPort;
					if (ParseHostPort(mmStr, h, p, kDefaultMmPort))
					{
						if (!g_mmHostExplicit)
							g_mmHost = h;
						if (!g_mmPortExplicit)
							g_mmPort = p;
					}
				}
				if (const std::string h = getStr("mmHost"); !h.empty() && !g_mmHostExplicit)
					g_mmHost = h;
				if (!g_mmPortExplicit)
				{
					if (auto it = obj.find("mmPort"); it != obj.end() && it->second.is<double>())
					{
						const double p = it->second.get<double>();
						if (p >= 1.0 && p <= 65535.0)
							g_mmPort = static_cast<uint16_t>(p);
					}
				}
				if (const std::string acc = getStr("accountsUrl"); !acc.empty())
				{
					g_accountsUrl = acc;
					g_accountsUrlExplicit = true;
				}
				if (const std::string reg = getStr("region"); !reg.empty())
					g_region = reg;
				if (auto itRelays = obj.find("relays"); itRelays != obj.end())
				{
					std::vector<wiiunet::RelayRegionEndpoint> parsedRelays;
					if (ParseRelaysJsonArray(itRelays->second, parsedRelays))
					{
						g_knownRelays = std::move(parsedRelays);
						PublishKnownRelaysLeaf(g_knownRelays);
					}
				}
				std::string netCidr = getStr("netplayNetwork");
				if (netCidr.empty())
					netCidr = getStr("lanIp");
				if (netCidr.empty())
					netCidr = ReadLauncherSettingsNetplayNetwork(g_onlineDir);
				g_netplayNetworkCidr = std::move(netCidr);
				PublishNetplayNetworkLeaf(g_netplayNetworkCidr);

				uint16_t nextManualPort = NatTraversal::ResolveManualPortFromEnv();
				if (nextManualPort == 0u)
				{
					if (auto itMp = obj.find("manualPort"); itMp != obj.end() && itMp->second.is<double>())
					{
						const double d = itMp->second.get<double>();
						if (d >= static_cast<double>(NatTraversal::kManualPortMin) &&
						    d <= static_cast<double>(NatTraversal::kManualPortMax))
						{
							nextManualPort = static_cast<uint16_t>(d);
						}
					}
				}
				g_manualPort = nextManualPort;
				g_mmSock.SetPreferredManualPort(g_relayOnly ? 0u : g_manualPort);
			}

			if (g_userIdentity.uid_str != prevUid)
			{
				ResetRankedEloStateLocked();
				g_roomRejoin.Clear();
			}

			if (g_initialized)
			{
				const bool endpointChanged = (g_mmHost != prevHost || g_mmPort != prevPort);
				const bool identityChanged =
					(g_userIdentity.uid_str != prevUid || g_userIdentity.effective_player_tag() != prevTag);
				if (endpointChanged)
				{
					g_roomRejoin.Clear();
					if (g_mmHost == "127.0.0.1" || g_mmHost == "::1" || g_mmHost == "localhost")
						g_region = "local";
					(void)g_mmSock.ConfigureEndpoint(g_mmHost, g_mmPort);
					NatTraversal::GlobalNatTraversal().UpdateEndpoint(g_mmHost, g_mmPort, g_relayOnly);
				}
				if (identityChanged)
					g_clientId = GenerateClientId(g_userIdentity.uid_str, g_userIdentity.effective_player_tag());
				if (endpointChanged || identityChanged)
					ConfigureMmClientLocked();
				if (g_userIdentity.uid_str != prevUid ||
				    g_userIdentity.play_key != prevPlayKey ||
				    g_accountsUrl != prevAccountsUrl)
				{
					g_chatConfigDirty = true;
				}
			}
		}

		void ConfigureChatClientSnapshotLocked(
			std::filesystem::path& outDir,
			std::string& outUid,
			std::string& outPlayKey,
			std::string& outBaseUrl,
			std::string& outClientVer,
			bool& outStartTransport)
		{
			std::string chatBaseUrl;
			bool explicitChatApi = false;
			if (const char* chatEnv = LookupEnv4Glory("CHAT_API"); chatEnv && chatEnv[0])
			{
				chatBaseUrl = TrimAscii(chatEnv);
				explicitChatApi = true;
			}
			else
			{
				chatBaseUrl = TrimAscii(g_accountsUrl);
			}
			const bool mmIsLoopback =
				(g_mmHost == "127.0.0.1" || g_mmHost == "::1" || g_mmHost == "localhost");
			const bool chatUrlIsLoopback =
				(chatBaseUrl.rfind("http://127.0.0.1", 0) == 0 ||
				 chatBaseUrl.rfind("http://localhost", 0) == 0 ||
				 chatBaseUrl.rfind("http://[::1]", 0) == 0);
			const bool chatDisabledEnv = ParseEnvBool4Glory("DISABLE_CHAT", false);
			const bool chatStreamDisabledEnv = ParseEnvBool4Glory("CHAT_STREAM_DISABLE", false);
			outStartTransport = !chatDisabledEnv && !chatStreamDisabledEnv && !IsLocalChatDisabled() &&
				(explicitChatApi || !mmIsLoopback || chatUrlIsLoopback);
			outDir = g_onlineDir;
			outUid = g_userIdentity.uid_str;
			outPlayKey = g_userIdentity.play_key;
			outBaseUrl = std::move(chatBaseUrl);
			outClientVer = ResolveMatchTelemetryClientVersion();
			g_chatConfigDirty = false;
		}

		void MaybeReconfigureChatClientUnlocked()
		{
			std::filesystem::path chatOnlineDir;
			std::string chatUid;
			std::string chatPlayKey;
			std::string chatBaseUrl;
			std::string clientVer;
			bool startChatTransport = false;
			{
				std::lock_guard lk(g_mtx);
				if (!g_initialized || !g_chatConfigDirty)
					return;
				if (g_offlineOnlyLaunch || g_trainingModpackLaunch ||
				    ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
				{
					g_chatConfigDirty = false;
					return;
				}
				ConfigureChatClientSnapshotLocked(
					chatOnlineDir, chatUid, chatPlayKey, chatBaseUrl, clientVer, startChatTransport);
			}
			ForGloryOnline::GlobalChatClient().Configure(
				chatOnlineDir, chatUid, chatPlayKey, chatBaseUrl, clientVer, startChatTransport);
		}

		void PrepareNatAndIpv6ForMmLocked(uint32_t headstartMs)
		{
			if (g_relayOnly)
				return;
			auto& nat = NatTraversal::GlobalNatTraversal();
			if (!nat.IsInitialized())
				return;
			const uint16_t port = (g_sharedMmGameplayPort != 0u) ? g_sharedMmGameplayPort : g_mmSock.LocalPort();
			nat.SetProbe6ClientId(g_clientId ? g_clientId : 1ull);
			nat.EnsureProbe6Active(0u, port);
			const bool probe6AlreadyOpen = (nat.Probe6BoundPort() != 0u);
			const uint64_t startUs = wiiunet::udp::steady_now_us();
			if (port != 0u && nat.IsNatTraversalActive())
				(void)nat.MapUdpPort(port, g_mmSock.PeerIpv4Be(), headstartMs);
			(void)nat.Poll();
			if (headstartMs > 0u && !nat.Probe6WasSkipped() && !nat.LocalIpv6().valid)
			{
				const uint32_t probe6CapMs = std::min<uint32_t>(headstartMs, NatTraversal::kPreMmProbe6WaitCapMs);
				uint32_t waitMs = probe6CapMs;
				if (probe6AlreadyOpen)
				{
					const uint64_t nowUs = wiiunet::udp::steady_now_us();
					const uint32_t elapsedMs = (nowUs > startUs)
						? static_cast<uint32_t>((nowUs - startUs) / 1000ull)
						: 0u;
					waitMs = (elapsedMs < probe6CapMs) ? (probe6CapMs - elapsedMs) : 0u;
				}
				if (waitMs > 0u)
					(void)nat.WaitProbe6Reply(waitMs);
			}
			(void)nat.Poll();
		}

		void ConfigureMmClientLocked()
		{
			smash4_online::MatchmakingClientConfig cfg = g_mmClient.config();
			cfg.client_id = g_clientId ? g_clientId : 1ull;
			cfg.region = g_region.empty() ? kDefaultRegion : g_region;
			if (const char* tagEnv = LookupEnv4Glory("PLAYER_TAG"); tagEnv && tagEnv[0])
				cfg.player_tag = TrimAscii(tagEnv);
			else
				cfg.player_tag = g_userIdentity.effective_player_tag();
			cfg.max_ping_ms = g_maxPingMs;
			cfg.measured_rtt_ms = 12u;
			cfg.queue_timeout_ms = 0ull;
			cfg.relay_only = g_relayOnly;
			cfg.gameplay_only = true;
			cfg.netcode_version = smash4_online::kCurrentNetcodeVersion;
			cfg.client_release = smash4_online::pack_client_release_from_string(
				ResolveMatchTelemetryClientVersion());
			cfg.no_dlc = !ResolveEffectiveQueueGatePolicy(
				g_activeManifestSha256, nullptr, GetLocalUnownedDlcStageMask()).has_full_ranked_dlc;
			cfg.identity = g_userIdentity;
			if (!g_handoverConsumed)
			{
				if (!g_mmSock.IsOpen())
					(void)g_mmSock.EnsureOpen();
				const uint16_t mmPort = g_mmSock.LocalPort();
				if (mmPort != 0u)
					g_sharedMmGameplayPort = mmPort;
			}
			const uint16_t effectiveLocalPort = g_relayOnly
				? 0u
				: (g_sharedMmGameplayPort != 0u
					? g_sharedMmGameplayPort
					: g_portRes.EnsureReserved(g_manualPort));
			if (!g_relayOnly)
			{
				auto& nat = NatTraversal::GlobalNatTraversal();
				if (nat.IsInitialized())
				{
					nat.SetProbe6ClientId(cfg.client_id);
					if (effectiveLocalPort != 0u)
					{
						(void)nat.MapUdpPort(effectiveLocalPort, g_mmSock.PeerIpv4Be(), /*waitHeadstartMs=*/0u);
						(void)nat.Poll();
					}
				}
			}
			const uint32_t internetLocalBe = g_mmSock.LocalIpv4Be();
			if (internetLocalBe != 0u)
				g_internetLocalIpv4BeAtomic.store(internetLocalBe, std::memory_order_release);
			uint32_t effectiveLanBe = internetLocalBe;
			const bool isDirectOrRoom =
				(g_searchMode == BrawlOnlineCore::SearchMode::Direct) ||
				(g_searchMode == BrawlOnlineCore::SearchMode::Teams) ||
				(g_mmClient.state() == smash4_online::MatchmakingState::kInRoom);
			if (!g_relayOnly && isDirectOrRoom)
			{
				const std::string cidr = SnapshotNetplayNetworkCidr();
				if (!cidr.empty())
				{
					const auto chosen = NatTraversal::ParseNetplayNetworkCidr(cidr, internetLocalBe);
					if (chosen.Valid())
						effectiveLanBe = chosen.addressBe;
				}
			}
			cfg.local_ipv4_be = g_relayOnly ? 0u : effectiveLanBe;
			cfg.local_port = effectiveLocalPort;
			cfg.local_ipv6 = g_relayOnly
				? smash4_online::MmIpv6Endpoint{}
				: NatTraversal::GlobalNatTraversal().LocalIpv6ForMm();
			g_mmClient.configure(cfg);
		}

		std::string ActiveModRulesetKeyLocked();

		void InitRoomSlotsLocked(uint8_t maxPlayers, bool isHost, const std::string& code)
		{
			ResetRoomRosterStateLocked();
			g_roomRulesSync.ResetAll();
			g_room.inRoom = true;
			g_room.joining = !isHost;
			g_room.isHost = isHost;
			g_room.error = false;
			g_room.localSlot = isHost ? 0 : -1;
			g_room.hostSlot = 0;
			g_room.code = code;
			g_room.gameNumber = 1u;
			g_room.rulesServerSeq = 0u;
			g_room.roomStatus = 0u;
			g_room.set = BrawlOnlineCore::RoomSetSnapshot{};
			g_lastReportedSetGame = 0u;
			g_lastRoomPlayerCount = isHost ? 1u : 0u;
			const uint8_t clampedMax = std::clamp<uint8_t>(maxPlayers, 2u, static_cast<uint8_t>(wiiunet::kMaxPlayers));
			const size_t slotCount = std::max<size_t>(4u, static_cast<size_t>(clampedMax));
			g_room.maxPlayers = clampedMax;
			g_room.rotationPolicy = 0u;
			g_room.activeSeatCap = smash4_online::resolve_effective_active_seat_cap(
				smash4_online::RoomRotationMode::kManual, 0u, clampedMax, g_room.teams);
			g_room.maxWinStreak = 0u;
			g_room.winStreakSlot = smash4_online::kRoomRotationInvalidSlot;
			g_room.winStreakCount = 0u;
			g_room.benchQueueSlots.clear();
			g_roomRotation.Reset();
			g_room.slots.assign(slotCount, BrawlOnlineCore::RoomSlotInfo{});
			for (size_t i = 0u; i < slotCount; ++i)
			{
				g_room.slots[i].open = (i < static_cast<size_t>(clampedMax));
				g_room.slots[i].host = (i == 0u);
				// Deterministic default balanced team assignment: even Red (0), odd Blue (1) for 2v2/3v3/4v4.
				g_room.slots[i].team = static_cast<uint8_t>(i & 1u);
			}
			if (!isHost)
			{
				// Joining a room as Guest: clear stale rules/ruleset from any prior room so
				// baseline rules are clean until authoritative Host SM4M RoomRules (0x28) arrives.
				g_room.rules = BrawlOnlineCore::RoomRulesSnapshot{};
				g_room.ruleset = BrawlOnlineCore::RoomRulesetSnapshot{};
			}
			if (!g_room.rules.valid)
			{
				g_room.rules.valid = true;
				g_room.rules.style = 1u;
				const bool is4xm = (ActiveModRulesetKeyLocked() == "4xm");
				g_room.rules.stocks = is4xm ? 4u : 2u;
				g_room.rules.timeMinutes = is4xm ? 8u : 6u;
				g_room.rules.damageRatio = 10u;
				g_room.rules.teamAttack = true;
				g_room.rules.damageGauge = true;
			}
			if (isHost)
			{
				g_roomRulesSync.dirty = true;
				g_room.slots[0].occupied = true;
				g_room.slots[0].name = g_userIdentity.effective_player_tag();
				g_room.slots[0].code = g_userIdentity.connect_code;
			}
			++g_chatSerial;
		}

		bool ModDirHas4xmPatch(const char* rawModDir)
		{
			if (!rawModDir || !rawModDir[0])
				return false;
			std::error_code ec;
			const std::filesystem::path dir(rawModDir);
			if (!std::filesystem::is_directory(dir, ec))
				return false;
			for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
			{
				if (ec)
					break;
				if (!entry.is_regular_file(ec))
					continue;
				const std::string name = ToLowerAscii(entry.path().filename().string());
				if (name.rfind("patch_4xm", 0) == 0 && name.size() >= 13u &&
				    name.compare(name.size() - 4u, 4u, ".asm") == 0)
					return true;
			}
			return false;
		}

		std::string ActiveModRulesetKeyLocked()
		{
			const char* rawEnv = std::getenv("FORGLORY_MOD_KEY");
			if (!rawEnv || !rawEnv[0])
				rawEnv = std::getenv("FORGLORY_MOD_PROFILE");
			std::string resolvedSlug;
			if (rawEnv && rawEnv[0])
			{
				const std::string slug = ToLowerAscii(TrimAscii(rawEnv));
				if (!slug.empty() && slug.size() <= 32u)
				{
					if (slug == "vanilla" || slug == "smash4" || slug == "default")
						return std::string("smash4");
					if (slug.rfind("4xm", 0) == 0)
						return std::string("4xm");
					resolvedSlug = slug;
				}
			}
			if (ModDirHas4xmPatch(std::getenv("FORGLORY_MOD_DIR")))
				return std::string("4xm");
			if (!resolvedSlug.empty())
				return resolvedSlug;
			return smash4_online::plugins::mod_ruleset_v304::is_canonical_4xm_manifest(g_activeManifestSha256)
				? std::string("4xm")
				: std::string("smash4");
		}

		void RefreshRoomRulesetCatalogLocked()
		{
			g_roomRulesetCatalog.clear();
			const std::string activeModKey = ActiveModRulesetKeyLocked();
			const std::vector<uint16_t> kStarters{ 1u, 2u, 30u, 29u, 20u };
			const std::vector<uint16_t> kCounterpicks{ 48u, 43u, 31u, 49u };
			const std::vector<uint16_t> kVanillaOmegaStages{ 43u, 31u, 49u };
			const std::vector<std::vector<uint8_t>> kVanillaLinkedStages{
				{ 1u, 48u },
				{ 2u, 43u, 31u, 49u }
			};
			const std::vector<uint8_t> kStrikes{ 1u, 2u, 1u };
			const std::vector<uint16_t> k4xmStarters{ 1u, 19u, 22u, 30u, 29u };
			const std::vector<uint16_t> k4xmCounterpicks{ 3u, 41u, 10u, 21u, 54u };

			if (activeModKey == "4xm")
			{
				auto r1 = MakeBuiltinRuleset(
					"4XM1V1", "4xM Ruleset (4s/8m Bo3)", "4xM",
					3u, 4u, 8u, true, false, "stage-strike", k4xmStarters, k4xmCounterpicks, kStrikes, 3u, true);
				r1.modKey = "4xm";
				r1.omegaStages = {};
				r1.ruleset.omegaStages = r1.omegaStages;
				r1.ruleset.hasExplicitStageExtras = true;
				r1.handicap = false;
				r1.handicapMaxPercent = 0u;
				r1.hasExplicitHandicap = false;
				r1.rules.handicap = false;
				r1.rules.handicapMaxPercent = 0u;
				r1.rules.hasExplicitHandicap = false;
				g_roomRulesetCatalog.push_back(std::move(r1));

				auto rFree = MakeBuiltinRuleset(
					"4XMFREE", "4xM Free Play", "4xM",
					0u, 4u, 8u, true, true, "loser-picks", k4xmStarters, k4xmCounterpicks, kStrikes, 0u, false);
				rFree.modKey = "4xm";
				rFree.omegaStages = {};
				rFree.ruleset.omegaStages = rFree.omegaStages;
				rFree.ruleset.hasExplicitStageExtras = true;
				rFree.handicap = false;
				rFree.handicapMaxPercent = 0u;
				rFree.hasExplicitHandicap = false;
				rFree.rules.handicap = false;
				rFree.rules.handicapMaxPercent = 0u;
				rFree.rules.hasExplicitHandicap = false;
				g_roomRulesetCatalog.push_back(std::move(rFree));

				auto r2 = MakeBuiltinRuleset(
					"4XM2V2", "4xM Ruleset Doubles (4s/8m Bo3)", "4xM",
					3u, 4u, 8u, true, false, "stage-strike", k4xmStarters, k4xmCounterpicks, kStrikes, 3u, true);
				r2.modKey = "4xm";
				r2.omegaStages = {};
				r2.ruleset.omegaStages = r2.omegaStages;
				r2.ruleset.hasExplicitStageExtras = true;
				r2.handicap = false;
				r2.handicapMaxPercent = 0u;
				r2.hasExplicitHandicap = false;
				r2.rules.handicap = false;
				r2.rules.handicapMaxPercent = 0u;
				r2.rules.hasExplicitHandicap = false;
				g_roomRulesetCatalog.push_back(std::move(r2));
			}
			else
			{
				auto addVanillaPreset = [&](RoomRulesetDefinition def) {
					def.omegaStages = kVanillaOmegaStages;
					def.ruleset.omegaStages = kVanillaOmegaStages;
					def.linkedStages = kVanillaLinkedStages;
					def.ruleset.linkedStages = kVanillaLinkedStages;
					def.ruleset.hasExplicitStageExtras = true;
					g_roomRulesetCatalog.push_back(std::move(def));
				};
				addVanillaPreset(MakeBuiltinRuleset(
					"4GLORY1V1", "4Glory Singles (Bo3)", "4Glory",
					3u, 2u, 6u, true, false, "stage-strike", kStarters, kCounterpicks, kStrikes, 1u, true));
				addVanillaPreset(MakeBuiltinRuleset(
					"4GLORYBO5", "4Glory Singles (Bo5)", "4Glory",
					5u, 2u, 6u, true, false, "stage-strike", kStarters, kCounterpicks, kStrikes, 1u, true));
				addVanillaPreset(MakeBuiltinRuleset(
					"4GLORYFREE", "4Glory Free Play", "4Glory",
					0u, 2u, 6u, true, true, "loser-picks", kStarters, kCounterpicks, kStrikes, 0u, false));
				addVanillaPreset(MakeBuiltinRuleset(
					"4GLORY2V2", "4Glory Doubles (Bo3)", "4Glory",
					3u, 3u, 8u, true, false, "stage-strike", kStarters, kCounterpicks, kStrikes, 1u, true));
			}

			if (g_onlineDir.empty())
				return;

			auto parseJsonFile = [&](const std::filesystem::path& path) {
				std::error_code ec;
				if (!std::filesystem::is_regular_file(path, ec))
					return;
				std::ifstream f(path, std::ios::in | std::ios::binary);
				if (!f.is_open())
					return;
				std::ostringstream ss;
				ss << f.rdbuf();
				const std::string rawJson = ss.str();
				picojson::value root;
				if (!Hygiene::ValidateJsonNestingDepth(rawJson) || !picojson::parse(root, rawJson).empty())
					return;
				if (root.is<picojson::array>())
				{
					for (const auto& item : root.get<picojson::array>())
						if (item.is<picojson::object>())
							(void)ParseCustomRulesetEntry(item.get<picojson::object>(), g_roomRulesetCatalog, activeModKey);
				}
				else if (root.is<picojson::object>())
				{
					const auto& obj = root.get<picojson::object>();
					if (auto it = obj.find("rulesets"); it != obj.end() && it->second.is<picojson::array>())
					{
						for (const auto& item : it->second.get<picojson::array>())
							if (item.is<picojson::object>())
								(void)ParseCustomRulesetEntry(item.get<picojson::object>(), g_roomRulesetCatalog, activeModKey);
					}
					else if (auto em = obj.find("entriesByMod"); em != obj.end() && em->second.is<picojson::object>())
					{
						const auto& emo = em->second.get<picojson::object>();
						if (auto mit = emo.find(activeModKey); mit != emo.end() && mit->second.is<picojson::array>())
						{
							for (const auto& item : mit->second.get<picojson::array>())
								if (item.is<picojson::object>())
									(void)ParseCustomRulesetEntry(item.get<picojson::object>(), g_roomRulesetCatalog, activeModKey);
						}
					}
					else if (auto bm = obj.find("byMod"); bm != obj.end() && bm->second.is<picojson::object>())
					{
						const auto& bmo = bm->second.get<picojson::object>();
						if (auto mit = bmo.find(activeModKey); mit != bmo.end() && mit->second.is<picojson::array>())
						{
							for (const auto& item : mit->second.get<picojson::array>())
								if (item.is<picojson::object>())
									(void)ParseCustomRulesetEntry(item.get<picojson::object>(), g_roomRulesetCatalog, activeModKey);
						}
					}
					else
					{
						const std::string stemFb = path.stem().string();
						(void)ParseCustomRulesetEntry(obj, g_roomRulesetCatalog, activeModKey, nullptr, stemFb);
					}
				}
			};

			// 1. Top-level index (<onlineDir>/rulesets.json)
			parseJsonFile(g_onlineDir / "rulesets.json");

			// 2. Mod-separated local store (<onlineDir>/rulesets/<activeModKey>/*.json)
			std::error_code dirEc;
			const std::filesystem::path modDir = g_onlineDir / "rulesets" / activeModKey;
			if (std::filesystem::is_directory(modDir, dirEc))
			{
				for (const auto& ent : std::filesystem::directory_iterator(modDir, dirEc))
				{
					if (dirEc)
						break;
					if (ent.is_regular_file(dirEc) && ToLowerAscii(ent.path().extension().string()) == ".json")
						parseJsonFile(ent.path());
				}
			}
		}

		bool ApplyRoomRulesetCodeLocked(const std::string& code)
		{
			RefreshRoomRulesetCatalogLocked();
			const std::string norm = ToUpperAscii(TrimAscii(code));
			if (norm.empty())
				return false;
			for (const auto& def : g_roomRulesetCatalog)
			{
				if (ToUpperAscii(def.entry.code) == norm)
				{
					g_room.ruleset = def.ruleset;
					g_room.rules = def.rules;
					return true;
				}
			}
			return false;
		}

		bool ApplyRulesetJsonLocked(const std::string& jsonText)
		{
			picojson::value v;
			if (!Hygiene::ValidateJsonNestingDepth(jsonText) ||
			    !picojson::parse(v, jsonText).empty() || !v.is<picojson::object>())
				return false;
			const std::string activeModKey = ActiveModRulesetKeyLocked();
			RoomRulesetDefinition parsed{};
			if (!ParseCustomRulesetEntry(v.get<picojson::object>(), g_roomRulesetCatalog, activeModKey, &parsed, "LOCAL"))
				return false;
			g_room.ruleset = parsed.ruleset;
			g_room.rules = parsed.rules;
			return true;
		}

		uint8_t StageChoiceWireToU8(std::string_view s) noexcept
		{
			if (s == "loser-picks-list" || s == "list") return 1u;
			if (s == "strike" || s == "stage-strike") return 2u;
			if (s == "random" || s == "random-legal") return 3u;
			if (s == "anyone-picks" || s == "anyone") return 4u;
			return 0u;
		}

		const char* StageChoiceU8ToWire(uint8_t sc) noexcept
		{
			switch (sc % 5u)
			{
			case 0: return "loser-picks";
			case 1: return "loser-picks-list";
			case 2: return "strike";
			case 3: return "random";
			case 4: return "anyone-picks";
			default: return "loser-picks";
			}
		}

		uint64_t Fnv1a64Bytes(const uint8_t* data, size_t len) noexcept
		{
			uint64_t h = 14695981039346656037ull;
			for (size_t i = 0u; i < len; ++i)
			{
				h ^= static_cast<uint64_t>(data[i]);
				h *= 1099511628211ull;
			}
			return h;
		}

		smash4_online::RoomLobbyRulesWire BuildRoomLobbyRulesWireLocked()
		{
			smash4_online::RoomLobbyRulesWire w{};
			w.style = g_room.rules.style;
			w.stocks = g_room.rules.stocks;
			w.time_minutes = g_room.rules.timeMinutes;
			w.damage_ratio = g_room.rules.damageRatio;
			w.item_frequency = g_room.rules.itemFrequency;
			w.team_attack = g_room.rules.teamAttack;
			w.pause_normal = g_room.rules.pauseNormal;
			w.score_display = g_room.rules.scoreDisplay;
			w.damage_gauge = g_room.rules.damageGauge;
			w.hazards = g_room.rules.hazards;
			w.stock_control = g_room.rules.stockControl;
			w.custom_fighters = g_room.rules.customFighters;
			w.handicap = g_room.rules.handicap;
			w.handicap_max_percent = g_room.rules.handicapMaxPercent;
			w.has_explicit_handicap = g_room.rules.hasExplicitHandicap;
			w.has_custom_mii_size_override = g_room.rules.hasCustomMiiSizeOverride;
			w.custom_mii_size = g_room.rules.customMiiSize;
			w.item_switch_mask = g_room.rules.itemSwitchMask;
			w.stage_choice = StageChoiceWireToU8(g_room.ruleset.stageChoice);
			w.best_of = g_room.ruleset.bestOf;
			w.bans = g_room.ruleset.bans;
			w.dsr = g_room.ruleset.dsr;
			w.alternate_stages = g_room.ruleset.alternateStages;
			w.has_explicit_stage_extras = g_room.ruleset.hasExplicitStageExtras;
			w.starters = g_room.ruleset.starters;
			w.counterpicks = g_room.ruleset.counterpicks;
			w.strikes = g_room.ruleset.strikes;
			w.omega_stages = g_room.ruleset.omegaStages;
			w.linked_stages = g_room.ruleset.linkedStages;
			w.ruleset_code = g_room.ruleset.code;
			w.ruleset_name = g_room.ruleset.name;
			w.casual.show_results = g_room.rules.showResults;
			w.casual.sd_penalty_2 = g_room.rules.sdPenalty2;
			w.casual.sudden_death_mode = g_room.rules.suddenDeathMode;
			w.casual.equipment_mode = g_room.rules.equipmentMode;
			w.casual.allow_equip_stats = g_room.rules.allowEquipStats;
			w.casual.equip_stat_cap = g_room.rules.equipStatCap;
			w.casual.global_equipment.attack = g_room.rules.globalEquipAttack;
			w.casual.global_equipment.defense = g_room.rules.globalEquipDefense;
			w.casual.global_equipment.speed = g_room.rules.globalEquipSpeed;
			w.casual.global_equipment.bonus_ids = g_room.rules.globalEquipBonuses;
			w.casual.special_smash.enabled = g_room.rules.specialSmashEnabled;
			w.casual.special_smash.vital = g_room.rules.specialVital;
			w.casual.special_smash.size = g_room.rules.specialSize;
			w.casual.special_smash.head = g_room.rules.specialHead;
			w.casual.special_smash.body = g_room.rules.specialBody;
			w.casual.special_smash.status = g_room.rules.specialStatus;
			w.casual.special_smash.weight = g_room.rules.specialWeight;
			w.casual.special_smash.speed = g_room.rules.specialSpeed;
			w.casual.special_smash.camera = g_room.rules.specialCamera;
			w.casual.special_smash.stamina_hp = g_room.rules.specialStaminaHp;
			w.casual.canonicalize();
			return w;
		}

		void PublishHostRoomRulesLocked(bool force)
		{
			if (!g_initialized || g_clientId == 0ull || !g_room.inRoom || !g_room.isHost ||
			    g_room.localSlot != 0 || g_room.code.empty())
			{
				return;
			}
			if (g_searchMode == BrawlOnlineCore::SearchMode::Direct && !g_activeDirectCode.empty())
				return;
			if (g_handoverConsumed ||
			    g_mmClient.state() != smash4_online::MatchmakingState::kInRoom ||
			    g_mmClient.room_current_players() == 0u ||
			    !g_mmSock.IsOpen())
			{
				return;
			}
			const std::string normCode = ToUpperAscii(g_room.code);
			if (normCode.empty() || normCode.size() > smash4_online::kMmRoomCodeMax)
				return;

			const smash4_online::RoomLobbyRulesWire wireRules = BuildRoomLobbyRulesWireLocked();
			std::vector<uint8_t> s4rl;
			if (!smash4_online::encode_room_lobby_rules_wire(wireRules, s4rl) || s4rl.empty())
				return;
			const uint64_t hash = Fnv1a64Bytes(s4rl.data(), s4rl.size());
			if (!force && !g_roomRulesSync.dirty &&
			    g_roomRulesSync.localPublishedSeq > 0u &&
			    hash == g_roomRulesSync.lastPublishedHash &&
			    g_roomRulesSync.ackedServerSeq >= g_roomRulesSync.localPublishedSeq)
			{
				return;
			}
			if (hash != g_roomRulesSync.lastPublishedHash || g_roomRulesSync.localPublishedSeq == 0u)
			{
				g_roomRulesSync.localPublishedSeq =
					std::max(g_roomRulesSync.localPublishedSeq, g_roomRulesSync.ackedServerSeq) + 1u;
				g_roomRulesSync.lastPublishedHash = hash;
				g_roomRulesSync.retries = 0u;
			}

			const bool hasAccount =
				g_userIdentity.present &&
				g_userIdentity.uuid_valid &&
				!g_userIdentity.play_key.empty() &&
				g_userIdentity.play_key.size() <= smash4_online::kPlayKeyWireMax;
			smash4_online::MmRoomRulesPacket pkt{};
			pkt.client_id = g_clientId;
			pkt.room_code = normCode;
			pkt.flags = static_cast<uint8_t>(
				smash4_online::kMmRoomRulesFlagPublish |
				(hasAccount ? smash4_online::kMmRoomRulesFlagHasAccount : 0u));
			pkt.rules_seq = g_roomRulesSync.localPublishedSeq;
			pkt.has_account = hasAccount;
			if (hasAccount)
			{
				pkt.uid = g_userIdentity.uuid;
				pkt.play_key = g_userIdentity.play_key;
			}
			pkt.payload = std::move(s4rl);

			std::vector<uint8_t> dgram;
			if (!smash4_online::encode_mm_room_rules_packet(pkt, dgram))
				return;
			if (g_mmSock.SendDatagram(dgram.data(), dgram.size()))
			{
				g_roomRulesSync.dirty = false;
				g_roomRulesSync.lastTxMs = MonotonicNowMs();
			}
		}

		void SendGuestRoomRulesSubscribeLocked()
		{
			if (!g_initialized || g_clientId == 0ull || !g_room.inRoom || g_room.isHost ||
			    g_room.localSlot < 0 || g_room.code.empty())
			{
				return;
			}
			if (g_searchMode == BrawlOnlineCore::SearchMode::Direct && !g_activeDirectCode.empty())
				return;
			if (g_handoverConsumed ||
			    g_mmClient.state() != smash4_online::MatchmakingState::kInRoom ||
			    g_mmClient.room_current_players() == 0u ||
			    !g_mmSock.IsOpen())
			{
				return;
			}
			const std::string normCode = ToUpperAscii(g_room.code);
			if (normCode.empty() || normCode.size() > smash4_online::kMmRoomCodeMax)
				return;

			const bool hasAccount =
				g_userIdentity.present &&
				g_userIdentity.uuid_valid &&
				!g_userIdentity.play_key.empty() &&
				g_userIdentity.play_key.size() <= smash4_online::kPlayKeyWireMax;
			smash4_online::MmRoomRulesPacket pkt{};
			pkt.client_id = g_clientId;
			pkt.room_code = normCode;
			pkt.flags = hasAccount ? smash4_online::kMmRoomRulesFlagHasAccount : 0u;
			pkt.rules_seq = g_roomRulesSync.lastAppliedServerSeq;
			pkt.has_account = hasAccount;
			if (hasAccount)
			{
				pkt.uid = g_userIdentity.uuid;
				pkt.play_key = g_userIdentity.play_key;
			}

			std::vector<uint8_t> dgram;
			if (!smash4_online::encode_mm_room_rules_packet(pkt, dgram))
				return;
			if (g_mmSock.SendDatagram(dgram.data(), dgram.size()))
			{
				g_roomRulesSync.lastTxMs = MonotonicNowMs();
				if (g_roomRulesSync.retries < 255u)
					++g_roomRulesSync.retries;
			}
		}

		bool ApplyRoomRulesBroadcastLocked(const smash4_online::MmRoomRulesPacket& pkt)
		{
			if (!g_room.inRoom || (pkt.flags & smash4_online::kMmRoomRulesFlagServerBroadcast) == 0u)
				return false;
			if (g_searchMode == BrawlOnlineCore::SearchMode::Direct && !g_activeDirectCode.empty())
				return false;
			const std::string normCode = ToUpperAscii(pkt.room_code);
			if (normCode.empty())
				return false;
			if (!g_room.code.empty() && ToUpperAscii(g_room.code) != normCode)
				return false;

			if (g_room.isHost)
			{
				if (pkt.rules_seq > g_roomRulesSync.ackedServerSeq)
					g_roomRulesSync.ackedServerSeq = pkt.rules_seq;
				return false;
			}

			g_roomRulesSync.subscribedOnServer = true;
			if (pkt.payload.empty())
				return false;
			if (pkt.rules_seq == 0u || pkt.rules_seq <= g_roomRulesSync.lastAppliedServerSeq)
				return false;

			smash4_online::RoomLobbyRulesWire decoded{};
			if (!smash4_online::decode_room_lobby_rules_wire(pkt.payload.data(), pkt.payload.size(), decoded))
				return false;

			g_room.rules.valid = true;
			g_room.rules.style = decoded.style;
			g_room.rules.stocks = decoded.stocks;
			g_room.rules.timeMinutes = decoded.time_minutes;
			g_room.rules.damageRatio = decoded.damage_ratio;
			g_room.rules.teamAttack = decoded.team_attack;
			g_room.rules.pauseNormal = decoded.pause_normal;
			g_room.rules.itemFrequency = decoded.item_frequency;
			g_room.rules.itemSwitchMask = decoded.item_switch_mask;
			g_room.rules.hazards = decoded.hazards;
			g_room.rules.scoreDisplay = decoded.score_display;
			g_room.rules.damageGauge = decoded.damage_gauge;
			g_room.rules.stockControl = decoded.stock_control;
			g_room.rules.customFighters = decoded.custom_fighters;
			g_room.rules.handicap = decoded.handicap;
			g_room.rules.handicapMaxPercent = decoded.handicap_max_percent;
			g_room.rules.hasExplicitHandicap = decoded.has_explicit_handicap;
			g_room.rules.hasCustomMiiSizeOverride = decoded.has_custom_mii_size_override;
			g_room.rules.customMiiSize = decoded.custom_mii_size;
			g_room.rules.showResults = decoded.casual.show_results;
			g_room.rules.sdPenalty2 = decoded.casual.sd_penalty_2;
			g_room.rules.suddenDeathMode = decoded.casual.sudden_death_mode;
			g_room.rules.equipmentMode = decoded.casual.equipment_mode;
			g_room.rules.allowEquipStats = decoded.casual.allow_equip_stats;
			g_room.rules.equipStatCap = decoded.casual.equip_stat_cap;
			g_room.rules.globalEquipAttack = decoded.casual.global_equipment.attack;
			g_room.rules.globalEquipDefense = decoded.casual.global_equipment.defense;
			g_room.rules.globalEquipSpeed = decoded.casual.global_equipment.speed;
			g_room.rules.globalEquipBonuses = decoded.casual.global_equipment.bonus_ids;
			g_room.rules.specialSmashEnabled = decoded.casual.special_smash.enabled;
			g_room.rules.specialVital = decoded.casual.special_smash.vital;
			g_room.rules.specialSize = decoded.casual.special_smash.size;
			g_room.rules.specialHead = decoded.casual.special_smash.head;
			g_room.rules.specialBody = decoded.casual.special_smash.body;
			g_room.rules.specialStatus = decoded.casual.special_smash.status;
			g_room.rules.specialWeight = decoded.casual.special_smash.weight;
			g_room.rules.specialSpeed = decoded.casual.special_smash.speed;
			g_room.rules.specialCamera = decoded.casual.special_smash.camera;
			g_room.rules.specialStaminaHp = decoded.casual.special_smash.stamina_hp;

			g_room.ruleset.stageChoice = StageChoiceU8ToWire(decoded.stage_choice);
			g_room.ruleset.bestOf = (decoded.best_of == 3u || decoded.best_of == 5u || decoded.best_of == 7u)
				? decoded.best_of
				: 0u;
			g_room.ruleset.bans = decoded.bans;
			g_room.ruleset.dsr = decoded.dsr;
			g_room.ruleset.alternateStages = decoded.alternate_stages;
			if (!decoded.starters.empty())
				g_room.ruleset.starters = decoded.starters;
			if (!decoded.counterpicks.empty() || !decoded.starters.empty())
				g_room.ruleset.counterpicks = decoded.counterpicks;
			if (!decoded.strikes.empty())
				g_room.ruleset.strikes = decoded.strikes;
			if (decoded.has_explicit_stage_extras || !decoded.omega_stages.empty() || !decoded.linked_stages.empty())
			{
				g_room.ruleset.omegaStages = decoded.omega_stages;
				g_room.ruleset.linkedStages = decoded.linked_stages;
				g_room.ruleset.hasExplicitStageExtras = true;
			}
			if (!decoded.ruleset_code.empty())
				g_room.ruleset.code = decoded.ruleset_code;
			if (!decoded.ruleset_name.empty())
				g_room.ruleset.name = decoded.ruleset_name;

			g_room.rulesServerSeq = pkt.rules_seq;
			g_roomRulesSync.lastAppliedServerSeq = pkt.rules_seq;
			return true;
		}

		void BroadcastRoomRulesS4rrLocked()
		{
			if (!g_room.inRoom || !g_room.isHost || !g_transport.IsConnected())
				return;
			smash4_online::CustomRoomRuleset s4rr{};
			s4rr.format = g_room.teams ? smash4_online::RoomMatchFormat::kDoubles2v2
			                           : smash4_online::RoomMatchFormat::kSingles1v1;
			s4rr.stock_count = g_room.rules.stocks;
			s4rr.time_minutes = g_room.rules.timeMinutes;
			s4rr.teams_enabled = g_room.teams;
			s4rr.team_attack = g_room.rules.teamAttack;
			s4rr.items_enabled = (g_room.rules.itemFrequency > 0u);
			s4rr.custom_specials = g_room.rules.customFighters;
			s4rr.rotation_policy = smash4_online::room_rotation_policy_from_mode(
				smash4_online::normalize_room_rotation_mode(g_room.rotationPolicy));
			s4rr.room_capacity = std::clamp<uint8_t>(
				g_room.maxPlayers,
				s4rr.match_size(),
				static_cast<uint8_t>(wiiunet::kMaxPlayers));
			s4rr.max_win_streak = (s4rr.rotation_policy == smash4_online::RoomRotationPolicy::kWinnerStays)
				? std::min<uint8_t>(g_room.maxWinStreak, smash4_online::kMaxRoomRotationWinStreak)
				: 0u;
			s4rr.launch_rate_x10 = std::clamp<uint8_t>(g_room.rules.damageRatio, 5u, 20u);
			s4rr.best_of = g_room.ruleset.bestOf;
			s4rr.extra_ruleset_bits = g_room.rules.showResults ? 0u : smash4_online::kRuleSkipResults;
			if (g_room.rules.sdPenalty2)
				s4rr.extra_ruleset_bits |= smash4_online::kRuleSdPenalty2;
			if (g_room.rules.pauseNormal)
				s4rr.extra_ruleset_bits |= smash4_online::kRulePauseAllowed;
			if (g_room.rules.hazards)
				s4rr.extra_ruleset_bits |= smash4_online::kRuleHazardsOn;
			if (g_room.ruleset.alternateStages)
				s4rr.extra_ruleset_bits |= smash4_online::kRuleAlternateStages;
			if (g_room.rules.stockControl)
				s4rr.extra_ruleset_bits |= smash4_online::kRuleStockControl;

			std::array<uint8_t, smash4_online::kCustomRoomRulesetWireBytes> wire{};
			size_t wireLen = 0u;
			if (smash4_online::encode_custom_room_ruleset(s4rr, wire.data(), wire.size(), wireLen) && wireLen > 0u)
			{
				(void)g_transport.SendSetupAction(
					static_cast<uint8_t>(smash4_online::GameSetupActionKind::kRoomRulesetSync),
					0xFFu,
					std::span<const uint8_t>(wire.data(), wireLen),
					g_room.gameNumber);
			}
		}

		void FlushAndPumpMmLocked()
		{
			if (!g_initialized)
				return;

			// 0. Poll async IPv6 AAAA discovery & SM46 reflexive probe replies (zero blocking)
			if (!g_relayOnly && NatTraversal::GlobalNatTraversal().Poll())
			{
				smash4_online::MatchmakingClientConfig cfg = g_mmClient.config();
				const auto prevV6 = cfg.local_ipv6;
				cfg.local_ipv6 = NatTraversal::GlobalNatTraversal().LocalIpv6ForMm();
				g_mmClient.configure(cfg);
				const bool newlyValidV6 =
					cfg.local_ipv6.valid && cfg.local_ipv6.port != 0u &&
					(!prevV6.valid || prevV6.port != cfg.local_ipv6.port || prevV6.addr != cfg.local_ipv6.addr);
				if (newlyValidV6 && !g_handoverConsumed && g_mmSock.IsOpen())
				{
					if (g_mmClient.state() == smash4_online::MatchmakingState::kInRoom)
					{
						if (g_mmClient.room_current_players() > 0u)
						{
							(void)SendIdempotentRoomIpv6RefreshLocked();
							g_roomLobbySync.ipv6RefreshQueued = false;
						}
						else
						{
							g_roomLobbySync.ipv6RefreshQueued = true;
						}
					}
					else if (g_mmClient.state() == smash4_online::MatchmakingState::kQueuing)
					{
						(void)SendIdempotentQueueIpv6RefreshLocked();
					}
				}
			}

			// 1. Drain inbound UDP SM4M datagrams into MatchmakingClient
			std::array<uint8_t, 2048> rxBuf{};
			bool receivedRoomReplyThisPoll = false;
			for (int i = 0; i < 32; ++i)
			{
				size_t len = 0u;
				if (!g_mmSock.RecvDatagram(rxBuf.data(), rxBuf.size(), len))
					break;
				if (len >= smash4_online::kMmHeaderBytes && rxBuf[5] == kMmMsgRoomRoster)
				{
					RoomRosterPacket roster{};
					if (DecodeRoomRoster(rxBuf.data(), len, roster))
					{
						const bool isDirectRoom =
							(g_searchMode == BrawlOnlineCore::SearchMode::Direct && !g_activeDirectCode.empty());
						// Do NOT disarm 60s auto-rejoin grace on a stray RoomRoster while
						// MatchmakingClient has not yet confirmed membership (room_current_players == 0):
						// let RoomReply(kOk) confirm the rejoin cleanly.
						const bool rosterCanConfirmRejoin =
							!g_roomRejoin.rejoining || (g_mmClient.room_current_players() > 0u);
						if (!isDirectRoom && !roster.roomCode.empty() && rosterCanConfirmRejoin &&
						    (g_room.inRoom || g_roomRejoin.IsArmedFor(roster.roomCode)))
						{
							g_roomRejoin.OnConfirmedRoomActivity(roster.roomCode, MonotonicNowMs());
						}
						if (ApplyRoomRosterLocked(roster))
						{
							EmitLog("SM4M RoomRoster(code=" + roster.roomCode +
								", seq=" + std::to_string(roster.rosterSeq) +
								", hostSlot=" + std::to_string(roster.hostSlot) +
								", members=" + std::to_string(roster.members.size()) + ")");
						}
					}
					continue;
				}
				if (len >= smash4_online::kMmHeaderBytes && rxBuf[5] == kMmMsgRoomRules)
				{
					smash4_online::MmRoomRulesPacket rulesPkt{};
					if (smash4_online::decode_mm_room_rules_packet(rxBuf.data(), len, rulesPkt))
					{
						if (ApplyRoomRulesBroadcastLocked(rulesPkt))
						{
							EmitLog("SM4M RoomRules(code=" + rulesPkt.room_code +
								", seq=" + std::to_string(rulesPkt.rules_seq) +
								", stocks=" + std::to_string(g_room.rules.stocks) +
								", mins=" + std::to_string(g_room.rules.timeMinutes) +
								", customFighters=" + std::to_string(g_room.rules.customFighters ? 1 : 0) +
								", hc=" + std::to_string(g_room.rules.handicap ? 1 : 0) + ":" + std::to_string(g_room.rules.handicapMaxPercent) +
								", items=" + std::to_string(g_room.rules.itemFrequency) + ")");
						}
					}
					continue;
				}
				smash4_online::MmPacket decoded{};
				const bool decodedOk = smash4_online::decode_mm_packet(rxBuf.data(), len, decoded);

				if (decodedOk && decoded.type == smash4_online::MmMsgType::kRoomReply)
				{
					// Transient RoomStart before 2nd player joins (or while peers confirm) returns kNotEnoughPlayers:
					// keep MatchmakingClient in kInRoom so host retries cleanly, and emit a rate-limited log with detail.
					if (decoded.status == smash4_online::MatchmakingError::kNotEnoughPlayers &&
					    (g_ipcAutoStartRoomHost || g_roomMatchStartRequested) &&
					    g_mmClient.state() == smash4_online::MatchmakingState::kInRoom)
					{
						const uint64_t nowMs = MonotonicNowMs();
						if (g_lastNotEnoughPlayersLogMs == 0u || (nowMs - g_lastNotEnoughPlayersLogMs) >= 2000u)
						{
							g_lastNotEnoughPlayersLogMs = nowMs;
							EmitLog("SM4M RoomStart waiting (kNotEnoughPlayers, code=" + decoded.room_code +
								", players=" + std::to_string(decoded.current_players) + "/" +
								std::to_string(decoded.max_players) +
								(decoded.detail.empty() ? std::string{} : (", detail=" + decoded.detail)) + ")");
						}
						continue;
					}

					// Direct Connect 1v1 seamless pairing: if async join_room(code) replies kRoomNotFound,
					// reset MatchmakingClient, reconfigure, create private 2P Direct room, and arm auto-start!
					if (decoded.status == smash4_online::MatchmakingError::kRoomNotFound &&
					    g_directAutoCreatePending && !g_activeDirectCode.empty())
					{
						g_directAutoCreatePending = false;
						const std::string fallbackCode = g_activeDirectCode;
						g_mmClient.reset();
						ConfigureMmClientLocked();
						std::string cerr;
						if (g_mmClient.create_room(fallbackCode, 2u, true, &cerr))
						{
							g_ipcAutoStartRoomHost = true;
							g_roomMatchStartRequested = true;
							g_roomCreatedAtMs = MonotonicNowMs();
							g_lastRoomStartTryMs = 0u;
							EmitLog("SM4M Direct code '" + fallbackCode + "' not yet hosted -> created private 2P Direct room");
							continue;
						}
					}
					else if (decoded.status == smash4_online::MatchmakingError::kOk)
					{
						g_directAutoCreatePending = false;
						if (g_searchMode == BrawlOnlineCore::SearchMode::Direct && !g_activeDirectCode.empty() &&
						    decoded.local_slot == 0u)
						{
							g_ipcAutoStartRoomHost = true;
							g_roomMatchStartRequested = true;
						}
					}
					else
					{
						g_directAutoCreatePending = false;
					}
				}

				if (g_mmClient.on_datagram(rxBuf.data(), len) && decodedOk)
				{
					auto noteUpdateOrMaintenanceIfMatched = [&](std::string_view detail) {
						std::string reqVer;
						if (ParseUpdateRequiredFromMmDetail(detail, reqVer))
						{
							g_mmRequiredUpdateVersion = reqVer;
							EmitLog("[ForGlory:Update] Matchmaker requires client v" + reqVer);
							return;
						}
						std::string maintEta;
						if (ParseMaintenanceFromMmDetail(detail, maintEta))
						{
							g_mmMaintenanceActive = true;
							if (!maintEta.empty())
								g_mmMaintenanceEta = maintEta;
							EmitLog("[ForGlory:Maintenance] Matchmaker reported temporary maintenance" +
								(maintEta.empty() ? std::string{} : (" (ETA " + maintEta + ")")));
						}
					};
					if (decoded.type == smash4_online::MmMsgType::kQueueAck)
					{
						g_searchAckWatchdog.OnAckReceived();
						if (decoded.status == smash4_online::MatchmakingError::kProtocolError)
							noteUpdateOrMaintenanceIfMatched(decoded.detail);
						EmitLog("SM4M QueueAck(status=" + std::string(smash4_online::matchmaking_error_name(decoded.status)) +
							", ticket=" + std::to_string(decoded.queue_ticket) + ")");
					}
					else if (decoded.type == smash4_online::MmMsgType::kRoomReply)
					{
						receivedRoomReplyThisPoll = true;
						g_searchAckWatchdog.OnAckReceived();
						if (decoded.status == smash4_online::MatchmakingError::kProtocolError)
							noteUpdateOrMaintenanceIfMatched(decoded.detail);
						const bool isDirectReply =
							(g_searchMode == BrawlOnlineCore::SearchMode::Direct && !g_activeDirectCode.empty());
						if (decoded.status == smash4_online::MatchmakingError::kOk && !isDirectReply)
						{
							const bool completedRejoin = g_roomRejoin.rejoining;
							const std::string confirmedCode =
								!decoded.room_code.empty() ? decoded.room_code : g_room.code;
							if (!confirmedCode.empty())
								g_roomRejoin.OnConfirmedRoomActivity(confirmedCode, MonotonicNowMs());
							if (completedRejoin)
								g_lastSentRoomMemberStateValid = false;
						}
						else if (decoded.status != smash4_online::MatchmakingError::kOk &&
						         decoded.status != smash4_online::MatchmakingError::kNotEnoughPlayers &&
						         decoded.status != smash4_online::MatchmakingError::kNotRoomHost &&
						         !(g_mmClient.room_current_players() > 0u &&
						           decoded.status == smash4_online::MatchmakingError::kInvalidRequest))
						{
							// Terminal server reply (RoomNotFound / Removed by host / RoomFull /
							// ManifestMismatch / Auth / ProtocolError): never keep auto-rejoining.
							g_roomRejoin.Clear();
						}
						if (decoded.status == smash4_online::MatchmakingError::kOk &&
						    decoded.current_players > 0u &&
						    g_hasRoomRosterSnapshot &&
						    !decoded.room_code.empty() &&
						    ToUpperAscii(decoded.room_code) == g_lastRoomRosterCode)
						{
							g_roomReplyCountNewerThanRoster = true;
						}
						if (decoded.status == smash4_online::MatchmakingError::kOk &&
						    !isDirectReply &&
						    g_room.inRoom && !g_room.isHost && g_mmClient.room_max_players() >= 2u)
						{
							const uint8_t mmMaxP = std::clamp<uint8_t>(
								g_mmClient.room_max_players(), 2u, static_cast<uint8_t>(wiiunet::kMaxPlayers));
							bool slotOpenChanged = (g_room.maxPlayers != mmMaxP);
							const size_t needSlots = std::max<size_t>({ 4u, g_room.slots.size(), static_cast<size_t>(mmMaxP) });
							if (g_room.slots.size() < needSlots)
							{
								const size_t oldSz = g_room.slots.size();
								g_room.slots.resize(needSlots);
								for (size_t si = oldSz; si < needSlots; ++si)
									g_room.slots[si].team = static_cast<uint8_t>(si & 1u);
								slotOpenChanged = true;
							}
							g_room.maxPlayers = mmMaxP;
							for (size_t si = 0u; si < g_room.slots.size(); ++si)
							{
								const bool wantOpen = (si < static_cast<size_t>(mmMaxP)) || g_room.slots[si].occupied;
								if (g_room.slots[si].open != wantOpen)
								{
									g_room.slots[si].open = wantOpen;
									slotOpenChanged = true;
								}
							}
							if (slotOpenChanged && g_initialized)
								WriteGameStatusLocked(true);
						}
						if (decoded.detail != "room sync")
						{
							EmitLog("SM4M RoomReply(status=" + std::string(smash4_online::matchmaking_error_name(decoded.status)) +
								", code=" + decoded.room_code + ", players=" + std::to_string(decoded.current_players) +
								"/" + std::to_string(decoded.max_players) +
								(decoded.detail.empty() ? std::string{} : (", detail=" + decoded.detail)) + ")");
						}
					}
					else if (decoded.type == smash4_online::MmMsgType::kMatchFound)
					{
						g_searchAckWatchdog.OnAckReceived();
						g_pairedRequeueActive = false;
						g_pairedOpponentTag.clear();
						g_room.launcherDirectPaired = false;
						g_room.launcherDirectOpponentTag.clear();
						ClearPlayInSwitchLocked();
						if (g_roomRejoin.IsArmed())
							g_roomRejoin.OnMatchEntered();
						EmitLog("SM4M MatchFound(matchId=" + std::to_string(decoded.match.match_id) +
							", slot=" + std::to_string(decoded.match.local_slot) +
							"/" + std::to_string(decoded.match.num_players) + ")");
					}
					else if (decoded.type == smash4_online::MmMsgType::kPlayIn)
					{
						g_searchAckWatchdog.OnAckReceived();
						(void)g_searchGames.reload_if_due(MonotonicNowMs());
						++g_playInSwitchSeq;
						const std::string swId =
							"sw-" + std::to_string(UnixNowMs()) + "-" + std::to_string(g_playInSwitchSeq);
						const auto swReq = g_searchGames.build_play_in_switch_request(
							g_mmClient.play_in_target(), swId, FormatUtcIso8601Now());
						g_activePlayInSwitch = swReq;
						g_searchGames.set_play_in_switch(swReq);
						WriteGameStatusLocked(true);
						EmitLog("[ForGlory:MM] SM4M PlayIn -> switching to " +
							(swReq.profile_name.empty() ? swReq.target_manifest_hex.substr(0, 12) : swReq.profile_name) +
							" (mode=" + swReq.mode_name +
							(swReq.opponent_tag.empty() ? std::string{} : (", opp=" + swReq.opponent_tag)) +
							", hold=" + std::to_string(swReq.hold_secs) + "s)");
					}
					else if (decoded.type == smash4_online::MmMsgType::kError)
					{
						g_searchAckWatchdog.OnAckReceived();
						g_roomRejoin.Clear();
						g_lastSearchError = g_mmClient.last_error_notice();
						if (decoded.status == smash4_online::MatchmakingError::kProtocolError)
						{
							noteUpdateOrMaintenanceIfMatched(decoded.detail);
							if (g_mmRequiredUpdateVersion.empty() && !g_mmMaintenanceActive)
								noteUpdateOrMaintenanceIfMatched(g_lastSearchError);
						}
						EmitLog("SM4M Error: " + g_lastSearchError);
					}
				}
			}

			// 1b. Search ack-watchdog: retransmit unacked QueueJoin every 1s while queue_ticket == 0,
			//     rebind a fresh ephemeral UDP socket on the 3rd retry (~3s), and cleanly abort at 10s.
			const SearchAckAction ackAction = g_searchAckWatchdog.Tick(MonotonicNowMs());
			if (ackAction == SearchAckAction::Resend || ackAction == SearchAckAction::RebindAndResend)
			{
				const bool doRebind = (ackAction == SearchAckAction::RebindAndResend);
				if (doRebind)
				{
					g_mmSock.Close();
					(void)g_mmSock.EnsureOpen();
					++g_searchAckRebindCount;
				}
				g_mmClient.reset();
				ConfigureMmClientLocked();
				std::string reErr;
				bool reOk = false;
				if (g_searchMode == BrawlOnlineCore::SearchMode::Direct && !g_activeDirectCode.empty())
				{
					if (g_activeSearchIsDirectRoomJoin)
					{
						g_directAutoCreatePending = true;
						reOk = g_mmClient.join_room(g_activeDirectCode, &reErr);
					}
					else
					{
						const bool isDirect2v2 = g_directTeams || (g_directMaxPlayers >= 4u);
						smash4_online::MatchmakingClientConfig dcfg = g_mmClient.config();
						dcfg.region = g_activeDirectCode;
						if (!g_userIdentity.connect_code.empty())
							dcfg.player_tag = g_userIdentity.connect_code;
						dcfg.teams_enabled = isDirect2v2;
						dcfg.preferred_team_id = isDirect2v2 ? g_directTeamId : smash4_online::kMatchNoTeam;
						g_mmClient.configure(dcfg);
						reOk = g_mmClient.join_queue(smash4_online::MatchQueueMode::kDirect, g_activeSearchMaxPlayers, &reErr);
					}
				}
				else
				{
					const bool isTeamQueue =
						(g_activeSearchQueueMode == smash4_online::MatchQueueMode::kForGloryTeam ||
						 g_activeSearchQueueMode == smash4_online::MatchQueueMode::kForFunTeam);
					(void)g_searchGames.reload_if_due(MonotonicNowMs());
					smash4_online::MatchmakingClientConfig qcfg = g_mmClient.config();
					qcfg.teams_enabled = isTeamQueue;
					qcfg.preferred_team_id = smash4_online::kMatchNoTeam;
					qcfg.paired_requeue = g_pairedRequeueActive;
					qcfg.alt_manifests = g_searchGames.alt_manifests_for_ticket(
						g_activeManifestSha256, g_activeSearchQueueMode, g_pairedRequeueActive);
					g_mmClient.configure(qcfg);
					reOk = g_mmClient.join_queue(g_activeSearchQueueMode, g_activeSearchMaxPlayers, &reErr);
				}
				EmitLog("SM4M QueueJoin unacked retry #" + std::to_string(g_searchAckWatchdog.retryCount) +
					(doRebind ? (" -> rebound fresh UDP socket (port=" + std::to_string(g_mmSock.LocalPort()) + ") & resent") : " -> resent") +
					" (ok=" + std::string(reOk ? "1" : "0") + ")");
			}
			else if (ackAction == SearchAckAction::AbortTimeout)
			{
				g_mmClient.reset();
				g_directAutoCreatePending = false;
				g_activeDirectCode.clear();
				g_ipcAutoStartRoomHost = false;
				g_roomMatchStartRequested = false;
				g_searchAckTimedOut = true;
				g_lastSearchError = "Could not reach matchmaking server - try again";
				EmitLog("SM4M QueueJoin timed out after " + std::to_string(g_searchAckWatchdog.abortAfterMs) +
					"ms (0 QueueAck) -> aborting search cleanly");
			}

			// 2. Tick MatchmakingClient heartbeats
			g_mmClient.tick();

			// 3. Flush outbound SM4M datagrams over UDP (opt into 0x26 RoomRoster on RoomCreate/RoomJoin).
			// While an active match owns the handed-over UDP port (g_mmSock closed by TakeCompletedMatch),
			// send room keepalives via ephemeral UDP so g_mmSock stays closed throughout Stage Strike & Gameplay.
			auto out = g_mmClient.poll_outbound_datagrams();
			const bool useEphemeralForActiveMatch =
				ShouldUseEphemeralMmSendForActiveMatch(
					g_mmSock.IsOpen(),
					g_handoverConsumed,
					g_mmClient.state() == smash4_online::MatchmakingState::kMatchFound);
			for (auto& dgram : out)
			{
				(void)StampRoomRosterFlagOnOutboundSm4m(dgram);
				if (useEphemeralForActiveMatch)
					(void)g_mmSock.SendFireAndForgetToConfiguredPeer(dgram.data(), dgram.size());
				else
					(void)g_mmSock.SendDatagram(dgram.data(), dgram.size());
			}

			// 3b. Periodic 10s SM4M 0x24 PresenceHeartbeat while authenticated & online
			TickPresenceHeartbeatLocked(false);

			// 4. Sync room snapshot from MatchmakingClient state (skip mutating g_room during Direct 1v1 search)
			const auto mmSt = g_mmClient.state();
			if (mmSt == smash4_online::MatchmakingState::kInRoom)
			{
				const bool isDirectRoom = (g_searchMode == BrawlOnlineCore::SearchMode::Direct && !g_activeDirectCode.empty());
				const uint8_t rawCurP = g_mmClient.room_current_players();
				const bool roomConfirmed = (rawCurP > 0u);
				const uint8_t maxP = std::clamp<uint8_t>(g_mmClient.room_max_players(), 2u, static_cast<uint8_t>(wiiunet::kMaxPlayers));
				const uint8_t curP = roomConfirmed ? std::clamp<uint8_t>(rawCurP, 1u, maxP) : 0u;
				const bool hasAuthoritativeRosterEarly =
					g_hasRoomRosterSnapshot &&
					!g_room.code.empty() &&
					g_lastRoomRosterCode == ToUpperAscii(g_room.code);
				const bool isRoomHost = hasAuthoritativeRosterEarly
					? g_room.isHost
					: (g_room.hostSlot > 0
						? g_room.isHost
						: (roomConfirmed ? (g_mmClient.room_local_slot() == 0u) : g_room.isHost));
				if (roomConfirmed && g_roomLobbySync.ipv6RefreshQueued && !g_relayOnly && !g_handoverConsumed && g_mmSock.IsOpen())
				{
					g_roomLobbySync.ipv6RefreshQueued = false;
					(void)SendIdempotentRoomIpv6RefreshLocked();
				}
				if (!isDirectRoom && !roomConfirmed)
				{
					// Gate kInRoom slot sync strictly on a confirmed RoomReply (room_current_players() > 0u).
					// While unconfirmed, preserve joining = !isHost and NEVER overwrite localSlot, isHost, or slots[0].
					g_room.joining = !g_room.isHost || g_roomRejoin.rejoining;
					const uint64_t nowMs = MonotonicNowMs();
					if (!g_roomRejoin.rejoining &&
					    g_roomLobbySync.pendingOp == RoomLobbySyncState::PendingOp::Join &&
					    g_roomRejoin.IsArmedFor(g_room.code) &&
					    g_roomLobbySync.unconfirmedSinceMs > 0u &&
					    nowMs >= g_roomLobbySync.unconfirmedSinceMs &&
					    (nowMs - g_roomLobbySync.unconfirmedSinceMs) >= g_roomRejoin.pendingJoinTimeoutMs)
					{
						if (g_roomRejoin.BeginRejoin(nowMs))
						{
							ClearLocalRoomReadyLocked();
							g_room.joining = true;
							g_room.error = false;
							g_room.statusText = "Reconnecting to room " + g_roomRejoin.rejoinRoomCode + "...";
							EmitLog("SM4M room join unconfirmed for " + g_roomRejoin.rejoinRoomCode +
								" -> switching to exponential backoff auto-rejoin");
						}
					}
					// Retransmit unconfirmed initial RoomCreate / RoomJoin every 1000ms while not in
					// exponential-backoff auto-rejoin so a single dropped UDP datagram cannot strand a player.
					if (!g_roomRejoin.rejoining && g_room.inRoom && !g_room.code.empty() && g_mmSock.IsOpen())
					{
						if (g_roomLobbySync.unconfirmedTxMs == 0u)
						{
							g_roomLobbySync.unconfirmedTxMs = nowMs;
						}
						else if ((nowMs - g_roomLobbySync.unconfirmedTxMs) >= 1000u)
						{
							g_roomLobbySync.unconfirmedTxMs = nowMs;
							ConfigureMmClientLocked();
							std::string retryErr;
							const auto effectiveRetryOp =
								RoomLobbySyncState::ResolveRetryOp(g_roomLobbySync.pendingOp, g_room.isHost);
							if (g_roomLobbySync.pendingOp == RoomLobbySyncState::PendingOp::None)
							{
								g_roomLobbySync.pendingOp = effectiveRetryOp;
								EmitLog("[ForGlory] Unconfirmed room retry had PendingOp::None - resolved from isHost=" +
									std::to_string(g_room.isHost ? 1 : 0));
							}
							bool retryOk = false;
							switch (effectiveRetryOp)
							{
							case RoomLobbySyncState::PendingOp::Create:
								retryOk = g_mmClient.create_room(
									g_room.code,
									std::clamp<uint8_t>(g_room.maxPlayers, 2u, static_cast<uint8_t>(wiiunet::kMaxPlayers)),
									!g_room.isPublic,
									&retryErr);
								break;
							case RoomLobbySyncState::PendingOp::Join:
								retryOk = g_mmClient.join_room(g_room.code, &retryErr);
								break;
							case RoomLobbySyncState::PendingOp::None:
							default:
								retryOk = false;
								break;
							}
							if (retryOk)
							{
								auto retryOut = g_mmClient.poll_outbound_datagrams();
								for (auto& dgram : retryOut)
								{
									(void)StampRoomRosterFlagOnOutboundSm4m(dgram);
									(void)g_mmSock.SendDatagram(dgram.data(), dgram.size());
								}
							}
						}
					}
				}
				else if (!isDirectRoom)
				{
					g_roomLobbySync.OnConfirmed();
					if (!g_mmClient.room_code().empty())
						g_room.code = g_mmClient.room_code();
					if (g_roomRotation.hasPendingConfig && g_room.isHost)
					{
						SendRoomRotationConfigLocked(
							/*applyConfig=*/true,
							g_roomRotation.pendingPolicy,
							g_roomRotation.pendingActiveSeatCap,
							g_roomRotation.pendingMaxWinStreak);
					}
					else if (!g_roomRotation.capProbeSent)
					{
						SendRoomRotationConfigLocked(/*applyConfig=*/false, 0u, 0u, 0u);
					}
					if (g_roomRotation.hasPendingOutcome)
					{
						constexpr uint8_t kMaxOutcomePrimaryRetries = 5u;
						constexpr uint64_t kOutcomeRetryIntervalMs = 500u;
						const uint64_t nowOutcomeMs = MonotonicNowMs();
						if (g_room.rotationPolicy == 0u || g_roomRotation.outcomeRetryCount >= kMaxOutcomePrimaryRetries)
						{
							g_roomRotation.hasPendingOutcome = false;
						}
						else if (g_roomRotation.lastOutcomeRetryMs == 0u ||
						         (nowOutcomeMs - g_roomRotation.lastOutcomeRetryMs) >= kOutcomeRetryIntervalMs)
						{
							if (SendPendingRoomMatchOutcomeLocked(/*allowFireAndForget=*/false))
							{
								++g_roomRotation.outcomeRetryCount;
								g_roomRotation.lastOutcomeRetryMs = nowOutcomeMs;
							}
						}
					}
					const bool hasAuthoritativeRoster =
						g_hasRoomRosterSnapshot &&
						!g_room.code.empty() &&
						g_lastRoomRosterCode == ToUpperAscii(g_room.code);
					if (hasAuthoritativeRoster)
					{
						g_room.inRoom = true;
						g_room.joining = false;
						g_room.error = false;
						const int newLocalSlot = ForGloryOnline::Hygiene::ResolveAuthoritativeRoomLocalSlot(
							true,
							g_roomRosterMatchedLocalSlot,
							static_cast<int>(g_mmClient.room_local_slot()),
							static_cast<int>(wiiunet::kMaxPlayers));
						if (newLocalSlot >= 0 && newLocalSlot < static_cast<int>(wiiunet::kMaxPlayers))
						{
							g_room.localSlot = newLocalSlot;
							if (g_roomRosterMatchedLocalSlot == newLocalSlot)
								(void)g_mmClient.sync_room_local_slot_from_roster(static_cast<uint8_t>(newLocalSlot));
						}
						g_room.isHost = (g_room.localSlot >= 0 && g_room.localSlot == g_room.hostSlot);
						const size_t slotCount = std::max<size_t>({ 4u, g_room.slots.size(), static_cast<size_t>(maxP) });
						if (g_room.slots.size() < slotCount)
						{
							const size_t oldSz = g_room.slots.size();
							g_room.slots.resize(slotCount);
							for (size_t i = oldSz; i < slotCount; ++i)
								g_room.slots[i].team = static_cast<uint8_t>(i & 1u);
						}
						const std::string localTag = g_userIdentity.effective_player_tag();
						const std::string localCode = g_userIdentity.connect_code;
						const uint8_t prevGuestMaxP = g_room.maxPlayers;
						bool guestSlotsChanged = (!g_room.isHost && prevGuestMaxP != maxP);
						uint8_t occupiedCnt = 0u;
						for (size_t i = 0u; i < g_room.slots.size(); ++i)
						{
							if (!g_room.isHost)
							{
								const bool wantOpen = (i < static_cast<size_t>(maxP)) || g_room.slots[i].occupied;
								if (g_room.slots[i].open != wantOpen)
								{
									g_room.slots[i].open = wantOpen;
									guestSlotsChanged = true;
								}
							}
							if (g_room.slots[i].occupied)
							{
								if (static_cast<int>(i) == g_room.localSlot)
								{
									if (g_room.slots[i].name.empty())
										g_room.slots[i].name = !localTag.empty() ? localTag : ("Player " + std::to_string(i + 1u));
									if (g_room.slots[i].code.empty())
										g_room.slots[i].code = localCode;
								}
								else if (g_room.localSlot >= 0 && !localTag.empty() && g_room.slots[i].name == localTag &&
								         (localCode.empty() || g_room.slots[i].code == localCode))
								{
									g_room.slots[i].name = "Player " + std::to_string(i + 1u);
									g_room.slots[i].code.clear();
								}
								++occupiedCnt;
							}
						}
						const uint64_t nowMs = MonotonicNowMs();
						bool hostCapPending = false;
						ReconcileHostRoomCapacityLocked(
							maxP, std::max<uint8_t>(curP, occupiedCnt), /*hasConfirmedMmMax=*/true,
							/*countRetryAttempt=*/receivedRoomReplyThisPoll, hostCapPending);
						uint8_t effectiveCount = occupiedCnt;
						const bool replyCountMismatch = (curP != occupiedCnt && g_roomReplyCountNewerThanRoster);
						if (ShouldRequestRoomRosterCatchup(g_room.inRoom, g_room.localSlot, true, replyCountMismatch || hostCapPending, nowMs, g_lastRoomRosterCatchupReqMs))
						{
							if (hostCapPending && !receivedRoomReplyThisPoll)
							{
								if (g_hostDesiredRoomMaxRetries >= kHostRoomCapMaxRetries)
								{
									g_hostDesiredRoomMaxPlayers = 0u;
									g_hostDesiredRoomMaxRetries = 0u;
									g_room.maxPlayers = maxP;
									SyncHostContiguousOpenSlotsLocked(maxP);
									hostCapPending = false;
								}
								else
								{
									++g_hostDesiredRoomMaxRetries;
								}
							}
							if (replyCountMismatch || hostCapPending)
							{
								g_lastRoomRosterCatchupReqMs = nowMs;
								SendRoomMemberStateLocked(/*wantsRoster=*/true, /*force=*/true);
							}
						}
						if (replyCountMismatch)
						{
							if (curP < occupiedCnt)
							{
								effectiveCount = curP;
								if (g_lastRoomPlayerCount != curP)
								{
									g_lastRoomPlayerCount = curP;
									if (g_initialized)
										WriteGameStatusLocked(true);
								}
							}
						}
						g_room.statusText = "Room " + g_room.code + " (" + std::to_string(effectiveCount) + "/" + std::to_string(g_room.maxPlayers) + ")";
						if (guestSlotsChanged && g_initialized)
							WriteGameStatusLocked(true);
						if (!g_lastSentRoomMemberStateValid && g_room.localSlot >= 0)
						{
							SendRoomMemberStateLocked(/*wantsRoster=*/true, /*force=*/true);
						}
						else if (g_room.localSlot >= 0 && g_room.localSlot < static_cast<int>(g_room.slots.size()) &&
						         !g_room.joining && !g_handoverConsumed)
						{
							const auto& localSl = g_room.slots[static_cast<size_t>(g_room.localSlot)];
							if (localSl.occupied && !localSl.inGame && !localSl.sittingOut && !localSl.watching &&
							    g_roomLobbySync.localIntendedReady != g_roomLobbySync.serverConfirmedReady &&
							    (g_roomLobbySync.readyReconcileTxMs == 0u ||
							     (nowMs - g_roomLobbySync.readyReconcileTxMs) >= 1000u))
							{
								g_roomLobbySync.readyReconcileTxMs = nowMs;
								SendRoomMemberStateLocked(/*wantsRoster=*/true, /*force=*/true);
							}
						}
					}
					else
					{
					const std::string prevCode = g_room.code;
					const int prevLocalSlot = g_room.localSlot;
					const uint8_t prevCurP = g_lastRoomPlayerCount;
					std::vector<std::pair<std::string, std::string>> prevSlotIds;
					prevSlotIds.reserve(g_room.slots.size());
					for (const auto& sl : g_room.slots)
						prevSlotIds.emplace_back(sl.name, sl.code);

					if (isRoomHost && !g_ipcAutoStartRoomHost &&
					    g_lastRoomPlayerCount > 0u && curP > g_lastRoomPlayerCount)
					{
						// A new Guest just joined: clear any stale Host-ready start flag so the
						// room never launches before the Guest has picked a fighter on Room CSS.
						g_roomMatchStartRequested = false;
						g_roomLobbySync.localIntendedReady = false;
						if (g_room.localSlot >= 0 && g_room.localSlot < static_cast<int>(g_room.slots.size()))
							g_room.slots[static_cast<size_t>(g_room.localSlot)].ready = false;
					}
					g_lastRoomPlayerCount = curP;
					g_room.inRoom = true;
					g_room.joining = false;
					g_room.error = false;
					if (!g_mmClient.room_code().empty())
						g_room.code = g_mmClient.room_code();
					const int newLocalSlot = static_cast<int>(g_mmClient.room_local_slot());
					g_room.localSlot = newLocalSlot;
					if (g_room.hostSlot <= 0)
					{
						g_room.isHost = isRoomHost;
						g_room.hostSlot = 0;
					}
					const size_t slotCount = std::max<size_t>(4u, static_cast<size_t>(maxP));
					if (g_room.slots.size() != slotCount)
					{
						const size_t oldSz = g_room.slots.size();
						g_room.slots.resize(slotCount);
						for (size_t i = oldSz; i < slotCount; ++i)
							g_room.slots[i].team = static_cast<uint8_t>(i & 1u);
					}
					if (prevLocalSlot >= 0 && prevLocalSlot < static_cast<int>(slotCount) && prevLocalSlot != newLocalSlot)
					{
						auto& vacated = g_room.slots[static_cast<size_t>(prevLocalSlot)];
						vacated.ready = false;
						vacated.name.clear();
						vacated.code.clear();
						vacated.fighterId = 0xFFu;
						vacated.costumeId = 0u;
						vacated.sittingOut = false;
						vacated.watching = false;
						vacated.inGame = false;
					}
					const std::string localTag = g_userIdentity.effective_player_tag();
					const std::string localCode = g_userIdentity.connect_code;
					for (size_t i = 0u; i < slotCount; ++i)
					{
						if (!isRoomHost)
							g_room.slots[i].open = (i < static_cast<size_t>(maxP));
						else if (i < static_cast<size_t>(curP))
							g_room.slots[i].open = true;
						g_room.slots[i].host = (static_cast<int>(i) == g_room.hostSlot);
						if (static_cast<int>(i) == g_room.localSlot)
						{
							g_room.slots[i].occupied = true;
							g_room.slots[i].name = localTag;
							g_room.slots[i].code = localCode;
							if (newLocalSlot >= 4)
							{
								g_room.slots[i].sittingOut = true;
								g_room.slots[i].ready = false;
							}
						}
						else if (i < static_cast<size_t>(curP))
						{
							g_room.slots[i].occupied = true;
							// Defensive anti-self-clone guard: a remote slot never retains local name+code.
							if (!localTag.empty() && g_room.slots[i].name == localTag &&
							    (localCode.empty() || g_room.slots[i].code == localCode))
							{
								g_room.slots[i].name.clear();
								g_room.slots[i].code.clear();
								g_room.slots[i].ready = false;
								g_room.slots[i].fighterId = 0xFFu;
								g_room.slots[i].costumeId = 0u;
							}
							if (g_room.slots[i].name.empty())
								g_room.slots[i].name = "Player " + std::to_string(i + 1u);
						}
						else
						{
							g_room.slots[i].occupied = false;
							g_room.slots[i].ready = false;
							g_room.slots[i].name.clear();
							g_room.slots[i].code.clear();
							g_room.slots[i].fighterId = 0xFFu;
							g_room.slots[i].costumeId = 0u;
							g_room.slots[i].sittingOut = false;
							g_room.slots[i].watching = false;
							g_room.slots[i].inGame = false;
							g_room.slots[i].wins = 0u;
						}
					}
					bool chatRosterChanged =
						(g_room.code != prevCode) ||
						(g_room.localSlot != prevLocalSlot) ||
						(curP != prevCurP) ||
						(g_room.slots.size() != prevSlotIds.size());
					if (!chatRosterChanged)
					{
						for (size_t i = 0u; i < g_room.slots.size(); ++i)
						{
							if (g_room.slots[i].name != prevSlotIds[i].first ||
							    g_room.slots[i].code != prevSlotIds[i].second)
							{
								chatRosterChanged = true;
								break;
							}
						}
					}
					if (chatRosterChanged)
						++g_chatSerial;
					const uint64_t nowMs = MonotonicNowMs();
					bool hostCapPending = false;
					ReconcileHostRoomCapacityLocked(
						maxP, curP, /*hasConfirmedMmMax=*/true, /*countRetryAttempt=*/receivedRoomReplyThisPoll, hostCapPending);
					const bool hostSawNewGuest = (isRoomHost && prevCurP > 0u && curP > prevCurP);
					if (hostSawNewGuest || !g_lastSentRoomMemberStateValid ||
					    ShouldRequestRoomRosterCatchup(g_room.inRoom, g_room.localSlot, false, hostCapPending, nowMs, g_lastRoomRosterCatchupReqMs))
					{
						if (hostCapPending && !receivedRoomReplyThisPoll)
						{
							if (g_hostDesiredRoomMaxRetries >= kHostRoomCapMaxRetries)
							{
								g_hostDesiredRoomMaxPlayers = 0u;
								g_hostDesiredRoomMaxRetries = 0u;
								g_room.maxPlayers = maxP;
								SyncHostContiguousOpenSlotsLocked(maxP);
								hostCapPending = false;
							}
							else
							{
								++g_hostDesiredRoomMaxRetries;
							}
						}
						if (g_room.localSlot >= 0)
						{
							g_lastRoomRosterCatchupReqMs = nowMs;
							SendRoomMemberStateLocked(/*wantsRoster=*/true, /*force=*/true);
						}
					}
					g_room.statusText = "Room " + g_room.code + " (" + std::to_string(curP) + "/" + std::to_string(g_room.maxPlayers) + ")";
					}

					// Lobby RoomRules (0x28) sync: Host publishes authoritative S4RL rules on join/edits/promotion;
					// Guests subscribe immediately on join/rejoin so ALL custom settings apply on first CSS entry!
					if (g_room.inRoom && !isDirectRoom && !g_handoverConsumed && g_mmSock.IsOpen())
					{
						const uint64_t nowRulesMs = MonotonicNowMs();
						if (g_room.isHost && g_room.localSlot == 0)
						{
							if (g_roomRulesSync.dirty || g_roomRulesSync.localPublishedSeq == 0u)
							{
								PublishHostRoomRulesLocked(/*force=*/false);
							}
							else if (g_roomRulesSync.localPublishedSeq > g_roomRulesSync.ackedServerSeq &&
							         g_roomRulesSync.retries < 4u &&
							         (g_roomRulesSync.lastTxMs == 0u || (nowRulesMs - g_roomRulesSync.lastTxMs) >= 500u))
							{
								++g_roomRulesSync.retries;
								PublishHostRoomRulesLocked(/*force=*/true);
							}
						}
						else if (!g_room.isHost && g_room.localSlot >= 0)
						{
							const bool initialRetryDue =
								!g_roomRulesSync.subscribedOnServer &&
								(g_roomRulesSync.retries == 0u ||
								 (g_roomRulesSync.retries < 4u &&
								  (g_roomRulesSync.lastTxMs == 0u || (nowRulesMs - g_roomRulesSync.lastTxMs) >= 400u)));
							const bool periodicCatchupDue =
								g_roomRulesSync.subscribedOnServer &&
								(g_roomRulesSync.lastTxMs == 0u || (nowRulesMs - g_roomRulesSync.lastTxMs) >= 3000u);
							if (initialRetryDue || periodicCatchupDue)
							{
								SendGuestRoomRulesSubscribeLocked();
							}
						}
					}
				}

				// Drain inbound S4RR / S4RX (kRoomRulesetSync) from Host onto Guest clients so Team Battle & rule edits sync live.
				if (g_room.inRoom && !isDirectRoom && !isRoomHost && !g_stage.active && g_transport.IsConnected())
				{
					std::vector<smash4_online::ReceivedSetupAction> rxActions;
					if (g_transport.DrainSetupActionsLocked(rxActions) > 0u)
					{
						for (const auto& act : rxActions)
						{
							if (act.action_kind != static_cast<uint8_t>(smash4_online::GameSetupActionKind::kRoomRulesetSync))
								continue;
							smash4_online::CustomRoomRuleset s4rr{};
							smash4_online::RoomRulesConfig s4rxCfg{};
							bool decodedS4rx = false;
							if (act.payload.size() > smash4_online::kCustomRoomRulesetWireBytes &&
							    std::memcmp(act.payload.data(), "S4RX", 4u) == 0 &&
							    smash4_online::decode_extended_room_rules_wire(act.payload.data(), act.payload.size(), s4rxCfg))
							{
								decodedS4rx = true;
								s4rr = smash4_online::room_rules_to_s4rr(s4rxCfg, s4rxCfg.teams_enabled ? 4u : 2u);
							}
							else if (!smash4_online::decode_custom_room_ruleset(act.payload.data(), act.payload.size(), s4rr))
							{
								continue;
							}
							g_room.teams = s4rr.teams_enabled;
							g_room.teamsMode = s4rr.teams_enabled
								? BrawlOnlineCore::RoomTeamsMode::Teams
								: BrawlOnlineCore::RoomTeamsMode::Ffa;
							g_room.teamColors = s4rr.teams_enabled;
							g_room.randomTeams = false;
							g_room.rules.valid = true;
							g_room.rules.stocks = std::clamp<uint8_t>(s4rr.stock_count, 1u, 99u);
							g_room.rules.timeMinutes = std::clamp<uint8_t>(s4rr.time_minutes, 1u, 99u);
							g_room.rules.teamAttack = s4rr.team_attack;
							g_room.rules.damageRatio = std::clamp<uint8_t>(s4rr.launch_rate_x10, 5u, 20u);
							ForGloryOnline::ResolveS4rxOrS4rrRoomItemSettings(
								decodedS4rx,
								s4rxCfg.item_frequency,
								s4rxCfg.item_switch_mask,
								s4rr.items_enabled,
								g_room.rules.itemFrequency,
								g_room.rules.itemSwitchMask,
								g_room.rules.itemFrequency,
								g_room.rules.itemSwitchMask);
							g_room.rules.pauseNormal = (s4rr.extra_ruleset_bits & smash4_online::kRulePauseAllowed) != 0u;
							g_room.rules.hazards = (s4rr.extra_ruleset_bits & smash4_online::kRuleHazardsOn) != 0u;
							g_room.rules.stockControl = (s4rr.extra_ruleset_bits & smash4_online::kRuleStockControl) != 0u;
							g_room.rules.showResults = (s4rr.extra_ruleset_bits & smash4_online::kRuleSkipResults) == 0u;
							g_room.rules.sdPenalty2 = (s4rr.extra_ruleset_bits & smash4_online::kRuleSdPenalty2) != 0u;
							g_room.rules.customFighters = s4rr.custom_specials;
							g_room.ruleset.bestOf = (s4rr.best_of == 3u || s4rr.best_of == 5u || s4rr.best_of == 7u)
								? s4rr.best_of
								: 0u;
							g_room.ruleset.alternateStages = (s4rr.extra_ruleset_bits & smash4_online::kRuleAlternateStages) != 0u;
							if (decodedS4rx)
							{
								g_room.rules.style = s4rxCfg.style;
								g_room.rules.scoreDisplay = s4rxCfg.score_display;
								g_room.rules.damageGauge = s4rxCfg.damage_gauge;
								g_room.rules.customFighters = s4rxCfg.custom_specials;
								g_room.rules.showResults = s4rxCfg.casual.show_results;
								g_room.rules.sdPenalty2 = s4rxCfg.casual.sd_penalty_2;
								g_room.rules.suddenDeathMode = s4rxCfg.casual.sudden_death_mode;
								g_room.rules.equipmentMode = s4rxCfg.casual.equipment_mode;
								g_room.rules.allowEquipStats = s4rxCfg.casual.allow_equip_stats;
								g_room.rules.equipStatCap = s4rxCfg.casual.equip_stat_cap;
								g_room.rules.globalEquipAttack = s4rxCfg.casual.global_equipment.attack;
								g_room.rules.globalEquipDefense = s4rxCfg.casual.global_equipment.defense;
								g_room.rules.globalEquipSpeed = s4rxCfg.casual.global_equipment.speed;
								g_room.rules.globalEquipBonuses = s4rxCfg.casual.global_equipment.bonus_ids;
								g_room.rules.specialSmashEnabled = s4rxCfg.casual.special_smash.enabled;
								g_room.rules.specialVital = s4rxCfg.casual.special_smash.vital;
								g_room.rules.specialSize = s4rxCfg.casual.special_smash.size;
								g_room.rules.specialHead = s4rxCfg.casual.special_smash.head;
								g_room.rules.specialBody = s4rxCfg.casual.special_smash.body;
								g_room.rules.specialStatus = s4rxCfg.casual.special_smash.status;
								g_room.rules.specialWeight = s4rxCfg.casual.special_smash.weight;
								g_room.rules.specialSpeed = s4rxCfg.casual.special_smash.speed;
								g_room.rules.specialCamera = s4rxCfg.casual.special_smash.camera;
								g_room.rules.specialStaminaHp = s4rxCfg.casual.special_smash.stamina_hp;
								g_room.ruleset.bans = s4rxCfg.bans;
								g_room.ruleset.dsr = s4rxCfg.dsr;
								if (!s4rxCfg.starters.empty())
									g_room.ruleset.starters = s4rxCfg.starters;
								g_room.ruleset.counterpicks = s4rxCfg.counterpicks;
								g_room.ruleset.strikes = s4rxCfg.strikes;
								if (s4rxCfg.has_explicit_stage_extras)
								{
									g_room.ruleset.omegaStages.assign(s4rxCfg.omega_stages.begin(), s4rxCfg.omega_stages.end());
									g_room.ruleset.linkedStages = s4rxCfg.linked_stages;
									g_room.ruleset.hasExplicitStageExtras = true;
								}
							}
						}
					}
				}

				uint8_t requiredPlayers = 2u;
				uint8_t activeOccupied = 0u;
				uint8_t activeReady = 0u;
				for (const auto& sl : g_room.slots)
				{
					if (sl.occupied && !sl.sittingOut && !sl.watching)
					{
						++activeOccupied;
						if (sl.ready)
							++activeReady;
					}
				}
				const bool allActiveReady = (activeOccupied >= 2u && activeReady == activeOccupied);
				if (!isDirectRoom)
				{
					uint8_t openSlots = 0u;
					for (const auto& sl : g_room.slots)
					{
						if (sl.open)
							++openSlots;
					}
					if (g_ipcAutoStartRoomHost)
						requiredPlayers = std::clamp<uint8_t>(g_ipcExpectedMinPlayers, 2u, maxP);
					else if (g_room.teams && !g_roomMatchStartRequested && openSlots >= 4u && maxP >= 4u)
						requiredPlayers = std::clamp<uint8_t>(std::min<uint8_t>(openSlots, maxP), 4u, static_cast<uint8_t>(wiiunet::kMaxPlayers));
				}
				const uint64_t nowForFallback = MonotonicNowMs();
				// New mm servers auto-start on RoomMemberState when all active players are ready
				// (even when Host sits out!). Keep RoomStart as a delayed fallback for legacy servers
				// or immediate trigger for IPC/Direct automation.
				const bool allowHostFallbackStart =
					g_roomMatchStartRequested &&
					(!g_hasRoomRosterSnapshot ||
					 (allActiveReady && g_roomMatchStartRequestedAtMs != 0u &&
					  (nowForFallback - g_roomMatchStartRequestedAtMs) >= 250u));
				if ((allowHostFallbackStart || g_ipcAutoStartRoomHost || isDirectRoom) && isRoomHost && curP >= requiredPlayers)
				{
					const uint64_t now = nowForFallback;
					if (g_lastRoomStartTryMs == 0u || (now - g_lastRoomStartTryMs) >= 500u)
					{
						g_lastRoomStartTryMs = now;
						uint16_t rflags = smash4_online::kRoomRulesetExplicitFlags;
						if (!isDirectRoom)
						{
							if (g_room.rules.itemFrequency > 0u)
								rflags |= smash4_online::kRoomRulesetItemsOn;
							if (g_room.teams)
								rflags |= smash4_online::kRoomRulesetTeams;
							if (g_room.rules.hazards)
								rflags |= smash4_online::kRoomRulesetHazardsOn;
						}
						std::string startErr;
						if (g_mmClient.start_room_match(0u, rflags, 0u, nullptr, &startErr))
						{
							auto startOut = g_mmClient.poll_outbound_datagrams();
							for (const auto& d : startOut)
								(void)g_mmSock.SendDatagram(d.data(), d.size());
						}
					}
				}
				// Lobby heartbeat liveness watchdog: probe quiet connections via authenticated
				// RoomMemberState(wantsRoster=true) and arm 1s..32s auto-rejoin on mm timeout.
				if (!isDirectRoom && roomConfirmed && g_room.inRoom && !g_room.joining &&
				    !g_handoverConsumed && g_mmSock.IsOpen())
				{
					const uint64_t livenessNowMs = MonotonicNowMs();
					if (g_roomRejoin.lastServerRxMs == 0u && !g_room.code.empty())
						g_roomRejoin.OnConfirmedRoomActivity(g_room.code, livenessNowMs);
					const auto liveAct = g_roomRejoin.TickLobbyLiveness(livenessNowMs);
					if (liveAct == RoomRejoinState::LivenessAction::SendProbe)
					{
						if (g_room.localSlot >= 0)
							SendRoomMemberStateLocked(/*wantsRoster=*/true, /*force=*/true);
					}
					else if (liveAct == RoomRejoinState::LivenessAction::BeginRejoin)
					{
						g_roomLobbySync.Reset();
						ClearLocalRoomReadyLocked();
						g_room.joining = true;
						g_room.error = false;
						g_room.statusText = "Reconnecting to room " + g_roomRejoin.rejoinRoomCode + "...";
						EmitLog("SM4M room heartbeat timed out for " + g_roomRejoin.rejoinRoomCode +
							" -> starting auto-rejoin (60s grace)");
					}
				}
			}
			else if (mmSt == smash4_online::MatchmakingState::kMatchFound && g_mmClient.has_match_assignment())
			{
				g_roomMatchStartRequested = false;
				g_roomLobbySync.Reset();
				g_ipcAutoStartRoomHost = false;
				g_directAutoCreatePending = false;
				if (!g_hasStoredAssignment || g_storedAssignment.match_id != g_mmClient.match_assignment().match_id)
				{
					g_storedAssignment = g_mmClient.match_assignment();
					g_hasStoredAssignment = true;
					g_handoverConsumed = false;
					if (g_room.inRoom || g_room.joining)
					{
						const uint64_t mSeed = g_storedAssignment.effective_session_seed();
						if (mSeed != 0ull)
						{
							if (g_roomRotation.lastMatchSessionSeed != mSeed)
							{
								g_roomRotation.hasPendingOutcome = false;
								g_roomRotation.outcomeRetryCount = 0u;
								g_roomRotation.lastOutcomeRetryMs = 0u;
							}
							g_roomRotation.lastMatchSessionSeed = mSeed;
						}
					}
					if (g_storedAssignment.official_ruleset_rev != 0u)
						MaybeRefreshOfficialRulesetsForRevLocked(g_storedAssignment.official_ruleset_rev);
					smash4_online::MatchHandoverBuildOptions opts{};
					opts.force_relay_only = g_relayOnly;
					opts.gameplay_only = true;
					g_hasStoredHandoverPlan = smash4_online::build_match_handover_plan(
						g_storedAssignment, opts, g_storedHandoverPlan, nullptr);

					// Hydrate room identity and slot occupancy on ALL peers (both FFA and Teams)
					// directly from SM4M MatchFound ONLY when localSlot has not yet been populated
					// by RoomReply/RoomRoster (g_room.localSlot < 0). Already-hydrated rooms
					// (e.g. 3P/4P rooms with sitting-out players whose match assignment slots are
					// compacted) MUST preserve their authoritative room slots and host flag (#278/#296).
					if (g_room.inRoom || g_room.joining)
					{
						g_room.inRoom = true;
						g_room.joining = false;
						g_room.error = false;
						if (g_room.localSlot < 0)
						{
							const uint8_t clampedPlayers = std::clamp<uint8_t>(
								g_storedAssignment.num_players, 2u, static_cast<uint8_t>(wiiunet::kMaxPlayers));
							if (g_room.maxPlayers < clampedPlayers)
								g_room.maxPlayers = clampedPlayers;
							const size_t minSlots = std::max<size_t>(4u, static_cast<size_t>(clampedPlayers));
							if (g_room.slots.size() < minSlots)
								g_room.slots.resize(minSlots);
							if (g_storedAssignment.local_slot < g_room.slots.size())
							{
								g_room.localSlot = static_cast<int>(g_storedAssignment.local_slot);
								g_room.hostSlot = 0;
								g_room.isHost = (g_room.localSlot == g_room.hostSlot);
								auto& ls = g_room.slots[g_storedAssignment.local_slot];
								ls.open = true;
								ls.occupied = true;
								ls.host = (g_storedAssignment.local_slot == 0u);
							}
							for (const auto& peer : g_storedAssignment.peers)
							{
								if (peer.slot < g_room.slots.size())
								{
									auto& ps = g_room.slots[peer.slot];
									ps.open = true;
									ps.occupied = true;
									ps.host = (peer.slot == 0u);
								}
							}
						}
					}

					// Synchronize team battle & per-slot team assignments on ALL peers (host + guests)
					// directly from SM4M MatchFound so S4SK setup keys match identically across all 2..8 clients.
					if (g_storedAssignment.teams_enabled)
					{
						g_room.teams = true;
						if (g_room.teamsMode == BrawlOnlineCore::RoomTeamsMode::Ffa)
							g_room.teamsMode = BrawlOnlineCore::RoomTeamsMode::Teams;
						g_room.teamColors = (g_room.teamsMode == BrawlOnlineCore::RoomTeamsMode::Teams ||
						                     g_room.teamsMode == BrawlOnlineCore::RoomTeamsMode::RandomTeams);
						const size_t teamSlotCount = std::max<size_t>(
							4u,
							static_cast<size_t>(std::clamp<uint8_t>(
								g_storedAssignment.num_players, 2u, static_cast<uint8_t>(wiiunet::kMaxPlayers))));
						if (g_room.slots.size() < teamSlotCount)
							g_room.slots.resize(teamSlotCount);
						if (g_storedAssignment.local_slot < g_room.slots.size())
						{
							g_room.slots[g_storedAssignment.local_slot].team =
								(g_storedAssignment.local_team_id < 4u)
									? g_storedAssignment.local_team_id
									: static_cast<uint8_t>(g_storedAssignment.local_slot & 1u);
						}
						for (const auto& peer : g_storedAssignment.peers)
						{
							if (peer.slot < g_room.slots.size())
							{
								g_room.slots[peer.slot].team =
									(peer.team_id < 4u)
										? peer.team_id
										: static_cast<uint8_t>(peer.slot & 1u);
							}
						}
					}
				}
			}
			else if (mmSt == smash4_online::MatchmakingState::kFailed)
			{
				g_lastSearchError = g_mmClient.last_error_notice();
				g_roomLobbySync.Reset();
				ClearLocalRoomReadyLocked();
				g_ipcAutoStartRoomHost = false;
				g_roomRejoin.Clear();
				if (g_room.inRoom || g_room.joining)
				{
					g_room.joining = false;
					g_room.inRoom = false;
					g_room.error = true;
					g_room.code.clear();
					g_room.statusText = g_lastSearchError;
				}
			}

			// 4b. Drive BrawlOnline-parity room auto-rejoin (1s..32s exponential backoff capped
			// within the 60s server away grace window) after mm restart or transient connection drop.
			if (g_roomRejoin.rejoining && !g_handoverConsumed)
			{
				const uint64_t rejoinNowMs = MonotonicNowMs();
				const auto rAct = g_roomRejoin.TickRejoinAttempt(rejoinNowMs);
				if (rAct == RoomRejoinState::RejoinAction::Join ||
				    rAct == RoomRejoinState::RejoinAction::RebindAndJoin)
				{
					const bool doRebind = (rAct == RoomRejoinState::RejoinAction::RebindAndJoin);
					if (doRebind)
					{
						NatTraversal::GlobalNatTraversal().UnmapUdpPort();
						g_mmSock.Close();
						(void)g_mmSock.EnsureOpen();
						NatTraversal::GlobalNatTraversal().EnsureProbe6Active(0u, g_mmSock.LocalPort());
					}
					else if (!g_mmSock.IsOpen())
					{
						(void)g_mmSock.EnsureOpen();
					}
					// Reset last seen roster_seq so a restarted server starting from a lower
					// sequence is never dropped as stale by ApplyRoomRosterLocked.
					g_lastRoomRosterSeq = 0u;
					g_lastRoomRosterCode.clear();
					g_hasRoomRosterSnapshot = false;
					g_roomRosterMatchedLocalSlot = -1;
					g_roomOptimisticSlotMutationPending = false;
					ClearLocalRoomReadyLocked();
					const std::string targetCode = g_roomRejoin.rejoinRoomCode;
					g_mmClient.reset();
					ConfigureMmClientLocked();
					std::string rejoinErr;
					if (g_mmClient.join_room(targetCode, &rejoinErr))
					{
						g_room.inRoom = true;
						g_room.joining = true;
						g_room.error = false;
						g_room.code = targetCode;
						g_room.statusText = "Reconnecting to room " + targetCode + "...";
						auto rejoinOut = g_mmClient.poll_outbound_datagrams();
						for (auto& dgram : rejoinOut)
						{
							(void)StampRoomRosterFlagOnOutboundSm4m(dgram);
							(void)g_mmSock.SendDatagram(dgram.data(), dgram.size());
						}
						EmitLog("SM4M auto-rejoin attempt #" + std::to_string(g_roomRejoin.attempts) +
							" for room " + targetCode +
							(doRebind ? (" (rebound UDP port=" + std::to_string(g_mmSock.LocalPort()) + ")") : ""));
					}
				}
				else if (rAct == RoomRejoinState::RejoinAction::GraceExpired)
				{
					g_mmClient.reset();
					g_roomLobbySync.Reset();
					ClearLocalRoomReadyLocked();
					g_ipcAutoStartRoomHost = false;
					g_room.inRoom = false;
					g_room.joining = false;
					g_room.error = true;
					g_room.code.clear();
					g_room.statusText = "Lost connection to room";
					g_lastSearchError = g_room.statusText;
					EmitLog("SM4M room auto-rejoin expired after grace window -> disconnected cleanly");
					WriteGameStatusLocked(true);
				}
			}
		}

		BrawlOnlineCore::MatchHandover BuildBrawlHandoverFromAssignmentLocked(const smash4_online::MatchAssignment& ma)
		{
			BrawlOnlineCore::MatchHandover ho{};
			ho.matchId = !ma.canonical_match_id.empty() ? ma.canonical_match_id : std::to_string(ma.match_id);
			ho.mode = QueueModeToSearchMode(ma.queue_mode);
			ho.region = ma.region;
			ho.officialRulesetRev = ma.official_ruleset_rev;
			ho.localSlot = static_cast<int>(ma.local_slot);
			ho.isHost = (ma.local_slot == 0u);
			ho.localPort = (g_sharedMmGameplayPort != 0u) ? g_sharedMmGameplayPort : g_portRes.Port();
			ho.connectMs = MonotonicNowMs();
			ho.relayRoomId = (ma.match_id != 0u) ? ma.match_id : 1u;
			ho.relayExpiryS = ma.relay_expiry_s;
			ho.connectToken = ma.connect_token;
			ho.relayOnly = g_relayOnly || ma.relay_only;
			ho.directOnly = g_directOnly && !ho.relayOnly;
			if (!ho.relayOnly)
			{
				const auto localV6 = NatTraversal::GlobalNatTraversal().LocalIpv6();
				if (localV6.valid && localV6.port != 0u)
					ho.localIp6 = wiiunet::format_ipv6_endpoint(localV6);
			}
			const bool isDirectMatch = (g_searchMode == BrawlOnlineCore::SearchMode::Direct && !g_activeDirectCode.empty());
			ho.teamBattle = ma.teams_enabled || (!isDirectMatch && g_room.inRoom && g_room.teams);
			ho.teamAttack = g_room.rules.valid ? g_room.rules.teamAttack : true;
			if (g_hasStoredHandoverPlan)
			{
				for (const auto& pp : g_storedHandoverPlan.peers)
				{
					if (!pp.is_local && !pp.relay_host.empty() && pp.relay_port != 0u)
					{
						ho.relayHost = pp.relay_host;
						ho.relayPort = pp.relay_port;
						ho.relayToken = pp.relay_token;
						break;
					}
				}
				for (const auto& bk : g_storedHandoverPlan.backup_relays)
				{
					if (!bk.host.empty() && bk.port != 0u)
						ho.backupRelays.push_back(BrawlOnlineCore::BackupRelayTarget{bk.host, bk.port});
				}
			}
			if (ho.backupRelays.empty())
			{
				for (const auto& bk : ma.backup_relays)
				{
					if (bk.is_valid())
						ho.backupRelays.push_back(BrawlOnlineCore::BackupRelayTarget{smash4_online::FormatIpv4Be(bk.ipv4_be), bk.port});
				}
			}
			{
				ho.starters.clear();
				ho.stages.clear();
				ho.omegaStages.clear();
				ho.linkedStages.clear();
				auto appendUnique = [&](uint16_t sid) {
					if (std::find(ho.stages.begin(), ho.stages.end(), sid) == ho.stages.end())
						ho.stages.push_back(sid);
				};
				const bool useCustomRoomStagelist =
					!isDirectMatch && g_room.inRoom &&
					(!g_room.ruleset.starters.empty() || !g_room.ruleset.counterpicks.empty());
				if (useCustomRoomStagelist)
				{
					ho.hasOfficialOmegaStages = g_room.ruleset.hasExplicitStageExtras || !g_room.ruleset.omegaStages.empty();
					ho.linkedStages = g_room.ruleset.linkedStages;
					for (uint16_t s : g_room.ruleset.starters)
					{
						ho.starters.push_back(s);
						appendUnique(s);
					}
					for (uint16_t cp : g_room.ruleset.counterpicks)
						appendUnique(cp);
					for (uint16_t om : g_room.ruleset.omegaStages)
					{
						appendUnique(om);
						ho.omegaStages.push_back(om);
					}
				}
				else
				{
					const auto officialMode = (ho.teamBattle || ho.mode == BrawlOnlineCore::SearchMode::Twos)
						? smash4_online::OfficialPlayMode::kDoubles2v2
						: (ho.mode == BrawlOnlineCore::SearchMode::Unranked
							? smash4_online::OfficialPlayMode::kUnranked1v1
							: (ho.mode == BrawlOnlineCore::SearchMode::Direct
								? smash4_online::OfficialPlayMode::kDirect1v1
								: smash4_online::OfficialPlayMode::kRanked1v1));
					const auto official = GetOfficialModeRulesetLocked(ActiveModRulesetKeyLocked(), officialMode);
					const auto& r = official.ruleset;
					for (uint8_t s : r.starters)
					{
						ho.starters.push_back(s);
						appendUnique(s);
					}
					for (uint8_t cp : r.counterpicks)
						appendUnique(cp);
					if (!isDirectMatch && g_room.inRoom && g_room.ruleset.hasExplicitStageExtras)
					{
						ho.hasOfficialOmegaStages = true;
						ho.linkedStages = g_room.ruleset.linkedStages;
						for (uint16_t om : g_room.ruleset.omegaStages)
						{
							appendUnique(om);
							ho.omegaStages.push_back(static_cast<uint8_t>(om & 0xFFu));
						}
					}
					else
					{
						ho.hasOfficialOmegaStages = true;
						ho.linkedStages = r.linked_stages;
						for (uint8_t om : r.omega_stages)
						{
							appendUnique(om);
							ho.omegaStages.push_back(om);
						}
					}
					if (!g_room.inRoom)
						ho.teamAttack = r.team_attack;
				}
			}

			BrawlOnlineCore::MatchedPlayer selfP{};
			selfP.slot = static_cast<int>(ma.local_slot);
			selfP.isLocal = true;
			selfP.uid = g_userIdentity.uid_str;
			selfP.displayName = g_userIdentity.effective_player_tag();
			selfP.connectCode = g_userIdentity.connect_code;
			if (!ho.relayOnly)
			{
				uint32_t selfExtIp = ma.self_observed_ext_ipv4_be;
				uint16_t selfExtPort = ma.self_observed_ext_port;
				uint32_t selfLanIp = g_mmSock.LocalIpv4Be();
				uint16_t selfLanPort = ho.localPort;
				for (const auto& peer : ma.peers)
				{
					if (peer.slot == ma.local_slot)
					{
						if (selfExtIp == 0u && peer.ext_ipv4_be != 0u)
							selfExtIp = peer.ext_ipv4_be;
						if (selfExtPort == 0u && peer.ext_port != 0u)
							selfExtPort = peer.ext_port;
						if (peer.lan_ipv4_be != 0u && peer.lan_port != 0u)
						{
							selfLanIp = peer.lan_ipv4_be;
							selfLanPort = peer.lan_port;
						}
						break;
					}
				}
				if (selfExtIp != 0u && selfExtPort != 0u)
				{
					selfP.endpointIp = smash4_online::FormatIpv4Be(selfExtIp);
					selfP.endpointPort = selfExtPort;
				}
				if (selfLanIp != 0u && selfLanPort != 0u)
				{
					selfP.lanIp = smash4_online::FormatIpv4Be(selfLanIp);
					selfP.lanPort = selfLanPort;
				}
			}
			auto resolveFallbackRoomTeam = [&](const std::string& tagOrCode, uint8_t matchSlot) -> uint8_t {
				if (g_room.inRoom && !tagOrCode.empty())
				{
					for (const auto& rsl : g_room.slots)
					{
						if (rsl.occupied && (rsl.code == tagOrCode || rsl.name == tagOrCode))
							return static_cast<uint8_t>(std::min<uint8_t>(rsl.team, 3u));
					}
				}
				if (matchSlot < g_room.slots.size())
					return static_cast<uint8_t>(std::min<uint8_t>(g_room.slots[matchSlot].team, 3u));
				return static_cast<uint8_t>(matchSlot & 1u);
			};
			if (ho.teamBattle)
			{
				if (ma.local_team_id < 4u)
					selfP.team = ma.local_team_id;
				else
					selfP.team = resolveFallbackRoomTeam(selfP.connectCode, ma.local_slot);
			}
			ho.players.push_back(std::move(selfP));

			for (const auto& peer : ma.peers)
			{
				if (peer.slot == ma.local_slot)
					continue;
				BrawlOnlineCore::MatchedPlayer mp{};
				mp.slot = static_cast<int>(peer.slot);
				mp.isLocal = false;
				mp.displayName = peer.player_tag.empty() ? ("Player " + std::to_string(peer.slot + 1)) : peer.player_tag;
				mp.connectCode = mp.displayName;
				if (ho.teamBattle)
				{
					if (peer.team_id < 4u)
						mp.team = peer.team_id;
					else
						mp.team = resolveFallbackRoomTeam(mp.connectCode, peer.slot);
				}
				if (!ho.relayOnly && peer.ext_ipv4_be != 0u && peer.ext_port != 0u)
				{
					mp.endpointIp = smash4_online::FormatIpv4Be(peer.ext_ipv4_be);
					mp.endpointPort = peer.ext_port;
				}
				if (!ho.relayOnly && peer.lan_ipv4_be != 0u && peer.lan_port != 0u)
				{
					mp.lanIp = smash4_online::FormatIpv4Be(peer.lan_ipv4_be);
					mp.lanPort = peer.lan_port;
					if (mp.endpointIp.empty() || mp.endpointPort == 0u)
					{
						mp.endpointIp = mp.lanIp;
						mp.endpointPort = mp.lanPort;
					}
				}
				if (!ho.relayOnly && peer.ipv6.valid && peer.ipv6.port != 0u)
				{
					mp.endpointIp6 = smash4_online::format_ipv6_bytes(peer.ipv6.addr.data());
					mp.endpointPort6 = peer.ipv6.port;
				}
				ho.players.push_back(std::move(mp));
			}

			std::sort(ho.players.begin(), ho.players.end(), [](const auto& a, const auto& b) {
				return a.slot < b.slot;
			});
			return ho;
		}
	} // namespace Detail

	bool IsActive() noexcept { return Detail::g_active.load(std::memory_order_acquire); }
	void SetActive(bool active) noexcept { Detail::g_active.store(active, std::memory_order_release); }

	void SetActiveManifestSha256(const std::array<uint8_t, 32>& sha256) noexcept
	{
		bool ladderChanged = false;
		{
			std::lock_guard lk(Detail::g_mtx);
			const std::string prevLadder = Detail::ActiveRankedLadderSlugLocked();
			Detail::g_activeManifestSha256 = sha256;
			bool anyNonZero = false;
			for (uint8_t b : sha256)
			{
				if (b != 0u)
				{
					anyNonZero = true;
					break;
				}
			}
			Detail::g_activeManifestExplicitlySet = anyNonZero;
			const std::string newLadder = Detail::ActiveRankedLadderSlugLocked();
			if (newLadder != prevLadder)
			{
				Detail::ResetRankedEloStateLocked();
				ladderChanged = true;
			}
			Detail::WriteGameStatusLocked(true);
		}
		if (ladderChanged)
			Detail::FlushPendingRankedPollCancelUnlocked();
	}

	std::array<uint8_t, 32> GetActiveManifestSha256() noexcept
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_activeManifestSha256;
	}

	std::string GetActiveModName() noexcept
	{
		auto readEnv = [](const char* name) -> std::string {
#if defined(_WIN32)
			char* buf = nullptr;
			size_t len = 0u;
			if (_dupenv_s(&buf, &len, name) != 0 || !buf)
				return {};
			std::string val(buf);
			std::free(buf);
			return val;
#else
			const char* v = std::getenv(name);
			return v ? std::string(v) : std::string{};
#endif
		};
		auto sanitizeSlug = [](const std::string& raw) -> std::string {
			if (raw.empty())
				return {};
			std::string out;
			out.reserve(48u);
			for (char c : raw)
			{
				if (out.size() >= 48u)
					break;
				const unsigned char uc = static_cast<unsigned char>(c);
				if ((uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') ||
				    (uc >= '0' && uc <= '9') || c == '-' || c == '_' || c == '.')
				{
					out.push_back(c);
				}
			}
			return out;
		};
		if (std::string prof = sanitizeSlug(readEnv("FORGLORY_MOD_PROFILE")); !prof.empty())
			return prof;
		if (std::string key = sanitizeSlug(readEnv("FORGLORY_MOD_KEY")); !key.empty())
			return key;
		std::array<uint8_t, 32> manifest{};
		{
			std::lock_guard lk(Detail::g_mtx);
			manifest = Detail::g_activeManifestSha256;
		}
		bool allZero = true;
		for (uint8_t b : manifest)
		{
			if (b != 0u)
			{
				allZero = false;
				break;
			}
		}
		if (allZero || smash4_online::is_canonical_vanilla_manifest(manifest))
			return "vanilla";
		if (smash4_online::plugins::mod_ruleset_v304::is_canonical_4xm_manifest(manifest))
			return "4xm";
		return "custom";
	}

	void Init(const std::string& onlineDir, const std::string& mmHost, uint16_t mmPort,
	          const std::string& accountsUrl, BrawlOnlineCore::HostCallbacks callbacks)
	{
		Detail::StopIpcDiskWorker();
		{
			std::lock_guard cbLk(Detail::g_cbMtx);
			Detail::g_callbacks = std::move(callbacks);
		}
		std::unique_lock lk(Detail::g_mtx);
		// Seed active manifest from env before RefreshRoomRulesetCatalogLocked(), presence
		// heartbeats, or any IPC poll can observe g_activeManifestSha256, while preserving an
		// explicit SetActiveManifestSha256() call made prior to Init() and keeping standalone
		// zero-manifest unit-test harnesses compatible when no manifest env var is configured.
		if (!Detail::g_activeManifestExplicitlySet)
		{
			std::array<uint8_t, 32> envManifest{};
			if (Detail::TryResolveManifestSha256FromEnvCore(envManifest))
				Detail::g_activeManifestSha256 = envManifest;
		}
		Detail::g_onlineDir = onlineDir.empty() ? std::filesystem::path{} : std::filesystem::path(onlineDir);
		Detail::SetServerAddressCacheDir(Detail::g_onlineDir);
		Detail::g_mmHost = Detail::kDefaultMmHost;
		Detail::g_mmPort = Detail::kDefaultMmPort;
		Detail::g_mmHostExplicit = false;
		Detail::g_mmPortExplicit = false;
		Detail::g_accountsUrlExplicit = !accountsUrl.empty();
		Detail::g_accountsUrl = accountsUrl.empty() ? std::string(Detail::kDefaultAccountsUrl) : accountsUrl;
		Detail::g_region = Detail::kDefaultRegion;
		{
			const auto parsedRelayPolicy = Detail::ParseRelayPolicySetting(
				Detail::LookupEnv4Glory("RELAY_POLICY"),
				Detail::ParseEnvBool4Glory("RELAY_ONLY", false));
			Detail::g_relayOnly = parsedRelayPolicy.relayOnly;
			Detail::g_directOnly = parsedRelayPolicy.directOnly;
		}
		Detail::g_userJsonLoaded = false;
		Detail::g_userIdentity = {};
		Detail::g_hasStoredAssignment = false;
		Detail::g_hasStoredHandoverPlan = false;
		Detail::g_handoverConsumed = false;
		Detail::g_lastSearchError.clear();
		Detail::g_directAutoCreatePending = false;
		Detail::g_activeDirectCode.clear();
		Detail::g_searchAckWatchdog.Reset();
		Detail::g_searchAckTimedOut = false;
		Detail::g_searchAckRebindCount = 0u;
		Detail::g_directMaxPlayers = 2u;
		Detail::g_directTeams = false;
		Detail::g_directTeamId = 0xFFu;
		Detail::g_room = BrawlOnlineCore::RoomSnapshot{};
		Detail::g_room.slots.resize(4u);
		Detail::g_lastReportedSetGame = 0u;
		Detail::g_roomMatchStartRequested = false;
		Detail::g_ipcAutoStartRoomHost = false;
		Detail::g_ipcExpectedMinPlayers = 2u;
		Detail::g_roomCreatedAtMs = 0u;
		Detail::g_roomScreen = 1u;

		// Precedence: CLI / caller non-default arg & FORGLORY_MM_* env vars strictly override user.json.
		if (!mmHost.empty() && mmHost != Detail::kDefaultMmHost)
		{
			Detail::g_mmHost = mmHost;
			Detail::g_mmHostExplicit = true;
		}
		if (mmPort != 0u && mmPort != Detail::kDefaultMmPort)
		{
			Detail::g_mmPort = mmPort;
			Detail::g_mmPortExplicit = true;
		}
		if (const char* mmEnv = Detail::LookupEnv4Glory("MM_SERVER"))
		{
			std::string h;
			uint16_t p = Detail::kDefaultMmPort;
			if (Detail::ParseHostPort(mmEnv, h, p, Detail::kDefaultMmPort))
			{
				if (!Detail::g_mmHostExplicit)
				{
					Detail::g_mmHost = h;
					Detail::g_mmHostExplicit = true;
				}
				if (!Detail::g_mmPortExplicit)
				{
					Detail::g_mmPort = p;
					Detail::g_mmPortExplicit = true;
				}
			}
		}
		if (const char* hostEnv = Detail::LookupEnv4Glory("MM_HOST"); hostEnv && hostEnv[0])
		{
			if (!Detail::g_mmHostExplicit)
			{
				Detail::g_mmHost = Detail::TrimAscii(hostEnv);
				Detail::g_mmHostExplicit = true;
			}
		}
		if (const char* portEnv = Detail::LookupEnv4Glory("MM_PORT"); portEnv && portEnv[0])
		{
			const unsigned long p = std::strtoul(portEnv, nullptr, 10);
			if (p >= 1ul && p <= 65535ul && !Detail::g_mmPortExplicit)
			{
				Detail::g_mmPort = static_cast<uint16_t>(p);
				Detail::g_mmPortExplicit = true;
			}
		}

		Detail::ParseUserJsonFileLocked(true);

		if (const char* regEnv = Detail::LookupEnv4Glory("REGION"); regEnv && regEnv[0])
			Detail::g_region = Detail::TrimAscii(regEnv);
		if (Detail::g_mmHost == "127.0.0.1" || Detail::g_mmHost == "::1" || Detail::g_mmHost == "localhost")
			Detail::g_region = "local";

		Detail::g_clientId = Detail::GenerateClientId(
			Detail::g_userIdentity.uid_str, Detail::g_userIdentity.effective_player_tag());

		// Delay policy from env (auto/fixed 0..6f)
		const char* delayModeEnv = Detail::LookupEnv4Glory("DELAY_MODE");
		const char* autoProfileEnv = Detail::LookupEnv4Glory("AUTO_DELAY_PROFILE");
		if (!autoProfileEnv || !autoProfileEnv[0])
			autoProfileEnv = Detail::LookupEnv4Glory("DELAY_PROFILE");
		const char* fgDelayEnv = Detail::LookupEnv4Glory("INPUT_DELAY");
		std::string cemuDelayStr;
#if defined(_WIN32)
		{
			char* raw = nullptr;
			size_t len = 0u;
			if (_dupenv_s(&raw, &len, "CEMU_NET_DELAY") == 0 && raw)
			{
				cemuDelayStr.assign(raw);
				std::free(raw);
			}
		}
#else
		if (const char* v = std::getenv("CEMU_NET_DELAY"); v && v[0])
			cemuDelayStr.assign(v);
#endif
		const DelayPolicyConfig delayPol = ResolveDelayPolicy(
			delayModeEnv ? std::string_view(delayModeEnv) : std::string_view{},
			autoProfileEnv ? std::string_view(autoProfileEnv) : std::string_view{},
			fgDelayEnv ? std::string_view(fgDelayEnv) : std::string_view{},
			cemuDelayStr.empty() ? std::string_view{} : std::string_view(cemuDelayStr),
			std::nullopt);
		Detail::g_transport.ConfigureDelayPolicy(delayPol);

		// Offline input delay policy from env (0..6f or "Match Online Delay", default 0f when disabled).
		const char* offlineDelayEnv = Detail::LookupEnv4Glory("OFFLINE_INPUT_DELAY");
		const char* matchOfflineEnv = Detail::LookupEnv4Glory("MATCH_OFFLINE_DELAY");
		if (!matchOfflineEnv || !matchOfflineEnv[0])
			matchOfflineEnv = Detail::LookupEnv4Glory("OFFLINE_MATCH_ONLINE_DELAY");
		Detail::g_offlineDelayPolicy = ResolveOfflineDelayPolicy(
			offlineDelayEnv ? std::string_view(offlineDelayEnv) : std::string_view{},
			matchOfflineEnv ? std::string_view(matchOfflineEnv) : std::string_view{});
		Detail::g_lastOnlineDelayFrames.reset();
		Detail::g_lastDelayIpcReqId.clear();
		Detail::g_lastMusicOffIpcReqId.clear();
		Detail::g_lastChatAutoCloseIpcReqId.clear();
		Detail::g_lastClipHotkeyIpcReqId.clear();
		Detail::g_clipHotkeyConfig = smash4_online::ClipHotkeyConfig{};
		if (const char* clipEnv = Detail::LookupEnv4Glory("CLIP_HOTKEY"); clipEnv && clipEnv[0])
		{
			smash4_online::ClipHotkeyConfig parsedClip{};
			if (smash4_online::parse_clip_hotkey_env(clipEnv, parsedClip))
				Detail::g_clipHotkeyConfig = parsedClip;
		}
		if (Detail::g_offlineDelayChangedCb)
			Detail::g_offlineDelayChangedCb(Detail::g_offlineDelayPolicy, delayPol, Detail::g_lastOnlineDelayFrames);

		Detail::RefreshRoomRulesetCatalogLocked();
		Detail::g_mmClient.reset();
		Detail::g_sharedMmGameplayPort = 0u;
		Detail::g_mmTimingState.ResetLocked();
		Detail::g_internetLocalIpv4BeAtomic.store(0u, std::memory_order_release);
		Detail::g_knownRelays.clear();
		Detail::g_relaysFetchInFlight = false;
		Detail::g_netplayNetworkCidr.clear();
		Detail::PublishKnownRelaysLeaf({});
		Detail::PublishNetplayNetworkLeaf({});
		Detail::g_lastRoomPlayerCount = 0u;
		const bool trainingModpackLaunch = ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess();
		const bool isReplayOrSpectateEnv =
			!trainingModpackLaunch &&
			(ForGloryOnline::Hygiene::IsTruthyEnvValue(std::getenv("FORGLORY_SPECTATE")) ||
			 ForGloryOnline::Hygiene::IsTruthyEnvValue(std::getenv("FORGLORY_REPLAY_FILE")) ||
			 ForGloryOnline::Hygiene::IsTruthyEnvValue(std::getenv("SM4SHNET_REPLAY_FILE")));
		const bool offlineOnlyLaunch = ForGloryOnline::Hygiene::IsExplicitOfflineOnlyLaunchEnv(
			isReplayOrSpectateEnv,
			std::getenv("FORGLORY_ONLINE"),
			std::getenv("FORGLORY_MATCHMAKING"),
			std::getenv("FORGLORY_BOOT_TO_ONLINE"),
			ForGloryOnline::Hygiene::IsTrainingModpackCliFlagSet(),
			std::getenv("FORGLORY_OFFLINE_TRAINING_MODPACK"));
		Detail::g_trainingModpackLaunch = trainingModpackLaunch;
		Detail::g_offlineOnlyLaunch = offlineOnlyLaunch;
		if (trainingModpackLaunch)
		{
			Detail::g_mmHost.clear();
			Detail::g_mmPort = 0u;
			Detail::g_accountsUrl.clear();
			Detail::g_userIdentity.play_key.clear();
			Detail::g_chatConfigDirty = false;
		}
		if (!offlineOnlyLaunch)
		{
			if (Detail::g_manualPort == 0u)
				Detail::g_manualPort = NatTraversal::ResolveManualPortFromEnv();
			Detail::g_mmSock.SetPreferredManualPort(Detail::g_relayOnly ? 0u : Detail::g_manualPort);
			(void)Detail::g_mmSock.ConfigureEndpoint(Detail::g_mmHost, Detail::g_mmPort);
			(void)Detail::g_mmSock.EnsureOpen();
			{
				NatTraversal::NatTraversalConfig natCfg{};
				natCfg.mmHost = Detail::g_mmHost;
				natCfg.mmPort = Detail::g_mmPort;
				natCfg.relayOnly = Detail::g_relayOnly;
				natCfg.enableNatTraversal = true;
				natCfg.preferredProbe6LocalPort = Detail::g_mmSock.LocalPort();
				natCfg.probe6ClientId = Detail::g_clientId;
				NatTraversal::GlobalNatTraversal().Init(natCfg);
			}
			Detail::ConfigureMmClientLocked();
		}
		Detail::g_lastPresenceTxMs = 0u;
		Detail::g_lastPresenceState = 0xFFu;
		if (!offlineOnlyLaunch)
		{
			Detail::g_searchGames.set_online_dir(Detail::g_onlineDir);
			(void)Detail::g_searchGames.reload_now();
		}
		else
		{
			Detail::g_searchGames.set_online_dir({});
		}
		Detail::g_pairedRequeueActive = false;
		Detail::g_pairedOpponentTag.clear();
		Detail::ClearPlayInSwitchLocked();
		Detail::g_initialized = true;
		if (!offlineOnlyLaunch)
			Detail::TickPresenceHeartbeatLocked(true);
		Detail::WriteGameStatusLocked(true, /*forceSync=*/true);
		const std::filesystem::path ipcWorkerDir = Detail::g_onlineDir;

		// Configure invisible E2EE chat client (loads/creates chat-identity.key + chat-hidden.json,
		// opens persistent WinHTTP NDJSON stream to {base}/v1/chat/stream when online credentials exist).
		std::filesystem::path chatOnlineDir;
		std::string chatUid;
		std::string chatPlayKey;
		std::string chatBaseUrl;
		std::string clientVer;
		bool startChatTransport = false;
		if (!offlineOnlyLaunch)
		{
			Detail::ConfigureChatClientSnapshotLocked(
				chatOnlineDir, chatUid, chatPlayKey, chatBaseUrl, clientVer, startChatTransport);
		}
		lk.unlock();
		Detail::StartIpcDiskWorker(ipcWorkerDir);
		if (!offlineOnlyLaunch)
		{
			ForGloryOnline::GlobalChatClient().SetLogCallback(&Detail::EmitLog);
			ForGloryOnline::GlobalChatClient().Configure(
				chatOnlineDir, chatUid, chatPlayKey, chatBaseUrl, clientVer, startChatTransport);
			Detail::FlushPendingRankedPollCancelUnlocked();
			RefreshOfficialRulesetsAsync(/*force=*/false);
			RefreshServerStatusAsync(/*force=*/false);
			Detail::RefreshKnownRelaysAsync();
		}
	}

	void Shutdown()
	{
		Detail::ClosePersistentPreMatchRelay(/*sendDisconnectBurst=*/false);
		// BrawlOnline LeaveUnfinishedSet parity: report an unfinished Ranked set AND stop any
		// active/between-games live spectate stream BEFORE StopHttpWorker() so both short-timeout
		// (<= 2s) POSTs flush cleanly on window close without respawning g_httpWorker afterwards.
		{
			std::lock_guard lk(Detail::g_mtx);
			(void)Detail::EnqueueRankedWindowCloseLeaveIfActiveLocked();
			Detail::StopSpectateUploaderLocked(
				Detail::g_replayFramesRecorded, /*completed=*/false, /*sendStop=*/true, /*forShutdown=*/true);
		}
		ForGloryOnline::GlobalChatClient().Shutdown();
		ShutdownRoomWatch();
		Detail::StopHttpWorker();
		Detail::StopIpcDiskWorker();
		std::lock_guard lk(Detail::g_mtx);
		if (Detail::g_initialized)
		{
			const auto mmSt = Detail::g_mmClient.state();
			bool sentGracefulLeave = false;
			if (mmSt == smash4_online::MatchmakingState::kInRoom)
				sentGracefulLeave = Detail::g_mmClient.leave_room();
			else if (mmSt == smash4_online::MatchmakingState::kQueuing)
				sentGracefulLeave = Detail::g_mmClient.cancel_queue();
			if (sentGracefulLeave)
			{
				const auto out = Detail::g_mmClient.poll_outbound_datagrams();
				for (const auto& dgram : out)
					(void)Detail::g_mmSock.SendDatagram(dgram.data(), dgram.size());
			}
			const bool closingForPlayInSwitch =
				(mmSt == smash4_online::MatchmakingState::kPlayInSwitching) ||
				(Detail::g_activePlayInSwitch.has_value() && Detail::g_activePlayInSwitch->pending);
			if (!closingForPlayInSwitch)
				Detail::SendPresenceLeaveLocked();
		}
		Detail::g_pairedRequeueActive = false;
		Detail::g_pairedOpponentTag.clear();
		Detail::ClearPlayInSwitchLocked();
		Detail::g_mmClient.reset();
		Detail::g_mmSock.Close();
		Detail::g_sharedMmGameplayPort = 0u;
		Detail::g_mmTimingState.ResetLocked();
		Detail::g_internetLocalIpv4BeAtomic.store(0u, std::memory_order_release);
		Detail::g_knownRelays.clear();
		Detail::g_relaysFetchInFlight = false;
		Detail::g_netplayNetworkCidr.clear();
		Detail::PublishKnownRelaysLeaf({});
		Detail::PublishNetplayNetworkLeaf({});
		Detail::g_lastRoomPlayerCount = 0u;
		Detail::ResetRoomRosterStateLocked();
		Detail::g_roomRejoin.Clear();
		Detail::g_portRes.Release();
		Detail::g_netHost.disconnect_handover();
		NatTraversal::GlobalNatTraversal().Shutdown();
		Detail::ResetFeatureStateLocked();
		Detail::g_room = {};
		Detail::g_roomRulesetCatalog.clear();
		Detail::g_lastReportedSetGame = 0u;
		Detail::g_directAutoCreatePending = false;
		Detail::g_activeDirectCode.clear();
		Detail::g_searchAckWatchdog.Reset();
		Detail::g_searchAckTimedOut = false;
		Detail::g_searchAckRebindCount = 0u;
		Detail::g_directMaxPlayers = 2u;
		Detail::g_directTeams = false;
		Detail::g_directTeamId = 0xFFu;
		Detail::g_roomMatchStartRequested = false;
		Detail::g_ipcAutoStartRoomHost = false;
		Detail::g_hasStoredAssignment = false;
		Detail::g_hasStoredHandoverPlan = false;
		Detail::g_handoverConsumed = false;
		Detail::g_mmHostExplicit = false;
		Detail::g_mmPortExplicit = false;
		Detail::g_roomScreen = 1u;
		Detail::g_offlineOnlyLaunch = false;
		Detail::g_trainingModpackLaunch = false;
		Detail::g_initialized = false;
		Detail::EmitLog("[ForGlory:Shutdown] Clean shutdown complete");
	}

	bool IsOfflineOnlyLaunch() noexcept
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_offlineOnlyLaunch || ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess();
	}

	bool IsTrainingModpackLaunch() noexcept
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_trainingModpackLaunch || ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess();
	}

	BrawlOnlineCore::AccountInfo GetAccountInfo()
	{
		BrawlOnlineCore::AccountInfo info{};
		{
			std::lock_guard lk(Detail::g_mtx);
			Detail::ParseUserJsonFileLocked(false);
			info.loggedIn = Detail::g_userIdentity.present;
			info.uid = Detail::g_userIdentity.uid_str;
			info.displayName = Detail::g_userIdentity.display_name;
			info.connectCode = Detail::g_userIdentity.connect_code;
		}
		Detail::FlushPendingRankedPollCancelUnlocked();
		return info;
	}

	void SetSearchAckWatchdogTimeoutsForTest(uint64_t resendIntervalMs, uint64_t abortAfterMs) noexcept
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_searchAckRebindMsOverride = resendIntervalMs;
		Detail::g_searchAckAbortMsOverride = abortAfterMs;
	}

	uint32_t GetSearchAckRebindCountForTest() noexcept
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_searchAckRebindCount;
	}

	uint32_t GetSearchAckRetryCountForTest() noexcept
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_searchAckWatchdog.retryCount;
	}

	void SetDirectSearchOptions(uint8_t maxPlayers, bool teams, uint8_t teamId)
	{
		std::lock_guard lk(Detail::g_mtx);
		const bool wantTeams = teams || (maxPlayers >= 4u);
		Detail::g_directMaxPlayers = wantTeams ? 4u : 2u;
		Detail::g_directTeams = wantTeams;
		Detail::g_directTeamId = (teamId <= 1u) ? teamId : smash4_online::kMatchNoTeam;
	}

	bool StartSearch(BrawlOnlineCore::SearchMode mode, const std::string& connectCode)
	{
		std::unique_lock lk(Detail::g_mtx);
		if (!Detail::g_initialized || Detail::g_offlineOnlyLaunch || Detail::g_trainingModpackLaunch ||
		    ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
		{
			return false;
		}
		if (Detail::HasActiveUnfinishedRankedSetLocked())
		{
			Detail::EmitLog("[ForGlory:MM] Blocked StartSearch(mode=" +
				std::to_string(static_cast<int>(mode)) +
				") while unfinished Ranked Bo3 set is active (matchId=" + Detail::g_rankedMatchId + ")");
			return false;
		}
		Detail::ParseUserJsonFileLocked(false);

		uint8_t maxPlayers = 2u;
		const auto qmode = Detail::SearchModeToQueueMode(mode, maxPlayers);
		const auto pol = ResolveEffectiveQueueGatePolicy(
			Detail::g_activeManifestSha256, nullptr, GetLocalUnownedDlcStageMask());
		std::string gateNotice;
		if (!smash4_online::evaluate_wave1_queue_gate(qmode, pol, gateNotice))
		{
			Detail::g_lastSearchError = gateNotice;
			lk.unlock();
			Detail::FlushPendingRankedPollCancelUnlocked();
			return false;
		}

		Detail::g_searchMode = mode;
		Detail::g_searchConnectCode = smash4_online::persistence::normalize_connect_code(connectCode);
		Detail::g_lastSearchError.clear();
		Detail::g_searchAckWatchdog.Reset();
		Detail::g_searchAckTimedOut = false;
		Detail::g_searchAckRebindCount = 0u;
		Detail::g_activeSearchQueueMode = qmode;
		Detail::g_activeSearchMaxPlayers = maxPlayers;
		Detail::g_activeSearchIsDirectRoomJoin = false;
		Detail::g_directAutoCreatePending = false;
		Detail::g_activeDirectCode.clear();
		Detail::g_ipcAutoStartRoomHost = false;
		Detail::g_roomMatchStartRequested = false;
		Detail::g_hasStoredAssignment = false;
		Detail::g_hasStoredHandoverPlan = false;
		Detail::g_handoverConsumed = false;
		Detail::ClearPlayInSwitchLocked();
		// Immediately leave any prior post-set match E2EE chat group before entering queue so
		// messages from a previous opponent can never leak across searches or matches.
		ForGloryOnline::GlobalChatClient().LeaveMatchGroup();
		Detail::g_chatLines.clear();
		Detail::g_chatLastMessageMs = 0u;
		++Detail::g_chatSerial;

		if (Detail::g_mmClient.state() != smash4_online::MatchmakingState::kIdle)
			Detail::g_mmClient.reset();
		(void)Detail::g_mmSock.EnsureOpen();
		Detail::PrepareNatAndIpv6ForMmLocked(NatTraversal::kPreMmNatHeadstartMs);
		Detail::ConfigureMmClientLocked();

		std::string err;
		bool ok = false;
		if (mode == BrawlOnlineCore::SearchMode::Direct && !Detail::g_searchConnectCode.empty())
		{
			if (Detail::g_searchConnectCode.find('#') != std::string::npos)
			{
				// Route '#' Direct Connect via SM4M QueueJoin(kDirect): 2P mutual or 4P 2v2 teams.
				const bool isDirect2v2 = Detail::g_directTeams || (Detail::g_directMaxPlayers >= 4u);
				const uint8_t directMaxP = isDirect2v2 ? 4u : 2u;
				smash4_online::MatchmakingClientConfig dcfg = Detail::g_mmClient.config();
				dcfg.region = Detail::g_searchConnectCode;
				if (!Detail::g_userIdentity.connect_code.empty())
					dcfg.player_tag = Detail::g_userIdentity.connect_code;
				dcfg.teams_enabled = isDirect2v2;
				dcfg.preferred_team_id = isDirect2v2 ? Detail::g_directTeamId : smash4_online::kMatchNoTeam;
				Detail::g_mmClient.configure(dcfg);
				Detail::g_directAutoCreatePending = false;
				Detail::g_activeDirectCode = Detail::g_searchConnectCode;
				ok = Detail::g_mmClient.join_queue(smash4_online::MatchQueueMode::kDirect, directMaxP, &err);
			}
			else
			{
				Detail::g_directAutoCreatePending = true;
				Detail::g_activeDirectCode = Detail::g_searchConnectCode;
				ok = Detail::g_mmClient.join_room(Detail::g_searchConnectCode, &err);
			}
			Detail::g_activeSearchIsDirectRoomJoin = Detail::g_directAutoCreatePending;
			Detail::g_activeSearchQueueMode = smash4_online::MatchQueueMode::kDirect;
			Detail::g_activeSearchMaxPlayers = (Detail::g_directTeams || Detail::g_directMaxPlayers >= 4u) ? 4u : 2u;
		}
		else
		{
			const bool isTeamQueue =
				(qmode == smash4_online::MatchQueueMode::kForGloryTeam ||
				 qmode == smash4_online::MatchQueueMode::kForFunTeam);
			(void)Detail::g_searchGames.reload_if_due(Detail::MonotonicNowMs());
			smash4_online::MatchmakingClientConfig qcfg = Detail::g_mmClient.config();
			qcfg.teams_enabled = isTeamQueue;
			qcfg.preferred_team_id = smash4_online::kMatchNoTeam;
			qcfg.paired_requeue = Detail::g_pairedRequeueActive;
			qcfg.alt_manifests = Detail::g_searchGames.alt_manifests_for_ticket(
				Detail::g_activeManifestSha256, qmode, Detail::g_pairedRequeueActive);
			Detail::g_mmClient.configure(qcfg);
			ok = Detail::g_mmClient.join_queue(qmode, maxPlayers, &err);
		}

		if (!ok)
		{
			Detail::g_directAutoCreatePending = false;
			Detail::g_activeDirectCode.clear();
			Detail::g_searchAckWatchdog.Reset();
			Detail::g_lastSearchError = err.empty() ? Detail::g_mmClient.last_error_notice() : err;
			lk.unlock();
			Detail::FlushPendingRankedPollCancelUnlocked();
			return false;
		}
		const uint64_t resendMs = (Detail::g_searchAckRebindMsOverride > 0u)
			? Detail::g_searchAckRebindMsOverride
			: SearchAckWatchdog::kDefaultResendIntervalMs;
		const uint64_t abortMs = (Detail::g_searchAckAbortMsOverride > 0u)
			? Detail::g_searchAckAbortMsOverride
			: SearchAckWatchdog::kDefaultAbortAfterMs;
		Detail::g_searchAckWatchdog.Start(Detail::MonotonicNowMs(), resendMs, abortMs);
		Detail::FlushAndPumpMmLocked();
		Detail::WriteGameStatusLocked(true);
		lk.unlock();
		Detail::FlushPendingRankedPollCancelUnlocked();
		if (mode == BrawlOnlineCore::SearchMode::Ranked)
			RankedOnSearch();
		return true;
	}

	void CancelSearch()
	{
		Detail::ClosePersistentPreMatchRelay(/*sendDisconnectBurst=*/true);
		std::lock_guard lk(Detail::g_mtx);
		Detail::StopSpectateUploaderLocked(Detail::g_replayFramesRecorded, /*completed=*/false, /*sendStop=*/true);
		if (!Detail::g_initialized)
			return;
		Detail::g_searchAckWatchdog.Reset();
		Detail::g_searchAckTimedOut = false;
		if (Detail::g_mmClient.state() == smash4_online::MatchmakingState::kInRoom)
			(void)Detail::g_mmClient.leave_room();
		else
			(void)Detail::g_mmClient.cancel_queue();
		Detail::FlushAndPumpMmLocked();
		Detail::g_directAutoCreatePending = false;
		Detail::g_activeDirectCode.clear();
		Detail::g_ipcAutoStartRoomHost = false;
		Detail::g_roomMatchStartRequested = false;
		Detail::g_roomRejoin.Clear();
		Detail::g_room.inRoom = false;
		Detail::g_room.joining = false;
		Detail::g_room.code.clear();
		Detail::g_room.statusText.clear();
		Detail::g_lastSearchError.clear();
		Detail::g_hasStoredAssignment = false;
		Detail::g_hasStoredHandoverPlan = false;
		Detail::g_handoverConsumed = false;
		Detail::g_pairedRequeueActive = false;
		Detail::g_pairedOpponentTag.clear();
		Detail::g_room.launcherDirectPaired = false;
		Detail::g_room.launcherDirectOpponentTag.clear();
		Detail::ClearPlayInSwitchLocked();
		Detail::g_mmTimingState.ClearLastRouterOpenerUsLocked();
		Detail::WriteGameStatusLocked(true);
	}

	BrawlOnlineCore::SearchStatus GetSearchStatus()
	{
		// Read-only cached snapshot under g_mtx: NEVER pump UDP or trigger DNS getaddrinfo()
		// here because GetSearchStatus() is called from the Vulkan overlay render thread!
		std::lock_guard lk(Detail::g_mtx);
		BrawlOnlineCore::SearchStatus out{};
		out.mode = Detail::g_searchMode;
		if (!Detail::g_initialized)
			return out;
		out.localPort = (Detail::g_sharedMmGameplayPort != 0u)
			? Detail::g_sharedMmGameplayPort
			: Detail::g_portRes.Port();
		out.ticketCount = static_cast<int>(Detail::g_mmClient.queue_ticket());
		if (Detail::g_searchAckTimedOut)
		{
			out.state = BrawlOnlineCore::SearchState::ErrorEncountered;
			out.errorMessage = Detail::g_lastSearchError.empty()
				? std::string("Could not reach matchmaking server - try again")
				: Detail::g_lastSearchError;
			return out;
		}
		switch (Detail::g_mmClient.state())
		{
		case smash4_online::MatchmakingState::kIdle:
			out.state = BrawlOnlineCore::SearchState::Idle;
			break;
		case smash4_online::MatchmakingState::kQueuing:
			out.state = BrawlOnlineCore::SearchState::Matchmaking;
			break;
		case smash4_online::MatchmakingState::kInRoom:
			out.state = (Detail::g_searchMode == BrawlOnlineCore::SearchMode::Direct)
				? BrawlOnlineCore::SearchState::Matchmaking
				: BrawlOnlineCore::SearchState::Idle;
			break;
		case smash4_online::MatchmakingState::kMatchFound:
			out.state = BrawlOnlineCore::SearchState::ConnectionSuccess;
			if (Detail::g_hasStoredAssignment)
				out.match = Detail::BuildBrawlHandoverFromAssignmentLocked(Detail::g_storedAssignment);
			break;
		case smash4_online::MatchmakingState::kFailed:
			out.state = BrawlOnlineCore::SearchState::ErrorEncountered;
			out.errorMessage = Detail::g_lastSearchError.empty() ? Detail::g_mmClient.last_error_notice() : Detail::g_lastSearchError;
			break;
		case smash4_online::MatchmakingState::kPlayInSwitching:
			out.state = BrawlOnlineCore::SearchState::PlayInSwitching;
			if (Detail::g_activePlayInSwitch.has_value() && Detail::g_activePlayInSwitch->pending)
			{
				const auto& sw = *Detail::g_activePlayInSwitch;
				BrawlOnlineCore::PlayInSwitchInfo info{};
				info.id = sw.id;
				info.targetManifestSha256 = sw.target_manifest_hex;
				info.modId = sw.profile_id;
				info.modKey = sw.mod_key;
				info.modName = sw.profile_name;
				info.themeColor = sw.theme_color;
				info.mode = sw.mode_name;
				info.opponentTag = sw.opponent_tag;
				info.holdSecs = sw.hold_secs;
				info.at = sw.requested_at;
				out.playIn = std::move(info);
			}
			break;
		}
		return out;
	}

	BrawlOnlineCore::MultiModSearchSummary GetMultiModSearchSummary(BrawlOnlineCore::SearchMode mode)
	{
		std::lock_guard lk(Detail::g_mtx);
		BrawlOnlineCore::MultiModSearchSummary out{};
		if (!Detail::g_initialized)
			return out;
		uint8_t maxP = 2u;
		const auto qmode = Detail::SearchModeToQueueMode(mode, maxP);
		out.pairedRequeue = Detail::g_pairedRequeueActive;
		out.pairedOpponentTag = Detail::g_pairedOpponentTag;
		out.onlyThis = Detail::g_searchGames.only_this();
		out.hasAltProfiles = Detail::g_searchGames.has_eligible_alt_profiles(
			Detail::g_activeManifestSha256, qmode);
		const auto alts = Detail::g_searchGames.alt_manifests_for_ticket(
			Detail::g_activeManifestSha256, qmode, Detail::g_pairedRequeueActive);
		out.activeAltCount = static_cast<uint32_t>(alts.size());
		out.summaryLabel = Detail::g_searchGames.format_searching_summary(
			Detail::g_activeManifestSha256,
			std::string_view{},
			qmode,
			Detail::g_pairedRequeueActive);
		return out;
	}

	bool SetMultiModSearchOnlyThis(bool onlyThis)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_initialized || Detail::g_offlineOnlyLaunch || Detail::g_trainingModpackLaunch ||
		    ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
		{
			return false;
		}
		const bool ok = Detail::g_searchGames.set_only_this(onlyThis, /*persist_atomic=*/true);
		Detail::EmitLog(std::string("[ForGlory:MM] Multi-mod toggle onlyThis=") +
			(onlyThis ? "true" : "false") + " (persisted=" + (ok ? "1" : "0") + ")");
		return ok;
	}

	void ClearPairedRequeueState()
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_pairedRequeueActive = false;
		Detail::g_pairedOpponentTag.clear();
		Detail::g_room.launcherDirectPaired = false;
		Detail::g_room.launcherDirectOpponentTag.clear();
	}

	void ReloadSearchGamesNow()
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_initialized || Detail::g_offlineOnlyLaunch || Detail::g_trainingModpackLaunch ||
		    ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
		{
			return;
		}
		(void)Detail::g_searchGames.reload_now();
	}

	bool TakeCompletedMatch(BrawlOnlineCore::MatchHandover& out)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_initialized || Detail::g_offlineOnlyLaunch || Detail::g_trainingModpackLaunch ||
		    ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
			return false;
		Detail::FlushAndPumpMmLocked();
		if (!Detail::g_hasStoredAssignment || Detail::g_handoverConsumed)
			return false;
		const uint16_t mmPort = Detail::g_mmSock.LocalPort();
		if (mmPort != 0u)
			Detail::g_sharedMmGameplayPort = mmPort;
		out = Detail::BuildBrawlHandoverFromAssignmentLocked(Detail::g_storedAssignment);
		Detail::g_mmTimingState.ClearLastRouterOpenerUsLocked();
		// BrawlOnline #325/#739: fire IP_TTL=2 router pinhole opener on g_mmSock BEFORE
		// closing it (skipping loopback, RFC1918 LAN, same-NAT, DS-Lite, ConnectOrder held peers,
		// and relayOnly) so our local NAT creates its outbound mapping before the peer's packets arrive.
		if (!out.relayOnly && !Detail::g_relayOnly && Detail::g_mmSock.IsOpen() &&
		    !NatTraversal::IsNatTraversalEnvDisabled())
		{
			auto& nat = NatTraversal::GlobalNatTraversal();
			uint32_t selfExtIp = Detail::g_storedAssignment.self_observed_ext_ipv4_be;
			uint16_t selfExtPort = Detail::g_storedAssignment.self_observed_ext_port;
			if (selfExtIp == 0u || selfExtPort == 0u)
			{
				for (const auto& peer : Detail::g_storedAssignment.peers)
				{
					if (peer.slot == Detail::g_storedAssignment.local_slot)
					{
						if (selfExtIp == 0u && peer.ext_ipv4_be != 0u)
							selfExtIp = peer.ext_ipv4_be;
						if (selfExtPort == 0u && peer.ext_port != 0u)
							selfExtPort = peer.ext_port;
						break;
					}
				}
			}
			const auto dslite = nat.EvaluateDsLite(Detail::g_sharedMmGameplayPort, selfExtIp, selfExtPort);
			NatTraversal::ConnectOrderEndpoint selfEp{};
			selfEp.observedPort = selfExtPort;
			selfEp.localPort = Detail::g_sharedMmGameplayPort;
			selfEp.slot = static_cast<int>(Detail::g_storedAssignment.local_slot);
			for (const auto& p : out.players)
			{
				if (p.isLocal)
				{
					selfEp.peerKey = !p.connectCode.empty() ? p.connectCode : ("slot:" + std::to_string(p.slot));
					if (selfEp.localPort == 0u && p.lanPort != 0u)
						selfEp.localPort = p.lanPort;
					break;
				}
			}
			if (selfEp.peerKey.empty())
				selfEp.peerKey = "slot:" + std::to_string(Detail::g_storedAssignment.local_slot);
			const std::string matchIdStr = !out.matchId.empty()
				? out.matchId
				: std::to_string(Detail::g_storedAssignment.match_id);

			size_t openedCount = 0u;
			for (const auto& peer : Detail::g_storedAssignment.peers)
			{
				if (peer.slot == Detail::g_storedAssignment.local_slot ||
				    peer.ext_ipv4_be == 0u || peer.ext_port == 0u)
				{
					continue;
				}
				NatTraversal::ConnectOrderEndpoint peerEp{};
				peerEp.peerKey = !peer.player_tag.empty()
					? peer.player_tag
					: ("slot:" + std::to_string(peer.slot));
				for (const auto& hp : out.players)
				{
					if (!hp.isLocal && hp.slot == static_cast<int>(peer.slot))
					{
						if (!hp.connectCode.empty())
							peerEp.peerKey = hp.connectCode;
						break;
					}
				}
				peerEp.observedPort = peer.ext_port;
				peerEp.localPort = peer.lan_port;
				peerEp.slot = static_cast<int>(peer.slot);
				const uint32_t failures = nat.ConsecutiveDirectFailures(peerEp.peerKey);
				const bool holdPeerFirst =
					failures > 0u && NatTraversal::LetsPeerSendFirst(matchIdStr, selfEp, peerEp, failures);
				if (!NatTraversal::ShouldSendPreCloseTtl2Opener(
						peer.ext_ipv4_be, selfExtIp, dslite.carrierChangedPortDslite,
						holdPeerFirst, out.relayOnly || Detail::g_relayOnly,
						NatTraversal::IsNatTraversalEnvDisabled()))
				{
					continue;
				}
				if (Detail::g_mmSock.SendTtlRouterOpener(peer.ext_ipv4_be, peer.ext_port, wiiunet::kRouterOpenerTtl))
					++openedCount;
			}
			if (openedCount > 0u)
			{
				Detail::g_mmTimingState.SetLastRouterOpenerUsLocked(wiiunet::udp::steady_now_us());
				Detail::EmitLog("[4GloryNet] Opened local router (TTL=2) toward " +
					std::to_string(openedCount) + " WAN peer(s) before closing MM socket");
			}
		}
		// Close the SM4M UDP socket before S4MS / WiiuNetAdapter binds so gameplay reuses
		// the exact NAT-mapped local UDP port observed by mm.4glory.gg (critical for Cone NAT
		// and Game-2 rematches) and Windows Winsock never steals inbound peer datagrams.
		Detail::g_mmSock.Close();
		Detail::g_searchAckWatchdog.Reset();
		Detail::g_searchAckTimedOut = false;
		(void)Detail::g_portRes.ReleaseForBind();
		Detail::g_handoverConsumed = true;
		return true;
	}

	std::optional<std::string> NormalizeRoomCode(const std::string& raw)
	{
		std::string norm;
		if (smash4_online::normalize_room_code(raw, norm))
			return norm;
		return std::nullopt;
	}

	std::optional<std::string> NormalizeConnectCode(const std::string& raw)
	{
		std::string norm;
		if (smash4_online::parse_connect_code(raw, norm))
			return norm;
		return std::nullopt;
	}

	bool RoomCreate(bool isPublic, bool teams)
	{
		bool ok = false;
		{
			std::lock_guard lk(Detail::g_mtx);
			if (!Detail::g_initialized || Detail::g_offlineOnlyLaunch || Detail::g_trainingModpackLaunch ||
			    ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
			{
				return false;
			}
			if (Detail::HasActiveUnfinishedRankedSetLocked())
			{
				Detail::EmitLog("[ForGlory:MM] Blocked RoomCreate while unfinished Ranked Bo3 set is active (matchId=" +
					Detail::g_rankedMatchId + ")");
				return false;
			}
			Detail::ParseUserJsonFileLocked(false);
			Detail::g_searchMode = BrawlOnlineCore::SearchMode::Teams;
			Detail::g_activeDirectCode.clear();
			Detail::g_directAutoCreatePending = false;
			Detail::g_roomMatchStartRequested = false;
			Detail::g_ipcAutoStartRoomHost = false;
			Detail::g_roomRejoin.Clear();
			Detail::g_handoverConsumed = false;
			Detail::g_hasStoredAssignment = false;
			Detail::g_hasStoredHandoverPlan = false;
			(void)Detail::g_mmSock.EnsureOpen();
			Detail::PrepareNatAndIpv6ForMmLocked(NatTraversal::kPreMmNatHeadstartMs);
			Detail::ConfigureMmClientLocked();
			{
				smash4_online::MatchmakingClientConfig rcfg = Detail::g_mmClient.config();
				rcfg.teams_enabled = teams;
				rcfg.preferred_team_id = teams ? 0u : smash4_online::kMatchNoTeam;
				Detail::g_mmClient.configure(rcfg);
			}
			const std::string preferred = smash4_online::generate_room_code(Detail::MonotonicNowMs() ^ Detail::g_clientId);
			const uint8_t initialMaxPlayers = teams ? 4u : 2u;
			std::string err;
			if (!Detail::g_mmClient.create_room(preferred, initialMaxPlayers, !isPublic, &err))
			{
				Detail::g_room.error = true;
				Detail::g_room.statusText = err.empty() ? Detail::g_mmClient.last_error_notice() : err;
				ok = false;
			}
			else
			{
				Detail::g_room.isPublic = isPublic;
				Detail::g_room.visibility = isPublic ? BrawlOnlineCore::RoomVisibility::Public : BrawlOnlineCore::RoomVisibility::Private;
				Detail::g_room.friendsOnly = false;
				Detail::g_room.inviteOnly = false;
				Detail::g_room.teams = teams;
				Detail::g_room.teamsMode = teams ? BrawlOnlineCore::RoomTeamsMode::Teams : BrawlOnlineCore::RoomTeamsMode::Ffa;
				Detail::g_room.teamColors = teams;
				Detail::g_ipcExpectedMinPlayers = teams ? 4u : 2u;
				Detail::InitRoomSlotsLocked(teams ? 4u : 2u, true, Detail::g_mmClient.room_code().empty() ? preferred : Detail::g_mmClient.room_code());
				Detail::g_roomLobbySync.BeginPending(Detail::RoomLobbySyncState::PendingOp::Create, Detail::MonotonicNowMs());
				Detail::FlushAndPumpMmLocked();
				Detail::WriteGameStatusLocked(true);
				ok = true;
			}
		}
		Detail::FlushPendingRankedPollCancelUnlocked();
		return ok;
	}

	bool RoomCreateTwosParty()
	{
		return RoomCreate(false, true);
	}

	bool RoomJoin(const std::string& roomCode, std::string* errorOut)
	{
		bool ok = false;
		{
			std::lock_guard lk(Detail::g_mtx);
			if (!Detail::g_initialized)
			{
				if (errorOut) *errorOut = "4Glory backend not initialized";
				return false;
			}
			if (Detail::g_offlineOnlyLaunch || Detail::g_trainingModpackLaunch ||
			    ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
			{
				if (errorOut) *errorOut = "Offline-only launch cannot join online rooms";
				return false;
			}
			if (Detail::HasActiveUnfinishedRankedSetLocked())
			{
				Detail::EmitLog("[ForGlory:MM] Blocked RoomJoin while unfinished Ranked Bo3 set is active (matchId=" +
					Detail::g_rankedMatchId + ")");
				if (errorOut) *errorOut = "Ranked set in progress";
				return false;
			}
			Detail::ParseUserJsonFileLocked(false);
			std::string norm;
			if (!smash4_online::normalize_room_code(roomCode, norm))
			{
				if (errorOut) *errorOut = "Invalid room code";
			}
			else
			{
				Detail::g_searchMode = BrawlOnlineCore::SearchMode::Teams;
				Detail::g_activeDirectCode.clear();
				Detail::g_directAutoCreatePending = false;
				Detail::g_roomMatchStartRequested = false;
				Detail::g_ipcAutoStartRoomHost = false;
				if (!Detail::g_roomRejoin.IsArmedFor(norm))
					Detail::g_roomRejoin.Clear();
				Detail::g_handoverConsumed = false;
				Detail::g_hasStoredAssignment = false;
				Detail::g_hasStoredHandoverPlan = false;
				(void)Detail::g_mmSock.EnsureOpen();
				Detail::PrepareNatAndIpv6ForMmLocked(NatTraversal::kPreMmNatHeadstartMs);
				Detail::ConfigureMmClientLocked();
				{
					smash4_online::MatchmakingClientConfig rcfg = Detail::g_mmClient.config();
					rcfg.teams_enabled = false;
					rcfg.preferred_team_id = smash4_online::kMatchNoTeam;
					Detail::g_mmClient.configure(rcfg);
				}
				std::string err;
				if (!Detail::g_mmClient.join_room(norm, &err))
				{
					if (errorOut) *errorOut = err.empty() ? Detail::g_mmClient.last_error_notice() : err;
				}
				else
				{
					// Fail closed on guest join: SM4M RoomState does not yet convey host privacy, so never
					// advertise a joined room as public on Discord Rich Presence unless confirmed public.
					Detail::g_room.isPublic = false;
					Detail::g_room.visibility = BrawlOnlineCore::RoomVisibility::Private;
					Detail::g_room.friendsOnly = false;
					Detail::g_room.inviteOnly = false;
					Detail::InitRoomSlotsLocked(4u, false, norm);
					Detail::g_roomLobbySync.BeginPending(Detail::RoomLobbySyncState::PendingOp::Join, Detail::MonotonicNowMs());
					Detail::FlushAndPumpMmLocked();
					Detail::WriteGameStatusLocked(true);
					ok = true;
				}
			}
		}
		Detail::FlushPendingRankedPollCancelUnlocked();
		return ok;
	}

	bool RoomLeave()
	{
		Detail::ClosePersistentPreMatchRelay(/*sendDisconnectBurst=*/true);
		std::lock_guard lk(Detail::g_mtx);
		Detail::StopSpectateUploaderLocked(Detail::g_replayFramesRecorded, /*completed=*/false, /*sendStop=*/true);
		if (!Detail::g_initialized)
			return false;
		(void)Detail::g_mmClient.leave_room();
		Detail::FlushAndPumpMmLocked();
		Detail::g_roomMatchStartRequested = false;
		Detail::g_ipcAutoStartRoomHost = false;
		Detail::g_ipcExpectedMinPlayers = 2u;
		Detail::g_lastRoomPlayerCount = 0u;
		Detail::ResetRoomRosterStateLocked();
		Detail::g_roomRulesSync.ResetAll();
		Detail::g_roomRejoin.Clear();
		Detail::g_directAutoCreatePending = false;
		Detail::g_activeDirectCode.clear();
		Detail::g_mmTimingState.ClearLastRouterOpenerUsLocked();
		Detail::g_lastReportedSetGame = 0u;
		Detail::g_chatLines.clear();
		++Detail::g_chatSerial;
		const uint8_t sJoin = Detail::g_room.launcherJoinSeq;
		const uint8_t sCreate = Detail::g_room.launcherCreateSeq;
		const uint8_t sDirect = Detail::g_room.launcherDirectSeq;
		Detail::g_room = BrawlOnlineCore::RoomSnapshot{};
		Detail::g_room.slots.resize(4u);
		Detail::g_room.launcherJoinSeq = sJoin;
		Detail::g_room.launcherCreateSeq = sCreate;
		Detail::g_room.launcherDirectSeq = sDirect;
		Detail::WriteGameStatusLocked(true);
		return true;
	}

	bool RoomSetSlot(int slot0to7, bool open)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_room.inRoom || !Detail::g_room.isHost || slot0to7 < 0 || slot0to7 >= wiiunet::kMaxPlayers)
			return false;
		// Host cannot close their own slot (use Sit-Out instead).
		if (!open && slot0to7 == Detail::g_room.localSlot)
			return false;
		const size_t minSlots = std::max<size_t>(4u, static_cast<size_t>(slot0to7) + 1u);
		if (Detail::g_room.slots.size() < minSlots)
			Detail::g_room.slots.resize(minSlots);
		const uint8_t maxAllowed = static_cast<uint8_t>(wiiunet::kMaxPlayers);
		const bool wasOccupied = Detail::g_room.slots[static_cast<size_t>(slot0to7)].occupied;
		if (!open && wasOccupied && slot0to7 != Detail::g_room.localSlot)
		{
			// Closing an occupied remote slot routes through server-authoritative host kick.
			Detail::SendRoomMemberStateLocked(
				/*wantsRoster=*/true, /*force=*/true,
				smash4_online::RoomMemberAction::kKick, static_cast<uint8_t>(slot0to7));
			return true;
		}

		uint8_t minOccupiedCap = 2u;
		uint8_t occupiedCnt = 0u;
		uint8_t curOpenCap = 2u;
		for (size_t i = 0u; i < Detail::g_room.slots.size(); ++i)
		{
			if (Detail::g_room.slots[i].occupied)
			{
				++occupiedCnt;
				if (static_cast<uint8_t>(i + 1u) > minOccupiedCap)
					minOccupiedCap = static_cast<uint8_t>(i + 1u);
			}
			if (Detail::g_room.slots[i].open && static_cast<uint8_t>(i + 1u) > curOpenCap)
				curOpenCap = static_cast<uint8_t>(i + 1u);
		}
		if (occupiedCnt > minOccupiedCap)
			minOccupiedCap = occupiedCnt;
		uint8_t minFloor = std::min<uint8_t>(minOccupiedCap, maxAllowed);
		if (Detail::g_room.teams && (minFloor % 2u) != 0u)
			minFloor = std::min<uint8_t>(static_cast<uint8_t>(minFloor + 1u), maxAllowed);

		uint8_t desiredCap = curOpenCap;
		if (open)
		{
			// Opening slot K opens contiguous slots [0..K] so SM4M's contiguous max_players (2..8)
			// matches Room CSS slot visibility cleanly.
			desiredCap = std::max<uint8_t>(curOpenCap, static_cast<uint8_t>(slot0to7 + 1));
			if (Detail::g_room.teams && (desiredCap % 2u) != 0u)
				desiredCap = std::min<uint8_t>(static_cast<uint8_t>(desiredCap + 1u), maxAllowed);
		}
		else if (!(wasOccupied && slot0to7 < 2))
		{
			// Closing slot K shrinks contiguously to [0..K-1] without ever increasing capacity or
			// leaving non-contiguous slots vs mm's contiguous [0..max_players-1] contract.
			desiredCap = std::min<uint8_t>(curOpenCap, static_cast<uint8_t>(slot0to7));
			if (Detail::g_room.teams && (desiredCap % 2u) != 0u)
				desiredCap = (desiredCap > 2u) ? static_cast<uint8_t>(desiredCap - 1u) : 2u;
		}
		desiredCap = std::clamp<uint8_t>(desiredCap, minFloor, maxAllowed);
		if (Detail::g_room.teams && (desiredCap % 2u) != 0u)
			desiredCap = std::min<uint8_t>(static_cast<uint8_t>(desiredCap + 1u), maxAllowed);

		Detail::SyncHostContiguousOpenSlotsLocked(desiredCap);
		Detail::g_room.maxPlayers = desiredCap;
		Detail::g_hostDesiredRoomMaxPlayers = desiredCap;
		Detail::g_hostDesiredRoomMaxRetries = 0u;
		Detail::g_hostPreTeamsRoomMaxPlayers = 0u;
		Detail::g_lastRoomRosterCatchupReqMs = Detail::MonotonicNowMs();
		Detail::SendRoomMemberStateLocked(/*wantsRoster=*/true, /*force=*/true);
		if (Detail::g_initialized)
			Detail::WriteGameStatusLocked(true);
		return true;
	}

	bool RoomSetTeamsMode(BrawlOnlineCore::RoomTeamsMode mode)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_room.inRoom || !Detail::g_room.isHost)
			return false;
		const bool wasTeams = Detail::g_room.teams;
		Detail::g_room.teamsMode = mode;
		Detail::g_room.teams = (mode != BrawlOnlineCore::RoomTeamsMode::Ffa);
		Detail::g_room.teamColors = (mode == BrawlOnlineCore::RoomTeamsMode::Teams || mode == BrawlOnlineCore::RoomTeamsMode::RandomTeams);
		Detail::g_room.randomTeams = (mode == BrawlOnlineCore::RoomTeamsMode::RandomTeams || mode == BrawlOnlineCore::RoomTeamsMode::RainbowRandom);
		const uint8_t maxAllowed = static_cast<uint8_t>(wiiunet::kMaxPlayers);
		if (!wasTeams && Detail::g_room.teams)
		{
			uint8_t desiredCap = Detail::g_room.maxPlayers;
			if (desiredCap < 4u)
				desiredCap = std::min<uint8_t>(4u, maxAllowed);
			else if ((desiredCap % 2u) != 0u)
				desiredCap = std::min<uint8_t>(static_cast<uint8_t>(desiredCap + 1u), maxAllowed);
			if (Detail::g_room.maxPlayers != desiredCap)
			{
				Detail::g_hostPreTeamsRoomMaxPlayers = std::clamp<uint8_t>(Detail::g_room.maxPlayers, 2u, maxAllowed);
				const size_t needSlots = std::max<size_t>(4u, static_cast<size_t>(desiredCap));
				if (Detail::g_room.slots.size() < needSlots)
				{
					const size_t oldSz = Detail::g_room.slots.size();
					Detail::g_room.slots.resize(needSlots);
					for (size_t i = oldSz; i < needSlots; ++i)
						Detail::g_room.slots[i].team = static_cast<uint8_t>(i & 1u);
				}
				Detail::SyncHostContiguousOpenSlotsLocked(desiredCap);
				Detail::g_room.maxPlayers = desiredCap;
			}
			else
			{
				Detail::g_hostPreTeamsRoomMaxPlayers = 0u;
			}
			Detail::g_hostDesiredRoomMaxPlayers = desiredCap;
			Detail::g_hostDesiredRoomMaxRetries = 0u;
		}
		else if (Detail::g_room.teams)
		{
			uint8_t desiredCap = Detail::g_room.maxPlayers;
			if (desiredCap < 4u)
				desiredCap = std::min<uint8_t>(4u, maxAllowed);
			else if ((desiredCap % 2u) != 0u)
				desiredCap = std::min<uint8_t>(static_cast<uint8_t>(desiredCap + 1u), maxAllowed);
			if (Detail::g_room.maxPlayers != desiredCap)
			{
				const size_t needSlots = std::max<size_t>(4u, static_cast<size_t>(desiredCap));
				if (Detail::g_room.slots.size() < needSlots)
				{
					const size_t oldSz = Detail::g_room.slots.size();
					Detail::g_room.slots.resize(needSlots);
					for (size_t i = oldSz; i < needSlots; ++i)
						Detail::g_room.slots[i].team = static_cast<uint8_t>(i & 1u);
				}
				Detail::SyncHostContiguousOpenSlotsLocked(desiredCap);
				Detail::g_room.maxPlayers = desiredCap;
				Detail::g_hostDesiredRoomMaxPlayers = desiredCap;
				Detail::g_hostDesiredRoomMaxRetries = 0u;
			}
		}
		else if (wasTeams && !Detail::g_room.teams)
		{
			if (Detail::g_hostPreTeamsRoomMaxPlayers >= 2u)
			{
				uint8_t minOccupiedCap = 2u;
				uint8_t occupiedCnt = 0u;
				for (size_t i = 0u; i < Detail::g_room.slots.size(); ++i)
				{
					if (Detail::g_room.slots[i].occupied)
					{
						++occupiedCnt;
						if (static_cast<uint8_t>(i + 1u) > minOccupiedCap)
							minOccupiedCap = static_cast<uint8_t>(i + 1u);
					}
				}
				if (occupiedCnt > minOccupiedCap)
					minOccupiedCap = occupiedCnt;
				const uint8_t restoreCap = std::clamp<uint8_t>(
					std::max<uint8_t>(Detail::g_hostPreTeamsRoomMaxPlayers, minOccupiedCap),
					2u, maxAllowed);
				Detail::g_hostPreTeamsRoomMaxPlayers = 0u;
				Detail::SyncHostContiguousOpenSlotsLocked(restoreCap);
				Detail::g_room.maxPlayers = restoreCap;
				Detail::g_hostDesiredRoomMaxPlayers = restoreCap;
				Detail::g_hostDesiredRoomMaxRetries = 0u;
			}
		}
		Detail::g_lastRoomRosterCatchupReqMs = Detail::MonotonicNowMs();
		Detail::SendRoomMemberStateLocked(/*wantsRoster=*/true, /*force=*/true);
		Detail::BroadcastRoomRulesS4rrLocked();
		if (Detail::g_initialized)
			Detail::WriteGameStatusLocked(true);
		return true;
	}

	bool RoomSetTeams(bool teams)
	{
		return ForGloryOnline::CoreBackend::RoomSetTeamsMode(
			teams ? BrawlOnlineCore::RoomTeamsMode::Teams : BrawlOnlineCore::RoomTeamsMode::Ffa);
	}

	bool RoomSetVisibility(BrawlOnlineCore::RoomVisibility vis)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_room.inRoom || !Detail::g_room.isHost)
			return false;
		Detail::g_room.visibility = vis;
		Detail::g_room.isPublic = (vis == BrawlOnlineCore::RoomVisibility::Public);
		Detail::g_room.friendsOnly = (vis == BrawlOnlineCore::RoomVisibility::Friends);
		Detail::g_room.inviteOnly = (vis == BrawlOnlineCore::RoomVisibility::Invite);
		Detail::SendRoomMemberStateLocked(/*wantsRoster=*/true);
		if (Detail::g_initialized)
			Detail::WriteGameStatusLocked(true);
		return true;
	}

	bool RoomSetPublic(bool isPublic)
	{
		return ForGloryOnline::CoreBackend::RoomSetVisibility(
			isPublic ? BrawlOnlineCore::RoomVisibility::Public : BrawlOnlineCore::RoomVisibility::Private);
	}

	bool RoomSetTeamColor(uint8_t team0to2)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_room.inRoom || Detail::g_room.localSlot < 0 || Detail::g_room.localSlot >= wiiunet::kMaxPlayers)
			return false;
		const size_t minSlots = std::max<size_t>(4u, static_cast<size_t>(Detail::g_room.localSlot) + 1u);
		if (Detail::g_room.slots.size() < minSlots)
			Detail::g_room.slots.resize(minSlots);
		const uint8_t maxTeam = (Detail::g_room.teamsMode == BrawlOnlineCore::RoomTeamsMode::Teams ||
		                         Detail::g_room.teamsMode == BrawlOnlineCore::RoomTeamsMode::RandomTeams)
			? 1u : 2u;
		Detail::g_room.slots[Detail::g_room.localSlot].team =
			(maxTeam == 1u) ? static_cast<uint8_t>(team0to2 & 1u) : std::min<uint8_t>(team0to2, 2u);
		Detail::SendRoomMemberStateLocked(/*wantsRoster=*/true);
		return true;
	}

	bool RoomSetSitOut(int slot0to7, bool sitOut)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_room.inRoom || slot0to7 < 0 || slot0to7 >= wiiunet::kMaxPlayers)
			return false;
		const bool isAutoRotation = (Detail::g_room.rotationPolicy != 0u);
		if (!sitOut && !isAutoRotation && slot0to7 >= 4)
			return false;
		const size_t minSlots = std::max<size_t>(4u, static_cast<size_t>(slot0to7) + 1u);
		if (Detail::g_room.slots.size() < minSlots)
			Detail::g_room.slots.resize(minSlots);
		auto& sl = Detail::g_room.slots[static_cast<size_t>(slot0to7)];
		if (slot0to7 == Detail::g_room.localSlot)
		{
			sl.sittingOut = sitOut;
			Detail::g_roomOptimisticSlotMutationPending = true;
			if (sitOut)
			{
				sl.ready = false;
				Detail::g_roomLobbySync.localIntendedReady = false;
				Detail::g_roomMatchStartRequested = false;
				Detail::g_roomMatchStartRequestedAtMs = 0u;
				Detail::g_roomLobbySync.readyReconcileTxMs = 0u;
			}
			Detail::SendRoomMemberStateLocked(/*wantsRoster=*/true, /*force=*/true);
			return true;
		}
		if (!Detail::g_room.isHost)
			return false;
		sl.sittingOut = sitOut;
		Detail::g_roomOptimisticSlotMutationPending = true;
		if (sitOut)
			sl.ready = false;
		const auto action = sitOut
			? smash4_online::RoomMemberAction::kForceSitOutOn
			: smash4_online::RoomMemberAction::kForceSitOutOff;
		Detail::SendRoomMemberStateLocked(
			/*wantsRoster=*/true, /*force=*/true, action, static_cast<uint8_t>(slot0to7));
		return true;
	}

	bool RoomSetWatching(bool watching)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_room.inRoom || Detail::g_room.localSlot < 0 || Detail::g_room.localSlot >= wiiunet::kMaxPlayers)
			return false;
		const size_t minSlots = std::max<size_t>(4u, static_cast<size_t>(Detail::g_room.localSlot) + 1u);
		if (Detail::g_room.slots.size() < minSlots)
			Detail::g_room.slots.resize(minSlots);
		auto& sl = Detail::g_room.slots[static_cast<size_t>(Detail::g_room.localSlot)];
		sl.watching = watching;
		// Entering OR exiting RoomWatch must NEVER leave stale ready or startRequested latches!
		sl.ready = false;
		Detail::g_roomLobbySync.localIntendedReady = false;
		Detail::g_roomMatchStartRequested = false;
		Detail::g_roomMatchStartRequestedAtMs = 0u;
		Detail::g_roomLobbySync.readyReconcileTxMs = 0u;
		Detail::SendRoomMemberStateLocked(/*wantsRoster=*/true, /*force=*/true);
		return true;
	}

	bool RoomSetRotation(uint8_t rotationPolicy, uint8_t activeSeatCap, uint8_t maxWinStreak)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_room.inRoom || !Detail::g_room.isHost)
			return false;
		Detail::StagePendingRoomRotationConfigLocked(rotationPolicy, activeSeatCap, maxWinStreak);
		Detail::SendRoomRotationConfigLocked(
			/*applyConfig=*/true,
			Detail::g_roomRotation.pendingPolicy,
			Detail::g_roomRotation.pendingActiveSeatCap,
			Detail::g_roomRotation.pendingMaxWinStreak);
		Detail::BroadcastRoomRulesS4rrLocked();
		if (Detail::g_initialized)
			Detail::WriteGameStatusLocked(true);
		return true;
	}

	void RoomReportMatchOutcome(uint8_t outcomeKind,
	                            uint8_t winnerMask,
	                            uint8_t forfeiterMask,
	                            uint8_t winnerTeam,
	                            const std::array<uint8_t, 4>& placements)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_initialized || !Detail::g_room.inRoom || Detail::g_room.code.empty())
			return;
		if (Detail::g_searchMode == BrawlOnlineCore::SearchMode::Direct && !Detail::g_activeDirectCode.empty())
			return;
		uint64_t seed = Detail::g_roomRotation.lastMatchSessionSeed;
		if (seed == 0ull && Detail::g_hasStoredAssignment)
			seed = Detail::g_storedAssignment.effective_session_seed();
		if (seed == 0ull || Detail::g_clientId == 0ull)
			return;

		smash4_online::RoomMatchOutcomeWire pkt{};
		pkt.client_id = Detail::g_clientId;
		pkt.room_code = Detail::ToUpperAscii(Detail::g_room.code);
		pkt.match_session_seed = seed;
		pkt.outcome_kind = (outcomeKind <= static_cast<uint8_t>(smash4_online::RoomMatchOutcomeKind::kDisconnectForfeit))
			? static_cast<smash4_online::RoomMatchOutcomeKind>(outcomeKind)
			: smash4_online::RoomMatchOutcomeKind::kNormal;
		pkt.winner_mask = static_cast<uint8_t>(winnerMask & 0x0Fu);
		pkt.forfeiter_mask = static_cast<uint8_t>(forfeiterMask & 0x0Fu);
		pkt.winner_team = (winnerTeam <= 1u) ? winnerTeam : smash4_online::kMatchNoTeam;
		for (size_t i = 0u; i < 4u; ++i)
			pkt.placements[i] = (placements[i] < 4u) ? placements[i] : 0xFFu;
		pkt.has_account =
			Detail::g_userIdentity.present &&
			Detail::g_userIdentity.uuid_valid &&
			!Detail::g_userIdentity.play_key.empty() &&
			Detail::g_userIdentity.play_key.size() <= smash4_online::kPlayKeyWireMax;
		if (pkt.has_account)
		{
			pkt.uid = Detail::g_userIdentity.uuid;
			pkt.play_key = Detail::g_userIdentity.play_key;
		}
		Detail::g_roomRotation.pendingOutcome = pkt;
		Detail::g_roomRotation.hasPendingOutcome = true;
		Detail::g_roomRotation.outcomeRetryCount = 0u;
		Detail::g_roomRotation.lastOutcomeRetryMs = 0u;
		Detail::g_roomRotation.outcomeRosterSeqBaseline = Detail::g_lastRoomRosterSeq;
		(void)Detail::SendPendingRoomMatchOutcomeLocked(/*allowFireAndForget=*/true);
	}

	bool RoomKick(int slot0to7)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_room.inRoom || !Detail::g_room.isHost ||
		    slot0to7 < 0 || slot0to7 >= wiiunet::kMaxPlayers ||
		    slot0to7 == Detail::g_room.localSlot)
		{
			return false;
		}
		Detail::SendRoomMemberStateLocked(
			/*wantsRoster=*/true, /*force=*/true,
			smash4_online::RoomMemberAction::kKick, static_cast<uint8_t>(slot0to7));
		return true;
	}

	void RoomSetLocalLock(bool ready, uint32_t game, uint8_t fighterId, uint8_t costumeId, uint8_t /*stocks*/)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_room.inRoom || Detail::g_room.localSlot < 0 || Detail::g_room.localSlot >= wiiunet::kMaxPlayers)
			return;
		const size_t minSlots = std::max<size_t>(4u, static_cast<size_t>(Detail::g_room.localSlot) + 1u);
		if (Detail::g_room.slots.size() < minSlots)
			Detail::g_room.slots.resize(minSlots);
		auto& sl = Detail::g_room.slots[Detail::g_room.localSlot];
		const bool effReady = ready && !sl.sittingOut && !sl.watching && !Detail::g_room.joining;
		sl.ready = effReady;
		sl.fighterId = fighterId;
		sl.costumeId = costumeId;
		Detail::g_roomLobbySync.localIntendedReady = effReady;
		Detail::g_room.gameNumber = std::max<uint32_t>(1u, game);
		uint8_t occupiedCount = 0u;
		for (const auto& s : Detail::g_room.slots)
		{
			if (s.occupied)
				++occupiedCount;
		}
		const uint8_t effPlayers = std::max<uint8_t>(occupiedCount, Detail::g_mmClient.room_current_players());
		if (effReady && Detail::g_room.isHost && effPlayers >= 2u)
		{
			Detail::g_roomMatchStartRequested = true;
			Detail::g_roomMatchStartRequestedAtMs = Detail::MonotonicNowMs();
		}
		else if (!effReady)
		{
			Detail::g_roomMatchStartRequested = false;
			Detail::g_roomMatchStartRequestedAtMs = 0u;
			Detail::g_roomLobbySync.readyReconcileTxMs = 0u;
		}
		Detail::SendRoomMemberStateLocked(/*wantsRoster=*/true);
		if (effReady != Detail::g_roomLobbySync.serverConfirmedReady)
			Detail::g_roomLobbySync.readyReconcileTxMs = Detail::MonotonicNowMs();
	}

	void RoomSetScreen(uint8_t screen)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (Detail::g_roomScreen != screen)
		{
			Detail::g_roomScreen = screen;
			if (Detail::g_initialized)
			{
				Detail::TickPresenceHeartbeatLocked(false);
				Detail::WriteGameStatusLocked(true);
			}
		}
	}

	void RoomSetScene(const std::string& scene)
	{
		SetCurrentSceneName(scene);
	}

	bool RoomSetRules(const BrawlOnlineCore::RoomRulesSnapshot& rules)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_room.rules = rules;
		Detail::g_room.rules.valid = true;
		if (Detail::g_room.inRoom && Detail::g_room.isHost)
		{
			Detail::g_roomRulesSync.dirty = true;
			Detail::PublishHostRoomRulesLocked(/*force=*/false);
		}
		Detail::BroadcastRoomRulesS4rrLocked();
		return true;
	}

	bool RoomSetBestOf(uint8_t bestOf)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_room.ruleset.bestOf = bestOf;
		if (bestOf >= 3u)
		{
			Detail::g_room.set.bestOf = bestOf;
		}
		else
		{
			Detail::g_room.set = BrawlOnlineCore::RoomSetSnapshot{};
			Detail::g_lastReportedSetGame = 0u;
		}
		if (Detail::g_room.inRoom && Detail::g_room.isHost)
			Detail::g_roomRulesSync.dirty = true;
		Detail::BroadcastRoomRulesS4rrLocked();
		return true;
	}

	bool RoomSetFormat(const std::string& stageChoice, const std::vector<uint8_t>& strikes,
	                   uint8_t bans, bool dsr, bool alternateStages)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_room.ruleset.stageChoice = stageChoice;
		Detail::g_room.ruleset.strikes = strikes;
		Detail::g_room.ruleset.bans = bans;
		Detail::g_room.ruleset.dsr = dsr;
		Detail::g_room.ruleset.alternateStages = alternateStages;
		if (Detail::g_room.inRoom && Detail::g_room.isHost)
			Detail::g_roomRulesSync.dirty = true;
		Detail::BroadcastRoomRulesS4rrLocked();
		return true;
	}

	bool RoomSetStages(const std::vector<uint16_t>& starters, const std::vector<uint16_t>& counterpicks,
	                   const std::string& stageChoice)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_room.ruleset.starters = starters;
		Detail::g_room.ruleset.counterpicks = counterpicks;
		if (!stageChoice.empty())
			Detail::g_room.ruleset.stageChoice = stageChoice;
		if (Detail::g_room.inRoom && Detail::g_room.isHost)
			Detail::g_roomRulesSync.dirty = true;
		return true;
	}

	bool RoomSetStageExtras(const std::vector<uint16_t>& omegaStages,
	                        const std::vector<std::vector<uint8_t>>& linkedStages,
	                        bool hasExplicitStageExtras)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_room.ruleset.omegaStages = omegaStages;
		Detail::g_room.ruleset.linkedStages = linkedStages;
		Detail::g_room.ruleset.hasExplicitStageExtras = hasExplicitStageExtras;
		if (Detail::g_room.inRoom && Detail::g_room.isHost)
			Detail::g_roomRulesSync.dirty = true;
		return true;
	}

	bool RoomSetRuleset(const std::string& code)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (Detail::g_roomRulesetCatalog.empty())
			Detail::RefreshRoomRulesetCatalogLocked();
		const std::string norm = Detail::ToUpperAscii(code);
		Detail::g_room.ruleset.code = norm.empty() ? code : norm;
		for (const auto& def : Detail::g_roomRulesetCatalog)
		{
			if (Detail::ToUpperAscii(def.entry.code) == norm)
			{
				Detail::g_room.ruleset = def.ruleset;
				Detail::g_room.rules = def.rules;
				if (def.ruleset.bestOf >= 3u)
					Detail::g_room.set.bestOf = def.ruleset.bestOf;
				else
					Detail::g_room.set = BrawlOnlineCore::RoomSetSnapshot{};
				if (Detail::g_room.inRoom && Detail::g_room.isHost)
				{
					Detail::g_roomRulesSync.dirty = true;
					Detail::PublishHostRoomRulesLocked(/*force=*/false);
				}
				Detail::BroadcastRoomRulesS4rrLocked();
				return true;
			}
		}
		if (Detail::g_room.inRoom && Detail::g_room.isHost)
		{
			Detail::g_roomRulesSync.dirty = true;
			Detail::PublishHostRoomRulesLocked(/*force=*/false);
		}
		Detail::BroadcastRoomRulesS4rrLocked();
		return true;
	}

	bool RoomSetAction(bool resume)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_room.inRoom || !Detail::g_room.isHost || !Detail::g_room.set.active)
			return false;

		if (resume)
		{
			if (!Detail::g_room.set.paused || !Detail::g_room.set.canResume)
				return false;
			Detail::g_room.set.paused = false;
			Detail::g_room.set.canResume = false;
			Detail::g_room.set.waitingFor.clear();
			Detail::g_room.statusText = "Set resumed (Game " + std::to_string(Detail::g_room.set.game) + ")";
			const std::array<uint8_t, 4> payload{
				1u, // resume
				static_cast<uint8_t>(Detail::g_room.set.game & 0xFFu),
				Detail::g_room.set.score[0],
				Detail::g_room.set.score[1],
			};
			if (Detail::g_transport.IsConnected())
			{
				(void)Detail::g_transport.SendSetupAction(
					static_cast<uint8_t>(smash4_online::GameSetupActionKind::kReadyUp),
					0xFFu,
					payload,
					Detail::g_room.set.game);
			}
			Detail::FlushAndPumpMmLocked();
			Detail::WriteGameStatusLocked(true);
			return true;
		}

		// End / reset the active set cleanly and notify connected peer over SM4R/P2P.
		const uint32_t endedGame = Detail::g_room.set.game;
		Detail::g_room.set = BrawlOnlineCore::RoomSetSnapshot{};
		Detail::g_room.gameNumber = 1u;
		Detail::g_lastReportedSetGame = 0u;
		Detail::g_stage = {};
		Detail::g_roomMatchStartRequested = false;
		Detail::g_room.statusText = "Room " + Detail::g_room.code + " (set ended)";
		if (Detail::g_transport.IsConnected())
		{
			const std::array<uint8_t, 2> payload{ 0u, static_cast<uint8_t>(endedGame & 0xFFu) };
			(void)Detail::g_transport.SendSetupAction(
				static_cast<uint8_t>(smash4_online::GameSetupActionKind::kCancel),
				0xFFu,
				payload,
				endedGame);
		}
		Detail::FlushAndPumpMmLocked();
		Detail::WriteGameStatusLocked(true);
		return true;
	}

	void RoomRequestRulesetList()
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::RefreshRoomRulesetCatalogLocked();
	}

	std::vector<BrawlOnlineCore::RoomRulesetEntry> RoomGetRulesetList()
	{
		std::lock_guard lk(Detail::g_mtx);
		if (Detail::g_roomRulesetCatalog.empty())
			Detail::RefreshRoomRulesetCatalogLocked();
		std::vector<BrawlOnlineCore::RoomRulesetEntry> out;
		out.reserve(Detail::g_roomRulesetCatalog.size());
		for (const auto& def : Detail::g_roomRulesetCatalog)
			out.push_back(def.entry);
		return out;
	}

	void RoomReportSetGame(uint32_t setGame, uint8_t winnerSide, uint16_t stageId)
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_room.inRoom || winnerSide > 1u)
			return;
		const uint32_t effectiveGame = (setGame > 0u) ? setGame : std::max<uint32_t>(1u, Detail::g_room.set.game);
		if (Detail::g_room.set.finished || (Detail::g_lastReportedSetGame != 0u && effectiveGame <= Detail::g_lastReportedSetGame))
			return;

		Detail::EnsureRoomSetInitializedLocked();
		Detail::g_lastReportedSetGame = effectiveGame;
		Detail::g_room.set.paused = false;
		Detail::g_room.set.canResume = false;
		Detail::g_room.set.waitingFor.clear();
		++Detail::g_room.set.score[winnerSide];

		if (Detail::g_room.teamsMode != BrawlOnlineCore::RoomTeamsMode::Ffa)
		{
			bool anyTeamMatch = false;
			for (auto& sl : Detail::g_room.slots)
			{
				if (sl.occupied && sl.team == winnerSide)
				{
					++sl.wins;
					anyTeamMatch = true;
				}
			}
			if (!anyTeamMatch)
			{
				const size_t winSlot = Detail::g_room.set.sideSlots[winnerSide];
				if (winSlot < Detail::g_room.slots.size())
					++Detail::g_room.slots[winSlot].wins;
			}
		}
		else
		{
			const size_t winSlot = Detail::g_room.set.sideSlots[winnerSide];
			if (winSlot < Detail::g_room.slots.size())
				++Detail::g_room.slots[winSlot].wins;
		}

		const uint8_t bestOf = (Detail::g_room.set.bestOf >= 3u)
			? Detail::g_room.set.bestOf
			: Detail::g_room.ruleset.bestOf;
		Detail::g_room.set.bestOf = bestOf;
		const uint8_t winsNeeded = (bestOf >= 3u) ? static_cast<uint8_t>(bestOf / 2u + 1u) : 0u;
		if (winsNeeded > 0u && Detail::g_room.set.score[winnerSide] >= winsNeeded)
		{
			Detail::g_room.set.finished = true;
			Detail::g_room.set.winner = winnerSide;
			Detail::g_room.statusText = "Set complete (" +
				std::to_string(Detail::g_room.set.score[0]) + "-" +
				std::to_string(Detail::g_room.set.score[1]) + ")";
		}
		else
		{
			Detail::g_room.set.game = effectiveGame + 1u;
			Detail::g_room.gameNumber = Detail::g_room.set.game;
			Detail::g_room.statusText = "Set Game " + std::to_string(Detail::g_room.set.game) +
				" (" + std::to_string(Detail::g_room.set.score[0]) + "-" +
				std::to_string(Detail::g_room.set.score[1]) + ")";
		}

		const uint8_t stageWinnerArg =
			(Detail::g_stage.teamsPlan.valid && winnerSide < 2u)
				? Detail::g_stage.teamsPlan.captainSlot[winnerSide]
				: winnerSide;
		Detail::StageSetupOnGameResultLocked(stageWinnerArg, stageId);

		if (Detail::g_transport.IsConnected())
		{
			const std::array<uint8_t, 8> payload{
				1u,
				winnerSide,
				static_cast<uint8_t>(effectiveGame & 0xFFu),
				static_cast<uint8_t>((effectiveGame >> 8) & 0xFFu),
				static_cast<uint8_t>(stageId & 0xFFu),
				static_cast<uint8_t>((stageId >> 8) & 0xFFu),
				Detail::g_room.set.score[0],
				Detail::g_room.set.score[1],
			};
			(void)Detail::g_transport.SendSetupAction(
				static_cast<uint8_t>(smash4_online::GameSetupActionKind::kMatchResult),
				0xFFu,
				payload,
				effectiveGame);
		}
		Detail::WriteGameStatusLocked(true);
	}

	void RoomSetPausedStateForTest(bool active, bool paused, bool canResume, uint8_t bestOf, uint32_t game)
	{
		std::lock_guard lk(Detail::g_mtx);
		Detail::g_room.set.active = active;
		Detail::g_room.set.paused = paused;
		Detail::g_room.set.canResume = canResume;
		Detail::g_room.set.bestOf = bestOf;
		Detail::g_room.set.game = std::max<uint32_t>(1u, game);
		Detail::g_room.set.finished = false;
		Detail::g_room.set.winner = 0xFFu;
		Detail::g_lastReportedSetGame = 0u;
	}

	bool IsMmSocketOpenForTest()
	{
		std::lock_guard lk(Detail::g_mtx);
		return Detail::g_mmSock.IsOpen();
	}

	void GameAliveBeat()
	{
		{
			std::lock_guard lk(Detail::g_mtx);
			if (!Detail::g_initialized)
				return;
			Detail::FlushAndPumpMmLocked();
			Detail::PollJoinRoomIpcLocked(false);
			Detail::WriteGameStatusLocked(false);
			Detail::SpectatePumpOnceLocked(0ull);
		}
		Detail::MaybeReconfigureChatClientUnlocked();
	}

	void NotifyMatchSessionEnded()
	{
		Detail::ClosePersistentPreMatchRelay(/*sendDisconnectBurst=*/false);
		std::lock_guard lk(Detail::g_mtx);
		if (Detail::g_offlineOnlyLaunch || Detail::g_trainingModpackLaunch ||
		    ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
		{
			return;
		}
		// Set/session ended (leave opponent, unpair, final game of set, disconnect, or room match end):
		// send POST /v1/live/{id}/stop once so ended streams never linger as zombies.
		Detail::StopSpectateUploaderLocked(Detail::g_replayFramesRecorded, /*completed=*/true, /*sendStop=*/true);
		const bool keepRoom = Detail::g_room.inRoom && !Detail::g_room.code.empty();
		const std::string prevRoomCode = Detail::g_room.code;
		const bool prevIsHost = Detail::g_room.isHost;
		const uint32_t prevGameNum = Detail::g_room.gameNumber;
		const uint16_t prevSharedPort = Detail::g_sharedMmGameplayPort;
		const bool preserveRoomPort = NatTraversal::ShouldPreserveRoomUdpPortOnMatchEnd(
			keepRoom, prevSharedPort, Detail::g_transport.LastMatchSucceededOnDirect());
		Detail::g_netHost.disconnect_handover();
		Detail::g_transport.SetLocalAppBlob(nullptr, 0u);
		if (!keepRoom && Detail::g_initialized)
		{
			const auto mmSt = Detail::g_mmClient.state();
			bool sentLeave = false;
			if (mmSt == smash4_online::MatchmakingState::kInRoom)
				sentLeave = Detail::g_mmClient.leave_room();
			else if (mmSt == smash4_online::MatchmakingState::kQueuing)
				sentLeave = Detail::g_mmClient.cancel_queue();
			if (sentLeave)
			{
				const auto out = Detail::g_mmClient.poll_outbound_datagrams();
				for (const auto& dgram : out)
					(void)Detail::g_mmSock.SendDatagram(dgram.data(), dgram.size());
			}
		}
		Detail::g_mmClient.reset();
		Detail::g_searchAckWatchdog.Reset();
		Detail::g_searchAckTimedOut = false;
		Detail::g_searchAckRebindCount = 0u;
		Detail::g_lastSearchError.clear();
		Detail::g_hasStoredAssignment = false;
		Detail::g_hasStoredHandoverPlan = false;
		Detail::g_handoverConsumed = false;
		Detail::g_sharedMmGameplayPort = 0u;
		Detail::g_mmTimingState.ClearLastRouterOpenerUsLocked();
		Detail::g_lastRoomPlayerCount = 0u;
		Detail::ResetRoomRosterStateLocked();
		Detail::g_roomMatchStartRequested = false;
		Detail::g_ipcAutoStartRoomHost = false;
		Detail::g_ipcExpectedMinPlayers = 2u;
		Detail::g_directAutoCreatePending = false;
		Detail::g_activeDirectCode.clear();
		// Terminal return to CSS: clear active Ranked matchId so closing Cemu later on CSS
		// can never fire a stale penalized report-leave for an already-ended set (#269/#279).
		// Keep g_lastPendingRankedMatchId, g_rankedResultPollGen, g_rankedEndNotice, and
		// g_rankedRankInfo intact so pending /v1/ranked/result backoff polls continue cleanly
		// and CSS renders the settled ELO as soon as it arrives.
		Detail::g_rankedMatchId.clear();
		Detail::g_rankedGame1Live = false;
		Detail::g_rankedGame1LiveAtomic.store(false, std::memory_order_release);
		Detail::g_rankedGamesCompleted = 0u;
		Detail::g_rankedStartedAtMs = 0u;
		Detail::UnlinkActiveRankedSidecarLocked();
		if (Detail::g_initialized)
		{
			if (preserveRoomPort)
			{
				// Private Room runback after a healthy Direct match: keep the existing UPnP lease
				// and rebind SM4M onto the exact same local UDP port so symmetric/strict routers
				// never churn mappings between games. Fall back cleanly if the OS port is busy.
				Detail::g_mmSock.Close();
				(void)Detail::g_mmSock.EnsureOpenWithLocalPort(prevSharedPort);
				const uint16_t reboundPort = Detail::g_mmSock.LocalPort();
				if (reboundPort != prevSharedPort)
					NatTraversal::GlobalNatTraversal().UnmapUdpPort();
				if (reboundPort != 0u)
					Detail::g_sharedMmGameplayPort = reboundPort;
				NatTraversal::GlobalNatTraversal().EnsureProbe6Active(0u, reboundPort);
			}
			else
			{
				// Unmap the finished match's UDP port, reopen SM4M UDP on a fresh ephemeral port
				// for Game 2+, and re-arm SM46 IPv6 probing bound to that exact new shared v4 port.
				NatTraversal::GlobalNatTraversal().UnmapUdpPort();
				Detail::g_mmSock.Close();
				(void)Detail::g_mmSock.EnsureOpen();
				NatTraversal::GlobalNatTraversal().EnsureProbe6Active(0u, Detail::g_mmSock.LocalPort());
			}
		}
		if (keepRoom)
		{
			// Return cleanly to the same persistent room for rematches: clear ready flags
			// and re-join the existing SM4M room on mm.exe (server preserves the room across matches).
			Detail::g_room.inRoom = true;
			Detail::g_room.joining = false;
			Detail::g_room.code = prevRoomCode;
			Detail::g_room.isHost = prevIsHost;
			Detail::g_room.gameNumber = std::max<uint32_t>(1u, prevGameNum + 1u);
			// Reset completed/aborted set state so the next Bo3/Bo5/Bo7 set in this room
			// starts cleanly from Game 1 instead of staying stuck on set.finished == true.
			Detail::g_room.set = BrawlOnlineCore::RoomSetSnapshot{};
			if (Detail::g_room.ruleset.bestOf >= 3u)
				Detail::g_room.set.bestOf = Detail::g_room.ruleset.bestOf;
			Detail::g_lastReportedSetGame = 0u;
			for (auto& sl : Detail::g_room.slots)
			{
				sl.ready = false;
				sl.inGame = false;
			}
			Detail::g_room.statusText = "Room " + prevRoomCode;
			if (Detail::g_initialized)
			{
				Detail::PrepareNatAndIpv6ForMmLocked(NatTraversal::kPreMmNatHeadstartMs);
				Detail::ConfigureMmClientLocked();
				std::string rejoinErr;
				if (!Detail::g_mmClient.join_room(prevRoomCode, &rejoinErr))
				{
					Detail::EmitLog("Post-match room-back join failed for " + prevRoomCode +
						": " + rejoinErr + " -> scheduling 2s BACKOFF_ROOM auto-rejoin");
					if (Detail::g_roomRejoin.BeginRoomBackRetry(prevRoomCode, Detail::MonotonicNowMs()))
					{
						Detail::g_room.inRoom = true;
						Detail::g_room.joining = true;
						Detail::g_room.error = false;
						Detail::g_room.statusText = "Reconnecting to room " + prevRoomCode + "...";
					}
					else
					{
						Detail::g_roomRejoin.Clear();
						Detail::g_room.inRoom = false;
						Detail::g_room.joining = false;
						Detail::g_room.error = true;
						Detail::g_room.code.clear();
						Detail::g_room.statusText = rejoinErr.empty() ? "Failed to rejoin room" : rejoinErr;
					}
				}
				else
				{
					Detail::g_roomLobbySync.BeginPending(Detail::RoomLobbySyncState::PendingOp::Join, Detail::MonotonicNowMs());
					Detail::FlushAndPumpMmLocked();
				}
				Detail::WriteGameStatusLocked(true);
			}
		}
		else
		{
			Detail::g_roomRejoin.Clear();
			Detail::g_room.inRoom = false;
			Detail::g_room.joining = false;
			Detail::g_room.code.clear();
			Detail::g_room.statusText.clear();
			Detail::g_room.set = BrawlOnlineCore::RoomSetSnapshot{};
			Detail::g_chatLines.clear();
			++Detail::g_chatSerial;
			if (Detail::g_initialized)
			{
				Detail::ConfigureMmClientLocked();
				Detail::WriteGameStatusLocked(true);
			}
		}
	}

	void RoomNotifyReturnedToLobby()
	{
		std::lock_guard lk(Detail::g_mtx);
		if (!Detail::g_initialized || Detail::g_offlineOnlyLaunch || Detail::g_trainingModpackLaunch ||
		    ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess() ||
		    !Detail::g_room.inRoom || Detail::g_room.code.empty())
			return;
		if (Detail::g_searchMode == BrawlOnlineCore::SearchMode::Direct && !Detail::g_activeDirectCode.empty())
			return;
		// Critical race guard: if Game 2 MatchFound already arrived while exiting Results,
		// NEVER reset g_mmClient or drop the stored assignment!
		if (Detail::g_mmClient.state() == smash4_online::MatchmakingState::kMatchFound &&
		    Detail::g_hasStoredAssignment && !Detail::g_handoverConsumed)
		{
			return;
		}
		// Do not tear down or rejoin the room lobby mid-set while advancing between games
		// of an active Room Bo3/Bo5/Bo7 set (preserves handover & gameplay port for Game 2+).
		if (Detail::g_room.set.active && !Detail::g_room.set.finished &&
		    Detail::g_stage.active && !Detail::g_stage.setDone)
		{
			return;
		}

		bool localWasInGame = false;
		Detail::g_roomLobbySync.Reset();
		Detail::g_roomRulesSync.OnLobbyReset();
		Detail::g_roomMatchStartRequested = false;
		Detail::g_roomMatchStartRequestedAtMs = 0u;
		Detail::g_lastSentRoomMemberStateValid = false;
		if (Detail::g_handoverConsumed)
		{
			// The previous match's handover was already consumed and we are now back on Room CSS;
			// clear stale handover flags so SendRoomMemberStateLocked() can transmit Game 2+ packets.
			Detail::g_handoverConsumed = false;
			Detail::g_hasStoredAssignment = false;
			Detail::g_hasStoredHandoverPlan = false;
		}
		if (Detail::g_room.localSlot >= 0 &&
		    Detail::g_room.localSlot < static_cast<int>(Detail::g_room.slots.size()))
		{
			auto& localSl = Detail::g_room.slots[static_cast<size_t>(Detail::g_room.localSlot)];
			localWasInGame = localSl.inGame;
			localSl.ready = false;
			localSl.watching = false;
			localSl.inGame = false;
		}

		(void)Detail::g_mmSock.EnsureOpen();
		const bool confirmedInLobby =
			(Detail::g_mmClient.state() == smash4_online::MatchmakingState::kInRoom &&
			 Detail::g_mmClient.room_current_players() > 0u &&
			 !localWasInGame);
		if (!confirmedInLobby)
		{
			Detail::g_handoverConsumed = false;
			Detail::g_hasStoredAssignment = false;
			Detail::g_hasStoredHandoverPlan = false;
			Detail::g_sharedMmGameplayPort = 0u;
			Detail::PrepareNatAndIpv6ForMmLocked(NatTraversal::kPreMmNatHeadstartMs);
			Detail::ConfigureMmClientLocked();
			std::string rejoinErr;
			if (Detail::g_mmClient.join_room(Detail::g_room.code, &rejoinErr))
			{
				Detail::g_roomLobbySync.BeginPending(Detail::RoomLobbySyncState::PendingOp::Join, Detail::MonotonicNowMs());
				Detail::FlushAndPumpMmLocked();
			}
			else
			{
				if (!rejoinErr.empty())
					Detail::EmitLog("RoomNotifyReturnedToLobby room-back failed for " + Detail::g_room.code +
						": " + rejoinErr + " -> scheduling 2s BACKOFF_ROOM auto-rejoin");
				if (Detail::g_roomRejoin.BeginRoomBackRetry(Detail::g_room.code, Detail::MonotonicNowMs()))
				{
					Detail::g_room.joining = true;
					Detail::g_room.error = false;
					Detail::g_room.statusText = "Reconnecting to room " + Detail::g_room.code + "...";
				}
			}
		}
		else
		{
			Detail::SendRoomMemberStateLocked(/*wantsRoster=*/true, /*force=*/true);
		}
	}

	BrawlOnlineCore::RoomSnapshot GetRoomSnapshot()
	{
		BrawlOnlineCore::RoomSnapshot snap;
		{
			std::lock_guard lk(Detail::g_mtx);
			if (Detail::g_initialized)
			{
				Detail::PollJoinRoomIpcLocked(false);
				Detail::FlushAndPumpMmLocked();
				Detail::WriteGameStatusLocked(false);
			}
			snap = Detail::g_room;
		}
		Detail::MaybeReconfigureChatClientUnlocked();
		return snap;
	}
} // namespace ForGloryOnline::CoreBackend
