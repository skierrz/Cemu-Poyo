#include "Cafe/Online/Smash4/Smash4Internal.h"
#include "Cafe/Online/Smash4/Smash4OverlayUi.h"
#include "Cafe/Online/Smash4/Smash4Replay.h"
#include "Cafe/Online/Smash4/Smash4AudioRollback.h"
#include "Cafe/Online/Smash4/Smash4Spectate.h"
#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/Latte/Core/LatteAsyncCommands.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanShaderObs.h"
#include "Cafe/GraphicPack/GraphicPack2.h"
#include "Common/cpu_features.h"
#include "util/helpers/helpers.h"
#if BOOST_OS_LINUX
#include <sys/sysinfo.h>
#elif BOOST_OS_MACOS || BOOST_OS_BSD
#include <sys/sysctl.h>
#endif
#include "Cafe/Online/ForGlory/DesyncReportWriter.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Online/ForGlory/SlowPeerNotice.h"
#include "Cafe/Online/ForGlory/TerminateDiagnostics.h"
#if __has_include("Common/version.h")
#include "Common/version.h"
#endif
#include "Cafe/Online/Smash4/Smash4Theme.h"
#include "Cafe/Online/ForGlory/ForGloryOnlineChatUi.h"
#include "Cafe/TitleList/TitleList.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#include "Cafe/Rollback/RollbackNet.h"
#include "Cafe/OS/libs/nsyshid/GameCubeAdapter.h"
#include "config/CemuConfig.h"
#include "config/LaunchSettings.h"
#include "input/InputManager.h"
#include "input/api/Controller.h"
#include "input/api/GameCube/GameCubeControllerProvider.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/CoreBackendReplay.h"
#include "Cafe/Online/ForGlory/CoreBackendRoomWatch.h"
#include "Cafe/Online/ForGlory/CoreBackendSpectate.h"
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/ForGlory/ForGloryInputDisplayUi.h"
#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#include <wiiunet/smash4/crossplay_digest.h>
#endif

namespace Rollback
{
	void SetActiveLocalKpadChannel(uint32_t channel) noexcept;
}

namespace Smash4Online::Detail
{
	namespace
	{
		ForGloryOnline::Hygiene::DriveKeepAwake g_driveKeepAwake;
		std::atomic<bool> g_matchTelemetryPending{ false };
		std::atomic<bool> g_bootControllerReconnectDone{ false };
		std::mutex g_slowNoticeMtx;

		bool IsPhysicalGcUsbDisabledForResolver() noexcept
		{
			if (const char* e = std::getenv("CEMU_GC_ADAPTER"); e && e[0] == '0' && e[1] == '\0')
				return true;
			if (const char* e = std::getenv("SM4SHNET_GC_USB"); e && e[0] == '0' && e[1] == '\0')
				return true;
			return false;
		}

		uint8_t CollectConnectedPhysicalGcPortMask() noexcept
		{
			uint8_t mask = 0u;
#if defined(HAS_GAMECUBE) && HAS_GAMECUBE && defined(HAS_LIBUSB)
			if (!IsPhysicalGcUsbDisabledForResolver())
			{
				if (auto provBase = InputManager::instance().get_api_provider(InputAPI::GameCube))
				{
					auto prov = std::static_pointer_cast<GameCubeControllerProvider>(provBase);
					for (uint32 a = 0u; a < static_cast<uint32>(nsyshid::GameCubeAdapterDevice::kMaxSupportedAdapters); ++a)
					{
						if (!prov->is_connected(a))
							continue;
						for (uint32 p = 0u; p < static_cast<uint32>(GameCube::kNumPorts); ++p)
						{
							if (prov->device_connected(a, p))
								mask |= static_cast<uint8_t>(1u << (a * static_cast<uint32>(GameCube::kNumPorts) + p));
						}
					}
				}
			}
#endif
			return mask;
		}

		// One-shot post-MainWindow controller reconnect: heals SDL3 async-init startup races,
		// late-awake XInput/Delfinovin controllers, and DirectInput devices whose CemuCommonInit
		// connect() ran before MainWindow created a valid HWND. Never triggers GUI EventService.
		void TryReconnectDisconnectedMappedControllersOnce() noexcept
		{
			if (g_bootControllerReconnectDone.exchange(true, std::memory_order_acq_rel))
				return;
			auto& im = InputManager::instance();
			for (size_t i = 0u; i < InputManager::kMaxController; ++i)
			{
				auto emu = im.get_controller(i);
				if (!emu)
					continue;
				for (const auto& dev : emu->get_controllers())
				{
					if (!dev || dev->is_connected())
						continue;
					const InputAPI::Type api = dev->api();
					if (api == InputAPI::SDLController ||
					    api == InputAPI::XInput ||
					    api == InputAPI::DirectInput)
					{
						(void)dev->connect();
					}
				}
			}
		}
		ForGloryOnline::SlowPeerNoticeTracker g_slowNoticeTracker;

		void ResetSlowPeerNotices() noexcept
		{
			std::lock_guard slk(g_slowNoticeMtx);
			g_slowNoticeTracker.Reset();
		}

		// Cohesive per-match desync replay & sub-digest diagnostic tracking (protected by g_mtx).
		struct MatchDesyncTrackingState
		{
			bool replayPending = false;
			uint8_t replayStageForm = 0u;
			bool replayActiveForCurrentLaunch = false;
			bool hasDesyncFrame = false;
			uint32_t desyncFrame = 0u;
			bool diagSent = false;
			bool diagRetrySent = false;
			bool hasDigestMask = false;
			uint32_t digestMismatchMask = 0u;
			bool sidecarWritten = false;
			bool sidecarHasRemoteDigest = false;
			ForGloryOnline::DesyncReport::DesyncReportPayload cachedSidecar{};

			void ResetPerGameDiagnostics() noexcept
			{
				hasDesyncFrame = false;
				desyncFrame = 0u;
				diagSent = false;
				diagRetrySent = false;
				hasDigestMask = false;
				digestMismatchMask = 0u;
				sidecarWritten = false;
				sidecarHasRemoteDigest = false;
				cachedSidecar = {};
			}

			void ResetAll() noexcept
			{
				replayPending = false;
				replayStageForm = 0u;
				replayActiveForCurrentLaunch = false;
				ResetPerGameDiagnostics();
			}
		};

		MatchDesyncTrackingState g_desyncTrack{};

		std::filesystem::path ResolveForegroundGameKeepAwakePath() noexcept
		{
			const TitleId tid = CafeSystem::GetForegroundTitleId();
			if (tid != 0u)
			{
				TitleInfo ti{};
				if (CafeTitleList::GetFirstByTitleId(tid, ti) && ti.IsValid())
				{
					const fs::path p = ti.GetPath();
					if (!p.empty())
						return p;
				}
			}
			if (const auto loadFile = LaunchSettings::GetLoadFile(); loadFile.has_value() && !loadFile->empty())
				return *loadFile;
			return {};
		}

		void StartMatchDriveKeepAwake() noexcept
		{
			const std::filesystem::path target = ResolveForegroundGameKeepAwakePath();
			if (target.empty())
				return;
			(void)g_driveKeepAwake.Start(
				target,
				ForGloryOnline::Hygiene::kDriveKeepAwakeDefaultIntervalMs,
				[](const std::string& msg) {
					cemuLog_log(LogType::Force, "{}", msg);
				});
		}

		void StopMatchDriveKeepAwake() noexcept
		{
			g_driveKeepAwake.Stop();
		}

		const char* ResolveCemuBuildTag() noexcept
		{
#if defined(BUILD_VERSION_STRING)
			return BUILD_VERSION_STRING;
#else
			return "unknown";
#endif
		}

		void FillDigestSummaryFromTransportSnapshot(
			const ForGloryOnline::CoreBackend::TransportDesyncSnapshot& snap,
			Rollback::DesyncDigestV2Summary& out) noexcept
		{
			out = Rollback::DesyncDigestV2Summary{};
			out.frame = snap.localDigestFrame;
			out.rngCrc = snap.localRngCrc;
			out.globalCrc = snap.localGlobalCrc;
			out.fighterCrcs = snap.localFighterCrcs;
			out.f0Crc = snap.localFighterCrcs[0];
			out.f1Crc = snap.localFighterCrcs[1];
			out.fighterSubCrc16 = snap.localFighterSubCrc16;
			out.slotCount = std::clamp<uint8_t>(snap.localSlotCount, 2u, 8u);
			out.hasExtendedSlots = true;
			out.hasSubFields = snap.hasLocalFighterSubFields;
			out.valid = true;
		}

		void WriteDesyncReportSidecarForActiveMatch(bool isEnrichmentUpdate) noexcept
		{
#if defined(ENABLE_4GLORY_PLUGIN)
			if (!IsForGloryMode())
				return;

			std::string onlineDir;
			std::string baseMatchId;
			uint32_t gameNum = 1u;
			uint64_t matchSeed = 0u;
			bool rankedMode = false;
			bool inRoom = false;
			bool inTwos = false;
			BrawlOnlineCore::SearchMode searchMode = BrawlOnlineCore::SearchMode::Unranked;
			bool teamBattle = false;
			uint16_t stageIdNow = 0u;
			uint8_t stageFormNow = 0u;
			int localSlot = 0;
			int activePlayers = 2;
			std::array<PlayerSetup, 8> setupPlayers{};
			bool hasDesyncFrame = false;
			uint32_t desyncFrameNow = 0u;
			bool hasDigestMask = false;
			uint32_t digestMaskNow = 0u;
			bool alreadyWritten = false;
			bool alreadyHasRemote = false;
			ForGloryOnline::DesyncReport::PreFrame0ForensicsView preFrame0ForensicsSnap{};
			MatchSetup setupSnap{};
			ForGloryOnline::DesyncReport::DesyncReportPayload payload{};
			{
				std::lock_guard lk(g_mtx);
				if (g_desyncTrack.sidecarWritten && (!isEnrichmentUpdate || g_desyncTrack.sidecarHasRemoteDigest))
					return;
				onlineDir = g_onlineDir;
				alreadyWritten = g_desyncTrack.sidecarWritten;
				alreadyHasRemote = g_desyncTrack.sidecarHasRemoteDigest;
				if (alreadyWritten)
					payload = g_desyncTrack.cachedSidecar;
				preFrame0ForensicsSnap = g_preFrame0Forensics;
				setupSnap = g_activeSetup;
				baseMatchId = g_activeHandover.matchId;
				gameNum = std::max<uint32_t>(1u, g_activeGameNumber);
				matchSeed = g_activeSetup.matchSeed;
				rankedMode = g_activeSetup.rankedMode;
				inRoom = g_inRoomSessionMode;
				inTwos = g_inTwosPartyMode;
				searchMode = g_hasActiveHandover ? g_activeHandover.mode : g_activeSearchMode;
				teamBattle = g_activeSetup.teamBattle;
				stageIdNow = g_activeSetup.stageId;
				stageFormNow = (g_activeSetup.stageForm != 0u) ? 1u : 0u;
				setupPlayers = g_activeSetup.players;
				if (g_hasActiveHandover)
					localSlot = std::clamp<int>(g_activeHandover.localSlot, 0, 7);
				int cnt = 0;
				for (const auto& ps : g_activeSetup.players)
				{
					if (ps.active)
						++cnt;
				}
				activePlayers = std::max(2, cnt);
				hasDesyncFrame = g_desyncTrack.hasDesyncFrame;
				desyncFrameNow = g_desyncTrack.desyncFrame;
				hasDigestMask = g_desyncTrack.hasDigestMask;
				digestMaskNow = g_desyncTrack.digestMismatchMask;
			}

			if (onlineDir.empty())
				return;

			const auto netHud = Rollback::GetNetHudMetrics();
			int32_t targetFrame = hasDesyncFrame ? static_cast<int32_t>(desyncFrameNow) : -1;
			int32_t wiiuFrame = -1;
			if (Rollback::GetLastWiiuNetDesyncFrame(wiiuFrame) && wiiuFrame >= 0)
				targetFrame = wiiuFrame;
			if (targetFrame < 0)
				targetFrame = static_cast<int32_t>(std::min<uint64_t>(netHud.simFrame, 10000000u));

			ForGloryOnline::CoreBackend::TransportDesyncSnapshot snap{};
			const bool hasSnap = ForGloryOnline::CoreBackend::CaptureTransportDesyncSnapshot(targetFrame, snap);
			if (hasSnap && snap.hasDesyncInfo && snap.desyncFrame >= 0 && !alreadyWritten)
				targetFrame = snap.desyncFrame;

			Rollback::DesyncDigestV2Summary localDig{};
			bool hasLocalSummary = false;
			if (hasSnap && snap.hasLocalDigest)
			{
				FillDigestSummaryFromTransportSnapshot(snap, localDig);
				hasLocalSummary = true;
			}
			else
			{
				hasLocalSummary = LookupLocalCrossplayDigest(targetFrame, localDig);
			}

			int32_t targetPeerSlot = (hasSnap && snap.hasDesyncInfo) ? snap.peerSlot : -1;
			if (targetPeerSlot < 0)
				(void)Rollback::GetLastWiiuNetDesyncPeerSlot(targetPeerSlot);

			Rollback::DesyncDigestV2Summary remoteDig{};
			const bool hasRemoteSummary = (targetPeerSlot >= 0)
				? Rollback::GetLastWiiuNetRemoteDesyncDigestForPeer(targetPeerSlot, remoteDig)
				: Rollback::GetLastWiiuNetRemoteDesyncDigest(remoteDig);
			if (hasRemoteSummary && (!hasLocalSummary || localDig.frame != remoteDig.frame))
			{
				ForGloryOnline::CoreBackend::TransportDesyncSnapshot remSnap{};
				if (ForGloryOnline::CoreBackend::CaptureTransportDesyncSnapshot(remoteDig.frame, remSnap) &&
				    remSnap.hasLocalDigest)
				{
					snap = remSnap;
					FillDigestSummaryFromTransportSnapshot(remSnap, localDig);
					hasLocalSummary = true;
				}
				else if (LookupLocalCrossplayDigest(remoteDig.frame, localDig))
				{
					hasLocalSummary = true;
				}
			}

			if (!hasDigestMask && hasLocalSummary && hasRemoteSummary && localDig.frame == remoteDig.frame)
			{
				hasDigestMask = true;
				digestMaskNow = Rollback::ComputeCrossplayDigestMismatchMask(localDig, remoteDig);
			}

			if (!alreadyWritten)
			{
				payload = ForGloryOnline::DesyncReport::DesyncReportPayload{};
				payload.cemuBuild = ResolveCemuBuildTag();
				payload.timestampUtc = ForGloryOnline::DesyncReport::FormatUtcIso8601Now();
				payload.matchId = ForGloryOnline::CoreBackend::BuildMatchTelemetryMatchId(baseMatchId, gameNum, matchSeed);
				payload.mode = ResolveMatchTelemetryMode(rankedMode, inRoom, inTwos, searchMode, teamBattle, activePlayers);
				payload.modHash = ForGloryOnline::CoreBackend::FormatMatchTelemetryModHash(
					ForGloryOnline::CoreBackend::GetActiveManifestSha256());
				payload.activeModName = ForGloryOnline::CoreBackend::GetActiveModName();
				payload.desyncFrame = std::max<int32_t>(0, targetFrame);
				payload.confirmedFrame = hasSnap ? snap.confirmedFrame : -1;
				payload.stageId = stageIdNow;
				payload.stageForm = stageFormNow;
				payload.seed = matchSeed;
				const uint8_t gcMaskSnap = g_gcSlotMask.load(std::memory_order_acquire);
				payload.hasSetupKey = true;
				payload.setupKey = ComputeMatchSetupKey(setupSnap, gcMaskSnap);
				payload.hasGcSlotMask = true;
				payload.gcSlotMask = gcMaskSnap;
				{
					uint8_t rStyle = 1u;
					uint8_t rDmgRatio = 10u;
					uint8_t rItemFreq = 0u;
					bool rScoreDisp = false;
					bool rDmgGauge = true;
					bool rPause = setupSnap.pauseEnabled;
					(void)GetRoomRuleOverridesForMatch(rStyle, rDmgRatio, rItemFreq, rScoreDisp, rDmgGauge, rPause);
					const EffectiveHandicapPolicy rHcPol = GetActiveOnlineHandicapPolicy();
					payload.hasRulesSummary = true;
					payload.rulesSummary.style = rStyle;
					payload.rulesSummary.damageRatio = rDmgRatio;
					payload.rulesSummary.itemFrequency = rItemFreq;
					payload.rulesSummary.handicapMode = rHcPol.handicapMode;
					payload.rulesSummary.teamAttack = setupSnap.teamAttack;
					payload.rulesSummary.pauseEnabled = rPause;
					payload.rulesSummary.customSpecialsEnabled = setupSnap.customSpecialsEnabled;
				}

				const int effLocalSlot = hasSnap ? snap.localSlot : localSlot;
				const int effNumPlayers = hasSnap ? snap.numPlayers : activePlayers;
				const bool inMelee = g_inMeleeScene.load(std::memory_order_acquire);
				for (int s = 0; s < 8; ++s)
				{
					const auto& ps = setupPlayers[static_cast<size_t>(s)];
					if (!ps.active)
						continue;
					ForGloryOnline::DesyncReport::PlayerSidecarView pv{};
					pv.slot = s;
					pv.isLocal = (s == effLocalSlot);
					pv.isCpu = ps.isCpu;
					pv.fighterId = ps.fighterId;
					pv.costumeId = ps.costumeId;
					pv.teamId = ps.teamId;
					pv.handicapIdx = ps.handicapIdx;
					pv.hasPadInfo = true;
					pv.padSlot = ps.padSlot;
					pv.padType = ps.padType;
					pv.hasKeyConfig = ps.hasKeyConfig;
					pv.keyConfigCrc32 = ps.hasKeyConfig ? Crc32Bytes(ps.keyConfig.data(), ps.keyConfig.size()) : 0u;
					// Safe read-only stocks & percent using the verified CrossplayDigestV2 USA v304 layout.
					if (inMelee)
					{
						const uint32_t portBase = wiiunet::smash4::kMatchResultPortsBase +
							static_cast<uint32_t>(s) * wiiunet::smash4::kMatchResultPortStride;
						if (memory_isAddressRangeAccessible(portBase + wiiunet::smash4::kMatchResultStocksOff, 1u))
						{
							const uint8_t st = ReadU8(portBase + wiiunet::smash4::kMatchResultStocksOff);
							if (st <= 99u)
							{
								pv.hasStocks = true;
								pv.stocks = static_cast<int32_t>(st);
							}
						}
						if (memory_isAddressRangeAccessible(wiiunet::smash4::kFighterManagerPtrAddr, 4u))
						{
							const uint32_t fmPtr = ReadBE32(wiiunet::smash4::kFighterManagerPtrAddr);
							const uint32_t entryOff = wiiunet::smash4::kFmEntriesOff + static_cast<uint32_t>(s) * 4u;
							if (wiiunet::smash4::valid_mem2_ptr(fmPtr) &&
							    memory_isAddressRangeAccessible(fmPtr + entryOff, 4u))
							{
								const uint32_t entryPtr = ReadBE32(fmPtr + entryOff);
								if (wiiunet::smash4::valid_mem2_ptr(entryPtr) &&
								    memory_isAddressRangeAccessible(entryPtr + wiiunet::smash4::kEntryDamageOff, 4u))
								{
									const uint32_t dmgBits = ReadBE32(entryPtr + wiiunet::smash4::kEntryDamageOff);
									float dmg = 0.0f;
									std::memcpy(&dmg, &dmgBits, sizeof(dmg));
									if (std::isfinite(dmg) && dmg >= 0.0f && dmg <= 999.9f)
									{
										pv.hasPercent = true;
										pv.percent = static_cast<double>(dmg);
									}
								}
							}
						}
					}
					payload.players.push_back(pv);
				}

				payload.rollbackStats.rollbacks = netHud.rollbacksTriggered;
				payload.rollbackStats.maxDepth = netHud.maxRollbackDepth;
				payload.rollbackStats.avgDepthX100 = ComputeAvgRollbackDepthX100(
					netHud.rollbacksTriggered, netHud.rollbackFramesTotal);
				payload.rollbackStats.stalls = netHud.stallWaits;
				payload.rollbackStats.delayFrames = std::max(0, netHud.inputDelay);
				payload.rollbackStats.rttMs = std::max(0, netHud.avgPingMs);
				payload.rollbackStats.jitterMs = (std::isfinite(netHud.jitterMs) && netHud.jitterMs > 0.0f)
					? static_cast<int32_t>(std::lround(netHud.jitterMs))
					: 0;
				payload.rollbackStats.route = ForGloryOnline::CoreBackend::NormalizeMatchTelemetryRoute(netHud.route);
				payload.rollbackStats.switchedToDirect = netHud.switchedToDirect;
				payload.rollbackStats.framesPlayed = (netHud.framesPlayed > 0u) ? netHud.framesPlayed : netHud.simFrame;

				// Always attach pre-Frame-0 PRNG & boot forensics so any future RNG desync
				// captures console language, BaseSnapshot bootFrame, offline-3D history,
				// BattleInfo+0x18DC, StageManager+0x100, BattleMode, and PRE-reseed PRNG states.
				preFrame0ForensicsSnap.available = true;
				preFrame0ForensicsSnap.consoleLanguage =
					static_cast<uint32_t>(GetConfig().console_language.GetValue());
				preFrame0ForensicsSnap.consoleLanguagePinned =
					GetConfig().console_language_online_pinned;
				preFrame0ForensicsSnap.baseSnapshotBootFrame =
					g_baseSnapshotBootFrame.load(std::memory_order_acquire);
				preFrame0ForensicsSnap.visitedOffline3dBeforeBaseSnapshot =
					g_visitedOffline3dBeforeBaseSnapshot.load(std::memory_order_acquire);
				payload.preFrame0Forensics = preFrame0ForensicsSnap;

				if (hasSnap && !snap.recentInputs.empty())
				{
					int primaryRemoteSlot = -1;
					if (snap.hasDesyncInfo && snap.peerSlot >= 0 && snap.peerSlot < effNumPlayers && snap.peerSlot != effLocalSlot)
					{
						primaryRemoteSlot = snap.peerSlot;
					}
					else
					{
						for (int s = 0; s < effNumPlayers && s < 8; ++s)
						{
							if (s != effLocalSlot)
							{
								primaryRemoteSlot = s;
								break;
							}
						}
					}
					payload.recentInputs.reserve(snap.recentInputs.size());
					for (const auto& rf : snap.recentInputs)
					{
						ForGloryOnline::DesyncReport::RecentInputFrameView iv{};
						iv.frame = rf.frame;
						iv.hasInputCrc = rf.hasInputCrc;
						iv.inputCrc = rf.inputCrc;
						iv.slotCount = rf.numSlots;
						iv.slotButtons = rf.buttons;
						iv.localButtons = (effLocalSlot >= 0 && effLocalSlot < 8)
							? rf.buttons[static_cast<size_t>(effLocalSlot)]
							: 0u;
						iv.remoteButtons = (primaryRemoteSlot >= 0 && primaryRemoteSlot < 8)
							? rf.buttons[static_cast<size_t>(primaryRemoteSlot)]
							: 0u;
						payload.recentInputs.push_back(iv);
					}
				}
			}

			// Always refresh/merge local & remote CrossplayDigestV2 fields + mismatch mask.
			if (hasSnap && snap.hasDesyncInfo)
			{
				payload.localDigest.available = true;
				if (payload.localDigest.frame < 0)
					payload.localDigest.frame = snap.desyncFrame;
				payload.localDigest.hasStateHash = true;
				payload.localDigest.stateHash = snap.localStateHash;
				payload.localDigest.hasGameplayCrc = true;
				payload.localDigest.gameplayCrc = snap.localGameplayCrc;

				payload.remoteDigest.available = true;
				if (payload.remoteDigest.frame < 0)
					payload.remoteDigest.frame = snap.desyncFrame;
				payload.remoteDigest.peerSlot = snap.peerSlot;
				payload.remoteDigest.hasStateHash = true;
				payload.remoteDigest.stateHash = snap.remoteStateHash;
				payload.remoteDigest.hasGameplayCrc = true;
				payload.remoteDigest.gameplayCrc = snap.remoteGameplayCrc;
			}
			if (hasSnap && snap.hasLocalDigest)
			{
				payload.localDigest.available = true;
				payload.localDigest.frame = snap.localDigestFrame;
				payload.localDigest.hasStateHash = true;
				payload.localDigest.stateHash = snap.localCombinedXxh64;
				payload.localDigest.hasGameplayCrc = true;
				payload.localDigest.gameplayCrc = snap.localDigestGameplayCrc;
				payload.localDigest.hasSubDigests = true;
				payload.localDigest.hasExtendedSlots = true;
				payload.localDigest.rngCrc = snap.localRngCrc;
				payload.localDigest.globalCrc = snap.localGlobalCrc;
				payload.localDigest.fighterCrcs = snap.localFighterCrcs;
				payload.localDigest.slotCount = snap.localSlotCount;
				payload.localDigest.activeFighterMask = snap.localActiveFighterMask;
			}
			else if (hasLocalSummary && !payload.localDigest.hasSubDigests)
			{
				payload.localDigest.available = true;
				payload.localDigest.frame = localDig.frame;
				payload.localDigest.hasSubDigests = true;
				payload.localDigest.hasExtendedSlots = localDig.hasExtendedSlots;
				payload.localDigest.rngCrc = localDig.rngCrc;
				payload.localDigest.globalCrc = localDig.globalCrc;
				payload.localDigest.fighterCrcs = localDig.fighterCrcs;
				payload.localDigest.fighterCrcs[0] = localDig.f0Crc;
				payload.localDigest.fighterCrcs[1] = localDig.f1Crc;
				payload.localDigest.slotCount = localDig.slotCount;
			}

			if (hasRemoteSummary)
			{
				payload.remoteDigest.available = true;
				payload.remoteDigest.frame = remoteDig.frame;
				if (remoteDig.peerSlot >= 0)
					payload.remoteDigest.peerSlot = remoteDig.peerSlot;
				payload.remoteDigest.hasSubDigests = true;
				payload.remoteDigest.hasExtendedSlots = remoteDig.hasExtendedSlots;
				payload.remoteDigest.rngCrc = remoteDig.rngCrc;
				payload.remoteDigest.globalCrc = remoteDig.globalCrc;
				payload.remoteDigest.fighterCrcs = remoteDig.fighterCrcs;
				payload.remoteDigest.fighterCrcs[0] = remoteDig.f0Crc;
				payload.remoteDigest.fighterCrcs[1] = remoteDig.f1Crc;
				payload.remoteDigest.slotCount = remoteDig.slotCount;
			}

			if (hasLocalSummary && hasRemoteSummary && localDig.frame == remoteDig.frame &&
			    localDig.hasSubFields && remoteDig.hasSubFields)
			{
				payload.fighterSubFieldDiffs.clear();
				const uint32_t effMask = hasDigestMask
					? digestMaskNow
					: Rollback::ComputeCrossplayDigestMismatchMask(localDig, remoteDig);
				for (uint8_t s = 0u; s < 8u; ++s)
				{
					if ((effMask & (1u << (static_cast<uint32_t>(s) + 2u))) == 0u)
						continue;
					const uint8_t sm = Rollback::ComputeFighterSubFieldMismatchMask(localDig, remoteDig, s);
					if (sm != 0u)
						payload.fighterSubFieldDiffs.push_back({ static_cast<int32_t>(s), sm });
				}
			}

			if (hasDigestMask)
			{
				payload.hasDigestMismatchMask = true;
				payload.digestMismatchMask = digestMaskNow;
			}

			if (alreadyWritten && (!payload.remoteDigest.hasSubDigests && !payload.hasDigestMismatchMask))
				return;

			std::filesystem::path writtenPath;
			if (ForGloryOnline::DesyncReport::WriteDesyncReportSidecar(onlineDir, payload, &writtenPath))
			{
				{
					std::lock_guard lk(g_mtx);
					g_desyncTrack.sidecarWritten = true;
					g_desyncTrack.sidecarHasRemoteDigest = payload.remoteDigest.hasSubDigests || payload.hasDigestMismatchMask;
					g_desyncTrack.cachedSidecar = payload;
				}
				cemuLog_log(LogType::Force,
					"[Smash4Online] {} desync sidecar {} (frame={} mask={})",
					alreadyWritten ? "Updated" : "Wrote",
					writtenPath.filename().string(),
					payload.desyncFrame,
					payload.hasDigestMismatchMask ? static_cast<int>(payload.digestMismatchMask) : -1);
			}
#else
			(void)isEnrichmentUpdate;
#endif
		}

		uint32_t QueryTotalSystemRamGbCached() noexcept
		{
			static uint32_t s_ramGb = []() noexcept -> uint32_t {
				uint64_t totalBytes = 0ull;
#if BOOST_OS_WINDOWS
				MEMORYSTATUSEX statex{};
				statex.dwLength = sizeof(statex);
				if (::GlobalMemoryStatusEx(&statex))
					totalBytes = static_cast<uint64_t>(statex.ullTotalPhys);
#elif BOOST_OS_LINUX
				struct sysinfo info{};
				if (::sysinfo(&info) == 0)
					totalBytes = static_cast<uint64_t>(info.totalram) * static_cast<uint64_t>(info.mem_unit);
#elif BOOST_OS_MACOS
				int64_t totalRam = 0;
				size_t size = sizeof(totalRam);
				if (::sysctlbyname("hw.memsize", &totalRam, &size, nullptr, 0) == 0 && totalRam > 0)
					totalBytes = static_cast<uint64_t>(totalRam);
#elif BOOST_OS_BSD
				int64_t totalRam = 0;
				size_t size = sizeof(totalRam);
				if (::sysctlbyname("hw.physmem", &totalRam, &size, nullptr, 0) == 0 && totalRam > 0)
					totalBytes = static_cast<uint64_t>(totalRam);
#endif
				if (totalBytes == 0ull)
					return 0u;
				const uint64_t roundedGb = (totalBytes + (1ull << 29)) >> 30;
				return static_cast<uint32_t>(std::clamp<uint64_t>(roundedGb, 1ull, 16384ull));
			}();
			return s_ramGb;
		}

		std::string CollectActivePerfModeForTelemetry()
		{
			std::vector<std::pair<std::string, std::string>> activePacks;
			const auto& packs = GraphicPack2::GetActiveGraphicPacks();
			activePacks.reserve(packs.size());
			for (const auto& gp : packs)
			{
				if (!gp)
					continue;
				std::string preset = gp->GetActivePreset("Resolution");
				if (preset.empty())
				{
					const auto activePresets = gp->GetActivePresets();
					for (const auto& pr : activePresets)
					{
						if (pr && !pr->name.empty())
						{
							preset = pr->name;
							break;
						}
					}
				}
				activePacks.emplace_back(gp->GetName(), std::move(preset));
			}
			return ForGloryOnline::CoreBackend::ResolveMatchTelemetryPerfMode(
				std::getenv("FORGLORY_PERF_MODE"), activePacks);
		}

		std::atomic<bool> g_modActivationDiagChecked{ false };
		std::mutex g_modActivationDiagMtx;
		ForGloryOnline::Hygiene::ModGraphicPackActivationDiagnostic g_modActivationDiag{};
	} // namespace

	void ResetModGraphicPackActivationDiagnostic() noexcept
	{
		g_modActivationDiagChecked.store(false, std::memory_order_release);
		std::lock_guard lk(g_modActivationDiagMtx);
		g_modActivationDiag = {};
	}

	void CheckAndLogModGraphicPackActivationOnce() noexcept
	{
		if (g_modActivationDiagChecked.load(std::memory_order_acquire))
			return;
		if (!g_modActivationDiagChecked.exchange(true, std::memory_order_acq_rel))
		{
			std::vector<std::string> activeRelPaths;
			const auto& packs = GraphicPack2::GetActiveGraphicPacks();
			activeRelPaths.reserve(packs.size());
			for (const auto& gp : packs)
			{
				if (!gp)
					continue;
				activeRelPaths.emplace_back(gp->GetNormalizedPathString());
			}
			const auto diag = ForGloryOnline::Hygiene::EvaluateActiveModGraphicPackDiagnostic(
				std::getenv("FORGLORY_MOD_ACTIVE"),
				std::getenv("FORGLORY_MOD_KEY"),
				std::getenv("FORGLORY_MOD_LABEL"),
				activeRelPaths);
			{
				std::lock_guard lk(g_modActivationDiagMtx);
				g_modActivationDiag = diag;
			}
			if (diag.activationMismatch)
			{
				const size_t totalLoaded = GraphicPack2::GetGraphicPacks().size();
				cemuLog_log(LogType::Force,
					"[Smash4Online] WARNING: Expected active mod (FORGLORY_MOD_ACTIVE=1, modKey='{}', modLabel='{}') but 0 mod graphic packs activated (activePacks={}, loadedPacks={})! Game may boot Vanilla; check graphicPacks folder casing and settings.xml.",
					diag.expectedModKey.empty() ? "<unset>" : diag.expectedModKey,
					diag.expectedModLabel.empty() ? "<unset>" : diag.expectedModLabel,
					diag.totalActivePacks,
					totalLoaded);
			}
			else if (diag.expectedModActive)
			{
				cemuLog_log(LogType::Force,
					"[Smash4Online] Verified active mod graphic packs: activeModPacks={} (totalActivePacks={}, modKey='{}')",
					diag.activeModPacks,
					diag.totalActivePacks,
					diag.expectedModKey.empty() ? "<unset>" : diag.expectedModKey);
			}
		}
	}

	void EmitPostMatchTelemetryOnce(bool preMatchTimedOut) noexcept
	{
		if (!g_matchTelemetryPending.exchange(false, std::memory_order_acq_rel))
			return;
#if defined(ENABLE_4GLORY_PLUGIN)
		if (!IsForGloryMode())
			return;

		const auto netHud = Rollback::GetNetHudMetrics();
		EmitVulkanShaderMatchSummaryOnce();
		(void)Rollback::SnapshotAndResetMatchPerfTelemetry();

		VulkanShaderObsStats vkObs{};
		const bool hasVkObs = VulkanRenderer_GetLastMatchStats(vkObs);
		Smash4AudioRollback::AudioMatchTelemetry audioTel{};
		const bool hasAudioTel = Smash4AudioRollback::GetLastMatchTelemetry(audioTel);
		Rollback::MatchPerfTelemetry perfTel{};
		const bool hasPerfTel = Rollback::GetLastMatchPerfTelemetry(perfTel);

		std::string baseMatchId;
		std::string handoverRegion;
		uint32_t gameNum = 1u;
		uint64_t matchSeed = 0u;
		bool rankedMode = false;
		bool inRoom = false;
		bool inTwos = false;
		BrawlOnlineCore::SearchMode searchMode = BrawlOnlineCore::SearchMode::Unranked;
		bool teamBattle = false;
		int activePlayers = 2;
		bool desyncDetected = false;
		bool peerDisconnected = false;
		bool localLrasAbort = false;
		bool confirmedLrasAbort = false;
		bool endedNoContest = false;
		bool matchEndedNormally = false;
		uint16_t stageIdNow = 0u;
		uint8_t stageFormNow = 0u;
		std::vector<uint16_t> fighterIdsNow;
		bool hasDesyncFrame = false;
		uint32_t desyncFrameNow = 0u;
		bool hasDigestMask = false;
		uint32_t digestMaskNow = 0u;
		{
			std::lock_guard lk(g_mtx);
			baseMatchId = g_activeHandover.matchId;
			handoverRegion = g_activeHandover.region;
			gameNum = std::max<uint32_t>(1u, g_activeGameNumber);
			matchSeed = g_activeSetup.matchSeed;
			rankedMode = g_activeSetup.rankedMode;
			inRoom = g_inRoomSessionMode;
			inTwos = g_inTwosPartyMode;
			searchMode = g_hasActiveHandover ? g_activeHandover.mode : g_activeSearchMode;
			teamBattle = g_activeSetup.teamBattle;
			stageIdNow = g_activeSetup.stageId;
			stageFormNow = (g_activeSetup.stageForm != 0u) ? 1u : 0u;
			int cnt = 0;
			fighterIdsNow.reserve(8u);
			for (const auto& ps : g_activeSetup.players)
			{
				if (ps.active)
				{
					++cnt;
					if (ps.fighterId != 0xFFu &&
					    ps.fighterId <= ForGloryOnline::CoreBackend::kMatchTelemetryMaxFighterId &&
					    fighterIdsNow.size() < ForGloryOnline::CoreBackend::kMatchTelemetryMaxFighters)
					{
						fighterIdsNow.push_back(static_cast<uint16_t>(ps.fighterId));
					}
				}
			}
			activePlayers = std::max(2, cnt);
			int32_t postKoDesyncCheckFrame = static_cast<int32_t>(std::min<uint64_t>(netHud.simFrame, 10000000u));
#if defined(ENABLE_4GLORY_PLUGIN)
			{
				int32_t wiiuFrameCheck = -1;
				if (IsForGloryMode() && Rollback::GetLastWiiuNetDesyncFrame(wiiuFrameCheck) && wiiuFrameCheck >= 0)
					postKoDesyncCheckFrame = wiiuFrameCheck;
			}
#endif
			localLrasAbort = g_abortingToCss.load(std::memory_order_acquire) ||
			                 g_pendingLrasAbort.load(std::memory_order_acquire);
			const bool suppressPostLrasDesync =
				ShouldSuppressPostLrasDesync(localLrasAbort, g_lrasAbortSimFrame, postKoDesyncCheckFrame);
			const bool rawNetDesync = (netHud.desyncs > 0u) &&
				!IsMatchEndPostKoDesyncSuppressedLocked(postKoDesyncCheckFrame) &&
				!suppressPostLrasDesync;
			const bool inGameDesyncSuppressedByLras =
				g_desyncDetectedInGame && g_desyncTrack.hasDesyncFrame &&
				ShouldSuppressPostLrasDesync(
					localLrasAbort,
					g_lrasAbortSimFrame,
					static_cast<int32_t>(g_desyncTrack.desyncFrame));
			const bool inGameDesyncSuppressedByPostKo =
				g_desyncDetectedInGame && g_desyncTrack.hasDesyncFrame &&
				IsMatchEndPostKoDesyncSuppressedLocked(static_cast<int32_t>(g_desyncTrack.desyncFrame));
			desyncDetected = (g_desyncDetectedInGame && !inGameDesyncSuppressedByLras && !inGameDesyncSuppressedByPostKo) || rawNetDesync;
			peerDisconnected = g_peerDisconnectedLatched || netHud.peerDisconnected;
			confirmedLrasAbort = IsManualLrasAllowedForMatch(rankedMode) &&
				(g_remoteLrasAbortLatched || (localLrasAbort && g_lrasAbortSimFrame >= 0));
			endedNoContest = IsNoContestMatchResult(
				g_lastMatchResult.valid,
				gameNum,
				g_lastMatchResult.gameNumber,
				g_lastMatchResult.endReason);
			matchEndedNormally = g_matchEndedSeen ||
			                     IsCurrentGameResultDecided(g_activeGameNumber, g_recordedResultForGame);
			hasDesyncFrame = g_desyncTrack.hasDesyncFrame;
			desyncFrameNow = g_desyncTrack.desyncFrame;
			hasDigestMask = g_desyncTrack.hasDigestMask;
			digestMaskNow = g_desyncTrack.digestMismatchMask;
		}

		if (desyncDetected)
		{
			int32_t wiiuDesyncFrame = -1;
			if (Rollback::GetLastWiiuNetDesyncFrame(wiiuDesyncFrame) && wiiuDesyncFrame >= 0)
			{
				hasDesyncFrame = true;
				desyncFrameNow = static_cast<uint32_t>(wiiuDesyncFrame);
			}
			else if (!hasDesyncFrame)
			{
				hasDesyncFrame = true;
				desyncFrameNow = static_cast<uint32_t>(std::min<uint64_t>(netHud.simFrame, 10000000u));
			}
			if (!hasDigestMask)
			{
				int32_t desyncPeer = -1;
				(void)Rollback::GetLastWiiuNetDesyncPeerSlot(desyncPeer);
				Rollback::DesyncDigestV2Summary localDig{};
				Rollback::DesyncDigestV2Summary remoteDig{};
				const bool haveRemote = (desyncPeer >= 0)
					? Rollback::GetLastWiiuNetRemoteDesyncDigestForPeer(desyncPeer, remoteDig)
					: Rollback::GetLastWiiuNetRemoteDesyncDigest(remoteDig);
				if (haveRemote)
				{
					bool haveLocal = false;
					ForGloryOnline::CoreBackend::TransportDesyncSnapshot snap{};
					if (ForGloryOnline::CoreBackend::CaptureTransportDesyncSnapshot(remoteDig.frame, snap) &&
					    snap.hasLocalDigest)
					{
						FillDigestSummaryFromTransportSnapshot(snap, localDig);
						haveLocal = true;
					}
					else
					{
						haveLocal = LookupLocalCrossplayDigest(remoteDig.frame, localDig);
					}
					if (haveLocal && localDig.frame == remoteDig.frame)
					{
						hasDigestMask = true;
						digestMaskNow = Rollback::ComputeCrossplayDigestMismatchMask(localDig, remoteDig);
					}
				}
			}
		}

		ForGloryOnline::CoreBackend::MatchTelemetryPayload p{};
		p.matchId = ForGloryOnline::CoreBackend::BuildMatchTelemetryMatchId(baseMatchId, gameNum, matchSeed);
		p.mode = ResolveMatchTelemetryMode(rankedMode, inRoom, inTwos, searchMode, teamBattle, activePlayers);
		p.modHash = ForGloryOnline::CoreBackend::FormatMatchTelemetryModHash(
			ForGloryOnline::CoreBackend::GetActiveManifestSha256());
		const bool hasMatchedRegion = !handoverRegion.empty() && handoverRegion != "auto";
		p.region = hasMatchedRegion
			? ForGloryOnline::CoreBackend::SanitizeMatchTelemetryRegion(handoverRegion)
			: ForGloryOnline::CoreBackend::GetConfiguredRegion();
		p.clientVersion = ForGloryOnline::CoreBackend::ResolveMatchTelemetryClientVersion();

		p.route = ForGloryOnline::CoreBackend::NormalizeMatchTelemetryRoute(netHud.route);
		p.switchedToDirect = netHud.switchedToDirect;
		p.rttMs = std::max(0, netHud.avgPingMs);
		if (netHud.relayLegMs >= 0)
			p.relayLegMs = netHud.relayLegMs;
		p.jitterMs = (std::isfinite(netHud.jitterMs) && netHud.jitterMs > 0.0f)
			? static_cast<int32_t>(std::lround(netHud.jitterMs))
			: 0;
		p.delayFrames = std::max(0, netHud.inputDelay);

		p.framesPlayed = (netHud.framesPlayed > 0u) ? netHud.framesPlayed : netHud.simFrame;
		p.rollbacks = netHud.rollbacksTriggered;
		p.avgDepthX100 = ComputeAvgRollbackDepthX100(netHud.rollbacksTriggered, netHud.rollbackFramesTotal);
		p.maxDepth = netHud.maxRollbackDepth;
		p.stalls = netHud.stallWaits;
		p.endReason = ResolveMatchTelemetryEndReason(
			desyncDetected, peerDisconnected, localLrasAbort, matchEndedNormally, preMatchTimedOut,
			endedNoContest, confirmedLrasAbort);

		if (hasAudioTel)
		{
			p.audioPlays = audioTel.plays;
			p.audioBgmDefers = audioTel.bgmDefers;
			p.audioRingUnderruns = audioTel.ringUnderruns;
			p.audioLeakedPins = audioTel.leakedPins;
		}
		if (hasVkObs)
		{
			p.shaderRuntimeCompiled = vkObs.runtimeShadersCompiled;
			p.shaderSyncStalls = vkObs.syncCompileStalls;
			if (!preMatchTimedOut && (hasPerfTel || p.framesPlayed > 0u))
				p.shaderSyncStallsInMatch = vkObs.syncCompileStallsInMatch;
			p.shaderAsyncSkips = vkObs.asyncDrawSkips;
			p.shaderMaxCompileUs = vkObs.maxCompileUs;
		}
		if (hasPerfTel)
		{
			if (perfTel.simSamples > 0u)
			{
				p.simP50Us = perfTel.simP50Us;
				p.simP95Us = perfTel.simP95Us;
				p.simP99Us = perfTel.simP99Us;
				p.resimMaxUs = perfTel.resimMaxUs;
			}
			if (perfTel.wallSamples > 0u)
			{
				p.frameP50Ms = perfTel.frameP50Ms;
				p.frameP95Ms = perfTel.frameP95Ms;
				p.frameP99Ms = perfTel.frameP99Ms;
				p.frameMaxMs = perfTel.frameMaxMs;
				p.hitches20ms = perfTel.hitches20ms;
				p.hitches33ms = perfTel.hitches33ms;
			}
			if (perfTel.liveSimFrames > 0u ||
			    perfTel.liveSwapsPresented > 0u ||
			    perfTel.liveSwapsAborted > 0u ||
			    perfTel.presentHoldNegElapsed > 0u)
			{
				p.liveSimFrames = perfTel.liveSimFrames;
				p.liveSwapsPresented = perfTel.liveSwapsPresented;
				p.liveSwapsAborted = perfTel.liveSwapsAborted;
				p.presentHoldNegElapsed = perfTel.presentHoldNegElapsed;
			}
			if (perfTel.presentIntervalSamples > 0u)
			{
				p.presentP50Ms = perfTel.presentP50Ms;
				p.presentP95Ms = perfTel.presentP95Ms;
				p.presentP99Ms = perfTel.presentP99Ms;
			}
		}
		{
			const std::string cpuClean = ForGloryOnline::CoreBackend::SanitizeMatchTelemetryHardwareLabel(
				g_CPUFeatures.GetCPUName(), 96u);
			if (!cpuClean.empty())
				p.cpuModel = cpuClean;
			uint32_t cores = GetPhysicalCoreCount();
			if (cores == 0u)
				cores = std::thread::hardware_concurrency();
			if (cores > 0u)
				p.cpuCores = cores;
			if (g_renderer)
			{
				const std::string gpuClean = ForGloryOnline::CoreBackend::SanitizeMatchTelemetryHardwareLabel(
					g_renderer->GetDeviceName(), 96u);
				if (!gpuClean.empty())
					p.gpuName = gpuClean;
				const std::string drvClean = ForGloryOnline::CoreBackend::SanitizeMatchTelemetryGpuDriver(
					g_renderer->GetDriverVersionString(), 48u);
				if (!drvClean.empty())
					p.gpuDriver = drvClean;
				const std::string shaderModeClean = ForGloryOnline::CoreBackend::NormalizeMatchTelemetryShaderPipelineMode(
					g_renderer->GetShaderPipelineMode());
				if (!shaderModeClean.empty())
					p.shaderPipelineMode = shaderModeClean;
				const std::string probeResultClean = ForGloryOnline::CoreBackend::NormalizeMatchTelemetryShaderProbeResult(
					g_renderer->GetShaderProbeResult());
				if (!probeResultClean.empty())
					p.shaderProbeResult = probeResultClean;
				if (const auto probeUs = g_renderer->GetShaderProbeTimeUs(); probeUs.has_value())
					p.shaderProbeTimeUs = *probeUs;
				const std::string probeReasonClean = ForGloryOnline::CoreBackend::NormalizeMatchTelemetryShaderProbeFallbackReason(
					g_renderer->GetShaderProbeFallbackReason());
				if (!probeReasonClean.empty())
					p.shaderProbeFallbackReason = probeReasonClean;
				if (const auto probeSchemaVer = g_renderer->GetShaderProbeSchemaVersion();
					probeSchemaVer.has_value() && *probeSchemaVer > 0u)
				{
					p.shaderProbeSchemaVer = *probeSchemaVer;
				}
			}
			const uint32_t ramGb = QueryTotalSystemRamGbCached();
			if (ramGb > 0u)
				p.ramGb = ramGb;
			const std::string perfMode = CollectActivePerfModeForTelemetry();
			if (!perfMode.empty())
				p.perfMode = perfMode;
			p.core2Enabled = hasPerfTel ? perfTel.core2Enabled : Rollback::IsParallelCore2AudioActive();
		}
		if (stageIdNow != 0u)
		{
			p.stageId = stageIdNow;
			p.stageForm = stageFormNow;
		}
		if (!fighterIdsNow.empty())
			p.fighterIds = std::move(fighterIdsNow);
		if (desyncDetected)
		{
			WriteDesyncReportSidecarForActiveMatch(/*isEnrichmentUpdate=*/true);
			if (hasDesyncFrame)
				p.desyncFrame = desyncFrameNow;
			if (hasDigestMask)
				p.digestMismatchMask = digestMaskNow;
		}

		(void)ForGloryOnline::CoreBackend::SubmitMatchTelemetryAsync(p);
#else
		(void)preMatchTimedOut;
#endif
	}

#if defined(ENABLE_4GLORY_PLUGIN)
	static bool ReadGuestMemForCrossplayDigest(uint32_t va, size_t len, uint8_t* dst) noexcept
	{
		if (!dst || len == 0u || !memory_isAddressRangeAccessible(va, static_cast<uint32_t>(len)))
			return false;
		std::memcpy(dst, memory_getPointerFromVirtualOffset(va), len);
		return true;
	}

	static uint32_t ResolveLiveLocalGcPortForCoreBackend() noexcept
	{
		const auto activeSrc = static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire));
		const uint32_t activeGcPort = g_activeLocalGcPort.load(std::memory_order_acquire);
		const uint8_t connectedMask = CollectConnectedPhysicalGcPortMask();
		return ForGloryOnline::CoreBackend::Detail::ResolveEffectiveLocalGcPort(
			-1,
			activeSrc == LocalPadSource::GameCube,
			activeGcPort,
			connectedMask,
			activeGcPort);
	}
#endif

	void EnsureBrawlOnlineCoreInit()
	{
		TryReconnectDisconnectedMappedControllersOnce();
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetGuestMemReader(&ReadGuestMemForCrossplayDigest);
			ForGloryOnline::CoreBackend::Detail::SetLocalGcPortResolver(&ResolveLiveLocalGcPortForCoreBackend);
			ForGloryOnline::Extensions::SetSaveDataProfilesWrittenCallback(&NotifySaveDataProfilesWritten);
		}
#endif
		if (g_coreInited.load(std::memory_order_acquire) || !BrawlOnlineCore::IsAvailable())
			return;
		g_coreInited.store(true, std::memory_order_release);
		Smash4Spectate::RegisterBufferingRepaintCallback(&LatteAsyncCommands_requestOverlayRepaint);
		Smash4Spectate::InitFromLaunchSettings();
		ForGloryOnline::TerminateDiagnostics::InstallHandlers(
			ActiveSettings::GetUserDataPath("crashdump"), ResolveCemuBuildTag());

		const bool fgMode = IsForGloryMode();
		std::string onlineDir;
		if (fgMode)
		{
			if (const char* envFg = std::getenv("FORGLORY_ONLINE_DIR"); envFg && envFg[0])
				onlineDir = envFg;
			else if (const char* envSm = std::getenv("SM4SHNET_ONLINE_DIR"); envSm && envSm[0])
				onlineDir = envSm;
		}
		if (onlineDir.empty())
		{
			if (const char* envDir = std::getenv("CEMU_BRAWL_ONLINE_DIR"); envDir && envDir[0])
				onlineDir = envDir;
			else if (auto cliDir = LaunchSettings::GetBrawlOnlineDir(); cliDir.has_value() && !cliDir->empty())
				onlineDir = cliDir->string();
			else
				onlineDir = ActiveSettings::GetUserDataPath(fgMode ? "4glory" : "brawlonline").string();
		}
		if (!ForGloryOnline::Hygiene::GlobalOnlineEventLogger().IsEnabled())
		{
			const char* envEvents = std::getenv("FORGLORY_EVENTS_JSONL");
			if (!envEvents || !envEvents[0])
				envEvents = std::getenv("SM4SHNET_EVENTS_JSONL");
			ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Configure(
				onlineDir, LaunchSettings::GetHarnessPort().has_value(), envEvents);
		}

		// Endpoint precedence (highest -> lowest):
		//   1. Explicit CLI flags (--mm-host / --mm-port)
		//   2. FORGLORY_MM_HOST/PORT or SM4SHNET_MM_HOST/PORT (or FORGLORY_MM_SERVER / SM4SHNET_MM_SERVER)
		//   3. CEMU_BRAWL_ONLINE_MM_HOST / CEMU_BRAWL_ONLINE_MM_PORT
		//   4. user.json (resolved inside ForGloryCoreBackend only when no explicit CLI/env override)
		//   5. Built-in default (mm.4glory.gg:43113 for 4Glory)
		std::string mmHost = fgMode ? "mm.4glory.gg" : "mm.brawlonline.net";
		uint16_t mmPort = fgMode ? 43113u : 43114u;
		if (const char* envHost = std::getenv("CEMU_BRAWL_ONLINE_MM_HOST"); envHost && envHost[0])
			mmHost = envHost;
		if (const char* envPort = std::getenv("CEMU_BRAWL_ONLINE_MM_PORT"); envPort && envPort[0])
		{
			const unsigned long p = std::strtoul(envPort, nullptr, 10);
			if (p > 0 && p <= 65535)
				mmPort = static_cast<uint16_t>(p);
		}
		if (fgMode)
		{
			const char* envSrv = std::getenv("FORGLORY_MM_SERVER");
			if (!envSrv || !envSrv[0])
				envSrv = std::getenv("SM4SHNET_MM_SERVER");
			if (envSrv && envSrv[0])
			{
				std::string s(envSrv);
				if (s.rfind("udp://", 0) == 0 || s.rfind("tcp://", 0) == 0)
					s.erase(0, 6);
				const size_t colon = s.rfind(':');
				if (colon != std::string::npos && s.find(':') == colon && colon > 0)
				{
					mmHost = s.substr(0, colon);
					const unsigned long p = std::strtoul(s.c_str() + colon + 1, nullptr, 10);
					if (p > 0 && p <= 65535)
						mmPort = static_cast<uint16_t>(p);
				}
				else if (!s.empty())
				{
					mmHost = s;
				}
			}
			const char* envFgHost = std::getenv("FORGLORY_MM_HOST");
			if (!envFgHost || !envFgHost[0])
				envFgHost = std::getenv("SM4SHNET_MM_HOST");
			if (envFgHost && envFgHost[0])
				mmHost = envFgHost;
			const char* envFgPort = std::getenv("FORGLORY_MM_PORT");
			if (!envFgPort || !envFgPort[0])
				envFgPort = std::getenv("SM4SHNET_MM_PORT");
			if (envFgPort && envFgPort[0])
			{
				const unsigned long p = std::strtoul(envFgPort, nullptr, 10);
				if (p > 0 && p <= 65535)
					mmPort = static_cast<uint16_t>(p);
			}
		}
		if (auto cliHost = LaunchSettings::GetMatchmakingHost(); cliHost.has_value() && !cliHost->empty())
			mmHost = *cliHost;
		if (auto cliPort = LaunchSettings::GetMatchmakingPort(); cliPort.has_value() && *cliPort > 0)
			mmPort = *cliPort;

		std::string accountsUrl = fgMode ? "https://4glory.gg" : "https://accounts.brawlonline.net";
		if (fgMode)
		{
			if (const char* envFgAcc = std::getenv("FORGLORY_ACCOUNTS_URL"); envFgAcc && envFgAcc[0])
				accountsUrl = envFgAcc;
		}
		if (const char* envAcc = std::getenv("CEMU_BRAWL_ONLINE_ACCOUNTS_URL"); envAcc && envAcc[0])
			accountsUrl = envAcc;

		BrawlOnlineCore::HostCallbacks cb{};
		cb.onScreenMessage = [fgMode](const std::string& text, uint32_t, uint32_t) {
			cemuLog_log(LogType::Force, "[{}] {}", fgMode ? "4GloryCore" : "BrawlOnlineCore", text);
		};
		{
			std::lock_guard lk(g_mtx);
			g_onlineDir = onlineDir;
		}
		ForGloryOnline::OnlineChatUi::Configure(onlineDir);
#if defined(ENABLE_4GLORY_PLUGIN)
		ForGloryOnline::CoreBackend::SetLocalChatDisabled(ForGloryOnline::OnlineChatUi::IsDisabled());
		ForGloryOnline::CoreBackend::SetChatAutoCloseChangedCallback(
			&ForGloryOnline::OnlineChatUi::SetAutoCloseOnScreenChange);
#endif
		BrawlOnlineCore::Init(onlineDir, mmHost, mmPort, accountsUrl, std::move(cb));
		const auto acc = BrawlOnlineCore::GetAccountInfo();
		EnsurePersistedPickLoaded(acc.uid);
	}


	bool IsSelfTestEnvSet()
	{
		const char* v = std::getenv("CEMU_SMASH4_GP_TEST");
		return v && v[0] && v[0] != '0';
	}

	bool IsRankedOpponentBlind() noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		return ForGloryOnline::Extensions::ResolveRankedOpponentVisibilityFromEnv() ==
			smash4_online::stage_strike::RankedOpponentVisibility::kBlind;
#else
		static const bool kCached = []() noexcept {
			const char* v = std::getenv("FORGLORY_RANKED_OPPONENT_VISIBILITY");
			if (!v || !v[0])
				v = std::getenv("SM4SHNET_RANKED_OPPONENT_VISIBILITY");
			if (!v || !v[0])
				return false;
			std::string s(v);
			for (char& c : s)
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			return s == "blind" || s == "hidden" || s == "2";
		}();
		return kCached;
#endif
	}

	bool IsRankedOpponentNameMasked() noexcept
	{
		return IsRankedOpponentBlind() ||
			g_rankedCharPickPreCommitMask.load(std::memory_order_acquire);
	}

	namespace
	{
		struct CachedChatViewState
		{
			std::mutex mtx;
			bool valid = false;
			uint64_t serial = UINT64_MAX;
			uint64_t contextSig = 0u;
			uint64_t refreshedFrame = UINT64_MAX;
			uint64_t refreshedMs = 0u;
			BrawlOnlineCore::ChatViewSnapshot snap{};
		};

		CachedChatViewState g_chatViewCache{};
		std::atomic<bool> g_chatCacheDirty{ false };
		std::atomic<bool> g_chatHasLinesOrActive{ false };
		std::atomic<bool> g_quickChatOpenCached{ false };
		PostSetRankedChatGrace g_postSetRankedChat{};

		uint64_t NowMonotonicMs() noexcept
		{
			return static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count());
		}

		uint64_t ComputeChatContextSig(bool inRoomMode, const BrawlOnlineCore::RoomSnapshot& room,
		                               const std::string& activeMatchId, bool inMatchNet) noexcept
		{
			uint64_t h = 14695981039346656037ULL;
			auto mix = [&](uint64_t v) {
				h ^= v;
				h *= 1099511628211ULL;
			};
			auto mixStr = [&](const std::string& s) {
				for (unsigned char c : s)
					mix(static_cast<uint64_t>(c));
				mix(0xFFu);
			};
			mix(inRoomMode ? 1u : 0u);
			mix(room.inRoom ? 1u : 0u);
			mix(inMatchNet ? 1u : 0u);
			mix(static_cast<uint64_t>(room.localSlot + 1));
			mixStr(room.code);
			for (const auto& sl : room.slots)
			{
				mix(sl.occupied ? 1u : 0u);
				if (sl.occupied)
				{
					mixStr(sl.name);
					mixStr(sl.code);
				}
			}
			mixStr(activeMatchId);
			return h;
		}

	} // anonymous namespace

	void ClearPostSetRankedChatAndLeave(bool leaveServerGroup)
	{
		bool hadGrace = false;
		{
			std::lock_guard lk(g_mtx);
			hadGrace = g_postSetRankedChat.active;
			g_postSetRankedChat.Clear();
		}
		if (hadGrace || leaveServerGroup)
		{
			g_chatCacheDirty.store(true, std::memory_order_release);
			if (leaveServerGroup && BrawlOnlineCore::IsAvailable() && g_coreInited)
				BrawlOnlineCore::ChatLeaveMatchGroup();
			if (hadGrace)
			{
				g_chatHasLinesOrActive.store(false, std::memory_order_release);
				if (ForGloryOnline::OnlineChatUi::IsShown())
					ForGloryOnline::OnlineChatUi::SetForceOpen(false);
			}
		}
	}

	namespace
	{

		bool EvaluatePostSetRankedChatOpen(uint64_t nowMs, std::string& graceMatchIdOut)
		{
			graceMatchIdOut.clear();
			bool expiredOrLeftCss = false;
			{
				std::lock_guard lk(g_mtx);
				if (!g_postSetRankedChat.active)
					return false;
				if (g_inRoomSessionMode || g_hasActiveHandover)
				{
					g_postSetRankedChat.Clear();
					return false;
				}
				const MatchLifecyclePhase phaseNow = GetMatchLifecyclePhase();
				const bool onRankedGraceSurface =
					g_onlineCssSession || (phaseNow == MatchLifecyclePhase::ReturningToCss);
				if (!onRankedGraceSurface || g_postSetRankedChat.ExpireIfElapsed(nowMs))
				{
					g_postSetRankedChat.Clear();
					expiredOrLeftCss = true;
				}
				else
				{
					graceMatchIdOut = g_postSetRankedChat.matchId;
				}
			}
			if (expiredOrLeftCss)
			{
				g_chatCacheDirty.store(true, std::memory_order_release);
				g_chatHasLinesOrActive.store(false, std::memory_order_release);
				if (BrawlOnlineCore::IsAvailable() && g_coreInited)
					BrawlOnlineCore::ChatLeaveMatchGroup();
				if (ForGloryOnline::OnlineChatUi::IsShown())
					ForGloryOnline::OnlineChatUi::SetForceOpen(false);
				return false;
			}
			if (graceMatchIdOut.empty() || !BrawlOnlineCore::IsAvailable() || !g_coreInited)
				return false;
			if (!BrawlOnlineCore::ChatIsMatchGroupActive(graceMatchIdOut))
			{
				{
					std::lock_guard lk(g_mtx);
					if (g_postSetRankedChat.matchId == graceMatchIdOut)
						g_postSetRankedChat.Clear();
				}
				graceMatchIdOut.clear();
				g_chatCacheDirty.store(true, std::memory_order_release);
				g_chatHasLinesOrActive.store(false, std::memory_order_release);
				if (ForGloryOnline::OnlineChatUi::IsShown())
					ForGloryOnline::OnlineChatUi::SetForceOpen(false);
				return false;
			}
			return true;
		}
	} // namespace

	bool HasActiveChatFast() noexcept
	{
		if (!g_enabled.load(std::memory_order_relaxed))
			return false;
		if (ForGloryOnline::OnlineChatUi::IsDisabled())
			return false;
		if (Smash4Spectate::IsEnabled())
			return Smash4Spectate::GetChatSnapshot().active;
		if (ShouldSuppressChatOverlayForReplay(
		        Rollback::IsReplayPlaybackActive(), IsCliReplayModeEnabled(), false))
			return false;
		const State st = g_state.load(std::memory_order_acquire);
		const uint64_t nowMs = NowMonotonicMs();
		bool baseActive = false;
		std::string graceMatchId;
		{
			std::lock_guard lk(g_mtx);
			baseActive = ResolveOnlineChatActive(
				g_inRoomSessionMode || g_mockRoomActive,
				g_hasActiveHandover,
				st == State::InMatchRollback && g_activeSetup.startNetSession,
				st == State::InMatchRollback && g_inMeleeScene.load(std::memory_order_acquire));
			if (!baseActive && !g_inRoomSessionMode && !g_hasActiveHandover &&
			    (g_onlineCssSession || GetMatchLifecyclePhase() == MatchLifecyclePhase::ReturningToCss) &&
			    g_postSetRankedChat.IsOpen(nowMs))
			{
				graceMatchId = g_postSetRankedChat.matchId;
			}
		}
		if (baseActive)
			return true;
		return !graceMatchId.empty() && BrawlOnlineCore::IsAvailable() && g_coreInited &&
		       BrawlOnlineCore::ChatIsMatchGroupActive(graceMatchId);
	}

	bool WantsOverlayRenderFast() noexcept
	{
		if (!g_enabled.load(std::memory_order_relaxed))
			return false;
		if (Smash4Spectate::IsEnabled() ||
		    ForGloryOnline::OnlineChatUi::IsShown() ||
		    Rollback::IsReplayPlaybackActive() ||
		    g_bootJoinCurtainActive.load(std::memory_order_acquire) ||
		    g_inOnlineStageStrike.load(std::memory_order_acquire) ||
		    g_inPracticeQueue.load(std::memory_order_acquire) ||
		    g_pauseQuitHintFrames.load(std::memory_order_acquire) > 0 ||
		    g_chatHasLinesOrActive.load(std::memory_order_acquire) ||
		    g_quickChatOpenCached.load(std::memory_order_acquire)
#if defined(ENABLE_4GLORY_PLUGIN)
		    || g_offlineCssMiiHasVisibleBadge.load(std::memory_order_acquire)
		    || ForGloryOnline::InputDisplayUi::ShouldRender(
		           Rollback::IsReplayPlaybackActive() || Smash4Spectate::IsEnabled())
#endif
		)
		{
			return true;
		}

		const State st = g_state.load(std::memory_order_acquire);
		if (st == State::PlayInSwitching || st == State::ViewingResults)
			return true;
		const auto now = std::chrono::steady_clock::now();
		std::lock_guard lk(g_mtx);
		if (g_desyncDetectedInGame || g_inRoomSessionMode || g_hasActiveHandover || g_mockRoomActive ||
		    g_postSetRankedChat.active)
			return true;
		if (g_codePrompt == CodePromptKind::WithFriendsMenu ||
		    g_codePrompt == CodePromptKind::DirectConnectCode ||
		    g_codePrompt == CodePromptKind::JoinRoomCode ||
		    g_codePrompt == CodePromptKind::RulesetCode ||
		    g_codePrompt == CodePromptKind::RoomRulesModal ||
		    g_codePrompt == CodePromptKind::RankedPingPopup)
		{
			return true;
		}
		if (!g_quickChatBanner.empty() && now < g_quickChatUntil)
			return true;
		if (!g_roomRulesToast.empty() && now < g_roomRulesToastUntil)
			return true;
		const bool onOnlineCss = g_onlineCssSession && g_onCssLive &&
			!g_inNativeRuleFlow.load(std::memory_order_acquire) &&
			(st != State::LaunchingMatch && st != State::InMatchRollback && st != State::StageStriking);
		if (onOnlineCss)
			return true;
		if (st == State::InMatchRollback)
		{
			if (g_activeSetup.startNetSession)
				return true;
			if (g_inMeleeScene.load(std::memory_order_acquire))
			{
				const bool rankedBlind = g_activeSetup.rankedMode && IsRankedOpponentBlind();
				for (uint32_t s = 0u; s < 8u; ++s)
				{
					if (g_activeSetup.players[s].active && (!g_activeSetup.players[s].displayName.empty() || rankedBlind))
						return true;
				}
			}
		}
		return false;
	}

	bool IsGameplayRollbackEnvSet()
	{
		const char* v = std::getenv("CEMU_SMASH4_GP_ROLLBACK");
		if (v && std::strcmp(v, "0") == 0)
			return false;
		return IsForGloryMode() || Rollback::IsEnabled() || (v && v[0] && v[0] != '0') || IsSelfTestEnvSet();
	}

	void ApplySearchStateClearForModeSwitchLocked(
		bool targetInRoomMode,
		BrawlOnlineCore::SearchMode targetSearchMode) noexcept
	{
		SearchModeTransitionState tr{};
		tr.lifecyclePhase = g_lifecyclePhase.load(std::memory_order_acquire);
		tr.inRoomSessionMode = g_inRoomSessionMode;
		tr.activeSearchMode = g_activeSearchMode;
		tr.deferredQueuePending = g_deferredQueue.IsPending();
		tr.awaitingPracticeQueueAck = g_practiceQueueAck.awaiting.load(std::memory_order_acquire);
		tr.pendingEnterPractice = g_pendingEnterPractice.load(std::memory_order_acquire);
		tr.awaitingPracticeLaunch = g_awaitingPracticeLaunch.load(std::memory_order_acquire);
		tr.onlineCssLock = g_onlineCssLock;
		tr.hasSearchStartedAt = (g_searchStartedAt.time_since_epoch().count() > 0);
		ClearSearchStateForModeSwitch(tr, targetInRoomMode, targetSearchMode, Rollback::HasBaseSnapshot());
		g_deferredQueue.Clear();
		g_practiceQueueAck.awaiting.store(tr.awaitingPracticeQueueAck, std::memory_order_release);
		g_pendingEnterPractice.store(tr.pendingEnterPractice, std::memory_order_release);
		g_awaitingPracticeLaunch.store(tr.awaitingPracticeLaunch, std::memory_order_release);
		g_waitingRoomState.isRoomWaiting.store(false, std::memory_order_release);
		g_waitingRoomState.exitPreserveTransport.store(false, std::memory_order_release);
		g_prePracticeCssPick.Reset();
		g_onlineCssLock = tr.onlineCssLock;
		g_searchStartedAt = {};
		g_inRoomSessionMode = tr.inRoomSessionMode;
		g_activeSearchMode = tr.activeSearchMode;
		if (tr.lifecyclePhase != g_lifecyclePhase.load(std::memory_order_acquire))
			TransitionPhaseLocked(tr.lifecyclePhase);
	}


} // namespace Smash4Online::Detail

namespace Smash4Online
{
	using namespace Detail;

	bool IsGameplayRollbackEnabled()
	{
		return g_enabled.load(std::memory_order_relaxed);
	}

	bool IsGameplayRollbackEligible()
	{
		return g_eligible.load(std::memory_order_relaxed);
	}

	State GetState()
	{
		return g_state.load(std::memory_order_acquire);
	}

	MatchLifecyclePhase GetMatchLifecyclePhase() noexcept
	{
		return g_lifecyclePhase.load(std::memory_order_acquire);
	}

	const char* StateToString(State s)
	{
		switch (s)
		{
		case State::Disabled:        return "disabled";
		case State::Booting:         return "booting";
		case State::LocalCssIdle:    return "local_css_idle";
		case State::Searching:       return "searching";
		case State::RankedCharPick:  return "ranked_char_pick";
		case State::StageStriking:   return "stage_striking";
		case State::LaunchingMatch:  return "launching_match";
		case State::InMatchRollback: return "in_match_rollback";
		case State::ViewingResults:  return "viewing_results";
		case State::ReturningToCss:  return "returning_to_css";
		case State::RoomWatching:    return "room_watching";
		case State::PlayInSwitching: return "play_in_switching";
		}
		return "unknown";
	}


	std::string GetCurrentSceneName()
	{
		std::lock_guard lk(g_mtx);
		return g_currentScene;
	}


	uint8_t GetActiveHumanSlotMask()
	{
		return g_activeHumanSlotMask.load(std::memory_order_acquire);
	}

	uint8_t GetGcSlotMask()
	{
		return g_gcSlotMask.load(std::memory_order_acquire);
	}

	bool IsLocalPreferringGcAdapter()
	{
		return static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)) == LocalPadSource::GameCube;
	}

	void SetLocalInputDelay(int delay)
	{
		Rollback::SetUserInputDelay(std::clamp(delay, 0, 9));
	}

	void SetTestKeyConfig(bool enabled, const std::array<uint8_t, 60>& kc)
	{
		std::lock_guard lk(g_mtx);
		g_testKeyConfigOverride = enabled;
		if (enabled)
		{
			g_testKeyConfig = kc;
			g_hasRememberedKeyConfig = true;
			g_rememberedKeyConfig = kc;
		}
		else
		{
			g_testKeyConfig.fill(0);
		}
	}

	LocalPadSource GetActiveLocalPadSource()
	{
		return LoadLocalOnlinePadBinding().source;
	}

	uint32_t GetActiveLocalGcPort()
	{
		return static_cast<uint32_t>(LoadLocalOnlinePadBinding().gcPort);
	}

	void SetActiveLocalGcPort(uint32_t port) noexcept
	{
		LocalOnlinePadBinding nextB = LoadLocalOnlinePadBinding();
		nextB.source = LocalPadSource::GameCube;
		nextB.gcPort = static_cast<uint8_t>(port & 7u);
		nextB.explicitlyChosen = true;
		StoreLocalOnlinePadBinding(nextB, /*allowCssCursorRebind=*/false);
	}

	uint32_t GetActiveLocalKpadChannel()
	{
		return static_cast<uint32_t>(LoadLocalOnlinePadBinding().kpadChannel);
	}


	bool RequestMatchLaunch(const MatchSetup& setup)
	{
		if (!g_eligible.load(std::memory_order_acquire) || !Rollback::HasBaseSnapshot())
			return false;
		MatchSetup resolved = setup;
		uint8_t rpMask = 0u;
		uint8_t rcPrefMask = 0u;
		std::array<uint8_t, 8> rpWireBytes{};
		const std::string launchSessionId = "launch-" + std::to_string(resolved.matchSeed);
		if (PrepareRequestMatchLaunchRandomState(resolved, rpMask, rcPrefMask, &rpWireBytes))
			ResolveRandomFighters(resolved, launchSessionId, 0u);
		ResolveColorClashes(resolved);
		PublishRollbackSlotPadTypesFromSetup(resolved);
		std::lock_guard lk(g_mtx);
		g_randomPickMask = rpMask;
		g_randomCostumePrefMask = rcPrefMask;
		g_randomSlotWireBytes = rpWireBytes;
		g_saltyRunbackCount = 0u;
		if (!resolved.startNetSession)
			g_offlineLaunchRandomSessionId = launchSessionId;
		else
			g_offlineLaunchRandomSessionId.clear();
		g_queuedSetup = std::move(resolved);
		g_activeMatchSeedAtomic.store(g_queuedSetup.matchSeed, std::memory_order_release);
		g_pendingLaunch = true;
		return true;
	}

	void RequestReturnToCss()
	{
		CloseS4ssSocket();
		g_inOnlineStageStrike.store(false, std::memory_order_release);
		g_pendingEnterStageSelect.store(false, std::memory_order_release);
		if (g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
		{
			bool broadcastLrasNow = false;
			int32_t lrasFrameNow = -1;
			{
				std::lock_guard lk(g_mtx);
				if (g_lrasAbortSimFrame < 0 && !g_desyncDetectedInGame && !g_peerDisconnectedLatched)
					g_lrasAbortSimFrame = static_cast<int32_t>(std::min<uint64_t>(Rollback::GetSimFrame(), 10000000u));
				const bool rankedNow = g_activeSetup.rankedMode ||
					(g_activeHandover.mode == BrawlOnlineCore::SearchMode::Ranked);
				if (g_activeSetup.startNetSession && IsManualLrasAllowedForMatch(rankedNow) &&
				    !g_desyncDetectedInGame && !g_peerDisconnectedLatched && !g_remoteLrasAbortLatched &&
				    g_lrasAbortSimFrame >= 0)
				{
					broadcastLrasNow = true;
					lrasFrameNow = g_lrasAbortSimFrame;
				}
			}
#if defined(ENABLE_4GLORY_PLUGIN)
			if (IsForGloryMode() && broadcastLrasNow && lrasFrameNow >= 0)
			{
				std::array<uint8_t, Rollback::kLrasAbortWireBytes> lrasWire{};
				if (Rollback::EncodeLrasAbortWire(lrasFrameNow, 0u, lrasWire))
				{
					for (int b = 0; b < 3; ++b)
					{
						(void)ForGloryOnline::CoreBackend::SendSetupAction(
							Rollback::kSetupActionLrasAbort, 0xFFu, lrasWire.data(), lrasWire.size(), 0u);
					}
				}
			}
#else
			(void)broadcastLrasNow;
			(void)lrasFrameNow;
#endif
			g_abortingToCss.store(true, std::memory_order_release);
			g_loggedUnpausedAbort.store(false, std::memory_order_release);
			g_loggedLrasFadeAbort.store(false, std::memory_order_release);
			g_pendingMeleeAbortFlags.store(true, std::memory_order_release);
			const uint32_t bc = g_battleCtrlThis.load(std::memory_order_acquire);
			if (bc >= 0x10000000u)
				ApplyMeleeAbortFlags(bc);
		}
		std::lock_guard lk(g_mtx);
		g_pendingReturnToCss = true;
		g_abortReturnDeadlineFrame = Rollback::GetBootSwapCount() + kAbortReturnFallbackDeadlineFrames;
	}

	static bool StartMatchmakingInternal(BrawlOnlineCore::SearchMode mode, const std::string& connectCode, bool allowPracticeQueue)
	{
		if (!g_eligible.load(std::memory_order_acquire) || !BrawlOnlineCore::IsAvailable())
			return false;
		bool pendingBetweenGame = false;
		bool unfinishedRankedLocal = false;
		const bool pendingEnterSss = g_pendingEnterStageSelect.load(std::memory_order_acquire);
		{
			std::lock_guard lk(g_mtx);
			const bool pairedPendingEntry =
				(g_pairedRematchState == PairedRematchState::PendingCssEntry ||
				 g_pairedRematchState == PairedRematchState::StayAfterGameEnd);
			pendingBetweenGame = IsPendingBetweenGameCssTransition(
				pendingEnterSss,
				g_pendingReenterStageSelectAfterCss,
				g_pendingBo3NextGame,
				g_postStrikeCharPick.active,
				pairedPendingEntry);
			unfinishedRankedLocal = g_hasActiveHandover &&
				g_activeHandover.mode == BrawlOnlineCore::SearchMode::Ranked;
		}
		const bool unfinishedRankedCore = g_coreInited && BrawlOnlineCore::RankedHasUnfinishedSet();
		const bool unfinishedRankedSet = unfinishedRankedCore ||
			(!IsForGloryMode() && unfinishedRankedLocal && g_coreInited && !BrawlOnlineCore::RankedIsSetOver());
		// Fail closed outside Booting / CssInteractive, while inside MeleeScene (#50),
		// during any pending between-game CSS pass-through, or while a Ranked Bo3 set is unfinished (#350).
		if (!CanStartMatchmaking(GetMatchLifecyclePhase(),
		                         g_inMeleeScene.load(std::memory_order_acquire),
		                         pendingBetweenGame,
		                         unfinishedRankedSet))
		{
			if (pendingBetweenGame || unfinishedRankedSet)
			{
				cemuLog_log(LogType::Force,
					"[Smash4Online] Blocked StartMatchmaking(mode={}) while pendingBetweenGame={} unfinishedRankedSet={} (phase={})",
					static_cast<int>(mode), pendingBetweenGame ? 1 : 0, unfinishedRankedSet ? 1 : 0,
					MatchLifecyclePhaseToString(GetMatchLifecyclePhase()));
			}
			return false;
		}
		g_shutdownDisconnectSent.store(false, std::memory_order_release);
		EnsureBrawlOnlineCoreInit();
		// If transitioning from a preserved between-game paired CSS transport into fresh matchmaking
		// (e.g. Direct Game 2 START or Unranked START), close the idle peer transport silently so the
		// partner still picking their character on CSS does not receive a spurious disconnect notice.
		bool hadPreservedPeer = false;
		{
			std::lock_guard lk(g_mtx);
			hadPreservedPeer = g_pairedCssPeerActive;
			if (hadPreservedPeer)
			{
				g_pairedCssPeerActive = false;
				g_pairedCssOpponentName.clear();
				g_pairedCssLocalReady = false;
				g_pairedCssRemoteReady = false;
			}
		}
		if (hadPreservedPeer)
		{
#if defined(ENABLE_4GLORY_PLUGIN)
			if (IsForGloryMode())
				ForGloryOnline::CoreBackend::ShutdownPreservedTransportSilently();
#endif
			Rollback::DisengageGameplayMatchRollback(/*preserveTransport=*/false, /*sendDisconnectBurst=*/false);
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				BrawlOnlineCore::NotifyMatchSessionEnded();
			BumpFilterSnapEpoch();
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			if (MaybePromptMaintenanceIfBlocked(/*allowRefresh=*/true))
			{
				std::lock_guard lk(g_mtx);
				g_deferredQueue.Clear();
				g_onlineCssLock = false;
				return false;
			}
			smash4_online::MatchQueueMode qmode = smash4_online::MatchQueueMode::kForGlory1v1;
			if (mode == BrawlOnlineCore::SearchMode::Ranked) qmode = smash4_online::MatchQueueMode::kRanked1v1;
			else if (mode == BrawlOnlineCore::SearchMode::Direct) qmode = smash4_online::MatchQueueMode::kDirect;
			else if (mode == BrawlOnlineCore::SearchMode::Twos || mode == BrawlOnlineCore::SearchMode::Teams)
				qmode = smash4_online::MatchQueueMode::kForGloryTeam;
			std::string gateNotice;
			const auto pol = ForGloryOnline::Extensions::GetWave1QueueGatePolicy();
			if (!smash4_online::evaluate_wave1_queue_gate(qmode, pol, gateNotice))
			{
				{
					std::lock_guard lk(g_mtx);
					g_deferredQueue.Clear();
					g_onlineCssLock = false;
					SetTransientCssErrorLocked(gateNotice);
				}
				if (qmode == smash4_online::MatchQueueMode::kRanked1v1 && !pol.has_full_ranked_dlc)
					QueueNativePopup(0u, gateNotice, 0u, NativePopupPurpose::OnlineMenuNotice);
				return false;
			}
		}
#endif
		const bool hasBase = Rollback::HasBaseSnapshot();
		bool deferred = false;
		bool prevOnlineCssSession = false;
		bool inRoomNow = false;
		bool canPracticeQueue = false;
		{
			std::lock_guard lk(g_mtx);
			prevOnlineCssSession = g_onlineCssSession;
			g_pairedRematchState = PairedRematchState::Idle;
			g_activeSearchMode = mode;
			g_activeConnectCode = connectCode;
			g_searchStartedAt = std::chrono::steady_clock::now();
			g_onlineCssSession = true;
			g_onlineCssLock = true;
			g_onlineCssTransientError.clear();
			inRoomNow = g_inRoomSessionMode;
			const auto action = g_deferredQueue.Request(hasBase, mode, connectCode, allowPracticeQueue);
			deferred = (action == QueueDispatchAction::DeferUntilBaseSnapshot);
			const WaitingRoomConfig wrCfg = GetLocalWaitingRoomConfigFromEnv();
			const bool hasPracticeCaps =
				g_hasPracticeUpdateMatchState &&
				g_hasPracticeActivateHelpers &&
				g_hasBuildMatchFromCss &&
				g_hasStateQueueClear &&
				g_hasStateQueuePush &&
				g_hasReplaceSceneIfNamed &&
				g_hasScenePush &&
				g_hasSceneReqSetName;
			canPracticeQueue = EvaluateQueueWaitingRoomEligibility(
				wrCfg,
				deferred,
				allowPracticeQueue,
				inRoomNow,
				g_inPracticeQueue.load(std::memory_order_acquire),
				mode,
				hasBase,
				hasPracticeCaps);
		}
		if (deferred)
		{
			ClearPostSetRankedChatAndLeave(/*leaveServerGroup=*/true);
			TransitionPhase(MatchLifecyclePhase::Searching);
			g_resetInputEdgesMask.store(0x07u, std::memory_order_release);
			BumpFilterSnapEpoch();
			UpdateOnlineCssMsbtOverrides();
			cemuLog_log(LogType::Force, "[Smash4Online] Deferred SM4M queue start (mode={}) until CSS BaseSnapshot is ready",
				static_cast<int>(mode));
			return true;
		}
		if (!BrawlOnlineCore::StartSearch(mode, connectCode))
		{
			std::lock_guard lk(g_mtx);
			g_onlineCssSession = prevOnlineCssSession;
			g_onlineCssLock = false;
			SetTransientCssErrorLocked("Could not start matchmaking (sign in via launcher)");
			return false;
		}
		ClearPostSetRankedChatAndLeave(/*leaveServerGroup=*/false);
		ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(true);
		TransitionPhase(MatchLifecyclePhase::Searching);
		g_resetInputEdgesMask.store(0x07u, std::memory_order_release);
		BumpFilterSnapEpoch();
		// Defer PracticeScene staging until SM4M QueueAck(status=ok, ticket>0) confirms queue entry
		// so immediate server rejections (cooldown/ban/auth) keep the player on CSS with fighter intact.
		g_waitingRoomState.isRoomWaiting.store(false, std::memory_order_release);
		g_practiceQueueAck.awaiting.store(canPracticeQueue, std::memory_order_release);
		UpdateOnlineCssMsbtOverrides();
		return true;
	}

	namespace Detail
	{
		bool HasAllPracticeQueueCapabilities() noexcept
		{
			return g_hasPracticeUpdateMatchState &&
			       g_hasPracticeActivateHelpers &&
			       g_hasBuildMatchFromCss &&
			       g_hasStateQueueClear &&
			       g_hasStateQueuePush &&
			       g_hasReplaceSceneIfNamed &&
			       g_hasScenePush &&
			       g_hasSceneReqSetName;
		}

		void ExitRoomWaitingRoomToCss() noexcept
		{
			g_pendingEnterPractice.store(false, std::memory_order_release);
			const bool inPracticeNow = g_inPracticeQueue.load(std::memory_order_acquire);
			const bool awaitingPracticeNow = g_awaitingPracticeLaunch.exchange(false, std::memory_order_acq_rel);
			const bool wasInPractice = NeedsPracticeExitToCss(inPracticeNow, awaitingPracticeNow);
			if (wasInPractice)
			{
				g_waitingRoomState.exitPreserveTransport.store(true, std::memory_order_release);
				g_pendingExitPracticeToCss.store(true, std::memory_order_release);
			}
			else
			{
				g_waitingRoomState.isRoomWaiting.store(false, std::memory_order_release);
			}
			{
				std::lock_guard lk(g_mtx);
				g_prePracticeCssPick.Reset();
				g_roomLocalReady = false;
				g_onlineCssLock = wasInPractice;
			}
			BumpFilterSnapEpoch();
			UpdateOnlineCssMsbtOverrides();
			cemuLog_log(LogType::Force,
				"[Smash4Online] Exiting Public Room Waiting Room -> returning to Room CSS (inPractice={}, awaitingPractice={})",
				inPracticeNow ? 1 : 0, awaitingPracticeNow ? 1 : 0);
		}
	} // namespace Detail

	bool StartMatchmaking(BrawlOnlineCore::SearchMode mode, const std::string& connectCode)
	{
		return StartMatchmakingInternal(mode, connectCode, true);
	}

	void CancelMatchmaking()
	{
		if (BrawlOnlineCore::IsAvailable())
			BrawlOnlineCore::CancelSearch();
		g_practiceQueueAck.awaiting.store(false, std::memory_order_release);
		g_pendingEnterPractice.store(false, std::memory_order_release);
		g_waitingRoomState.isRoomWaiting.store(false, std::memory_order_release);
		const bool inPracticeNow = g_inPracticeQueue.load(std::memory_order_acquire);
		const bool awaitingPracticeNow = g_awaitingPracticeLaunch.exchange(false, std::memory_order_acq_rel);
		const bool wasInPractice = NeedsPracticeExitToCss(inPracticeNow, awaitingPracticeNow);
		if (wasInPractice)
		{
			g_waitingRoomState.exitPreserveTransport.store(false, std::memory_order_release);
			g_pendingExitPracticeToCss.store(true, std::memory_order_release);
		}
		BrawlOnlineCore::SearchMode modeCopy = BrawlOnlineCore::SearchMode::Unranked;
		{
			std::lock_guard lk(g_mtx);
			modeCopy = g_activeSearchMode;
			g_prePracticeCssPick.Reset();
			g_deferredQueue.Clear();
			g_searchStartedAt = {};
			g_onlineCssLock = wasInPractice;
			g_pairedCssLocalReady = false;
			g_onlineCssTransientError.clear();
		}
		g_playInSwitchEnteredMs.store(0ull, std::memory_order_release);
		const MatchLifecyclePhase curPhase = GetMatchLifecyclePhase();
		if (curPhase == MatchLifecyclePhase::Searching || curPhase == MatchLifecyclePhase::PlayInSwitching)
			TransitionPhase(Rollback::HasBaseSnapshot() ? MatchLifecyclePhase::CssInteractive : MatchLifecyclePhase::Booting);
		BumpFilterSnapEpoch();
		UpdateOnlineCssMsbtOverrides();
		cemuLog_log(LogType::Force, "[Smash4Online] CancelMatchmaking (mode={}, inPractice={}, awaitingPractice={})",
			static_cast<int>(modeCopy), inPracticeNow ? 1 : 0, awaitingPracticeNow ? 1 : 0);
	}

	void DisconnectPairedPeerStayOnCss(bool remoteInitiated) noexcept
	{
		std::string oppName;
		BrawlOnlineCore::SearchMode mode = BrawlOnlineCore::SearchMode::Unranked;
		bool inRoom = false;
		bool wasSearching = (g_state.load(std::memory_order_acquire) == State::Searching);
		{
			std::lock_guard lk(g_mtx);
			inRoom = g_inRoomSessionMode;
			mode = g_activeSearchMode;
			if (inRoom || mode == BrawlOnlineCore::SearchMode::Ranked)
				return;
			if (!g_pairedCssOpponentName.empty())
				oppName = g_pairedCssOpponentName;
			else if (!g_directOpponentName.empty())
				oppName = g_directOpponentName;
			else
			{
				for (const auto& p : g_activeHandover.players)
				{
					if (!p.isLocal && !p.displayName.empty())
					{
						oppName = p.displayName;
						break;
					}
				}
			}
		}
		if (oppName.empty())
			oppName = "Opponent";

		if (!remoteInitiated)
		{
			// Notify any peer waiting on Direct StageSelectScene immediately (3x S4SS peer-leave burst)
			// and send 3x kDisconnect burst over the preserved WiiuNetAdapter transport.
			SendS4ssPeerLeaveBurst();
			CloseS4ssSocket();
			Rollback::DisengageGameplayMatchRollback(/*preserveTransport=*/false);
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				if (wasSearching)
					BrawlOnlineCore::CancelSearch();
				BrawlOnlineCore::StageSetupEnd();
				BrawlOnlineCore::NotifyMatchSessionEnded();
			}
			ClearPostSetRankedChatAndLeave(/*leaveServerGroup=*/true);
		}
		else
		{
			CloseS4ssSocket();
#if defined(ENABLE_4GLORY_PLUGIN)
			if (IsForGloryMode())
				ForGloryOnline::CoreBackend::ShutdownPreservedTransportSilently();
#endif
			Rollback::DisengageGameplayMatchRollback(/*preserveTransport=*/false, /*sendDisconnectBurst=*/false);
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				if (wasSearching)
					BrawlOnlineCore::CancelSearch();
				BrawlOnlineCore::StageSetupEnd();
				BrawlOnlineCore::NotifyMatchSessionEnded();
			}
			ClearPostSetRankedChatAndLeave(/*leaveServerGroup=*/true);
		}

		g_practiceQueueAck.awaiting.store(false, std::memory_order_release);
		g_pendingEnterPractice.store(false, std::memory_order_release);
		g_inOnlineStageStrike.store(false, std::memory_order_release);
		g_pendingEnterStageSelect.store(false, std::memory_order_release);
		g_sssAnyonePicksActive.store(false, std::memory_order_release);
		g_sssPendingRandomTrigger.store(false, std::memory_order_release);
		g_sssPeerLeftRemote.store(false, std::memory_order_release);
		g_cssDisconnectHoldFrames.store(0, std::memory_order_release);
		for (auto& s : g_srcInput)
			s.holdZ.Reset(/*keepWaitRelease=*/!remoteInitiated);
		g_forceClear1v1P2Panel.store(true, std::memory_order_release);

		{
			std::lock_guard lk(g_mtx);
			for (auto& z : g_pairedUnlockedHoldZ)
				z.Reset(/*keepWaitRelease=*/!remoteInitiated);
			// Stay on Online CSS with local coin/fighter and MRU recent codes preserved,
			// but unlock fighter selection and clear paired / Direct-latched peer state.
			g_pairedRematchState = PairedRematchState::Idle;
			g_pairedRematchCount = 0u;
			g_randomPickMask = 0u;
			g_randomCostumePrefMask = 0u;
			g_offlineLaunchRandomSessionId.clear();
			g_saltyRunbackCount = 0u;
			g_pairedLastStageId = 0xFFu;
			g_pairedAllPeersUnownedDlcStageMask = 0u;
			g_setWins = {};
			g_pairedOpponentName.clear();
			g_holdZTracker.Reset();
			g_charPickActive = false;
			g_rankedCharPickRatedCommitted = false;
			g_rankedCharPickPreCommitMask.store(false, std::memory_order_release);
			g_charPickMyLocked = false;
			g_charPickPeerLocked = false;
			g_charPickPeerFighter = 0xFFu;
			g_charPickPeerCostume = 0u;
			g_charPickPeerPortColor = 0xFFu;
			g_charPickPeerHasHandicap = false;
			g_charPickPeerHandicapIdx = 0u;
			g_charPickPeerHasKeyConfig = false;
			g_charPickPeerKeyConfig.fill(0);
			g_charPickPeerNametag.clear();
			g_charPickPeerName.clear();
			g_cssLast1v1HideP2 = -1;
			g_lastCommittedPanel[1] = {};
			g_pairedCssPeerActive = false;
			g_pairedCssOpponentName.clear();
			g_pairedCssLocalReady = false;
			g_pairedCssRemoteReady = false;
			g_directPeerConnected = false;
			g_directOpponentName.clear();
			g_activeConnectCode.clear();
			g_directRandomStagePoolKey.clear();
			g_onlineCssLock = false;
			g_prePracticeCssPick.Reset();
			g_hasActiveHandover = false;
			g_activeHandover = {};
			g_activeMatchId.clear();
			g_activeGameNumber = 0u;
			g_desyncTrack.replayActiveForCurrentLaunch = false;
			g_hasPendingNetHandover = false;
			g_pendingNetHandover = {};
			g_pendingReenterStageSelectAfterCss = false;
			g_sssEnterTransition.Reset();
			g_deferredQueue.Clear();
			g_searchStartedAt = {};
			g_sssAnyonePicksCoord.Clear();
			g_sssPageSyncCrdt.Clear();
			g_cssMsbtRefreshPending = true;
			if (remoteInitiated)
				SetTransientCssErrorLocked(oppName + " disconnected", 4);
			else
				g_onlineCssTransientError.clear();
		}

		const MatchLifecyclePhase curPhase = GetMatchLifecyclePhase();
		if (curPhase == MatchLifecyclePhase::Searching ||
		    curPhase == MatchLifecyclePhase::ReturningToCss ||
		    curPhase == MatchLifecyclePhase::StageStriking)
		{
			TransitionPhase(Rollback::HasBaseSnapshot() ? MatchLifecyclePhase::CssInteractive : MatchLifecyclePhase::Booting);
		}
		g_pendingCssSfx.store(2u, std::memory_order_release);
		BumpFilterSnapEpoch();
		UpdateOnlineCssMsbtOverrides();
		cemuLog_log(LogType::Force, "[Smash4Online] Slippi Hold-Z CSS disconnect complete (remote={}, mode={}, peer='{}') - stayed on unlocked CSS",
			remoteInitiated ? 1 : 0, static_cast<int>(mode), oppName);
	}


	namespace Detail
	{
		void FinishPendingViewingResultsRoomReturn() noexcept
		{
			bool shouldNotify = false;
			{
				std::lock_guard lk(g_mtx);
				if (g_viewingResultsPendingRoomReturn)
				{
					g_viewingResultsPendingRoomReturn = false;
					shouldNotify = true;
				}
			}
			if (shouldNotify && BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				BrawlOnlineCore::StageSetupEnd();
				BrawlOnlineCore::NotifyMatchSessionEnded();
				BrawlOnlineCore::ChatLeaveMatchGroup();
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode())
					ForGloryOnline::Extensions::ClearRankedSssSet();
#endif
			}
		}
	} // namespace Detail

	OverlayHudState GetOverlayHudState()
	{
		OverlayHudState out{};
		if (!g_enabled.load(std::memory_order_relaxed))
			return out;
		out.active = true;
		const MatchLifecyclePhase curPhase = GetMatchLifecyclePhase();
		out.state = MatchLifecyclePhaseToState(curPhase);
		if (curPhase == MatchLifecyclePhase::ViewingResults)
		{
			std::lock_guard lk(g_mtx);
			out.viewingResultsActive = true;
			out.viewingResultsCountdownSec =
				ComputeViewingResultsCountdownSeconds(g_viewingResultsBo3, g_viewingResultsFrames);
		}
		out.roomRulesCasualBtnHovered = g_roomRulesCasualBtnHovered.load(std::memory_order_acquire);

		const auto netHud = (out.state == State::InMatchRollback) ? Rollback::GetNetHudMetrics() : Rollback::NetHudMetrics{};
		const auto now = std::chrono::steady_clock::now();
		BrawlOnlineCore::SearchMode sm = BrawlOnlineCore::SearchMode::Unranked;
		std::string code;
		std::chrono::steady_clock::time_point searchStart{};
		std::string transientErr;
		int activeLocalSlot = 0;
		std::string activeMatchId;
		MatchSetup snapSetup{};
		{
			std::lock_guard lk(g_mtx);
			sm = g_activeSearchMode;
			code = g_activeConnectCode;
			searchStart = g_searchStartedAt;
			out.searchMode = sm;
			out.onlineCssSession = g_onlineCssSession;
			out.onOnlineCss = !g_inNativeRuleFlow.load(std::memory_order_acquire) &&
				CanRouteOnlineCssInput(curPhase, g_onlineCssSession, g_onCssLive, g_inMeleeScene.load(std::memory_order_acquire));
			out.cssSceneVisible = g_onlineCssSession && g_onCssLive &&
				!g_inNativeRuleFlow.load(std::memory_order_acquire) &&
				!g_inMeleeScene.load(std::memory_order_acquire);
			out.sssSceneLive = (g_sssLifecycle.load(std::memory_order_acquire) == SssSceneLifecycle::Live);
			out.inRoomMode = g_inRoomSessionMode;
			out.inNativeRoomRules = g_inNativeRuleFlow.load(std::memory_order_acquire);
			out.hideRoomCode = IsRoomCodeHidden();
			out.inPracticeQueue = g_inPracticeQueue.load(std::memory_order_acquire);
			out.practiceCancelHoldProgress = out.inPracticeQueue
				? ComputePracticeCancelHoldProgress(g_practiceCancelHoldFrames.load(std::memory_order_acquire))
				: 0.0f;
			out.cssLocked = g_onlineCssLock || (out.state == State::Searching) || g_roomLocalReady || g_pairedCssLocalReady;
			out.localCoinPlaced = g_localCoinPlaced;
			out.localFighterId = g_localLiveFighterId;
			out.localCostumeId = g_localLiveCostumeId;
			out.targetCode = code;
			const uint32_t activeVtbl = g_activeMenuViewVtbl.load(std::memory_order_acquire);
			const int32_t activeViewId = g_activeMenuViewId.load(std::memory_order_acquire);
			if (ShouldAutoDismissWithFriendsModal(
			        g_codePrompt,
			        g_currentScene,
			        activeVtbl,
			        activeViewId,
			        out.state))
			{
				cemuLog_log(LogType::Force,
					"[Smash4OnlineUI] Auto-dismissing WithFriendsMenu (scene='{}', vtbl=0x{:08x}, viewId={}, state={})",
					g_currentScene, activeVtbl, activeViewId, static_cast<int>(out.state));
				ArmModalCloseDrainIfPromptOpenLocked();
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				BumpFilterSnapEpoch();
			}
			out.codePrompt = g_codePrompt;
			out.codePromptError = g_codePromptError;
			out.roomLocalReady = g_roomLocalReady;
			out.roomBarFocused = g_roomBarFocused;
			out.roomBarFocusIdx = g_roomBarFocusIdx;
			if (g_directKickHoldSlot >= 0)
			{
				out.roomKickHoldSlot = g_directKickHoldSlot;
				out.roomKickHoldProgress = std::min(1.0f, static_cast<float>(g_directKickHoldFrames) / 48.0f);
			}
			else
			{
				out.roomKickHoldSlot = g_roomKickHoldSlot;
				out.roomKickHoldProgress = (g_roomKickHoldSlot >= 0) ? std::min(1.0f, static_cast<float>(g_roomKickHoldFrames) / 48.0f) : 0.0f;
			}
			out.roomRules = g_roomRules;
			out.roomRulesTab = g_roomRulesTab;
			out.roomStageSwitchCursor = g_roomStageSwitchCursor;
			if (!g_roomRulesToast.empty() && now < g_roomRulesToastUntil)
				out.roomRulesToast = g_roomRulesToast;
			out.availableRulesets = g_availableRulesets;
			out.selectedRulesetIdx = g_selectedRulesetIdx;
			{
				bool hasTransportDelay = false;
				int transportDelay = -1;
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode() && ForGloryOnline::CoreBackend::IsActive())
				{
					if (auto* tr = ForGloryOnline::CoreBackend::GetTransportAdapter(); tr && tr->IsConnected())
					{
						hasTransportDelay = true;
						transportDelay = tr->InputDelay();
					}
				}
#endif
				out.localInputDelay = ResolveLiveOnlineSessionInputDelay(
					out.state == State::InMatchRollback,
					netHud.connected,
					netHud.inputDelay,
					hasTransportDelay,
					transportDelay,
					Rollback::GetEffectiveInputDelay());
			}
			out.withFriendsCursor = g_withFriendsCursor;
			out.roomRulesCursor = g_roomRulesCursor;
			out.pingPopupCursor = g_pingPopupCursor;
			out.pingCheckMySubmitted = (g_pingCheckActive && g_pingCheckMyAnswer != 0u);
			out.pingCheckWaitingPeer = (g_pingCheckActive && g_pingCheckMyAnswer == 1u && g_pingCheckPeerAnswer == 0u);
			out.keypadText = g_keypadText;
			out.keypadGhostSuffix = g_keypadGhostSuffix;
			out.keypadSuggestionFull = g_keypadSuggestionFull;
			out.keypadCursorRow = g_keypadRow;
			out.keypadCursorCol = g_keypadCol;
			out.recentCodes = g_recentCodes;
			out.recentCodeIdx = g_recentCodeIdx;
			if (g_onlineMenuBlockedNotice && now < g_onlineMenuBannerUntil)
			{
				out.onlineMenuBlockedNotice = true;
				out.onlineMenuBannerText = g_onlineMenuBannerText;
			}
			if (out.roomBarFocused)
			{
				static constexpr const char* kBarTips[4] = {
					"Room Rules & Set Format",
					"Cycle Teams Mode (Host)",
					"Cycle Room Visibility (Host)",
					"Toggle Sit Out / Play",
				};
				if (out.roomBarFocusIdx >= 0 && out.roomBarFocusIdx < 4)
					out.roomBarHoverTooltip = kBarTips[out.roomBarFocusIdx];
				else if (out.roomBarFocusIdx >= 4 && out.roomBarFocusIdx < 8)
					out.roomBarHoverTooltip = "P" + std::to_string(out.roomBarFocusIdx - 3) + ": Hold A to Kick / Click to Toggle";
			}
			out.inMatchNet = (out.state == State::InMatchRollback && g_activeSetup.startNetSession);
			const bool rankedBlind = g_activeSetup.rankedMode && IsRankedOpponentBlind();
			out.rankedBlindActive = rankedBlind;
			activeLocalSlot = (!g_activeHandover.matchId.empty())
				? std::clamp(g_activeHandover.localSlot, 0, 7)
				: ((g_inRoomSessionMode && g_lastRoomLocalSlot >= 0) ? g_lastRoomLocalSlot : 0);
			activeMatchId = g_activeHandover.matchId;
			snapSetup = g_activeSetup;
			if (out.state == State::InMatchRollback && g_inMeleeScene.load(std::memory_order_acquire))
			{
				bool hasOnlinePlayerIdentity = g_activeSetup.startNetSession || g_onlineCssSession ||
					g_inRoomSessionMode || !g_activeHandover.matchId.empty();
				if (!hasOnlinePlayerIdentity)
				{
					for (uint32_t s = 0u; s < 8u; ++s)
					{
						if (g_activeSetup.players[s].active && !g_activeSetup.players[s].displayName.empty())
						{
							hasOnlinePlayerIdentity = true;
							break;
						}
					}
				}
				if (hasOnlinePlayerIdentity)
				{
					uint8_t hudCount = 0u;
					for (uint32_t s = 0u; s < 8u && hudCount < 8u; ++s)
					{
						const auto& ps = g_activeSetup.players[s];
						if (!ps.active)
							continue;
						auto& dst = out.matchHudPlayers[hudCount++];
						dst.active = true;
						dst.slot = static_cast<uint8_t>(s);
						dst.teamId = ps.teamId;
						dst.isTeamBattle = g_activeSetup.teamBattle;
						if (rankedBlind && static_cast<int>(s) != activeLocalSlot)
						{
							dst.displayName = "[Hidden]";
							dst.connectCode.clear();
						}
						else
						{
							// BrawlOnline match_hud.cpp parity: Display Name ONLY under percent HUD (zero connect code).
							dst.displayName = !ps.displayName.empty() ? ps.displayName : ps.connectCode;
							dst.connectCode.clear();
						}
					}
					out.matchHudPlayerCount = hudCount;
				}
			}
			out.setGameNumber = std::max<uint32_t>(1u, g_activeGameNumber);
			out.setWinsP1 = g_setWins[0];
			out.setWinsP2 = g_setWins[1];
			const bool matchDecided = ShouldSuppressDisconnectUi(curPhase, g_activeGameNumber, g_recordedResultForGame);
			out.peerDisconnected = !matchDecided && (g_peerDisconnectedLatched || netHud.peerDisconnected);
			out.disconnectCountdownFrames = matchDecided ? 0 : g_disconnectCountdownFrames;
			out.inTwosPartyMode = g_inTwosPartyMode;
			out.directPeerConnected = g_directPeerConnected;
			const bool pairedActive = (g_pairedRematchState == PairedRematchState::ActiveOnCss);
			out.pairedRematchActive = pairedActive;
			out.pairedLocalReady = pairedActive && g_charPickMyLocked;
			out.pairedPeerReady = pairedActive && g_charPickPeerLocked;
			out.pairedPeerFighterId = pairedActive ? g_charPickPeerFighter : 0xFFu;
			out.pairedPeerCostumeId = pairedActive ? g_charPickPeerCostume : 0u;
			out.holdZDisconnectProgress = pairedActive ? g_holdZTracker.Progress() : 0.0f;
			out.pairedGamesPlayed = g_pairedRematchCount;
			out.pairedCssPeerActive = pairedActive || g_pairedCssPeerActive;
			const bool pairedNow = pairedActive || g_pairedCssPeerActive || g_directPeerConnected;
			const bool directCodeLatched = !g_activeConnectCode.empty();
			const bool searchingUnpaired = (out.state == State::Searching) && !pairedNow;
			const bool qcOpenNow = g_quickChatOpen.load(std::memory_order_acquire);
			out.cssDisconnectPillActive = !pairedActive && CanHoldZDisconnectOnCss(
				out.onOnlineCss, out.inRoomMode, sm, g_codePrompt, qcOpenNow,
				pairedNow, directCodeLatched, searchingUnpaired);
			out.cssDisconnectHoldProgress = out.cssDisconnectPillActive
				? std::clamp(
					static_cast<float>(g_cssDisconnectHoldFrames.load(std::memory_order_acquire)) /
					static_cast<float>(kCssDisconnectHoldFrames),
					0.0f, 1.0f)
				: 0.0f;
			if (pairedActive && !g_pairedOpponentName.empty())
				out.opponentName = g_pairedOpponentName;
			else if (out.onOnlineCss && out.opponentName.empty())
			{
				if (!g_pairedCssOpponentName.empty())
					out.opponentName = g_pairedCssOpponentName;
				else if (!g_directOpponentName.empty())
					out.opponentName = g_directOpponentName;
			}
			out.pingCheckRttMs = g_pingCheckMeasuredMs;
			if (g_pingCheckActive)
			{
				const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - g_pingCheckOpenedAt).count();
				out.pingCheckSecondsLeft = static_cast<int>(std::clamp<long long>(15 - elapsed, 0, 15));
			}
			out.charPickActive = g_charPickActive;
			out.charPickMyLocked = g_charPickMyLocked;
			out.charPickPeerLocked = g_charPickPeerLocked;
			if (g_charPickActive)
			{
				const int mySlot = std::clamp(g_charPickHandover.localSlot, 0, 7);
				const bool cpRanked = (g_charPickHandover.mode == BrawlOnlineCore::SearchMode::Ranked);
				const bool cpIsDoubles = g_activeSetup.teamBattle ||
					(g_charPickHandover.mode == BrawlOnlineCore::SearchMode::Twos);
				std::string rawPeerLabel = g_charPickPeerName;
				if (cpIsDoubles && mySlot >= 0 && mySlot < 4)
				{
					const uint8_t myTeam = g_activeSetup.players[mySlot].teamId;
					std::string oppPair;
					for (int s = 0; s < 4; ++s)
					{
						if (s == mySlot || !g_activeSetup.players[s].active)
							continue;
						if (g_activeSetup.players[s].teamId == myTeam)
							continue;
						const std::string& nm = g_activeSetup.players[s].displayName;
						if (nm.empty())
							continue;
						if (!oppPair.empty())
							oppPair += " & ";
						oppPair += nm;
					}
					if (!oppPair.empty())
						rawPeerLabel = oppPair;
				}
				const std::string shownPeer = ResolveMaskedRankedPeerName(
					cpRanked, IsRankedOpponentNameMasked(), rawPeerLabel, "");
				const std::string decidedStageName = (g_charPickWinnerSlot >= 0 &&
				                                      g_activeSetup.stageId != 0u &&
				                                      g_activeSetup.stageId != 0xFFu)
					? Smash4StageDisplayName(g_activeSetup.stageId, g_activeSetup.stageForm)
					: std::string{};
				out.charPickLocalSlot = mySlot;
				out.charPickWinnerSlot = g_charPickWinnerSlot;
				out.charPickPeerName = !shownPeer.empty() ? shownPeer : std::string("opponent");
				out.charPickTurnSlot = ComputeCharPickTurnSlot(
					true, g_charPickWinnerSlot, mySlot, g_charPickMyLocked, g_charPickPeerLocked);
				const int liveCpSecs = ComputeCharPickSecondsLeft(now, g_charPickDeadline);
				out.charPickSeconds = ResolveCanonicalCharPickDisplaySeconds(
					out.onOnlineCss, true, pairedActive, liveCpSecs, g_cssLastCharPickSecRendered);
				if (g_charPickWinnerSlot >= 0 && g_charPickPeerLocked && g_charPickPeerFighter != 0xFFu)
				{
					out.charPickWinnerFighter = IsRandomFighterId(g_charPickPeerFighter)
						? std::string("Random")
						: std::string(CanonicalSmash4FighterNameWithCostume(g_charPickPeerFighter, g_charPickPeerCostume));
				}
				if (!pairedActive)
				{
					out.charPickStatusStrip = FormatRankedCharPickStatusStrip(
						g_charPickWinnerSlot, mySlot, g_charPickMyLocked, g_charPickPeerLocked,
						g_charPickPeerFighter, shownPeer, out.charPickSeconds,
						decidedStageName, cpIsDoubles, g_charPickPeerCostume);
				}
			}
			out.desyncDetectedInGame = g_desyncDetectedInGame;
			out.desyncRecoveryCount = g_desyncRecoveryCount;
			out.desyncCountdownFrames = g_desyncCountdownFrames;
			out.pauseQuitHintFrames = ShouldShowPauseQuitHintForMatch(g_activeSetup.rankedMode, g_activeSetup.pauseEnabled)
				? g_pauseQuitHintFrames.load(std::memory_order_acquire)
				: 0;
			out.localPadIsGc = (static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)) == LocalPadSource::GameCube);
			out.hasPortColorPatch = (ResolvePatchPortColorTableVa() != 0u);
			if (!g_quickChatBanner.empty() && now < g_quickChatUntil)
				out.quickChatBanner = g_quickChatBanner;
			if (!g_onlineCssTransientError.empty() && now < g_onlineCssErrorUntil)
				transientErr = g_onlineCssTransientError;
		}
		if (out.inMatchNet)
		{
			if (!netHud.remoteName.empty())
				out.opponentName = netHud.remoteName;
			if (!netHud.remoteCode.empty())
				out.opponentCode = netHud.remoteCode;
			out.opponentPingMs = netHud.avgPingMs;
			out.liveJitterMs = netHud.jitterMs;
			out.liveNetRoute = netHud.route;
			out.rollbackDepth = static_cast<int>(netHud.maxRollbackDepth);
			out.inputDelay = netHud.inputDelay;
		}
		{
			static const bool kShowAdvNetStats = []() {
#if defined(ENABLE_4GLORY_PLUGIN)
				const char* envVal = std::getenv("FORGLORY_ADVANCED_NET_STATS");
				return ForGloryOnline::ResolveShowAdvancedNetStats(false, envVal);
#else
				return false;
#endif
			}();
			out.showAdvancedNetStats = kShowAdvNetStats;
		}
		out.preMatchWaitingPeer = g_preMatchWaitingPeer.load(std::memory_order_acquire);
		out.preMatchWaitSeconds = static_cast<uint32_t>(g_preMatchWaitElapsedMs.load(std::memory_order_acquire) / 1000ull);
		out.liveSimFrame = netHud.simFrame;
		out.liveStallMs = netHud.stallMs;
		if (out.state == State::InMatchRollback && out.inMatchNet)
		{
			const uint64_t nowUs = static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count());
			std::lock_guard slk(g_slowNoticeMtx);
			g_slowNoticeTracker.PruneExpiredOsd(nowUs);
			for (const auto& osd : g_slowNoticeTracker.ActiveOsdNotices())
			{
				const float alpha = osd.AlphaAt(nowUs);
				if (alpha > 0.01f)
					out.slowPeerOsdNotices.push_back({osd.text, alpha, osd.colorArgb});
			}
		}
		if (out.preMatchWaitingPeer)
		{
			if (out.opponentPingMs < 0 && netHud.avgPingMs >= 0)
				out.opponentPingMs = netHud.avgPingMs;
			if (out.opponentName.empty())
			{
				if (!netHud.remoteName.empty())
				{
					out.opponentName = netHud.remoteName;
				}
				else
				{
					std::lock_guard lk(g_mtx);
					if (!g_rankedOpponentName.empty())
						out.opponentName = ResolveMaskedRankedPeerName(
							g_activeSearchMode == BrawlOnlineCore::SearchMode::Ranked,
							IsRankedOpponentNameMasked(), g_rankedOpponentName, "Opponent");
					else if (!g_pairedOpponentName.empty())
						out.opponentName = g_pairedOpponentName;
					else if (!g_directOpponentName.empty())
						out.opponentName = g_directOpponentName;
					else if (g_hasActiveHandover)
					{
						int remoteCount = 0;
						std::string firstRemote;
						for (const auto& p : g_activeHandover.players)
						{
							if (p.isLocal)
								continue;
							++remoteCount;
							if (firstRemote.empty() && !p.displayName.empty())
								firstRemote = p.displayName;
						}
						out.opponentName = (remoteCount > 1) ? "players" : firstRemote;
					}
				}
			}
		}

		if (out.codePrompt == CodePromptKind::WithFriendsMenu)
		{
			out.codePromptTitle = std::string(BrandName()) + " - With Friends";
			out.codePromptHint = "Choose Direct 1v1, Create Room, or Join Room (2-4P Rollback)";
		}
		else if (out.codePrompt == CodePromptKind::DirectConnectCode)
		{
			out.codePromptTitle = "DIRECT 1V1 - CONNECT CODE";
			out.codePromptHint = "Enter opponent connect code (e.g. ABCD#123)";
		}
		else if (out.codePrompt == CodePromptKind::JoinRoomCode)
		{
			out.codePromptTitle = "JOIN ROOM - ROOM CODE";
			out.codePromptHint = "Enter 6-character room code (e.g. BMEMY7)";
		}
		else if (out.codePrompt == CodePromptKind::RoomRulesModal)
		{
			out.codePromptTitle = "ROOM RULES & SET FORMAT";
			out.codePromptHint = "Configure set format, stage choice, stocks & timer";
		}
		else if (out.codePrompt == CodePromptKind::RankedPingPopup)
		{
			out.codePromptTitle = "HIGH PING WARNING";
			out.codePromptHint = "Connection ping is high. Play anyway or cancel without penalty?";
		}
		else if (out.codePrompt == CodePromptKind::RulesetCode)
		{
			out.codePromptTitle = "RULESET CODE";
			out.codePromptHint = "Enter 6-letter ruleset code (consonants only)";
		}

		BrawlOnlineCore::SearchStatus st{};
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			EnsureHideRoomCodePrefLoaded(acc.uid);
			out.hideRoomCode = IsRoomCodeHidden();
			out.loggedIn = acc.loggedIn;
			out.accountName = acc.displayName;
			out.connectCode = acc.connectCode;
			out.rankedRating = acc.rankedRating;
			out.showRank = acc.showRank;
			const auto rk = BrawlOnlineCore::GetRankedRankInfo();
			out.rankedSetsPlayed = rk.setsPlayed;
			out.rankedRatingReady = (rk.state == 2u);
			if (rk.state == 2u)
			{
				if (rk.rating > 0.0f)
					out.rankedRating = rk.rating;
				out.hasRankedRatingChange = rk.hasChange;
				out.rankedRatingChange = rk.change;
			}
			if (acc.loggedIn)
			{
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode())
				{
					out.accountTag = smash4_online::plugins::format_online_menu_header(acc.displayName, acc.connectCode);
				}
				else
#endif
				{
					out.accountTag = acc.displayName;
					if (!acc.connectCode.empty() && acc.connectCode != acc.displayName)
						out.accountTag += " (" + acc.connectCode + ")";
				}
				if (acc.rankedRating > 0.0f)
					out.accountTag += "  " + std::to_string(static_cast<int>(acc.rankedRating + 0.5f)) + " Elo";
			}
			else
			{
				out.accountTag = std::string(BrandName()) + " (Sign in via launcher)";
			}

			st = BrawlOnlineCore::GetSearchStatus();
			if (!st.errorMessage.empty())
				out.errorLine = st.errorMessage;
			if (st.state == BrawlOnlineCore::SearchState::PlayInSwitching && st.playIn.has_value())
			{
				out.playInSwitchCurtainActive = true;
				out.playInSwitchModName = !st.playIn->modName.empty()
					? st.playIn->modName
					: std::string("matched mod");
				out.playInSwitchOpponentTag = st.playIn->opponentTag;
				out.playInSwitchModeLabel = (st.playIn->mode == "ranked")
					? std::string("Ranked 1v1")
					: std::string("Unranked 1v1");
			}
			else if (out.state == State::PlayInSwitching)
			{
				out.playInSwitchCurtainActive = true;
				out.playInSwitchModName = "matched mod";
			}
			if (!out.inRoomMode && (sm == BrawlOnlineCore::SearchMode::Unranked || sm == BrawlOnlineCore::SearchMode::Ranked))
			{
				const auto mmSum = BrawlOnlineCore::GetMultiModSearchSummary(sm);
				out.cssMultiModAvailable = mmSum.hasAltProfiles && !mmSum.pairedRequeue;
				out.cssMultiModOnlyThis = mmSum.onlyThis;
				out.cssMultiModSummary = mmSum.summaryLabel;
				if (mmSum.pairedRequeue && !mmSum.pairedOpponentTag.empty() && out.opponentName.empty())
					out.opponentName = mmSum.pairedOpponentTag;
			}
			if (st.match.has_value())
			{
				for (const auto& p : st.match->players)
				{
					if (!p.isLocal)
					{
						out.opponentName = p.displayName;
						out.opponentCode = p.connectCode;
						break;
					}
				}
			}

			// Milestone 3: Room summary (matches docs/design/rooms.md - hides code when Invite-only)
			const auto room = GetEffectiveRoomSnapshot();
			out.roomSnapshot = room;
			out.roomRotationPolicy = room.rotationPolicy;
			out.roomActiveSeatCap = room.activeSeatCap;
			out.roomMaxWinStreak = room.maxWinStreak;
			out.roomWinStreakSlot = room.winStreakSlot;
			out.roomWinStreakCount = room.winStreakCount;
			out.roomWinStreakHolderName.clear();
			if (room.inRoom && room.winStreakSlot < room.slots.size() && room.slots[room.winStreakSlot].occupied)
			{
				const auto& ws = room.slots[room.winStreakSlot];
				out.roomWinStreakHolderName = !ws.name.empty() ? ws.name : ("P" + std::to_string(room.winStreakSlot + 1u));
			}
			out.roomBenchEntries = BuildRoomBenchEntries(room);
			if (out.inRoomMode && room.inRoom)
			{
				const bool hasLocalSl =
					(room.localSlot >= 0 && room.localSlot < static_cast<int>(room.slots.size()));
				const bool localSittingOut = hasLocalSl && room.slots[static_cast<size_t>(room.localSlot)].sittingOut;
				const bool localWatching = hasLocalSl && room.slots[static_cast<size_t>(room.localSlot)].watching;
				bool mockActiveSnap = false;
				{
					std::lock_guard lk(g_mtx);
					mockActiveSnap = g_mockRoomActive;
				}
				const bool liveBackend = (!mockActiveSnap && BrawlOnlineCore::IsAvailable() && g_coreInited);
				const bool authLocalReady = (!liveBackend || !hasLocalSl)
					? true
					: room.slots[static_cast<size_t>(room.localSlot)].ready;
				if (localSittingOut || localWatching || room.joining || !authLocalReady)
				{
					bool needFreshVerify = false;
					bool cleared = false;
					bool roomReadyAfter = out.roomLocalReady;
					bool cssLockedAfter = out.cssLocked;
					if (localSittingOut || localWatching || room.joining)
					{
						std::lock_guard lk(g_mtx);
						cleared = ReconcileRoomLocalReadyAndCssLock(
							true, room.localSlot, localSittingOut, localWatching,
							g_charPickActive, g_roomLocalReady, g_onlineCssLock,
							room.joining, authLocalReady);
						if (cleared)
						{
							g_lastReportedRoomReady = false;
							g_cssLastRoomLockSig = 0u;
						}
						roomReadyAfter = g_roomLocalReady;
						cssLockedAfter = g_onlineCssLock || (out.state == State::Searching) ||
							g_roomLocalReady || g_pairedCssLocalReady;
					}
					else
					{
						std::lock_guard lk(g_mtx);
						needFreshVerify = (g_roomLocalReady || (!g_charPickActive && g_onlineCssLock));
					}
					if (needFreshVerify)
					{
						const auto freshRoom = GetEffectiveRoomSnapshot();
						std::lock_guard lk(g_mtx);
						if (freshRoom.inRoom && !g_mockRoomActive && BrawlOnlineCore::IsAvailable() && g_coreInited)
						{
							const bool freshHasSl =
								(freshRoom.localSlot >= 0 && freshRoom.localSlot < static_cast<int>(freshRoom.slots.size()));
							const bool freshSit = freshHasSl && freshRoom.slots[static_cast<size_t>(freshRoom.localSlot)].sittingOut;
							const bool freshWatch = freshHasSl && freshRoom.slots[static_cast<size_t>(freshRoom.localSlot)].watching;
							const bool freshAuthReady = freshHasSl ? freshRoom.slots[static_cast<size_t>(freshRoom.localSlot)].ready : true;
							cleared = ReconcileRoomLocalReadyAndCssLock(
								true, freshRoom.localSlot, freshSit, freshWatch,
								g_charPickActive, g_roomLocalReady, g_onlineCssLock,
								freshRoom.joining, freshAuthReady);
							if (cleared)
							{
								g_lastReportedRoomReady = false;
								g_cssLastRoomLockSig = 0u;
							}
							roomReadyAfter = g_roomLocalReady;
							cssLockedAfter = g_onlineCssLock || (out.state == State::Searching) ||
								g_roomLocalReady || g_pairedCssLocalReady;
						}
					}
					out.roomLocalReady = roomReadyAfter;
					out.cssLocked = cssLockedAfter;
					if (cleared)
						BumpFilterSnapEpoch();
				}
			}
			if (room.inRoom || room.joining)
			{
				int occ = 0, rdy = 0, openCnt = 0;
				for (const auto& sl : room.slots)
				{
					if (sl.open) ++openCnt;
					if (sl.occupied) { ++occ; if (sl.ready) ++rdy; }
				}
				if (room.inRoom)
				{
					const bool inv = room.inviteOnly || room.visibility == BrawlOnlineCore::RoomVisibility::Invite;
					std::string codeStr = " (Invite Only)";
					if (!inv && !room.code.empty())
					{
						codeStr = out.hideRoomCode
							? (" " + std::string(room.code.size(), '*'))
							: (" " + room.code);
					}
					out.roomSummary = "Room" + codeStr + " [" + std::to_string(occ) + "/" + std::to_string(std::max(openCnt, 2)) + ", " + std::to_string(rdy) + " ready]";
					if (!room.statusText.empty())
						out.roomSummary += " - " + room.statusText;
				}
				else
				{
					out.roomSummary = room.statusText.empty() ? "Connecting to room..." : room.statusText;
				}
				if (room.error && !room.statusText.empty())
					out.errorLine = room.statusText;
			}

			// Milestone 3: Stage Striking & Counterpicking line
			const auto ss = BrawlOnlineCore::StageSetupCurrent();
			if (ss.active)
			{
				std::string line = !ss.text.empty() ? ss.text : (ss.myTurn ? "Your turn" : "Opponent's turn");
				if (ss.seconds > 0)
					line += " (" + std::to_string(ss.seconds) + "s)";
				if (!ss.selectable.empty())
				{
					line += " [";
					for (size_t i = 0; i < ss.selectable.size(); ++i)
					{
						if (i > 0) line += ", ";
						line += Smash4StageShortName(ss.selectable[i]);
					}
					line += "]";
				}
				out.stageStrikeLine = std::move(line);
				std::lock_guard lk(g_mtx);
				for (int s = 0; s < 4; ++s)
				{
					const auto& ps = g_activeSetup.players[s];
					if (!ps.active)
						continue;
					out.sssSlotActive[s] = true;
					out.sssPlayerNames[s] = !ps.displayName.empty() ? ps.displayName
						: (!ps.nametag.empty() ? ps.nametag : ("P" + std::to_string(s + 1)));
					out.sssFighterNames[s] = ShouldShowSssCardAsRandom(ps)
						? std::string("Random")
						: std::string(CanonicalSmash4FighterNameWithCostume(ps.fighterId, ps.costumeId));
				}
				if (!ss.dsrLocked.empty())
				{
					std::string dsr;
					for (size_t i = 0; i < ss.dsrLocked.size(); ++i)
					{
						if (i > 0) dsr += ", ";
						dsr += Smash4StageShortName(ss.dsrLocked[i]);
					}
					out.sssDsrLockedText = "DSR Locked: " + dsr;
				}
				out.sssDsrLockedStages = ss.dsrLocked;
				out.sssStruckStages = ss.struck;
				out.sssRemoteHoverStageId = -1;
				out.sssRemoteHoverSlot = -1;
				std::string hov;
				const int mySssSlot = g_hasActiveHandover ? g_activeHandover.localSlot : -1;
				for (int s = 0; s < 4; ++s)
				{
					if (!g_s4ssRemoteHover[s].valid || g_s4ssRemoteHover[s].stageId == 0xFFu)
						continue;
					if (out.sssRemoteHoverStageId < 0 && s != mySssSlot)
					{
						out.sssRemoteHoverStageId = static_cast<int>(g_s4ssRemoteHover[s].stageId);
						out.sssRemoteHoverSlot = s;
					}
					if (!hov.empty()) hov += "  |  ";
					hov += "P" + std::to_string(s + 1) + ": " + Smash4StageShortName(g_s4ssRemoteHover[s].stageId) +
						(g_s4ssRemoteHover[s].isOmega ? " [Ω]" : "");
				}
				if (out.sssRemoteHoverStageId < 0)
				{
					for (int s = 0; s < 4; ++s)
					{
						if (g_s4ssRemoteHover[s].valid && g_s4ssRemoteHover[s].stageId != 0xFFu)
						{
							out.sssRemoteHoverStageId = static_cast<int>(g_s4ssRemoteHover[s].stageId);
							out.sssRemoteHoverSlot = s;
							break;
						}
					}
				}
				out.sssRemoteHoverText = std::move(hov);
				if (ss.anyonePicks)
				{
					out.sssLegendText = "A: Pick Stage  |  START: Random  |  L/R: Pages";
				}
				else
				{
					out.sssLegendText = ss.myTurn
						? (ss.isStriking ? "X: Strike Starter" : (ss.type == BrawlOnlineCore::StageStepType::Ban ? "X: Ban Stage" : "A: Pick Stage"))
						: "Waiting for opponent...";
					if (out.inRoomMode && ss.myTurn && !ss.isStriking && ss.type == BrawlOnlineCore::StageStepType::Pick &&
					    ss.alternateStages)
						out.sssLegendText += "  |  Y: Omega";
				}
			}

			out.is4xmCompactCss = Is4xmSssCompactHeader();

			// Independent Stage Select cursors (Direct 1v1, Rooms, and Ranked SSS)
			bool allowSssCursors = g_inOnlineStageStrike.load(std::memory_order_acquire) || out.state == State::StageStriking;
#if defined(ENABLE_4GLORY_PLUGIN)
			if (allowSssCursors && IsForGloryMode() && ForGloryOnline::Extensions::IsRankedSssActive() &&
			    !ForGloryOnline::Extensions::IsRankedSssSceneReadyForOverlay())
			{
				allowSssCursors = false;
			}
#endif
			if (allowSssCursors)
			{
				const uint64_t nowMs = static_cast<uint64_t>(
					std::chrono::duration_cast<std::chrono::milliseconds>(
						std::chrono::steady_clock::now().time_since_epoch()).count());
				out.sssCursors.active = true;
				out.sssCursors.nowMs = nowMs;
				out.sssCursors.localPage = g_s4ssLocalCursorPage.load(std::memory_order_relaxed);
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode() && ForGloryOnline::Extensions::IsRankedSssActive())
				{
					out.sssCursors.rankedModal = true;
					out.sssCursors.drawerOpen = ForGloryOnline::Extensions::IsRankedSssDrawerOpenNow();
					out.sssCursors.isLocalTurn = ForGloryOnline::Extensions::CanLocalSlotActOnRankedSss();
					out.sssCursors.activeTurnSlot = ForGloryOnline::Extensions::GetRankedSssActiveTurnSlot();
				}
				else if (!ss.anyonePicks && ss.active && ss.actorSlot >= 0 && ss.actorSlot < 4)
				{
					out.sssCursors.activeTurnSlot = ss.actorSlot;
				}
#else
				if (!ss.anyonePicks && ss.active && ss.actorSlot >= 0 && ss.actorSlot < 4)
				{
					out.sssCursors.activeTurnSlot = ss.actorSlot;
				}
#endif
				float lnx = -1.0f;
				float lny = -1.0f;
				if (g_s4ssLocalCursorValid.load(std::memory_order_acquire) &&
				    DecodeSssCursorCoord(g_s4ssLocalCursorX.load(std::memory_order_relaxed), lnx) &&
				    DecodeSssCursorCoord(g_s4ssLocalCursorY.load(std::memory_order_relaxed), lny) &&
				    !(lnx == 0.0f && lny == 0.0f))
				{
					out.sssCursors.localValid = true;
					out.sssCursors.localNormX = lnx;
					out.sssCursors.localNormY = lny;
				}
				std::lock_guard lk(g_mtx);
				int mySlot = 0;
				if (g_hasPendingNetHandover)
					mySlot = g_pendingNetHandover.localSlot;
				else if (g_hasActiveHandover)
					mySlot = g_activeHandover.localSlot;
				else if (g_sssAnyonePicksCoord.active)
					mySlot = static_cast<int>(g_sssAnyonePicksCoord.localSlot);
#if defined(ENABLE_4GLORY_PLUGIN)
				else if (IsForGloryMode() && ForGloryOnline::Extensions::IsRankedSssActive())
				{
					const int rSlot = ForGloryOnline::Extensions::GetRankedSssLocalSlot();
					if (rSlot >= 0 && rSlot < 4)
						mySlot = rSlot;
				}
#endif
				out.sssCursors.localSlot = std::clamp(mySlot, 0, 3);
				bool isDoublesSss = g_activeSetup.teamBattle;
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode() && ForGloryOnline::Extensions::IsRankedSss2v2TeamsActive())
					isDoublesSss = true;
#endif
				out.sssCursors.teamBattle = isDoublesSss;
				for (int s = 0; s < 4; ++s)
				{
					out.sssCursors.slotTeamIds[s] = g_activeSetup.players[s].active
						? g_activeSetup.players[s].teamId
						: static_cast<uint8_t>(s);
					const auto& rh = g_s4ssRemoteHover[s];
					float rnx = -1.0f;
					float rny = -1.0f;
					if (s != out.sssCursors.localSlot && rh.hasCursor &&
					    DecodeSssCursorCoord(rh.cursorX, rnx) &&
					    DecodeSssCursorCoord(rh.cursorY, rny) &&
					    !(rnx == 0.0f && rny == 0.0f))
					{
						out.sssCursors.remotes[s].valid = true;
						out.sssCursors.remotes[s].normX = rnx;
						out.sssCursors.remotes[s].normY = rny;
						out.sssCursors.remotes[s].page = rh.cursorPage;
						out.sssCursors.remotes[s].lastSeenMs = rh.lastCursorMs;
						out.sssCursors.remotes[s].isOmega = (rh.isOmega != 0u);
					}
				}
			}

			// Muted dark transition curtain during launcher join-room.json / direct CSS boot
			if (g_bootJoinCurtainActive.load(std::memory_order_acquire))
			{
				const auto nowTp = std::chrono::steady_clock::now();
				bool fading = false;
				uint64_t armedMs = 0u;
				uint64_t fadeMs = 0u;
				std::string label;
				{
					std::lock_guard lk(g_mtx);
					fading = g_bootJoinCurtainFading;
					if (nowTp >= g_bootJoinCurtainArmedAt)
						armedMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(nowTp - g_bootJoinCurtainArmedAt).count());
					if (fading && nowTp >= g_bootJoinCurtainFadeStartAt)
						fadeMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(nowTp - g_bootJoinCurtainFadeStartAt).count());
					label = g_bootJoinCurtainLabel;
				}
				const float alpha = ComputeBootJoinCurtainAlpha(true, fading, armedMs, fadeMs);
				if (alpha <= 0.001f)
				{
					ClearBootJoinCurtain();
				}
				else
				{
					out.bootJoinCurtainAlpha = alpha;
					out.bootJoinCurtainLabel = std::move(label);
				}
			}
			if (out.bootJoinCurtainAlpha <= 0.001f)
			{
				bool pendingReenterSss = false;
				bool sssMounted = false;
				bool onCssLiveNow = false;
				bool enterSssTimedOut = false;
				{
					std::lock_guard lk(g_mtx);
					pendingReenterSss = g_pendingReenterStageSelectAfterCss;
					sssMounted = (g_sssSceneThis >= 0x10000000u);
					onCssLiveNow = g_onCssLive;
					enterSssTimedOut = g_sssEnterTransition.IsTimedOut();
				}
				const bool pendingEnterSss = g_pendingEnterStageSelect.load(std::memory_order_acquire);
				const bool inOnlineSss = g_inOnlineStageStrike.load(std::memory_order_acquire);
				if (ShouldShowBo3SssPassThroughCurtain(
				        out.state, pendingReenterSss, pendingEnterSss, inOnlineSss, sssMounted, onCssLiveNow,
				        out.charPickActive, out.pairedRematchActive, enterSssTimedOut))
				{
					out.bootJoinCurtainAlpha = 1.0f;
					out.bootJoinCurtainLabel = "Stage Select...";
				}
			}

			out.cssChromePlan = Smash4Theme::GetCssChromePlan();
			out.cssHeaderLine1 = g_cssHeaderLine1;
			out.cssHeaderLine2 = g_cssHeaderLine2;
			out.cssHeaderCanCycleVis = out.inRoomMode && (!out.roomSnapshot.inRoom || out.roomSnapshot.isHost);
			if (out.onOnlineCss && !out.inRoomMode && sm == BrawlOnlineCore::SearchMode::Direct &&
			    !out.pairedRematchActive && !out.charPickActive && !g_onlineCssLock &&
			    out.codePrompt == CodePromptKind::None)
			{
				out.cssDirectStatusPill = FormatDirectCssStatusPill(
					g_directPeerConnected, g_directOpponentName, g_activeConnectCode);
			}

			// Milestone 3: QuickChat wheel state & recent chat feed
			std::string sentQc;
			const auto qc = BrawlOnlineCore::QuickChatTick(sentQc);
			out.quickChatSinceMs = qc.sinceMs;
			out.quickChatLastPressMs = qc.lastPressMs;
			out.quickChatNowMs = qc.nowMs;
			out.quickChatOpenMs = qc.openMs;
			out.quickChatPortSlot = static_cast<uint8_t>(std::clamp(out.roomSnapshot.inRoom ? out.roomSnapshot.localSlot : 0, 0, 3));
			out.quickChatErrorNotice = qc.errorNotice;
			if (qc.open && qc.group >= 0 && qc.group < 4 && qc.messages.size() >= 16)
			{
				out.quickChatOpen = true;
				out.quickChatGroup = qc.group;
				for (int i = 0; i < 4; ++i)
					out.quickChatGroupPhrases[i] = qc.messages[static_cast<size_t>(qc.group) * 4 + i];
			}
			g_quickChatOpenCached.store(out.quickChatOpen, std::memory_order_release);
			// Milestone 3: Spectate / RoomWatch status
			const auto sp = BrawlOnlineCore::GetSpectateStatus();
			if (!sp.summary.empty())
				out.spectateLine = sp.summary;
			out.roomWatchActive = Smash4Spectate::IsRoomWatchMode();
#if defined(ENABLE_4GLORY_PLUGIN)
			if (out.inRoomMode && out.roomSnapshot.inRoom && !out.roomWatchActive &&
			    !Smash4Spectate::IsStandaloneCliMode() && IsForGloryMode())
			{
				const int ls = out.roomSnapshot.localSlot;
				const bool localSittingOutNow =
					ls >= 0 && ls < static_cast<int>(out.roomSnapshot.slots.size()) &&
					out.roomSnapshot.slots[static_cast<size_t>(ls)].sittingOut;
				const bool localInGameNow =
					ls >= 0 && ls < static_cast<int>(out.roomSnapshot.slots.size()) &&
					out.roomSnapshot.slots[static_cast<size_t>(ls)].inGame;
				const bool localWatchingNow =
					ls >= 0 && ls < static_cast<int>(out.roomSnapshot.slots.size()) &&
					out.roomSnapshot.slots[static_cast<size_t>(ls)].watching;
				bool anyPeerInGameNow = false;
				for (size_t i = 0u; i < out.roomSnapshot.slots.size(); ++i)
				{
					if (static_cast<int>(i) == ls)
						continue;
					if (out.roomSnapshot.slots[i].occupied && out.roomSnapshot.slots[i].inGame)
					{
						anyPeerInGameNow = true;
						break;
					}
				}
				const auto avail = ForGloryOnline::CoreBackend::GetRoomWatchAvailability();
				const bool sameRoomAvail = avail.checked && !avail.roomCode.empty() &&
				                           avail.roomCode == out.roomSnapshot.code;
				smash4_online::RoomWatchOfferInputs rwIn{};
				rwIn.in_room = out.roomSnapshot.inRoom;
				rwIn.base_snapshot_ready = Rollback::HasBaseSnapshot();
				rwIn.local_sitting_out = localSittingOutNow;
				rwIn.local_in_game = localInGameNow;
				rwIn.local_watching = localWatchingNow;
				rwIn.any_peer_in_game = anyPeerInGameNow;
				rwIn.in_active_match_flow = (out.state != State::LocalCssIdle) || !activeMatchId.empty();
				rwIn.standalone_spectate_active = Smash4Spectate::IsStandaloneCliMode();
				rwIn.room_watch_enabled = sameRoomAvail && avail.inGame && avail.roomWatchEnabled;
				rwIn.has_stream_id = sameRoomAvail && !avail.streamId.empty();
				if (smash4_online::should_poll_room_watch_availability(rwIn))
				{
					out.roomWatchOfferVisible = true;
					out.roomWatchOfferReady = smash4_online::can_offer_room_watch(rwIn);
					out.roomWatchOfferDisabled = sameRoomAvail && avail.inGame && !avail.roomWatchEnabled;
					if (out.roomWatchOfferDisabled)
						out.roomWatchOfferLabel = "Match in progress (Spectating off)";
					else if (out.roomWatchOfferReady)
						out.roomWatchOfferLabel = "Match in progress";
					else
						out.roomWatchOfferLabel = "Match in progress - Connecting...";
				}
			}
#endif
			if (Smash4Spectate::IsStandaloneCliMode())
			{
				auto sc = Smash4Spectate::GetChatSnapshot();
				out.chatActive = sc.active;
				out.chatIsSpectate = ResolveOnlineChatIsSpectate(
					/*standaloneSpectateEnabled=*/true, sp.uploading, sp.watching);
				out.chatIsRoom = false;
				out.matchEnding = sc.over;
				out.spectateViewerCount = sc.viewers;
				out.spectateChatOver = sc.over;
				out.spectateViewersList = std::move(sc.spectatorsList);
				out.spectateViewersMore = sc.spectatorsListMore;
				out.chatSerial = sc.serial;
				out.chatGroupNumber = 1u;
				out.chatLastMessageMs = sc.lastMessageMs;
				out.chatCode.clear();
				out.recentChatLines = std::move(sc.lines);
				out.chatMembers = std::move(sc.members);
				g_chatHasLinesOrActive.store(out.chatActive, std::memory_order_release);
			}
			else
			{
				const uint64_t frameNow = Rollback::GetBootSwapCount();
				const uint64_t nowMs = NowMonotonicMs();
				std::string postSetGraceMatchId;
				const bool postSetGraceOpen =
					activeMatchId.empty() && !out.inRoomMode && !out.roomSnapshot.inRoom &&
					EvaluatePostSetRankedChatOpen(nowMs, postSetGraceMatchId);
				const std::string& chatContextMatchId =
					!activeMatchId.empty() ? activeMatchId : postSetGraceMatchId;
				const uint64_t ctxSig = ComputeChatContextSig(
					out.inRoomMode, out.roomSnapshot, chatContextMatchId, out.inMatchNet);
				const bool forceDirty = g_chatCacheDirty.exchange(false, std::memory_order_acq_rel);

				BrawlOnlineCore::ChatViewSnapshot cv{};
				bool useCached = false;
				uint64_t reqSerial = UINT64_MAX;
				{
					std::lock_guard clk(g_chatViewCache.mtx);
					if (!forceDirty && g_chatViewCache.valid && g_chatViewCache.contextSig == ctxSig &&
					    ((frameNow != 0u && g_chatViewCache.refreshedFrame == frameNow) ||
					     (nowMs >= g_chatViewCache.refreshedMs && (nowMs - g_chatViewCache.refreshedMs) < 50u)))
					{
						cv = g_chatViewCache.snap;
						useCached = true;
					}
					else if (g_chatViewCache.valid && g_chatViewCache.contextSig == ctxSig && !forceDirty)
					{
						reqSerial = g_chatViewCache.serial;
					}
				}
				if (!useCached)
				{
					bool chatChanged = false;
					auto fetched = BrawlOnlineCore::ChatGetView(reqSerial, chatChanged);
					std::lock_guard clk(g_chatViewCache.mtx);
					if (chatChanged || !g_chatViewCache.valid || g_chatViewCache.contextSig != ctxSig || forceDirty)
					{
						g_chatViewCache.snap = std::move(fetched);
						g_chatViewCache.serial = g_chatViewCache.snap.serial;
						g_chatViewCache.contextSig = ctxSig;
						g_chatViewCache.valid = true;
					}
					g_chatViewCache.refreshedFrame = frameNow;
					g_chatViewCache.refreshedMs = nowMs;
					cv = g_chatViewCache.snap;
				}
				const bool suppressOfflineReplayChat = ShouldSuppressChatOverlayForReplay(
					Rollback::IsReplayPlaybackActive(), IsCliReplayModeEnabled(), false);
				const bool chatSessionOpen = !suppressOfflineReplayChat && ResolveOnlineChatActive(
					out.inRoomMode || out.roomSnapshot.inRoom,
					!activeMatchId.empty(),
					out.inMatchNet,
					out.state == State::InMatchRollback && out.matchHudPlayerCount > 0u,
					postSetGraceOpen);
				if (postSetGraceOpen && activeMatchId.empty() && out.state != State::InMatchRollback)
					out.rankedBlindActive = false;
				out.chatActive = chatSessionOpen;
				out.matchEnding = (!postSetGraceOpen) &&
				                  (g_matchEndedSeen ||
				                   IsCurrentGameResultDecided(g_activeGameNumber, g_recordedResultForGame));
				g_chatHasLinesOrActive.store(chatSessionOpen && (cv.active || !cv.recentLines.empty()), std::memory_order_release);
				if (chatSessionOpen)
				{
					out.recentChatLines = std::move(cv.recentLines);
					out.chatSerial = cv.serial;
					out.chatGroupNumber = cv.groupNumber;
					out.chatLastMessageMs = cv.lastMessageMs;
					out.chatIsRoom = cv.isRoom || out.inRoomMode;
					out.chatIsSpectate = ResolveOnlineChatIsSpectate(
						/*spectateClientEnabled=*/false, sp.uploading, sp.watching);
					out.chatCode = std::move(cv.code);
					out.chatMembers = std::move(cv.members);
				}
				else
				{
					out.recentChatLines.clear();
					out.chatMembers.clear();
					out.chatCode.clear();
					out.chatIsRoom = false;
					out.chatIsSpectate = false;
					if (ForGloryOnline::OnlineChatUi::IsShown())
						ForGloryOnline::OnlineChatUi::SetForceOpen(false);
				}

				bool hasRemoteChatMember = false;
				for (const auto& cm : out.chatMembers)
				{
					if (!cm.isMe)
					{
						hasRemoteChatMember = true;
						break;
					}
				}
				if (chatSessionOpen && !hasRemoteChatMember && out.state == State::InMatchRollback && out.matchHudPlayerCount > 0u)
				{
					out.chatMembers.clear();
					out.chatCode.clear();
					for (uint32_t s = 0u; s < 8u; ++s)
					{
						const auto& ps = snapSetup.players[s];
						if (!ps.active)
							continue;
						BrawlOnlineCore::ChatMemberView cm{};
						const bool isLocal = (static_cast<int>(s) == activeLocalSlot);
						cm.isMe = isLocal;
						cm.color = static_cast<int>(s);
						cm.name = !ps.displayName.empty() ? ps.displayName : ("Player " + std::to_string(s + 1u));
						cm.code = ps.connectCode;
						cm.uid = !ps.connectCode.empty() ? ps.connectCode : ("slot" + std::to_string(s));
						if (!isLocal && out.chatCode.empty() && !ps.connectCode.empty())
							out.chatCode = ps.connectCode;
						out.chatMembers.push_back(std::move(cm));
					}
				}
				if (out.chatCode.empty() && !out.opponentCode.empty())
					out.chatCode = out.opponentCode;

				if (out.rankedBlindActive)
				{
					for (auto& cm : out.chatMembers)
					{
						if (!cm.isMe)
						{
							cm.name = "[Hidden]";
							cm.code.clear();
						}
					}
					if (!out.chatIsRoom)
						out.chatCode.clear();
					for (auto& ln : out.recentChatLines)
					{
						if (ln.kind == 0u)
							ln.sender = "[Hidden]";
					}
				}

				uint64_t groupHash = 14695981039346656037ULL;
				const auto mixStr = [&](const std::string& str) {
					for (unsigned char c : str)
					{
						groupHash ^= static_cast<uint64_t>(c);
						groupHash *= 1099511628211ULL;
					}
				};
				if (out.chatIsRoom && !out.roomSnapshot.code.empty())
					mixStr("room:" + out.roomSnapshot.code);
				else if (!chatContextMatchId.empty())
					mixStr("match:" + chatContextMatchId);
				else if (!out.chatCode.empty())
					mixStr("code:" + out.chatCode);
				else if (out.chatActive)
					groupHash = 1u;
				else
					groupHash = 0u;
				out.chatGroupNumber = groupHash;
			}
		}
		else
		{
			out.accountTag = std::string(BrandName()) + " Rollback";
		}

		if (out.errorLine.empty() && !transientErr.empty())
			out.errorLine = transientErr;

#if defined(ENABLE_4GLORY_PLUGIN)
		{
			const int localPanelSlot = out.inRoomMode
				? ResolveLocalCssCursorIdx(true, out.roomSnapshot.localSlot)
				: 0;
			const bool localSittingOut =
				out.inRoomMode &&
				localPanelSlot >= 0 &&
				localPanelSlot < static_cast<int>(out.roomSnapshot.slots.size()) &&
				(out.roomSnapshot.slots[static_cast<size_t>(localPanelSlot)].sittingOut ||
				 out.roomSnapshot.slots[static_cast<size_t>(localPanelSlot)].watching);
			const bool subWidgetOpen = out.onOnlineCss && HasActiveLocalCssSubWidget();
			const bool isModdedGame = IsActiveSmash4GameModded();
			bool useAllFighterLoadoutUi = false;
			if (out.inRoomMode && out.onOnlineCss && out.cssSceneVisible && !out.inPracticeQueue &&
			    !out.inMatchNet && !out.sssSceneLive && out.codePrompt == CodePromptKind::None &&
			    out.bootJoinCurtainAlpha <= 0.05f && out.localCoinPlaced && !localSittingOut && !subWidgetOpen)
			{
				useAllFighterLoadoutUi =
					smash4_online::CssFighterLoadoutOverride::is_editor_visible(
						true, out.roomRules.customFighters, out.roomRules.casual, out.localFighterId, isModdedGame) &&
					(!IsMiiUiFighter(out.localFighterId) || out.roomRules.casual.equipment_mode != 0u);
			}
			if (useAllFighterLoadoutUi)
			{
				const bool readOnly = out.cssLocked || out.charPickMyLocked || out.pairedLocalReady || out.roomLocalReady;
				smash4_online::CssFighterLoadoutOverride ovSnap{};
				CssMiiSpecialsPickerState pickerSnap{};
				bool hasOptTeamsSnap = false;
				BrawlOnlineCore::RoomTeamsMode optTeamsSnap = BrawlOnlineCore::RoomTeamsMode::Ffa;
				std::vector<smash4_online::FighterSavedLoadoutPreset> presetsSnap;
				{
					std::lock_guard lk(g_mtx);
					ovSnap = g_cssFighterLoadoutOverride;
					pickerSnap = g_cssMiiSpecialsPicker;
					hasOptTeamsSnap = g_roomOptHasTeams;
					optTeamsSnap = g_roomOptTeamsMode;
					if (const auto* entry = smash4_online::find_fighter_loadouts_entry(g_fighterLoadoutsStore, out.localFighterId))
						presetsSnap = entry->presets;
				}
				const BrawlOnlineCore::RoomTeamsMode activeTeamsSnap =
					(out.roomSnapshot.inRoom && !hasOptTeamsSnap) ? out.roomSnapshot.teamsMode
					: (hasOptTeamsSnap ? optTeamsSnap : out.roomSnapshot.teamsMode);
				const bool hasTeamFlagTopLeft = CssHasTopLeftTeamFlag(
					out.inRoomMode, activeTeamsSnap, out.inTwosPartyMode, sm);
				const bool canSp = smash4_online::CssFighterLoadoutOverride::can_edit_specials(
					true, out.roomRules.customFighters, out.localFighterId, isModdedGame);
				const bool hasEqTab = smash4_online::CssFighterLoadoutOverride::has_equipment_tab(
					true, out.roomRules.casual);
				const bool eqReadOnly =
					(out.roomRules.casual.equipment_mode == static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kHostGlobal));
				out.cssMiiSpecialsVisible = true;
				out.cssMiiSpecialsReadOnly = readOnly;
				out.cssMiiSpecialsPickerOpen = !readOnly && pickerSnap.open;
				out.cssMiiSpecialsBadgeHovered = !readOnly && !pickerSnap.open && pickerSnap.handHoveredBadge;
				out.cssMiiSpecialsClass = IsMiiUiFighter(out.localFighterId)
					? smash4_online::mii_class_from_ui_fighter_id(out.localFighterId)
					: 0u;
				out.cssMiiSpecialsPanelSlot = std::clamp(localPanelSlot, 0, 3);
				out.cssMiiSpecialsHasTeamFlag = hasTeamFlagTopLeft;
				out.cssMiiSpecials = (ovSnap.fighter_id == out.localFighterId)
					? ovSnap.specials
					: std::array<uint8_t, 4>{ 0u, 0u, 0u, 0u };
				out.cssMiiSpecialsFocusedSlot = static_cast<uint8_t>(ovSnap.focused_row & 3u);
				out.cssLoadoutIsAllFighter = true;
				out.cssLoadoutFighterId = out.localFighterId;
				out.cssLoadoutSpecialsAllowed = canSp;
				out.cssLoadoutEquipTabVisible = hasEqTab;
				out.cssLoadoutEquipReadOnly = eqReadOnly;
				out.cssLoadoutEquipStatCap = out.roomRules.casual.allow_equip_stats
					? out.roomRules.casual.equip_stat_cap
					: 0u;
				out.cssLoadoutActiveTab = static_cast<uint8_t>(ovSnap.active_tab);
				out.cssLoadoutFocusedRow = ovSnap.focused_row;
				out.cssLoadoutEquipment = out.roomRules.casual.resolve_slot_equipment(
					true, (ovSnap.fighter_id == out.localFighterId) ? ovSnap.equipment : smash4_online::EquipmentLoadout{});
				out.cssLoadoutBadgeSuffix = smash4_online::format_equipment_badge_summary(
					out.roomRules.casual, out.cssLoadoutEquipment);
				out.cssLoadoutPresets = std::move(presetsSnap);
			}
			else if (ShouldShowCssMiiSpecialsPill(
			        out.onOnlineCss,
			        out.cssSceneVisible,
			        out.inPracticeQueue,
			        out.inMatchNet,
			        out.sssSceneLive,
			        out.codePrompt,
			        out.bootJoinCurtainAlpha,
			        out.localCoinPlaced,
			        out.localFighterId,
			        localSittingOut,
			        subWidgetOpen))
			{
				const bool readOnly = out.cssLocked || out.charPickMyLocked || out.pairedLocalReady || out.roomLocalReady;
				smash4_online::CssMiiSpecialsOverride ovSnap{};
				CssMiiSpecialsPickerState pickerSnap{};
				bool hasOptTeamsSnap = false;
				BrawlOnlineCore::RoomTeamsMode optTeamsSnap = BrawlOnlineCore::RoomTeamsMode::Ffa;
				{
					std::lock_guard lk(g_mtx);
					ovSnap = g_cssMiiSpecialsOverride;
					pickerSnap = g_cssMiiSpecialsPicker;
					hasOptTeamsSnap = g_roomOptHasTeams;
					optTeamsSnap = g_roomOptTeamsMode;
				}
				const BrawlOnlineCore::RoomTeamsMode activeTeamsSnap =
					(out.roomSnapshot.inRoom && !hasOptTeamsSnap) ? out.roomSnapshot.teamsMode
					: (hasOptTeamsSnap ? optTeamsSnap : out.roomSnapshot.teamsMode);
				const bool hasTeamFlagTopLeft = CssHasTopLeftTeamFlag(
					out.inRoomMode, activeTeamsSnap, out.inTwosPartyMode, sm);
				const uint8_t cls = smash4_online::mii_class_from_ui_fighter_id(out.localFighterId);
				std::array<uint8_t, 4> shownSpecials{ 0u, 0u, 0u, 0u };
				uint8_t focusedSlot = static_cast<uint8_t>(pickerSnap.focusedRow & 3u);
				if (ovSnap.fighter_id == out.localFighterId)
				{
					shownSpecials = smash4_online::clamp_mii_specials(ovSnap.specials);
					focusedSlot = static_cast<uint8_t>(ovSnap.focused_slot & 3u);
				}
				else if (localPanelSlot >= 0 && localPanelSlot < 8)
				{
					const uint32_t spVa = kVaCssSelectionBlock +
						static_cast<uint32_t>(localPanelSlot) * kCssSlotStride + 0x18u + 0x0Cu;
					if (memory_isAddressRangeAccessible(spVa, 4u))
					{
						for (size_t i = 0u; i < 4u; ++i)
						{
							const uint8_t rawSp = ReadU8(spVa + static_cast<uint32_t>(i));
							shownSpecials[i] = (rawSp <= smash4_online::kMaxMiiSpecialIdx) ? rawSp : 0u;
						}
					}
				}
				out.cssMiiSpecialsVisible = true;
				out.cssMiiSpecialsReadOnly = readOnly;
				out.cssMiiSpecialsPickerOpen = !readOnly && pickerSnap.open;
				out.cssMiiSpecialsBadgeHovered = !readOnly && !pickerSnap.open && pickerSnap.handHoveredBadge;
				out.cssMiiSpecialsClass = cls;
				out.cssMiiSpecialsPanelSlot = std::clamp(localPanelSlot, 0, 3);
				out.cssMiiSpecialsHasTeamFlag = hasTeamFlagTopLeft;
				out.cssMiiSpecials = shownSpecials;
				out.cssMiiSpecialsFocusedSlot = focusedSlot;
			}
			else if (!out.onOnlineCss && g_offlineCssMiiActive.load(std::memory_order_acquire))
			{
				const bool inMeleeNow = g_inMeleeScene.load(std::memory_order_acquire);
				const bool inRuleFlowNow = g_inNativeRuleFlow.load(std::memory_order_acquire);
				const bool nativePopupNow = g_nativePopupOpen.load(std::memory_order_acquire);
				std::lock_guard lk(g_mtx);
				if (!g_onlineCssSession && g_offlineCssSceneKind != OfflineCssSceneKind::None)
				{
					out.offlineCssSceneKind = g_offlineCssSceneKind;
					out.offlineCssMiiSpecialsHasTeamFlag = g_offlineCssHasTeamFlag;
					const int maxSlots = MaxOfflineMiiSpecialsSlots(g_offlineCssSceneKind);
					for (int s = 0; s < maxSlots; ++s)
					{
						const auto& sl = g_offlineCssMiiSlots[static_cast<size_t>(s)];
						if (!ShouldShowOfflineCssMiiSpecialsPill(
						        g_offlineCssSceneKind, s, g_onlineCssSession, inMeleeNow, inRuleFlowNow,
						        nativePopupNow, out.codePrompt, sl.liveSlotKind, sl.coinPlaced,
						        sl.liveFighterId, sl.subDialogOpen))
						{
							continue;
						}
						std::array<uint8_t, 4> shownSpecials{ 0u, 0u, 0u, 0u };
						uint8_t focusedSlot = static_cast<uint8_t>(sl.picker.focusedRow & 3u);
						if (sl.override.fighter_id == sl.liveFighterId)
						{
							shownSpecials = smash4_online::clamp_mii_specials(sl.override.specials);
							focusedSlot = static_cast<uint8_t>(sl.override.focused_slot & 3u);
						}
						auto& dst = out.offlineCssMiiSpecials[static_cast<size_t>(s)];
						dst.visible = true;
						dst.pickerOpen = sl.picker.open;
						dst.badgeHovered = !sl.picker.open && sl.picker.handHoveredBadge;
						dst.miiClass = smash4_online::mii_class_from_ui_fighter_id(sl.liveFighterId);
						dst.panelSlot = s;
						dst.panelCenterNormX = sl.panelCenterNormX;
						dst.specials = shownSpecials;
						dst.focusedSlot = focusedSlot;
					}
				}
			}
		}
#endif

		if (out.inRoomMode)
		{
			out.modeLabel = out.inPracticeQueue ? "PUBLIC ROOM" : "ROOM";
		}
		else
		{
			switch (sm)
			{
			case BrawlOnlineCore::SearchMode::Ranked:   out.modeLabel = "RANKED 1V1"; break;
			case BrawlOnlineCore::SearchMode::Unranked: out.modeLabel = "UNRANKED 1V1"; break;
			case BrawlOnlineCore::SearchMode::Direct:   out.modeLabel = "DIRECT 1V1"; break;
			case BrawlOnlineCore::SearchMode::Teams:    out.modeLabel = "ROOM"; break;
			default:                                    out.modeLabel = "ONLINE"; break;
			}
		}

		// Exact BrawlOnline unified status line strings (docs/game-code.md §6 & §14)
		if (out.state == State::LaunchingMatch)
		{
			out.statusLine = "Loading match...";
		}
		else if (out.state == State::InMatchRollback)
		{
			out.statusLine = "Gameplay Rollback Active";
		}
		else if (out.inRoomMode)
		{
			const auto& rm = out.roomSnapshot;
			out.roomSetActive = rm.set.active;
			out.roomSetPaused = rm.set.paused;
			out.roomSetCanResume = rm.set.canResume;
			out.roomSetFinished = rm.set.finished;
			out.roomSetWinner = rm.set.winner;
			out.roomSetScore = { rm.set.score[0], rm.set.score[1] };
			out.roomSetGame = rm.set.game;
			for (int s = 0; s < 4; ++s)
			{
				if (s < static_cast<int>(rm.slots.size()))
				{
					const auto& sl = rm.slots[s];
					out.roomSlotWins[s] = sl.wins;
					out.roomSlotReady[s] = (s == rm.localSlot) ? out.roomLocalReady : sl.ready;
					out.roomSlotSitOut[s] = sl.sittingOut;
					out.roomSlotWatching[s] = sl.watching;
					out.roomSlotTeams[s] = sl.team;
					out.roomSlotOccupied[s] = sl.occupied;
					out.roomSlotOpen[s] = sl.open;
					out.roomSlotIsHost[s] = sl.host;
					out.roomPanelNames[s] = BuildPanelDisplayName(rm, s, out.roomLocalReady);
					out.roomPanelBadges[s] = BuildPanelStatusText(rm, s, out.roomLocalReady, out.localCoinPlaced);
				}
				else
				{
					out.roomPanelNames[s] = "OPEN";
					out.roomPanelBadges[s] = "OPEN";
				}
			}
			const char* boLbl = (out.roomRules.bestOf == 3) ? "Bo3" : (out.roomRules.bestOf == 5 ? "Bo5" : (out.roomRules.bestOf == 7 ? "Bo7" : "Free Play"));
			out.roomRulesSummaryTag = std::string(boLbl) + " | " + std::to_string(out.roomRules.stocks) + "st " +
				std::to_string(out.roomRules.timeMinutes) + "m" +
				(!rm.ruleset.name.empty() ? (" | " + rm.ruleset.name) : "");
			if (rm.hostSlot >= 0 && rm.hostSlot < static_cast<int>(rm.slots.size()) && !rm.slots[rm.hostSlot].name.empty())
				out.roomHostTag = "Host: " + rm.slots[rm.hostSlot].name;
			else if (rm.isHost)
				out.roomHostTag = "Host: You";

			out.statusLine = out.inPracticeQueue
				? std::string("Waiting for player")
				: BuildRoomCssStatusLine(rm, out.roomLocalReady, out.localCoinPlaced);
		}
		else if (out.state == State::Searching)
		{
			const auto secs = std::chrono::duration_cast<std::chrono::seconds>(now - searchStart).count();
			out.searchElapsedSecs = static_cast<uint32_t>(std::max<long long>(0, secs));
			const long long m = out.searchElapsedSecs / 60;
			const long long s = out.searchElapsedSecs % 60;
			char tbuf[32]{};
			std::snprintf(tbuf, sizeof(tbuf), " (%lld:%02lld)", m, s);
			if (st.state == BrawlOnlineCore::SearchState::OpponentConnecting)
				out.statusLine = !out.opponentName.empty() ? ("Connecting to " + out.opponentName + "...") : "Connecting to opponent...";
			else if (sm == BrawlOnlineCore::SearchMode::Direct && !code.empty())
				out.statusLine = "Searching for " + code + tbuf;
			else if (!out.cssMultiModSummary.empty())
				out.statusLine = "Searching " + out.cssMultiModSummary + tbuf;
			else
				out.statusLine = std::string("Searching for opponent") + tbuf;
		}
		else if (out.onOnlineCss)
		{
			CssBo3TransitionDisplay pendingTransHud = CssBo3TransitionDisplay::None;
			{
				std::lock_guard lk(g_mtx);
				pendingTransHud = ResolveCssPendingTransitionDisplay(
					g_pendingReenterStageSelectAfterCss,
					g_pendingBo3NextGame,
					g_postStrikeCharPick.active,
					g_pairedRematchState == PairedRematchState::PendingCssEntry ||
						g_pairedRematchState == PairedRematchState::StayAfterGameEnd);
			}
			if (pendingTransHud == CssBo3TransitionDisplay::EnteringStageSelect)
				out.statusLine = "Entering Stage Select...";
			else if (pendingTransHud == CssBo3TransitionDisplay::EnteringCharPick)
				out.statusLine = "Preparing next game...";
			else if (pendingTransHud == CssBo3TransitionDisplay::EnteringPairedRematch)
				out.statusLine = !out.opponentName.empty() ? ("Playing " + out.opponentName + " - Press START") : "Press START for rematch";
			else if (!out.localCoinPlaced)
				out.statusLine = "Select your character";
			else if (sm == BrawlOnlineCore::SearchMode::Direct)
				out.statusLine = !code.empty() ? ("Press START to connect to " + code) : "Press START to enter code";
			else
				out.statusLine = "Press START to search";
		}
		else if (out.state == State::LocalCssIdle)
		{
			out.statusLine = "Local CSS ready";
		}
		return out;
	}


	void RespondRankedPingCheck(bool accept)
	{
		bool pgActive = false;
		uint32_t measuredMs = 0;
		bool closeNative = false;
		{
			std::lock_guard lk(g_mtx);
			pgActive = g_pingCheckActive;
			measuredMs = g_pingCheckMeasuredMs;
			if (g_pendingNativePopup.purpose == NativePopupPurpose::RankedPingCheck)
				g_pendingNativePopup.valid = false;
			if (g_nativePopupOpen.load(std::memory_order_acquire) &&
			    g_activeNativePopupPurpose == NativePopupPurpose::RankedPingCheck)
				closeNative = true;
			if (pgActive)
			{
				g_pingCheckMyAnswer = accept ? 1u : 2u;
				if (!accept || g_pingCheckPeerAnswer != 0u)
				{
					ArmModalCloseDrainIfPromptOpenLocked();
					g_codePrompt = CodePromptKind::None;
					g_codePromptError.clear();
					BumpFilterSnapEpoch();
				}
				else
				{
					// Native PopupManager closes immediately on PLAY; surface the
					// waiting-for-opponent overlay card until peer answers (#235).
					g_codePrompt = CodePromptKind::RankedPingPopup;
					g_codePromptError.clear();
				}
			}
			else
			{
				ArmModalCloseDrainIfPromptOpenLocked();
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				BumpFilterSnapEpoch();
				if (!accept)
				{
					g_onlineCssLock = false;
					SetTransientCssErrorLocked("Match cancelled due to high ping", 3);
				}
			}
		}
		if (closeNative)
			g_pendingCloseNativePopup.store(true, std::memory_order_release);
		if (pgActive)
		{
			SendS4pgAnswer(accept ? 1u : 2u, measuredMs);
			cemuLog_log(LogType::Force, "[Smash4S4PG] Local player chose {} (rtt={}ms)", accept ? "PLAY" : "CANCEL", measuredMs);
		}
	}

	void SetPingCheckThresholdMs(uint32_t ms)
	{
		g_pingCheckThresholdMs.store(ms, std::memory_order_release);
		cemuLog_log(LogType::Force, "[Smash4S4PG] Ping check threshold set to {}ms", ms);
	}

	void TriggerTestDesync(bool enabled)
	{
		g_testDesyncTrigger.store(enabled, std::memory_order_release);
		cemuLog_log(LogType::Force, "[Smash4Online] Test desync trigger set to {}", enabled ? 1 : 0);
	}

	bool SendChatText(const std::string& text)
	{
		if (text.empty())
			return false;
		if (Smash4Spectate::IsStandaloneCliMode())
			return Smash4Spectate::QueueChatSend(text);
		if (!BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		if (!BrawlOnlineCore::ChatSend(text))
			return false;
		g_chatCacheDirty.store(true, std::memory_order_release);
		g_chatHasLinesOrActive.store(true, std::memory_order_release);
		return true;
	}

	void NotifyChatTyping(bool active)
	{
		if (Smash4Spectate::IsStandaloneCliMode() || !BrawlOnlineCore::IsAvailable())
			return;
		EnsureBrawlOnlineCoreInit();
		BrawlOnlineCore::ChatSetLocalTyping(active);
	}

	bool InjectPeerChatMessage(const std::string& sender, const std::string& code, const std::string& text, int color)
	{
		if (text.empty() || !BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		if (!BrawlOnlineCore::ChatInjectPeerMessage(sender, code, text, color))
			return false;
		g_chatCacheDirty.store(true, std::memory_order_release);
		g_chatHasLinesOrActive.store(true, std::memory_order_release);
		return true;
	}

	bool ReportChatUser(const std::string& uid, const std::string& reason)
	{
		if (uid.empty())
			return false;
		if (Smash4Spectate::IsStandaloneCliMode())
			return Smash4Spectate::QueueChatReportUser(uid);
		if (!BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		const bool ok = BrawlOnlineCore::ChatReport(uid, reason);
		g_chatCacheDirty.store(true, std::memory_order_release);
		return ok;
	}

	void SetChatUserHidden(const std::string& uid, bool hidden)
	{
		if (uid.empty())
			return;
		if (Smash4Spectate::IsStandaloneCliMode())
		{
			Smash4Spectate::QueueChatSetHidden(uid, hidden);
			return;
		}
		if (!BrawlOnlineCore::IsAvailable())
			return;
		EnsureBrawlOnlineCoreInit();
		BrawlOnlineCore::ChatSetHidden(uid, hidden);
		g_chatCacheDirty.store(true, std::memory_order_release);
	}

	bool IsChatUserHidden(const std::string& uid)
	{
		if (uid.empty())
			return false;
		if (Smash4Spectate::IsStandaloneCliMode())
			return Smash4Spectate::IsChatUserHidden(uid);
		if (!BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		return BrawlOnlineCore::ChatIsHidden(uid);
	}

	void SetChatForceOpen(bool open)
	{
		ForGloryOnline::OnlineChatUi::SetForceOpen(open);
	}


	// ---- Milestone 3: Rooms (matching docs/design/rooms.md), Stage Striking, QuickChat & Spectate APIs ----
	void EnsureOnlineCoreInit()
	{
		EnsureBrawlOnlineCoreInit();
	}

	bool RoomCreate(bool isPublic, bool teams)
	{
		if (!g_eligible.load(std::memory_order_acquire) || !BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		bool cancelActiveNonRoomSearch = false;
		{
			std::lock_guard lk(g_mtx);
			cancelActiveNonRoomSearch =
				(g_lifecyclePhase.load(std::memory_order_acquire) == MatchLifecyclePhase::Searching) &&
				!g_inRoomSessionMode &&
				!g_deferredQueue.IsPending();
		}
		if (cancelActiveNonRoomSearch)
			BrawlOnlineCore::CancelSearch();
		ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(true);
		bool wasOn1v1Css = false;
		{
			std::lock_guard lk(g_mtx);
			wasOn1v1Css = g_onCssLive && !g_inRoomSessionMode;
			ApplySearchStateClearForModeSwitchLocked(/*targetInRoomMode=*/true, BrawlOnlineCore::SearchMode::Teams);
			g_roomLocalReady = false;
			g_returningFromRoomMatch = false;
			g_onlineCssSession = true;
			ResetRoomRulesOverridesLocked();
			g_postSetRankedChat.Clear();
			g_roomMatchSeq = 0u;
			g_roomLocalSessionWins.fill(0u);
			g_roomLocalSessionWinNames.fill({});
			g_roomLocalSessionWinsCode.clear();
			if (wasOn1v1Css)
			{
				g_onCssLive = false;
				g_cssAutoJoinedThisEntry = false;
				g_cssUpdateFrame = 0;
				g_lastRoomLocalSlot = -1;
				g_roomSlotTransitionFrame = 0;
				g_panelP1McForced = false;
				g_lastCommittedPanel.fill({});
				g_cssBoundLumenTexts.clear();
				g_cssReadyBannerShown = false;
			}
		}
		BumpFilterSnapEpoch();
		UpdateOnlineCssMsbtOverrides();
		if (wasOn1v1Css)
			ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
		return BrawlOnlineCore::RoomCreate(isPublic, teams);
	}

	bool RoomJoin(const std::string& roomCode)
	{
		if (!g_eligible.load(std::memory_order_acquire) || !BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		std::string err;
		if (!BrawlOnlineCore::RoomJoin(roomCode, &err))
			return false;
		ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(true);
		bool wasOn1v1Css = false;
		{
			std::lock_guard lk(g_mtx);
			wasOn1v1Css = g_onCssLive && !g_inRoomSessionMode;
			ApplySearchStateClearForModeSwitchLocked(/*targetInRoomMode=*/true, BrawlOnlineCore::SearchMode::Teams);
			g_roomLocalReady = false;
			g_returningFromRoomMatch = false;
			g_onlineCssSession = true;
			ResetRoomRulesOverridesLocked();
			g_postSetRankedChat.Clear();
			g_roomMatchSeq = 0u;
			g_roomLocalSessionWins.fill(0u);
			g_roomLocalSessionWinNames.fill({});
			g_roomLocalSessionWinsCode.clear();
			if (wasOn1v1Css)
			{
				g_onCssLive = false;
				g_cssAutoJoinedThisEntry = false;
				g_cssUpdateFrame = 0;
				g_lastRoomLocalSlot = -1;
				g_roomSlotTransitionFrame = 0;
				g_panelP1McForced = false;
				g_lastCommittedPanel.fill({});
				g_cssBoundLumenTexts.clear();
				g_cssReadyBannerShown = false;
			}
		}
		BumpFilterSnapEpoch();
		UpdateOnlineCssMsbtOverrides();
		if (wasOn1v1Css)
			ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
		return true;
	}

	static bool RoomLeaveInternal(bool restoreCssIfInPractice)
	{
		if (Smash4Spectate::IsRoomWatchMode())
			Smash4Spectate::RequestExitSpectate();
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
			ForGloryOnline::CoreBackend::ClearRoomWatchAvailability();
#endif
		g_waitingRoomState.isRoomWaiting.store(false, std::memory_order_release);
		g_pendingEnterPractice.store(false, std::memory_order_release);
		const bool inPracticeNow = g_inPracticeQueue.load(std::memory_order_acquire);
		const bool awaitingPracticeNow = g_awaitingPracticeLaunch.exchange(false, std::memory_order_acq_rel);
		g_waitingRoomState.exitPreserveTransport.store(false, std::memory_order_release);
		if (ShouldRoomLeaveArmPracticeExitToCss(inPracticeNow, awaitingPracticeNow, restoreCssIfInPractice))
		{
			g_pendingExitPracticeToCss.store(true, std::memory_order_release);
		}
		else
		{
			g_pendingExitPracticeToCss.store(false, std::memory_order_release);
		}
		{
			std::lock_guard lk(g_mtx);
			g_roomLocalReady = false;
			g_onlineCssLock = false;
			g_roomBarFocused = false;
			g_inRoomSessionMode = false;
			g_returningFromRoomMatch = false;
			g_inNativeRuleFlow.store(false, std::memory_order_release);
			g_pendingOpenNativeRules.store(false, std::memory_order_release);
		g_pendingResultsNetDetach.store(false, std::memory_order_release);
			g_lastRoomLocalSlot = -1;
			g_roomSlotTransitionFrame = 0;
			ResetRoomRulesOverridesLocked();
			g_roomMatchSeq = 0u;
			g_roomLocalSessionWins.fill(0u);
			g_roomLocalSessionWinNames.fill({});
			g_roomLocalSessionWinsCode.clear();
			g_directKickHoldSlot = -1;
			g_directKickHoldFrames = 0;
		}
		g_chatHasLinesOrActive.store(false, std::memory_order_release);
		g_chatCacheDirty.store(true, std::memory_order_release);
		ForGloryOnline::OnlineChatUi::SetForceOpen(false);
		{
			std::lock_guard lk(g_mtx);
			g_postSetRankedChat.Clear();
		}
		if (BrawlOnlineCore::IsAvailable())
		{
			BrawlOnlineCore::ChatLeaveMatchGroup();
			return BrawlOnlineCore::RoomLeave();
		}
		return false;
	}

	bool RoomLeave()
	{
		return RoomLeaveInternal(/*restoreCssIfInPractice=*/true);
	}

	void RoomSetReady(bool ready)
	{
		bool mockActive = false;
		bool coinPlaced = false;
		uint8_t liveFid = 0xFFu;
		uint8_t liveCid = 0u;
		uint8_t remFid = 0xFFu;
		uint8_t remCid = 0u;
		uint8_t stocks = 2u;
		{
			std::lock_guard lk(g_mtx);
			if (g_charPickActive)
				return;
			mockActive = g_mockRoomActive;
			coinPlaced = g_localCoinPlaced;
			liveFid = g_localLiveFighterId;
			liveCid = g_localLiveCostumeId;
			remFid = g_rememberedFighterId;
			remCid = g_rememberedCostumeId;
			stocks = g_roomRules.stocks;
		}
		if (!mockActive && BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto snap = BrawlOnlineCore::GetRoomSnapshot();
			if (ready && snap.inRoom)
			{
				const bool slotBlocked =
					snap.joining ||
					snap.localSlot < 0 ||
					(snap.localSlot < static_cast<int>(snap.slots.size()) &&
					 (snap.slots[static_cast<size_t>(snap.localSlot)].sittingOut ||
					  snap.slots[static_cast<size_t>(snap.localSlot)].watching));
				if (slotBlocked)
					return;
			}
			uint8_t pickFid = 0xFFu;
			uint8_t pickCid = 0u;
			if (!coinPlaced || liveFid == 0xFFu)
			{
				if (ReadLocalCssPick(pickFid, pickCid))
				{
					liveFid = pickFid;
					liveCid = pickCid;
				}
			}
			uint8_t sendFid = 0xFFu;
			uint8_t sendCid = 0u;
			ResolveRoomMemberBroadcastFighter(coinPlaced, liveFid, liveCid, ready, remFid, remCid, sendFid, sendCid);
			sendCid = CanonicalizeLocalWireCostumeId(sendFid, sendCid, GetLocalRandomWireByte());
			// Update CoreBackend local lock BEFORE latching g_roomLocalReady so concurrent readers
			// never observe g_roomLocalReady == true while RoomSnapshot still has localSlot.ready == false.
			BrawlOnlineCore::RoomSetLocalLock(ready, snap.gameNumber, sendFid, sendCid, stocks);
		}
		{
			std::lock_guard lk(g_mtx);
			if (g_charPickActive)
				return;
			g_roomLocalReady = ready;
			g_onlineCssLock = ready;
			g_lastReportedRoomReady = ready;
			if (!ready)
				g_cssLastRoomLockSig = 0u;
		}
		UpdateOnlineCssMsbtOverrides();
	}

	bool RoomSetSlot(int slot0to3, bool open)
	{
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive && slot0to3 >= 0 && slot0to3 < static_cast<int>(g_mockRoomSnapshot.slots.size()))
			{
				auto& sl = g_mockRoomSnapshot.slots[slot0to3];
				if (!open && sl.occupied)
				{
					sl.occupied = false;
					sl.ready = false;
					sl.sittingOut = false;
					sl.watching = false;
					sl.fighterId = 0xFF;
					sl.name.clear();
				}
				sl.open = open;
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				return true;
			}
		}
		return BrawlOnlineCore::IsAvailable() && g_coreInited ? BrawlOnlineCore::RoomSetSlot(slot0to3, open) : false;
	}

	bool RoomSetVisibility(BrawlOnlineCore::RoomVisibility vis)
	{
		bool mockHandled = false;
		{
			std::lock_guard lk(g_mtx);
			g_roomOptHasVis = true;
			g_roomOptVisibility = vis;
			if (g_mockRoomActive)
			{
				g_mockRoomSnapshot.visibility = vis;
				g_mockRoomSnapshot.isPublic = (vis == BrawlOnlineCore::RoomVisibility::Public);
				g_mockRoomSnapshot.friendsOnly = (vis == BrawlOnlineCore::RoomVisibility::Friends);
				g_mockRoomSnapshot.inviteOnly = (vis == BrawlOnlineCore::RoomVisibility::Invite);
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				mockHandled = true;
			}
		}
		if (mockHandled)
		{
			UpdateOnlineCssMsbtOverrides();
			return true;
		}
		const bool ok = BrawlOnlineCore::IsAvailable() && g_coreInited ? BrawlOnlineCore::RoomSetVisibility(vis) : false;
		UpdateOnlineCssMsbtOverrides();
		return ok;
	}

	bool RoomCycleVisibility()
	{
		BrawlOnlineCore::RoomVisibility cur = BrawlOnlineCore::RoomVisibility::Public;
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive)
				cur = g_mockRoomSnapshot.visibility;
			else if (g_roomOptHasVis)
				cur = g_roomOptVisibility;
			else if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				cur = BrawlOnlineCore::GetRoomSnapshot().visibility;
		}
		const auto next = static_cast<BrawlOnlineCore::RoomVisibility>((static_cast<uint8_t>(cur) + 1u) % 4u);
		return Smash4Online::RoomSetVisibility(next);
	}

	bool RoomSetTeamsMode(BrawlOnlineCore::RoomTeamsMode mode)
	{
		bool mockHandled = false;
		{
			std::lock_guard lk(g_mtx);
			g_roomOptHasTeams = true;
			g_roomOptTeamsMode = mode;
			if (g_mockRoomActive)
			{
				g_mockRoomSnapshot.teamsMode = mode;
				g_mockRoomSnapshot.teams = (mode != BrawlOnlineCore::RoomTeamsMode::Ffa);
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				mockHandled = true;
			}
		}
		if (mockHandled)
		{
			UpdateOnlineCssMsbtOverrides();
			return true;
		}
		const bool ok = BrawlOnlineCore::IsAvailable() && g_coreInited ? BrawlOnlineCore::RoomSetTeamsMode(mode) : false;
		UpdateOnlineCssMsbtOverrides();
		return ok;
	}

	bool RoomCycleTeamsMode()
	{
		BrawlOnlineCore::RoomTeamsMode cur = BrawlOnlineCore::RoomTeamsMode::Ffa;
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive)
				cur = g_mockRoomSnapshot.teamsMode;
			else if (g_roomOptHasTeams)
				cur = g_roomOptTeamsMode;
			else if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				cur = BrawlOnlineCore::GetRoomSnapshot().teamsMode;
		}
		const auto next = (cur == BrawlOnlineCore::RoomTeamsMode::Ffa)
			? BrawlOnlineCore::RoomTeamsMode::Teams
			: BrawlOnlineCore::RoomTeamsMode::Ffa;
		return Smash4Online::RoomSetTeamsMode(next);
	}

	bool RoomSetTeamColor(uint8_t team0to2)
	{
		uint8_t clampedTeam = static_cast<uint8_t>(team0to2 % 3u);
		{
			std::lock_guard lk(g_mtx);
			const auto curMode = g_mockRoomActive ? g_mockRoomSnapshot.teamsMode
				: (g_roomOptHasTeams ? g_roomOptTeamsMode
				: ((BrawlOnlineCore::IsAvailable() && g_coreInited) ? BrawlOnlineCore::GetRoomSnapshot().teamsMode : BrawlOnlineCore::RoomTeamsMode::Ffa));
			if (curMode == BrawlOnlineCore::RoomTeamsMode::Teams || curMode == BrawlOnlineCore::RoomTeamsMode::RandomTeams)
				clampedTeam = static_cast<uint8_t>(team0to2 % 2u); // Strict Red (0) vs Blue (1) only
			if (g_mockRoomActive)
			{
				const int ls = (g_mockRoomSnapshot.localSlot >= 0 && g_mockRoomSnapshot.localSlot < static_cast<int>(g_mockRoomSnapshot.slots.size()))
					? g_mockRoomSnapshot.localSlot : 0;
				if (ls < static_cast<int>(g_mockRoomSnapshot.slots.size()))
					g_mockRoomSnapshot.slots[ls].team = clampedTeam;
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				return true;
			}
		}
		return BrawlOnlineCore::IsAvailable() && g_coreInited ? BrawlOnlineCore::RoomSetTeamColor(clampedTeam) : false;
	}

	bool RoomSetSitOut(int slot0to7, bool sitOut)
	{
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive && slot0to7 >= 0 && slot0to7 < static_cast<int>(g_mockRoomSnapshot.slots.size()))
			{
				g_mockRoomSnapshot.slots[slot0to7].sittingOut = sitOut;
				if (sitOut)
					g_mockRoomSnapshot.slots[slot0to7].ready = false;
				if (slot0to7 == g_mockRoomSnapshot.localSlot)
				{
					g_roomLocalReady = false;
					g_onlineCssLock = false;
					BumpFilterSnapEpoch();
				}
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				return true;
			}
		}
		if (!BrawlOnlineCore::IsAvailable() || !g_coreInited)
			return false;
		const auto snap = BrawlOnlineCore::GetRoomSnapshot();
		{
			std::lock_guard lk(g_mtx);
			if (slot0to7 >= 0 && slot0to7 < 4)
				g_lastCommittedPanel[slot0to7] = {};
			if (slot0to7 == snap.localSlot)
			{
				g_roomLocalReady = false;
				g_onlineCssLock = false;
				BumpFilterSnapEpoch();
			}
		}
		return BrawlOnlineCore::RoomSetSitOut(slot0to7, sitOut);
	}

	bool RoomSetRotation(uint8_t rotationPolicy, uint8_t activeSeatCap, uint8_t maxWinStreak)
	{
		const uint8_t normPolicy = static_cast<uint8_t>(smash4_online::normalize_room_rotation_mode(rotationPolicy));
		const uint8_t normStreak = (normPolicy == 1u) ? std::min<uint8_t>(maxWinStreak, 9u) : 0u;
		{
			std::lock_guard lk(g_mtx);
			g_roomRules.rotationPolicy = normPolicy;
			g_roomRules.activeSeatCap = activeSeatCap;
			g_roomRules.maxWinStreak = normStreak;
			if (g_mockRoomActive)
			{
				g_mockRoomSnapshot.rotationPolicy = normPolicy;
				g_mockRoomSnapshot.activeSeatCap = smash4_online::resolve_effective_active_seat_cap(
					smash4_online::normalize_room_rotation_mode(normPolicy),
					activeSeatCap,
					g_mockRoomSnapshot.maxPlayers,
					g_mockRoomSnapshot.teams);
				g_mockRoomSnapshot.maxWinStreak = normStreak;
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				return true;
			}
		}
		if (!BrawlOnlineCore::IsAvailable() || !g_coreInited)
			return false;
		return BrawlOnlineCore::RoomSetRotation(normPolicy, activeSeatCap, normStreak);
	}

	bool RoomSetWatching(bool watching)
	{
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive && g_mockRoomSnapshot.localSlot >= 0 &&
			    g_mockRoomSnapshot.localSlot < static_cast<int>(g_mockRoomSnapshot.slots.size()))
			{
				auto& sl = g_mockRoomSnapshot.slots[g_mockRoomSnapshot.localSlot];
				sl.watching = watching;
				sl.ready = false;
				g_roomLocalReady = false;
				g_onlineCssLock = false;
				BumpFilterSnapEpoch();
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				return true;
			}
		}
		if (!BrawlOnlineCore::IsAvailable() || !g_coreInited)
			return false;
		const auto snap = BrawlOnlineCore::GetRoomSnapshot();
		{
			std::lock_guard lk(g_mtx);
			if (snap.localSlot >= 0 && snap.localSlot < 4)
				g_lastCommittedPanel[snap.localSlot] = {};
			g_roomLocalReady = false;
			g_onlineCssLock = false;
			BumpFilterSnapEpoch();
		}
		return BrawlOnlineCore::RoomSetWatching(watching);
	}

	bool RoomKick(int slot0to7)
	{
		{
			std::lock_guard lk(g_mtx);
			if (g_mockRoomActive && g_mockRoomSnapshot.isHost &&
			    slot0to7 >= 0 && slot0to7 < static_cast<int>(g_mockRoomSnapshot.slots.size()) &&
			    slot0to7 != g_mockRoomSnapshot.localSlot)
			{
				auto& sl = g_mockRoomSnapshot.slots[slot0to7];
				sl.occupied = false;
				sl.ready = false;
				sl.sittingOut = false;
				sl.watching = false;
				sl.name.clear();
				sl.code.clear();
				++g_cssMockVersion;
				g_cssMsbtRefreshPending = true;
				return true;
			}
		}
		if (!BrawlOnlineCore::IsAvailable() || !g_coreInited)
			return false;
		{
			std::lock_guard lk(g_mtx);
			if (slot0to7 >= 0 && slot0to7 < 4)
				g_lastCommittedPanel[slot0to7] = {};
		}
		return BrawlOnlineCore::RoomKick(slot0to7);
	}

#if defined(ENABLE_4GLORY_PLUGIN)
	namespace
	{
		// Pumps CoreBackend room UDP heartbeats/roster state and refreshes Smash4Spectate's
		// RoomWatch exit predicates. Invoked both on OnFrameBoundary and outside g_sp.mtx
		// inside Smash4Spectate's 16ms buffering/between-games wait loops so long holds never
		// stall room heartbeats or miss kicks / lobby returns.
		void PumpAndSyncRoomWatchRoomState()
		{
			if (!IsForGloryMode() || !Smash4Spectate::IsRoomWatchMode() ||
			    !BrawlOnlineCore::IsAvailable() || !g_coreInited)
				return;
			bool inRoomNow = false;
			{
				std::lock_guard lk(g_mtx);
				inRoomNow = g_inRoomSessionMode;
			}
			const auto rmNow = inRoomNow ? GetEffectiveRoomSnapshot() : BrawlOnlineCore::RoomSnapshot{};
			const int ls = rmNow.localSlot;
			const bool validLs = rmNow.inRoom && ls >= 0 && ls < static_cast<int>(rmNow.slots.size());
			const bool localSittingOutNow = validLs && rmNow.slots[static_cast<size_t>(ls)].sittingOut;
			const bool localWatchingNow = validLs && rmNow.slots[static_cast<size_t>(ls)].watching;
			const bool localInGameNow = validLs && rmNow.slots[static_cast<size_t>(ls)].inGame;
			bool anyPeerInGameNow = false;
			if (rmNow.inRoom)
			{
				for (size_t i = 0u; i < rmNow.slots.size(); ++i)
				{
					if (static_cast<int>(i) == ls)
						continue;
					if (rmNow.slots[i].occupied && rmNow.slots[i].inGame)
					{
						anyPeerInGameNow = true;
						break;
					}
				}
			}
			Smash4Spectate::NotifyRoomWatchRoomState(
				inRoomNow && rmNow.inRoom,
				localSittingOutNow,
				localWatchingNow,
				localInGameNow,
				anyPeerInGameNow);
		}
	} // namespace
#endif

	bool IsRoomWatchActive() noexcept
	{
		return Smash4Spectate::IsRoomWatchMode();
	}

	bool StartRoomWatch()
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		if (!IsForGloryMode() || !BrawlOnlineCore::IsAvailable() || !g_coreInited)
			return false;
		if (Smash4Spectate::IsEnabled() || !Rollback::HasBaseSnapshot())
			return false;
		const MatchLifecyclePhase curPhase = GetMatchLifecyclePhase();
		if (curPhase != MatchLifecyclePhase::CssInteractive)
			return false;
		bool inRoomNow = false;
		bool hasHandoverNow = false;
		{
			std::lock_guard lk(g_mtx);
			inRoomNow = g_inRoomSessionMode;
			hasHandoverNow = g_hasActiveHandover;
		}
		if (!inRoomNow || hasHandoverNow)
			return false;

		const auto rm = GetEffectiveRoomSnapshot();
		const int ls = rm.localSlot;
		if (!rm.inRoom || rm.code.empty() || ls < 0 || ls >= static_cast<int>(rm.slots.size()))
			return false;
		const auto& localSl = rm.slots[static_cast<size_t>(ls)];
		bool anyPeerInGame = false;
		for (size_t i = 0u; i < rm.slots.size(); ++i)
		{
			if (static_cast<int>(i) == ls)
				continue;
			if (rm.slots[i].occupied && rm.slots[i].inGame)
			{
				anyPeerInGame = true;
				break;
			}
		}

		const auto avail = ForGloryOnline::CoreBackend::GetRoomWatchAvailability();
		const bool sameRoomAvail = avail.checked && avail.roomCode == rm.code;
		smash4_online::RoomWatchOfferInputs rwIn{};
		rwIn.in_room = rm.inRoom;
		rwIn.base_snapshot_ready = Rollback::HasBaseSnapshot();
		rwIn.local_sitting_out = localSl.sittingOut;
		rwIn.local_in_game = localSl.inGame;
		rwIn.local_watching = localSl.watching;
		rwIn.any_peer_in_game = anyPeerInGame;
		rwIn.in_active_match_flow = false;
		rwIn.standalone_spectate_active = Smash4Spectate::IsStandaloneCliMode();
		rwIn.room_watch_enabled = sameRoomAvail && avail.inGame && avail.roomWatchEnabled;
		rwIn.has_stream_id = sameRoomAvail && !avail.streamId.empty();

		if (!smash4_online::can_offer_room_watch(rwIn))
		{
			if (sameRoomAvail && avail.inGame && !avail.roomWatchEnabled)
				SetRoomRulesToast("Spectating is disabled for this match", 3);
			return false;
		}

		Smash4Spectate::RegisterRoomWatchPumpCallback(&PumpAndSyncRoomWatchRoomState);
		if (!Smash4Spectate::StartRoomWatch(rm.code, avail.streamId))
		{
			Smash4Spectate::RegisterRoomWatchPumpCallback(nullptr);
			return false;
		}
		(void)RoomSetWatching(true);
		TransitionPhase(MatchLifecyclePhase::RoomWatching, ExitDisposition::None);
		BumpFilterSnapEpoch();
		cemuLog_log(LogType::Force, "[Smash4Online] Entered in-process RoomWatch (room='{}', stream='{}')",
			rm.code, avail.streamId);
		return true;
#else
		return false;
#endif
	}

	void StopRoomWatch()
	{
		if (Smash4Spectate::IsRoomWatchMode())
			Smash4Spectate::RequestExitSpectate();
	}

	void SetMockRoomState(const BrawlOnlineCore::RoomSnapshot& snap)
	{
		{
			std::lock_guard lk(g_mtx);
			g_mockRoomActive = true;
			g_mockRoomSnapshot = snap;
			g_inRoomSessionMode = true;
			g_roomOptHasTeams = false;
			g_roomOptHasVis = false;
			g_cssLastTeamModeApplied = -1;
			++g_cssMockVersion;
			g_lastPanelNameText.fill({});
			g_lastPanelStatusText.fill({});
			g_cssMsbtRefreshPending = true;
		}
		UpdateOnlineCssMsbtOverrides();
		cemuLog_log(LogType::Force, "[Smash4Online] Mock room state injected (code='{}', teamsMode={}, vis={}, slots={})",
			snap.code, static_cast<int>(snap.teamsMode), static_cast<int>(snap.visibility), snap.slots.size());
	}

	void ClearMockRoomState()
	{
		{
			std::lock_guard lk(g_mtx);
			g_mockRoomActive = false;
			g_mockRoomSnapshot = {};
			g_cssLastTeamModeApplied = -1;
			g_lastRoomLocalSlot = -1;
			g_roomSlotTransitionFrame = 0;
			g_rulesSigInitialized = false;
			g_lastSyncedRulesSig.clear();
			g_receivedServerRoomRules = false;
			g_lastPanelNameText.fill({});
			g_lastPanelStatusText.fill({});
			g_cssMsbtRefreshPending = true;
		}
		UpdateOnlineCssMsbtOverrides();
		cemuLog_log(LogType::Force, "[Smash4Online] Mock room state cleared");
	}


	bool SendQuickChat(uint8_t group, uint8_t dir, std::string& sentTextOut)
	{
		if (!BrawlOnlineCore::IsAvailable())
			return false;
		EnsureBrawlOnlineCoreInit();
		if (!BrawlOnlineCore::QuickChatSendDirect(group, dir, sentTextOut))
			return false;
		g_chatCacheDirty.store(true, std::memory_order_release);
		g_chatHasLinesOrActive.store(true, std::memory_order_release);
		{
			std::lock_guard lk(g_mtx);
			g_quickChatBanner = sentTextOut;
			g_quickChatUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
		}
		cemuLog_log(LogType::Force, "[Smash4Online] QuickChat sent (g={}, d={}): '{}'", group, dir, sentTextOut);
		return true;
	}

	void AbortSpectate()
	{
		if (BrawlOnlineCore::IsAvailable())
			BrawlOnlineCore::SpectateAbortWatch();
	}

	void TriggerLras()
	{
		if (g_state.load(std::memory_order_acquire) != State::InMatchRollback)
			return;
		bool rankedNow = false;
		{
			std::lock_guard lk(g_mtx);
			rankedNow = g_activeSetup.rankedMode || (g_activeHandover.mode == BrawlOnlineCore::SearchMode::Ranked);
		}
		if (!IsManualLrasAllowedForMatch(rankedNow))
		{
			cemuLog_log(LogType::Force, "[Smash4Online] Ignoring manual LRAS request in Ranked mode");
			return;
		}
		g_loggedUnpausedAbort.store(false, std::memory_order_release);
		g_pendingMeleeAbortFlags.store(true, std::memory_order_release);
		g_pendingLrasAbort.store(true, std::memory_order_release);
		cemuLog_log(LogType::Force, "[Smash4Online] LRAS requested (queued clean abort to CSS)");
	}

	void InjectTestHandover(const BrawlOnlineCore::MatchHandover& ho, bool skipStageStrike,
	                        bool enableCharPick, bool skipPingCheck)
	{
		std::lock_guard lk(g_mtx);
		g_injectedTestHandover = ho;
		g_injectedSkipStageStrike = skipStageStrike;
		g_injectedEnableCharPick = enableCharPick;
		g_injectedSkipPingCheck = skipPingCheck;
		g_hasInjectedTestHandover = true;
		g_activeSearchMode = ho.mode;
		g_inRoomSessionMode = (ho.mode == BrawlOnlineCore::SearchMode::Teams);
		cemuLog_log(LogType::Force, "[Smash4Online] Injected test handover (matchId='{}', mode={}, localSlot={}, localPort={}, players={}, skipStrike={}, charPick={}, skipPing={})",
			ho.matchId, static_cast<int>(ho.mode), ho.localSlot, ho.localPort, ho.players.size(),
			skipStageStrike ? 1 : 0, enableCharPick ? 1 : 0, skipPingCheck ? 1 : 0);
	}

	uint32_t GetSyntheticPrincipalId()
	{
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			if (acc.loggedIn && !acc.uid.empty())
			{
				const uint32_t h = static_cast<uint32_t>(Fnv1a64(acc.uid) & 0x7FFFFFFFu);
				return h ? h : 0x424F0001u;
			}
		}
		return 0x424F0001u;
	}

	std::string GetSyntheticAccountId()
	{
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			if (acc.loggedIn)
			{
				if (!acc.connectCode.empty())
					return acc.connectCode.substr(0, 16);
				if (!acc.displayName.empty())
					return acc.displayName.substr(0, 16);
			}
		}
		return BrandName();
	}


	void FillHarnessStatusJson(picojson::object& out)
	{
		out["eligible"] = picojson::value(g_eligible.load(std::memory_order_acquire));
		out["enabled"] = picojson::value(g_enabled.load(std::memory_order_acquire));
		out["state"] = picojson::value(std::string(StateToString(GetState())));
		out["scene"] = picojson::value(GetCurrentSceneName());
		out["has_base_snapshot"] = picojson::value(Rollback::HasBaseSnapshot());
		{
			std::lock_guard lk(g_mtx);
			out["deferred_search_pending"] = picojson::value(g_deferredQueue.IsPending());
		}
		out["in_practice_queue"] = picojson::value(g_inPracticeQueue.load(std::memory_order_acquire));
		out["mm_available"] = picojson::value(BrawlOnlineCore::IsAvailable());
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			const auto st = BrawlOnlineCore::GetSearchStatus();
			out["mm_logged_in"] = picojson::value(acc.loggedIn);
			out["mm_display_name"] = picojson::value(acc.displayName);
			out["mm_code"] = picojson::value(acc.connectCode);
			out["mm_state"] = picojson::value(static_cast<double>(static_cast<int>(st.state)));
			out["mm_error"] = picojson::value(st.errorMessage);
			out["mm_local_port"] = picojson::value(static_cast<double>(st.localPort));

			// Milestone 3 telemetry: Room (full docs/design/rooms.md fields), Stage Striking, QuickChat & Spectate
			const auto room = GetEffectiveRoomSnapshot();
			picojson::object roomObj;
			roomObj["in_room"] = picojson::value(room.inRoom);
			roomObj["joining"] = picojson::value(room.joining);
			roomObj["code"] = picojson::value(room.inviteOnly ? "" : room.code);
			roomObj["is_host"] = picojson::value(room.isHost);
			roomObj["visibility"] = picojson::value(static_cast<double>(static_cast<int>(room.visibility)));
			roomObj["teams_mode"] = picojson::value(static_cast<double>(static_cast<int>(room.teamsMode)));
			roomObj["invite_only"] = picojson::value(room.inviteOnly);
			roomObj["local_slot"] = picojson::value(static_cast<double>(room.localSlot));
			roomObj["host_slot"] = picojson::value(static_cast<double>(room.hostSlot));
			roomObj["game_number"] = picojson::value(static_cast<double>(room.gameNumber));
			roomObj["status_text"] = picojson::value(room.statusText);
			roomObj["ready"] = picojson::value(g_roomLocalReady);
			picojson::array rSlotsArr;
			for (const auto& sl : room.slots)
			{
				picojson::object so;
				so["open"] = picojson::value(sl.open);
				so["occupied"] = picojson::value(sl.occupied);
				so["host"] = picojson::value(sl.host);
				so["ready"] = picojson::value(sl.ready);
				so["sitting_out"] = picojson::value(sl.sittingOut);
				so["watching"] = picojson::value(sl.watching);
				so["in_game"] = picojson::value(sl.inGame);
				so["team"] = picojson::value(static_cast<double>(sl.team));
				so["fighter_id"] = picojson::value(static_cast<double>(sl.fighterId));
				so["costume_id"] = picojson::value(static_cast<double>(sl.costumeId));
				so["wins"] = picojson::value(static_cast<double>(sl.wins));
				so["display_name"] = picojson::value(sl.name);
				rSlotsArr.emplace_back(so);
			}
			roomObj["slots"] = picojson::value(rSlotsArr);
			picojson::object rRulesObj;
			rRulesObj["valid"] = picojson::value(room.rules.valid);
			rRulesObj["stocks"] = picojson::value(static_cast<double>(room.rules.stocks));
			rRulesObj["time_minutes"] = picojson::value(static_cast<double>(room.rules.timeMinutes));
			rRulesObj["team_attack"] = picojson::value(room.rules.teamAttack);
			rRulesObj["pause_normal"] = picojson::value(room.rules.pauseNormal);
			rRulesObj["best_of"] = picojson::value(static_cast<double>(room.ruleset.bestOf));
			roomObj["rules"] = picojson::value(rRulesObj);
			out["room"] = picojson::value(roomObj);

			bool chatDummy = false;
			const auto chatView = BrawlOnlineCore::ChatGetView(0, chatDummy);
			picojson::array chatArr;
			for (const auto& ln : chatView.recentLines)
				chatArr.emplace_back(ln.sender.empty() ? ln.text : (ln.sender + ": " + ln.text));
			out["chat_lines"] = picojson::value(chatArr);
			out["recent_chat_count"] = picojson::value(static_cast<double>(chatView.recentLines.size()));
			out["show_rank"] = picojson::value(acc.showRank);
			const auto rkStat = BrawlOnlineCore::GetRankedRankInfo();
			out["ranked_sets_played"] = picojson::value(static_cast<double>(rkStat.setsPlayed));
			out["room_local_slot"] = picojson::value(static_cast<double>(room.localSlot));

			const auto ss = BrawlOnlineCore::StageSetupCurrent();
			picojson::object ssObj;
			ssObj["active"] = picojson::value(ss.active);
			ssObj["step_type"] = picojson::value(static_cast<double>(static_cast<int>(ss.type)));
			ssObj["my_turn"] = picojson::value(ss.myTurn);
			ssObj["is_striking"] = picojson::value(ss.isStriking);
			ssObj["anyone_picks"] = picojson::value(ss.anyonePicks);
			ssObj["actor_slot"] = picojson::value(static_cast<double>(ss.actorSlot));
			ssObj["count"] = picojson::value(static_cast<double>(ss.count));
			ssObj["seconds"] = picojson::value(static_cast<double>(ss.seconds));
			ssObj["decided_stage"] = picojson::value(static_cast<double>(ss.decidedStage));
			ssObj["text"] = picojson::value(FormatSssHeaderText(ss));
			picojson::array selArr;
			for (uint8_t sid : ss.selectable)
				selArr.emplace_back(static_cast<double>(sid));
			ssObj["selectable"] = picojson::value(selArr);
			picojson::array pageArr;
			for (uint8_t sid : ss.page)
				pageArr.emplace_back(static_cast<double>(sid));
			ssObj["page"] = picojson::value(pageArr);
			picojson::array struckArr;
			for (uint8_t sid : ss.struck)
				struckArr.emplace_back(static_cast<double>(sid));
			ssObj["struck"] = picojson::value(struckArr);
			out["stage_setup"] = picojson::value(ssObj);

			const auto sp = BrawlOnlineCore::GetSpectateStatus();
			picojson::object spObj;
			spObj["watching"] = picojson::value(sp.watching || Smash4Spectate::IsRoomWatchMode());
			spObj["uploading"] = picojson::value(sp.uploading);
			spObj["summary"] = picojson::value(sp.summary);
			spObj["room_watch_active"] = picojson::value(Smash4Spectate::IsRoomWatchMode());
#if defined(ENABLE_4GLORY_PLUGIN)
			if (IsForGloryMode())
			{
				const auto avail = ForGloryOnline::CoreBackend::GetRoomWatchAvailability();
				spObj["room_watch_stream_ready"] = picojson::value(
					avail.checked && avail.inGame && avail.roomWatchEnabled && !avail.streamId.empty());
			}
#endif
			out["spectate"] = picojson::value(spObj);
		}
		const auto netHud = Rollback::GetNetHudMetrics();
		const uint64_t ramHash = Rollback::GetCachedMatchRamHash();
		char ramHashBuf[32]{};
		std::snprintf(ramHashBuf, sizeof(ramHashBuf), "0x%016llx", static_cast<unsigned long long>(ramHash));
		char bcBuf[32]{};
		std::snprintf(bcBuf, sizeof(bcBuf), "0x%08x", g_battleCtrlThis.load(std::memory_order_acquire));
		const uint32_t matchCtrl = g_matchCtrlThis.load(std::memory_order_acquire);
		const uint32_t liveMatchFrame = (matchCtrl >= 0x10000000u && memory_isAddressRangeAccessible(matchCtrl + 0x314u, 4))
			? ReadBE32(matchCtrl + 0x314u)
			: 0u;
		const uint32_t liveRemainingFrames = (matchCtrl >= 0x10000000u && memory_isAddressRangeAccessible(matchCtrl + 0x310u, 4))
			? ReadBE32(matchCtrl + 0x310u)
			: 0u;
		const bool localCoinHeld = IsLocalCoinHeldInHand();
		float localCursorX = 0.0f;
		float localCursorY = 0.0f;
		const bool hasLocalCursorPos = TryReadLocalCssCursorPos(localCursorX, localCursorY);

		{
			std::lock_guard lk(g_mtx);
			out["in_match_net"] = picojson::value(GetState() == State::InMatchRollback && g_activeSetup.startNetSession);
			out["sim_frame"] = picojson::value(static_cast<double>(netHud.simFrame > 0 ? netHud.simFrame : Rollback::GetSimFrame()));
			out["live_match_frame"] = picojson::value(static_cast<double>(liveMatchFrame));
			out["live_remaining_frames"] = picojson::value(static_cast<double>(liveRemainingFrames));
			{
				bool hasTransportDelay = false;
				int transportDelay = -1;
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode() && ForGloryOnline::CoreBackend::IsActive())
				{
					if (auto* tr = ForGloryOnline::CoreBackend::GetTransportAdapter(); tr && tr->IsConnected())
					{
						hasTransportDelay = true;
						transportDelay = tr->InputDelay();
					}
				}
#endif
				const int reportedDelay = ResolveLiveOnlineSessionInputDelay(
					GetState() == State::InMatchRollback,
					netHud.connected,
					netHud.inputDelay,
					hasTransportDelay,
					transportDelay,
					Rollback::GetEffectiveInputDelay());
				out["input_delay"] = picojson::value(static_cast<double>(reportedDelay));
			}
			out["gc_slot_mask"] = picojson::value(static_cast<double>(g_gcSlotMask.load(std::memory_order_acquire)));
			out["has_key_config"] = picojson::value(g_hasRememberedKeyConfig);
			out["key_config_crc32"] = picojson::value(static_cast<double>(g_hasRememberedKeyConfig ? Crc32Bytes(g_rememberedKeyConfig.data(), g_rememberedKeyConfig.size()) : 0u));
			picojson::array ptArr;
			picojson::array ppArr;
			for (int i = 0; i < 4; ++i)
			{
				ptArr.emplace_back(g_panelTexts[i]);
				ppArr.emplace_back(static_cast<double>(g_panelPortraits[i]));
			}
			out["panel_texts"] = picojson::value(ptArr);
			out["panel_portraits"] = picojson::value(ppArr);
			picojson::array cssKindsArr;
			picojson::array cssFightersArr;
			for (uint32_t s = 0; s < 4u; ++s)
			{
				const uint32_t sb = kVaCssSelectionBlock + s * kCssSlotStride;
				const uint8_t kind = memory_isAddressRangeAccessible(sb + 0x18u + 0x06u, 1u)
					? ReadU8(sb + 0x18u + 0x06u) : 1u;
				const uint8_t fid = memory_isAddressRangeAccessible(sb + 0x18u + 0x02u, 1u)
					? ReadU8(sb + 0x18u + 0x02u) : 0xFFu;
				cssKindsArr.emplace_back(static_cast<double>(kind));
				cssFightersArr.emplace_back(static_cast<double>(fid));
			}
			out["css_slot_kinds"] = picojson::value(cssKindsArr);
			out["css_slot_fighters"] = picojson::value(cssFightersArr);
			out["paired_css_peer_active"] = picojson::value(g_pairedCssPeerActive);
			out["ram_hash"] = picojson::value(std::string(ramHashBuf));
			out["desyncs"] = picojson::value(static_cast<double>(netHud.desyncs));
			out["rollbacks"] = picojson::value(static_cast<double>(netHud.rollbacksTriggered));
			out["max_rollback_depth"] = picojson::value(static_cast<double>(netHud.maxRollbackDepth));
			out["ping_ms"] = picojson::value(static_cast<double>(netHud.avgPingMs));
			out["stall_ms"] = picojson::value(static_cast<double>(netHud.stallMs));
			out["peer_disconnected"] = picojson::value(g_peerDisconnectedLatched || netHud.peerDisconnected);
			out["disconnect_countdown_frames"] = picojson::value(static_cast<double>(g_disconnectCountdownFrames));
			out["lras_hold_frames"] = picojson::value(static_cast<double>(g_lrasHoldFrames));
			out["battle_ctrl_ptr"] = picojson::value(std::string(bcBuf));
			out["game_number"] = picojson::value(static_cast<double>(g_activeGameNumber));

			picojson::array winsArr;
			winsArr.emplace_back(static_cast<double>(g_setWins[0]));
			winsArr.emplace_back(static_cast<double>(g_setWins[1]));
			out["set_wins"] = picojson::value(winsArr);

			picojson::array afArr;
			for (uint32_t s = 0; s < 8u; ++s)
			{
				const auto& p = g_activeSetup.players[s];
				if (!p.active)
					continue;
				picojson::object po;
				po["slot"] = picojson::value(static_cast<double>(s));
				po["fighter_id"] = picojson::value(static_cast<double>(p.fighterId));
				po["costume_id"] = picojson::value(static_cast<double>(p.costumeId));
				po["is_cpu"] = picojson::value(p.isCpu);
				po["stage_id"] = picojson::value(static_cast<double>(g_activeSetup.stageId));
				po["nametag"] = picojson::value(p.nametag);
				afArr.emplace_back(po);
			}
			out["active_setup_fighters"] = picojson::value(afArr);

			picojson::object mrObj;
			mrObj["valid"] = picojson::value(g_lastMatchResult.valid);
			mrObj["is_team_battle"] = picojson::value(g_lastMatchResult.isTeamBattle);
			mrObj["num_winners"] = picojson::value(static_cast<double>(g_lastMatchResult.numWinners));
			mrObj["winner_slot"] = picojson::value(static_cast<double>(g_lastMatchResult.winnerSlot));
			mrObj["winner_team"] = picojson::value(static_cast<double>(g_lastMatchResult.winnerTeam));
			mrObj["display_winner_slot"] = picojson::value(static_cast<double>(g_lastMatchResult.displayWinnerSlot));
			mrObj["last_place_slot"] = picojson::value(static_cast<double>(g_lastMatchResult.lastPlaceSlot));
			mrObj["game_number"] = picojson::value(static_cast<double>(g_lastMatchResult.gameNumber));
			picojson::array mrPlayers;
			for (uint32_t s = 0; s < 8u; ++s)
			{
				const auto& pr = g_lastMatchResult.players[s];
				if (pr.kind == 2)
					continue;
				picojson::object po;
				po["slot"] = picojson::value(static_cast<double>(s));
				po["kind"] = picojson::value(static_cast<double>(pr.kind));
				po["stocks"] = picojson::value(static_cast<double>(pr.stocks));
				po["rank"] = picojson::value(static_cast<double>(pr.rank));
				po["kos"] = picojson::value(static_cast<double>(pr.kos));
				po["falls"] = picojson::value(static_cast<double>(pr.falls));
				po["sds"] = picojson::value(static_cast<double>(pr.sds));
				po["elim_frame"] = picojson::value(static_cast<double>(pr.elimFrame));
				mrPlayers.emplace_back(po);
			}
			mrObj["players"] = picojson::value(mrPlayers);
			out["last_match_result"] = picojson::value(mrObj);

			out["stage_select_ctor_hits"] = picojson::value(static_cast<double>(g_stageSelectCtorHits));
			out["friend_list_ctor_hits"] = picojson::value(static_cast<double>(g_friendListCtorHits));
			out["disabled_btn_blocks"] = picojson::value(static_cast<double>(g_disabledBtnBlockHits));
			out["css_offline_btn_suppressed"] = picojson::value(static_cast<double>(g_cssOfflineBtnSuppressedHits));
			out["css_offline_exit_blocked"] = picojson::value(static_cast<double>(g_cssOfflineExitBlockedHits));
			out["online_mode"] = picojson::value(ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode());
			out["online_css_session"] = picojson::value(g_onlineCssSession);
			out["on_css_live"] = picojson::value(g_onCssLive);
			out["css_locked"] = picojson::value(g_onlineCssLock);
			out["mock_room_active"] = picojson::value(g_mockRoomActive);
			out["panel_bindings"] = picojson::value(static_cast<double>(g_panelLumenBindings.size()));
			out["coin_placed"] = picojson::value(g_localCoinPlaced);
			out["coin_held"] = picojson::value(localCoinHeld);
			if (hasLocalCursorPos)
			{
				out["cursor_x"] = picojson::value(static_cast<double>(localCursorX));
				out["cursor_y"] = picojson::value(static_cast<double>(localCursorY));
			}
			out["local_fighter"] = picojson::value(static_cast<double>(g_localLiveFighterId));
			out["local_costume"] = picojson::value(static_cast<double>(g_localLiveCostumeId));
			out["room_bar_focused"] = picojson::value(g_roomBarFocused);
			out["room_bar_focus_idx"] = picojson::value(static_cast<double>(g_roomBarFocusIdx));
			out["with_friends_cursor"] = picojson::value(static_cast<double>(g_withFriendsCursor));
			out["keypad_text"] = picojson::value(g_keypadText);
			out["keypad_ghost"] = picojson::value(g_keypadGhostSuffix);
			out["keypad_suggestion"] = picojson::value(g_keypadSuggestionFull);
			out["code_prompt"] = picojson::value(static_cast<double>(static_cast<int>(g_codePrompt)));
			out["code_prompt_error"] = picojson::value(g_codePromptError);
			out["quickchat_banner"] = picojson::value(g_quickChatBanner);
			const auto nowToast = std::chrono::steady_clock::now();
			out["room_rules_toast"] = picojson::value((!g_roomRulesToast.empty() && nowToast < g_roomRulesToastUntil) ? g_roomRulesToast : std::string());
			out["room_stage_switch_cursor"] = picojson::value(static_cast<double>(g_roomStageSwitchCursor));
			out["room_rulesets_count"] = picojson::value(static_cast<double>(g_availableRulesets.size()));
			out["online_menu_blocked"] = picojson::value(g_onlineMenuBlockedNotice && nowToast < g_onlineMenuBannerUntil);
			out["in_native_rules"] = picojson::value(g_inNativeRuleFlow.load(std::memory_order_acquire));
			out["native_popup_open"] = picojson::value(g_nativePopupOpen.load(std::memory_order_acquire));
			out["menu_view_id"] = picojson::value(static_cast<double>(g_activeMenuViewId.load(std::memory_order_acquire)));
			out["on_online_menu"] = picojson::value(g_currentScene == "MenuButtonSequenceScene" &&
				g_activeMenuViewVtbl.load(std::memory_order_acquire) == 0x1010F20Cu);
			picojson::array stArr, cpArr, strkArr;
			for (uint16_t id : g_roomRules.starters) stArr.emplace_back(static_cast<double>(id));
			for (uint16_t id : g_roomRules.counterpicks) cpArr.emplace_back(static_cast<double>(id));
			for (uint8_t k : g_roomRules.strikes) strkArr.emplace_back(static_cast<double>(k));
			out["room_starters"] = picojson::value(stArr);
			out["room_counterpicks"] = picojson::value(cpArr);
			out["room_bans"] = picojson::value(static_cast<double>(g_roomRules.bans));
			out["room_dsr"] = picojson::value(g_roomRules.dsr);
			out["room_style"] = picojson::value(static_cast<double>(g_roomRules.style));
			out["room_damage_ratio"] = picojson::value(static_cast<double>(g_roomRules.damageRatio));
			out["room_item_freq"] = picojson::value(static_cast<double>(g_roomRules.itemFrequency));
			picojson::object rrObj;
			rrObj["style"] = picojson::value(static_cast<double>(g_roomRules.style));
			rrObj["stocks"] = picojson::value(static_cast<double>(g_roomRules.stocks));
			rrObj["time_minutes"] = picojson::value(static_cast<double>(g_roomRules.timeMinutes));
			rrObj["damage_ratio"] = picojson::value(static_cast<double>(g_roomRules.damageRatio));
			rrObj["team_attack"] = picojson::value(g_roomRules.teamAttack);
			rrObj["pause_normal"] = picojson::value(g_roomRules.pauseNormal);
			rrObj["score_display"] = picojson::value(g_roomRules.scoreDisplay);
			rrObj["damage_gauge"] = picojson::value(g_roomRules.damageGauge);
			rrObj["item_frequency"] = picojson::value(static_cast<double>(g_roomRules.itemFrequency));
			rrObj["hazards"] = picojson::value(g_roomRules.hazards);
			rrObj["stock_control"] = picojson::value(g_roomRules.stockControl);
			rrObj["custom_fighters"] = picojson::value(g_roomRules.customFighters);
			rrObj["handicap"] = picojson::value(g_roomRules.handicap);
			rrObj["handicap_max_percent"] = picojson::value(static_cast<double>(g_roomRules.handicapMaxPercent));
			rrObj["best_of"] = picojson::value(static_cast<double>(g_roomRules.bestOf));
			rrObj["stage_choice"] = picojson::value(static_cast<double>(g_roomRules.stageChoice));
			rrObj["bans"] = picojson::value(static_cast<double>(g_roomRules.bans));
			rrObj["dsr"] = picojson::value(g_roomRules.dsr);
			rrObj["alternate_stages"] = picojson::value(g_roomRules.alternateStages);
			rrObj["starters"] = picojson::value(stArr);
			rrObj["counterpicks"] = picojson::value(cpArr);
			rrObj["strikes"] = picojson::value(strkArr);
			rrObj["ruleset_code"] = picojson::value(g_roomRules.rulesetCode);
			rrObj["ruleset_name"] = picojson::value(g_roomRules.rulesetName);
			out["room_rules"] = picojson::value(rrObj);
			out["in_online_stage_strike"] = picojson::value(g_inOnlineStageStrike.load(std::memory_order_acquire));
			out["sss_illegal_click_rejects"] = picojson::value(static_cast<double>(g_sssIllegalClickRejects));
			out["offline_rules_saved"] = picojson::value(g_savedOfflineRules.saved);
			out["app_rule_stocks"] = picojson::value(static_cast<double>(ReadU8(kVaAppState + kAppRuleLiveOff + 0x02u)));
			out["app_rule_minutes"] = picojson::value(static_cast<double>(ReadU8(kVaAppState + kAppRuleLiveOff + 0x01u)));
			{
				ForGloryOnline::Hygiene::ModGraphicPackActivationDiagnostic modDiag{};
				const bool modDiagChecked = g_modActivationDiagChecked.load(std::memory_order_acquire);
				{
					std::lock_guard diagLk(g_modActivationDiagMtx);
					modDiag = g_modActivationDiag;
				}
				out["mod_activation_diag_checked"] = picojson::value(modDiagChecked);
				out["mod_expected_active"] = picojson::value(modDiag.expectedModActive);
				out["active_mod_graphic_pack_count"] = picojson::value(static_cast<double>(modDiag.activeModPacks));
				out["active_graphic_pack_count"] = picojson::value(static_cast<double>(modDiag.totalActivePacks));
				out["mod_activation_mismatch"] = picojson::value(modDiag.activationMismatch);
				out["expected_mod_key"] = picojson::value(modDiag.expectedModKey);
			}
			out["ping_check_active"] = picojson::value(g_pingCheckActive);
			out["ping_check_rtt_ms"] = picojson::value(static_cast<double>(g_pingCheckMeasuredMs));
			out["char_pick_active"] = picojson::value(g_charPickActive);
			{
				const int mySlot = std::clamp(g_charPickHandover.localSlot, 0, 7);
				const int cpTurn = ComputeCharPickTurnSlot(
					g_charPickActive, g_charPickWinnerSlot, mySlot, g_charPickMyLocked, g_charPickPeerLocked);
				out["char_pick_turn_slot"] = picojson::value(static_cast<double>(cpTurn));
				int cpSecs = 0;
				if (g_charPickActive)
				{
					const int liveSecs = ComputeCharPickSecondsLeft(std::chrono::steady_clock::now(), g_charPickDeadline);
					const bool pairedNow = (g_pairedRematchState == PairedRematchState::ActiveOnCss);
					cpSecs = ResolveCanonicalCharPickDisplaySeconds(
						g_onlineCssSession && g_onCssLive, true, pairedNow, liveSecs, g_cssLastCharPickSecRendered);
				}
				out["char_pick_seconds"] = picojson::value(static_cast<double>(cpSecs));
			}
			out["char_pick_my_locked"] = picojson::value(g_charPickMyLocked);
			out["char_pick_peer_locked"] = picojson::value(g_charPickPeerLocked);
			out["desync_detected_in_game"] = picojson::value(g_desyncDetectedInGame);
			out["desync_recovery_count"] = picojson::value(static_cast<double>(g_desyncRecoveryCount));
			out["pause_quit_hint_frames"] = picojson::value(static_cast<double>(g_pauseQuitHintFrames.load(std::memory_order_acquire)));
			out["direct_peer_connected"] = picojson::value(g_directPeerConnected);
			out["in_twos_party_mode"] = picojson::value(g_inTwosPartyMode);
			{
				const auto ss = BrawlOnlineCore::StageSetupCurrent();
				picojson::array dsrArr;
				for (uint8_t sid : ss.dsrLocked)
					dsrArr.emplace_back(static_cast<double>(sid));
				out["sss_dsr_locked"] = picojson::value(dsrArr);
			}
			{
				picojson::array hovArr;
				for (int s = 0; s < 4; ++s)
				{
					if (!g_s4ssRemoteHover[s].valid)
						continue;
					picojson::object ho;
					ho["slot"] = picojson::value(static_cast<double>(s));
					ho["stage"] = picojson::value(static_cast<double>(g_s4ssRemoteHover[s].stageId));
					ho["omega"] = picojson::value(g_s4ssRemoteHover[s].isOmega != 0);
					hovArr.emplace_back(ho);
				}
				out["sss_remote_hovers"] = picojson::value(hovArr);
			}
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				const auto acc = BrawlOnlineCore::GetAccountInfo();
				const auto rk = BrawlOnlineCore::GetRankedRankInfo();
				out["ranked_rating"] = picojson::value(static_cast<double>(rk.state == 2u ? rk.rating : acc.rankedRating));
				out["ranked_change"] = picojson::value(static_cast<double>(rk.hasChange ? rk.change : 0.0f));
			}
			{
				bool repRec = false;
				std::string repPath;
				uint32_t repFrames = 0;
				uint32_t specChunks = 0;
				BrawlOnlineCore::ReplayGetStats(repRec, repPath, repFrames, specChunks);
				bool repPlay = false;
				uint32_t repPlayFrames = 0;
				uint32_t repMis = 0;
				Rollback::GetReplayPlaybackStats(repPlay, repPlayFrames, repMis);
				out["last_replay_path"] = picojson::value(repPath);
				out["replay_recording"] = picojson::value(repRec);
				out["replay_playback"] = picojson::value(repPlay);
				out["replay_frames_recorded"] = picojson::value(static_cast<double>(repFrames));
				out["replay_playback_frames"] = picojson::value(static_cast<double>(repPlayFrames));
				out["replay_checksum_mismatches"] = picojson::value(static_cast<double>(repMis));
				out["spectate_chunks_uploaded"] = picojson::value(static_cast<double>(specChunks));
			}
		}
	}


	void SetSaltyRunback(bool enabled)
	{
		std::lock_guard lk(g_mtx);
		if (g_activeSetup.rankedMode || g_activeHandover.mode == BrawlOnlineCore::SearchMode::Ranked)
			enabled = false;
		g_activeSetup.saltyRunback = enabled;
	}

	namespace Detail
	{
		bool ResolveDefaultAutoSkipResults() noexcept
		{
			auto parseEnv = [](const char* key, bool& out) noexcept -> bool {
				const char* v = std::getenv(key);
				if (!v || !v[0])
					return false;
				if (v[0] == '0' || v[0] == 'f' || v[0] == 'F' || v[0] == 'n' || v[0] == 'N')
				{
					out = false;
					return true;
				}
				if (v[0] == '1' || v[0] == 't' || v[0] == 'T' || v[0] == 'y' || v[0] == 'Y')
				{
					out = true;
					return true;
				}
				return false;
			};
			bool val = true; // BrawlOnline default: skip Results straight back to Online CSS
			if (parseEnv("FORGLORY_SKIP_RESULTS", val))
				return val;
			if (parseEnv("SM4SHNET_SKIP_RESULTS", val))
				return val;
			return true;
		}

		void ClearMatchSessionHandoverStateLocked() noexcept
		{
			g_pairedCssPeerActive = false;
			g_pairedCssOpponentName.clear();
			g_pairedCssLocalReady = false;
			g_pairedCssRemoteReady = false;
			g_directPeerConnected = false;
			g_directOpponentName.clear();
			g_activeConnectCode.clear();
			g_directRandomStagePoolKey.clear();
			g_rankedOpponentName.clear();
			g_pairedOpponentName.clear();
			g_pairedRematchState = PairedRematchState::Idle;
			g_pairedRematchCount = 0u;
			g_randomPickMask = 0u;
			g_randomCostumePrefMask = 0u;
			g_offlineLaunchRandomSessionId.clear();
			g_saltyRunbackCount = 0u;
			g_pairedLastStageId = 0xFFu;
			g_pairedAllPeersUnownedDlcStageMask = 0u;
			g_pairedPeerEverHeardOnCss = false;
			g_pairedLastPeerRxAt = {};
			g_cssLast1v1HideP2 = -1;
			g_lastCommittedPanel[1] = {};
			g_cssMsbtRefreshPending = true;
			g_forceClear1v1P2Panel.store(true, std::memory_order_release);
			g_holdZTracker.Reset();
			for (auto& z : g_pairedUnlockedHoldZ)
				z.Reset(false);
			g_hasActiveHandover = false;
			g_activeHandover = {};
			g_activeMatchId.clear();
			g_activeGameNumber = 0u;
			g_desyncTrack.replayActiveForCurrentLaunch = false;
			g_hasPendingNetHandover = false;
			g_pendingNetHandover = {};
			g_pendingReenterStageSelectAfterCss = false;
			g_pendingBo3NextGame = false;
			g_bo3LastWinnerSlot = -1;
			g_postStrikeCharPick.active = false;
			g_postStrikeCharPick.winnerSlot = -1;
			g_postStrikeCharPick.game = 0u;
			g_postStrikeCharPick.handover = {};
			g_postStrikeCharPick.popSssToCss.store(false, std::memory_order_release);
			g_practiceQueueAck.awaiting.store(false, std::memory_order_release);
			g_pendingEnterPractice.store(false, std::memory_order_release);
			g_awaitingPracticeLaunch.store(false, std::memory_order_release);
			g_prePracticeCssPick.Reset();
			g_pendingClearHandoverOnReturn = false;
			g_roomLocalReady = false;
			g_onlineCssLock = false;
			g_desyncRecoveryCount = 0u;
			g_desyncDetectedInGame = false;
			g_desyncCountdownFrames = 0;
			g_charPickActive = false;
			g_rankedCharPickRatedCommitted = false;
			g_rankedCharPickPreCommitMask.store(false, std::memory_order_release);
			g_charPickMyLocked = false;
			g_charPickPeerLocked = false;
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
			g_charPickPeerName.clear();
			g_deferredQueue.Clear();
			g_searchStartedAt = {};
		}

		// Preserves Smash 4's live in-RAM SaveData (system_data.bin + adjacent account_data.bin +
		// GuestMiiManager SaveData Mii slots) across Rollback::RestoreBaseSnapshot() so any
		// nametag/control profile, custom Mii, option, or My Music edit created after BaseSnapshot
		// capture is never rewound in RAM or deleted on disk auto-save. Also bumps the snapshot
		// rewind epoch so any in-flight async FSA save-write completion cannot corrupt rewound RAM.
		bool RestoreBaseSnapshotPreservingSaveData(int32_t& coreIndex)
		{
			auto readGuestBe32 = [](uint32_t va, uint32_t& out) noexcept -> bool {
				if (va < 0x10000000u || !memory_isAddressRangeAccessible(va, 4u))
					return false;
				out = ReadBE32(va);
				return true;
			};
			auto readGuestBytes = [](uint32_t va, uint8_t* dst, size_t len) noexcept -> bool {
				if (!dst || len == 0u || va < 0x10000000u ||
				    !memory_isAddressRangeAccessible(va, static_cast<uint32_t>(len)))
					return false;
				std::memcpy(dst, memory_getPointerFromVirtualOffset(va), len);
				return true;
			};
			auto writeGuestBytes = [](uint32_t va, const uint8_t* src, size_t len) noexcept -> bool {
				if (!src || len == 0u || va < 0x10000000u ||
				    !memory_isAddressRangeAccessible(va, static_cast<uint32_t>(len)))
					return false;
				uint8_t* dst = memory_getPointerFromVirtualOffset(va);
				Rollback::EnsureWritable(dst, len);
				std::memcpy(dst, src, len);
				return true;
			};

			ForGloryOnline::Hygiene::LiveSaveDataPreservationSnapshot saveSnap{};
			const bool capturedSave = ForGloryOnline::Hygiene::CaptureLiveSaveDataBeforeBaseRestore(
				saveSnap, readGuestBe32, readGuestBytes);

			ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().BumpSnapshotRestoreEpoch();
			if (!Rollback::RestoreBaseSnapshot(coreIndex))
				return false;
			ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().BumpSnapshotRestoreEpoch();
			// Guest RAM was rewound to BaseSnapshot: invalidate appliedCssCursorEpoch so host
			// state never assumes guest cursor[localSlot]->+0x04/+0x38 still matches activePad.
			g_localOnlinePadState.InvalidateAppliedCssCursorEpoch();

			if (capturedSave)
			{
				const auto res = ForGloryOnline::Hygiene::RestoreLiveSaveDataAfterBaseRestore(
					saveSnap, readGuestBe32, readGuestBytes, writeGuestBytes);
				if (res.systemDataChanged || res.restoredAccountData || res.restoredGuestMiiSlots)
				{
					cemuLog_log(LogType::Force,
						"[Smash4Online] Preserved live SaveData across BaseSnapshot restore (sys={} profiles={} miis={} acc={} gmSlots={})",
						res.restoredSystemData ? 1 : 0,
						res.profilesChanged ? 1 : 0,
						res.miiTableChanged ? 1 : 0,
						res.restoredAccountData ? 1 : 0,
						res.restoredGuestMiiSlots ? 1 : 0);
				}
			}
#if defined(ENABLE_4GLORY_PLUGIN)
			if (LaunchSettings::IsForGloryEnabled())
				ForGloryOnline::Extensions::OnBaseSnapshotRestored();
#endif
			return true;
		}
	} // namespace Detail

	void SetAutoSkipResults(bool enabled)
	{
		std::lock_guard lk(g_mtx);
		g_activeSetup.autoSkipResults = enabled;
	}

	void OnFrameBoundary(int32_t& coreIndex)
	{
		if (!g_enabled.load(std::memory_order_relaxed))
			return;

		UpdateOutputShaderStageFlagsFromGuest();
#if defined(ENABLE_4GLORY_PLUGIN)
		if (!Rollback::IsResimulating())
		{
			const bool isReplay = Rollback::IsReplayPlaybackActive();
			const bool isSpectate = Smash4Spectate::IsActiveMatchPlayback();
			const bool isNetMatch = Rollback::IsNetConnected() && Rollback::IsSessionRunning();
			if (isReplay || isSpectate || isNetMatch)
			{
				std::array<Rollback::PadInput, 8> vpPads{};
				std::array<GameCube::PadStatus, 8> gcPads{};
				uint8_t activeMask = 0u;
				uint8_t gcMask = 0u;
				for (int slot = 0; slot < 8; ++slot)
				{
					const uint8_t bit = static_cast<uint8_t>(1u << slot);
					if (Rollback::TryGetRollbackGCInput(slot, gcPads[static_cast<size_t>(slot)]))
					{
						activeMask |= bit;
						gcMask |= bit;
					}
					else if (Rollback::TryGetRollbackInput(slot, vpPads[static_cast<size_t>(slot)]))
					{
						activeMask |= bit;
					}
				}
				const auto idCfg = ForGloryOnline::InputDisplayUi::GetConfig();
				if (isReplay || isSpectate || idCfg.show_everyone)
				{
					ForGloryOnline::InputDisplayUi::ObserveSessionFrame(
						activeMask, gcMask, vpPads.data(), gcPads.data(), isReplay || isSpectate);
				}
				else
				{
					ForGloryOnline::InputDisplayUi::ClearSessionPads();
					const int localSlot = Rollback::GetLocalPlayerSlot();
					if (localSlot >= 0 && localSlot < 8)
					{
						const uint8_t bit = static_cast<uint8_t>(1u << localSlot);
						if ((gcMask & bit) != 0u)
						{
							ForGloryOnline::InputDisplayUi::ObserveLocalGcPad(
								static_cast<uint32_t>(localSlot), gcPads[static_cast<size_t>(localSlot)]);
						}
						else if ((activeMask & bit) != 0u)
						{
							const auto& vp = vpPads[static_cast<size_t>(localSlot)];
							if (vp.hasRawGC && vp.rawGC.IsConnected())
							{
								ForGloryOnline::InputDisplayUi::ObserveLocalGcPad(
									static_cast<uint32_t>(localSlot), vp.rawGC);
							}
							else if (vp.hasRawKpad)
							{
								ForGloryOnline::InputDisplayUi::ObserveLocalKpad(
									localSlot, vp.kpadDevType, vp.kpadHold,
									vp.kpadFsStickX, vp.kpadFsStickY, 0.0f, 0.0f);
							}
							else
							{
								const uint32_t btns =
									(vp.rawMappedVpadButtons != 0u) ? vp.rawMappedVpadButtons : vp.buttons;
								ForGloryOnline::InputDisplayUi::ObserveLocalVpad(
									0, btns, vp.lx, vp.ly, vp.rx, vp.ry);
							}
						}
					}
				}
			}
			else
			{
				ForGloryOnline::InputDisplayUi::ClearSessionPads();
			}
		}
#endif
		const uint64_t bootFrame = Rollback::GetBootSwapCount();

		// 1. Capture BaseSnapshot once after CSS settles and guest scene/portrait/layout managers are quiesced.
		bool checkBaseCapture = false;
		BaseSnapshotCaptureQuiesceInput quiesceIn{};
		{
			std::lock_guard lk(g_mtx);
			if (g_pendingBaseCapture && !Rollback::HasBaseSnapshot() &&
			    g_baseCaptureBackoff.ShouldAttempt(bootFrame))
			{
				checkBaseCapture = true;
				quiesceIn.bootFrame = bootFrame;
				quiesceIn.cssEnteredBootFrame = g_cssEnteredBootFrame;
				quiesceIn.onCssLive = g_onCssLive;
				quiesceIn.cssSceneThis = g_cssSceneThis;
				quiesceIn.cssUpdateFrame = g_cssUpdateFrame;
				quiesceIn.seqSceneThis = g_seqSceneThis;
				quiesceIn.sceneMgrThis = g_sceneMgrThis;
			}
		}
		if (checkBaseCapture && bootFrame >= quiesceIn.cssEnteredBootFrame + kBaseSnapshotMinCssWarmupFrames)
		{
			if (quiesceIn.seqSceneThis >= 0x10000000u && memory_isAddressRangeAccessible(quiesceIn.seqSceneThis, 4u))
			{
				const uint32_t liveSeqMgr = ReadBE32(quiesceIn.seqSceneThis);
				if (liveSeqMgr >= 0x01000000u)
					quiesceIn.sceneMgrThis = liveSeqMgr;
			}
			if (quiesceIn.sceneMgrThis >= 0x01000000u && memory_isAddressRangeAccessible(quiesceIn.sceneMgrThis, 0x15Cu))
			{
				quiesceIn.curScene = ReadBE32(quiesceIn.sceneMgrThis + 0x44u);
				if (quiesceIn.curScene >= 0x10000000u && memory_isAddressRangeAccessible(quiesceIn.curScene + 0x51u, 1u))
					quiesceIn.curIsExiting = ReadU8(quiesceIn.curScene + 0x51u);
				quiesceIn.enterCountdown = ReadBE32(quiesceIn.sceneMgrThis + 0x124u);
				quiesceIn.exitCountdown = ReadBE32(quiesceIn.sceneMgrThis + 0x128u);
				quiesceIn.transitionMode = ReadBE32(quiesceIn.sceneMgrThis + 0x12Cu);
				quiesceIn.replaceRequested = ReadU8(quiesceIn.sceneMgrThis + 0x159u);
				quiesceIn.popRequested = ReadU8(quiesceIn.sceneMgrThis + 0x15Au);
				quiesceIn.replaceRootRequested = ReadU8(quiesceIn.sceneMgrThis + 0x15Bu);
			}
			uint32_t portraitTopState = 0u;
			if (memory_isAddressRangeAccessible(0x102F72CCu, 4u))
			{
				const uint32_t pmWrap = ReadBE32(0x102F72CCu);
				if (pmWrap >= 0x01000000u && memory_isAddressRangeAccessible(pmWrap, 4u))
				{
					const uint32_t pmImpl = ReadBE32(pmWrap);
					if (pmImpl >= 0x01000000u && memory_isAddressRangeAccessible(pmImpl, 0x44u))
					{
						const uint32_t depth = ReadBE32(pmImpl + 0x40u);
						if (depth < 16u)
						{
							portraitTopState = ReadBE32(pmImpl + depth * 4u);
							quiesceIn.portraitMgrIdle = (portraitTopState <= 1u);
						}
						else
						{
							quiesceIn.portraitMgrIdle = false;
						}
					}
				}
			}
			if (memory_isAddressRangeAccessible(0x102F704Cu, 4u))
			{
				const uint32_t lm = ReadBE32(0x102F704Cu);
				if (lm >= 0x01000000u && memory_isAddressRangeAccessible(lm, 0x0Cu))
				{
					const uint32_t lmMode = ReadBE32(lm + 0x08u);
					const uint8_t lmFlag0 = ReadU8(lm + 0x00u);
					quiesceIn.cssLayoutExitIdle = (lmMode != 1u) || ((lmFlag0 & 1u) != 0u);
				}
			}
			if (IsBaseSnapshotCaptureGuestStateQuiesced(quiesceIn))
			{
				if (Rollback::CaptureBaseSnapshot(coreIndex))
				{
					{
						std::lock_guard lk(g_mtx);
						g_pendingBaseCapture = false;
						g_baseCaptureBackoff.Reset();
						g_baseSnapshotSeqSceneThis = g_seqSceneThis;
						g_baseSnapshotSceneMgrThis = (quiesceIn.sceneMgrThis >= 0x01000000u)
							? quiesceIn.sceneMgrThis
							: g_sceneMgrThis;
						g_baseSnapshotCssSceneThis = g_cssSceneThis;
						g_baseSnapshotCssBuiltForRoom = g_cssBuiltForRoom;
						// Preserve Searching if the user entered CSS from Online -> Ranked/Unranked/Direct!
						if (GetMatchLifecyclePhase() == MatchLifecyclePhase::Booting)
							TransitionPhaseLocked(MatchLifecyclePhase::CssInteractive);
					}
					g_baseSnapshotBootFrame.store(bootFrame, std::memory_order_release);
					const bool visitedOff3d = g_visitedOffline3dBeforeBaseSnapshot.load(std::memory_order_acquire);
					cemuLog_log(LogType::Force, "[Smash4Online] BaseSnapshot captured at bootFrame={} (scene={}, state={}, seq=0x{:08x}, mgr=0x{:08x}, css=0x{:08x}, portraitState={}, visitedOffline3d={}) - ready",
						bootFrame, GetCurrentSceneName(), StateToString(g_state.load(std::memory_order_acquire)),
						g_baseSnapshotSeqSceneThis, g_baseSnapshotSceneMgrThis, g_baseSnapshotCssSceneThis, portraitTopState, visitedOff3d ? 1 : 0);
					{
						const std::string fields =
							std::string("{\"portrait_state\":") + std::to_string(portraitTopState) +
							",\"visited_offline_3d\":" + (visitedOff3d ? "true" : "false") + "}";
						ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
							"base_snapshot_capture",
							bootFrame,
							GetCurrentSceneName(),
							ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
							StateToString(g_state.load(std::memory_order_acquire)),
							fields);
					}
				}
				else
				{
					uint32_t failures = 0u;
					bool exhausted = false;
					{
						std::lock_guard lk(g_mtx);
						exhausted = g_baseCaptureBackoff.RecordFailure(bootFrame);
						failures = g_baseCaptureBackoff.consecutiveFailures;
						if (exhausted)
							g_pendingBaseCapture = false;
					}
					cemuLog_log(LogType::Force,
						"[Smash4Online] BaseSnapshot capture failed at bootFrame={} (attempt {}/{}{})",
						bootFrame, failures, kBaseSnapshotMaxCaptureFailures,
						exhausted ? "; disarming BaseSnapshot capture due to low host memory" : "; backing off before retry");
				}
			}
			else if (bootFrame == quiesceIn.cssEnteredBootFrame + 90u)
			{
				cemuLog_log(LogType::Force, "[Smash4Online] Waiting to capture BaseSnapshot until guest CSS quiesces (onCss={} css=0x{:08x} cur=0x{:08x} exit={} ent={} ext={} mode={} pmIdle={} pmState={} layIdle={})",
					quiesceIn.onCssLive ? 1 : 0, quiesceIn.cssSceneThis, quiesceIn.curScene,
					static_cast<unsigned>(quiesceIn.curIsExiting), quiesceIn.enterCountdown,
					quiesceIn.exitCountdown, quiesceIn.transitionMode,
					quiesceIn.portraitMgrIdle ? 1 : 0, portraitTopState,
					quiesceIn.cssLayoutExitIdle ? 1 : 0);
			}
		}

		// 1a. Drive deterministic CLI `--replay` auto-boot -> BaseSnapshot -> BattleScene + status file.
		TickCliReplayLifecycle(bootFrame, GetCurrentSceneName());

		// 1b. Dispatch any cold-boot deferred matchmaking search now that BaseSnapshot is ready.
		if (Rollback::HasBaseSnapshot())
		{
			BrawlOnlineCore::SearchMode deferredMode = BrawlOnlineCore::SearchMode::Unranked;
			std::string deferredCode;
			bool deferredAllowPractice = false;
			bool flushDeferred = false;
			{
				std::lock_guard lk(g_mtx);
				if (GetMatchLifecyclePhase() == MatchLifecyclePhase::Searching &&
				    g_deferredQueue.TakeIfReady(true, deferredMode, deferredCode, deferredAllowPractice))
				{
					TransitionPhaseLocked(MatchLifecyclePhase::CssInteractive);
					flushDeferred = true;
				}
			}
			if (flushDeferred)
			{
				cemuLog_log(LogType::Force, "[Smash4Online] BaseSnapshot ready - dispatching deferred SM4M queue (mode={})",
					static_cast<int>(deferredMode));
				if (!StartMatchmakingInternal(deferredMode, deferredCode, deferredAllowPractice))
				{
					TransitionPhase(MatchLifecyclePhase::CssInteractive);
					UpdateOnlineCssMsbtOverrides();
				}
			}
		}

		// Decrement pause-quit hint toast once per frame.
		if (int pf = g_pauseQuitHintFrames.load(std::memory_order_acquire); pf > 0)
			g_pauseQuitHintFrames.store(pf - 1, std::memory_order_release);

		auto clearPracticeStateForDirectLaunch = [&](bool preserveTransport) {
			g_practiceQueueAck.awaiting.store(false, std::memory_order_release);
			g_pendingEnterPractice.store(false, std::memory_order_release);
			g_pendingExitPracticeToCss.store(false, std::memory_order_release);
			g_waitingRoomState.exitPreserveTransport.store(false, std::memory_order_release);
			g_awaitingPracticeLaunch.store(false, std::memory_order_release);
			g_awaitingEnterState3.store(false, std::memory_order_release);
			g_waitingRoomState.isRoomWaiting.store(false, std::memory_order_release);
			g_meleeIntroAbortGate.Reset();
			g_inMeleeScene.store(false, std::memory_order_release);
			g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
			g_practiceFighterActivated.store(false, std::memory_order_release);
			g_waitingRoomState.activatedFighterMask.store(0u, std::memory_order_release);
			g_restoredNameTagThisCssVisit.store(false, std::memory_order_release);
			g_restoredPortColorThisCssVisit.store(false, std::memory_order_release);
			g_cssVisitMiiRestore.Reset();
			Rollback::DisengageGameplayMatchRollback(preserveTransport);
			{
				std::lock_guard lk(g_mtx);
				g_prePracticeCssPick.Reset();
				g_onlineCssLock = false;
				ClearCssLumenWidgetCachesAndPickerLocked();
				g_lastCommittedPanel.fill({});
				g_cssCoinPosSync.ResetAll();
			}
			g_inPracticeQueue.store(false, std::memory_order_release);
		};

		auto exitPracticeToCss = [&](int32_t& ci, bool preservePreMatchTransport = false, bool allowAutoCssRebuild = true) -> bool {
			g_practiceQueueAck.awaiting.store(false, std::memory_order_release);
			g_pendingEnterPractice.store(false, std::memory_order_release);
			g_pendingExitPracticeToCss.store(false, std::memory_order_release);
			g_waitingRoomState.exitPreserveTransport.store(false, std::memory_order_release);
			g_awaitingPracticeLaunch.store(false, std::memory_order_release);
			g_awaitingEnterState3.store(false, std::memory_order_release);
			g_waitingRoomState.isRoomWaiting.store(false, std::memory_order_release);
			g_meleeIntroAbortGate.Reset();
			g_inMeleeScene.store(false, std::memory_order_release);
			g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
			g_practiceFighterActivated.store(false, std::memory_order_release);
			g_waitingRoomState.activatedFighterMask.store(0u, std::memory_order_release);
			g_restoredNameTagThisCssVisit.store(false, std::memory_order_release);
			g_restoredPortColorThisCssVisit.store(false, std::memory_order_release);
			{
				std::lock_guard lk(g_mtx);
				g_prePracticeCssPick.Reset();
			}
			if (!RestoreBaseSnapshotPreservingSaveData(ci))
			{
				g_inPracticeQueue.store(false, std::memory_order_release);
				return false;
			}
			Rollback::DisengageGameplayMatchRollback(preservePreMatchTransport);
			WriteBE32(kVaGlobalModeId, 0x01u);
			RestoreMeleeBattleModeInGuest(/*onlyIfWaitingRoomMode=*/false);
			// BaseSnapshot already completed CursorManager::Init; sync post-Init guest pad-slot
			// tables for the authoritative local slot (0 in 1v1, localSlot 0..3 in Rooms) while
			// preserving RSO-INV-5 (never pre-bind Empty kind!=2 slots).
			bool inRoomPracticeSnap = false;
			int lastRoomSlotPracticeSnap = -1;
			{
				std::lock_guard lk(g_mtx);
				inRoomPracticeSnap = g_inRoomSessionMode;
				lastRoomSlotPracticeSnap = g_lastRoomLocalSlot;
			}
			const auto rmPracticeExit = inRoomPracticeSnap ? GetEffectiveRoomSnapshot() : BrawlOnlineCore::RoomSnapshot{};
			const int practiceRestoreSlot = ResolveRoomWatchExitRestoreSlot(
				inRoomPracticeSnap, rmPracticeExit.inRoom, rmPracticeExit.localSlot, lastRoomSlotPracticeSnap);
			const bool practiceSlotSittingOrWatching =
				inRoomPracticeSnap && rmPracticeExit.inRoom &&
				practiceRestoreSlot >= 0 && practiceRestoreSlot < static_cast<int>(rmPracticeExit.slots.size()) &&
				(rmPracticeExit.slots[static_cast<size_t>(practiceRestoreSlot)].sittingOut ||
				 rmPracticeExit.slots[static_cast<size_t>(practiceRestoreSlot)].watching);
			const bool practiceSlotHuman =
				(practiceRestoreSlot >= 0 && practiceRestoreSlot < 4) &&
				!practiceSlotSittingOrWatching &&
				memory_isAddressRangeAccessible(
					kVaCssSelectionBlock + static_cast<uint32_t>(practiceRestoreSlot) * kCssSlotStride + 0x18u + 0x06u, 1u) &&
				(ReadU8(kVaCssSelectionBlock + static_cast<uint32_t>(practiceRestoreSlot) * kCssSlotStride + 0x18u + 0x06u) == 2u);
			WriteCssPadSlotsToGuest(practiceRestoreSlot, practiceSlotHuman);
			const PracticeExitCssState exitCss = ResolvePracticeExitCssState();
			uint8_t rememberedFid = 4u;
			uint8_t rememberedCid = 0u;
			bool needCssModeRebuild = false;
			const int restoreTagSlot = (practiceRestoreSlot >= 0 && practiceRestoreSlot < 4) ? practiceRestoreSlot : -1;
			{
				std::lock_guard lk(g_mtx);
				if (g_baseSnapshotSeqSceneThis >= 0x10000000u)
					g_seqSceneThis = g_baseSnapshotSeqSceneThis;
				if (g_baseSnapshotSceneMgrThis >= 0x01000000u)
					g_sceneMgrThis = g_baseSnapshotSceneMgrThis;
				g_cssSceneThis = g_baseSnapshotCssSceneThis;
				g_cssBuiltForRoom = g_baseSnapshotCssBuiltForRoom;
				needCssModeRebuild = allowAutoCssRebuild && ShouldRebuildCssAfterPracticeBaseRestore(
					g_inRoomSessionMode, g_baseSnapshotCssBuiltForRoom);
				rememberedFid = (g_rememberedFighterId != 0xFFu && !IsRandomFighterId(g_rememberedFighterId)) ? g_rememberedFighterId : 4u;
				rememberedCid = g_rememberedCostumeId;
				// Leave BaseSnapshot's native CSS state intact (P1 coin held in hand, unselected)
				// so the native Cursor/Hand object never desynchronizes from LocalCssBlock[0] (#189).
				g_onlineCssSession = true;
				g_onCssLive = !needCssModeRebuild;
				g_cssExitingToMenu = false;
				g_cssEntryLifecycle.OnCssPush(Rollback::GetBootSwapCount());
				if (!needCssModeRebuild)
					g_cssEntryLifecycle.OnCssUpdateLive(1u);
				g_onlineCssLock = false;
				g_roomLocalReady = false;
				g_localCoinPlaced = exitCss.localCoinPlaced;
				g_localLiveFighterId = exitCss.localLiveFighterId;
				g_localLiveCostumeId = exitCss.localLiveCostumeId;
				g_cssUpdateFrame = 0u;
				g_cssMsbtRefreshPending = true;
				g_currentScene = "CharacterSelectNormalScene";
				g_pendingLocalCommit = exitCss.pendingLocalCommit;
				g_cssCoinEntrySnapPending = true;
				ClearCssLumenWidgetCachesAndPickerLocked();
				g_cssLastPanelClosedMask = 0xFFu;
				g_cssLastPanelOccMask = 0xFFu;
				g_cssLastPanelHidePromptMask = 0xFFu;
				g_cssLastPanelWinVisMask = 0xFFu;
				g_lastCommittedPanel.fill({});
				g_cssCoinPosSync.ResetAll();
				g_localOnlinePadState.InvalidateAppliedCssCursorEpoch();
				if (needCssModeRebuild || g_inRoomSessionMode)
				{
					g_lastRoomLocalSlot = -1;
					g_roomSlotTransitionFrame = 0;
				}
				if (needCssModeRebuild)
				{
					g_cssAutoJoinedThisEntry = false;
					g_panelP1McForced = false;
					g_cssBoundLumenTexts.clear();
					g_cssReadyBannerShown = false;
				}
			}
			// Reset visit restore latches and pre-seed remembered nametag BEFORE clearing
			// g_inPracticeQueue so OnFrameBoundary never observes BaseSnapshot's 120 ("No Name")
			// and wipes remembered nametag/KeyConfig.
			g_restoredNameTagThisCssVisit.store(false, std::memory_order_release);
			g_restoredPortColorThisCssVisit.store(false, std::memory_order_release);
			g_cssVisitMiiRestore.Reset();
			if (!needCssModeRebuild && restoreTagSlot >= 0)
				(void)RestoreRememberedNameTagToCssSlot(restoreTagSlot);
			g_inPracticeQueue.store(false, std::memory_order_release);
			g_practiceCancelHoldFrames.store(0, std::memory_order_release);
			BumpFilterSnapEpoch();
			UpdateOnlineCssMsbtOverrides();
			if (needCssModeRebuild)
				ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
			cemuLog_log(LogType::Force, "[Smash4Online] Exited PracticeScene waiting room -> restored native CSS coin-in-hand (remembered fid={}, cid={}, preserveTransport={}, rebuildCss={})",
				static_cast<unsigned>(rememberedFid), static_cast<unsigned>(rememberedCid),
				preservePreMatchTransport ? 1 : 0, needCssModeRebuild ? 1 : 0);
			return true;
		};

		if (g_pendingExitPracticeToCss.exchange(false, std::memory_order_acq_rel))
		{
			const bool preserveTr = g_waitingRoomState.exitPreserveTransport.exchange(false, std::memory_order_acq_rel);
			if (g_inPracticeQueue.load(std::memory_order_acquire) || !g_onCssLive)
				exitPracticeToCss(coreIndex, preserveTr);
		}

		// Remember local CSS pick & live NameTag KeyConfig while idling, searching on CSS, or in Ranked char-pick
		State curState = g_state.load(std::memory_order_relaxed);
		const bool inPractice = g_inPracticeQueue.load(std::memory_order_acquire);
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			ForGloryOnline::Extensions::SetOfflineDelayGuestFrame(bootFrame);

			bool onlineSessFlag = false;
			bool inRoomFlag = false;
			std::string curSceneName;
			{
				std::lock_guard lk(g_mtx);
				onlineSessFlag = g_onlineCssSession;
				inRoomFlag = g_inRoomSessionMode;
				curSceneName = g_currentScene;
			}
			const bool suppressOfflineDelay =
				(curState != State::LocalCssIdle && curState != State::Booting) ||
				onlineSessFlag ||
				inRoomFlag ||
				inPractice ||
				g_inOnlineStageStrike.load(std::memory_order_acquire) ||
				Rollback::IsSessionRunning() ||
				Rollback::IsReplayPlaybackActive();
			ForGloryOnline::Extensions::SetOfflineDelayOnlineSuppressed(suppressOfflineDelay);

			const bool inActiveOfflineMatch =
				!suppressOfflineDelay &&
				(g_inMeleeScene.load(std::memory_order_acquire) ||
				 ForGloryOnline::IsOfflineMatchGameplayScene(curSceneName));
			ForGloryOnline::Extensions::SetOfflineDelayMatchActive(inActiveOfflineMatch);

			static int s_lastNotifiedOnlineDelay = -1;
			if (curState == State::InMatchRollback && Rollback::IsSessionRunning())
			{
				const auto netHud = Rollback::GetNetHudMetrics();
				bool hasTransportDelay = false;
				int transportDelay = -1;
				if (ForGloryOnline::CoreBackend::IsActive())
				{
					if (auto* tr = ForGloryOnline::CoreBackend::GetTransportAdapter(); tr && tr->IsConnected())
					{
						hasTransportDelay = true;
						transportDelay = tr->InputDelay();
					}
				}
				if (netHud.connected || hasTransportDelay)
				{
					const int liveDelay = ResolveLiveOnlineSessionInputDelay(
						true,
						netHud.connected,
						netHud.inputDelay,
						hasTransportDelay,
						transportDelay,
						Rollback::GetEffectiveInputDelay());
					if (liveDelay != s_lastNotifiedOnlineDelay)
					{
						s_lastNotifiedOnlineDelay = liveDelay;
						ForGloryOnline::Extensions::NotifyLastOnlineInputDelay(liveDelay);
					}
				}
			}
			else
			{
				s_lastNotifiedOnlineDelay = -1;
			}
		}
#endif
		if (!inPractice && IsInteractiveCssNameTagState(curState))
		{
			const bool awaitingPracticeNow = g_awaitingPracticeLaunch.load(std::memory_order_acquire);
			const bool pendingExitPracticeNow = g_pendingExitPracticeToCss.load(std::memory_order_acquire);
			bool onCssLiveNow = false;
			bool prePracticeActiveNow = false;
			{
				std::lock_guard lk(g_mtx);
				onCssLiveNow = g_onCssLive;
				prePracticeActiveNow = g_prePracticeCssPick.active;
			}
			if (!prePracticeActiveNow &&
			    CanPollLiveCssPickForRememberedState(
			        onCssLiveNow, curState, inPractice, awaitingPracticeNow, pendingExitPracticeNow))
			{
				uint8_t fid = 0xFF, cid = 0;
				if (ReadLocalCssPick(fid, cid))
				{
					std::lock_guard lk(g_mtx);
					if (g_onCssLive && !g_prePracticeCssPick.active &&
					    !g_inPracticeQueue.load(std::memory_order_acquire) &&
					    !g_awaitingPracticeLaunch.load(std::memory_order_acquire) &&
					    !g_pendingExitPracticeToCss.load(std::memory_order_acquire))
					{
						g_hasRememberedPick = true;
						g_rememberedFighterId = fid;
						g_rememberedCostumeId = cid;
					}
				}
			}
			bool canPollTag = false;
			bool inRoomNow = false;
			{
				std::lock_guard lk(g_mtx);
				canPollTag = CanPollLiveCssNameTagLocked();
				inRoomNow = g_inRoomSessionMode;
			}
			if (canPollTag)
			{
				int localCssSlot = 0;
				if (inRoomNow)
				{
					const auto rmNow = GetEffectiveRoomSnapshot();
					if (rmNow.localSlot >= 0 && rmNow.localSlot < 4)
						localCssSlot = rmNow.localSlot;
				}
				uint8_t liveIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
				std::array<uint8_t, 60> liveKc{};
				std::string liveTag;
				if (ReadLocalCssKeyConfigForSlot(localCssSlot, liveIdx, liveKc, liveTag))
				{
					std::lock_guard lk(g_mtx);
					if (CanPollLiveCssNameTagLocked())
					{
						if (liveIdx < ForGloryOnline::Hygiene::kNoNameTagIdx)
						{
							g_rememberedNameTagIdx = liveIdx;
							g_hasRememberedKeyConfig = true;
							g_rememberedKeyConfig = liveKc;
							g_rememberedNameTag = liveTag;
						}
						else if (!g_hasCssSetNameTagIdxHook.load(std::memory_order_acquire))
						{
							g_rememberedNameTagIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
							g_hasRememberedKeyConfig = false;
							g_rememberedKeyConfig.fill(0);
							g_rememberedNameTag.clear();
						}
					}
				}
			}
		}

		// Pump active S4PG high-ping popup and S4CP Ranked / Paired Rematch sockets.
		PumpS4pgSocket();
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode() && !g_inMeleeScene.load(std::memory_order_acquire))
		{
			std::string pendingIpcPopup;
			if (ForGloryOnline::CoreBackend::ConsumePendingIpcPopupNotice(pendingIpcPopup))
			{
				g_pendingCssSfx.store(3u, std::memory_order_release);
				QueueNativePopup(0u, pendingIpcPopup, 0u, NativePopupPurpose::OnlineMenuNotice);
			}
		}
#endif
		// Commit Ranked Game 1 Blind Pick rated boundary (beforeStageSelect=false) and reveal
		// the opponent's name ONLY after CSS has actually ticked >= 5 live frames and completed
		// a live swap boundary since StartRankedCharPick() armed.
		{
			bool commitRankedBoundaryNow = false;
			uint32_t commitCssFrame = 0u;
			uint64_t commitBootSwap = Rollback::GetBootSwapCount();
			{
				std::lock_guard lk(g_mtx);
				if (ShouldCommitRankedCharPickRatedBoundary(
				        g_charPickActive,
				        g_charPickHandover.mode == BrawlOnlineCore::SearchMode::Ranked,
				        g_rankedCharPickRatedCommitted,
				        g_onCssLive,
				        g_cssUpdateFrame,
				        g_rankedCharPickArmCssFrame,
				        commitBootSwap,
				        g_rankedCharPickArmBootSwap))
				{
					g_rankedCharPickRatedCommitted = true;
					g_cssMsbtRefreshPending = true;
					commitCssFrame = g_cssUpdateFrame;
					commitRankedBoundaryNow = true;
				}
			}
			if (commitRankedBoundaryNow)
			{
				g_rankedCharPickPreCommitMask.store(false, std::memory_order_release);
				if (BrawlOnlineCore::IsAvailable() && g_coreInited)
					BrawlOnlineCore::RankedOnStageSelect();
				UpdateOnlineCssMsbtOverrides();
				cemuLog_log(LogType::Force,
					"[Smash4S4CP] Ranked Blind Pick live on CSS (cssFrame={}, swaps={}) -> RankedOnStageSelect() committed and peer name unmasked",
					commitCssFrame, static_cast<unsigned long long>(commitBootSwap));
			}
		}
		{
			bool pumpS4cp = (curState == State::RankedCharPick);
			if (!pumpS4cp)
			{
				std::lock_guard lk(g_mtx);
				pumpS4cp = (g_pairedRematchState == PairedRematchState::ActiveOnCss) || g_charPickActive;
			}
			if (pumpS4cp)
			{
				PumpS4cpSocket();
				curState = g_state.load(std::memory_order_acquire);
			}
		}

		// Reload account tag selection BEFORE boot RAM seeding so async login resolves
		// cloud tags + default tag on the exact same frame (never leaving Ranked Game 1 on default controls).
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto accNow = BrawlOnlineCore::GetAccountInfo();
			if (accNow.loggedIn && !accNow.uid.empty())
				EnsurePersistedPickLoaded(accNow.uid);
		}
		FlushPendingSavedPick();
		FlushPendingSavedTag();
		TrySeedBootInitialNameTagFromPersistence();

		// Milestone 3: Sync Rooms scene/screen + local CSS lock + QuickChat + StageSelectScene striking
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			BrawlOnlineCore::GameAliveBeat();
			const std::string curScene = GetCurrentSceneName();
			if (curScene != g_lastReportedRoomScene)
			{
				g_lastReportedRoomScene = curScene;
				BrawlOnlineCore::RoomSetScene(curScene);
			}
			bool onCssLiveFlag = false;
			bool cssExitingFlag = false;
			bool onlineCssAtRoomCheck = false;
			{
				std::lock_guard lk(g_mtx);
				onCssLiveFlag = g_onCssLive;
				cssExitingFlag = g_cssExitingToMenu;
				onlineCssAtRoomCheck = g_onlineCssSession;
			}
			const bool onCss = !inPractice &&
			                   !cssExitingFlag &&
			                   (curState == State::LocalCssIdle || curState == State::Searching || curState == State::RankedCharPick) &&
			                   (curScene == "CharacterSelectNormalScene" || onCssLiveFlag);
			const auto room = BrawlOnlineCore::GetRoomSnapshot();
			// Guard against ghost 4-panel Room CSS when SM4M rejects Create/Join (e.g. room_not_found / auth_required):
			// never leave the player editing a non-existent room and never force-replace mid-transition (#586).
			{
				bool ghostRoomRejected = false;
				std::string rejectMsg;
				if (!g_mockRoomActive && room.error && !room.inRoom && !room.joining)
				{
					std::lock_guard lk(g_mtx);
					if (g_inRoomSessionMode)
					{
						ghostRoomRejected = true;
						g_inRoomSessionMode = false;
						g_roomLocalReady = false;
						g_onlineCssLock = false;
						g_roomBarFocused = false;
						const bool isAuthErr =
							room.statusText.find("auth") != std::string::npos ||
							room.statusText.find("Auth") != std::string::npos ||
							room.statusText.find("sign in") != std::string::npos ||
							room.statusText.find("Sign in") != std::string::npos;
						rejectMsg = isAuthErr
							? "Sign in via the 4Glory launcher to play online."
							: (room.statusText.empty() ? "Could not join room." : room.statusText);
						SetTransientCssErrorLocked(rejectMsg, 6);
						BumpFilterSnapEpoch();
					}
				}
				if (ghostRoomRejected)
				{
					const GhostRoomRejectAction rejectAction = ResolveGhostRoomRejectAction(
						curScene,
						onCss,
						onlineCssAtRoomCheck,
						g_pendingReplaceSceneNameVa.load(std::memory_order_acquire),
						g_pendingMenuSeqToCss.load(std::memory_order_acquire));
					cemuLog_log(LogType::Force,
						"[Smash4OnlineUI] Room rejected by server ('{}') - aborting ghost Room CSS cleanly (scene='{}', action={})",
						rejectMsg, curScene, static_cast<int>(rejectAction));
					ClearBootJoinCurtain();
					g_sceneReplaceFadeState.roomRejectFadeClear.store(true, std::memory_order_release);
					const MatchLifecyclePhase curPhase = GetMatchLifecyclePhase();
					if (curPhase == MatchLifecyclePhase::Searching || curPhase == MatchLifecyclePhase::CharPick)
					{
						TransitionPhase(
							Rollback::HasBaseSnapshot() ? MatchLifecyclePhase::CssInteractive : MatchLifecyclePhase::Booting);
					}
					if (!MaybePromptMaintenanceIfBlocked(false) && !MaybePromptUpdateRequiredIfBlocked(false))
						QueueNativePopup(0u, rejectMsg, 0u, NativePopupPurpose::OnlineMenuNotice);
					if (rejectAction == GhostRoomRejectAction::CancelPendingCssEntry)
					{
						uint32_t expectedCssVa = kVaMeleeLocalSeqSceneName;
						(void)g_pendingReplaceSceneNameVa.compare_exchange_strong(
							expectedCssVa, 0u, std::memory_order_acq_rel);
						g_pendingMenuSeqToCss.store(false, std::memory_order_release);
						{
							std::lock_guard lk(g_mtx);
							g_onlineCssSession = false;
							g_cssEntryLifecycle.Reset();
						}
					}
					else if (rejectAction == GhostRoomRejectAction::ExitToOnlineMenu)
					{
						g_returnToOnlineMenuOnExit.store(true, std::memory_order_release);
						g_pendingReplaceSceneNameVa.store(kVaMenuSequenceSceneName, std::memory_order_release);
					}
				}
			}
			// Guard against SM4M QueueAck rejection, watchdog timeout (including empty errorMessage),
			// or unexpected backend Idle while Smash4Session is stuck in State::Searching (e.g. post-desync).
			if (curState == State::Searching)
			{
				const auto sst = BrawlOnlineCore::GetSearchStatus();
				bool deferredPendingNow = false;
				bool inRoomNow = false;
				BrawlOnlineCore::SearchMode activeModeNow = BrawlOnlineCore::SearchMode::Unranked;
				uint64_t searchElapsedMs = 0ull;
				{
					std::lock_guard lk(g_mtx);
					deferredPendingNow = g_deferredQueue.IsPending();
					inRoomNow = g_inRoomSessionMode;
					activeModeNow = g_activeSearchMode;
					if (g_searchStartedAt.time_since_epoch().count() > 0)
					{
						searchElapsedMs = static_cast<uint64_t>(
							std::chrono::duration_cast<std::chrono::milliseconds>(
								std::chrono::steady_clock::now() - g_searchStartedAt).count());
					}
				}
				const bool pendingRoomIpcNow =
					(room.launcherJoinSeq != g_lastLauncherJoinSeq ||
					 room.launcherCreateSeq != g_lastLauncherCreateSeq) &&
					(g_launcherSeqInitialized || IsForGloryMode());
				const bool roomActiveOrPending = room.inRoom || room.joining || pendingRoomIpcNow;
				const ActiveSearchHealthAction searchHealth = EvaluateActiveSearchHealth(
					curState,
					deferredPendingNow,
					sst.state,
					searchElapsedMs,
					inRoomNow,
					activeModeNow,
					roomActiveOrPending);
				if (searchHealth != ActiveSearchHealthAction::KeepSearching)
				{
					const bool isAuthErr =
						sst.errorMessage.find("auth") != std::string::npos ||
						sst.errorMessage.find("Auth") != std::string::npos ||
						sst.errorMessage.find("sign in") != std::string::npos ||
						sst.errorMessage.find("Sign in") != std::string::npos;
					const std::string msg = isAuthErr
						? "Sign in via the 4Glory launcher to play online."
						: (!sst.errorMessage.empty()
							? sst.errorMessage
							: (searchHealth == ActiveSearchHealthAction::AbortUnexpectedIdle
								? "Search stopped unexpectedly - press START to search again"
								: "Could not reach matchmaking server - try again"));
					cemuLog_log(LogType::Force,
						"[Smash4Online] Active search health abort (action={}, coreState={}, elapsedMs={}, msg='{}')",
						static_cast<int>(searchHealth), static_cast<int>(sst.state),
						static_cast<unsigned long long>(searchElapsedMs), msg);
					if (inPractice)
						exitPracticeToCss(coreIndex, /*preserveTransport=*/false);
					CancelMatchmaking();
					{
						std::lock_guard lk(g_mtx);
						g_directPeerConnected = false;
						g_directOpponentName.clear();
						g_onlineCssLock = false;
						g_deferredQueue.Clear();
						g_searchStartedAt = {};
						SetTransientCssErrorLocked(msg, 6);
					}
					UpdateOnlineCssMsbtOverrides();
					if (!MaybePromptMaintenanceIfBlocked(false) && !MaybePromptUpdateRequiredIfBlocked(false) && isAuthErr)
						QueueNativePopup(0u, msg, 0u, NativePopupPurpose::OnlineMenuNotice);
				}
				else if (!inRoomNow && !roomActiveOrPending && IsMatchmakingSearchMode(activeModeNow) &&
				         ShouldStagePracticeWaitingRoom(
				             g_practiceQueueAck.awaiting.load(std::memory_order_acquire),
				             sst.state,
				             sst.ticketCount))
				{
					if (g_practiceQueueAck.awaiting.exchange(false, std::memory_order_acq_rel))
						g_pendingEnterPractice.store(true, std::memory_order_release);
				}
			}
			// Instant exit from Public Room solo Waiting Room when any peer joins (occupied >= 2),
			// visibility changes away from Public, room starts/closes, or a match handover arrives.
			if (g_waitingRoomState.isRoomWaiting.load(std::memory_order_acquire))
			{
				const auto effRoom = GetEffectiveRoomSnapshot();
				uint8_t occCnt = 0u;
				for (const auto& sl : effRoom.slots)
				{
					if (sl.occupied)
						++occCnt;
				}
				bool hasHoOrLaunch = false;
				{
					std::lock_guard lk(g_mtx);
					hasHoOrLaunch = g_hasPendingNetHandover || g_hasActiveHandover || g_pendingLaunch;
				}
				if (ShouldExitPublicRoomWaitingRoom(
				        true,
				        effRoom.inRoom,
				        effRoom.visibility == BrawlOnlineCore::RoomVisibility::Public,
				        effRoom.roomStatus,
				        occCnt,
				        hasHoOrLaunch,
				        false))
				{
					const bool inPrac = g_inPracticeQueue.load(std::memory_order_acquire);
					const bool awaitPrac = g_awaitingPracticeLaunch.load(std::memory_order_acquire);
					if (NeedsPracticeExitToCss(inPrac, awaitPrac))
					{
						cemuLog_log(LogType::Force,
							"[Smash4Online] Peer joined or room changed while in Public Room Waiting Room (occ={}, inRoom={}, status={}) -> returning to Room CSS (preserveTransport=1)",
							static_cast<unsigned>(occCnt), effRoom.inRoom ? 1 : 0, static_cast<unsigned>(effRoom.roomStatus));
						exitPracticeToCss(coreIndex, /*preserveTransport=*/true);
					}
					else
					{
						g_pendingEnterPractice.store(false, std::memory_order_release);
						g_waitingRoomState.isRoomWaiting.store(false, std::memory_order_release);
						{
							std::lock_guard lk(g_mtx);
							g_onlineCssLock = false;
						}
						BumpFilterSnapEpoch();
						UpdateOnlineCssMsbtOverrides();
						cemuLog_log(LogType::Force,
							"[Smash4Online] Aborted pending Public Room Waiting Room staging (occ={}, inRoom={}, status={})",
							static_cast<unsigned>(occCnt), effRoom.inRoom ? 1 : 0, static_cast<unsigned>(effRoom.roomStatus));
					}
				}
			}
			uint32_t cssFrameForRulesSync = 0u;
			{
				std::lock_guard lk(g_mtx);
				cssFrameForRulesSync = g_cssUpdateFrame;
			}
			SyncGuestRulesFromRoomSnapshot(room, onCss && cssFrameForRulesSync >= 2u);
			if (room.inRoom && !g_mockRoomActive && onCss)
				RefreshAvailableRulesets();
			const bool inRoomOrJoining = (room.inRoom || room.joining || g_inRoomSessionMode);
			// Screen enum matches Online::Rooms::Screen (1=Menus, 2=OnlineCss, 3=Room, 4=OnlineBusy, 5=Match).
			const bool inNativeRules = g_inNativeRuleFlow.load(std::memory_order_acquire);
			uint8_t screenCode = 1u;
			if (curState == State::InMatchRollback || curState == State::LaunchingMatch)
				screenCode = 5u;
			else if ((onCss || inNativeRules || g_inPracticeQueue.load(std::memory_order_acquire)) && inRoomOrJoining)
				screenCode = 3u;
			else if (curState == State::Searching)
				screenCode = 4u;
			else if (onCss)
				screenCode = 2u;
			if (screenCode != g_lastReportedRoomScreen)
			{
				g_lastReportedRoomScreen = screenCode;
				BrawlOnlineCore::RoomSetScreen(screenCode);
			}

			const uint64_t bootFrameNow = Rollback::GetBootSwapCount();
			const bool hasPendingReplace =
				(g_pendingReplaceSceneNameVa.load(std::memory_order_acquire) != 0u);
			const bool pendingMenuSeqToCss =
				g_pendingMenuSeqToCss.load(std::memory_order_acquire);
			const bool pendingMenuViewExit =
				g_pendingMenuViewExit.load(std::memory_order_acquire);
			bool shouldRunCssExit = false;
			bool suppressedCssExit = false;
			OnlineCssEntryLifecycle lcSnap{};
			{
				std::lock_guard lk(g_mtx);
				lcSnap = g_cssEntryLifecycle;
				if (onCss && (g_cssEntryLifecycle.armedEntryGen == 0u ||
				              g_cssEntryLifecycle.liveCssGen >= g_cssEntryLifecycle.armedEntryGen))
				{
					g_wasOnCss = true;
				}
				const bool onMenuButton = (curScene == "MenuButtonSequenceScene");
				shouldRunCssExit = ShouldRunOnlineCssExitOnMenuReturn(
					g_wasOnCss,
					onMenuButton,
					g_onCssLive,
					g_hasCssBaseFinalize,
					g_cssEntryLifecycle,
					bootFrameNow,
					hasPendingReplace,
					pendingMenuSeqToCss,
					pendingMenuViewExit);
				if (shouldRunCssExit)
				{
					g_wasOnCss = false;
					g_cssEntryLifecycle.OnMenuExitCompleted();
				}
				else if (g_wasOnCss && onMenuButton && !hasPendingReplace &&
				         !pendingMenuSeqToCss && !pendingMenuViewExit)
				{
					suppressedCssExit = true;
				}
			}
			if (suppressedCssExit)
			{
				cemuLog_log(LogType::Force,
					"[Smash4OnlineUI] Suppressed stale Online CSS exit on MenuButtonSequenceScene (gen={}/live={}/fin={} inFlight={} onCssLive={})",
					lcSnap.armedEntryGen, lcSnap.liveCssGen, lcSnap.finalizedCssGen,
					lcSnap.menuSeqTransitionInFlight ? 1 : 0, onCssLiveFlag ? 1 : 0);
			}
			// Keep authoritative IsOnlineMode() in sync with MenuButtonSequenceScene views
			// (MenuViewWifiScene / MenuViewWifiOtherScene / With Friends modal = online;
			// backing out to offline Main Menu / Smash submenu = offline).
			if (curScene == "MenuButtonSequenceScene" && !shouldRunCssExit)
			{
				const int32_t mViewId = g_activeMenuViewId.load(std::memory_order_acquire);
				const uint32_t mViewVtbl = g_activeMenuViewVtbl.load(std::memory_order_acquire);
				const bool onWifiMenu = (mViewId == 2) || (mViewVtbl == 0x1010F20Cu) || (mViewVtbl == 0x1010F05Cu);
				bool hasModalOrOnline = false;
				{
					std::lock_guard lk(g_mtx);
					hasModalOrOnline = g_onlineCssSession || g_inRoomSessionMode || (g_codePrompt != CodePromptKind::None);
				}
				const bool wantOnlineMenu = onWifiMenu || hasModalOrOnline ||
				                            hasPendingReplace || pendingMenuSeqToCss || pendingMenuViewExit;
				ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(wantOnlineMenu);
			}
			// Leaving Online CSS back to menus automatically cancels search, unlocks CSS, and leaves active room.
			if (shouldRunCssExit)
			{
				ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
					"quit_reason",
					bootFrameNow,
					curScene,
					ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
					StateToString(curState),
					"{\"reason\":\"menu_return\"}");
				{
					bool wasPaired = false;
					bool hadLegacyPaired = false;
					{
						std::lock_guard lk(g_mtx);
						wasPaired = (g_pairedRematchState == PairedRematchState::ActiveOnCss);
						hadLegacyPaired = g_pairedCssPeerActive;
					}
					if (wasPaired)
					{
						DisconnectPairedRematch(true, "");
					}
					else if (hadLegacyPaired)
					{
						Rollback::DisengageGameplayMatchRollback(/*preserveTransport=*/false);
						if (BrawlOnlineCore::IsAvailable() && g_coreInited)
							BrawlOnlineCore::NotifyMatchSessionEnded();
					}
				}
				ClearOnlineCssMsbtOverrides();
				RestoreOfflineRulesIfSaved();
				ClearBootJoinCurtain();
				CloseS4pgSocket();
				CloseS4cpSocket();
				g_cssDisconnectHoldFrames.store(0, std::memory_order_release);
				for (auto& s : g_srcInput)
					s.holdZ.Reset(false);
				bool reenterAfterInPlaceHandoff = false;
				bool wasRankedCss = false;
				BrawlOnlineCore::SearchMode reenterMode = BrawlOnlineCore::SearchMode::Unranked;
				std::string reenterCode;
				uint8_t reenterMaxP = 2u;
				bool reenterTeams = false;
				uint8_t reenterTeamId = 0xFFu;
				{
					std::lock_guard lk(g_mtx);
					wasRankedCss = (!g_inRoomSessionMode && g_activeSearchMode == BrawlOnlineCore::SearchMode::Ranked);
					g_cssExitingToMenu = false;
					if (g_inPlaceLauncherHandoff.ConsumeReenterOnMenuReturn(Rollback::GetBootSwapCount()))
					{
						reenterAfterInPlaceHandoff = true;
						reenterMode = g_inPlaceLauncherHandoff.mode;
						reenterCode = g_inPlaceLauncherHandoff.code;
						reenterMaxP = g_inPlaceLauncherHandoff.maxPlayers;
						reenterTeams = g_inPlaceLauncherHandoff.teams;
						reenterTeamId = g_inPlaceLauncherHandoff.teamId;
					}
					g_onlineCssSession = false;
					g_sceneReplaceFadeState.suppressCssEntryAnnouncer.store(false, std::memory_order_release);
					g_deferredQueue.Clear();
					g_onCssLive = false;
					g_cssAutoJoinedThisEntry = false;
					g_cssUpdateFrame = 0;
					ClearCssLumenWidgetCachesAndPickerLocked();
					g_setWins = {};
					g_cssLastPanelClosedMask = 0xFFu;
					g_lastRoomLocalSlot = -1;
					g_roomSlotTransitionFrame = 0;
					g_panelP1McForced = false;
					ResetRoomRulesOverridesLocked();
					g_directKickHoldSlot = -1;
					g_directKickHoldFrames = 0;
					g_onlineCssLock = false;
					g_roomBarFocused = false;
					g_roomLocalReady = false;
					g_inRoomSessionMode = false;
					g_inTwosPartyMode = false;
					g_directPeerConnected = false;
					g_directOpponentName.clear();
					g_pairedCssPeerActive = false;
					g_pairedCssOpponentName.clear();
					g_pairedCssLocalReady = false;
					g_pairedCssRemoteReady = false;
					g_activeConnectCode.clear();
					g_directRandomStagePoolKey.clear();
					g_rankedOpponentName.clear();
					g_charPickActive = false;
					g_rankedCharPickRatedCommitted = false;
					g_rankedCharPickPreCommitMask.store(false, std::memory_order_release);
					g_charPickMyLocked = false;
					g_charPickPeerLocked = false;
					g_charPickPeerHasKeyConfig = false;
					g_charPickPeerKeyConfig.fill(0);
					g_charPickPeerNametag.clear();
					g_pingCheckActive = false;
					g_mockRoomActive = false;
					if (g_codePrompt == CodePromptKind::RoomRulesModal ||
					    g_codePrompt == CodePromptKind::RankedPingPopup ||
					    (g_codePrompt == CodePromptKind::DirectConnectCode && g_keypadOpenedFromCss))
					{
						ArmModalCloseDrainIfPromptOpenLocked();
						g_codePrompt = CodePromptKind::None;
						g_codePromptError.clear();
					}
				}
				if (curState == State::Searching)
					CancelMatchmaking();
				if (wasRankedCss && !reenterAfterInPlaceHandoff &&
				    BrawlOnlineCore::IsAvailable() && g_coreInited)
				{
					BrawlOnlineCore::RankedOnCleanup();
				}
				if (room.inRoom || room.joining)
				{
					cemuLog_log(LogType::Force, "[Smash4Online] Returned to menus - leaving active {} room", BrandName());
					RoomLeaveInternal(/*restoreCssIfInPractice=*/false);
				}
				else
				{
					ClearPostSetRankedChatAndLeave(/*leaveServerGroup=*/true);
				}
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode())
					ForGloryOnline::Extensions::SetModRulesetSuspendedForOnlineRoom(false);
#endif
				if (!reenterAfterInPlaceHandoff)
				{
					const int32_t mViewId = g_activeMenuViewId.load(std::memory_order_acquire);
					const uint32_t mViewVtbl = g_activeMenuViewVtbl.load(std::memory_order_acquire);
					const bool stillOnWifiMenu = (mViewId == 2) || (mViewVtbl == 0x1010F20Cu) || (mViewVtbl == 0x1010F05Cu);
					ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(stillOnWifiMenu);
				}
				if (reenterAfterInPlaceHandoff)
				{
					ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(true);
					EnsureBrawlOnlineCoreInit();
					if (reenterMode == BrawlOnlineCore::SearchMode::Direct)
						BrawlOnlineCore::SetDirectSearchOptions(reenterMaxP, reenterTeams, reenterTeamId);
					{
						std::lock_guard lk(g_mtx);
						g_deferredQueue.Clear();
						g_onlineCssSession = true;
						g_onlineCssLock = false;
						g_roomBarFocused = false;
						g_roomLocalReady = false;
						g_inRoomSessionMode = false;
						g_inTwosPartyMode = false;
						g_activeSearchMode = reenterMode;
						g_activeConnectCode = (reenterMode == BrawlOnlineCore::SearchMode::Direct) ? reenterCode : std::string{};
						ArmModalCloseDrainIfPromptOpenLocked();
						g_codePrompt = CodePromptKind::None;
						g_codePromptError.clear();
						g_cssBoundLumenTexts.clear();
						g_cssReadyBannerShown = false;
						g_cssMsbtRefreshPending = true;
						g_cssLastSearchSecRendered = UINT32_MAX;
						g_cssLastCharPickSecRendered = -1;
						g_onCssLive = false;
						g_cssAutoJoinedThisEntry = false;
						g_cssUpdateFrame = 0;
						g_cssSceneThis = 0u;
						g_lastCommittedPanel.fill({});
					}
					BumpFilterSnapEpoch();
					UpdateOnlineCssMsbtOverrides();
					SaveOfflineRulesIfNeeded();
					WriteBE32(kVaGlobalModeId, 0x01u);
					const char* lbl = "Entering Online CSS...";
					if (reenterMode == BrawlOnlineCore::SearchMode::Unranked) lbl = "Entering Unranked CSS...";
					else if (reenterMode == BrawlOnlineCore::SearchMode::Ranked) lbl = "Entering Ranked CSS...";
					else if (reenterMode == BrawlOnlineCore::SearchMode::Twos) lbl = "Entering 2v2 CSS...";
					else if (reenterMode == BrawlOnlineCore::SearchMode::Direct) lbl = "Entering Direct CSS...";
					ArmBootJoinCurtain(lbl);
					ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
					cemuLog_log(LogType::Force, "[Smash4OnlineUI] Re-arming launcher queue handoff (mode={}) after mid-exit CSS teardown -> re-entering Online CSS",
						static_cast<int>(reenterMode));
				}
			}

			// Wait until MenuButtonSequenceScene, a settled Online CSS (cssUpdateFrame >= 25),
			// or a settled offline CSS / Stage Select / Options / Rules scene is live before
			// consuming launcher room/queue requests - never replace transition or gameplay scenes (#346).
			uint32_t liveCssFrames = 0u;
			bool cssSceneObjValidNow = false;
			bool cssEntryTransitionGuarded = false;
			bool onlineCssSessionFlag = false;
			bool hasSceneMgrNow = false;
			bool pendingMenuSeqToCssNow = false;
			bool pendingMenuViewExitNow = false;
			const bool inMeleeSceneNow = g_inMeleeScene.load(std::memory_order_acquire);
			const bool inOnlineStageStrikeNow = g_inOnlineStageStrike.load(std::memory_order_acquire);
			{
				std::lock_guard lk(g_mtx);
				liveCssFrames = g_cssUpdateFrame;
				cssSceneObjValidNow = (g_cssSceneThis >= 0x10000000u);
				cssExitingFlag = g_cssExitingToMenu;
				onCssLiveFlag = g_onCssLive;
				onlineCssSessionFlag = g_onlineCssSession;
				hasSceneMgrNow = (g_sceneMgrThis >= 0x01000000u);
				pendingMenuSeqToCssNow = g_pendingMenuSeqToCss.load(std::memory_order_acquire);
				pendingMenuViewExitNow = g_pendingMenuViewExit.load(std::memory_order_acquire);
				cssEntryTransitionGuarded = IsOnlineCssEntryTransitionGuarded(
					g_cssEntryLifecycle,
					Rollback::GetBootSwapCount(),
					g_pendingReplaceSceneNameVa.load(std::memory_order_acquire) != 0u,
					pendingMenuSeqToCssNow,
					pendingMenuViewExitNow);
			}
			const bool sssSceneLiveNow =
				(g_sssLifecycle.load(std::memory_order_acquire) == SssSceneLifecycle::Live);
			const bool fgReadyForLauncherTransition =
				!cssEntryTransitionGuarded &&
				IsSceneReadyForLauncherTransition(
					curScene,
					hasSceneMgrNow,
					IsForGloryMode(),
					onlineCssSessionFlag,
					onCssLiveFlag,
					cssExitingFlag,
					liveCssFrames,
					cssSceneObjValidNow,
					cssEntryTransitionGuarded,
					pendingMenuSeqToCssNow,
					pendingMenuViewExitNow,
					inMeleeSceneNow,
					inPractice,
					inOnlineStageStrikeNow,
					inNativeRules,
					sssSceneLiveNow);
			if (!g_launcherSeqInitialized)
			{
				g_launcherSeqInitialized = true;
				if (IsForGloryMode())
				{
					// Do not swallow pre-seeded cold-boot join-room.json requests (seq > 0).
					g_lastLauncherJoinSeq = 0u;
					g_lastLauncherCreateSeq = 0u;
					g_lastLauncherDirectSeq = 0u;
				}
				else
				{
					g_lastLauncherJoinSeq = room.launcherJoinSeq;
					g_lastLauncherCreateSeq = room.launcherCreateSeq;
					g_lastLauncherDirectSeq = room.launcherDirectSeq;
				}
			}
			// Arm muted dark transition curtain ONLY during genuine cold-boot progression
			// (Boot/Title -> MenuSequence -> MenuButtonSequence -> MeleeLocalSequence -> CSS)
			// or when fgReadyForLauncherTransition is ready to consume the IPC. Never arm over
			// active gameplay, never arm for an already-rejected room IPC (#586), and never
			// re-arm the same unconsumed IPC after a 12s timeout (#346).
			const bool pendingLauncherRoomIpc =
				(room.launcherJoinSeq != g_lastLauncherJoinSeq) ||
				(room.launcherCreateSeq != g_lastLauncherCreateSeq);
			const bool pendingLauncherDirectIpc =
				(room.launcherDirectSeq != g_lastLauncherDirectSeq);
			const LauncherRoomIpcAction launcherRoomIpcAction = EvaluatePendingLauncherRoomIpc(
				pendingLauncherRoomIpc, g_mockRoomActive, room.error, room.inRoom, room.joining);
			const bool pendingLauncherBootIpc =
				(launcherRoomIpcAction == LauncherRoomIpcAction::EnterRoomCss) ||
				pendingLauncherDirectIpc;
			if (!pendingLauncherBootIpc)
				g_lastBootCurtainArmedIpcSig.valid = false;
			bool pendingBetweenGameIpc = false;
			bool unfinishedRankedLocalIpc = false;
			const bool pendingEnterSssIpc = g_pendingEnterStageSelect.load(std::memory_order_acquire);
			{
				std::lock_guard lk(g_mtx);
				const bool pairedPendingEntryIpc =
					(g_pairedRematchState == PairedRematchState::PendingCssEntry ||
					 g_pairedRematchState == PairedRematchState::StayAfterGameEnd);
				pendingBetweenGameIpc = IsPendingBetweenGameCssTransition(
					pendingEnterSssIpc,
					g_pendingReenterStageSelectAfterCss,
					g_pendingBo3NextGame,
					g_postStrikeCharPick.active,
					pairedPendingEntryIpc);
				unfinishedRankedLocalIpc = g_hasActiveHandover &&
					g_activeHandover.mode == BrawlOnlineCore::SearchMode::Ranked;
			}
			const bool unfinishedRankedSetIpc =
				(g_coreInited && BrawlOnlineCore::RankedHasUnfinishedSet()) ||
				(!IsForGloryMode() && unfinishedRankedLocalIpc && g_coreInited && !BrawlOnlineCore::RankedIsSetOver());
			const bool canAcceptLauncherIpcNow = CanAcceptLauncherIpc(
				GetMatchLifecyclePhase(),
				inMeleeSceneNow,
				pendingBetweenGameIpc,
				unfinishedRankedSetIpc);
			const bool onOnlineCssNow = onCss && onlineCssSessionFlag;
			const bool alreadyArmedCurtainForIpc = g_lastBootCurtainArmedIpcSig.Matches(
				room.launcherJoinSeq, room.launcherCreateSeq, room.launcherDirectSeq);
			if (ShouldArmBootJoinCurtainForPendingIpc(
			        IsForGloryMode(),
			        pendingLauncherBootIpc,
			        onOnlineCssNow,
			        g_bootJoinCurtainActive.load(std::memory_order_acquire),
			        inMeleeSceneNow,
			        inPractice,
			        canAcceptLauncherIpcNow,
			        fgReadyForLauncherTransition,
			        curScene,
			        alreadyArmedCurtainForIpc))
			{
				const char* lbl = "Entering Online CSS...";
				if (room.launcherJoinSeq != g_lastLauncherJoinSeq)
					lbl = "Joining Room...";
				else if (room.launcherCreateSeq != g_lastLauncherCreateSeq)
					lbl = "Creating Room...";
				else if (room.launcherDirectSeq != g_lastLauncherDirectSeq)
				{
					const uint8_t qCode = static_cast<uint8_t>(room.launcherDirectQueue & 0x7Fu);
					if (qCode == 1u) lbl = "Entering Unranked CSS...";
					else if (qCode == 2u) lbl = "Entering Ranked CSS...";
					else if (qCode == 3u) lbl = "Entering 2v2 CSS...";
					else lbl = "Entering Direct CSS...";
				}
				g_lastBootCurtainArmedIpcSig = {
					room.launcherJoinSeq, room.launcherCreateSeq, room.launcherDirectSeq, true
				};
				ArmBootJoinCurtain(lbl);
			}
			if (g_bootJoinCurtainActive.load(std::memory_order_acquire))
			{
				if (ShouldClearBootJoinCurtainImmediately(inMeleeSceneNow, inPractice, curState))
				{
					ClearBootJoinCurtain();
				}
				else if (onCss && liveCssFrames >= 16u && !pendingLauncherBootIpc &&
				         !IsCliReplayModeEnabled() && !Smash4Spectate::IsEnabled() &&
				         g_pendingReplaceSceneNameVa.load(std::memory_order_acquire) == 0u)
				{
					BeginBootJoinCurtainFadeOut();
				}
			}
			if (fgReadyForLauncherTransition && canAcceptLauncherIpcNow)
			{
				if (launcherRoomIpcAction == LauncherRoomIpcAction::RejectAlreadyFailed)
				{
					g_lastLauncherJoinSeq = room.launcherJoinSeq;
					g_lastLauncherCreateSeq = room.launcherCreateSeq;
					g_lastBootCurtainArmedIpcSig.valid = false;
					ClearBootJoinCurtain();
					const bool isAuthErr =
						room.statusText.find("auth") != std::string::npos ||
						room.statusText.find("Auth") != std::string::npos ||
						room.statusText.find("sign in") != std::string::npos ||
						room.statusText.find("Sign in") != std::string::npos;
					const std::string rejectMsg = isAuthErr
						? "Sign in via the 4Glory launcher to play online."
						: (room.statusText.empty() ? "Could not join room." : room.statusText);
					cemuLog_log(LogType::Force,
						"[Smash4OnlineUI] Room IPC already rejected by server ('{}') before transition - skipping ghost Room CSS (scene='{}')",
						rejectMsg, curScene);
					{
						std::lock_guard lk(g_mtx);
						SetTransientCssErrorLocked(rejectMsg, 6);
					}
					if (!MaybePromptMaintenanceIfBlocked(false) && !MaybePromptUpdateRequiredIfBlocked(false))
						QueueNativePopup(0u, rejectMsg, 0u, NativePopupPurpose::OnlineMenuNotice);
				}
				else if (launcherRoomIpcAction == LauncherRoomIpcAction::EnterRoomCss)
				{
					const bool isJoinReq = (room.launcherJoinSeq != g_lastLauncherJoinSeq);
					g_lastLauncherJoinSeq = room.launcherJoinSeq;
					g_lastLauncherCreateSeq = room.launcherCreateSeq;
					g_pendingEnterPractice.store(false, std::memory_order_release);
					g_waitingRoomState.isRoomWaiting.store(false, std::memory_order_release);
					if (NeedsPracticeExitToCss(
						    g_inPracticeQueue.load(std::memory_order_acquire),
						    g_awaitingPracticeLaunch.exchange(false, std::memory_order_acq_rel)))
					{
						exitPracticeToCss(coreIndex, /*preserveTransport=*/true, /*allowAutoCssRebuild=*/false);
					}
					ArmBootJoinCurtain(isJoinReq ? "Joining Room..." : "Creating Room...");
					ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(true);
					{
						std::lock_guard lk(g_mtx);
						ClearMatchSessionHandoverStateLocked();
						g_postSetRankedChat.Clear();
						// CoreBackendIpc already created/joined the room on mm, so clear stale Searching
						// lifecycle/search state structurally WITHOUT calling BrawlOnlineCore::CancelSearch().
						ApplySearchStateClearForModeSwitchLocked(/*targetInRoomMode=*/true, BrawlOnlineCore::SearchMode::Teams);
						g_onlineCssSession = true;
						g_onCssLive = false;
						g_cssAutoJoinedThisEntry = false;
						g_cssUpdateFrame = 0;
						g_cssSceneThis = 0u;
						ClearCssLumenWidgetCachesAndPickerLocked();
						g_cssLastPanelOccMask = 0xFFu;
						g_cssLastPanelClosedMask = 0xFFu;
						g_cssLastPanelHidePromptMask = 0xFFu;
						g_cssLastPanelWinVisMask = 0xFFu;
						g_cssLast1v1HideP2 = -1;
						g_cssLastRoomLockSig = 0u;
						g_lastRoomLocalSlot = -1;
						g_roomSlotTransitionFrame = 0;
						g_panelP1McForced = false;
						ResetRoomRulesOverridesLocked();
						g_lastCommittedPanel.fill({});
						g_roomBarFocused = false;
						g_roomLocalReady = false;
						g_returningFromRoomMatch = false;
						ArmModalCloseDrainIfPromptOpenLocked();
						g_codePrompt = CodePromptKind::None;
					}
					curState = GetState();
					BumpFilterSnapEpoch();
					UpdateOnlineCssMsbtOverrides();
					SaveOfflineRulesIfNeeded();
					WriteBE32(kVaGlobalModeId, 0x01u);
					ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
				}
				else if (room.launcherDirectSeq != g_lastLauncherDirectSeq)
				{
					g_lastLauncherDirectSeq = room.launcherDirectSeq;
#if defined(ENABLE_4GLORY_PLUGIN)
					const auto handoff = ForGloryOnline::ResolveLauncherQueueHandoff(room.launcherDirectQueue);
					const uint8_t q = handoff.queueCode;
					const bool autoQueueOptIn = handoff.autoQueue;
#else
					const uint8_t q = static_cast<uint8_t>(room.launcherDirectQueue & 0x7Fu);
					const bool autoQueueOptIn = (q != 0u) && ((room.launcherDirectQueue & 0x80u) != 0u);
#endif
					BrawlOnlineCore::SearchMode lmode = BrawlOnlineCore::SearchMode::Direct;
					std::string lcode = room.launcherDirectCode;
					if (q == 1u) { lmode = BrawlOnlineCore::SearchMode::Unranked; lcode.clear(); }
					else if (q == 2u) { lmode = BrawlOnlineCore::SearchMode::Ranked; lcode.clear(); }
					else if (q == 3u) { lmode = BrawlOnlineCore::SearchMode::Twos; lcode.clear(); }

					if (lmode == BrawlOnlineCore::SearchMode::Ranked && !HasFullRankedDlcEntitlement())
					{
						g_pendingCssSfx.store(3u, std::memory_order_release);
						const std::string dlcNotice =
							"Ranked requires Smash 4 USA DLC\nfor the full tournament stage list.\nUnranked, Direct, and Rooms work without DLC.";
						QueueNativePopup(0u, dlcNotice, 0u, NativePopupPurpose::OnlineMenuNotice);
						cemuLog_log(LogType::Force, "[Smash4OnlineUI] Refused launcher Ranked handoff: missing Smash 4 USA DLC");
					}
					else if (!autoQueueOptIn || lmode == BrawlOnlineCore::SearchMode::Direct)
					{
						// Normal launcher handoffs (Unranked / Ranked / 2v2 / Direct 1v1 invite) ALWAYS
						// land IDLE on the target mode's Online CSS so the player picks their fighter
						// first and presses START to search (zero auto-queue before character selection!).
						g_pendingEnterPractice.store(false, std::memory_order_release);
						g_waitingRoomState.isRoomWaiting.store(false, std::memory_order_release);
						bool onCssAfterPracticeExit = onCss;
						if (NeedsPracticeExitToCss(
							    g_inPracticeQueue.load(std::memory_order_acquire),
							    g_awaitingPracticeLaunch.exchange(false, std::memory_order_acq_rel)))
						{
							exitPracticeToCss(coreIndex, /*preserveTransport=*/false, /*allowAutoCssRebuild=*/false);
							std::lock_guard lk(g_mtx);
							onCssAfterPracticeExit = g_onCssLive;
						}
						if (room.inRoom || room.joining)
							RoomLeaveInternal(/*restoreCssIfInPractice=*/false);
#if defined(ENABLE_4GLORY_PLUGIN)
						if (IsForGloryMode())
							ForGloryOnline::Extensions::SetModRulesetSuspendedForOnlineRoom(false);
#endif
						if (GetMatchLifecyclePhase() == MatchLifecyclePhase::Searching)
							CancelMatchmaking();
						EnsureBrawlOnlineCoreInit();
						ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(true);
						if (lmode == BrawlOnlineCore::SearchMode::Direct)
						{
							BrawlOnlineCore::SetDirectSearchOptions(
								room.launcherDirectMaxPlayers,
								room.launcherDirectTeams,
								room.launcherDirectTeamId);
						}
						bool needCssRebuild = false;
						bool hadActiveSession = false;
						{
							std::lock_guard lk(g_mtx);
							needCssRebuild = ShouldRebuildCssForLauncherQueueHandoff(
								onCssAfterPracticeExit, g_inRoomSessionMode, g_cssBuiltForRoom, g_onlineCssSession);
							hadActiveSession = g_hasActiveHandover || g_hasPendingNetHandover ||
								g_pairedRematchState != PairedRematchState::Idle ||
								g_charPickActive || g_directPeerConnected;
							ClearMatchSessionHandoverStateLocked();
							g_postSetRankedChat.Clear();
							ApplySearchStateClearForModeSwitchLocked(/*targetInRoomMode=*/false, lmode);
							g_onlineCssSession = true;
							g_roomBarFocused = false;
							g_roomLocalReady = false;
							g_lastReportedRoomReady = false;
							g_lastReportedRoomCoinPlaced = false;
							g_lastReportedRoomCoinFid = 0xFFu;
							g_lastReportedRoomCoinCid = 0u;
							g_inTwosPartyMode = false;
							g_directRandomStagePoolKey.clear();
							g_activeConnectCode = (lmode == BrawlOnlineCore::SearchMode::Direct) ? lcode : std::string{};
							ArmModalCloseDrainIfPromptOpenLocked();
							g_codePrompt = CodePromptKind::None;
							g_codePromptError.clear();
							g_cssBoundLumenTexts.clear();
							g_cssReadyBannerShown = false;
							g_cssMsbtRefreshPending = true;
							g_cssLastSearchSecRendered = UINT32_MAX;
							g_cssLastCharPickSecRendered = -1;
							g_cssLastTeamModeApplied = -1;
							g_cssLastRulesSyncSig = 0u;
							g_cssLast1v1HideP2 = -1;
							g_cssLastPanelOccMask = 0xFFu;
							g_cssLastPanelHidePromptMask = 0xFFu;
							if (needCssRebuild)
							{
								g_inPlaceLauncherHandoff.Reset();
								g_onCssLive = false;
								g_cssAutoJoinedThisEntry = false;
								g_cssUpdateFrame = 0;
								g_cssSceneThis = 0u;
								ClearCssLumenWidgetCachesAndPickerLocked();
								g_cssLastPanelClosedMask = 0xFFu;
								g_cssLastPanelWinVisMask = 0xFFu;
								g_lastCommittedPanel.fill({});
								g_rulesSigInitialized = false;
								g_lastSyncedRulesSig.clear();
								g_receivedServerRoomRules = false;
							}
							else
							{
								g_inPlaceLauncherHandoff.Arm(
									lmode,
									(lmode == BrawlOnlineCore::SearchMode::Direct) ? lcode : std::string{},
									room.launcherDirectMaxPlayers,
									room.launcherDirectTeams,
									room.launcherDirectTeamId,
									Rollback::GetBootSwapCount());
							}
						}
						if (hadActiveSession)
						{
							CloseS4cpSocket();
							CloseS4ssSocket();
							g_inOnlineStageStrike.store(false, std::memory_order_release);
							g_pendingEnterStageSelect.store(false, std::memory_order_release);
							g_sssAnyonePicksActive.store(false, std::memory_order_release);
							g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
#if defined(ENABLE_4GLORY_PLUGIN)
							if (IsForGloryMode())
							{
								ForGloryOnline::CoreBackend::SetLocalHandshakeAppBlob(nullptr, 0u);
								ForGloryOnline::Extensions::ClearRankedSssSet();
							}
#endif
							if (BrawlOnlineCore::IsAvailable() && g_coreInited)
							{
								BrawlOnlineCore::StageSetupEnd();
								BrawlOnlineCore::NotifyMatchSessionEnded();
							}
						}
						ClearPostSetRankedChatAndLeave(/*leaveServerGroup=*/true);
						BumpFilterSnapEpoch();
						UpdateOnlineCssMsbtOverrides();
						SaveOfflineRulesIfNeeded();
						WriteBE32(kVaGlobalModeId, 0x01u);
						if (needCssRebuild)
						{
							const char* lbl = "Entering Online CSS...";
							if (lmode == BrawlOnlineCore::SearchMode::Unranked) lbl = "Entering Unranked CSS...";
							else if (lmode == BrawlOnlineCore::SearchMode::Ranked) lbl = "Entering Ranked CSS...";
							else if (lmode == BrawlOnlineCore::SearchMode::Twos) lbl = "Entering 2v2 CSS...";
							else if (lmode == BrawlOnlineCore::SearchMode::Direct) lbl = "Entering Direct CSS...";
							ArmBootJoinCurtain(lbl);
							ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
						}
						else if (ShouldApplyCssRulesImmediatelyOnInPlaceSwitch(needCssRebuild))
						{
							ApplyOnlineCssRulesAndAutoJoin(false);
							g_cssNativeRulesDirty.store(true, std::memory_order_release);
						}
						curState = GetState();
						if (lmode == BrawlOnlineCore::SearchMode::Direct)
						{
							cemuLog_log(LogType::Force, "[Smash4OnlineUI] Launcher Direct 1v1 invite '{}' -> landing IDLE on Direct CSS (pre-filled; press START to connect, rebuild={})",
								lcode, needCssRebuild ? 1 : 0);
						}
						else
						{
							cemuLog_log(LogType::Force, "[Smash4OnlineUI] Launcher queue handoff (mode={}) -> landing IDLE on Online CSS (pick character and press START to search, rebuild={})",
								static_cast<int>(lmode), needCssRebuild ? 1 : 0);
						}
					}
					else
					{
						g_pendingEnterPractice.store(false, std::memory_order_release);
						g_waitingRoomState.isRoomWaiting.store(false, std::memory_order_release);
						bool onCssAfterPracticeExit = onCss;
						if (NeedsPracticeExitToCss(
							    g_inPracticeQueue.load(std::memory_order_acquire),
							    g_awaitingPracticeLaunch.exchange(false, std::memory_order_acq_rel)))
						{
							exitPracticeToCss(coreIndex, /*preserveTransport=*/false, /*allowAutoCssRebuild=*/false);
							std::lock_guard lk(g_mtx);
							onCssAfterPracticeExit = g_onCssLive;
						}
						if (room.inRoom || room.joining)
							RoomLeaveInternal(/*restoreCssIfInPractice=*/false);
#if defined(ENABLE_4GLORY_PLUGIN)
						if (IsForGloryMode())
							ForGloryOnline::Extensions::SetModRulesetSuspendedForOnlineRoom(false);
#endif
						if (GetMatchLifecyclePhase() == MatchLifecyclePhase::Searching)
							CancelMatchmaking();
						{
							std::lock_guard lk(g_mtx);
							ApplySearchStateClearForModeSwitchLocked(/*targetInRoomMode=*/false, lmode);
							g_roomBarFocused = false;
							g_roomLocalReady = false;
							g_inTwosPartyMode = false;
						}
						if (StartMatchmaking(lmode, lcode))
						{
							ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(true);
							bool needAutoQueueCssRebuild = false;
							{
								std::lock_guard lk(g_mtx);
								needAutoQueueCssRebuild = ShouldRebuildCssForLauncherQueueHandoff(
									onCssAfterPracticeExit, g_inRoomSessionMode, g_cssBuiltForRoom, g_onlineCssSession);
								g_onlineCssSession = true;
								g_cssAutoJoinedThisEntry = false;
								g_inRoomSessionMode = false;
								g_inTwosPartyMode = false;
								ArmModalCloseDrainIfPromptOpenLocked();
								g_codePrompt = CodePromptKind::None;
								if (needAutoQueueCssRebuild)
								{
									g_onCssLive = false;
									g_cssUpdateFrame = 0;
									g_cssSceneThis = 0u;
								}
							}
							SaveOfflineRulesIfNeeded();
							WriteBE32(kVaGlobalModeId, 0x01u);
							if (needAutoQueueCssRebuild)
							{
								ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
							}
							else
							{
								ApplyOnlineCssRulesAndAutoJoin(false);
								g_cssNativeRulesDirty.store(true, std::memory_order_release);
							}
							cemuLog_log(LogType::Force, "[Smash4OnlineUI] Explicit harness autoQueue opt-in (mode={}) -> starting matchmaking (rebuild={})",
								static_cast<int>(lmode), needAutoQueueCssRebuild ? 1 : 0);
						}
						else
						{
							ClearBootJoinCurtain();
						}
						curState = GetState();
					}
				}
			}

			// Poll Online::Chat / QuickChat wire messages for toast banner.
			{
				std::string unusedGraceId;
				(void)EvaluatePostSetRankedChatOpen(NowMonotonicMs(), unusedGraceId);
				uint64_t pollSerial = g_lastChatSerial;
				bool needInitialCache = false;
				{
					std::lock_guard clk(g_chatViewCache.mtx);
					needInitialCache = !g_chatViewCache.valid;
				}
				if (needInitialCache)
					pollSerial = UINT64_MAX;
				bool chatChanged = false;
				auto chatSnap = BrawlOnlineCore::ChatGetView(pollSerial, chatChanged);
				const uint64_t frameNow = Rollback::GetBootSwapCount();
				const uint64_t nowMs = NowMonotonicMs();
				if (chatChanged)
				{
					g_lastChatSerial = chatSnap.serial;
					for (auto it = chatSnap.recentLines.rbegin(); it != chatSnap.recentLines.rend(); ++it)
					{
						if (it->kind == 0u || it->kind == 1u)
						{
							if (it->id != g_lastSeenChatLineId)
							{
								g_lastSeenChatLineId = it->id;
								std::lock_guard lk(g_mtx);
								g_quickChatBanner = it->sender.empty() ? it->text : (it->sender + ": " + it->text);
								g_quickChatUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
							}
							break;
						}
					}
					g_chatHasLinesOrActive.store(chatSnap.active || !chatSnap.recentLines.empty(), std::memory_order_release);
					std::lock_guard clk(g_chatViewCache.mtx);
					g_chatViewCache.snap = std::move(chatSnap);
					g_chatViewCache.serial = g_chatViewCache.snap.serial;
					g_chatViewCache.valid = true;
					g_chatViewCache.refreshedFrame = frameNow;
					g_chatViewCache.refreshedMs = nowMs;
				}
				else
				{
					std::lock_guard clk(g_chatViewCache.mtx);
					if (g_chatViewCache.valid && g_chatViewCache.serial == g_lastChatSerial)
					{
						g_chatViewCache.refreshedFrame = frameNow;
						g_chatViewCache.refreshedMs = nowMs;
					}
				}
			}

			BrawlOnlineCore::QuickChatSetOnCss(onCss);
			if (onCss)
			{
				std::string sentQc;
				const auto qcView = BrawlOnlineCore::QuickChatTick(sentQc);
				g_quickChatOpen.store(qcView.open, std::memory_order_release);
				if (!sentQc.empty())
				{
					std::lock_guard lk(g_mtx);
					g_quickChatBanner = sentQc;
					g_quickChatUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
				}
				// Poll preserved between-game peer transport on Online CSS so a remote Hold-Z / exit
				// disconnect is detected on the very next frame (zero 7-second timeout stall!).
				bool pairedCssNow = false;
				{
					std::lock_guard lk(g_mtx);
					pairedCssNow = g_pairedCssPeerActive;
				}
				if (pairedCssNow)
				{
#if defined(ENABLE_4GLORY_PLUGIN)
					if (IsForGloryMode())
					{
						if (auto* transport = ForGloryOnline::CoreBackend::GetTransportAdapter())
						{
							if (transport->IsConnected())
								transport->PollNetwork();
							if (transport->HasPeerDisconnected())
								DisconnectPairedPeerStayOnCss(/*remoteInitiated=*/true);
						}
					}
#endif
					if (Rollback::HasPeerDisconnected())
						DisconnectPairedPeerStayOnCss(/*remoteInitiated=*/true);
				}
				// Room CSS local fighter/costume/ready RoomSetLocalLock broadcasts are emitted
				// strictly single-source from HookCssUpdate (Smash4Css.cpp) after publishing
				// g_onCssLive + g_localCoinPlaced atomically, preventing cross-thread races
				// that could send stale 0xFF/0 wipes on Room CSS return.
			}

			// StageSelectScene "S4SS" fallback pump if update hook hasn't ticked yet (no blind hover-submitting!)
			if (g_inOnlineStageStrike.load(std::memory_order_acquire) && g_sssSceneThis == 0 &&
			    ShouldPumpS4ssDuringPreMountWatchdog(g_sssLifecycle.load(std::memory_order_acquire)))
			{
				if (PumpS4ssSocket())
				{
					g_sssLocksDirty.store(true, std::memory_order_release);
				}
				if (g_sssAnyonePicksActive.load(std::memory_order_acquire))
				{
					std::lock_guard lk(g_mtx);
					if (g_sssAnyonePicksCoord.active && g_sssAnyonePicksCoord.isHost &&
					    g_sssAnyonePicksCoord.decided && !g_sssAnyonePicksCoord.readyToFinish)
					{
						(void)g_sssAnyonePicksCoord.TickHostAckWaitMs(SteadyNowMs());
					}
				}
				uint16_t readyStage = 0xFFFFu;
				int8_t readyForm = -1;
				if (ShouldFinishOnlineStageStrikeNow(readyStage, readyForm))
					FinishOnlineStageStrike(readyStage, readyForm);
			}
		}

		// 1a-playin. Handle SM4M PlayIn (0x23) cross-mod match switch cleanly via unified MatchLifecyclePhase.
		if (curState == State::Searching && BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto playInSt = BrawlOnlineCore::GetSearchStatus();
			if (playInSt.state == BrawlOnlineCore::SearchState::PlayInSwitching && playInSt.playIn.has_value())
			{
				g_practiceQueueAck.awaiting.store(false, std::memory_order_release);
				g_pendingEnterPractice.store(false, std::memory_order_release);
				g_playInSwitchEnteredMs.store(SteadyNowMs(), std::memory_order_release);
				TransitionPhase(MatchLifecyclePhase::PlayInSwitching, ExitDisposition::None);
				g_pendingCssSfx.store(1u, std::memory_order_release);
				BumpFilterSnapEpoch();
				curState = GetState();
				cemuLog_log(LogType::Force,
					"[Smash4Online] PlayIn (0x23) -> transitioning to PlayInSwitching (mod='{}', mode='{}', opp='{}')",
					playInSt.playIn->modName,
					playInSt.playIn->mode,
					playInSt.playIn->opponentTag);
			}
		}
		else if (curState == State::PlayInSwitching)
		{
			const uint64_t nowMs = SteadyNowMs();
			const uint64_t enteredMs = g_playInSwitchEnteredMs.load(std::memory_order_acquire);
			const uint64_t elapsedMs = (enteredMs > 0ull && nowMs >= enteredMs) ? (nowMs - enteredMs) : 0ull;
			bool coreNoLongerSwitching = false;
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				const auto playInSt = BrawlOnlineCore::GetSearchStatus();
				coreNoLongerSwitching = (playInSt.state != BrawlOnlineCore::SearchState::PlayInSwitching);
			}
			if (ShouldTimeoutPlayInSwitch(GetMatchLifecyclePhase(), elapsedMs) || coreNoLongerSwitching)
			{
				cemuLog_log(LogType::Force,
					"[Smash4Online] PlayInSwitching recovery -> cancelling back to LocalCssIdle (elapsedMs={}, coreCleared={})",
					elapsedMs, coreNoLongerSwitching ? 1 : 0);
				g_pendingCssSfx.store(2u, std::memory_order_release);
				CancelMatchmaking();
				curState = GetState();
			}
		}

		// 1b. Poll BrawlOnlineCore (or harness test injection) for a completed matchmaking OR 2-4P room match.
		const bool canTakeHandover = (curState == State::Searching || curState == State::LocalCssIdle) &&
			!g_pingCheckActive && !Smash4Spectate::IsEnabled();
		if (canTakeHandover && Rollback::HasBaseSnapshot())
		{
			BrawlOnlineCore::MatchHandover ho{};
			bool gotHandover = false;
			bool wasInjectedTest = false;
			bool skipStageStrike = false;
			bool enableCharPick = false;
			bool skipPingCheck = false;
			bool canStartLiveRoomMatch = true;
			{
				std::lock_guard lk(g_mtx);
				canStartLiveRoomMatch = CanStartRoomMatchOnCss(
					g_inRoomSessionMode, g_onCssLive, g_cssSceneThis,
					g_pendingReplaceSceneNameVa.load(std::memory_order_acquire) != 0u);
				if (g_hasInjectedTestHandover)
				{
					ho = std::move(g_injectedTestHandover);
					g_hasInjectedTestHandover = false;
					wasInjectedTest = true;
					skipStageStrike = g_injectedSkipStageStrike;
					g_injectedSkipStageStrike = false;
					enableCharPick = g_injectedEnableCharPick;
					g_injectedEnableCharPick = false;
					skipPingCheck = g_injectedSkipPingCheck;
					g_injectedSkipPingCheck = false;
					gotHandover = true;
				}
			}
			if (!gotHandover && canStartLiveRoomMatch && BrawlOnlineCore::IsAvailable())
				gotHandover = BrawlOnlineCore::TakeCompletedMatch(ho);

			if (gotHandover)
			{
				// Prevent MainLoopSeam from staging PracticeScene once a match has already been found.
				g_practiceQueueAck.awaiting.store(false, std::memory_order_release);
				g_pendingEnterPractice.store(false, std::memory_order_release);
				bool wasRoomMode = false;
				bool wasRoomReady = false;
				bool hadLocalCoin = false;
				{
					std::lock_guard lk(g_mtx);
					wasRoomMode = g_inRoomSessionMode;
					wasRoomReady = g_roomLocalReady;
					hadLocalCoin = g_localCoinPlaced;
					g_activeMatchId = ho.matchId;
					ForGloryOnline::TerminateDiagnostics::UpdateMatchId(ho.matchId.c_str(), ho.matchId.size());
					g_activeGameNumber = 0;
					g_recordedResultForGame = 0;
					g_setWins = {};
					g_lastMatchResult = {};
					g_activeHandover = ho;
					g_hasActiveHandover = true;
					g_postSetRankedChat.Clear();
					g_pendingBo3NextGame = false;
					g_pairedRematchState = PairedRematchState::Idle;
					g_pairedRematchCount = 0u;
					g_randomPickMask = 0u;
					g_randomCostumePrefMask = 0u;
					g_offlineLaunchRandomSessionId.clear();
					g_saltyRunbackCount = 0u;
					g_pairedLastStageId = 0xFFu;
					g_pairedAllPeersUnownedDlcStageMask = 0u;
					g_holdZTracker.Reset();
					for (auto& z : g_pairedUnlockedHoldZ)
						z.Reset(false);
					g_pairedOpponentName.clear();
					for (const auto& p : ho.players)
					{
						if (!p.isLocal && !p.displayName.empty())
						{
							g_pairedOpponentName = p.displayName;
							break;
						}
					}
					g_pendingClearHandoverOnReturn = false;
					g_pendingReenterStageSelectAfterCss = false;
					g_peerDisconnectedLatched = false;
					g_midMatchPeerDisconnectedThisGame = false;
					g_disconnectCountdownFrames = 0;
					g_desyncDetectedInGame = false;
					g_desyncCountdownFrames = 0;
					g_prevLocalNetPlus = false;
					g_desyncRecoveryCount = 0;
					g_lrasHoldFrames = 0;
					g_lrasLastSimFrame = UINT64_MAX;
					g_lrasAbortSimFrame = -1;
					g_remoteLrasAbortLatched = false;
					g_roomLocalReady = false;
					g_onlineCssLock = false;
					g_onlineCssTransientError.clear();
					g_charPickActive = false;
					g_rankedCharPickRatedCommitted = false;
					g_rankedCharPickPreCommitMask.store(false, std::memory_order_release);
					g_charPickMyLocked = false;
					g_charPickPeerLocked = false;
					g_charPickPeerHasKeyConfig = false;
					g_charPickPeerKeyConfig.fill(0);
					g_charPickPeerNametag.clear();
					ClearPlayerMiiState(g_charPickPeerMii);
					g_charPickPeerName.clear();
				}
				if (ho.mode == BrawlOnlineCore::SearchMode::Ranked && BrawlOnlineCore::IsAvailable() && g_coreInited)
					BrawlOnlineCore::RankedOnSessionStart(ho);
				g_abortingToCss.store(false, std::memory_order_release);
				g_pendingLrasAbort.store(false, std::memory_order_release);
				g_pendingMeleeAbortFlags.store(false, std::memory_order_release);
				g_loggedUnpausedAbort.store(false, std::memory_order_release);
				g_matchCtrlThis.store(0u, std::memory_order_release);

				MatchSetup setup = BuildSetupFromHandover(ho);
				bool enforceTeamColors = setup.teamBattle;
				if (!enforceTeamColors)
				{
					bool isRoomModeNow = false;
					bool mockActiveNow = false;
					BrawlOnlineCore::RoomSnapshot mockSnap{};
					{
						std::lock_guard lk(g_mtx);
						isRoomModeNow = g_inRoomSessionMode;
						mockActiveNow = g_mockRoomActive;
						if (mockActiveNow)
							mockSnap = g_mockRoomSnapshot;
					}
					if (isRoomModeNow)
					{
						const auto rmNow = mockActiveNow ? mockSnap
							: ((BrawlOnlineCore::IsAvailable() && g_coreInited) ? BrawlOnlineCore::GetRoomSnapshot() : BrawlOnlineCore::RoomSnapshot{});
						enforceTeamColors = (rmNow.teamsMode == BrawlOnlineCore::RoomTeamsMode::Teams ||
						                     rmNow.teamsMode == BrawlOnlineCore::RoomTeamsMode::RandomTeams);
					}
				}
				uint8_t liveCheckFid = 0xFFu, liveCheckCid = 0u;
				const bool hasLivePickNow = ReadLocalCssPick(liveCheckFid, liveCheckCid);
				enableCharPick = ShouldEnableGame1CharPick(ho.mode, wasInjectedTest, enableCharPick);
				const bool localNeedsRoomCharPick =
					wasRoomMode && !wasInjectedTest && !wasRoomReady && (!hadLocalCoin || !hasLivePickNow);
				bool needRoomCharPick = false;
				uint8_t gcMask = 0u;
				const PreMatchOutcome pm = ExchangePreMatchPicks(ho, setup, gcMask, enforceTeamColors,
					enableCharPick, skipPingCheck, skipStageStrike,
					localNeedsRoomCharPick, &needRoomCharPick);
				const bool preLockLocalCharPick = ShouldPreLockRoomCharPick(needRoomCharPick, localNeedsRoomCharPick);
				if (needRoomCharPick)
				{
					enableCharPick = true;
					cemuLog_log(LogType::Force, "[Smash4Online] Room Guest had no locked pick - routing to S4CP character pick instead of default Mario (preLockLocal={})",
						preLockLocalCharPick ? 1 : 0);
				}
				const bool practiceActiveOrStaged = NeedsPracticeExitToCss(
					g_inPracticeQueue.load(std::memory_order_acquire),
					g_awaitingPracticeLaunch.load(std::memory_order_acquire));
				if (pm == PreMatchOutcome::Mismatch)
				{
					const bool exitedPractice = practiceActiveOrStaged
						? exitPracticeToCss(coreIndex, /*preserveTransport=*/false)
						: true;
					if (ShouldDisengageRollbackOnPreMatchMismatch(practiceActiveOrStaged, exitedPractice))
						Rollback::DisengageGameplayMatchRollback(/*preserveTransport=*/false);
					ForGloryOnline::TerminateDiagnostics::UpdateMatchId("", 0);
					{
						std::lock_guard lk(g_mtx);
						ClearMatchSessionHandoverStateLocked();
						SetTransientCssErrorLocked("Opponent timed out or setup mismatch", 5);
					}
					CloseS4cpSocket();
					CloseS4ssSocket();
					g_inOnlineStageStrike.store(false, std::memory_order_release);
					g_pendingEnterStageSelect.store(false, std::memory_order_release);
					g_sssAnyonePicksActive.store(false, std::memory_order_release);
					g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
#if defined(ENABLE_4GLORY_PLUGIN)
					if (IsForGloryMode())
						ForGloryOnline::CoreBackend::SetLocalHandshakeAppBlob(nullptr, 0u);
#endif
					BrawlOnlineCore::StageSetupEnd();
					BrawlOnlineCore::NotifyMatchSessionEnded();
					ClearPostSetRankedChatAndLeave(/*leaveServerGroup=*/true);
					TransitionPhase(MatchLifecyclePhase::CssInteractive);
					UpdateOnlineCssMsbtOverrides();
					return;
				}
				auto abortPreMatchOnPracticeExitFail = [&](const char* stageTag, bool needsCharPickFlag, bool needsStrikeFlag) {
					cemuLog_log(LogType::Force,
						"[Smash4Online] exitPracticeToCss failed before {} handoff (matchId={}, needsCharPick={}, needsStrike={}) - aborting cleanly with beforeStageSelect=true",
						stageTag, ho.matchId, needsCharPickFlag ? 1 : 0, needsStrikeFlag ? 1 : 0);
					Rollback::DisengageGameplayMatchRollback(/*preserveTransport=*/false);
					ForGloryOnline::TerminateDiagnostics::UpdateMatchId("", 0);
					{
						std::lock_guard lk(g_mtx);
						ClearMatchSessionHandoverStateLocked();
						SetTransientCssErrorLocked("Could not exit Waiting Room - match cancelled", 5);
					}
					CloseS4cpSocket();
					CloseS4ssSocket();
					g_inOnlineStageStrike.store(false, std::memory_order_release);
					g_pendingEnterStageSelect.store(false, std::memory_order_release);
					g_sssAnyonePicksActive.store(false, std::memory_order_release);
					g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
#if defined(ENABLE_4GLORY_PLUGIN)
					if (IsForGloryMode())
						ForGloryOnline::CoreBackend::SetLocalHandshakeAppBlob(nullptr, 0u);
#endif
					BrawlOnlineCore::StageSetupEnd();
					BrawlOnlineCore::NotifyMatchSessionEnded();
					ClearPostSetRankedChatAndLeave(/*leaveServerGroup=*/true);
					TransitionPhase(MatchLifecyclePhase::CssInteractive);
					UpdateOnlineCssMsbtOverrides();
				};
				if (pm == PreMatchOutcome::PendingPingCheck)
				{
					if (practiceActiveOrStaged)
					{
						const bool preservePreMatch = ShouldPreservePreMatchTransportOnPracticeExit(/*matchPreMatchSucceeded=*/true, /*manualPracticeCancel=*/false);
						if (!exitPracticeToCss(coreIndex, preservePreMatch))
						{
							{
								std::lock_guard lk(g_mtx);
								g_pingCheckActive = false;
								g_pingCheckMyAnswer = 0u;
								g_pingCheckPeerAnswer = 0u;
								g_pingCheckHandover = {};
								g_pingCheckSetup = {};
								if (g_codePrompt == CodePromptKind::RankedPingPopup)
								{
									g_codePrompt = CodePromptKind::None;
									g_codePromptError.clear();
								}
							}
							BumpFilterSnapEpoch();
							abortPreMatchOnPracticeExitFail("pending_ping_check", /*needsCharPickFlag=*/false, /*needsStrikeFlag=*/false);
						}
					}
					return;
				}
				if (practiceActiveOrStaged)
				{
					uint8_t roomStageChoiceNow = 0u;
					{
						std::lock_guard lk(g_mtx);
						roomStageChoiceNow = g_roomRules.stageChoice;
					}
					const bool needsCharPick = ((ho.mode == BrawlOnlineCore::SearchMode::Ranked || wasRoomMode) && enableCharPick);
					const bool needsStrike = ShouldEnterStageSelectForMode(ho.mode, wasRoomMode, roomStageChoiceNow, skipStageStrike);
					const bool preservePreMatch = ShouldPreservePreMatchTransportOnPracticeExit(/*matchPreMatchSucceeded=*/true, /*manualPracticeCancel=*/false);
					const bool canReenterSss = g_hasBuildMatchFromCss && g_hasStateStackReplaceTop;
					if (needsCharPick || (needsStrike && canReenterSss))
					{
						const bool exitedPractice = exitPracticeToCss(coreIndex, preservePreMatch);
						const PracticeExitPreMatchAction action = ResolvePracticeExitToPreMatchAction(
							exitedPractice, needsCharPick, needsStrike, canReenterSss);
						if (action == PracticeExitPreMatchAction::AbortPreMatch)
						{
							abortPreMatchOnPracticeExitFail("pre_match", needsCharPick, needsStrike);
							return;
						}
						if (action == PracticeExitPreMatchAction::ReenterStageSelectAfterCss)
						{
							{
								std::lock_guard lk(g_mtx);
								g_activeSetup = setup;
								g_pendingReenterStageSelectAfterCss = true;
								g_sssEnterTransition.ArmReenterCssWait(Smash4MonotonicNowMs());
								TransitionPhaseLocked(MatchLifecyclePhase::CssInteractive);
							}
							BumpFilterSnapEpoch();
						}
						else
						{
							StartAfterPreMatch(ho, setup, enableCharPick, skipStageStrike, preLockLocalCharPick);
						}
					}
					else
					{
						// Clear PracticeScene waiting-room state without restoring BaseSnapshot here:
						// StartAfterPreMatch arms g_pendingLaunch and step 3 executes the single
						// RestoreBaseSnapshot in this same OnFrameBoundary() tick.
						clearPracticeStateForDirectLaunch(/*preserveTransport=*/true);
						StartAfterPreMatch(ho, setup, enableCharPick, skipStageStrike, preLockLocalCharPick);
						bool launchQueued = false;
						{
							std::lock_guard lk(g_mtx);
							launchQueued = g_pendingLaunch;
						}
						if (!launchQueued)
							exitPracticeToCss(coreIndex, preservePreMatch);
					}
				}
				else
				{
					StartAfterPreMatch(ho, setup, enableCharPick, skipStageStrike, preLockLocalCharPick);
				}
			}
		}

		// 1c. Bo3 Game 2/3 counterpick (stage strike OR post-strike character pick) OR Unranked/Direct 1v1 stay-paired rematch on CSS settle!
		{
			bool doReenterStrike = false;
			bool doEnterPostStrikeCharPick = false;
			bool doEnterPairedRematch = false;
			bool reenterWatchdogExpired = false;
			int postStrikeWinnerSlot = -1;
			BrawlOnlineCore::MatchHandover ho{};
			MatchSetup setup{};
			{
				std::lock_guard lk(g_mtx);
				if (g_pendingReenterStageSelectAfterCss)
				{
					const uint64_t nowMs = Smash4MonotonicNowMs();
					const bool pausedInResultsOrMatch =
						(curState == State::ViewingResults || curState == State::InMatchRollback);
					if (g_sssEnterTransition.CheckReenterCssWatchdog(nowMs, pausedInResultsOrMatch))
					{
						reenterWatchdogExpired = true;
						if (g_hasActiveHandover && g_seqSceneThis >= 0x10000000u)
						{
							g_onlineCssLock = true;
							ho = g_activeHandover;
							setup = g_activeSetup;
							g_hasPendingNetHandover = true;
							g_pendingNetHandover = ho;
							doReenterStrike = true;
						}
						else
						{
							g_pendingReenterStageSelectAfterCss = false;
							g_sssEnterTransition.ClearReenterCssWait();
							g_onlineCssLock = false;
						}
					}
				}
				if (!doReenterStrike)
				{
					if (g_pendingReenterStageSelectAfterCss && g_hasActiveHandover &&
					    curState == State::LocalCssIdle && g_onCssLive &&
					    g_cssUpdateFrame >= 10u && g_cssSceneThis >= 0x10000000u)
					{
						// Keep g_pendingReenterStageSelectAfterCss armed and lock CSS until the
						// successor state (StageStriking / LaunchingMatch / CssInteractive) is committed,
						// and bump filter snapshot epoch AFTER arming so no concurrent PPC core can slip
						// START/B/A/Hold-Z through during socket open.
						g_onlineCssLock = true;
						ho = g_activeHandover;
						setup = g_activeSetup;
						g_hasPendingNetHandover = true;
						g_pendingNetHandover = ho;
						doReenterStrike = true;
					}
					else if (g_postStrikeCharPick.active &&
					         curState == State::LocalCssIdle && g_onCssLive &&
					         g_cssUpdateFrame >= 10u && g_cssSceneThis >= 0x10000000u)
					{
						// Keep g_postStrikeCharPick.active armed and lock CSS until StartRankedCharPick
						// atomically clears it alongside g_charPickActive = true.
						g_onlineCssLock = true;
						ho = g_postStrikeCharPick.handover;
						postStrikeWinnerSlot = g_postStrikeCharPick.winnerSlot;
						setup = g_activeSetup;
						g_activeHandover = ho;
						g_hasActiveHandover = true;
						doEnterPostStrikeCharPick = true;
					}
					else if (g_pairedRematchState == PairedRematchState::PendingCssEntry && g_hasActiveHandover &&
					         curState == State::LocalCssIdle && g_onCssLive &&
					         g_cssUpdateFrame >= 10u && g_cssSceneThis >= 0x10000000u)
					{
						// Keep g_pairedRematchState == PendingCssEntry and lock CSS across socket open
						// until StartPairedRematchCss atomically transitions to ActiveOnCss (or Idle on fail).
						g_onlineCssLock = true;
						ho = g_activeHandover;
						setup = g_activeSetup;
						doEnterPairedRematch = true;
					}
				}
			}
			if (reenterWatchdogExpired && !doReenterStrike)
			{
				cemuLog_log(LogType::Force,
					"[Smash4Online] Bo3 reenter-SSS watchdog elapsed without active handover/seqScene -> cleared pass-through curtain cleanly");
				BumpFilterSnapEpoch();
			}
			else if (reenterWatchdogExpired && doReenterStrike)
			{
				cemuLog_log(LogType::Force,
					"[Smash4Online] Bo3 reenter-SSS watchdog elapsed before CSS frame 10 -> forcing direct StageSelect entry");
			}
			if (doEnterPostStrikeCharPick)
			{
				StartRankedCharPick(ho, setup, postStrikeWinnerSlot, /*skipStageStrike=*/true, /*preLockLocal=*/false);
				BumpFilterSnapEpoch();
			}
			else if (doEnterPairedRematch)
			{
				StartPairedRematchCss(ho, setup);
				BumpFilterSnapEpoch();
			}
			else if (doReenterStrike)
			{
				// Preserve already-synced Game 1 KeyConfig across Bo3 Game 2/3 & StageSetup
				// (NEVER pass match slot ho.localSlot=1 into 1v1 CSS slot 0, and NEVER overwrite
				// an already-synced keyConfig without S4MS/S4CP re-exchange!). Backfill only if missing,
				// and always re-arm mapped shoulder routing after ReturningToCss reset.
				if (ho.localSlot >= 0 && ho.localSlot < 8)
				{
					bool inRoomForStrike = false;
					{
						std::lock_guard lk(g_mtx);
						inRoomForStrike = g_inRoomSessionMode;
					}
					const int rmLocalSlot = inRoomForStrike ? GetEffectiveRoomSnapshot().localSlot : 0;
					const int localCssSlot = ResolveReenterStrikeLocalCssSlot(inRoomForStrike, rmLocalSlot);
					bool freshHasKc = false;
					std::array<uint8_t, 60> freshKc{};
					std::string freshTag;
					SnapshotLocalKeyConfigAndNameTagForMatch(
						localCssSlot, /*projectForNetplay=*/true, freshHasKc, freshKc, freshTag);
					{
						std::lock_guard lk(g_mtx);
						auto& lp = g_activeSetup.players[ho.localSlot];
						if (!lp.hasKeyConfig && freshHasKc)
						{
							lp.hasKeyConfig = true;
							lp.keyConfig = freshKc;
						}
						if (lp.nametag.empty() && !freshTag.empty())
							lp.nametag = freshTag;
						setup = g_activeSetup;
					}
					const auto activeSrc = static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire));
					Rollback::SetActiveMappedShoulderRouting(
						ResolveMatchLaunchMappedShoulderRouting(setup, ho.localSlot, IsForGloryMode(), activeSrc));
				}
				const auto ss = (BrawlOnlineCore::IsAvailable() && g_coreInited)
					? BrawlOnlineCore::StageSetupCurrent()
					: BrawlOnlineCore::StageSetupView{};
				if (ss.active && ss.decidedStage != 0xFFFFu)
				{
					BrawlOnlineCore::MatchHandover replayHo = ho;
					bool isDesyncRetry = false;
					{
						std::lock_guard lk(g_mtx);
						g_hasPendingNetHandover = false;
						g_activeSetup.stageId = static_cast<uint8_t>(ss.decidedStage & 0xFFu);
						isDesyncRetry = g_desyncTrack.replayPending;
						if (isDesyncRetry)
						{
							g_activeSetup.stageForm = g_desyncTrack.replayStageForm;
							g_activeSetup.matchSeed = NextDesyncReplaySeed(g_activeSetup.matchSeed, g_desyncRecoveryCount);
							replayHo.matchId = BuildDesyncReplaySessionMatchId(ho.matchId, g_desyncRecoveryCount);
							g_desyncTrack.replayPending = false;
							g_desyncTrack.replayActiveForCurrentLaunch = true;
						}
						setup = g_activeSetup;
					}
					PublishRollbackSlotPadTypesFromSetup(setup);
					const auto slotPadTypes = ExtractSlotPadTypesFromSetup(setup);
					const uint8_t gcMask = g_gcSlotMask.load(std::memory_order_acquire);
#if defined(ENABLE_4GLORY_PLUGIN)
					(void)StampLocalHandshakeSetupKeyBlobForLaunch(setup, replayHo.localSlot, gcMask);
#endif
					if (auto err = ConfigureGameplayNetForActiveEngine(replayHo, gcMask, &slotPadTypes))
					{
						cemuLog_log(LogType::Force, "[Smash4Online] Desync replay netplay configure failed: {}", *err);
						{
							std::lock_guard lk(g_mtx);
							g_pendingReenterStageSelectAfterCss = false;
							g_onlineCssLock = false;
							g_desyncTrack.ResetAll();
							ClearMatchSessionHandoverStateLocked();
							SetTransientCssErrorLocked("Match ended due to desync", 5);
						}
						CloseS4cpSocket();
						CloseS4ssSocket();
						g_inOnlineStageStrike.store(false, std::memory_order_release);
						g_pendingEnterStageSelect.store(false, std::memory_order_release);
						g_sssAnyonePicksActive.store(false, std::memory_order_release);
						g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
#if defined(ENABLE_4GLORY_PLUGIN)
						if (IsForGloryMode())
						{
							ForGloryOnline::CoreBackend::SetLocalHandshakeAppBlob(nullptr, 0u);
							ForGloryOnline::Extensions::ClearRankedSssSet();
						}
#endif
						BrawlOnlineCore::StageSetupEnd();
						BrawlOnlineCore::NotifyMatchSessionEnded();
						ClearPostSetRankedChatAndLeave(/*leaveServerGroup=*/true);
						TransitionPhase(MatchLifecyclePhase::CssInteractive);
						UpdateOnlineCssMsbtOverrides();
					}
					else
					{
						cemuLog_log(LogType::Force, "[Smash4Online] Desync replay stage={} form={} seed=0x{:016x} sessionMatchId={} decided - relaunching directly (matchId={})",
							static_cast<unsigned>(setup.stageId), static_cast<unsigned>(setup.stageForm),
							setup.matchSeed, replayHo.matchId, ho.matchId);
						RequestMatchLaunch(setup);
					}
				}
				else
				{
					bool inRoomNow = false;
					{
						std::lock_guard lk(g_mtx);
						inRoomNow = g_inRoomSessionMode;
					}
					const bool directAnyone = IsDirectAnyonePicksMode(ho.mode, inRoomNow);
					const bool needBeginSetup = directAnyone || !BrawlOnlineCore::StageSetupIsActive();
					const uint32_t matchHash = static_cast<uint32_t>(Fnv1a64(ho.matchId) & 0xFFFFFFFFu);
					StartS4ssSocket(ho, matchHash);
					cemuLog_log(LogType::Force, "[Smash4Online] Advancing -> re-entering native StageSelectScene for next game (matchId={}, directAnyone={}, beginSetup={})",
						ho.matchId, directAnyone ? 1 : 0, needBeginSetup ? 1 : 0);
					EnterStageSelectForStrike(setup, ho.localSlot, ho.starters, ho.stages, needBeginSetup, directAnyone);
				}
				{
					std::lock_guard lk(g_mtx);
					g_pendingReenterStageSelectAfterCss = false;
					g_sssEnterTransition.ClearReenterCssWait();
				}
				BumpFilterSnapEpoch();
			}
		}

		// 1c-bis. Phase (f): Detach network rollback cleanly once "GAME!" finishes and Results screen is shown (or auto-skipped).
		// Host-side non-stalling fallback: once MatchResult is irreversibly latched, never allow a stalled
		// Rollback::HandleBoundary() or unilaterally-detached peer (2P/3P/4P/2v2 or mixed 0.3.10) to hang
		// MeleeScene waiting for PPC guest HookUpdateResult() ticks (#173).
		MatchLifecyclePhase curPhase = GetMatchLifecyclePhase();
#if defined(ENABLE_4GLORY_PLUGIN)
		// Post-GAME! S4AF local button capture: lets players tap L+R+Z during the "GAME!" slow-mo
		// window right after a match-ending KO and still clip the final 20 seconds cleanly.
		if (curPhase == MatchLifecyclePhase::MatchEndedPendingExit &&
		    !g_abortingToCss.load(std::memory_order_acquire) &&
		    !Rollback::IsResimulating() &&
		    !Rollback::IsReplayPlaybackActive() &&
		    BrawlOnlineCore::IsAvailable() && g_coreInited && IsForGloryMode())
		{
			static uint64_t s_lastAfterEndSampleSwap = 0ull;
			if (bootFrame != s_lastAfterEndSampleSwap)
			{
				s_lastAfterEndSampleSwap = bootFrame;
				int localSlotNow = 0;
				{
					std::lock_guard lk(g_mtx);
					localSlotNow = std::clamp(g_activeHandover.localSlot, 0, 7);
				}
				const uint8_t gcMaskNow = g_gcSlotMask.load(std::memory_order_acquire);
				const bool usesGc = (gcMaskNow & static_cast<uint8_t>(1u << localSlotNow)) != 0u;
				wiiunet::smash4::Smash4Pad pad{};
				smash4_online::PadType padType = smash4_online::PadType::kGcc;
				bool havePad = false;
				if (usesGc)
				{
					GameCube::PadStatus gc{};
					if (Rollback::TryGetRollbackGCInput(localSlotNow, gc))
					{
						pad.buttons = static_cast<uint16_t>(gc.buttons & 0x0FFFu);
						pad.tl = gc.triggerL;
						pad.tr = gc.triggerR;
						padType = smash4_online::PadType::kGcc;
						havePad = true;
					}
				}
				else
				{
					Rollback::PadInput p{};
					if (Rollback::TryGetRollbackInput(localSlotNow, p))
					{
						if (p.hasRawKpad)
						{
							pad.buttons = static_cast<uint16_t>(p.kpadHold & 0xFFFFu);
							padType = smash4_online::is_kpad_nunchuk_dev_type(p.kpadDevType)
								? smash4_online::PadType::kNunchuk
								: smash4_online::PadType::kWiimote;
						}
						else
						{
							pad.buttons = ForGloryOnline::CoreBackend::Detail::MapVpadButtonsToSmash4Hpad(p.buttons);
							const float tl = std::isfinite(p.triggerL) ? std::clamp(p.triggerL, 0.0f, 1.0f) : 0.0f;
							const float tr = std::isfinite(p.triggerR) ? std::clamp(p.triggerR, 0.0f, 1.0f) : 0.0f;
							pad.tl = static_cast<uint8_t>(std::clamp<int>(
								static_cast<int>(std::lrint(tl * wiiunet::smash4::kTriggerMax)),
								0, wiiunet::smash4::kTriggerMax));
							pad.tr = static_cast<uint8_t>(std::clamp<int>(
								static_cast<int>(std::lrint(tr * wiiunet::smash4::kTriggerMax)),
								0, wiiunet::smash4::kTriggerMax));
							padType = smash4_online::PadType::kPro;
						}
						havePad = true;
					}
				}
				if (havePad)
				{
					const uint16_t canonicalBtns =
						smash4_online::extract_canonical_clip_buttons(pad, padType);
					const uint32_t finalF = static_cast<uint32_t>(Rollback::GetSimFrame());
					ForGloryOnline::CoreBackend::ReplayRecordAfterEndLocalButtons(
						finalF, canonicalBtns, /*keyboardEdge=*/false);
				}
			}
		}
#endif
		if ((curPhase == MatchLifecyclePhase::InMatchActive || curPhase == MatchLifecyclePhase::MatchEndedPendingExit) &&
		    !g_abortingToCss.load(std::memory_order_acquire) &&
		    Rollback::IsActive())
		{
			const auto netHudPost = Rollback::GetNetHudMetrics();
			const uint64_t nowMsPost = static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count());
			bool hostDetachArmed = false;
			bool hostPeerDisc = false;
			uint64_t hostStallMs = 0u;
			uint64_t hostElapsedMs = 0u;
			{
				std::lock_guard lk(g_mtx);
				const bool matchResultLatched =
					(curPhase == MatchLifecyclePhase::MatchEndedPendingExit) ||
					IsCurrentGameResultDecided(g_activeGameNumber, g_recordedResultForGame);
				hostPeerDisc = ResolveResultsDetachPeerDisconnect(
					g_peerDisconnectedLatched || g_midMatchPeerDisconnectedThisGame,
					netHudPost.peerDisconnected,
					netHudPost.postMatchFastDetach);
				hostStallMs = netHudPost.postMatchFastDetach
					? std::max(netHudPost.stallMs, kMatchEndHostStallDetachMs)
					: netHudPost.stallMs;
				hostElapsedMs = (g_matchResultWallMs != 0u && nowMsPost >= g_matchResultWallMs)
					? (nowMsPost - g_matchResultWallMs)
					: 0u;
				if (matchResultLatched &&
				    EvaluateHostPostMatchDetachLocked(
				        /*rollbackActive=*/true,
				        g_activeSetup.startNetSession,
				        /*aborting=*/false,
				        g_activeSetup.saltyRunback,
				        /*matchResultLatched=*/true,
				        hostPeerDisc,
				        hostStallMs,
				        hostElapsedMs))
				{
					hostDetachArmed = true;
				}
			}
			if (hostDetachArmed)
			{
				if (!g_pendingResultsNetDetach.exchange(true, std::memory_order_acq_rel))
				{
					cemuLog_log(LogType::Force,
						"[Smash4Online] MatchEnd host-side non-stalling detach armed (peerDisc={}, stallMs={}, elapsedMs={})",
						hostPeerDisc ? 1 : 0,
						static_cast<unsigned long long>(hostStallMs),
						static_cast<unsigned long long>(hostElapsedMs));
				}
			}
		}

		if ((curPhase == MatchLifecyclePhase::InMatchActive || curPhase == MatchLifecyclePhase::MatchEndedPendingExit) &&
		    !g_abortingToCss.load(std::memory_order_acquire) &&
		    g_pendingResultsNetDetach.exchange(false, std::memory_order_acq_rel))
		{
			bool bo3Next = false;
			bool stayPaired = false;
			bool detachedOnPeerDisc = false;
			bool enterViewingResults = false;
			const auto netHudDetach = Rollback::GetNetHudMetrics();
			{
				std::lock_guard lk(g_mtx);
				CommitConfirmedMatchResultIfReadyLocked(/*forceOnExit=*/true);
				bo3Next = g_pendingBo3NextGame;
				const bool midMatchPeerDisc =
					g_peerDisconnectedLatched || g_midMatchPeerDisconnectedThisGame;
				const bool postMatchFastDetachOnly =
					!midMatchPeerDisc && netHudDetach.postMatchFastDetach;
				detachedOnPeerDisc = ResolveResultsDetachPeerDisconnect(
					midMatchPeerDisc, netHudDetach.peerDisconnected, netHudDetach.postMatchFastDetach);
				const bool outcomeAllowsResults = DoesMatchEndOutcomeAllowViewingResultsLocked();
				enterViewingResults = ShouldEnterViewingResultsOnCleanDetach(
					g_inRoomSessionMode,
					g_activeSetup.autoSkipResults,
					midMatchPeerDisc,
					g_abortingToCss.load(std::memory_order_acquire),
					g_desyncDetectedInGame,
					g_activeSetup.saltyRunback,
					outcomeAllowsResults);
				stayPaired = ShouldStayPairedAfterResultsDetach(
					bo3Next,
					g_pairedRematchState == PairedRematchState::StayAfterGameEnd,
					midMatchPeerDisc || netHudDetach.peerDisconnected,
					postMatchFastDetachOnly);
				g_pendingBo3NextGame = false;
				g_pendingClearHandoverOnReturn = false;
				g_roomLocalReady = false;
				if (bo3Next)
				{
					// Game 1+ already played out -> clear Random concealment so Game 2 SSS shows
					// the fighter played in the finished game until Game 2 CharPick selects anew.
					for (auto& ps : g_activeSetup.players)
						ps.isRandomPick = false;
					g_pendingReenterStageSelectAfterCss = true;
					g_sssEnterTransition.ArmReenterCssWait(Smash4MonotonicNowMs());
					g_pairedRematchState = PairedRematchState::Idle;
				}
				else if (stayPaired)
				{
					g_pairedRematchState = PairedRematchState::PendingCssEntry;
					g_pendingReenterStageSelectAfterCss = false;
					g_sssEnterTransition.ClearReenterCssWait();
				}
				else
				{
					g_pairedCssPeerActive = false;
					g_pairedCssOpponentName.clear();
					g_pairedCssLocalReady = false;
					g_pairedCssRemoteReady = false;
					g_pendingReenterStageSelectAfterCss = false;
					g_sssEnterTransition.ClearReenterCssWait();
					g_pairedRematchState = PairedRematchState::Idle;
				}
			}
			if (!bo3Next && !stayPaired)
				CloseS4cpSocket();
			// Disengage gameplay rollback BEFORE clearing g_activeHandover and BEFORE
			// NotifyMatchSessionEnded() so EmitPostMatchTelemetryOnce() reads the real
			// numeric match_id + real region and LogSummary() reads live route + RTT (P0-1)!
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				Rollback::FlushReplayRecording();
				const uint32_t lastF = static_cast<uint32_t>(Rollback::GetSimFrame());
				std::string endgJson;
				{
					std::lock_guard lk(g_mtx);
					const int32_t dFrame = g_desyncTrack.hasDesyncFrame
						? static_cast<int32_t>(g_desyncTrack.desyncFrame) : -1;
					const bool replayPeerDisc = detachedOnPeerDisc && !enterViewingResults;
					endgJson = BuildReplayEndGameJsonLocked(lastF, /*aborted=*/false, replayPeerDisc, dFrame);
				}
				BrawlOnlineCore::ReplayEndGame(endgJson, lastF);
				BrawlOnlineCore::SpectateEndGame();
			}
			// Flush a symmetric match-end input tail to all 2P/3P/4P remote peers BEFORE
			// closing the socket so peers 1-15 frames behind still confirm anchor + buffer
			// cleanly without stalling (#173). Suppress kDisconnect burst when staying paired,
			// advancing Bo3/Bo5/Bo7, or entering Room Results Screen so a peer still finishing
			// Slot 0x71 never drops pairing (#495) or gets kicked out of Results.
			(void)Rollback::FlushMatchEndInputTail(kMatchEndTailFlushFrames);
			const bool sendDisconnectBurst = ShouldSendDisconnectBurstOnRollbackDisengage(
				/*preserveTransport=*/false,
				/*cleanMatchResultDetach=*/true,
				bo3Next,
				stayPaired,
				enterViewingResults);
			Rollback::DisengageGameplayMatchRollback(/*preserveTransport=*/false, sendDisconnectBurst);
			Rollback::SetPreFrameZeroRollbackIsolationActive(false);
			StopMatchDriveKeepAwake();
			bool armPostSetRankedChat = false;
			std::string endedRankedMatchId;
			if (!bo3Next && !stayPaired)
			{
				std::lock_guard lk(g_mtx);
				const bool wasRankedSet = g_activeSetup.rankedMode ||
					(g_activeHandover.mode == BrawlOnlineCore::SearchMode::Ranked);
				const bool gameResultDecided =
					IsCurrentGameResultDecided(g_activeGameNumber, g_recordedResultForGame);
				endedRankedMatchId = !g_activeHandover.matchId.empty()
					? g_activeHandover.matchId
					: g_activeMatchId;
				armPostSetRankedChat = ShouldArmPostSetRankedChatGrace(
					wasRankedSet, g_inRoomSessionMode, bo3Next, stayPaired,
					/*wasAborted=*/false, /*wasDesyncAbort=*/false, gameResultDecided,
					!endedRankedMatchId.empty());
				if (detachedOnPeerDisc && !enterViewingResults)
				{
					ClearMatchSessionHandoverStateLocked();
				}
				else
				{
					g_hasActiveHandover = false;
					g_activeHandover = {};
				}
				if (armPostSetRankedChat)
					(void)g_postSetRankedChat.Arm(endedRankedMatchId, NowMonotonicMs());
				else
					g_postSetRankedChat.Clear();
				g_desyncTrack.ResetAll();
				ForGloryOnline::TerminateDiagnostics::UpdateMatchId("", 0u);
				if (enterViewingResults)
					g_viewingResultsPendingRoomReturn = true;
			}
			if (BrawlOnlineCore::IsAvailable() && g_coreInited && !bo3Next && !stayPaired && !enterViewingResults)
			{
				BrawlOnlineCore::StageSetupEnd();
				BrawlOnlineCore::NotifyMatchSessionEnded();
				if (armPostSetRankedChat)
				{
					if (!BrawlOnlineCore::ChatBeginPostSetGrace(endedRankedMatchId, kPostSetRankedChatGraceSec))
					{
						std::lock_guard lk(g_mtx);
						if (g_postSetRankedChat.matchId == endedRankedMatchId)
							g_postSetRankedChat.Clear();
					}
					else
					{
						g_chatCacheDirty.store(true, std::memory_order_release);
					}
				}
				else
				{
					BrawlOnlineCore::ChatLeaveMatchGroup();
				}
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode())
					ForGloryOnline::Extensions::ClearRankedSssSet();
#endif
			}
			const ExitDisposition detDisp = bo3Next
				? ExitDisposition::ReturnToCssBo3Next
				: (stayPaired ? ExitDisposition::ReturnToCssStayPaired : ExitDisposition::ReturnToCssClear);
			const MatchLifecyclePhase nextPhase = enterViewingResults
				? MatchLifecyclePhase::ViewingResults
				: MatchLifecyclePhase::ReturningToCss;
			if (enterViewingResults)
			{
				std::lock_guard lk(g_mtx);
				g_viewingResultsFrames = 0u;
				g_viewingResultsBo3 = bo3Next;
			}
			TransitionPhase(nextPhase, detDisp);
			BumpFilterSnapEpoch();
			cemuLog_log(LogType::Force, "[Smash4Online] Results screen active - detached network rollback cleanly (bo3Next={}, stayPaired={}, viewingResults={})",
				bo3Next ? 1 : 0, stayPaired ? 1 : 0, enterViewingResults ? 1 : 0);
			{
				const std::string fields =
					std::string("{\"bo3_next\":") + (bo3Next ? "true" : "false") +
					",\"stay_paired\":" + (stayPaired ? "true" : "false") +
					",\"viewing_results\":" + (enterViewingResults ? "true" : "false") + "}";
				ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
					"results_detach",
					bootFrame,
					GetCurrentSceneName(),
					ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
					StateToString(MatchLifecyclePhaseToState(nextPhase)),
					fields);
			}
			curState = MatchLifecyclePhaseToState(nextPhase);
			curPhase = nextPhase;
		}

		// 1d. In-Match LRAS (L+R+A+START held 15f) & Peer Disconnect 90f Banner -> clean abort to CSS
		bool allowWatchdog = false;
		{
			std::lock_guard lk(g_mtx);
			allowWatchdog = CanDetectDisconnectOrLras(curPhase, g_activeGameNumber, g_recordedResultForGame);
		}
		if (allowWatchdog && !g_abortingToCss.load(std::memory_order_acquire))
		{
			bool startNet = false;
			bool rankedMode = false;
			std::array<bool, 8> activeHuman{};
			{
				std::lock_guard lk(g_mtx);
				startNet = g_activeSetup.startNetSession;
				rankedMode = g_activeSetup.rankedMode || (g_activeHandover.mode == BrawlOnlineCore::SearchMode::Ranked);
				for (int s = 0; s < 8; ++s)
					activeHuman[s] = g_activeSetup.players[s].active && !g_activeSetup.players[s].isCpu;
			}

			const bool allowManualLras = IsManualLrasAllowedForMatch(rankedMode);
			if (rankedMode && startNet && !Rollback::IsResimulating() && BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				BrawlOnlineCore::RankedOnLiveSimFrame(Rollback::GetSimFrame());
			}
			bool fireAbort = g_pendingLrasAbort.exchange(false, std::memory_order_acq_rel);
			bool isRemoteLrasAbort = false;
			int32_t remoteLrasAbortFrame = -1;
			int32_t remoteLrasAbortSlot = -1;
			if (!allowManualLras)
			{
				fireAbort = false;
				g_pauseQuitHintFrames.store(0, std::memory_order_release);
				std::lock_guard lk(g_mtx);
				g_lrasHoldFrames = 0;
			}
			bool isLocalLrasAbort = fireAbort;
			bool isPeerDiscAbort = false;
			const char* abortReason = fireAbort ? "harness LRAS" : nullptr;

			if (allowManualLras && !fireAbort && !Rollback::IsResimulating())
			{
				const uint64_t simF = Rollback::GetSimFrame();
				bool lrasHeldNow = false;
				if (startNet)
				{
					int localSlotNow = 0;
					{
						std::lock_guard lk(g_mtx);
						localSlotNow = std::clamp(g_activeHandover.localSlot, 0, 7);
					}
					const uint8_t gcMaskNow = g_gcSlotMask.load(std::memory_order_acquire);
					const bool localPadIsGc =
						(GetActiveLocalPadSource() == LocalPadSource::GameCube);
					// Sample the delay_frames-aligned local mapped VPAD hold matching TryGetRollbackGCInput
					// so local mapped LRAS never fires 1..D frames ahead of remote peers (#669).
					const uint32_t delayedLocalMappedHold = Rollback::GetDelayedLocalMappedVpadHold(simF);
					for (int s = 0; s < 8; ++s)
					{
						if (!activeHuman[s])
							continue;
						const bool usesGc = (gcMaskNow & (1u << s)) != 0u;
						GameCube::PadStatus gc{};
						Rollback::PadInput p{};
						const bool gotInput = usesGc
							? Rollback::TryGetRollbackGCInput(s, gc)
							: Rollback::TryGetRollbackInput(s, p);
						if (gotInput && IsSlotLrasHeld(
								usesGc,
								s == localSlotNow,
								localPadIsGc,
								gc.buttons,
								gc.triggerL,
								gc.triggerR,
								p.buttons,
								delayedLocalMappedHold,
								p.hasRawKpad,
								p.kpadDevType,
								p.kpadHold))
						{
							lrasHeldNow = true;
							break;
						}
					}
				}
				else
				{
					lrasHeldNow = IsVpadLrasHeld(g_lastPrimaryHoldCanonical.load(std::memory_order_relaxed)) ||
					              IsVpadLrasHeld(g_lastInMatchVpadHold.load(std::memory_order_relaxed)) ||
					              IsVpadLrasHeld(Rollback::GetLastLocalMappedVpadHold());
				}
				std::lock_guard lk(g_mtx);
				if (startNet && ShouldShowPauseQuitHintForMatch(rankedMode, g_activeSetup.pauseEnabled) && !lrasHeldNow)
				{
					const int ls = std::clamp(g_activeHandover.localSlot, 0, 7);
					bool plusNow = false;
					const uint8_t gcMaskNow = g_gcSlotMask.load(std::memory_order_acquire);
					if ((gcMaskNow & (1u << ls)) != 0u)
					{
						GameCube::PadStatus gc{};
						plusNow = Rollback::TryGetRollbackGCInput(ls, gc) && (gc.buttons & GameCube::BTN_START) != 0u;
					}
					else
					{
						Rollback::PadInput p{};
						if (Rollback::TryGetRollbackInput(ls, p))
							plusNow = p.hasRawKpad ? ((p.kpadHold & 0x0010u) != 0u) : ((p.buttons & 0x0008u) != 0u);
					}
					if (plusNow && !g_prevLocalNetPlus)
						g_pauseQuitHintFrames.store(180, std::memory_order_release);
					g_prevLocalNetPlus = plusNow;
				}
				else if (lrasHeldNow)
				{
					g_prevLocalNetPlus = true;
				}
				if (!startNet || simF != g_lrasLastSimFrame)
				{
					g_lrasLastSimFrame = simF;
					if (lrasHeldNow)
						++g_lrasHoldFrames;
					else
						g_lrasHoldFrames = 0;
					if (g_lrasHoldFrames >= 15)
					{
						fireAbort = true;
						isLocalLrasAbort = true;
						abortReason = "L+R+A+START held 15 frames";
					}
				}
			}

			bool isDesyncAbort = false;
			if (!fireAbort && startNet)
			{
				const auto netHud = Rollback::GetNetHudMetrics();
				const bool isResimNow = Rollback::IsResimulating();
#if defined(ENABLE_4GLORY_PLUGIN)
				if (!isResimNow && IsForGloryMode())
				{
					Rollback::WiiuNetSlowPeerTelemetry slowTel{};
					if (ForGloryOnline::CoreBackend::CaptureSlowPeerTelemetry(slowTel))
					{
						bool rankedBlindNow = false;
						std::array<std::string, ForGloryOnline::SlowPeerNoticeTracker::kMaxSlots> peerNames{};
						{
							std::lock_guard lk(g_mtx);
							rankedBlindNow = g_activeSetup.rankedMode && IsRankedOpponentBlind();
							for (int s = 0; s < ForGloryOnline::SlowPeerNoticeTracker::kMaxSlots; ++s)
							{
								const auto& ps = g_activeSetup.players[static_cast<size_t>(s)];
								if (ps.active)
									peerNames[static_cast<size_t>(s)] = !ps.displayName.empty() ? ps.displayName : ps.connectCode;
							}
						}
						ForGloryOnline::SlowPeerNoticeTracker::FrameInput fin{};
						fin.simFrame = static_cast<int32_t>(std::min<uint64_t>(Rollback::GetSimFrame(), 10000000u));
						fin.nowUs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
							std::chrono::steady_clock::now().time_since_epoch()).count());
						fin.ownLateFrames = slowTel.ownLateFrames;
						fin.localBehind = slowTel.localBehind;
						fin.localSlot = slowTel.localSlot;
						fin.numPlayers = slowTel.numPlayers;
						fin.rankedBlindActive = rankedBlindNow;
						for (int s = 0; s < slowTel.numPlayers && s < ForGloryOnline::SlowPeerNoticeTracker::kMaxSlots; ++s)
						{
							const auto& src = slowTel.peers[static_cast<size_t>(s)];
							auto& dst = fin.peers[static_cast<size_t>(s)];
							dst.connected = src.connected;
							dst.behindKnown = src.behindKnown;
							dst.behind = src.behind;
							dst.inferredBehind = src.inferredBehind;
							dst.fpsHint = src.fpsHint;
							dst.observedFps = src.observedFps;
							dst.name = peerNames[static_cast<size_t>(s)];
						}
						std::vector<ForGloryOnline::SlowPeerNoticeTracker::EmittedNotice> emitted;
						{
							std::lock_guard slk(g_slowNoticeMtx);
							emitted = g_slowNoticeTracker.Update(fin);
						}
						for (const auto& n : emitted)
						{
							cemuLog_log(LogType::Force, "[4GloryNet] {}",
								ForGloryOnline::SlowPeerNoticeTracker::FormatSlowNoticeLogLine(n));
							if (BrawlOnlineCore::IsAvailable() && g_coreInited)
								BrawlOnlineCore::ChatAddNotice(n.text);
						}
					}
				}
#endif
				const bool testDesync = g_testDesyncTrigger.exchange(false, std::memory_order_acq_rel);
				int32_t remoteDesyncAbortFrame = -1;
				int32_t remoteDesyncAbortSlot = -1;
				bool remoteDesyncAbort = false;
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode())
					remoteDesyncAbort = Rollback::GetLastWiiuNetRemoteDesyncAbort(remoteDesyncAbortFrame, remoteDesyncAbortSlot);
#endif
				const bool desyncNow = (netHud.desyncs > 0) || testDesync || remoteDesyncAbort;
				bool desyncLatchedNow = false;
				bool sendDesyncDigestNow = false;
				bool sendDesyncAbortNoticeNow = false;
				int32_t desyncDigestTargetFrame = -1;
				uint32_t desyncRecoveryCountSnap = 0u;
				{
					std::lock_guard lk(g_mtx);
					int32_t latchedFrame = static_cast<int32_t>(std::min<uint64_t>(Rollback::GetSimFrame(), 10000000u));
#if defined(ENABLE_4GLORY_PLUGIN)
					int32_t wiiuFrame = -1;
					if (IsForGloryMode() && Rollback::GetLastWiiuNetDesyncFrame(wiiuFrame) && wiiuFrame >= 0)
						latchedFrame = wiiuFrame;
					else if (remoteDesyncAbort && remoteDesyncAbortFrame >= 0)
						latchedFrame = remoteDesyncAbortFrame;
#endif
					// Flush any confirmed match-end candidate (including 300% Sudden Death 0-stock finishes)
					// before evaluating the post-KO desync fence so asymmetric autoSkipResults peers
					// never emit a false post-KO desync report (#449/#450).
					CommitConfirmedMatchResultIfReadyLocked(/*forceOnExit=*/false);
					// Keep post-KO desync suppression strict even for remoteDesyncAbort so a losing
					// opponent cannot spoof kSetupActionDesyncAbort after final-stock KO to void a win.
					const bool suppressPostKoDesync =
						!testDesync && IsMatchEndPostKoDesyncSuppressedLocked(latchedFrame);
					if (desyncNow && !suppressPostKoDesync && !g_desyncDetectedInGame)
					{
						g_desyncDetectedInGame = true;
						desyncLatchedNow = true;
						g_desyncCountdownFrames = 90;
						++g_desyncRecoveryCount;
						g_desyncTrack.hasDesyncFrame = true;
						g_desyncTrack.desyncFrame = static_cast<uint32_t>(std::max<int32_t>(0, latchedFrame));
						g_desyncTrack.diagSent = true;
						sendDesyncDigestNow = true;
						sendDesyncAbortNoticeNow = true;
						desyncDigestTargetFrame = latchedFrame;
						desyncRecoveryCountSnap = g_desyncRecoveryCount;
						cemuLog_log(LogType::Force, "[Smash4Online] In-game desync detected (frame={}, netDesyncs={}, remoteAbort={}, remoteSlot={}, test={}, recoveryCount={}) - displaying banner for 90 live frames",
							latchedFrame, static_cast<unsigned long long>(netHud.desyncs),
							remoteDesyncAbort ? 1 : 0, remoteDesyncAbortSlot,
							testDesync ? 1 : 0, g_desyncRecoveryCount);
					}
					if (g_desyncDetectedInGame && !isResimNow)
					{
						constexpr int kDesyncDiagRetryAtRemainingFrames = 75;
						if (g_desyncTrack.hasDesyncFrame && !g_desyncTrack.hasDigestMask &&
						    !g_desyncTrack.diagRetrySent && g_desyncCountdownFrames == kDesyncDiagRetryAtRemainingFrames)
						{
							g_desyncTrack.diagRetrySent = true;
							sendDesyncDigestNow = true;
							desyncDigestTargetFrame = static_cast<int32_t>(g_desyncTrack.desyncFrame);
						}
						if (ShouldBroadcastDesyncAbortAtCountdown(desyncLatchedNow, g_desyncCountdownFrames))
						{
							sendDesyncAbortNoticeNow = true;
							desyncDigestTargetFrame = g_desyncTrack.hasDesyncFrame
								? static_cast<int32_t>(g_desyncTrack.desyncFrame)
								: latchedFrame;
							desyncRecoveryCountSnap = g_desyncRecoveryCount;
						}
						if (StepAbortBannerCountdown(g_desyncCountdownFrames, /*isResimulating=*/false))
						{
							fireAbort = true;
							isDesyncAbort = true;
							abortReason = "in-game desync detected (90f banner elapsed)";
						}
					}
				}
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode() && g_desyncDetectedInGame)
				{
					// #303: Broadcast explicit kSetupActionDesyncAbort notice on latch + spaced intervals
					// during countdown (independent of local digest availability) so Peer B latches mutual
					// g_desyncDetectedInGame BEFORE disconnect and reports kind="desync" instead of opponent_left.
					if (sendDesyncAbortNoticeNow && desyncDigestTargetFrame >= 0)
					{
						std::array<uint8_t, Rollback::kDesyncAbortWireBytes> abortWire{};
						if (Rollback::EncodeDesyncAbortWire(
							    desyncDigestTargetFrame, desyncRecoveryCountSnap,
							    remoteDesyncAbort ? 1u : 0u, abortWire))
						{
							const int burstCount = desyncLatchedNow ? 2 : 1;
							for (int b = 0; b < burstCount; ++b)
							{
								(void)ForGloryOnline::CoreBackend::SendSetupAction(
									Rollback::kSetupActionDesyncAbort, 0xFFu, abortWire.data(), abortWire.size(), 0u);
							}
						}
					}
					if (sendDesyncDigestNow && desyncDigestTargetFrame >= 0)
					{
						Rollback::DesyncDigestV2Summary localDig{};
						bool haveLocal = false;
						ForGloryOnline::CoreBackend::TransportDesyncSnapshot snap{};
						if (ForGloryOnline::CoreBackend::CaptureTransportDesyncSnapshot(desyncDigestTargetFrame, snap) &&
						    snap.hasLocalDigest)
						{
							FillDigestSummaryFromTransportSnapshot(snap, localDig);
							haveLocal = true;
						}
						else
						{
							haveLocal = LookupLocalCrossplayDigest(desyncDigestTargetFrame, localDig);
						}
						if (haveLocal)
						{
							std::array<uint8_t, Rollback::kDesyncDigestV3WireBytes> wire{};
							if (Rollback::EncodeDesyncDigestV3Wire(localDig, wire))
							{
								(void)ForGloryOnline::CoreBackend::SendSetupAction(
									Rollback::kSetupActionDesyncDigestV2, 0xFFu, wire.data(), wire.size(), 0u);
							}
						}
					}
					if (desyncLatchedNow)
					{
						WriteDesyncReportSidecarForActiveMatch(/*isEnrichmentUpdate=*/false);
					}
					int32_t targetPeerSlot = -1;
					(void)Rollback::GetLastWiiuNetDesyncPeerSlot(targetPeerSlot);
					Rollback::DesyncDigestV2Summary remDig{};
					Rollback::DesyncDigestV2Summary locDig{};
					const bool haveRem = (targetPeerSlot >= 0)
						? Rollback::GetLastWiiuNetRemoteDesyncDigestForPeer(targetPeerSlot, remDig)
						: Rollback::GetLastWiiuNetRemoteDesyncDigest(remDig);
					if (haveRem)
					{
						bool haveLoc = false;
						ForGloryOnline::CoreBackend::TransportDesyncSnapshot snap{};
						if (ForGloryOnline::CoreBackend::CaptureTransportDesyncSnapshot(remDig.frame, snap) &&
						    snap.hasLocalDigest)
						{
							FillDigestSummaryFromTransportSnapshot(snap, locDig);
							haveLoc = true;
						}
						else
						{
							haveLoc = LookupLocalCrossplayDigest(remDig.frame, locDig);
						}
						if (haveLoc && locDig.frame == remDig.frame)
						{
							const uint32_t mask = Rollback::ComputeCrossplayDigestMismatchMask(locDig, remDig);
							bool logDiff = false;
							{
								std::lock_guard lk(g_mtx);
								if (!g_desyncTrack.hasDigestMask)
								{
									g_desyncTrack.hasDigestMask = true;
									g_desyncTrack.digestMismatchMask = mask;
									logDiff = true;
								}
							}
							if (logDiff)
							{
								std::string subSuffix;
								if (locDig.hasSubFields && remDig.hasSubFields)
								{
									std::string parts;
									for (uint8_t s = 0u; s < 8u; ++s)
									{
										if ((mask & (1u << (static_cast<uint32_t>(s) + 2u))) == 0u)
											continue;
										const uint8_t sm = Rollback::ComputeFighterSubFieldMismatchMask(locDig, remDig, s);
										const std::string flags = Rollback::FormatFighterSubFieldMismatchFlags(sm);
										if (!flags.empty())
										{
											if (!parts.empty())
												parts.push_back(' ');
											parts += "f" + std::to_string(static_cast<unsigned>(s)) + ":" + flags;
										}
									}
									if (!parts.empty())
										subSuffix = " sub=[" + parts + "]";
								}
								if (locDig.hasExtendedSlots && remDig.hasExtendedSlots && (mask & 0x3F0u) != 0u)
								{
									cemuLog_log(LogType::Force,
										"[Smash4Online] Desync CrossplayDigestV2 diff at frame={} peer={}: mask=0x{:x} (rng={} glob={} f0={} f1={} f2={} f3={} f4={} f5={} f6={} f7={}){}",
										remDig.frame, remDig.peerSlot, mask,
										(mask & 1u) ? 1 : 0, (mask & 2u) ? 1 : 0,
										(mask & 4u) ? 1 : 0, (mask & 8u) ? 1 : 0,
										(mask & 16u) ? 1 : 0, (mask & 32u) ? 1 : 0,
										(mask & 64u) ? 1 : 0, (mask & 128u) ? 1 : 0,
										(mask & 256u) ? 1 : 0, (mask & 512u) ? 1 : 0,
										subSuffix);
								}
								else
								{
									cemuLog_log(LogType::Force,
										"[Smash4Online] Desync CrossplayDigestV2 diff at frame={} peer={}: mask=0x{:x} (rng={} glob={} f0={} f1={} f2={} f3={}){}",
										remDig.frame, remDig.peerSlot, mask,
										(mask & 1u) ? 1 : 0, (mask & 2u) ? 1 : 0,
										(mask & 4u) ? 1 : 0, (mask & 8u) ? 1 : 0,
										(mask & 16u) ? 1 : 0, (mask & 32u) ? 1 : 0,
										subSuffix);
								}
								WriteDesyncReportSidecarForActiveMatch(/*isEnrichmentUpdate=*/true);
							}
						}
					}
				}
#else
				(void)desyncLatchedNow;
				(void)sendDesyncDigestNow;
				(void)sendDesyncAbortNoticeNow;
				(void)desyncDigestTargetFrame;
				(void)desyncRecoveryCountSnap;
				(void)remoteDesyncAbortFrame;
				(void)remoteDesyncAbortSlot;
#endif
				// Poll remote kSetupActionLrasAbort strictly AFTER local/remote desync latching &
				// countdown (so active or same-tick desync always completes its 90f banner and
				// CrossplayDigestV2 exchange), and BEFORE peerDisconnected (so non-Ranked remote
				// LRAS overrides race-arriving kDisconnect and preserves Unranked/Direct pairing).
				if (!fireAbort)
				{
#if defined(ENABLE_4GLORY_PLUGIN)
					const bool hasRemoteLrasNow = allowManualLras && IsForGloryMode() &&
						Rollback::GetLastWiiuNetRemoteLrasAbort(remoteLrasAbortFrame, remoteLrasAbortSlot);
					if (hasRemoteLrasNow)
					{
						std::lock_guard lk(g_mtx);
						const auto dec = ResolveRemoteLrasPollDecision(
							rankedMode, g_desyncDetectedInGame, true, g_peerDisconnectedLatched);
						if (dec.fireRemoteLras)
						{
							fireAbort = true;
							isLocalLrasAbort = true;
							isRemoteLrasAbort = true;
							abortReason = "remote peer LRAS";
							g_remoteLrasAbortLatched = true;
							if (dec.clearPeerDisconnectedLatch)
							{
								g_peerDisconnectedLatched = false;
								g_midMatchPeerDisconnectedThisGame = false;
								g_disconnectCountdownFrames = 0;
							}
							if (g_lrasAbortSimFrame < 0 && remoteLrasAbortFrame >= 0)
								g_lrasAbortSimFrame = remoteLrasAbortFrame;
						}
					}
#endif
				}
				if (!fireAbort)
				{
					const bool disc = netHud.peerDisconnected || (netHud.stallMs > 5000);
					std::lock_guard lk(g_mtx);
					if (!g_desyncDetectedInGame && disc && !g_peerDisconnectedLatched)
					{
						g_peerDisconnectedLatched = true;
						g_midMatchPeerDisconnectedThisGame = true;
						g_disconnectCountdownFrames = 90;
						cemuLog_log(LogType::Force, "[Smash4Online] Opponent disconnected (peerDisc={}, stallMs={}) - displaying banner for 90 live frames",
							netHud.peerDisconnected ? 1 : 0, netHud.stallMs);
					}
					if (!g_desyncDetectedInGame && g_peerDisconnectedLatched && !isResimNow)
					{
						if (StepAbortBannerCountdown(g_disconnectCountdownFrames, /*isResimulating=*/false))
						{
							fireAbort = true;
							isPeerDiscAbort = true;
							abortReason = "opponent disconnect timeout (90f banner elapsed)";
						}
					}
				}
			}

			if (fireAbort)
			{
				// #303: Normalize abort classification before logging/disconnect so latched mutual
				// desync ALWAYS wins over peer disconnect, and send a final desync-abort burst
				// BEFORE tearing down the live transport.
				int32_t finalDesyncFrame = -1;
				uint32_t finalDesyncRec = 0u;
				int32_t finalLrasFrame = -1;
				{
					std::lock_guard lk(g_mtx);
					if (isRemoteLrasAbort && ShouldAcceptRemoteLrasAbortForMatch(rankedMode, g_desyncDetectedInGame))
					{
						g_remoteLrasAbortLatched = true;
						g_peerDisconnectedLatched = false;
						g_midMatchPeerDisconnectedThisGame = false;
						g_disconnectCountdownFrames = 0;
						if (g_lrasAbortSimFrame < 0 && remoteLrasAbortFrame >= 0)
							g_lrasAbortSimFrame = remoteLrasAbortFrame;
					}
					const auto cls = ResolveAbortClassification(
						isDesyncAbort, g_desyncDetectedInGame,
						isPeerDiscAbort, g_peerDisconnectedLatched, isLocalLrasAbort);
					isDesyncAbort = cls.isDesyncAbort;
					isPeerDiscAbort = cls.isPeerDiscAbort;
					isLocalLrasAbort = cls.isLocalLrasAbort;
					if (isDesyncAbort)
					{
						finalDesyncFrame = g_desyncTrack.hasDesyncFrame
							? static_cast<int32_t>(g_desyncTrack.desyncFrame)
							: static_cast<int32_t>(std::min<uint64_t>(Rollback::GetSimFrame(), 10000000u));
						finalDesyncRec = g_desyncRecoveryCount;
					}
					else if (isLocalLrasAbort && !isPeerDiscAbort)
					{
						if (g_lrasAbortSimFrame < 0)
						{
							g_lrasAbortSimFrame = static_cast<int32_t>(
								std::min<uint64_t>(Rollback::GetSimFrame(), 10000000u));
						}
						if (allowManualLras && !isRemoteLrasAbort)
							finalLrasFrame = g_lrasAbortSimFrame;
					}
				}
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode() && isDesyncAbort && finalDesyncFrame >= 0)
				{
					std::array<uint8_t, Rollback::kDesyncAbortWireBytes> abortWire{};
					if (Rollback::EncodeDesyncAbortWire(finalDesyncFrame, finalDesyncRec, 2u, abortWire))
					{
						for (int b = 0; b < 2; ++b)
						{
							(void)ForGloryOnline::CoreBackend::SendSetupAction(
								Rollback::kSetupActionDesyncAbort, 0xFFu, abortWire.data(), abortWire.size(), 0u);
						}
					}
				}
				else if (IsForGloryMode() && startNet && allowManualLras &&
				         isLocalLrasAbort && !isPeerDiscAbort && !isRemoteLrasAbort && finalLrasFrame >= 0)
				{
					std::array<uint8_t, Rollback::kLrasAbortWireBytes> lrasWire{};
					if (Rollback::EncodeLrasAbortWire(finalLrasFrame, 0u, lrasWire))
					{
						for (int b = 0; b < 3; ++b)
						{
							(void)ForGloryOnline::CoreBackend::SendSetupAction(
								Rollback::kSetupActionLrasAbort, 0xFFu, lrasWire.data(), lrasWire.size(), 0u);
						}
					}
				}
#else
				(void)finalLrasFrame;
				(void)remoteLrasAbortSlot;
#endif
				cemuLog_log(LogType::Force, "[Smash4Online] Clean match abort triggered ({}) - setting MeleePause abort flags & returning to CSS",
					abortReason ? abortReason : "abort");
				{
					const char* reasonTag = isDesyncAbort ? "desync" : (isPeerDiscAbort ? "peer_disconnect" : (isLocalLrasAbort ? "lras" : "abort"));
					const std::string fields =
						std::string("{\"reason\":") + ForGloryOnline::Hygiene::JsonEscapeString(reasonTag) +
						",\"detail\":" + ForGloryOnline::Hygiene::JsonEscapeString(abortReason ? abortReason : "abort") + "}";
					ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
						"quit_reason",
						bootFrame,
						GetCurrentSceneName(),
						ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
						StateToString(curState),
						fields);
				}
				g_abortingToCss.store(true, std::memory_order_release);
				g_loggedUnpausedAbort.store(false, std::memory_order_release);
				g_loggedLrasFadeAbort.store(false, std::memory_order_release);
				g_pendingMeleeAbortFlags.store(true, std::memory_order_release);
				const uint32_t bc = g_battleCtrlThis.load(std::memory_order_acquire);
				if (bc >= 0x10000000u)
					ApplyMeleeAbortFlags(bc);
				bool replayStage = false;
				uint16_t curStageId = 1u;
				uint8_t curStageForm = 0u;
				bool rankedNow = false;
				bool inRoomAbortNow = false;
				bool mockAbortNow = false;
				uint8_t abortActiveCount = 0u;
				MatchSetup abortSetupSnap{};
				uint32_t gameNumNow = 1u;
				uint32_t recCount = 0u;
				uint8_t localSlotNow = 0u;
				const auto netHudAbort = Rollback::GetNetHudMetrics();
				const uint64_t simFrameNow = Rollback::GetSimFrame();
				{
					std::lock_guard lk(g_mtx);
					const auto cls = ResolveAbortClassification(
						isDesyncAbort, g_desyncDetectedInGame,
						isPeerDiscAbort, g_peerDisconnectedLatched, isLocalLrasAbort);
					isDesyncAbort = cls.isDesyncAbort;
					isPeerDiscAbort = cls.isPeerDiscAbort;
					isLocalLrasAbort = cls.isLocalLrasAbort;
					g_activeSetup.saltyRunback = false;
					g_pendingSaltyRunback = false;
					curStageId = g_activeSetup.stageId;
					curStageForm = (g_activeSetup.stageForm != 0u) ? 1u : 0u;
					rankedNow = g_activeSetup.rankedMode;
					inRoomAbortNow = g_inRoomSessionMode;
					mockAbortNow = g_mockRoomActive;
					abortSetupSnap = g_activeSetup;
					for (int s = 0; s < 4; ++s)
						if (g_activeSetup.players[s].active)
							++abortActiveCount;
					gameNumNow = std::max<uint32_t>(1u, g_activeGameNumber);
					recCount = g_desyncRecoveryCount;
					localSlotNow = static_cast<uint8_t>(std::clamp(g_activeHandover.localSlot, 0, 7));
					const bool stageSetupActiveNow =
						(BrawlOnlineCore::IsAvailable() && g_coreInited) && BrawlOnlineCore::StageSetupIsActive();
					replayStage = ShouldReplayStageOnDesync(
						isDesyncAbort, rankedNow, g_inRoomSessionMode,
						g_roomRules.bestOf, stageSetupActiveNow, recCount,
						simFrameNow, netHudAbort.rollbacksTriggered);
					if (replayStage)
					{
						g_desyncTrack.replayPending = true;
						g_desyncTrack.replayStageForm = curStageForm;
						g_pendingBo3NextGame = true;
						g_pendingClearHandoverOnReturn = false;
					}
					else
					{
						g_desyncTrack.replayPending = false;
						g_pendingBo3NextGame = false;
						g_pendingClearHandoverOnReturn = true;
					}
					g_pendingReturnToCss = true;
					g_abortReturnDeadlineFrame = bootFrame + kAbortReturnFallbackDeadlineFrames;
				}
				if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				{
					if (isDesyncAbort && replayStage)
					{
						BrawlOnlineCore::StageSetupOnGameDesyncRestart(curStageId, curStageForm);
					}
					else if (rankedNow && (isDesyncAbort || isPeerDiscAbort || isLocalLrasAbort))
					{
						const uint32_t simFramesNow = static_cast<uint32_t>(Rollback::GetSimFrame());
						cemuLog_log(LogType::Force, "[Smash4Online] Dispatching RankedOnMatchAbort (desync={} peerDisc={} lras={} simFrames={} localSlot={})",
							isDesyncAbort ? 1 : 0, isPeerDiscAbort ? 1 : 0, isLocalLrasAbort ? 1 : 0,
							simFramesNow, static_cast<unsigned>(localSlotNow));
						BrawlOnlineCore::RankedOnMatchAbort(
							isDesyncAbort, isPeerDiscAbort, isLocalLrasAbort,
							false, gameNumNow, curStageId,
							simFramesNow, recCount, localSlotNow);
					}
					else if (inRoomAbortNow && !mockAbortNow && (isDesyncAbort || isPeerDiscAbort || isLocalLrasAbort))
					{
						uint8_t forfeiterMask = 0u;
						if (isPeerDiscAbort && abortActiveCount == 2u && localSlotNow < 2u)
							forfeiterMask = static_cast<uint8_t>(1u << (1u - localSlotNow));
						const std::array<uint8_t, 4> noRanks{ 0xFFu, 0xFFu, 0xFFu, 0xFFu };
						const auto rotAbort = ResolveRoomRotationMatchOutcome(
							abortSetupSnap.teamBattle,
							abortSetupSnap.players,
							0xFFu,
							0xFFu,
							false,
							!isPeerDiscAbort,
							isPeerDiscAbort,
							forfeiterMask,
							noRanks);
						BrawlOnlineCore::RoomReportMatchOutcome(
							rotAbort.outcomeKind,
							rotAbort.winnerMask,
							rotAbort.forfeiterMask,
							rotAbort.winnerTeam,
							rotAbort.placements);
					}
				}
			}
		}

		// Safety fallback: if LRAS/disconnect abort hasn't reached CSS within 180 frames, force scene replace!
		// Stays armed whenever (ReturningToCss || g_inMeleeScene) && g_abortingToCss so no transition can disarm it.
		if (ShouldArmAbortReturnFallback(GetMatchLifecyclePhase(),
		                                 g_inMeleeScene.load(std::memory_order_acquire),
		                                 g_abortingToCss.load(std::memory_order_acquire)))
		{
			bool deferringIntro = false;
			if (g_pendingMeleeAbortFlags.load(std::memory_order_acquire))
			{
				bool firstLog = false;
				deferringIntro = g_meleeIntroAbortGate.StepPendingAbortHostTick(firstLog);
				if (firstLog)
				{
					cemuLog_log(LogType::Force,
						"[Smash4Online] Deferring MeleePause abort flags while MeleeScene::State_IntroWait completes");
				}
			}
			bool forceReplace = false;
			{
				std::lock_guard lk(g_mtx);
				if (deferringIntro && g_abortReturnDeadlineFrame > 0)
				{
					// INVARIANT-TIMING(keep full 180f native teardown budget after State_IntroWait exits into State_Battle)
					const uint64_t extended = bootFrame + kAbortReturnFallbackDeadlineFrames;
					if (extended > g_abortReturnDeadlineFrame)
						g_abortReturnDeadlineFrame = extended;
				}
				else if (g_abortReturnDeadlineFrame > 0 && bootFrame >= g_abortReturnDeadlineFrame)
				{
					g_abortReturnDeadlineFrame = 0;
					forceReplace = true;
				}
			}
			if (forceReplace)
			{
				cemuLog_log(LogType::Force, "[Smash4Online] Abort return fallback: forcing scene replace to MeleeLocalSequenceScene");
				ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
			}
		}

		// 2. Automated self-test driver (CEMU_SMASH4_GP_TEST=1):
		//    Game 1 -> BaseSnapshot restore -> LaunchMelee -> OnSimStart -> 60f hash ->
		//    Game 2 (Salty Runback) -> BaseSnapshot restore -> identical MatchSetup -> 60f hash == Game 1 hash!
		if (g_selfTest.enabled)
		{
			if (g_selfTest.stage == 0 && g_state.load(std::memory_order_relaxed) == State::LocalCssIdle && Rollback::HasBaseSnapshot())
			{
				g_selfTest.stage = 1;
				cemuLog_log(LogType::Force, "[Smash4OnlineTest] Stage 1: Launching Game 1 via BaseSnapshot restore + LaunchMelee");
				RequestMatchLaunch(BuildSelfTestSetup());
			}
			else if (g_selfTest.stage == 2 && g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
			{
				const uint64_t simF = Rollback::GetSimFrame();
				const uint64_t liveFrame = ReadBE32(kVaLiveMatchFrame);
				if (simF > 0 && (simF % 30 == 0))
					cemuLog_log(LogType::Force, "[Smash4OnlineTest] Game 1 progress: simFrame={} liveFrame={}", simF, liveFrame);
				if (simF >= 90)
				{
					g_selfTest.game1HashAt60 = Rollback::GetCurrentMatchRamHash();
					cemuLog_log(LogType::Force, "[Smash4OnlineTest] Game 1 reached simFrame={} (liveFrame={}) RAM hash=0x{:016x} - triggering Salty Runback (Game 2)",
						simF, liveFrame, g_selfTest.game1HashAt60);
					g_selfTest.stage = 3;
					RequestMatchLaunch(BuildSelfTestSetup());
				}
			}
			else if (g_selfTest.stage == 4 && g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
			{
				const uint64_t simF = Rollback::GetSimFrame();
				const uint64_t liveFrame = ReadBE32(kVaLiveMatchFrame);
				if (simF > 0 && (simF % 30 == 0))
					cemuLog_log(LogType::Force, "[Smash4OnlineTest] Game 2 progress: simFrame={} liveFrame={}", simF, liveFrame);
				if (simF >= 90)
				{
					g_selfTest.game2HashAt60 = Rollback::GetCurrentMatchRamHash();
					const bool exactMatch = (g_selfTest.game1HashAt60 == g_selfTest.game2HashAt60);
					cemuLog_log(LogType::Force, "[Smash4OnlineTest] COMPLETE: Game 1 hash=0x{:016x} vs Game 2 hash=0x{:016x} -> {}!",
						g_selfTest.game1HashAt60, g_selfTest.game2HashAt60,
						exactMatch ? "BIT-EXACT MATCH (0 DRIFT ACROSS SALTY RUNBACK)" : "MISMATCH");
					g_selfTest.stage = 5;
					Rollback::DisengageGameplayMatchRollback();
					TransitionPhase(MatchLifecyclePhase::CssInteractive);
					if (const char* ae = std::getenv("CEMU_ROLLBACK_TEST_AUTOEXIT"); ae && ae[0] && ae[0] != '0')
					{
						cemuLog_waitForFlush();
						std::_Exit(exactMatch ? 0 : 1);
					}
				}
			}
		}

		// 2b. Live Spectate (--spectate / FORGLORY_SPECTATE) & In-Process RoomWatch (Phase A2)
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode() && !LaunchSettings::IsForGloryOfflineOnlyLaunch() &&
		    !Smash4Spectate::IsStandaloneCliMode() &&
		    BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			bool inRoomNow = false;
			bool hasHandoverNow = false;
			{
				std::lock_guard lk(g_mtx);
				inRoomNow = g_inRoomSessionMode;
				hasHandoverNow = g_hasActiveHandover;
			}
			const auto rmNow = inRoomNow ? GetEffectiveRoomSnapshot() : BrawlOnlineCore::RoomSnapshot{};
			const int ls = rmNow.localSlot;
			const bool validLs = rmNow.inRoom && ls >= 0 && ls < static_cast<int>(rmNow.slots.size());
			const bool localSittingOutNow = validLs && rmNow.slots[static_cast<size_t>(ls)].sittingOut;
			const bool localWatchingNow = validLs && rmNow.slots[static_cast<size_t>(ls)].watching;
			const bool localInGameNow = validLs && rmNow.slots[static_cast<size_t>(ls)].inGame;
			bool anyPeerInGameNow = false;
			if (rmNow.inRoom)
			{
				for (size_t i = 0u; i < rmNow.slots.size(); ++i)
				{
					if (static_cast<int>(i) == ls)
						continue;
					if (rmNow.slots[i].occupied && rmNow.slots[i].inGame)
					{
						anyPeerInGameNow = true;
						break;
					}
				}
			}
			if (Smash4Spectate::IsRoomWatchMode())
			{
				Smash4Spectate::NotifyRoomWatchRoomState(
					inRoomNow && rmNow.inRoom,
					localSittingOutNow,
					localWatchingNow,
					localInGameNow,
					anyPeerInGameNow);
			}
			else
			{
				smash4_online::RoomWatchOfferInputs pollIn{};
				pollIn.in_room = inRoomNow && rmNow.inRoom;
				pollIn.base_snapshot_ready = Rollback::HasBaseSnapshot();
				pollIn.local_sitting_out = localSittingOutNow;
				pollIn.local_in_game = localInGameNow;
				pollIn.local_watching = localWatchingNow;
				pollIn.any_peer_in_game = anyPeerInGameNow;
				pollIn.in_active_match_flow = (curPhase != MatchLifecyclePhase::CssInteractive) || hasHandoverNow;
				pollIn.standalone_spectate_active = false;
				ForGloryOnline::CoreBackend::PollRoomWatchAvailability(
					rmNow.code,
					smash4_online::should_poll_room_watch_availability(pollIn));
			}
		}
#endif
		Smash4Spectate::OnFrameBoundary(coreIndex);

		// 2c. Clean In-Process RoomWatch -> Room CSS Re-Sync (single atomic choke point on g_idleLoopFiber[0]).
		{
			std::string rwExitNotice;
			if (Smash4Spectate::ConsumePendingRoomWatchExit(&rwExitNotice))
			{
				const bool hadLeftCss =
					Smash4Spectate::HasRoomWatchLeftCss() ||
					g_inMeleeScene.load(std::memory_order_acquire) ||
					(curPhase == MatchLifecyclePhase::LaunchingMatch) ||
					(curPhase == MatchLifecyclePhase::InMatchActive) ||
					(curPhase == MatchLifecyclePhase::MatchEndedPendingExit);
				Smash4Spectate::RegisterRoomWatchPumpCallback(nullptr);
				Smash4Spectate::StopRoomWatch();
				(void)RoomSetWatching(false);
				Rollback::SetSpectatePlayback(false, 0u, 0u, {});
				Rollback::SetPreFrameZeroRollbackIsolationActive(false);
				g_pendingForceLaunchGuest.store(false, std::memory_order_release);
				g_abortingToCss.store(false, std::memory_order_release);
				g_pendingMeleeAbortFlags.store(false, std::memory_order_release);
				g_pendingResultsNetDetach.store(false, std::memory_order_release);
				g_meleeIntroAbortGate.Reset();
				g_inMeleeScene.store(false, std::memory_order_release);
				g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
				{
					std::lock_guard lk(g_mtx);
					g_pendingLaunch = false;
					g_pendingSaltyRunback = false;
					g_pendingOnSimStartEngage = false;
					g_pendingReturnToCss = false;
					g_roomLocalReady = false;
					g_onlineCssLock = false;
					g_roomBarFocused = false;
				}
				const bool restoreAttempted = hadLeftCss && Rollback::HasBaseSnapshot();
				const bool restoredBase = restoreAttempted && RestoreBaseSnapshotPreservingSaveData(coreIndex);
				bool inRoomSessionSnap = false;
				bool baseCssBuiltForRoomSnap = false;
				{
					std::lock_guard lk(g_mtx);
					inRoomSessionSnap = g_inRoomSessionMode;
					baseCssBuiltForRoomSnap = g_baseSnapshotCssBuiltForRoom;
				}
				const RoomWatchExitPostRestorePlan rwPlan = ResolveRoomWatchExitPostRestorePlan(
					hadLeftCss,
					restoreAttempted,
					restoredBase,
					Rollback::IsActive(),
					inRoomSessionSnap,
					baseCssBuiltForRoomSnap);
				// Disengage gameplay rollback AFTER RestoreBaseSnapshotPreservingSaveData (and on
				// any failed/skipped restore path) because Rollback::RestoreBaseSnapshot()
				// unconditionally sets g_active = true + SetSingleThreadSchedulerBypass.
				if (rwPlan.disengageRollbackAfterRestore)
					Rollback::DisengageGameplayMatchRollback(/*preserveTransport=*/false);
				if (rwPlan.stopMatchDriveKeepAwake)
					StopMatchDriveKeepAwake();
				if (restoredBase)
				{
					WriteBE32(kVaGlobalModeId, 0x01u);
					RestoreMeleeBattleModeInGuest(/*onlyIfWaitingRoomMode=*/false);
					const auto rmAfterRestore = inRoomSessionSnap ? GetEffectiveRoomSnapshot() : BrawlOnlineCore::RoomSnapshot{};
					int lastRoomSlotSnap = -1;
					{
						std::lock_guard lk(g_mtx);
						lastRoomSlotSnap = g_lastRoomLocalSlot;
					}
					const int restorePadSlot = ResolveRoomWatchExitRestoreSlot(
						inRoomSessionSnap, rmAfterRestore.inRoom, rmAfterRestore.localSlot, lastRoomSlotSnap);
					const bool restoreSlotSittingOrWatching =
						inRoomSessionSnap && rmAfterRestore.inRoom &&
						restorePadSlot >= 0 && restorePadSlot < static_cast<int>(rmAfterRestore.slots.size()) &&
						(rmAfterRestore.slots[static_cast<size_t>(restorePadSlot)].sittingOut ||
						 rmAfterRestore.slots[static_cast<size_t>(restorePadSlot)].watching);
					const bool restoreSlotHuman =
						(restorePadSlot >= 0 && restorePadSlot < 4) &&
						!restoreSlotSittingOrWatching &&
						memory_isAddressRangeAccessible(
							kVaCssSelectionBlock + static_cast<uint32_t>(restorePadSlot) * kCssSlotStride + 0x18u + 0x06u, 1u) &&
						(ReadU8(kVaCssSelectionBlock + static_cast<uint32_t>(restorePadSlot) * kCssSlotStride + 0x18u + 0x06u) == 2u);
					WriteCssPadSlotsToGuest(restorePadSlot, restoreSlotHuman);
					const PracticeExitCssState exitCss = ResolvePracticeExitCssState();
					const int restoreTagSlot = (restorePadSlot >= 0 && restorePadSlot < 4) ? restorePadSlot : -1;
					{
						std::lock_guard lk(g_mtx);
						if (g_baseSnapshotSeqSceneThis >= 0x10000000u)
							g_seqSceneThis = g_baseSnapshotSeqSceneThis;
						if (g_baseSnapshotSceneMgrThis >= 0x01000000u)
							g_sceneMgrThis = g_baseSnapshotSceneMgrThis;
						g_cssSceneThis = g_baseSnapshotCssSceneThis;
						g_cssBuiltForRoom = g_baseSnapshotCssBuiltForRoom;
						g_onlineCssSession = true;
						g_onCssLive = rwPlan.onCssLiveAfterRestore;
						g_cssExitingToMenu = false;
						g_cssEntryLifecycle.OnCssPush(Rollback::GetBootSwapCount());
						if (rwPlan.markCssEntryLive)
							g_cssEntryLifecycle.OnCssUpdateLive(1u);
						g_onlineCssLock = false;
						g_roomLocalReady = false;
						g_localCoinPlaced = exitCss.localCoinPlaced;
						g_localLiveFighterId = exitCss.localLiveFighterId;
						g_localLiveCostumeId = exitCss.localLiveCostumeId;
						g_pendingLocalCommit = exitCss.pendingLocalCommit;
						g_cssUpdateFrame = 0u;
						g_cssMsbtRefreshPending = true;
						g_currentScene = "CharacterSelectNormalScene";
						g_cssCoinEntrySnapPending = true;
						ClearCssLumenWidgetCachesAndPickerLocked();
						g_cssLastPanelClosedMask = 0xFFu;
						g_cssLastPanelOccMask = 0xFFu;
						g_cssLastPanelHidePromptMask = 0xFFu;
						g_cssLastPanelWinVisMask = 0xFFu;
						g_cssLast1v1HideP2 = -1;
						g_cssLastRoomLockSig = 0u;
						g_lastCommittedPanel.fill({});
						g_lastPanelNameText.fill({});
						g_lastPanelStatusText.fill({});
						g_cssCoinPosSync.ResetAll();
						g_localOnlinePadState.InvalidateAppliedCssCursorEpoch();
						if (rwPlan.resetRoomSlotTransitionOnRestore)
						{
							g_lastRoomLocalSlot = -1;
							g_roomSlotTransitionFrame = 0;
						}
						if (rwPlan.needCssModeRebuild)
						{
							g_cssAutoJoinedThisEntry = false;
							g_panelP1McForced = false;
							g_cssBoundLumenTexts.clear();
							g_cssReadyBannerShown = false;
						}
					}
					g_restoredNameTagThisCssVisit.store(false, std::memory_order_release);
					g_restoredPortColorThisCssVisit.store(false, std::memory_order_release);
					g_cssVisitMiiRestore.Reset();
					if (rwPlan.restoreNameTagNow && restoreTagSlot >= 0)
						(void)RestoreRememberedNameTagToCssSlot(restoreTagSlot);
				}
				else
				{
					std::lock_guard lk(g_mtx);
					if (rwPlan.armCssSceneReplace)
					{
						g_onCssLive = false;
						g_cssAutoJoinedThisEntry = false;
						g_lastRoomLocalSlot = -1;
						g_roomSlotTransitionFrame = 0;
						g_panelP1McForced = false;
						g_cssBoundLumenTexts.clear();
						g_cssReadyBannerShown = false;
					}
					g_onlineCssLock = false;
					g_roomLocalReady = false;
					g_cssMsbtRefreshPending = true;
					g_cssCoinEntrySnapPending = true;
					g_lastCommittedPanel.fill({});
					g_lastPanelNameText.fill({});
					g_lastPanelStatusText.fill({});
				}
				ClearBootJoinCurtain();
				ClearMatchLaunchTransitionCurtain();
				TransitionPhase(MatchLifecyclePhase::CssInteractive, ExitDisposition::None);
				BumpFilterSnapEpoch();
				UpdateOnlineCssMsbtOverrides();
				if (rwPlan.armCssSceneReplace)
					ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
				if (!rwExitNotice.empty())
					SetRoomRulesToast(rwExitNotice, 4);
				cemuLog_log(LogType::Force, "[Smash4Online] Exited in-process RoomWatch -> seamlessly re-synced to Room CSS (restoredBase={}, rebuildCss={}, rollbackActive={})",
					restoredBase ? 1 : 0, rwPlan.needCssModeRebuild ? 1 : 0, Rollback::IsActive() ? 1 : 0);
				return;
			}
		}

		// 3. Process pending Match Launch (or Salty Runback) via atomic BaseSnapshot restore!
		bool doLaunch = false;
		bool isSaltyRunbackLaunch = false;
		uint32_t nextGameNum = 1u;
		MatchSetup nextSetup{};
		{
			std::lock_guard lk(g_mtx);
			if (g_pendingLaunch)
			{
				g_pendingLaunch = false;
				nextSetup = g_queuedSetup;
				doLaunch = true;
			}
			else if (g_pendingSaltyRunback)
			{
				g_pendingSaltyRunback = false;
				g_activeSetup.matchSeed += 0x9E3779B97F4A7C15ULL;
				nextGameNum = g_activeGameNumber + 1u;
				++g_saltyRunbackCount;
				if (g_randomPickMask != 0u)
				{
					RestoreRandomPicksForRematch(g_activeSetup, g_randomPickMask, g_randomCostumePrefMask, &g_randomSlotWireBytes);
					std::string srRandomTag;
					uint32_t srRandomCounter = 0u;
					BuildSaltyRunbackRandomResolveContext(
						g_activeSetup.startNetSession,
						g_activeMatchId,
						g_offlineLaunchRandomSessionId,
						g_activeGameNumber,
						g_saltyRunbackCount,
						g_inRoomSessionMode,
						g_roomMatchSeq,
						NormalizeRoomBestOf(g_roomRules.bestOf),
						srRandomTag,
						srRandomCounter);
					ResolveRandomFighters(g_activeSetup, srRandomTag, srRandomCounter);
					ResolveColorClashes(g_activeSetup, g_activeSetup.teamBattle);
				}
				nextSetup = g_activeSetup;
				doLaunch = true;
				isSaltyRunbackLaunch = true;
			}
			if (doLaunch)
			{
				// Disarm live CSS polling BEFORE RestoreBaseSnapshot rewinds guest RAM
				// appState+0xB58+1 back to 120 ("No Name") so no concurrent thread can
				// observe BaseSnapshot RAM while g_onCssLive / restored latches are true.
				g_onCssLive = false;
				g_cssUpdateFrame = 0u;
				g_restoredNameTagThisCssVisit.store(false, std::memory_order_release);
				g_restoredPortColorThisCssVisit.store(false, std::memory_order_release);
				g_cssVisitMiiRestore.Reset();
			}
		}
		if (doLaunch)
		{
#if defined(ENABLE_4GLORY_PLUGIN)
			if (isSaltyRunbackLaunch && IsForGloryMode() && nextSetup.startNetSession)
			{
				EmitPostMatchTelemetryOnce(/*preMatchTimedOut=*/false);
				PublishRollbackSlotPadTypesFromSetup(nextSetup);
				const auto nextSlotPadTypes = ExtractSlotPadTypesFromSetup(nextSetup);
				const uint8_t nextGcMask = g_gcSlotMask.load(std::memory_order_acquire);
				(void)ForGloryOnline::CoreBackend::ResetWiiuNetForNextMatch(
					nextGameNum, nextSetup.matchSeed, true, &nextSlotPadTypes, nextGcMask);
			}
#endif
			ArmMatchLaunchTransitionCurtain();
			if (RestoreBaseSnapshotPreservingSaveData(coreIndex))
			{
				int launchLocalSlot = 0;
				{
					std::lock_guard lk(g_mtx);
					if (g_baseSnapshotSeqSceneThis >= 0x10000000u)
						g_seqSceneThis = g_baseSnapshotSeqSceneThis;
					if (g_baseSnapshotSceneMgrThis >= 0x01000000u)
						g_sceneMgrThis = g_baseSnapshotSceneMgrThis;
					g_cssSceneThis = g_baseSnapshotCssSceneThis;
					g_cssBuiltForRoom = g_baseSnapshotCssBuiltForRoom;
					g_onCssLive = false;
					g_cssUpdateFrame = 0u;
					ClearCssLumenWidgetCachesAndPickerLocked();
					g_cssLastPanelClosedMask = 0xFFu;
					g_activeSetup = nextSetup;
					if (g_hasActiveHandover && g_activeHandover.localSlot >= 0 && g_activeHandover.localSlot < 8)
						launchLocalSlot = g_activeHandover.localSlot;
					g_activeMatchSeedAtomic.store(nextSetup.matchSeed, std::memory_order_release);
					g_desyncDetectedInGame = false;
					g_desyncCountdownFrames = 0;
					g_desyncTrack.ResetPerGameDiagnostics();
					g_preFrame0Forensics = {};
					g_prevLocalNetPlus = false;
					g_pendingOnSimStartEngage = false;
					g_unpausedTickCount = 0;
					g_pendingReturnToCss = false;
				}
				g_onSimStartReached.store(false, std::memory_order_release);
				g_preFrame0StageUpdateTicks.store(0u, std::memory_order_release);
				g_preFrame0LaunchSync.ResetForLaunch();
				g_mainLoopStepClampLogCount.store(0u, std::memory_order_release);
				{
					uint8_t launchHumanMask = 0u;
					for (uint32_t s = 0u; s < 8u; ++s)
					{
						if (nextSetup.players[s].active && !nextSetup.players[s].isCpu)
							launchHumanMask |= static_cast<uint8_t>(1u << s);
					}
					if (launchHumanMask != 0u)
						g_activeHumanSlotMask.store(launchHumanMask, std::memory_order_release);
					const auto activeSrc = static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire));
					Rollback::SetActiveMappedShoulderRouting(
						ResolveMatchLaunchMappedShoulderRouting(nextSetup, launchLocalSlot, IsForGloryMode(), activeSrc));
				}
				// P0-4: Arm deterministic pre-Frame-0 HPAD/KPAD/VPAD topology isolation BEFORE
				// MeleeScene loads or CompleteHandshake flips IsNetConnected() across live netplay,
				// deterministic replay playback, and live spectate.
				Rollback::SetPreFrameZeroRollbackIsolationActive(
					nextSetup.startNetSession || Rollback::IsReplayPlaybackActive() || Smash4Spectate::IsEnabled());
#if defined(ENABLE_4GLORY_PLUGIN)
				ResetLocalCrossplayDigestCache();
				Rollback::ResetLastWiiuNetDesyncDiagnostics();
				// P0-3: Defense-in-depth stamp of final post-S4CP / post-S4SS / SaltyRunback / DesyncReplay
				// ComputeMatchSetupKey into WiiuNet local_app_blob so any mismatch aborts in handshake!
				if (IsForGloryMode() && nextSetup.startNetSession)
				{
					const uint8_t gcMaskNow = g_gcSlotMask.load(std::memory_order_acquire);
					(void)StampLocalHandshakeSetupKeyBlobForLaunch(nextSetup, launchLocalSlot, gcMaskNow);
				}
#endif
				g_restoredNameTagThisCssVisit.store(false, std::memory_order_release);
				g_restoredPortColorThisCssVisit.store(false, std::memory_order_release);
				g_cssVisitMiiRestore.Reset();
				g_inNativeRuleFlow.store(false, std::memory_order_release);
				g_pendingEnterStageSelect.store(false, std::memory_order_release);
				g_abortingToCss.store(false, std::memory_order_release);
				g_pendingMeleeAbortFlags.store(false, std::memory_order_release);
				g_pendingResultsNetDetach.store(false, std::memory_order_release);
				g_loggedUnpausedAbort.store(false, std::memory_order_release);
				g_pendingForceLaunchGuest.store(true, std::memory_order_release);
				TransitionPhase(MatchLifecyclePhase::LaunchingMatch);
				if (g_selfTest.enabled)
				{
					const uint64_t prThr = coreinit::Rollback_HashThreads();
					if (g_selfTest.stage == 1)
						g_selfTest.game1ThrPostRestore = prThr;
					else if (g_selfTest.stage == 3)
						cemuLog_log(LogType::Force, "[Smash4OnlineTest] Post-RestoreBaseSnapshot: thr=0x{:016x} (g1=0x{:016x}) {}",
							prThr, g_selfTest.game1ThrPostRestore, prThr == g_selfTest.game1ThrPostRestore ? "EXACT" : "DIFF!");
				}
				cemuLog_log(LogType::Force, "[Smash4Online] BaseSnapshot restored - armed guest LaunchMelee transition (stage={}, seed=0x{:016x})",
					nextSetup.stageId, nextSetup.matchSeed);
			}
			else
			{
				ClearBootJoinCurtain();
			}
			return;
		}

		// 4. Process BattleScene::OnSimStart -> Engage Frame-0 Gameplay Rollback!
		bool doEngage = false;
		bool startNet = false;
		{
			std::lock_guard lk(g_mtx);
			if (g_pendingOnSimStartEngage)
			{
				g_pendingOnSimStartEngage = false;
				doEngage = true;
				startNet = g_activeSetup.startNetSession;
			}
		}
		if (doEngage)
		{
			// Non-blocking async pre-match handshake drain:
			// HookOnSimStart already launched StartPreMatchAsync(30000) during the 2-3s BattleScene
			// load. If the peer is still compiling shaders or connecting, wait in responsive 16ms
			// slices with live "Waiting for opponent... (Ns)" HUD state + instant LRAS/close abort
			// instead of blocking synchronously for 30,000ms inside EngageGameplayMatchRollback().
			bool preMatchReady = true;
			if (startNet && !Rollback::IsNetConnected())
			{
				preMatchReady = false;
				uint64_t waitMs = 0u;
				auto st = Rollback::PollPreMatchAsync(&waitMs);
				if (st == Rollback::PreMatchConnectState::Idle &&
				    !g_abortingToCss.load(std::memory_order_acquire))
				{
					if (Rollback::StartPreMatchAsync(30000))
						st = Rollback::PollPreMatchAsync(&waitMs);
				}
				if (st == Rollback::PreMatchConnectState::Connecting)
				{
					// Fade stage-intro audio cleanly before blocking in the pre-match connect
					// wait loop so 600-1444 ms waits never starve into dead-silence underruns.
					Rollback::NotifyHostAudioTransitionFade();
					bool rankedPreMatch = false;
					{
						std::lock_guard lk(g_mtx);
						rankedPreMatch = g_activeSetup.rankedMode ||
							(g_activeHandover.mode == BrawlOnlineCore::SearchMode::Ranked);
					}
					const bool allowPreMatchLras = IsManualLrasAllowedForMatch(rankedPreMatch);
					g_preMatchWaitingPeer.store(true, std::memory_order_release);
					int abortHoldTicks = 0;
					while (st == Rollback::PreMatchConnectState::Connecting)
					{
						g_preMatchWaitElapsedMs.store(waitMs, std::memory_order_release);
						if (g_abortingToCss.load(std::memory_order_acquire) ||
						    (allowPreMatchLras && g_pendingLrasAbort.load(std::memory_order_acquire)))
						{
							Rollback::CancelPreMatchAsync();
							st = Rollback::PreMatchConnectState::Canceled;
							break;
						}
						if (allowPreMatchLras)
						{
							const uint32_t held = g_lastPrimaryHoldCanonical.load(std::memory_order_relaxed);
							if (IsVpadLrasHeld(held))
							{
								if (++abortHoldTicks >= 15)
								{
									Rollback::CancelPreMatchAsync();
									st = Rollback::PreMatchConnectState::Canceled;
									break;
								}
							}
							else
							{
								abortHoldTicks = 0;
							}
						}
						std::this_thread::sleep_for(std::chrono::milliseconds(16));
						st = Rollback::PollPreMatchAsync(&waitMs);
					}
					g_preMatchWaitingPeer.store(false, std::memory_order_release);
					g_preMatchWaitElapsedMs.store(0u, std::memory_order_release);
				}
				// Fail-closed (#278/#280): ONLY PreMatchConnectState::Succeeded (and not aborting)
				// may proceed to EngageGameplayMatchRollback(). Idle, Canceled, and Failed MUST NOT.
				preMatchReady = !g_abortingToCss.load(std::memory_order_acquire) &&
					Rollback::ShouldEngageGameplayAfterPreMatchWait(st, startNet, Rollback::IsNetConnected());
				if (!preMatchReady && st == Rollback::PreMatchConnectState::Failed &&
				    !g_abortingToCss.load(std::memory_order_acquire) &&
				    !g_pendingLrasAbort.load(std::memory_order_acquire))
				{
					g_matchTelemetryPending.store(true, std::memory_order_release);
					EmitPostMatchTelemetryOnce(/*preMatchTimedOut=*/true);
				}
			}
			if (preMatchReady && Rollback::EngageGameplayMatchRollback(coreIndex, startNet))
			{
				if (startNet)
					g_matchTelemetryPending.store(true, std::memory_order_release);
				TransitionPhase(MatchLifecyclePhase::InMatchActive);
				if (g_selfTest.enabled)
				{
					const uint64_t h0 = Rollback::GetCurrentMatchRamHash();
					const uint64_t th0 = coreinit::Rollback_HashThreads();
					const uint64_t vc0 = Rollback::GetVirtualCycles();
					if (g_selfTest.stage == 1)
					{
						g_selfTest.stage = 2;
						g_selfTest.game1HashAt0 = h0;
						g_selfTest.game1ThrAt0 = th0;
						g_selfTest.game1VcycAt0 = vc0;
						cemuLog_log(LogType::Force, "[Smash4OnlineTest] Game 1 OnSimStart: ram=0x{:016x} thr=0x{:016x} vcyc={}",
							h0, th0, vc0);
					}
					else if (g_selfTest.stage == 3)
					{
						g_selfTest.stage = 4;
						cemuLog_log(LogType::Force, "[Smash4OnlineTest] Game 2 OnSimStart: ram=0x{:016x} (g1=0x{:016x}) thr=0x{:016x} (g1=0x{:016x}) vcyc={} (g1={}) {}",
							h0, g_selfTest.game1HashAt0, th0, g_selfTest.game1ThrAt0, vc0, g_selfTest.game1VcycAt0,
							(h0 == g_selfTest.game1HashAt0 && th0 == g_selfTest.game1ThrAt0 && vc0 == g_selfTest.game1VcycAt0) ? "EXACT" : "DIFF!");
					}
				}
				cemuLog_log(LogType::Force, "[Smash4Online] Frame-0 Gameplay Rollback ENGAGED (net={}, liveFrame={})",
					startNet ? 1 : 0, ReadBE32(kVaLiveMatchFrame));
				ResetSlowPeerNotices();
				if (startNet && ActiveSettings::GetTimerShiftFactor() != 3)
					ActiveSettings::SetTimerShiftFactor(3);
				StartMatchDriveKeepAwake();
				if (!startNet && Smash4Spectate::IsEnabled())
				{
					Smash4Spectate::OnMatchSimStarted();
				}
				if (startNet && BrawlOnlineCore::IsAvailable() && g_coreInited)
				{
					const uint8_t gcMaskNow = g_gcSlotMask.load(std::memory_order_acquire);
					const bool streamGamesEnabled = LaunchSettings::IsStreamGamesEnabled();
					std::string mid;
					uint32_t gnum = 1;
					BrawlOnlineCore::ReplaySessionMeta rmeta{};
					MatchSetup curSetup{};
					BrawlOnlineCore::MatchHandover curHandover{};
					bool hasHandoverNow = false;
					bool inRoomNow = false;
					bool inTwosNow = false;
					BrawlOnlineCore::SearchMode searchModeNow = BrawlOnlineCore::SearchMode::Direct;
					RoomRulesConfig roomRulesNow{};
					uint8_t roomBestOfNow = 0u;
					std::array<uint8_t, 2> setScoreNow{ 0u, 0u };
					{
						std::lock_guard lk(g_mtx);
						mid = g_activeMatchId.empty() ? "smash4-match" : g_activeMatchId;
						gnum = ResolveNextActiveGameNumber(g_activeGameNumber, g_desyncTrack.replayActiveForCurrentLaunch);
						g_activeGameNumber = gnum;
						g_desyncTrack.replayActiveForCurrentLaunch = false;
						rmeta = BuildReplaySessionMetaLocked(mid, gnum, gcMaskNow, /*listed=*/IsForGloryMode() ? false : streamGamesEnabled);
						curSetup = g_activeSetup;
						curHandover = g_activeHandover;
						hasHandoverNow = g_hasActiveHandover;
						inRoomNow = g_inRoomSessionMode;
						inTwosNow = g_inTwosPartyMode;
						searchModeNow = g_hasActiveHandover ? g_activeHandover.mode : g_activeSearchMode;
						if (g_inRoomSessionMode)
							roomRulesNow = g_roomRules;
						roomBestOfNow = g_inRoomSessionMode ? g_roomRules.bestOf : (g_activeSetup.rankedMode ? 3u : 0u);
						setScoreNow[0] = static_cast<uint8_t>(std::min<uint16_t>(g_setWins[0], 255u));
						setScoreNow[1] = static_cast<uint8_t>(std::min<uint16_t>(g_setWins[1], 255u));
					}
					const bool replayBegan = BrawlOnlineCore::ReplayBeginGame(rmeta);
#if defined(ENABLE_4GLORY_PLUGIN)
					if (IsForGloryMode())
					{
						ForGloryOnline::CoreBackend::SpectateMatchMeta smeta{};
						smeta.matchId = mid;
						smeta.gameNumber = gnum;
						smeta.localSlot = hasHandoverNow
							? static_cast<uint8_t>(std::clamp(curHandover.localSlot, 0, 7))
							: 0u;
						bool isPrivateRoomNow = false;
						if (inRoomNow)
						{
							const auto rsnap = BrawlOnlineCore::GetRoomSnapshot();
							if (rsnap.inRoom && !rsnap.code.empty())
								smeta.roomCode = rsnap.code;
							isPrivateRoomNow = ForGloryOnline::CoreBackend::IsPrivateRoomForSpectate(true, rsnap);
						}
						const auto spectatePrivacy = ForGloryOnline::CoreBackend::ComputeSpectatePrivacyFlags(
							streamGamesEnabled, inRoomNow, isPrivateRoomNow);
						smeta.listed = spectatePrivacy.listed;
						smeta.roomWatchEnabled = spectatePrivacy.roomWatchEnabled;
						if (inRoomNow)
							smeta.mode = "room";
						else if (inTwosNow || curSetup.teamBattle)
							smeta.mode = "doubles";
						else if (curSetup.rankedMode || searchModeNow == BrawlOnlineCore::SearchMode::Ranked)
							smeta.mode = "ranked";
						else if (searchModeNow == BrawlOnlineCore::SearchMode::Unranked)
							smeta.mode = "unranked";
						else
							smeta.mode = "direct";
						smeta.region = curHandover.region;
						const auto manifestBytes = ForGloryOnline::CoreBackend::GetActiveManifestSha256();
						smeta.manifestSha256Hex = smash4_online::bytes_to_lower_hex(manifestBytes.data(), manifestBytes.size());
						if (const char* envMk = std::getenv("FORGLORY_MOD_KEY"); envMk && envMk[0])
							smeta.modKey = envMk;
						else
							smeta.modKey = ForGloryOnline::CoreBackend::GetActiveModName();
						if (const char* envMl = std::getenv("FORGLORY_MOD_LABEL"); envMl && envMl[0])
							smeta.modLabel = envMl;
						smeta.bestOf = roomBestOfNow;
						smeta.score = setScoreNow;
						uint8_t styleNow = 1u;
						uint8_t damageRatioNow = 10u;
						uint8_t itemFreqNow = 0u;
						bool scoreDisplayNow = false;
						bool damageGaugeNow = true;
						bool pauseEnabledNow = curSetup.pauseEnabled;
						(void)GetRoomRuleOverridesForMatch(
							styleNow, damageRatioNow, itemFreqNow, scoreDisplayNow, damageGaugeNow, pauseEnabledNow);
						const EffectiveHandicapPolicy hcPolicyNow = GetActiveOnlineHandicapPolicy();

						smash4_online::MatchSetupPacket s4ms{};
						s4ms.mode = (smeta.mode == "ranked") ? smash4_online::kMatchModeRanked
							: (smeta.mode == "unranked") ? smash4_online::kMatchModeUnranked
							: (smeta.mode == "room") ? smash4_online::kMatchModeRoom
							: smash4_online::kMatchModeDirect;
						s4ms.stage_id = curSetup.stageId;
						s4ms.stage_form = curSetup.stageForm;
						s4ms.stock_count = curSetup.stockCount;
						s4ms.time_seconds = static_cast<uint16_t>(curSetup.timeMinutes) * 60u;
						s4ms.ruleset_bits = curSetup.autoSkipResults ? smash4_online::kRuleSkipResults : 0u;
						if (curSetup.teamBattle)
							s4ms.ruleset_bits |= smash4_online::kRuleTeamsOn;
						if (curSetup.teamAttack)
							s4ms.ruleset_bits |= smash4_online::kRuleTeamAttack;
						if (curSetup.allowCustomMiiSize)
							s4ms.ruleset_bits |= smash4_online::kRuleCustomMiiSize;
						if (curSetup.customSpecialsEnabled)
							s4ms.ruleset_bits |= smash4_online::kRuleCustomsOn;
						if (curSetup.casual.sd_penalty_2)
							s4ms.ruleset_bits |= smash4_online::kRuleSdPenalty2;
						s4ms.match_index = gnum;
						s4ms.set_game_number = static_cast<uint8_t>(std::clamp<uint32_t>(gnum, 1u, smash4_online::kMatchSetupMaxSetGameNumber));
						if (curSetup.matchSeed != 0ull)
						{
							const uint64_t invSession = ForGloryOnline::CoreBackend::Detail::InvertMatchSeedV1(curSetup.matchSeed, gnum);
							if (invSession != 0ull && smash4_online::derive_match_seed_v1(invSession, gnum) == curSetup.matchSeed)
							{
								s4ms.session_seed = invSession;
								s4ms.match_seed = curSetup.matchSeed;
							}
							else
							{
								s4ms.session_seed = curSetup.matchSeed;
								s4ms.match_seed = smash4_online::derive_match_seed_v1(s4ms.session_seed, gnum);
							}
						}
						else
						{
							s4ms.session_seed = 1ull;
							s4ms.match_seed = smash4_online::derive_match_seed_v1(s4ms.session_seed, gnum);
						}
						s4ms.mod_manifest_sha256 = manifestBytes;
						uint8_t activeMask = 0u;
						for (uint8_t s = 0u; s < 8u; ++s)
						{
							auto& ps = curSetup.players[s];
							if (!ps.active)
								continue;
							activeMask |= static_cast<uint8_t>(1u << s);
							smash4_online::MatchPlayerSetup mp{};
							mp.slot = s;
							if (IsNativeKpadPadTypeU8(ps.padType))
							{
								mp.pad_type = static_cast<smash4_online::PadType>(ps.padType);
							}
							else
							{
								mp.pad_type = ((gcMaskNow & static_cast<uint8_t>(1u << s)) != 0u)
									? smash4_online::PadType::kGcc
									: smash4_online::PadType::kPro;
							}
							mp.fighter_id = ps.fighterId;
							mp.costume_id = ps.costumeId;
							mp.team_id = curSetup.teamBattle ? ps.teamId : 0xFFu;
							if (ps.hasKeyConfig)
							{
								mp.has_s4cp = true;
								mp.key_config = ps.keyConfig;
								if (!ps.nametag.empty())
									(void)smash4_online::encode_nametag_utf16be(ps.nametag, mp.nametag_utf16be, mp.name_len);
							}
							s4ms.players.push_back(std::move(mp));

							ForGloryOnline::CoreBackend::SpectateOfferPlayerMeta op{};
							op.slot = s;
							op.displayName = ps.displayName;
							op.connectCode = ps.connectCode;
							op.fighterId = ps.fighterId;
							op.costumeId = ps.costumeId;
							op.teamId = curSetup.teamBattle ? ps.teamId : 0xFFu;
							for (const auto& hp : curHandover.players)
							{
								if (hp.slot == static_cast<int>(s))
								{
									op.uid = hp.uid;
									if (op.displayName.empty())
										op.displayName = hp.displayName;
									if (op.connectCode.empty())
										op.connectCode = hp.connectCode;
									if (curSetup.teamBattle && op.teamId == 0xFFu && hp.team != 0xFFu)
										op.teamId = hp.team;
									break;
								}
							}
							if (ps.displayName.empty())
								ps.displayName = op.displayName;
							if (ps.connectCode.empty())
								ps.connectCode = op.connectCode;
							smeta.players.push_back(std::move(op));
						}
						s4ms.active_player_mask = activeMask;
						Smash4Spectate::SpectateHeaderRuleInputs ruleInputs{};
						ruleInputs.baseInfoJson = rmeta.infoJson;
						ruleInputs.matchId = mid;
						ruleInputs.gameNumber = gnum;
						ruleInputs.modKey = smeta.modKey;
						ruleInputs.modLabel = smeta.modLabel;
						ruleInputs.style = styleNow;
						ruleInputs.damageRatio = damageRatioNow;
						ruleInputs.itemFrequency = itemFreqNow;
						ruleInputs.itemSwitchMask = ResolveEffectiveOnlineItemSwitchMask(
							itemFreqNow,
							inRoomNow ? roomRulesNow.itemSwitchMask : std::array<uint32_t, 3>{ 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu });
						ruleInputs.scoreDisplay = scoreDisplayNow;
						ruleInputs.damageGauge = damageGaugeNow;
						ruleInputs.pauseEnabled = pauseEnabledNow;
						ruleInputs.handicapMode = hcPolicyNow.handicapMode;
						ruleInputs.maxHandicapPct = hcPolicyNow.maxHandicapPct;
						Smash4Spectate::PopulateSpectateHeaderMetaAndS4msRules(
							curSetup, ruleInputs, s4ms, smeta.metaJson);
						if (s4ms.players.size() >= 2u)
							smeta.setupOpt = &s4ms;
						ForGloryOnline::CoreBackend::SpectateBeginMatch(smeta);
					}
					else
#endif
					if (!replayBegan)
					{
						BrawlOnlineCore::SpectateBeginGame(mid, gnum, streamGamesEnabled);
					}
				}
			}
			else
			{
				// Phase (c) match-load disconnect recovery: NEVER leave State::LaunchingMatch armed
				// (otherwise HookMeleePauseUnpaused would re-arm g_pendingOnSimStartEngage every frame!).
				Rollback::SetPreFrameZeroRollbackIsolationActive(false);
				bool rankedNow = false;
				{
					std::lock_guard lk(g_mtx);
					rankedNow = g_activeSetup.rankedMode;
					g_unpausedTickCount = 0;
					g_pendingOnSimStartEngage = false;
					g_preFrame0StageUpdateTicks.store(0u, std::memory_order_release);
					g_preFrame0LaunchSync.ResetForLaunch();
					g_activeSetup.saltyRunback = false;
					g_pendingSaltyRunback = false;
					g_desyncTrack.ResetAll();
					g_preFrame0Forensics = {};
					ClearMatchSessionHandoverStateLocked();
					g_pendingClearHandoverOnReturn = true;
					g_pendingReturnToCss = true;
					g_abortReturnDeadlineFrame = bootFrame + kAbortReturnFallbackDeadlineFrames;
					SetTransientCssErrorLocked("Opponent disconnected during match load", 5);
				}
				CloseS4cpSocket();
				CloseS4ssSocket();
				g_inOnlineStageStrike.store(false, std::memory_order_release);
				g_pendingEnterStageSelect.store(false, std::memory_order_release);
				g_sssAnyonePicksActive.store(false, std::memory_order_release);
				g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode())
					ForGloryOnline::CoreBackend::SetLocalHandshakeAppBlob(nullptr, 0u);
#endif
				if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				{
					if (rankedNow)
						BrawlOnlineCore::RankedOnPeerGone(false);
					BrawlOnlineCore::StageSetupEnd();
					BrawlOnlineCore::NotifyMatchSessionEnded();
				}
				ClearPostSetRankedChatAndLeave(/*leaveServerGroup=*/true);
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode())
					ForGloryOnline::Extensions::ClearRankedSssSet();
#endif
				g_abortingToCss.store(true, std::memory_order_release);
				const uint32_t bc = g_battleCtrlThis.load(std::memory_order_acquire);
				const bool inIntroNow = g_meleeIntroAbortGate.inIntroWait.load(std::memory_order_acquire);
				const PreMatchFailAbortAction failAction =
					ResolvePreMatchConnectFailAbortAction(inIntroNow, bc >= 0x10000000u);
				if (failAction == PreMatchFailAbortAction::DirectSceneReplaceToCss)
				{
					// Bypass MeleeScene::State_IntroWait deferral so failed pre-match connect
					// never plays ~1s of offline intro/battle before returning to CSS (#261/#259).
					g_meleeIntroAbortGate.Reset();
					g_pendingMeleeAbortFlags.store(false, std::memory_order_release);
					ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
				}
				else
				{
					g_pendingMeleeAbortFlags.store(true, std::memory_order_release);
					ApplyMeleeAbortFlags(bc);
				}
				TransitionPhase(MatchLifecyclePhase::ReturningToCss, ExitDisposition::ReturnToCssClear);
				cemuLog_log(LogType::Force, "[Smash4Online] Frame-0 Gameplay Rollback engage failed (peer disconnected during match load, action={}) - aborting back to CSS",
					failAction == PreMatchFailAbortAction::DirectSceneReplaceToCss ? "scene-replace" : "pause-abort");
			}
			return;
		}

		// 5. Process clean Return-to-CSS disengage!
		bool doReturn = false;
		bool bo3NextGame = false;
		bool stayPairedNext = false;
		bool clearHandover = false;
		bool wasDesyncAbort = false;
		bool wasAbortedRet = false;
		{
			std::lock_guard lk(g_mtx);
			if (g_pendingReturnToCss)
			{
				g_pendingReturnToCss = false;
				doReturn = true;
				wasDesyncAbort = g_desyncDetectedInGame;
				const bool abortingNow = g_abortingToCss.load(std::memory_order_relaxed);
				wasAbortedRet = abortingNow;
				const bool stayOnAbort = abortingNow && ShouldStayPairedAfterMatch(
					g_activeSetup.rankedMode, g_inRoomSessionMode,
					g_activeHandover.mode, g_hasActiveHandover,
					g_peerDisconnectedLatched, g_desyncDetectedInGame);
				ResolveReturnToCssPreservation(
					g_pendingBo3NextGame,
					g_pendingReenterStageSelectAfterCss,
					abortingNow,
					g_desyncDetectedInGame,
					g_pairedRematchState == PairedRematchState::StayAfterGameEnd,
					g_pairedRematchState == PairedRematchState::PendingCssEntry,
					stayOnAbort,
					bo3NextGame,
					stayPairedNext);
				clearHandover = !bo3NextGame && !stayPairedNext;
				g_pendingBo3NextGame = false;
				g_pairedRematchState = PairedRematchState::Idle;
				g_pendingClearHandoverOnReturn = false;
			}
		}
		if (doReturn && ShouldSuppressActiveFighterMatchTeardown(Smash4Spectate::IsRoomWatchMode()))
		{
			doReturn = false;
			Smash4Spectate::OnRoomWatchGuestMatchExit(/*reachedCss=*/false);
		}
		if (doReturn)
		{
			const auto netMetricsRet = Rollback::GetNetHudMetrics();
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				Rollback::FlushReplayRecording();
				const uint32_t lastF = static_cast<uint32_t>(Rollback::GetSimFrame());
				const bool abortedNow = g_abortingToCss.load(std::memory_order_relaxed);
				std::string endgJson;
				{
					std::lock_guard lk(g_mtx);
					const int32_t dFrame = g_desyncTrack.hasDesyncFrame
						? static_cast<int32_t>(g_desyncTrack.desyncFrame) : -1;
					const bool replayPeerDisc =
						(g_peerDisconnectedLatched || netMetricsRet.peerDisconnected) &&
						!(IsManualLrasAllowedForMatch(g_activeSetup.rankedMode) &&
						  (g_remoteLrasAbortLatched || (abortedNow && g_lrasAbortSimFrame >= 0)));
					endgJson = BuildReplayEndGameJsonLocked(
						lastF, abortedNow, replayPeerDisc, dFrame);
				}
				BrawlOnlineCore::ReplayEndGame(endgJson, lastF);
				BrawlOnlineCore::SpectateEndGame();
			}
			// Always disengage rollback BEFORE NotifyMatchSessionEnded() so LogSummary() captures
			// live RTT & route cleanly before transport shutdown.
			if (!g_abortingToCss.load(std::memory_order_relaxed))
				(void)Rollback::FlushMatchEndInputTail(kMatchEndTailFlushFrames);
			const bool sendDisconnectBurstRet = ShouldSendDisconnectBurstOnRollbackDisengage(
				/*preserveTransport=*/false,
				/*cleanMatchResultDetach=*/!wasAbortedRet,
				bo3NextGame,
				stayPairedNext);
			Rollback::DisengageGameplayMatchRollback(/*preserveTransport=*/false, sendDisconnectBurstRet);
			Rollback::SetPreFrameZeroRollbackIsolationActive(false);
			StopMatchDriveKeepAwake();
			bool keepPostSetRankedChat = false;
			bool armPostSetRankedChatOnRet = false;
			std::string endedRankedMatchIdRet;
			{
				std::lock_guard lk(g_mtx);
				g_roomLocalReady = false;
				if (g_peerDisconnectedLatched && !g_inRoomSessionMode &&
				    !IsCurrentGameResultDecided(g_activeGameNumber, g_recordedResultForGame))
				{
					const std::string rawOppName = !g_directOpponentName.empty() ? g_directOpponentName
						: (!g_rankedOpponentName.empty() ? g_rankedOpponentName
						: (!g_pairedOpponentName.empty() ? g_pairedOpponentName
						: (!netMetricsRet.remoteName.empty() ? netMetricsRet.remoteName : "Opponent")));
					const std::string oppName = ResolveMaskedRankedPeerName(
						g_activeSetup.rankedMode, IsRankedOpponentBlind(), rawOppName, "Opponent");
					SetTransientCssErrorLocked(oppName + " quit", 5);
				}
				if (bo3NextGame)
				{
					for (auto& ps : g_activeSetup.players)
						ps.isRandomPick = false;
					g_pendingReenterStageSelectAfterCss = true;
					g_sssEnterTransition.ArmReenterCssWait(Smash4MonotonicNowMs());
					g_pairedRematchState = PairedRematchState::Idle;
				}
				else if (stayPairedNext)
				{
					g_pairedRematchState = PairedRematchState::PendingCssEntry;
					g_pendingReenterStageSelectAfterCss = false;
					g_sssEnterTransition.ClearReenterCssWait();
				}
				else if (clearHandover)
				{
					const bool showDesyncNotice = wasDesyncAbort && !g_peerDisconnectedLatched;
					const bool alreadyArmed = g_postSetRankedChat.active && !wasAbortedRet && !wasDesyncAbort;
					const bool wasRankedSet = g_activeSetup.rankedMode ||
						(g_activeHandover.mode == BrawlOnlineCore::SearchMode::Ranked);
					const bool gameResultDecided =
						IsCurrentGameResultDecided(g_activeGameNumber, g_recordedResultForGame);
					endedRankedMatchIdRet = !g_activeHandover.matchId.empty()
						? g_activeHandover.matchId
						: g_activeMatchId;
					armPostSetRankedChatOnRet = !alreadyArmed && ShouldArmPostSetRankedChatGrace(
						wasRankedSet, g_inRoomSessionMode, bo3NextGame, stayPairedNext,
						wasAbortedRet, wasDesyncAbort, gameResultDecided,
						!endedRankedMatchIdRet.empty());
					keepPostSetRankedChat = alreadyArmed || armPostSetRankedChatOnRet;
					g_desyncTrack.ResetAll();
					ClearMatchSessionHandoverStateLocked();
					if (armPostSetRankedChatOnRet)
						(void)g_postSetRankedChat.Arm(endedRankedMatchIdRet, NowMonotonicMs());
					else if (!keepPostSetRankedChat)
						g_postSetRankedChat.Clear();
					if (showDesyncNotice)
						SetTransientCssErrorLocked("Match ended due to desync", 5);
				}
			}
			if (!bo3NextGame && !stayPairedNext && clearHandover)
			{
				CloseS4cpSocket();
				CloseS4ssSocket();
				g_inOnlineStageStrike.store(false, std::memory_order_release);
				g_pendingEnterStageSelect.store(false, std::memory_order_release);
				g_sssAnyonePicksActive.store(false, std::memory_order_release);
				g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode())
					ForGloryOnline::CoreBackend::SetLocalHandshakeAppBlob(nullptr, 0u);
#endif
			}
			if (!bo3NextGame && !stayPairedNext && clearHandover && BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				BrawlOnlineCore::StageSetupEnd();
				BrawlOnlineCore::NotifyMatchSessionEnded();
				if (armPostSetRankedChatOnRet)
				{
					if (!BrawlOnlineCore::ChatBeginPostSetGrace(endedRankedMatchIdRet, kPostSetRankedChatGraceSec))
					{
						std::lock_guard lk(g_mtx);
						if (g_postSetRankedChat.matchId == endedRankedMatchIdRet)
							g_postSetRankedChat.Clear();
					}
					else
					{
						g_chatCacheDirty.store(true, std::memory_order_release);
					}
				}
				else if (!keepPostSetRankedChat)
				{
					BrawlOnlineCore::ChatLeaveMatchGroup();
				}
			}
#if defined(ENABLE_4GLORY_PLUGIN)
			if (!bo3NextGame && !stayPairedNext && clearHandover && IsForGloryMode())
				ForGloryOnline::Extensions::ClearRankedSssSet();
#endif
			const ExitDisposition retDisp = bo3NextGame
				? ExitDisposition::ReturnToCssBo3Next
				: (stayPairedNext ? ExitDisposition::ReturnToCssStayPaired : ExitDisposition::ReturnToCssClear);
			TransitionPhase(MatchLifecyclePhase::ReturningToCss, retDisp);
			ResetSlowPeerNotices();
			BumpFilterSnapEpoch();
			cemuLog_log(LogType::Force, "[Smash4Online] Gameplay Rollback DISENGAGED - returning to CSS (bo3Next={}, stayPaired={}, clearHo={})",
				bo3NextGame ? 1 : 0, stayPairedNext ? 1 : 0, clearHandover ? 1 : 0);
		}
	}

	void PrepareShutdownBeforeTitleStop()
	{
		Smash4Spectate::CancelWaitsForShutdown();
		SendShutdownDisconnectBurst();
		StopMatchDriveKeepAwake();
		FlushPendingSavedPick();
		FlushPendingSavedTag();
		if (!Rollback::IsActive())
			RestoreOfflineRulesIfSaved();
		{
			std::lock_guard lk(g_mtx);
			g_pendingLaunch = false;
			g_pendingSaltyRunback = false;
			g_pendingOnSimStartEngage = false;
		}
	}

	void Shutdown()
	{
		g_currentSceneIsResult.store(false, std::memory_order_release);
		ClearOutputShaderStageFlags();
		g_modalCloseDrainMask.store(0u, std::memory_order_release);
		Smash4Spectate::Shutdown();
		Smash4Spectate::RegisterBufferingRepaintCallback(nullptr);
		SendShutdownDisconnectBurst();
		ResetSlowPeerNotices();
		Smash4AudioRollback::Shutdown();
		StopMatchDriveKeepAwake();
		FlushPendingSavedPick();
		FlushPendingSavedTag();
		CloseS4ssSocket();
		CloseS4pgSocket();
		CloseS4cpSocket();
		ClearCachedConfirmedS4skEcho();
		RestoreOfflineRulesIfSaved();
		g_inOnlineStageStrike.store(false, std::memory_order_release);
		g_pendingEnterStageSelect.store(false, std::memory_order_release);
		g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
		g_inNativeRuleFlow.store(false, std::memory_order_release);
		g_practiceQueueAck.awaiting.store(false, std::memory_order_release);
		g_pendingEnterPractice.store(false, std::memory_order_release);
		g_postStrikeCharPick.popSssToCss.store(false, std::memory_order_release);
		g_forceClear1v1P2Panel.store(false, std::memory_order_release);
		g_awaitingPracticeLaunch.store(false, std::memory_order_release);
		g_inPracticeQueue.store(false, std::memory_order_release);
		g_waitingRoomState.isRoomWaiting.store(false, std::memory_order_release);
		g_practiceCancelHoldFrames.store(0, std::memory_order_release);
		g_returnToOnlineMenuOnExit.store(false, std::memory_order_release);
		g_sceneReplaceFadeState.roomRejectFadeClear.store(false, std::memory_order_release);
		g_sceneReplaceFadeState.restoreMenuBgmOnCssPush.store(false, std::memory_order_release);
		g_sceneReplaceFadeState.stopAllSeBanksOnCssPush.store(false, std::memory_order_release);
		g_sceneReplaceFadeState.suppressCssEntryAnnouncer.store(false, std::memory_order_release);
		g_onlineMenuTransitionState.ResetAll();
		g_practiceFighterActivated.store(false, std::memory_order_release);
		g_waitingRoomState.activatedFighterMask.store(0u, std::memory_order_release);
		g_pendingExitPracticeToCss.store(false, std::memory_order_release);
		g_waitingRoomState.exitPreserveTransport.store(false, std::memory_order_release);
		g_pendingOpenNativeRules.store(false, std::memory_order_release);
		g_pendingResultsNetDetach.store(false, std::memory_order_release);
		g_nativePopupOpen.store(false, std::memory_order_release);
		g_pendingCloseNativePopup.store(false, std::memory_order_release);
		ClearNativeRuleMsbtOverrides();
		{
			std::lock_guard lk(g_mtx);
			ClearCssLumenWidgetCachesAndPickerLocked();
			g_rememberedRoomHandicapIdx = 0u;
			g_roomHandicapCssTracker.observedFid = 0xFFu;
			g_roomHandicapCssTracker.observedCoinHeld = true;
#if defined(ENABLE_4GLORY_PLUGIN)
			g_cssMiiSpecialsOverride.clear();
			g_cssMiiSpecialsActiveCreateIdHex.clear();
			g_cssMiiSpecialsActiveBaseline = { 0u, 0u, 0u, 0u };
			g_cssMiiSpecialsGuestWritePending = false;
			g_cssMiiSpecialsBaselineLoaded = false;
			g_miiSpecialsPrefsLoaded = false;
			ResetAllOfflineCssMiiSpecialsLocked();
#endif
		}
		{
			std::lock_guard lk(g_msbtMtx);
			g_msbtOverrides.clear();
			g_msbtNextSlot = 0u;
		}
		{
			std::lock_guard lk(g_mtx);
			g_prePracticeCssPick.Reset();
			g_deferredQueue.Clear();
			g_searchStartedAt = {};
			g_cssExitingToMenu = false;
			g_wasOnCss = false;
			g_inPlaceLauncherHandoff.Reset();
			g_cssEntryLifecycle.Reset();
			g_pairedCssPeerActive = false;
			g_pairedCssOpponentName.clear();
			g_pairedCssLocalReady = false;
			g_pairedCssRemoteReady = false;
			g_sssPageSyncCrdt.Clear();
			ResetMatchEndGateLocked();
		}
		g_cssDisconnectHoldFrames.store(0, std::memory_order_release);
		g_quickChatOpen.store(false, std::memory_order_release);
		g_sssPeerLeftRemote.store(false, std::memory_order_release);
		for (auto& s : g_srcInput)
		{
			s.holdZ.Reset(false);
			s.dirLastTickUs = -1;
		}
		{
			std::lock_guard lk(g_mtx);
			g_modalCrossSourceDeduper.Reset();
		}
		{
			std::lock_guard clk(g_chatViewCache.mtx);
			g_chatViewCache.valid = false;
			g_chatViewCache.serial = UINT64_MAX;
			g_chatViewCache.contextSig = 0u;
			g_chatViewCache.refreshedFrame = UINT64_MAX;
			g_chatViewCache.refreshedMs = 0u;
			g_chatViewCache.snap = {};
		}
		g_chatCacheDirty.store(false, std::memory_order_release);
		g_chatHasLinesOrActive.store(false, std::memory_order_release);
		{
			std::lock_guard lk(g_mtx);
			g_postSetRankedChat.Clear();
		}
		g_quickChatOpenCached.store(false, std::memory_order_release);
		g_launcherSeqInitialized = false;
		g_lastLauncherJoinSeq = 0u;
		g_lastLauncherCreateSeq = 0u;
		g_lastLauncherDirectSeq = 0u;
		g_lastBootCurtainArmedIpcSig = {};
		ClearBootJoinCurtain();
		if (g_coreInited.exchange(false, std::memory_order_acq_rel))
		{
			BrawlOnlineCore::Shutdown();
		}
		ForGloryOnline::OnlineChatUi::Reset();
		Smash4Theme::ClearAtlasRefs();
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			Rollback::SetTransportAdapter(nullptr);
			ForGloryOnline::CoreBackend::Detail::SetLocalGcPortResolver(nullptr);
			ForGloryOnline::Extensions::SetSaveDataProfilesWrittenCallback(nullptr);
			ForGloryOnline::CoreBackend::SetGuestMemReader(nullptr);
			ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();
			ForGloryOnline::Extensions::Shutdown();
			ForGloryOnline::CoreBackend::SetActive(false);
		}
#endif
		g_bootControllerReconnectDone.store(false, std::memory_order_release);
		ReleaseScratchArena();
		g_meleeIntroAbortGate.Reset();
		Rollback::SetPreFrameZeroRollbackIsolationActive(false);
		{
			std::lock_guard lk(g_mtx);
			g_desyncTrack.ResetAll();
			g_preFrame0Forensics = {};
			g_persistentTagOverlay.Reset();
			g_tagPersistenceSync.Reset();
			g_loadedHideRoomCodeUid.clear();
			g_loadedHideRoomCodeAttempted = false;
		}
		g_hideRoomCode.store(false, std::memory_order_release);
		g_baseSnapshotBootFrame.store(0u, std::memory_order_release);
		g_visitedOffline3dBeforeBaseSnapshot.store(false, std::memory_order_release);
		ResetActiveReplaySimVersion();
		g_inMeleeScene.store(false, std::memory_order_release);
		ResetCharaMakeEditorSyncScene();
		g_activeMatchPauseEnabled.store(false, std::memory_order_release);
		ResetLocalOnlinePadBinding();
		g_enabled.store(false, std::memory_order_release);
		g_eligible.store(false, std::memory_order_release);
		ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().Reset();
		ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Shutdown();
		TransitionPhase(MatchLifecyclePhase::Disabled, ExitDisposition::None);
	}

	void Detail::EnsureHideRoomCodePrefLoaded(const std::string& uid)
	{
		std::string onlineDir;
		{
			std::lock_guard lk(g_mtx);
			if (g_loadedHideRoomCodeAttempted && g_loadedHideRoomCodeUid == uid)
				return;
			onlineDir = g_onlineDir;
			g_loadedHideRoomCodeUid = uid;
			g_loadedHideRoomCodeAttempted = true;
		}
		bool persistedHidden = false;
		if (!onlineDir.empty())
			(void)Smash4Persistence::LoadHideRoomCodePref(onlineDir, uid, persistedHidden);
		g_hideRoomCode.store(persistedHidden, std::memory_order_release);
		{
			std::lock_guard lk(g_mtx);
			g_cssMsbtRefreshPending = true;
		}
	}

	bool IsRoomCodeHidden() noexcept
	{
		return g_hideRoomCode.load(std::memory_order_acquire);
	}

	void SetRoomCodeHidden(bool hidden)
	{
		g_hideRoomCode.store(hidden, std::memory_order_release);
		std::string onlineDir;
		{
			std::lock_guard lk(g_mtx);
			onlineDir = g_onlineDir;
			g_cssMsbtRefreshPending = true;
		}
		if (!onlineDir.empty())
		{
			std::string uid;
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				uid = BrawlOnlineCore::GetAccountInfo().uid;
			(void)Smash4Persistence::SaveHideRoomCodePref(onlineDir, uid, hidden);
		}
	}

	bool ToggleRoomCodeHidden()
	{
		const bool next = !g_hideRoomCode.load(std::memory_order_acquire);
		SetRoomCodeHidden(next);
		return next;
	}

} // namespace Smash4Online
